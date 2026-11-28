#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "rfb_transport.h"

namespace mac_mirror {

// Non-sensitive Accessibility & Input Source metadata received from mac-mirror-helper.
struct RemoteTextContext {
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
    float scale = 1.0f;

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
};

}  // namespace mac_mirror
