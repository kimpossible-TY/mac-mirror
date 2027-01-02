#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "plugin_protocol.h"
#include "rfb_session.h"
#include "rfb_transport.h"

namespace mac_mirror {

struct RemoteDisplayInfo {
    uint32_t id = 0;
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float scale = 1.0f;
    bool is_main = false;

    bool operator==(const RemoteDisplayInfo& o) const noexcept {
        return id == o.id && x == o.x && y == o.y && w == o.w && h == o.h &&
               scale == o.scale && is_main == o.is_main;
    }
    bool operator!=(const RemoteDisplayInfo& o) const noexcept { return !(*this == o); }
};

// Non-sensitive Accessibility & Input Source metadata received from mac-mirror-helper.
struct RemoteTextContext {
    uint32_t scroll_context = 0;  // Anonymous helper-local app number. Zero for legacy helpers.
    bool learning = false;
    uint32_t switch_prior = 0;
    uint32_t visible_prior = 0;
    uint32_t step_gain_milli = 0, pixel_gain_milli = 0;
    uint32_t switch_window = 0;
    float switch_x = 0, switch_y = 0, switch_w = 0, switch_h = 0;
    uint64_t connection_epoch = 0;
    bool connected = false;
    bool ax_trusted = true;  // Default true for legacy v1 payloads without ax_trusted field
    bool editable = false;
    bool secure = false;
    bool multiline = false;
    bool has_selection = false;
    bool lang_known = false;
    bool is_korean = false;

    float screen_w = 0.0f;
    float screen_h = 0.0f;
    float desktop_x = 0.0f;
    float desktop_y = 0.0f;
    float desktop_w = 0.0f;
    float desktop_h = 0.0f;
    float scale = 1.0f;
    std::vector<RemoteDisplayInfo> displays;

    bool caret_valid = false;
    float caret_x = 0.0f;
    float caret_y = 0.0f;
    float caret_w = 0.0f;
    float caret_h = 0.0f;

    bool box_valid = false;
    float box_x = 0.0f;
    float box_y = 0.0f;
    float box_w = 0.0f;
    float box_h = 0.0f;

    float font_size = 0.0f;
    std::string font_family;
    std::string role;

    uint64_t seq = 0;
    uint64_t updated_steady_ms = 0;
};

// Parses a single NDJSON line emitted by mac-mirror-helper into out_ctx.
// Returns true if the line was valid v1 context JSON.
bool ParseRemoteTextContextJson(const std::string& json_line, RemoteTextContext* out_ctx);

// Base64 helpers for lossless UTF-8 clipboard transport over the NDJSON side-channel.
std::string Base64Encode(const std::string& input);
bool Base64Decode(const std::string& b64, std::string* out);

// Parses a Mac -> Windows clipboard push line ({"v":1,"type":"clipboard","b64":"..."})
// emitted by mac-mirror-helper into out_utf8.
bool ParseHelperClipboardJson(const std::string& json_line, std::string* out_utf8);

// Maps a display from ctx.displays[display_index] (in CoreGraphics global logical coordinates
// relative to ctx.desktop_x/y/w/h) into clamped RFB framebuffer pixel coordinates.
// Returns false if display_index is out of bounds or desktop/fb dimensions are invalid.
bool ComputeDisplayFramebufferRect(const RemoteTextContext& ctx,
                                   size_t display_index,
                                   uint32_t fb_w,
                                   uint32_t fb_h,
                                   Rect* out_rect) noexcept;

// Silent, auto-reconnecting background TCP/SOCKS5 client for mac-mirror-helper.
// If the Mac helper is not running, backs off peacefully with near-zero overhead
// while the viewer uses its built-in client-side fallback detector.
class TextHelperClient {
public:
    static constexpr uint16_t kDefaultPort = 5901;

    TextHelperClient() = default;
    ~TextHelperClient();

    TextHelperClient(const TextHelperClient&) = delete;
    TextHelperClient& operator=(const TextHelperClient&) = delete;

    void Start(const std::string& host, uint16_t port, const std::string& socks5_proxy);
    void Stop();

    bool IsConnected() const noexcept { return connected_.load(std::memory_order_acquire); }

    // Sends an instant macOS TISSelectInputSource toggle command over the side-channel TCP socket.
    // Returns true if transmitted over an active helper connection, false to fall back to RFB Control+Space.
    bool SendToggleLanguage();

    // Sends a native pixel-unit scroll command to mac-mirror-helper (CGEvent scrollWheelEvent).
    // Returns true if transmitted over an active helper connection, false to fall back to RFB wheel clicks.
    bool SendScrollPixels(int32_t dy, int32_t dx);
    bool SendLearningLease(bool active);
    bool SendWheelFeedback(uint32_t app, int source, int units, int dy, int latency);

    // Registers callback invoked on worker thread when Mac NSPasteboard changes.
    void SetClipboardCallback(std::function<void(const std::string& utf8_text)> cb);

    // Enables/disables opt-in pv:1 plugin protocol negotiation on connect (default true).
    void SetPluginsEnabled(bool enabled) noexcept { plugins_enabled_.store(enabled, std::memory_order_release); }

    // Registers callback invoked on worker thread for pv:1 plugin messages and disconnect ResetAll.
    void SetPluginMessageCallback(std::function<void(const PluginMessage& msg)> cb);

    // Sends a pv:1 plugin_event command to mac-mirror-helper PluginBroker.
    bool SendPluginEvent(const std::string& plugin_id,
                         const std::string& kind,
                         const std::string& surface_id,
                         const std::string& action_id);

    // Sends lossless UTF-8 clipboard text to mac-mirror-helper (NSPasteboard.general).
    // Returns true if transmitted over an active helper connection, false to fall back to RFB ClientCutText.
    bool SendClipboardUtf8(const std::string& utf8_text);

    // Requests mac-mirror-helper to match a virtual display to the Windows viewer's pixel size.
    bool SendSetDisplay(uint32_t pixel_w, uint32_t pixel_h, int scale = 1);

    // Requests mac-mirror-helper to release any virtual display created for this viewer.
    bool SendClearDisplay();

    // Returns a thread-safe snapshot of the latest context.
    // Marks `connected = false` if disconnected or stale (> max_age_ms).
    RemoteTextContext GetSnapshot(uint64_t max_age_ms = 3500u) const;

    static uint64_t SteadyNowMs() noexcept;

private:
    void WorkerMain(std::string host, uint16_t port, std::string socks5_proxy);

    std::mutex lifecycle_mutex_;
    std::thread worker_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> connected_{false};

    std::mutex sleep_mutex_;
    std::condition_variable sleep_cv_;

    RfbTransport transport_;

    mutable std::mutex ctx_mutex_;
    RemoteTextContext ctx_{};
    uint64_t seq_counter_ = 0;
    uint64_t connection_epoch_ = 0;

    std::mutex cb_mutex_;
    std::function<void(const std::string& utf8_text)> clipboard_cb_;
    std::function<void(const PluginMessage& msg)> plugin_cb_;
    std::atomic<bool> plugins_enabled_{true};
};

}  // namespace mac_mirror
