#pragma once

#ifdef _WIN32

#include <atomic>
#include <mutex>
#include <thread>

#include "../core_client/audio_client.h"

namespace mac_mirror {

// Built-in Windows WASAPI shared-mode bidirectional audio engine (zero external DLLs;
// uses only ole32.dll COM APIs already linked by mac-mirror-viewer.exe).
//
// - Capture thread: opens the default Windows microphone ONLY when AudioClient::ShouldCaptureMic()
//   is true (user enabled mic + Mac driver ready + a Mac app is actively recording), converts to
//   48 kHz mono PCM16, and feeds AudioClient::SendMicPcm16().
// - Render thread: pulls 48 kHz stereo PCM16 from AudioClient::PopSpeakerPcm16() and plays to
//   the default Windows output device with automatic device-change recovery.
class WasapiAudioEngine {
public:
    WasapiAudioEngine() = default;
    ~WasapiAudioEngine();

    WasapiAudioEngine(const WasapiAudioEngine&) = delete;
    WasapiAudioEngine& operator=(const WasapiAudioEngine&) = delete;

    void Start(AudioClient* audio_client);
    void Stop();

    bool IsMicCapturing() const noexcept { return mic_capturing_.load(std::memory_order_acquire); }
    bool IsSpeakerPlaying() const noexcept { return spk_playing_.load(std::memory_order_acquire); }

private:
    void CaptureThreadMain();
    void RenderThreadMain();

    std::mutex lifecycle_mutex_;
    AudioClient* audio_client_ = nullptr;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> mic_capturing_{false};
    std::atomic<bool> spk_playing_{false};
    std::thread capture_thread_;
    std::thread render_thread_;
};

}  // namespace mac_mirror
#endif
