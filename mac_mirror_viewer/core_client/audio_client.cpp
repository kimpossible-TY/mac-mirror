#include "audio_client.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace mac_mirror {

namespace {

uint64_t SteadyNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

}  // namespace

AudioClient::AudioClient()
    : speaker_jitter_(audio_proto::kSpeakerChannels, 14400u, 5760u, 1920u) {
    mic_accum_.reserve(audio_proto::kFrameChunk20Ms * 2u);
    mic_encoded_scratch_.reserve(audio_proto::kFrameChunk20Ms * 2u + 32u);
}

AudioClient::~AudioClient() {
    Stop();
}

void AudioClient::Start(const std::string& host, uint16_t port, const std::string& socks5_proxy) {
    Stop();
    if (host.empty() || port == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_requested_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    worker_ = std::thread(&AudioClient::WorkerMain, this, host, port, socks5_proxy);
}

void AudioClient::Stop() {
    stop_requested_.store(true, std::memory_order_release);
    sleep_cv_.notify_all();
    transport_.Abort();

    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (worker_.joinable()) {
            to_join = std::move(worker_);
        }
    }
    if (to_join.joinable()) {
        if (to_join.get_id() == std::this_thread::get_id()) {
            to_join.detach();
        } else {
            to_join.join();
        }
    }

    transport_.Close();
    connected_.store(false, std::memory_order_release);
    adpcm_negotiated_.store(false, std::memory_order_release);
    driver_mic_ready_.store(false, std::memory_order_release);
    driver_speaker_ready_.store(false, std::memory_order_release);
    mic_demand_.store(false, std::memory_order_release);
    speaker_active_.store(false, std::memory_order_release);
    speaker_jitter_.Clear();
    ResetMicCaptureBuffer();
}

void AudioClient::SetSpeakerEnabled(bool enabled) {
    const bool prev = speaker_enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (!enabled) {
        speaker_jitter_.Clear();
    }
    if (prev != enabled && connected_.load(std::memory_order_acquire)) {
        SendControlPacketNow();
    }
}

void AudioClient::SetMicEnabled(bool enabled) {
    const bool prev = mic_enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (!enabled) {
        ResetMicCaptureBuffer();
    }
    if (prev != enabled && connected_.load(std::memory_order_acquire)) {
        SendControlPacketNow();
    }
}

bool AudioClient::ShouldCaptureMic() const noexcept {
    return connected_.load(std::memory_order_acquire) &&
           mic_enabled_.load(std::memory_order_acquire) &&
           driver_mic_ready_.load(std::memory_order_acquire) &&
           mic_demand_.load(std::memory_order_acquire);
}

void AudioClient::ResetMicCaptureBuffer() {
    std::lock_guard<std::mutex> lk(mic_tx_mutex_);
    mic_accum_.clear();
    mic_adpcm_state_.Reset();
    mic_silent_chunks_ = 0;
}

