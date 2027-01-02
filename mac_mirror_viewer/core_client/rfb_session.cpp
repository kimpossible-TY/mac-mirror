#include "mirror_perf.h"
#include "../include/rfb_session.h"

#include "rfb_adaptive.h"
#include "rfb_crypto.h"
#include "rfb_decoder.h"
#include "rfb_key_queue.h"
#include "rfb_transport.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "video_surface.h"

namespace mac_mirror {

namespace {

constexpr uint16_t ReadBE16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) |
                                 static_cast<uint16_t>(p[1]));
}

constexpr uint32_t ReadBE32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

constexpr int32_t ReadBES32(const uint8_t* p) noexcept {
    return static_cast<int32_t>(ReadBE32(p));
}

inline void WriteBE16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline void WriteBE32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

bool ParseRfbVersionBanner(const char banner[12], int* out_major, int* out_minor) noexcept {
    if (std::memcmp(banner, "RFB ", 4) != 0 || banner[7] != '.' || banner[11] != '\n') {
        return false;
    }
    auto parse3 = [](const char* s, int* out) -> bool {
        if (s[0] < '0' || s[0] > '9' ||
            s[1] < '0' || s[1] > '9' ||
            s[2] < '0' || s[2] > '9') {
            return false;
        }
        *out = (s[0] - '0') * 100 + (s[1] - '0') * 10 + (s[2] - '0');
        return true;
    };
    return parse3(banner + 4, out_major) && parse3(banner + 8, out_minor);
}

class RfbSessionImpl final : public RfbSession {
public:
    RfbSessionImpl() = default;
    ~RfbSessionImpl() override {
        Stop();
    }

    bool Start(const ConnectionConfig& config, SessionCallbacks callbacks) override {
        Stop();

        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            config_ = config;
            callbacks_ = std::move(callbacks);
            stop_requested_.store(false, std::memory_order_release);
            state_.store(SessionState::Connecting, std::memory_order_release);

            uint8_t init_bpp = (config_.initial_quality == QualityMode::Turbo) ? 16 : 32;
            active_bpp_.store(init_bpp, std::memory_order_relaxed);
            fb_width_.store(0, std::memory_order_relaxed);
            fb_height_.store(0, std::memory_order_relaxed);

            {
                std::lock_guard<std::mutex> qlock(ctrl_mutex_);
                adaptive_ = AdaptiveQualityController(config_.initial_quality);
                visible_request_ = {};
            }
            {
                std::lock_guard<std::mutex> klock(key_mutex_);
                key_queue_.Clear();
                lang_toggle_fns_.clear();
            }

            worker_ = std::thread(&RfbSessionImpl::WorkerMain, this);
            key_worker_ = std::thread(&RfbSessionImpl::KeySenderMain, this);
        }
        return true;
    }

    void Stop() override {
        stop_requested_.store(true, std::memory_order_release);
        key_cv_.notify_all();
        transport_.Abort();

        std::thread to_join;
        std::thread key_to_join;
        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            if (worker_.joinable()) {
                to_join = std::move(worker_);
            }
            if (key_worker_.joinable()) {
                key_to_join = std::move(key_worker_);
            }
        }
        if (to_join.joinable()) {
            if (to_join.get_id() == std::this_thread::get_id()) {
                to_join.detach();
            } else {
                to_join.join();
            }
        }
        if (key_to_join.joinable()) {
            if (key_to_join.get_id() == std::this_thread::get_id()) {
                key_to_join.detach();
            } else {
                key_to_join.join();
            }
        }
        {
            std::lock_guard<std::mutex> klock(key_mutex_);
            key_queue_.Clear();
            lang_toggle_fns_.clear();
        }
        transport_.Close();
        if (state_.load(std::memory_order_acquire) != SessionState::Error) {
            state_.store(SessionState::Disconnected, std::memory_order_release);
        }
    }

    SessionState GetState() const noexcept override {
        return state_.load(std::memory_order_acquire);
    }

    uint64_t GetFrameGeneration() const noexcept override {
        return frame_generation_.load(std::memory_order_acquire);
    }

    FramebufferLock LockFramebuffer(std::vector<Rect>* out_dirty_rects,
                                    bool* out_resized) override {
        FramebufferLock fb_lock;
        fb_lock.lock = std::unique_lock<std::mutex>(fb_mutex_);
        fb_lock.pixels_bgra = video_pixels_.empty() ? decoder_.PixelsBgra() : video_pixels_.data();
        fb_lock.width = decoder_.Width();
        fb_lock.height = decoder_.Height();
        fb_lock.stride_bytes = decoder_.StrideBytes();
        fb_lock.generation = frame_generation_.load(std::memory_order_relaxed);

        if (out_dirty_rects) {
            out_dirty_rects->clear();
            out_dirty_rects->swap(dirty_rects_);
        }
        if (out_resized) {
            *out_resized = fb_resized_;
            fb_resized_ = false;
        }
        return fb_lock;
    }

    uint64_t GetCursorGeneration() const noexcept override {
        return cursor_generation_.load(std::memory_order_acquire);
    }

    CursorState GetCursorState() const override {
        std::lock_guard<std::mutex> lock(cursor_mutex_);
        return cursor_state_;
    }

    void SendPointerEvent(uint16_t x, uint16_t y, uint8_t button_mask) override {
        if (config_.view_only || GetState() != SessionState::Connected) {
            return;
        }
        uint32_t w = fb_width_.load(std::memory_order_relaxed);
        uint32_t h = fb_height_.load(std::memory_order_relaxed);
        if (w > 0 && x >= w) x = static_cast<uint16_t>(w - 1);
        if (h > 0 && y >= h) y = static_cast<uint16_t>(h - 1);

        std::optional<PointerSample> immediate;
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            immediate = adaptive_.OnPointerInput(
                AdaptiveQualityController::Clock::now(), x, y, button_mask);
        }
        if (immediate.has_value()) {
            MarkInputActivity();
            SendWirePointerEvent(immediate->x, immediate->y, immediate->button_mask);
        }
    }

    void SendWheelEvent(uint16_t x,
                        uint16_t y,
                        int32_t steps_vertical,
                        int32_t steps_horizontal,
                        uint8_t current_button_mask) override {
        if (config_.view_only || GetState() != SessionState::Connected) {
            return;
        }
        if (steps_vertical == 0 && steps_horizontal == 0) {
            return;
        }

        uint32_t w = fb_width_.load(std::memory_order_relaxed);
        uint32_t h = fb_height_.load(std::memory_order_relaxed);
        if (w > 0 && x >= w) x = static_cast<uint16_t>(w - 1);
        if (h > 0 && y >= h) y = static_cast<uint16_t>(h - 1);

        std::optional<WheelStep> immediate;
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            immediate = adaptive_.OnWheelInput(
                AdaptiveQualityController::Clock::now(),
                x,
                y,
                steps_vertical,
                steps_horizontal,
                current_button_mask);
        }
        if (immediate.has_value()) {
            MarkInputActivity();
            SendWireWheelStep(*immediate);
        }
    }

    void SendKeyEvent(uint32_t keysym, bool down) override {
        if (config_.view_only || GetState() != SessionState::Connected) {
            return;
        }
        MarkInputActivity();
        {
            std::lock_guard<std::mutex> lock(key_mutex_);
            key_queue_.EnqueueRaw(keysym, down, RfbKeyQueue::Clock::now());
        }
        key_cv_.notify_one();
    }

    void EnqueueKeyTap(uint32_t keysym,
                       uint32_t group_id,
                       bool cancellable,
                       uint32_t hold_ms) override {
        if (config_.view_only || GetState() != SessionState::Connected) {
            return;
        }
        MarkInputActivity();
        {
            std::lock_guard<std::mutex> lock(key_mutex_);
            key_queue_.EnqueueTap(keysym, group_id, cancellable, hold_ms, RfbKeyQueue::Clock::now());
        }
        key_cv_.notify_one();
    }

    void EnqueueLanguageToggle(std::function<bool()> fast_toggle_fn) override {
        if (config_.view_only || GetState() != SessionState::Connected) {
            return;
        }
        MarkInputActivity();
        {
            std::lock_guard<std::mutex> lock(key_mutex_);
            lang_toggle_fns_.push_back(std::move(fast_toggle_fn));
            key_queue_.EnqueueLanguageToggle(RfbKeyQueue::Clock::now());
        }
        key_cv_.notify_one();
    }

    bool TryCancelPendingKeyInGroup(uint32_t group_id) override {
        std::lock_guard<std::mutex> lock(key_mutex_);
        return key_queue_.TryCancelTailInGroup(group_id);
    }

    void EnqueueSyncDelay(uint32_t delay_ms) override {
        if (config_.view_only || GetState() != SessionState::Connected || delay_ms == 0) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(key_mutex_);
            key_queue_.EnqueueBarrierDelay(delay_ms, RfbKeyQueue::Clock::now());
        }
        key_cv_.notify_one();
    }

    void FlushPendingKeys() override {
        {
            std::lock_guard<std::mutex> lock(key_mutex_);
            key_queue_.FlushHoldTimers(RfbKeyQueue::Clock::now());
        }
        key_cv_.notify_one();
    }

    size_t GetPendingKeyCount() const noexcept override {
        std::lock_guard<std::mutex> lock(key_mutex_);
        return key_queue_.PendingCount();
    }

    uint64_t GetKeyQueueIdleMs() const noexcept override {
        std::lock_guard<std::mutex> lock(key_mutex_);
        if (!key_queue_.Empty() || !key_queue_.HasLastSent()) {
            return 0u;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            RfbKeyQueue::Clock::now() - key_queue_.LastSentTime());
        return elapsed.count() > 0 ? static_cast<uint64_t>(elapsed.count()) : 0u;
    }

    void SendClientCutText(const std::string& text) override {
        if (config_.view_only || GetState() != SessionState::Connected) {
            return;
        }
        if (text.size() > 1024u * 1024u) {
            return;
        }
        std::vector<uint8_t> pkt(8u + text.size(), 0u);
        pkt[0] = 6u;  // ClientCutText
        WriteBE32(pkt.data() + 4, static_cast<uint32_t>(text.size()));
        if (!text.empty()) {
            std::memcpy(pkt.data() + 8, text.data(), text.size());
        }
        transport_.SendAll(pkt.data(), pkt.size());
    }

    void SetQualityMode(QualityMode mode) override {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        adaptive_.SetQualityMode(mode, AdaptiveQualityController::Clock::now());
    }

    QualityMode GetQualityMode() const noexcept override {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        return adaptive_.GetQualityMode();
    }

    void RequestFullRefresh() override {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        adaptive_.RequestFullRefresh();
    }

    void RequestVisibleRefresh(Rect bounds) override {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        visible_request_ = bounds;
        visible_deadline_ = AdaptiveQualityController::Clock::now() + std::chrono::milliseconds(1200);
    }

    void SetUpdateRegion(Rect region) override {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        if (update_region_.x == region.x && update_region_.y == region.y &&
            update_region_.w == region.w && update_region_.h == region.h) {
            return;
        }
        update_region_ = region;
        visible_request_ = {};
        adaptive_.RequestFullRefresh();
    }

    Rect GetUpdateRegion() const noexcept override {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        return update_region_;
    }

    SessionStats GetStats() const noexcept override {
        SessionStats stats{};
        stats.state = GetState();
        stats.active_bpp = active_bpp_.load(std::memory_order_relaxed);
        stats.fb_width = fb_width_.load(std::memory_order_relaxed);
        stats.fb_height = fb_height_.load(std::memory_order_relaxed);
        stats.bytes_received = transport_.GetBytesReceived();
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            auto now = AdaptiveQualityController::Clock::now();
            stats.quality_mode = adaptive_.GetQualityMode();
            stats.fps = adaptive_.GetFps(now);
            stats.rtt_ms = adaptive_.GetRttMs();
            stats.frames_received = adaptive_.GetFramesReceived();
            if (!video_times_.empty()) {
                stats.video_active = true;
                stats.frames_received = video_count_;
                stats.fps = std::count_if(video_times_.begin(),video_times_.end(),
                    [now](auto t) { return now-t < std::chrono::seconds(1); });
            }
        }
        return stats;
    }

