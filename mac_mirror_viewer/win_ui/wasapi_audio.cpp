#include "wasapi_audio.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace mac_mirror {

namespace {

// Self-contained WASAPI GUIDs so MinGW-w64 and MSVC link cleanly without INITGUID collisions.
constexpr GUID kClsidMMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
constexpr GUID kIidIMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
constexpr GUID kIidIAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
constexpr GUID kIidIAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};
constexpr GUID kIidIAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
constexpr GUID kSubtypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

constexpr REFERENCE_TIME kRefTimePerMs = 10000;

template <typename T>
void SafeRelease(T** ptr) noexcept {
    if (ptr && *ptr) {
        (*ptr)->Release();
        *ptr = nullptr;
    }
}

bool IsFloatFormat(const WAVEFORMATEX* fmt) noexcept {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) {
        return true;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return (std::memcmp(&ext->SubFormat, &kSubtypeIeeeFloat, sizeof(GUID)) == 0) &&
               fmt->wBitsPerSample == 32;
    }
    return false;
}

bool IsPcm16Format(const WAVEFORMATEX* fmt) noexcept {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16) {
        return true;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return (std::memcmp(&ext->SubFormat, &kSubtypePcm, sizeof(GUID)) == 0) &&
               fmt->wBitsPerSample == 16;
    }
    return false;
}

void SleepInterruptible(const std::atomic<bool>& stop_flag, uint32_t total_ms) noexcept {
    uint32_t elapsed = 0;
    while (elapsed < total_ms && !stop_flag.load(std::memory_order_acquire)) {
        const uint32_t step = std::min<uint32_t>(20u, total_ms - elapsed);
        Sleep(step);
        elapsed += step;
    }
}

}  // namespace

WasapiAudioEngine::~WasapiAudioEngine() {
    Stop();
}

void WasapiAudioEngine::Start(AudioClient* audio_client) {
    Stop();
    if (!audio_client) return;
    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    audio_client_ = audio_client;
    stop_requested_.store(false, std::memory_order_release);
    capture_thread_ = std::thread(&WasapiAudioEngine::CaptureThreadMain, this);
    render_thread_ = std::thread(&WasapiAudioEngine::RenderThreadMain, this);
}

void WasapiAudioEngine::Stop() {
    stop_requested_.store(true, std::memory_order_release);
    std::thread cap_join;
    std::thread ren_join;
    {
        std::lock_guard<std::mutex> lk(lifecycle_mutex_);
        if (capture_thread_.joinable()) cap_join = std::move(capture_thread_);
        if (render_thread_.joinable()) ren_join = std::move(render_thread_);
    }
    if (cap_join.joinable()) cap_join.join();
    if (ren_join.joinable()) ren_join.join();
    mic_capturing_.store(false, std::memory_order_release);
    spk_playing_.store(false, std::memory_order_release);
    audio_client_ = nullptr;
}