bool AudioClient::SendMicPcm16(const int16_t* mono_48k, size_t frame_count, bool bypass_vad) {
    if (!mono_48k || frame_count == 0) return false;
    if (!connected_.load(std::memory_order_acquire) || !mic_enabled_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lk(mic_tx_mutex_);
    mic_accum_.insert(mic_accum_.end(), mono_48k, mono_48k + frame_count);

    // Cap backlog so stalls never queue stale microphone audio.
    if (mic_accum_.size() > audio_proto::kFrameChunk20Ms * 6u) {
        const size_t keep = audio_proto::kFrameChunk20Ms * 2u;
        mic_accum_.erase(mic_accum_.begin(), mic_accum_.end() - static_cast<ptrdiff_t>(keep));
    }

    bool all_ok = true;
    const bool use_adpcm = adpcm_negotiated_.load(std::memory_order_acquire);

    while (mic_accum_.size() >= audio_proto::kFrameChunk20Ms) {
        const int16_t* chunk = mic_accum_.data();
        const size_t chunk_frames = audio_proto::kFrameChunk20Ms;

        bool send_chunk = true;
        if (!bypass_vad) {
            if (audio_proto::IsSilentPcm16(chunk, chunk_frames, 12)) {
                ++mic_silent_chunks_;
                // 300 ms (15 chunks) smooth hang-time before suppressing idle mic silence.
                if (mic_silent_chunks_ > 15) {
                    send_chunk = false;
                }
            } else {
                mic_silent_chunks_ = 0;
            }
        } else {
            mic_silent_chunks_ = 0;
        }

        if (send_chunk) {
            audio_proto::PacketHeader hdr{};
            hdr.seq = ++tx_seq_;
            uint8_t wire_hdr[audio_proto::kPacketHeaderSize];

            if (use_adpcm && audio_proto::EncodeImaAdpcm(
                    chunk, chunk_frames, audio_proto::kMicChannels, &mic_adpcm_state_, &mic_encoded_scratch_)) {
                hdr.type = audio_proto::PacketType::MicAdpcm;
                hdr.payload_len = static_cast<uint16_t>(mic_encoded_scratch_.size());
                audio_proto::EncodePacketHeader(hdr, wire_hdr);

                std::vector<uint8_t> frame_buf(audio_proto::kPacketHeaderSize + mic_encoded_scratch_.size());
                std::memcpy(frame_buf.data(), wire_hdr, audio_proto::kPacketHeaderSize);
                std::memcpy(frame_buf.data() + audio_proto::kPacketHeaderSize,
                            mic_encoded_scratch_.data(),
                            mic_encoded_scratch_.size());
                if (!transport_.SendAll(frame_buf.data(), frame_buf.size())) {
                    all_ok = false;
                } else {
                    packets_sent_.fetch_add(1u, std::memory_order_relaxed);
                }
            } else {
                const size_t pcm_bytes = chunk_frames * sizeof(int16_t);
                hdr.type = audio_proto::PacketType::MicPcm16;
                hdr.payload_len = static_cast<uint16_t>(pcm_bytes);
                audio_proto::EncodePacketHeader(hdr, wire_hdr);

                std::vector<uint8_t> frame_buf(audio_proto::kPacketHeaderSize + pcm_bytes);
                std::memcpy(frame_buf.data(), wire_hdr, audio_proto::kPacketHeaderSize);
                std::memcpy(frame_buf.data() + audio_proto::kPacketHeaderSize, chunk, pcm_bytes);
                if (!transport_.SendAll(frame_buf.data(), frame_buf.size())) {
                    all_ok = false;
                } else {
                    packets_sent_.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }

        mic_accum_.erase(mic_accum_.begin(), mic_accum_.begin() + static_cast<ptrdiff_t>(chunk_frames));
        if (!all_ok) {
            break;
        }
    }
    return all_ok;
}

size_t AudioClient::PopSpeakerPcm16(int16_t* out_stereo_48k, size_t frame_count) {
    if (!out_stereo_48k || frame_count == 0) return 0;
    if (!speaker_enabled_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) {
        std::memset(out_stereo_48k, 0, frame_count * audio_proto::kSpeakerChannels * sizeof(int16_t));
        return 0;
    }
    return speaker_jitter_.Pop(out_stereo_48k, frame_count);
}

AudioClientStatus AudioClient::GetStatus() const {
    AudioClientStatus st{};
    st.connected = connected_.load(std::memory_order_acquire);
    st.adpcm_negotiated = adpcm_negotiated_.load(std::memory_order_acquire);
    st.driver_mic_ready = driver_mic_ready_.load(std::memory_order_acquire);
    st.driver_speaker_ready = driver_speaker_ready_.load(std::memory_order_acquire);
    st.mic_demand = mic_demand_.load(std::memory_order_acquire);
    st.speaker_active = speaker_active_.load(std::memory_order_acquire);
    st.speaker_enabled = speaker_enabled_.load(std::memory_order_acquire);
    st.mic_enabled = mic_enabled_.load(std::memory_order_acquire);
    st.packets_sent = packets_sent_.load(std::memory_order_relaxed);
    st.packets_received = packets_received_.load(std::memory_order_relaxed);
    return st;
}

bool AudioClient::SendControlPacketLocked(uint8_t flags) {
    audio_proto::PacketHeader hdr{};
    hdr.type = audio_proto::PacketType::Control;
    hdr.flags = 0;
    hdr.payload_len = 1;
    hdr.seq = ++tx_seq_;
    uint8_t pkt[audio_proto::kPacketHeaderSize + 1];
    audio_proto::EncodePacketHeader(hdr, pkt);
    pkt[audio_proto::kPacketHeaderSize] = flags;
    return transport_.SendAll(pkt, sizeof(pkt));
}

bool AudioClient::SendControlPacketNow() {
    uint8_t flags = 0;
    if (speaker_enabled_.load(std::memory_order_acquire)) flags |= audio_proto::kFlagSpeaker;
    if (mic_enabled_.load(std::memory_order_acquire)) flags |= audio_proto::kFlagMic;
    std::lock_guard<std::mutex> lk(mic_tx_mutex_);
    return SendControlPacketLocked(flags);
}

bool AudioClient::SendKeepaliveNow() {
    audio_proto::PacketHeader hdr{};
    hdr.type = audio_proto::PacketType::Keepalive;
    hdr.flags = 0;
    hdr.payload_len = 0;
    std::lock_guard<std::mutex> lk(mic_tx_mutex_);
    hdr.seq = ++tx_seq_;
    uint8_t pkt[audio_proto::kPacketHeaderSize];
    audio_proto::EncodePacketHeader(hdr, pkt);
    return transport_.SendAll(pkt, sizeof(pkt));
}

void AudioClient::WorkerMain(std::string host, uint16_t port, std::string socks5_proxy) {
    int backoff_ms = 1200;
    std::vector<uint8_t> payload_buf;
    std::vector<int16_t> decoded_pcm;
    payload_buf.reserve(4096);
    decoded_pcm.reserve(audio_proto::kFrameChunk20Ms * audio_proto::kSpeakerChannels * 2u);

    while (!stop_requested_.load(std::memory_order_acquire)) {
        std::string err;
        if (!transport_.Connect(host, port, socks5_proxy, 2500, &err)) {
            connected_.store(false, std::memory_order_release);
            std::unique_lock<std::mutex> lk(sleep_mutex_);
            sleep_cv_.wait_for(lk, std::chrono::milliseconds(backoff_ms), [this]() {
                return stop_requested_.load(std::memory_order_acquire);
            });
            backoff_ms = std::min(backoff_ms * 2, 10000);
            continue;
        }

        // Send MMA1 client handshake
        audio_proto::Handshake req{};
        req.flags = audio_proto::kFlagAdpcm;
        if (speaker_enabled_.load(std::memory_order_acquire)) req.flags |= audio_proto::kFlagSpeaker;
        if (mic_enabled_.load(std::memory_order_acquire)) req.flags |= audio_proto::kFlagMic;
        req.mic_channels = audio_proto::kMicChannels;
        req.spk_channels = audio_proto::kSpeakerChannels;

        uint8_t raw_hs[audio_proto::kHandshakeSize];
        audio_proto::EncodeHandshake(req, raw_hs);
        bool hs_ok = transport_.SendAll(raw_hs, sizeof(raw_hs), &err);
        uint8_t srv_raw[audio_proto::kHandshakeSize] = {};
        audio_proto::Handshake srv_hs{};
        if (hs_ok) {
            hs_ok = transport_.ReadExact(srv_raw, sizeof(srv_raw), &err, 3000) &&
                    audio_proto::DecodeHandshake(srv_raw, &srv_hs);
        }

        if (!hs_ok) {
            transport_.Close();
            connected_.store(false, std::memory_order_release);
            std::unique_lock<std::mutex> lk(sleep_mutex_);
            sleep_cv_.wait_for(lk, std::chrono::milliseconds(backoff_ms), [this]() {
                return stop_requested_.load(std::memory_order_acquire);
            });
            backoff_ms = std::min(backoff_ms * 2, 10000);
            continue;
        }

        backoff_ms = 1200;
        adpcm_negotiated_.store((srv_hs.flags & audio_proto::kFlagAdpcm) != 0, std::memory_order_release);
        driver_speaker_ready_.store((srv_hs.flags & audio_proto::kFlagSpeaker) != 0, std::memory_order_release);
        driver_mic_ready_.store((srv_hs.flags & audio_proto::kFlagMic) != 0, std::memory_order_release);
        mic_demand_.store(false, std::memory_order_release);
        speaker_active_.store(false, std::memory_order_release);
        speaker_jitter_.Clear();
        ResetMicCaptureBuffer();
        connected_.store(true, std::memory_order_release);

        uint64_t last_rx_ms = SteadyNowMs();
        uint64_t last_keepalive_ms = last_rx_ms;

        while (!stop_requested_.load(std::memory_order_acquire)) {
            const int wr = transport_.WaitReadable(250, &err);
            if (wr < 0) {
                break;
            }
            const uint64_t now_ms = SteadyNowMs();
            if (wr == 0) {
                if (now_ms - last_keepalive_ms >= 2000u) {
                    last_keepalive_ms = now_ms;
                    if (!SendKeepaliveNow()) {
                        break;
                    }
                }
                if (now_ms - last_rx_ms >= 10000u) {
                    // Peer stopped responding to keepalives.
                    break;
                }
                continue;
            }

            uint8_t raw_hdr[audio_proto::kPacketHeaderSize];
            if (!transport_.ReadExact(raw_hdr, sizeof(raw_hdr), &err, 5000)) {
                break;
            }
            audio_proto::PacketHeader hdr{};
            if (!audio_proto::DecodePacketHeader(raw_hdr, &hdr)) {
                break;
            }

            payload_buf.resize(hdr.payload_len);
            if (hdr.payload_len > 0) {
                if (!transport_.ReadExact(payload_buf.data(), hdr.payload_len, &err, 5000)) {
                    break;
                }
            }

            last_rx_ms = SteadyNowMs();

            switch (hdr.type) {
                case audio_proto::PacketType::SpeakerPcm16: {
                    packets_received_.fetch_add(1u, std::memory_order_relaxed);
                    const size_t frame_bytes = audio_proto::kSpeakerChannels * sizeof(int16_t);
                    if (speaker_enabled_.load(std::memory_order_acquire) && (hdr.payload_len % frame_bytes) == 0) {
                        const size_t nframes = hdr.payload_len / frame_bytes;
                        if (nframes > 0) {
                            speaker_jitter_.Push(reinterpret_cast<const int16_t*>(payload_buf.data()), nframes);
                        }
                    }
                    break;
                }
                case audio_proto::PacketType::SpeakerAdpcm: {
                    packets_received_.fetch_add(1u, std::memory_order_relaxed);
                    if (speaker_enabled_.load(std::memory_order_acquire) &&
                        audio_proto::DecodeImaAdpcm(
                            payload_buf.data(), payload_buf.size(), audio_proto::kSpeakerChannels, &decoded_pcm)) {
                        const size_t nframes = decoded_pcm.size() / audio_proto::kSpeakerChannels;
                        if (nframes > 0) {
                            speaker_jitter_.Push(decoded_pcm.data(), nframes);
                        }
                    }
                    break;
                }
                case audio_proto::PacketType::Control: {
                    if (!payload_buf.empty()) {
                        const uint8_t sf = payload_buf[0];
                        mic_demand_.store((sf & audio_proto::kServerFlagMicDemand) != 0, std::memory_order_release);
                        speaker_active_.store((sf & audio_proto::kServerFlagSpkActive) != 0, std::memory_order_release);
                        if ((sf & audio_proto::kServerFlagMicDrvReady) != 0) {
                            driver_mic_ready_.store(true, std::memory_order_release);
                        }
                        if ((sf & audio_proto::kServerFlagSpkDrvReady) != 0) {
                            driver_speaker_ready_.store(true, std::memory_order_release);
                        }
                    }
                    break;
                }
                case audio_proto::PacketType::Keepalive:
                default:
                    break;
            }
        }

        transport_.Close();
        connected_.store(false, std::memory_order_release);
        mic_demand_.store(false, std::memory_order_release);
        speaker_active_.store(false, std::memory_order_release);
        speaker_jitter_.Clear();

        if (!stop_requested_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lk(sleep_mutex_);
            sleep_cv_.wait_for(lk, std::chrono::milliseconds(backoff_ms), [this]() {
                return stop_requested_.load(std::memory_order_acquire);
            });
            backoff_ms = std::min(backoff_ms * 2, 10000);
        }
    }
}

}  // namespace mac_mirror