private:
    struct HandshakeInfo {
        std::string server_banner;
        int negotiated_minor = 8;
        std::vector<uint8_t> security_types;
    };

    void UpdateState(SessionState s, const std::string& status_text) {
        state_.store(s, std::memory_order_release);
        if (callbacks_.on_state_changed && !stop_requested_.load(std::memory_order_acquire)) {
            callbacks_.on_state_changed(s, status_text);
        }
    }

    void ReportError(const std::string& message, bool is_auth_failure) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            state_.store(SessionState::Disconnected, std::memory_order_release);
            return;
        }
        state_.store(SessionState::Error, std::memory_order_release);
        if (callbacks_.on_state_changed) {
            callbacks_.on_state_changed(SessionState::Error, message);
        }
        if (callbacks_.on_error) {
            callbacks_.on_error(message, is_auth_failure);
        }
    }

    bool SendWirePointerEvent(uint16_t x, uint16_t y, uint8_t mask) {
        uint8_t pkt[6] = {5u, mask, 0, 0, 0, 0};
        WriteBE16(pkt + 2, x);
        WriteBE16(pkt + 4, y);
        return transport_.SendAll(pkt, sizeof(pkt));
    }

    bool SendWireWheelStep(const WheelStep& step) {
        const uint8_t base_mask = static_cast<uint8_t>(step.button_mask & 0x07u);
        // Up to kMaxWheelBatchClicks (4) clicks per axis * 2 axes * 12 bytes/click = 96 bytes max
        uint8_t batch[96];
        size_t len = 0;

        auto append_clicks = [&](int8_t dir_count, uint8_t pos_bit, uint8_t neg_bit) {
            if (dir_count == 0) return;
            const uint8_t wheel_bit = (dir_count > 0) ? pos_bit : neg_bit;
            const int count = std::min<int>(std::abs(static_cast<int>(dir_count)),
                                            AdaptiveQualityController::kMaxWheelBatchClicks);
            for (int i = 0; i < count && (len + 12u <= sizeof(batch)); ++i) {
                batch[len + 0] = 5u;
                batch[len + 1] = static_cast<uint8_t>(base_mask | wheel_bit);
                WriteBE16(batch + len + 2, step.x);
                WriteBE16(batch + len + 4, step.y);
                len += 6;

                batch[len + 0] = 5u;
                batch[len + 1] = base_mask;
                WriteBE16(batch + len + 2, step.x);
                WriteBE16(batch + len + 4, step.y);
                len += 6;
            }
        };

        append_clicks(step.dv, rfb_button::kWheelUp, rfb_button::kWheelDown);
        append_clicks(step.dh, rfb_button::kWheelRight, rfb_button::kWheelLeft);
        if (len == 0) return true;
        if (!transport_.SendAll(batch, len)) return false;
        last_wheel_ms_.store(SteadyMillis(), std::memory_order_release);
        return true;
    }

    bool SendWireSetPixelFormat(const RfbPixelFormat& pf, std::string* err) {
        uint8_t pkt[20];
        std::memset(pkt, 0, sizeof(pkt));
        pkt[0] = 0u;  // SetPixelFormat
        pf.Serialize(pkt + 4);
        return transport_.SendAll(pkt, sizeof(pkt), err);
    }

    bool SendWireSetEncodings(std::string* err) {
        // RFC 6143 §7.5.2: list CopyRect first so servers prefer 4-byte region copies
        // for scrolling code/documents over re-encoding pixel strips.
        static constexpr int32_t kEncodings[] = {
            rfb_encoding::kCopyRect,
            rfb_encoding::kZlib,
            rfb_encoding::kZRLE,
            -250,  // RFB compression level 6 hint, ignored by unsupported servers.
            rfb_encoding::kHextile,
            rfb_encoding::kRaw,
            rfb_encoding::kCursor,
            rfb_encoding::kDesktopSize,
        };
        constexpr uint16_t kCount = static_cast<uint16_t>(sizeof(kEncodings) / sizeof(kEncodings[0]));
        std::vector<uint8_t> pkt(4u + kCount * 4u, 0u);
        pkt[0] = 2u;  // SetEncodings
        WriteBE16(pkt.data() + 2, kCount);
        for (uint16_t i = 0; i < kCount; ++i) {
            WriteBE32(pkt.data() + 4 + i * 4, static_cast<uint32_t>(kEncodings[i]));
        }
        return transport_.SendAll(pkt.data(), pkt.size(), err);
    }

    bool SendWireFramebufferUpdateRequest(bool incremental,
                                          uint16_t x,
                                          uint16_t y,
                                          uint16_t w,
                                          uint16_t h,
                                          std::string* err) {
        uint8_t pkt[10];
        pkt[0] = 3u;  // FramebufferUpdateRequest
        pkt[1] = incremental ? 1u : 0u;
        WriteBE16(pkt + 2, x);
        WriteBE16(pkt + 4, y);
        WriteBE16(pkt + 6, w);
        WriteBE16(pkt + 8, h);
        return transport_.SendAll(pkt, sizeof(pkt), err);
    }

    std::string ReadServerReasonString() {
        uint8_t len_buf[4];
        if (!transport_.ReadExact(len_buf, 4)) {
            return {};
        }
        uint32_t rlen = ReadBE32(len_buf);
        if (rlen == 0 || rlen > 4096u) {
            return {};
        }
        std::string reason(rlen, '\0');
        if (!transport_.ReadExact(&reason[0], rlen)) {
            return {};
        }
        return reason;
    }

    bool ConnectAndNegotiateSecurityList(HandshakeInfo* out_info, std::string* err) {
        if (!transport_.Connect(config_.host, config_.port, config_.socks5_proxy, 12000, err)) {
            return false;
        }

        char server_ver[12];
        if (!transport_.ReadExact(server_ver, 12, err)) {
            return false;
        }

        int srv_major = 0;
        int srv_minor = 0;
        if (!ParseRfbVersionBanner(server_ver, &srv_major, &srv_minor)) {
            if (err) *err = "Invalid RFB server version banner";
            return false;
        }
        out_info->server_banner.assign(server_ver, 11);

        // macOS screensharingd advertises "RFB 003.889\n"; per RFC 6143 §7.1.1,
        // clients negotiate "RFB 003.008\n" so standard RFB 3.8 framing + SecurityType 30 apply.
        const char* client_ver = "RFB 003.008\n";
        out_info->negotiated_minor = 8;
        if (srv_major == 3 && srv_minor < 3) {
            if (err) *err = "Unsupported legacy RFB server version (< 3.3)";
            return false;
        } else if (srv_major == 3 && srv_minor < 7) {
            client_ver = "RFB 003.003\n";
            out_info->negotiated_minor = 3;
        } else if (srv_major == 3 && srv_minor == 7) {
            client_ver = "RFB 003.007\n";
            out_info->negotiated_minor = 7;
        }

        if (!transport_.SendAll(client_ver, 12, err)) {
            return false;
        }

        out_info->security_types.clear();
        if (out_info->negotiated_minor >= 7) {
            uint8_t count = 0;
            if (!transport_.ReadExact(&count, 1, err)) {
                return false;
            }
            if (count == 0) {
                std::string reason = ReadServerReasonString();
                if (err) {
                    *err = reason.empty() ? "VNC server rejected connection" : reason;
                }
                return false;
            }
            out_info->security_types.resize(count);
            if (!transport_.ReadExact(out_info->security_types.data(), count, err)) {
                return false;
            }
        } else {
            uint8_t sec32[4];
            if (!transport_.ReadExact(sec32, 4, err)) {
                return false;
            }
            uint32_t st = ReadBE32(sec32);
            if (st == 0) {
                std::string reason = ReadServerReasonString();
                if (err) {
                    *err = reason.empty() ? "VNC server rejected connection" : reason;
                }
                return false;
            }
            out_info->security_types.push_back(static_cast<uint8_t>(st & 0xFFu));
        }
        return true;
    }

    bool PerformSelectedAuth(uint8_t chosen_sec,
                             int negotiated_minor,
                             const AuthCredentials& creds,
                             bool* out_challenge_io_failed,
                             std::string* err) {
        *out_challenge_io_failed = false;

        if (negotiated_minor >= 7) {
            if (!transport_.SendAll(&chosen_sec, 1, err)) {
                *out_challenge_io_failed = true;
                return false;
            }
        }

        if (chosen_sec == 1u) {
            // SecurityType 1: None
            if (negotiated_minor >= 8) {
                uint8_t res_buf[4];
                if (!transport_.ReadExact(res_buf, 4, err)) return false;
                if (ReadBE32(res_buf) != 0) {
                    std::string reason = ReadServerReasonString();
                    if (err) *err = reason.empty() ? "Server rejected unauthenticated login" : reason;
                    return false;
                }
            }
            return true;
        }

        if (chosen_sec == 30u) {
            // SecurityType 30: Apple Remote Desktop Diffie-Hellman
            uint8_t dh_hdr[4];
            if (!transport_.ReadExact(dh_hdr, 4, err)) {
                *out_challenge_io_failed = true;
                return false;
            }
            uint16_t generator = ReadBE16(dh_hdr);
            uint16_t key_size = ReadBE16(dh_hdr + 2);
            if (key_size < 16 || key_size > 2048) {
                if (err) *err = "Invalid Apple DH key length from server: " + std::to_string(key_size);
                return false;
            }

            std::vector<uint8_t> prime(key_size);
            std::vector<uint8_t> server_pub(key_size);
            if (!transport_.ReadExact(prime.data(), key_size, err) ||
                !transport_.ReadExact(server_pub.data(), key_size, err)) {
                *out_challenge_io_failed = true;
                return false;
            }

            std::vector<uint8_t> reply_pkt;
            if (!BuildAppleDhResponse(generator, key_size, prime.data(), server_pub.data(),
                                      creds.username, creds.password, &reply_pkt, err)) {
                return false;
            }

            bool send_ok = transport_.SendAll(reply_pkt.data(), reply_pkt.size(), err);
            SecureZeroBuffer(reply_pkt.data(), reply_pkt.size());
            if (!send_ok) {
                return false;
            }
        } else if (chosen_sec == 2u) {
            // SecurityType 2: Standard VncAuth (16-byte DES challenge)
            uint8_t challenge[16];
            if (!transport_.ReadExact(challenge, 16, err)) {
                *out_challenge_io_failed = true;
                return false;
            }
            uint8_t response[16];
            if (!EncryptVncAuthChallenge(challenge, creds.password, response)) {
                if (err) *err = "VncAuth DES encryption failed";
                return false;
            }
            bool send_ok = transport_.SendAll(response, 16, err);
            SecureZeroBuffer(response, sizeof(response));
            if (!send_ok) {
                return false;
            }
        } else {
            if (err) *err = "Unsupported RFB security type " + std::to_string(chosen_sec);
            return false;
        }

        // Read 32-bit SecurityResult
        uint8_t sec_res_buf[4];
        if (!transport_.ReadExact(sec_res_buf, 4, err)) {
            if (err) *err = "Authentication rejected by remote Mac (connection closed)";
            return false;
        }
        uint32_t sec_status = ReadBE32(sec_res_buf);
        if (sec_status != 0) {
            std::string reason;
            if (negotiated_minor >= 8) {
                reason = ReadServerReasonString();
            }
            if (err) {
                *err = reason.empty() ? "Invalid Mac username or password" : reason;
            }
            return false;
        }
        return true;
    }

    void WorkerMain() {
        UpdateState(SessionState::Connecting,
                    config_.socks5_proxy.empty()
                        ? ("Connecting to " + config_.host + ":" + std::to_string(config_.port))
                        : ("Connecting via SOCKS5 " + config_.socks5_proxy + " -> " +
                           config_.host + ":" + std::to_string(config_.port)));

        HandshakeInfo hs{};
        std::string err;
        if (!ConnectAndNegotiateSecurityList(&hs, &err)) {
            ReportError(err.empty() ? "Connection failed" : err, false);
            return;
        }

        auto has_sec = [&](uint8_t t) -> bool {
            return std::find(hs.security_types.begin(), hs.security_types.end(), t) !=
                   hs.security_types.end();
        };

        bool has_none = has_sec(1u);
        bool has_apple_dh = has_sec(30u);
        bool has_vnc_auth = has_sec(2u);

        if (!has_none && !has_apple_dh && !has_vnc_auth) {
            ReportError("Mac server offered no supported VNC security types", false);
            return;
        }

        AuthCredentials creds;
        uint8_t chosen_sec = 1u;

        if (!has_none) {
            UpdateState(SessionState::Authenticating, "Waiting for credentials");
            if (!callbacks_.on_auth_required) {
                ReportError("Authentication required by server, but no credential handler set", true);
                return;
            }

            AuthRequest req{};
            req.kind = has_apple_dh ? AuthKind::AppleDiffieHellman : AuthKind::VncPassword;
            req.server_banner = hs.server_banner;

            creds = callbacks_.on_auth_required(req);
            if (creds.cancelled || stop_requested_.load(std::memory_order_acquire)) {
                creds.Wipe();
                state_.store(SessionState::Disconnected, std::memory_order_release);
                return;
            }

            if (has_apple_dh && (!creds.username.empty() || !has_vnc_auth)) {
                chosen_sec = 30u;
            } else {
                chosen_sec = 2u;
            }
            UpdateState(SessionState::Authenticating, "Authenticating with Mac");
        }

        bool challenge_io_failed = false;
        bool auth_ok = PerformSelectedAuth(
            chosen_sec, hs.negotiated_minor, creds, &challenge_io_failed, &err);

        // If the user stayed at the Login Modal long enough for screensharingd's pre-auth
        // idle timer to close the socket, transparently re-open once and submit credentials!
        if (!auth_ok && challenge_io_failed && !has_none &&
            !stop_requested_.load(std::memory_order_acquire)) {
            HandshakeInfo retry_hs{};
            std::string retry_err;
            if (ConnectAndNegotiateSecurityList(&retry_hs, &retry_err)) {
                bool dummy_io = false;
                err.clear();
                auth_ok = PerformSelectedAuth(
                    chosen_sec, retry_hs.negotiated_minor, creds, &dummy_io, &err);
            }
        }
        creds.Wipe();

        if (!auth_ok) {
            ReportError(err.empty() ? "Authentication failed" : err, /*is_auth_failure=*/!has_none);
            return;
        }

        // ClientInit (1 byte: shared flag)
        uint8_t shared_byte = config_.shared ? 1u : 0u;
        if (!transport_.SendAll(&shared_byte, 1, &err)) {
            ReportError("Failed sending RFB ClientInit: " + err, false);
            return;
        }

        // ServerInit (24 bytes + desktop name)
        uint8_t srv_init[24];
        if (!transport_.ReadExact(srv_init, sizeof(srv_init), &err)) {
            ReportError("Failed reading RFB ServerInit: " + err, false);
            return;
        }

        uint16_t init_w = ReadBE16(srv_init);
        uint16_t init_h = ReadBE16(srv_init + 2);
        RfbPixelFormat srv_pf = RfbPixelFormat::Parse(srv_init + 4);
        uint32_t name_len = ReadBE32(srv_init + 20);
        if (name_len > 65536u) {
            ReportError("Invalid desktop name length in ServerInit", false);
            return;
        }
        std::string desktop_name(name_len, '\0');
        if (name_len > 0 && !transport_.ReadExact(&desktop_name[0], name_len, &err)) {
            ReportError("Failed reading desktop name: " + err, false);
            return;
        }

        if (!decoder_.ResetSession(init_w, init_h, srv_pf, &fb_mutex_)) {
            ReportError("Invalid initial framebuffer dimensions", false);
            return;
        }

        fb_width_.store(init_w, std::memory_order_relaxed);
        fb_height_.store(init_h, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(fb_mutex_);
            video_pixels_.clear();
            fb_resized_ = true;
            dirty_rects_.clear();
            dirty_rects_.push_back(Rect{0, 0, init_w, init_h});
        }

        if (!SendWireSetEncodings(&err)) {
            ReportError("Failed sending SetEncodings: " + err, false);
            return;
        }

        uint8_t current_bpp = (GetQualityMode() == QualityMode::Turbo) ? 16 : 32;
        RfbPixelFormat active_pf =
            (current_bpp == 16) ? RfbPixelFormat::Rgb565() : RfbPixelFormat::Bgrx8888();
        if (!SendWireSetPixelFormat(active_pf, &err)) {
            ReportError("Failed sending initial SetPixelFormat: " + err, false);
            return;
        }
        decoder_.SetPixelFormat(active_pf);
        mirror_perf::record("format",0,current_bpp);
        active_bpp_.store(current_bpp, std::memory_order_relaxed);

        UpdateState(SessionState::Connected, desktop_name);
        if (callbacks_.on_connected && !stop_requested_.load(std::memory_order_acquire)) {
            callbacks_.on_connected(init_w, init_h, desktop_name);
        }

        mirror_perf::record("size",0,init_w,init_h);
        uint16_t cur_w = init_w;
        uint16_t cur_h = init_h;
        bool fbur_in_flight = false;
        constexpr auto kActiveStallWatchdog = std::chrono::milliseconds(1500);
        constexpr auto kIdleRearmWatchdog = std::chrono::milliseconds(4000);

        {
            const Rect req = EffectiveRequestRect(cur_w, cur_h);
            if (!SendWireFramebufferUpdateRequest(false, req.x, req.y, req.w, req.h, &err)) {
                ReportError("Failed sending initial FramebufferUpdateRequest: " + err, false);
                return;
            }
        }
        fbur_in_flight = true;
        auto last_fbur_sent_time = AdaptiveQualityController::Clock::now();
        auto last_fbu_received_time = last_fbur_sent_time;
        uint32_t watchdog_nudges = 0;
        bool scroll_retry_sent = false;
        uint64_t previous_retry_ms = 0;
        uint64_t completed_ms = SteadyMillis();
        // One extra incremental request at most per completed frame, only
        // if the socket has drained. No background producer or request queue.
        bool prefetched = false;
        auto prefetch_time = last_fbur_sent_time;
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            adaptive_.CommitAppliedFormat(current_bpp, true);
            adaptive_.OnUpdateRequestSent(last_fbur_sent_time, false);
        }

        double read_ms=0, decode_ms=0;
        size_t read_bytes=0;
        auto reader_fn = [this,&read_ms,&read_bytes](void* dst, size_t len, std::string* r_err) -> bool {
            auto start=mirror_perf::Clock::now();
            bool ok=transport_.ReadExact(dst,len,r_err);
            read_ms+=mirror_perf::ms(start);
            read_bytes+=len;
            return ok;
        };

        VideoSurface surface(init_w == 1920 && init_h == 1080);
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            video_times_.clear();
            video_count_ = 0;
        }
        bool video_active = false;
        // Main RFB streaming & Adaptive Quality loop
        while (!stop_requested_.load(std::memory_order_acquire)) {
            std::optional<PointerSample> due_ptr;
            std::optional<WheelStep> due_wheel;
            QualityDecision decision{};
            bool has_pending_ptr = false;
            bool has_pending_wheel = false;
            {
                std::lock_guard<std::mutex> lock(ctrl_mutex_);
                auto now = AdaptiveQualityController::Clock::now();
                due_ptr = adaptive_.FlushPendingPointer(now);
                has_pending_ptr = adaptive_.HasPendingPointer();
                due_wheel = adaptive_.FlushPendingWheel(now);
                has_pending_wheel = adaptive_.HasPendingWheel();
                decision = adaptive_.PeekDecision(now, current_bpp);
            }

            if (due_ptr.has_value() && !config_.view_only) {
                MarkInputActivity();
                if (!SendWirePointerEvent(due_ptr->x, due_ptr->y, due_ptr->button_mask)) {
                    ReportError("Connection lost while sending pointer input", false);
                    return;
                }
            }
            if (due_wheel.has_value() && !config_.view_only) {
                MarkInputActivity();
                if (!SendWireWheelStep(*due_wheel)) {
                    ReportError("Connection lost while sending wheel input", false);
                    return;
                }
            }

            bool fresh = false;
            uint64_t sequence = 0;
            const bool live = cur_w == 1920 && cur_h == 1080 && surface.read(fresh,sequence);
            if (live && fresh) {
                uint64_t generation = 0;
                {
                    std::lock_guard<std::mutex> lock(fb_mutex_);
                    video_pixels_.swap(surface.next);
                    dirty_rects_.assign(1,Rect{0,0,cur_w,cur_h});
                    generation = frame_generation_.fetch_add(1) + 1;
                }
                {
                    std::lock_guard<std::mutex> lock(ctrl_mutex_);
                    const auto now = AdaptiveQualityController::Clock::now();
                    video_times_.push_back(now);
                    ++video_count_;
                    while (now - video_times_.front() > std::chrono::seconds(1))
                        video_times_.pop_front();
                }
                mirror_perf::record("video", generation, sequence);
                if (callbacks_.on_frame_updated) callbacks_.on_frame_updated(generation);
            }
            if (video_active && !live) {
                {
                    std::lock_guard<std::mutex> lock(fb_mutex_);
                    video_pixels_.clear();
                    fb_resized_ = true;
                }
                {
                    std::lock_guard<std::mutex> lock(ctrl_mutex_);
                    video_times_.clear();
                    adaptive_.RequestFullRefresh();
                    decision.request_full_refresh = true;
                }
                fbur_in_flight = false;
                mirror_perf::record("fallback");
            }
            video_active = live;
            if (video_active) {
                // RFB still carries input, clipboard and any outstanding final update.
            } else if (!fbur_in_flight) {
                // RFC 6143 §7.5.1 safe point: no FramebufferUpdateRequest is outstanding!
                if (decision.format_changed) {
                    RfbPixelFormat next_pf = (decision.target_bpp == 16)
                                                 ? RfbPixelFormat::Rgb565()
                                                 : RfbPixelFormat::Bgrx8888();
                    if (!SendWireSetPixelFormat(next_pf, &err)) {
                        ReportError("Connection lost sending SetPixelFormat: " + err, false);
                        return;
                    }
                    decoder_.SetPixelFormat(next_pf);
                    current_bpp = decision.target_bpp;
                    active_bpp_.store(current_bpp, std::memory_order_relaxed);
                }

                bool incremental = !decision.request_full_refresh;
                Rect req = EffectiveRequestRect(cur_w, cur_h);
                if (incremental && TakeVisibleRefresh(req)) incremental = false;
                if (!SendWireFramebufferUpdateRequest(incremental, req.x, req.y, req.w, req.h, &err)) {
                    ReportError("Connection lost sending FramebufferUpdateRequest: " + err, false);
                    return;
                }
                fbur_in_flight = true;
                last_fbur_sent_time = AdaptiveQualityController::Clock::now();
                {
                    std::lock_guard<std::mutex> lock(ctrl_mutex_);
                    adaptive_.CommitAppliedFormat(current_bpp, decision.request_full_refresh);
                    adaptive_.OnUpdateRequestSent(last_fbur_sent_time, false);
                }
            } else {
                // FBUR stall recovery watchdog:
                // Under heavy Mac CPU load, screensharingd may drop or coalesce a pipelined
                // FramebufferUpdateRequest, leaving fbur_in_flight==true forever. Re-arm the
                // server cleanly after 1.5s when user input occurred (or every 4s when idle,
                // which costs 0 bytes on a genuinely static desktop).
                const auto now = AdaptiveQualityController::Clock::now();
                const auto since_fbur = now - last_fbur_sent_time;
                const uint64_t last_in_ms = last_input_ms_.load(std::memory_order_acquire);
                const uint64_t last_fbu_ms = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        last_fbu_received_time.time_since_epoch())
                        .count());
                const bool had_input_since_fbu = (last_in_ms > last_fbu_ms);
                const auto stall_limit = had_input_since_fbu ? kActiveStallWatchdog : kIdleRearmWatchdog;

                if (since_fbur >= stall_limit) {
                    // On first nudge (or if format change is pending), send incremental=true.
                    // On repeated stalls with active user input, request a full refresh to force recovery.
                    const bool force_full =
                        had_input_since_fbu && (watchdog_nudges >= 1u) && !decision.format_changed;
                    const Rect req = EffectiveRequestRect(cur_w, cur_h);
                    if (!SendWireFramebufferUpdateRequest(!force_full, req.x, req.y, req.w, req.h, &err)) {
                        ReportError("Connection lost during stall recovery refresh: " + err, false);
                        return;
                    }
                    last_fbur_sent_time = now;
                    ++watchdog_nudges;
                }
            }

            int poll_ms = (has_pending_ptr || has_pending_wheel) ? 4 : 20;
            const auto sample_time = AdaptiveQualityController::Clock::now();
            const uint64_t wheel_age = SteadyMillis() - last_wheel_ms_.load(std::memory_order_acquire);
            const bool can_prefetch = !video_active && fbur_in_flight && !prefetched && wheel_age < 120 &&
                !decision.format_changed && !decision.request_full_refresh &&
                !scroll_retry_sent && !watchdog_nudges && GetQualityMode() == QualityMode::Turbo;
            if (can_prefetch) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    sample_time - last_fbur_sent_time).count();
                poll_ms = std::min(poll_ms, static_cast<int>(std::max<int64_t>(1, 18 - elapsed)));
            }
            if (surface.enabled()) {
                // Wake on publication instead of waiting for the next TCP poll.
                poll_ms = video_active ? 2 : 6;
                if (video_active && surface.waitForFrame(has_pending_wheel || has_pending_ptr ? 2 : 6))
                    poll_ms = 0;
            }
            int wr = transport_.WaitReadable(poll_ms, &err);
            if (wr < 0) {
                ReportError(err.empty() ? "Disconnected from Mac" : err, false);
                return;
            }
            if (wr == 0) {
                if (video_active) continue;
                if (can_prefetch && AdaptiveQualityController::Clock::now() - last_fbur_sent_time >=
                    std::chrono::milliseconds(18)) {
                    const Rect req = EffectiveRequestRect(cur_w, cur_h);
                    if (!SendWireFramebufferUpdateRequest(true, req.x, req.y, req.w, req.h, &err)) {
                        ReportError("Scroll prefetch failed: " + err, false);
                        return;
                    }
                    prefetch_time = AdaptiveQualityController::Clock::now();
                    prefetched = true;
                    mirror_perf::record("prefetch",0,mirror_perf::ms(last_fbur_sent_time));
                    continue;
                }
                // Only retry between updates on an empty socket. Never interrupt a
                // payload or change the normal full-refresh watchdog deadline.
                const auto now_ms = SteadyMillis();
                const auto wheel_ms = last_wheel_ms_.load(std::memory_order_acquire);
                if (fbur_in_flight && !scroll_retry_sent && watchdog_nudges == 0 &&
                    !decision.format_changed && !decision.request_full_refresh &&
                    wheel_ms > completed_ms && wheel_ms <= now_ms && now_ms - wheel_ms <= 160 &&
                    now_ms - completed_ms >= 100 && now_ms - previous_retry_ms >= 500 &&
                    AdaptiveQualityController::Clock::now() - last_fbur_sent_time >=
                        std::chrono::milliseconds(100)) {
                    const Rect req = EffectiveRequestRect(cur_w, cur_h);
                    if (!SendWireFramebufferUpdateRequest(true, req.x, req.y, req.w, req.h, &err)) {
                        ReportError("Scroll refresh failed: " + err, false);
                        return;
                    }
                    scroll_retry_sent = true;
                    previous_retry_ms = now_ms;
                    mirror_perf::record("retry", 0, now_ms - completed_ms);
                }
                continue;
            }

            uint8_t msg_type = 0;
            if (!transport_.ReadExact(&msg_type, 1, &err)) {
                ReportError(err.empty() ? "Disconnected from Mac" : err, false);
                return;
            }

            if (msg_type == 0u) {
                const auto header_time=mirror_perf::Clock::now();
                if (scroll_retry_sent) mirror_perf::record("after_retry",0,SteadyMillis()-previous_retry_ms);
                const double request_ms=mirror_perf::ms(last_fbur_sent_time);
                read_ms=decode_ms=0;
                read_bytes=0;
                uint64_t pixels=0;
                // FramebufferUpdate
                uint8_t fbu_hdr[3];
                if (!transport_.ReadExact(fbu_hdr, 3, &err)) {
                    ReportError("Failed reading FramebufferUpdate header: " + err, false);
                    return;
                }
                uint16_t num_rects = ReadBE16(fbu_hdr + 1);

                // Early-pipelined FramebufferUpdateRequest:
                // Once the server has started streaming this FramebufferUpdate, our previous
                // request is already satisfied on the server. Immediately dispatch the next
                // incremental request before downloading/decoding all rectangles so it travels
                // over high-RTT TCP/DERP in parallel with the current frame payload.
                // Skip pipelining whenever a SetPixelFormat change or explicit full refresh is
                // pending so RFC 6143 §7.5.1 safe-point ordering is strictly preserved.
                bool pipelined_next_fbur = false;
                AdaptiveQualityController::TimePoint pipelined_sent_time{};
                if (!stop_requested_.load(std::memory_order_acquire)) {
                    QualityDecision pipe_decision{};
                    {
                        std::lock_guard<std::mutex> qlock(ctrl_mutex_);
                        pipe_decision = adaptive_.PeekDecision(
                            AdaptiveQualityController::Clock::now(), current_bpp);
                    }
                    if (!video_active && !pipe_decision.format_changed && !pipe_decision.request_full_refresh) {
                        Rect req = EffectiveRequestRect(cur_w, cur_h);
                        const bool incremental = !TakeVisibleRefresh(req);
                        // Reuse a recent request when the next header arrives quickly.
                        // The regular stall watchdog covers coalesced requests.
                        const bool reuse = incremental && prefetched &&
                            AdaptiveQualityController::Clock::now()-prefetch_time < std::chrono::milliseconds(14);
                        if (!reuse && !SendWireFramebufferUpdateRequest(incremental, req.x, req.y, req.w, req.h, &err)) {
                            ReportError("Connection lost pipelining FramebufferUpdateRequest: " + err, false);
                            return;
                        }
                        pipelined_next_fbur = true;
                        pipelined_sent_time = reuse ? prefetch_time : AdaptiveQualityController::Clock::now();
                    }
                }

                std::vector<Rect> frame_rects;
                frame_rects.reserve(num_rects);
                bool frame_resized = false;

                for (uint16_t r = 0; r < num_rects; ++r) {
                    uint8_t rect_hdr[12];
                    if (!transport_.ReadExact(rect_hdr, 12, &err)) {
                        ReportError("Failed reading rectangle header: " + err, false);
                        return;
                    }
                    uint16_t rx = ReadBE16(rect_hdr);
                    uint16_t ry = ReadBE16(rect_hdr + 2);
                    uint16_t rw = ReadBE16(rect_hdr + 4);
                    uint16_t rh = ReadBE16(rect_hdr + 6);
                    int32_t enc = ReadBES32(rect_hdr + 8);

                    if (r == 0) mirror_perf::record("encoding",0,enc,current_bpp);
                    DecodeOutcome outcome = DecodeOutcome::PixelRectUpdated;
                    CursorState new_cursor;
                    const auto decode_start=mirror_perf::Clock::now();
                    if (!decoder_.DecodeRectangle(rx, ry, rw, rh, enc, reader_fn,
                                                  &outcome, &new_cursor, &err)) {
                        ReportError("RFB decode error: " + err, false);
                        return;
                    }

                    decode_ms+=mirror_perf::ms(decode_start);
                    if (outcome == DecodeOutcome::CursorUpdated) {
                        std::lock_guard<std::mutex> clock(cursor_mutex_);
                        uint64_t next_cgen = cursor_generation_.load(std::memory_order_relaxed) + 1u;
                        new_cursor.generation = next_cgen;
                        cursor_state_ = std::move(new_cursor);
                        cursor_generation_.store(next_cgen, std::memory_order_release);
                    } else if (outcome == DecodeOutcome::DesktopResized) {
                        mirror_perf::record("size",0,rw,rh);
                        cur_w = rw;
                        cur_h = rh;
                        fb_width_.store(rw, std::memory_order_relaxed);
                        fb_height_.store(rh, std::memory_order_relaxed);
                        frame_resized = true;
                        std::lock_guard<std::mutex> qlock(ctrl_mutex_);
                        adaptive_.RequestFullRefresh();
                    } else if (rw > 0 && rh > 0) {
                        pixels += static_cast<uint64_t>(rw)*rh;
                        frame_rects.push_back(Rect{rx, ry, rw, rh});
                    }
                }

                const auto completed_now = AdaptiveQualityController::Clock::now();
                last_fbu_received_time = completed_now;
                completed_ms = SteadyMillis();
                scroll_retry_sent = false;
                prefetched = false;
                watchdog_nudges = 0;
                {
                    std::lock_guard<std::mutex> qlock(ctrl_mutex_);
                    adaptive_.OnUpdateCompleted(completed_now);
                    if (pipelined_next_fbur && !frame_resized) {
                        adaptive_.OnUpdateRequestSent(pipelined_sent_time, false);
                    }
                }
                fbur_in_flight = (pipelined_next_fbur && !frame_resized);
                if (fbur_in_flight) {
                    last_fbur_sent_time = pipelined_sent_time;
                }

                if (frame_resized) {
                    std::lock_guard<std::mutex> lock(fb_mutex_);
                    video_pixels_.clear();
                }
                if (frame_resized || (!video_active && !frame_rects.empty())) {
                    uint64_t new_gen = 0;
                    {
                        std::lock_guard<std::mutex> fblock(fb_mutex_);
                        if (frame_resized) {
                            fb_resized_ = true;
                            dirty_rects_.clear();
                            dirty_rects_.push_back(Rect{0, 0, cur_w, cur_h});
                        } else {
                            if (dirty_rects_.size() + frame_rects.size() > 256u) {
                                dirty_rects_.clear();
                                dirty_rects_.push_back(Rect{0, 0, cur_w, cur_h});
                            } else {
                                dirty_rects_.insert(dirty_rects_.end(),
                                                    frame_rects.begin(),
                                                    frame_rects.end());
                            }
                        }
                        new_gen = frame_generation_.fetch_add(1, std::memory_order_acq_rel) + 1u;
                    }
                    mirror_perf::record("area",new_gen,pixels,num_rects);
                    mirror_perf::record("frame",new_gen,request_ms,mirror_perf::ms(header_time),
                                        read_ms,decode_ms-read_ms,read_bytes);
                    if (callbacks_.on_frame_updated &&
                        !stop_requested_.load(std::memory_order_acquire)) {
                        callbacks_.on_frame_updated(new_gen);
                    }
                }
            } else if (msg_type == 1u) {
                // SetColourMapEntries
                uint8_t cmap_hdr[5];
                if (!transport_.ReadExact(cmap_hdr, 5, &err)) {
                    ReportError("Failed reading SetColourMapEntries: " + err, false);
                    return;
                }
                uint16_t first_col = ReadBE16(cmap_hdr + 1);
                uint16_t num_cols = ReadBE16(cmap_hdr + 3);
                std::vector<uint8_t> entries(static_cast<size_t>(num_cols) * 6u);
                if (!entries.empty() && !transport_.ReadExact(entries.data(), entries.size(), &err)) {
                    ReportError("Failed reading colour map entries: " + err, false);
                    return;
                }
                for (uint16_t i = 0; i < num_cols; ++i) {
                    decoder_.SetColourMapEntry(
                        static_cast<uint16_t>(first_col + i),
                        ReadBE16(entries.data() + i * 6),
                        ReadBE16(entries.data() + i * 6 + 2),
                        ReadBE16(entries.data() + i * 6 + 4));
                }
            } else if (msg_type == 2u) {
                // Bell (0 payload bytes)
                continue;
            } else if (msg_type == 3u) {
                // ServerCutText
                uint8_t cut_hdr[7];
                if (!transport_.ReadExact(cut_hdr, 7, &err)) {
                    ReportError("Failed reading ServerCutText header: " + err, false);
                    return;
                }
                uint32_t cut_len = ReadBE32(cut_hdr + 3);
                if (cut_len > 16u * 1024u * 1024u) {
                    ReportError("ServerCutText exceeds 16 MB safety limit", false);
                    return;
                }
                if (cut_len <= 1024u * 1024u) {
                    std::string cut_text(cut_len, '\0');
                    if (cut_len > 0 && !transport_.ReadExact(&cut_text[0], cut_len, &err)) {
                        ReportError("Failed reading ServerCutText payload: " + err, false);
                        return;
                    }
                    if (callbacks_.on_server_cut_text &&
                        !stop_requested_.load(std::memory_order_acquire)) {
                        callbacks_.on_server_cut_text(cut_text);
                    }
                } else {
                    std::vector<uint8_t> drain(65536u);
                    size_t left = cut_len;
                    while (left > 0) {
                        size_t chunk = std::min<size_t>(left, drain.size());
                        if (!transport_.ReadExact(drain.data(), chunk, &err)) {
                            ReportError("Failed draining ServerCutText: " + err, false);
                            return;
                        }
                        left -= chunk;
                    }
                }
            } else {
                ReportError("Unexpected RFB server message type: " + std::to_string(msg_type), false);
                return;
            }
        }
    }

    void SendSingleWireKey(uint32_t keysym, bool down) {
        uint8_t wire[8] = {
            4u,
            static_cast<uint8_t>(down ? 1u : 0u),
            0u,
            0u,
            0u,
            0u,
            0u,
            0u,
        };
        WriteBE32(wire + 4, keysym);
        transport_.SendAll(wire, sizeof(wire));
    }

    void KeySenderMain() {
        std::vector<KeyWireEvent> batch;
        batch.reserve(2);
        while (!stop_requested_.load(std::memory_order_acquire)) {
            RfbKeyQueue::TimePoint next_wake{};
            bool has_due = false;
            bool is_lang_toggle = false;
            std::function<bool()> fast_toggle_fn;
            {
                std::unique_lock<std::mutex> lock(key_mutex_);
                if (key_queue_.Empty()) {
                    key_cv_.wait(lock, [this]() {
                        return stop_requested_.load(std::memory_order_acquire) || !key_queue_.Empty();
                    });
                    if (stop_requested_.load(std::memory_order_acquire)) {
                        break;
                    }
                }
                const auto now = RfbKeyQueue::Clock::now();
                has_due = key_queue_.PopDue(now, &batch, &next_wake, &is_lang_toggle);
                if (!has_due && !key_queue_.Empty()) {
                    key_cv_.wait_until(lock, next_wake);
                    continue;
                }
                if (is_lang_toggle && !lang_toggle_fns_.empty()) {
                    fast_toggle_fn = std::move(lang_toggle_fns_.front());
                    lang_toggle_fns_.pop_front();
                }
            }

            if (has_due && GetState() == SessionState::Connected &&
                !stop_requested_.load(std::memory_order_acquire)) {
                if (is_lang_toggle) {
                    MarkInputActivity();
                    const bool switched_fast = fast_toggle_fn && fast_toggle_fn();
                    if (!switched_fast) {
                        // Fallback when mac-mirror-helper is unavailable: send a cleanly spaced
                        // Control_L + Space chord so macOS screensharingd never drops a micro-tap.
                        SendSingleWireKey(rfb_keysym::kControlL, true);
                        std::this_thread::sleep_for(std::chrono::milliseconds(12));
                        if (!stop_requested_.load(std::memory_order_acquire)) {
                            SendSingleWireKey(0x0020u, true);
                            std::this_thread::sleep_for(std::chrono::milliseconds(16));
                            SendSingleWireKey(0x0020u, false);
                            std::this_thread::sleep_for(std::chrono::milliseconds(6));
                            SendSingleWireKey(rfb_keysym::kControlL, false);
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(key_mutex_);
                        key_queue_.MarkLangToggleFinished(RfbKeyQueue::Clock::now());
                    }
                } else if (!batch.empty()) {
                    uint8_t wire[16];
                    size_t wire_len = 0;
                    for (const KeyWireEvent& ev : batch) {
                        if (wire_len + 8u > sizeof(wire)) break;
                        wire[wire_len + 0] = 4u;
                        wire[wire_len + 1] = static_cast<uint8_t>(ev.down ? 1u : 0u);
                        wire[wire_len + 2] = 0u;
                        wire[wire_len + 3] = 0u;
                        WriteBE32(wire + wire_len + 4, ev.keysym);
                        wire_len += 8u;
                    }
                    if (wire_len > 0) {
                        MarkInputActivity();
                        transport_.SendAll(wire, wire_len);
                    }
                }
            }
        }
    }

    std::mutex lifecycle_mutex_;
    std::thread worker_;
    std::thread key_worker_;
    ConnectionConfig config_{};
    SessionCallbacks callbacks_{};

    RfbTransport transport_;
    RfbDecoder decoder_;

    mutable std::mutex key_mutex_;
    std::condition_variable key_cv_;
    RfbKeyQueue key_queue_;
    std::deque<std::function<bool()>> lang_toggle_fns_;

    mutable std::mutex fb_mutex_;
    std::vector<Rect> dirty_rects_;
    bool fb_resized_ = false;
    std::vector<uint8_t> video_pixels_;
    std::atomic<uint64_t> frame_generation_{0};

    mutable std::mutex cursor_mutex_;
    CursorState cursor_state_{};
    std::atomic<uint64_t> cursor_generation_{0};

    std::deque<AdaptiveQualityController::TimePoint> video_times_;
    uint64_t video_count_ = 0;
    mutable std::mutex ctrl_mutex_;
    AdaptiveQualityController adaptive_;
    Rect update_region_{};
    Rect visible_request_{};
    AdaptiveQualityController::TimePoint visible_deadline_{};

    // Substitute one regular incremental request at a protocol safe point.
    // Never add an outstanding request, move the crop or delay user input.
    bool TakeVisibleRefresh(Rect& area) {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        const auto b = visible_request_;
        visible_request_ = {};
        if (!b.w || !b.h || uint64_t(b.w)*b.h > 2u*1024u*1024u ||
            b.x < area.x || b.y < area.y || b.x+b.w > area.x+area.w || b.y+b.h > area.y+area.h ||
            AdaptiveQualityController::Clock::now() > visible_deadline_) return false;
        area = b;
        return true;
    }

    Rect EffectiveRequestRect(uint16_t cur_w, uint16_t cur_h) const noexcept {
        Rect region{};
        {
            std::lock_guard<std::mutex> lock(ctrl_mutex_);
            region = update_region_;
        }
        if (cur_w == 0 || cur_h == 0) {
            return Rect{0, 0, cur_w, cur_h};
        }
        if (region.w == 0 || region.h == 0 || region.x >= cur_w || region.y >= cur_h) {
            return Rect{0, 0, cur_w, cur_h};
        }
        const uint16_t max_w = static_cast<uint16_t>(cur_w - region.x);
        const uint16_t max_h = static_cast<uint16_t>(cur_h - region.y);
        const uint16_t rw = std::min<uint16_t>(region.w, max_w);
        const uint16_t rh = std::min<uint16_t>(region.h, max_h);
        if (rw == 0 || rh == 0) {
            return Rect{0, 0, cur_w, cur_h};
        }
        return Rect{region.x, region.y, rw, rh};
    }

    static uint64_t SteadyMillis() noexcept {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            AdaptiveQualityController::Clock::now().time_since_epoch()).count());
    }
    std::atomic<uint64_t> last_wheel_ms_{0};

    void MarkInputActivity() noexcept {
        const auto ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                AdaptiveQualityController::Clock::now().time_since_epoch())
                .count());
        last_input_ms_.store(ms, std::memory_order_release);
    }

    std::atomic<bool> stop_requested_{false};
    std::atomic<SessionState> state_{SessionState::Disconnected};
    std::atomic<uint8_t> active_bpp_{32};
    std::atomic<uint32_t> fb_width_{0};
    std::atomic<uint32_t> fb_height_{0};
    std::atomic<uint64_t> last_input_ms_{0};
};

}  // namespace

std::unique_ptr<RfbSession> RfbSession::Create() {
    return std::make_unique<RfbSessionImpl>();
}

}  // namespace mac_mirror