void WasapiAudioEngine::CaptureThreadMain() {
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool co_init = SUCCEEDED(co_hr);

    std::vector<int16_t> mono_48k;
    mono_48k.reserve(2048);

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (!audio_client_ || !audio_client_->ShouldCaptureMic()) {
            mic_capturing_.store(false, std::memory_order_release);
            SleepInterruptible(stop_requested_, 40u);
            continue;
        }

        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* client = nullptr;
        IAudioCaptureClient* capture = nullptr;
        WAVEFORMATEX* mix_fmt = nullptr;

        HRESULT hr = CoCreateInstance(
            kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL, kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator));
        if (SUCCEEDED(hr) && enumerator) {
            hr = enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device);
            if (FAILED(hr) || !device) {
                hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
            }
        }
        if (SUCCEEDED(hr) && device) {
            hr = device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetMixFormat(&mix_fmt);
        }
        if (SUCCEEDED(hr) && client && mix_fmt) {
            const bool is_float = IsFloatFormat(mix_fmt);
            const bool is_pcm16 = IsPcm16Format(mix_fmt);
            if (!is_float && !is_pcm16) {
                hr = E_FAIL;
            } else {
                hr = client->Initialize(
                    AUDCLNT_SHAREMODE_SHARED, 0, 40 * kRefTimePerMs, 0, mix_fmt, nullptr);
            }
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetService(kIidIAudioCaptureClient, reinterpret_cast<void**>(&capture));
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->Start();
        }

        if (FAILED(hr) || !capture || !mix_fmt) {
            if (mix_fmt) CoTaskMemFree(mix_fmt);
            SafeRelease(&capture);
            SafeRelease(&client);
            SafeRelease(&device);
            SafeRelease(&enumerator);
            mic_capturing_.store(false, std::memory_order_release);
            // Retry slowly if PC has no microphone attached or access is denied.
            SleepInterruptible(stop_requested_, 1000u);
            continue;
        }

        const uint32_t src_rate = mix_fmt->nSamplesPerSec;
        const uint16_t src_ch = mix_fmt->nChannels;
        const bool is_float = IsFloatFormat(mix_fmt);

        audio_client_->ResetMicCaptureBuffer();
        mic_capturing_.store(true, std::memory_order_release);

        while (!stop_requested_.load(std::memory_order_acquire) && audio_client_->ShouldCaptureMic()) {
            UINT32 pkt_frames = 0;
            hr = capture->GetNextPacketSize(&pkt_frames);
            if (FAILED(hr)) {
                break;
            }
            if (pkt_frames == 0) {
                Sleep(8);
                continue;
            }
            while (pkt_frames > 0 && !stop_requested_.load(std::memory_order_acquire) &&
                   audio_client_->ShouldCaptureMic()) {
                BYTE* data = nullptr;
                UINT32 frames_avail = 0;
                DWORD flags = 0;
                hr = capture->GetBuffer(&data, &frames_avail, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    break;
                }
                if (frames_avail > 0) {
                    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                        const size_t out_n = static_cast<size_t>(std::llround(
                            static_cast<double>(frames_avail) * static_cast<double>(audio_proto::kSampleRate) /
                            static_cast<double>(std::max<uint32_t>(1u, src_rate))));
                        if (out_n > 0) {
                            mono_48k.assign(out_n, 0);
                            audio_client_->SendMicPcm16(mono_48k.data(), mono_48k.size());
                        }
                    } else if (is_float) {
                        audio_proto::ConvertFloatToMono48kPcm16(
                            reinterpret_cast<const float*>(data), frames_avail, src_rate, src_ch, &mono_48k);
                        if (!mono_48k.empty()) {
                            audio_client_->SendMicPcm16(mono_48k.data(), mono_48k.size());
                        }
                    } else {
                        audio_proto::ConvertPcm16ToMono48kPcm16(
                            reinterpret_cast<const int16_t*>(data), frames_avail, src_rate, src_ch, &mono_48k);
                        if (!mono_48k.empty()) {
                            audio_client_->SendMicPcm16(mono_48k.data(), mono_48k.size());
                        }
                    }
                }
                capture->ReleaseBuffer(frames_avail);
                hr = capture->GetNextPacketSize(&pkt_frames);
                if (FAILED(hr)) {
                    break;
                }
            }
            if (FAILED(hr)) {
                break;
            }
        }

        mic_capturing_.store(false, std::memory_order_release);
        audio_client_->ResetMicCaptureBuffer();
        client->Stop();
        CoTaskMemFree(mix_fmt);
        SafeRelease(&capture);
        SafeRelease(&client);
        SafeRelease(&device);
        SafeRelease(&enumerator);

        if (FAILED(hr)) {
            SleepInterruptible(stop_requested_, 400u);
        }
    }

    if (co_init) {
        CoUninitialize();
    }
}

