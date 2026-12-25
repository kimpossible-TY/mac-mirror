#include "audio_protocol.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mac_mirror {
namespace audio_proto {

namespace {

constexpr int16_t kImaStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

constexpr int8_t kImaIndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

inline int32_t ClampInt32(int32_t v, int32_t lo, int32_t hi) noexcept {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline int16_t FloatToPcm16(float v) noexcept {
    if (v >= 1.0f) return 32767;
    if (v <= -1.0f) return -32768;
    const float scaled = v * 32767.0f;
    return static_cast<int16_t>(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
}

inline uint8_t EncodeNibble(int16_t sample, int32_t& predictor, int32_t& step_idx) noexcept {
    int32_t step = kImaStepTable[step_idx];
    int32_t diff = static_cast<int32_t>(sample) - predictor;
    uint8_t nibble = 0;
    if (diff < 0) {
        nibble = 8;
        diff = -diff;
    }
    int32_t vpdiff = step >> 3;
    if (diff >= step) {
        nibble |= 4;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 2;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 1;
        vpdiff += step;
    }
    if (nibble & 8) {
        predictor -= vpdiff;
    } else {
        predictor += vpdiff;
    }
    predictor = ClampInt32(predictor, -32768, 32767);
    step_idx = ClampInt32(step_idx + kImaIndexTable[nibble & 0x0F], 0, 88);
    return nibble;
}

inline int16_t DecodeNibble(uint8_t nibble, int32_t& predictor, int32_t& step_idx) noexcept {
    int32_t step = kImaStepTable[step_idx];
    int32_t vpdiff = step >> 3;
    if (nibble & 4) vpdiff += step;
    if (nibble & 2) vpdiff += (step >> 1);
    if (nibble & 1) vpdiff += (step >> 2);
    if (nibble & 8) {
        predictor -= vpdiff;
    } else {
        predictor += vpdiff;
    }
    predictor = ClampInt32(predictor, -32768, 32767);
    step_idx = ClampInt32(step_idx + kImaIndexTable[nibble & 0x0F], 0, 88);
    return static_cast<int16_t>(predictor);
}

}  // namespace

void EncodeHandshake(const Handshake& hs, uint8_t out[kHandshakeSize]) noexcept {
    out[0] = kMagic[0];
    out[1] = kMagic[1];
    out[2] = kMagic[2];
    out[3] = kMagic[3];
    out[4] = hs.flags;
    out[5] = hs.mic_channels;
    out[6] = hs.spk_channels;
    out[7] = hs.reserved;
}

bool DecodeHandshake(const uint8_t in[kHandshakeSize], Handshake* out) noexcept {
    if (!in || !out) return false;
    if (in[0] != kMagic[0] || in[1] != kMagic[1] || in[2] != kMagic[2] || in[3] != kMagic[3]) {
        return false;
    }
    out->flags = in[4];
    out->mic_channels = in[5];
    out->spk_channels = in[6];
    out->reserved = in[7];
    return true;
}

void EncodePacketHeader(const PacketHeader& hdr, uint8_t out[kPacketHeaderSize]) noexcept {
    out[0] = static_cast<uint8_t>(hdr.type);
    out[1] = hdr.flags;
    out[2] = static_cast<uint8_t>(hdr.payload_len & 0xFFu);
    out[3] = static_cast<uint8_t>((hdr.payload_len >> 8) & 0xFFu);
    out[4] = static_cast<uint8_t>(hdr.seq & 0xFFu);
    out[5] = static_cast<uint8_t>((hdr.seq >> 8) & 0xFFu);
    out[6] = static_cast<uint8_t>((hdr.seq >> 16) & 0xFFu);
    out[7] = static_cast<uint8_t>((hdr.seq >> 24) & 0xFFu);
}

bool DecodePacketHeader(const uint8_t in[kPacketHeaderSize], PacketHeader* out) noexcept {
    if (!in || !out) return false;
    const uint8_t raw_type = in[0];
    if (raw_type < static_cast<uint8_t>(PacketType::SpeakerPcm16) ||
        raw_type > static_cast<uint8_t>(PacketType::Keepalive)) {
        return false;
    }
    const uint16_t len = static_cast<uint16_t>(in[2]) | (static_cast<uint16_t>(in[3]) << 8);
    if (len > kMaxPayloadBytes) {
        return false;
    }
    out->type = static_cast<PacketType>(raw_type);
    out->flags = in[1];
    out->payload_len = len;
    out->seq = static_cast<uint32_t>(in[4]) |
               (static_cast<uint32_t>(in[5]) << 8) |
               (static_cast<uint32_t>(in[6]) << 16) |
               (static_cast<uint32_t>(in[7]) << 24);
    return true;
}

bool EncodeImaAdpcm(const int16_t* pcm,
                    size_t frame_count,
                    uint8_t channels,
                    ImaAdpcmState* state,
                    std::vector<uint8_t>* out_bytes) {
    if (!pcm || !out_bytes || (channels != 1 && channels != 2) || frame_count == 0 || frame_count > 8192) {
        return false;
    }
    ImaAdpcmState local_state;
    ImaAdpcmState* st = state ? state : &local_state;

    const size_t rem_nibbles = (frame_count - 1u) * static_cast<size_t>(channels);
    const size_t body_bytes = (rem_nibbles + 1u) / 2u;
    const size_t header_bytes = 2u + 4u * static_cast<size_t>(channels);
    out_bytes->assign(header_bytes + body_bytes, 0u);
    uint8_t* dst = out_bytes->data();

    dst[0] = static_cast<uint8_t>(frame_count & 0xFFu);
    dst[1] = static_cast<uint8_t>((frame_count >> 8) & 0xFFu);

    int32_t predictor[2] = {0, 0};
    int32_t step_idx[2] = {0, 0};
    for (uint8_t c = 0; c < channels; ++c) {
        predictor[c] = static_cast<int32_t>(pcm[c]);
        step_idx[c] = ClampInt32(st->step_index[c], 0, 88);
        const uint16_t p16 = static_cast<uint16_t>(static_cast<int16_t>(predictor[c]));
        const size_t off = 2u + 4u * static_cast<size_t>(c);
        dst[off + 0] = static_cast<uint8_t>(p16 & 0xFFu);
        dst[off + 1] = static_cast<uint8_t>((p16 >> 8) & 0xFFu);
        dst[off + 2] = static_cast<uint8_t>(step_idx[c]);
        dst[off + 3] = 0u;
    }

    size_t nibble_idx = 0;
    for (size_t f = 1; f < frame_count; ++f) {
        for (uint8_t c = 0; c < channels; ++c) {
            const uint8_t nib = EncodeNibble(pcm[f * channels + c], predictor[c], step_idx[c]);
            const size_t byte_pos = header_bytes + (nibble_idx >> 1);
            if ((nibble_idx & 1u) == 0u) {
                dst[byte_pos] = static_cast<uint8_t>(nib & 0x0Fu);
            } else {
                dst[byte_pos] |= static_cast<uint8_t>((nib & 0x0Fu) << 4);
            }
            ++nibble_idx;
        }
    }

    for (uint8_t c = 0; c < channels; ++c) {
        st->step_index[c] = step_idx[c];
    }
    return true;
}

bool DecodeImaAdpcm(const uint8_t* data,
                    size_t data_len,
                    uint8_t channels,
                    std::vector<int16_t>* out_pcm) {
    if (!data || !out_pcm || (channels != 1 && channels != 2)) {
        return false;
    }
    const size_t header_bytes = 2u + 4u * static_cast<size_t>(channels);
    if (data_len < header_bytes) {
        return false;
    }
    const size_t frame_count = static_cast<size_t>(data[0]) | (static_cast<size_t>(data[1]) << 8);
    if (frame_count == 0 || frame_count > 8192) {
        return false;
    }
    const size_t rem_nibbles = (frame_count - 1u) * static_cast<size_t>(channels);
    const size_t need_bytes = header_bytes + (rem_nibbles + 1u) / 2u;
    if (data_len < need_bytes) {
        return false;
    }

    out_pcm->resize(frame_count * static_cast<size_t>(channels));
    int16_t* dst = out_pcm->data();

    int32_t predictor[2] = {0, 0};
    int32_t step_idx[2] = {0, 0};
    for (uint8_t c = 0; c < channels; ++c) {
        const size_t off = 2u + 4u * static_cast<size_t>(c);
        const uint16_t p16 = static_cast<uint16_t>(data[off + 0]) | (static_cast<uint16_t>(data[off + 1]) << 8);
        predictor[c] = static_cast<int32_t>(static_cast<int16_t>(p16));
        step_idx[c] = ClampInt32(static_cast<int32_t>(data[off + 2]), 0, 88);
        dst[c] = static_cast<int16_t>(predictor[c]);
    }

    size_t nibble_idx = 0;
    for (size_t f = 1; f < frame_count; ++f) {
        for (uint8_t c = 0; c < channels; ++c) {
            const uint8_t b = data[header_bytes + (nibble_idx >> 1)];
            const uint8_t nib = ((nibble_idx & 1u) == 0u) ? (b & 0x0Fu) : ((b >> 4) & 0x0Fu);
            dst[f * channels + c] = DecodeNibble(nib, predictor[c], step_idx[c]);
            ++nibble_idx;
        }
    }
    return true;
}

bool IsSilentPcm16(const int16_t* pcm, size_t sample_count, int16_t threshold) noexcept {
    if (!pcm || sample_count == 0) return true;
    const int32_t thr = static_cast<int32_t>(threshold < 0 ? -threshold : threshold);
    for (size_t i = 0; i < sample_count; ++i) {
        int32_t s = static_cast<int32_t>(pcm[i]);
        if (s < 0) s = -s;
        if (s > thr) return false;
    }
    return true;
}

void ConvertFloatToMono48kPcm16(const float* src,
                                size_t src_frames,
                                uint32_t src_rate,
                                uint16_t src_channels,
                                std::vector<int16_t>* out_mono) {
    if (!out_mono) return;
    out_mono->clear();
    if (!src || src_frames == 0 || src_rate == 0 || src_channels == 0) return;

    auto read_mono = [&](size_t idx) -> float {
        const float* frame = src + idx * src_channels;
        if (src_channels == 1) return frame[0];
        float sum = 0.0f;
        for (uint16_t c = 0; c < src_channels; ++c) {
            sum += frame[c];
        }
        return sum / static_cast<float>(src_channels);
    };

    if (src_rate == kSampleRate) {
        out_mono->resize(src_frames);
        for (size_t i = 0; i < src_frames; ++i) {
            (*out_mono)[i] = FloatToPcm16(read_mono(i));
        }
        return;
    }

    const size_t dst_frames = static_cast<size_t>(
        std::llround(static_cast<double>(src_frames) * static_cast<double>(kSampleRate) / static_cast<double>(src_rate)));
    if (dst_frames == 0) return;

    out_mono->resize(dst_frames);
    const double step = static_cast<double>(src_rate) / static_cast<double>(kSampleRate);
    for (size_t i = 0; i < dst_frames; ++i) {
        const double pos = static_cast<double>(i) * step;
        const size_t idx0 = static_cast<size_t>(pos);
        const size_t idx1 = std::min(idx0 + 1u, src_frames - 1u);
        const float frac = static_cast<float>(pos - static_cast<double>(idx0));
        const float s0 = read_mono(std::min(idx0, src_frames - 1u));
        const float s1 = read_mono(idx1);
        (*out_mono)[i] = FloatToPcm16(s0 + (s1 - s0) * frac);
    }
}

void ConvertPcm16ToMono48kPcm16(const int16_t* src,
                                size_t src_frames,
                                uint32_t src_rate,
                                uint16_t src_channels,
                                std::vector<int16_t>* out_mono) {
    if (!out_mono) return;
    out_mono->clear();
    if (!src || src_frames == 0 || src_rate == 0 || src_channels == 0) return;

    if (src_rate == kSampleRate && src_channels == 1) {
        out_mono->assign(src, src + src_frames);
        return;
    }

    std::vector<float> tmp(src_frames);
    for (size_t i = 0; i < src_frames; ++i) {
        const int16_t* frame = src + i * src_channels;
        int32_t sum = 0;
        for (uint16_t c = 0; c < src_channels; ++c) {
            sum += frame[c];
        }
        tmp[i] = static_cast<float>(sum) / (32768.0f * static_cast<float>(src_channels));
    }
    ConvertFloatToMono48kPcm16(tmp.data(), src_frames, src_rate, 1, out_mono);
}

void ConvertStereo48kPcm16ToFloat(const int16_t* src_stereo,
                                  size_t src_frames,
                                  uint32_t dst_rate,
                                  uint16_t dst_channels,
                                  std::vector<float>* out_float) {
    if (!out_float) return;
    out_float->clear();
    if (!src_stereo || src_frames == 0 || dst_rate == 0 || dst_channels == 0) return;

    const size_t dst_frames = (dst_rate == kSampleRate)
        ? src_frames
        : static_cast<size_t>(std::llround(
            static_cast<double>(src_frames) * static_cast<double>(dst_rate) / static_cast<double>(kSampleRate)));
    if (dst_frames == 0) return;

    out_float->assign(dst_frames * static_cast<size_t>(dst_channels), 0.0f);
    const double step = static_cast<double>(kSampleRate) / static_cast<double>(dst_rate);

    for (size_t i = 0; i < dst_frames; ++i) {
        float l = 0.0f;
        float r = 0.0f;
        if (dst_rate == kSampleRate) {
            l = static_cast<float>(src_stereo[i * 2u + 0u]) * (1.0f / 32768.0f);
            r = static_cast<float>(src_stereo[i * 2u + 1u]) * (1.0f / 32768.0f);
        } else {
            const double pos = static_cast<double>(i) * step;
            const size_t idx0 = std::min(static_cast<size_t>(pos), src_frames - 1u);
            const size_t idx1 = std::min(idx0 + 1u, src_frames - 1u);
            const float frac = static_cast<float>(pos - static_cast<double>(idx0));
            const float l0 = static_cast<float>(src_stereo[idx0 * 2u + 0u]) * (1.0f / 32768.0f);
            const float l1 = static_cast<float>(src_stereo[idx1 * 2u + 0u]) * (1.0f / 32768.0f);
            const float r0 = static_cast<float>(src_stereo[idx0 * 2u + 1u]) * (1.0f / 32768.0f);
            const float r1 = static_cast<float>(src_stereo[idx1 * 2u + 1u]) * (1.0f / 32768.0f);
            l = l0 + (l1 - l0) * frac;
            r = r0 + (r1 - r0) * frac;
        }

        float* dst = out_float->data() + i * dst_channels;
        if (dst_channels == 1) {
            dst[0] = 0.5f * (l + r);
        } else {
            dst[0] = l;
            dst[1] = r;
            // Additional channels (e.g., 5.1/7.1 surround) stay silent (0.0f).
        }
    }
}

AudioJitterBuffer::AudioJitterBuffer(uint8_t channels,
                                     size_t capacity_frames,
                                     size_t max_latency_frames,
                                     size_t target_latency_frames)
    : channels_(channels == 1 ? 1 : 2),
      capacity_frames_(std::max<size_t>(capacity_frames, 2048u)),
      max_latency_frames_(std::min(max_latency_frames, capacity_frames_)),
      target_latency_frames_(std::min(target_latency_frames, max_latency_frames_)),
      buf_(capacity_frames_ * static_cast<size_t>(channels_), 0) {}

void AudioJitterBuffer::Clear() {
    std::lock_guard<std::mutex> lk(mutex_);
    read_pos_ = 0;
    write_pos_ = 0;
    count_ = 0;
    primed_ = false;
    last_sample_ = {0, 0};
}

void AudioJitterBuffer::Push(const int16_t* interleaved_pcm, size_t frame_count) {
    if (!interleaved_pcm || frame_count == 0) return;
    std::lock_guard<std::mutex> lk(mutex_);

    // If a single push exceeds capacity, keep only its most recent frames.
    if (frame_count >= capacity_frames_) {
        const size_t skip = frame_count - target_latency_frames_;
        interleaved_pcm += skip * channels_;
        frame_count = target_latency_frames_;
        read_pos_ = 0;
        write_pos_ = 0;
        count_ = 0;
    }

    // Drop oldest frames if pushing would exceed capacity.
    if (count_ + frame_count > capacity_frames_) {
        const size_t drop = (count_ + frame_count) - capacity_frames_;
        read_pos_ = (read_pos_ + drop) % capacity_frames_;
        count_ -= drop;
    }

    const size_t first = std::min(frame_count, capacity_frames_ - write_pos_);
    std::memcpy(&buf_[write_pos_ * channels_], interleaved_pcm, first * channels_ * sizeof(int16_t));
    if (frame_count > first) {
        std::memcpy(&buf_[0], interleaved_pcm + first * channels_, (frame_count - first) * channels_ * sizeof(int16_t));
    }
    write_pos_ = (write_pos_ + frame_count) % capacity_frames_;
    count_ += frame_count;

    // Bounded latency drift catch-up.
    if (count_ > max_latency_frames_) {
        const size_t drop = count_ - target_latency_frames_;
        read_pos_ = (read_pos_ + drop) % capacity_frames_;
        count_ -= drop;
    }
    if (!primed_ && count_ >= target_latency_frames_) {
        primed_ = true;
    }
}

size_t AudioJitterBuffer::Pop(int16_t* out_pcm, size_t frame_count) {
    if (!out_pcm || frame_count == 0) return 0;
    std::lock_guard<std::mutex> lk(mutex_);

    if (!primed_) {
        if (count_ < target_latency_frames_) {
            std::memset(out_pcm, 0, frame_count * channels_ * sizeof(int16_t));
            return 0;
        }
        primed_ = true;
    }

    const size_t to_read = std::min(frame_count, count_);
    if (to_read > 0) {
        const size_t first = std::min(to_read, capacity_frames_ - read_pos_);
        std::memcpy(out_pcm, &buf_[read_pos_ * channels_], first * channels_ * sizeof(int16_t));
        if (to_read > first) {
            std::memcpy(out_pcm + first * channels_, &buf_[0], (to_read - first) * channels_ * sizeof(int16_t));
        }
        read_pos_ = (read_pos_ + to_read) % capacity_frames_;
        count_ -= to_read;
        for (uint8_t c = 0; c < channels_; ++c) {
            last_sample_[c] = out_pcm[(to_read - 1u) * channels_ + c];
        }
    }

    const size_t rem = frame_count - to_read;
    if (rem > 0) {
        // Underrun: fade smoothly to zero over up to 32 frames and re-prime before next playout.
        const size_t fade = std::min<size_t>(rem, 32u);
        for (size_t i = 0; i < fade; ++i) {
            const float factor = 1.0f - (static_cast<float>(i + 1u) / static_cast<float>(fade + 1u));
            for (uint8_t c = 0; c < channels_; ++c) {
                out_pcm[(to_read + i) * channels_ + c] =
                    static_cast<int16_t>(static_cast<float>(last_sample_[c]) * factor);
            }
        }
        if (rem > fade) {
            std::memset(out_pcm + (to_read + fade) * channels_, 0, (rem - fade) * channels_ * sizeof(int16_t));
        }
        if (fade == 32u) {
            last_sample_ = {0, 0};
        } else {
            const float factor = 1.0f - (static_cast<float>(fade) / 33.0f);
            for (uint8_t c = 0; c < channels_; ++c) {
                last_sample_[c] = static_cast<int16_t>(static_cast<float>(last_sample_[c]) * factor);
            }
        }
        primed_ = false;
    }
    return to_read;
}

size_t AudioJitterBuffer::QueuedFrames() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return count_;
}

}  // namespace audio_proto
}  // namespace mac_mirror
