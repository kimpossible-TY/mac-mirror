#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio_protocol.h"
#include "rfb_transport.h"

namespace mac_mirror {

struct AudioClientStatus {
    bool connected = false;
    bool adpcm_negotiated = false;
    bool driver_mic_ready = false;
    bool driver_speaker_ready = false;
    bool mic_demand = false;      // True when a Mac app is actively recording from Mac Mirror Microphone
    bool speaker_active = false;  // True when Mac is actively outputting audio to Mac Mirror Speaker
    bool speaker_enabled = true;
    bool mic_enabled = true;
    uint64_t packets_sent = 0;
    uint64_t packets_received = 0;
};

// Cross-platform TCP/SOCKS5 bidirectional audio client for mac-mirror-helper (default port 5902).
// Connects silently in the background, handles MMA1 binary handshake + 4:1 IMA ADPCM streaming,
// dynamic speaker/mic toggling, and bounded jitter buffering for smooth playback over DERP/TCP.
class AudioClient {
public:
    static constexpr uint16_t kDefaultPort = audio_proto::kDefaultAudioPort;

    AudioClient();
    ~AudioClient();

    AudioClient(const AudioClient&) = delete;
    AudioClient& operator=(const AudioClient&) = delete;

    void Start(const std::string& host, uint16_t port, const std::string& socks5_proxy);
    void Stop();

    void SetSpeakerEnabled(bool enabled);
    void SetMicEnabled(bool enabled);

    bool IsConnected() const noexcept { return connected_.load(std::memory_order_acquire); }
    bool IsSpeakerEnabled() const noexcept { return speaker_enabled_.load(std::memory_order_acquire); }
    bool IsMicEnabled() const noexcept { return mic_enabled_.load(std::memory_order_acquire); }

    // True when Windows should actively capture from the local microphone:
    // connected + user has mic enabled + Mac driver ready + a Mac app is recording from the virtual mic.
    bool ShouldCaptureMic() const noexcept;

    // Called by Windows capture thread (or unit tests) with 48 kHz mono PCM16 frames.
    // Accumulates into 20 ms (960-frame) chunks, applies silence hang-time suppression,
    // encodes with IMA ADPCM (when negotiated), and transmits to Mac.
    bool SendMicPcm16(const int16_t* mono_48k, size_t frame_count, bool bypass_vad = false);

    // Flushes any buffered partial mic chunk (e.g. when capture pauses).
    void ResetMicCaptureBuffer();

    // Called by Windows render thread to pull 48 kHz stereo PCM16 frames for playback.
    size_t PopSpeakerPcm16(int16_t* out_stereo_48k, size_t frame_count);

    AudioClientStatus GetStatus() const;

private:
    void WorkerMain(std::string host, uint16_t port, std::string socks5_proxy);
    bool SendControlPacketLocked(uint8_t flags);
    bool SendControlPacketNow();
    bool SendKeepaliveNow();

    std::mutex lifecycle_mutex_;
    std::thread worker_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> adpcm_negotiated_{false};
    std::atomic<bool> driver_mic_ready_{false};
    std::atomic<bool> driver_speaker_ready_{false};
    std::atomic<bool> mic_demand_{false};
    std::atomic<bool> speaker_active_{false};

    std::atomic<bool> speaker_enabled_{true};
    std::atomic<bool> mic_enabled_{true};
    std::atomic<uint64_t> packets_sent_{0};
    std::atomic<uint64_t> packets_received_{0};

    std::mutex sleep_mutex_;
    std::condition_variable sleep_cv_;

    RfbTransport transport_;
    audio_proto::AudioJitterBuffer speaker_jitter_;

    std::mutex mic_tx_mutex_;
    std::vector<int16_t> mic_accum_;
    audio_proto::ImaAdpcmState mic_adpcm_state_;
    std::vector<uint8_t> mic_encoded_scratch_;
    uint32_t tx_seq_ = 0;
    int mic_silent_chunks_ = 0;
};

}  // namespace mac_mirror