void WasapiAudioEngine::RenderThreadMain() {
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool co_init = SUCCEEDED(co_hr);

    std::vector<int16_t> stereo_48k;
    std::vector<float> render_float;
    stereo_48k.reserve(4096 * 2u);
    render_float.reserve(4096 * 2u);

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (!audio_client_ || !audio_client_->IsConnected() || !audio_client_->IsSpeakerEnabled()) {
            spk_playing_.store(false, std::memory_order_release);
            SleepInterruptible(stop_requested_, 40u);
            continue;
        }

        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* client = nullptr;
        IAudioRenderClient* render = nullptr;
        WAVEFORMATEX* mix_fmt = nullptr;
        UINT32 buf_frames = 0;

        HRESULT hr = CoCreateInstance(
            kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL, kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator));
        if (SUCCEEDED(hr) && enumerator) {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        }
        if (SUCCEEDED(hr) && device) {
            hr = device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetMixFormat(&mix_fmt);
        }
        if (SUCCEEDED(hr) && client && mix_fmt) {
            const bool is_float = IsFloatFormat(mix_fmt);
            const bool is_pcm16 = IsPcm16Format(mix_fmt);
            if (!is_float && !is_pcm16) {
                hr = E_FAIL;
            } else {
                hr = client->Initialize(
                    AUDCLNT_SHAREMODE_SHARED, 0, 60 * kRefTimePerMs, 0, mix_fmt, nullptr);
            }
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetBufferSize(&buf_frames);
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetService(kIidIAudioRenderClient, reinterpret_cast<void**>(&render));
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->Start();
        }

        if (FAILED(hr) || !render || !mix_fmt || buf_frames == 0) {
            if (mix_fmt) CoTaskMemFree(mix_fmt);
            SafeRelease(&render);
            SafeRelease(&client);
            SafeRelease(&device);
            SafeRelease(&enumerator);
            spk_playing_.store(false, std::memory_order_release);
            // Retry slowly on headless machines / VMs with no audio output device.
            SleepInterruptible(stop_requested_, 1000u);
            continue;
        }

        const uint32_t dst_rate = mix_fmt->nSamplesPerSec;
        const uint16_t dst_ch = mix_fmt->nChannels;
        const bool is_float = IsFloatFormat(mix_fmt);
        double src_frac_accum = 0.0;

        while (!stop_requested_.load(std::memory_order_acquire) &&
               audio_client_->IsConnected() && audio_client_->IsSpeakerEnabled()) {
            UINT32 padding = 0;
            hr = client->GetCurrentPadding(&padding);
            if (FAILED(hr)) {
                break;
            }
            const UINT32 avail = (padding < buf_frames) ? (buf_frames - padding) : 0;
            // Keep ~30 ms max buffered in WASAPI so end-to-end audio latency stays crisp.
            const UINT32 target_pad = std::max<UINT32>(1u, (dst_rate * 30u) / 1000u);
            if (avail == 0 || padding >= target_pad) {
                Sleep(6);
                continue;
            }
            const UINT32 write_frames = std::min<UINT32>(avail, target_pad - padding);
            if (write_frames == 0) {
                Sleep(6);
                continue;
            }

            BYTE* dst_bytes = nullptr;
            hr = render->GetBuffer(write_frames, &dst_bytes);
            if (FAILED(hr) || !dst_bytes) {
                break;
            }

            size_t src_frames_needed = write_frames;
            if (dst_rate != audio_proto::kSampleRate) {
                const double exact = (static_cast<double>(write_frames) * static_cast<double>(audio_proto::kSampleRate)) /
                                     static_cast<double>(dst_rate) + src_frac_accum;
                src_frames_needed = static_cast<size_t>(std::floor(exact));
                src_frac_accum = exact - static_cast<double>(src_frames_needed);
                if (src_frames_needed == 0) src_frames_needed = 1;
            }

            stereo_48k.resize(src_frames_needed * audio_proto::kSpeakerChannels);
            const size_t popped = audio_client_->PopSpeakerPcm16(stereo_48k.data(), src_frames_needed);
            spk_playing_.store(popped > 0, std::memory_order_release);

            if (popped == 0) {
                render->ReleaseBuffer(write_frames, AUDCLNT_BUFFERFLAGS_SILENT);
            } else {
                audio_proto::ConvertStereo48kPcm16ToFloat(
                    stereo_48k.data(), src_frames_needed, dst_rate, dst_ch, &render_float);

                const size_t total_samples = static_cast<size_t>(write_frames) * static_cast<size_t>(dst_ch);
                if (render_float.size() < total_samples) {
                    render_float.resize(total_samples, 0.0f);
                }

                if (is_float) {
                    std::memcpy(dst_bytes, render_float.data(), total_samples * sizeof(float));
                } else {
                    auto* dst_i16 = reinterpret_cast<int16_t*>(dst_bytes);
                    for (size_t i = 0; i < total_samples; ++i) {
                        const float s = std::clamp(render_float[i], -1.0f, 1.0f);
                        dst_i16[i] = static_cast<int16_t>(s * 32767.0f);
                    }
                }
                render->ReleaseBuffer(write_frames, 0);
            }
        }

        spk_playing_.store(false, std::memory_order_release);
        client->Stop();
        CoTaskMemFree(mix_fmt);
        SafeRelease(&render);
        SafeRelease(&client);
        SafeRelease(&device);
        SafeRelease(&enumerator);

        if (FAILED(hr)) {
            SleepInterruptible(stop_requested_, 400u);
        }
    }

    if (co_init) {
        CoUninitialize();
    }
}

}  // namespace mac_mirror
#endif
