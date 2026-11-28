#include "text_helper_client.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace mac_mirror {

namespace {

size_t FindKeyValueStart(const std::string& json, const char* key, size_t search_from = 0, size_t search_end = std::string::npos) {
    const size_t limit = (search_end == std::string::npos || search_end > json.size()) ? json.size() : search_end;
    const std::string quoted = std::string("\"") + key + "\"";
    size_t pos = json.find(quoted, search_from);
    while (pos != std::string::npos && pos < limit) {
        size_t after = pos + quoted.size();
        while (after < limit && std::isspace(static_cast<unsigned char>(json[after]))) {
            ++after;
        }
        if (after < limit && json[after] == ':') {
            ++after;
            while (after < limit && std::isspace(static_cast<unsigned char>(json[after]))) {
                ++after;
            }
            return after;
        }
        pos = json.find(quoted, pos + 1);
    }
    return std::string::npos;
}

bool ExtractBool(const std::string& json, const char* key, bool* out, size_t from = 0, size_t end = std::string::npos) {
    const size_t pos = FindKeyValueStart(json, key, from, end);
    if (pos == std::string::npos) return false;
    if (json.compare(pos, 4, "true") == 0) {
        *out = true;
        return true;
    }
    if (json.compare(pos, 5, "false") == 0) {
        *out = false;
        return true;
    }
    return false;
}

bool ExtractFloat(const std::string& json, const char* key, float* out, size_t from = 0, size_t end = std::string::npos) {
    const size_t pos = FindKeyValueStart(json, key, from, end);
    if (pos == std::string::npos || pos >= json.size()) return false;
    char* end_ptr = nullptr;
    float v = std::strtof(json.c_str() + pos, &end_ptr);
    if (end_ptr == json.c_str() + pos || !std::isfinite(v)) return false;
    *out = v;
    return true;
}

bool ExtractString(const std::string& json, const char* key, std::string* out, size_t from = 0, size_t end = std::string::npos) {
    const size_t pos = FindKeyValueStart(json, key, from, end);
    if (pos == std::string::npos || pos >= json.size() || json[pos] != '"') return false;
    const size_t limit = (end == std::string::npos || end > json.size()) ? json.size() : end;
    std::string decoded;
    for (size_t i = pos + 1; i < limit; ++i) {
        const char ch = json[i];
        if (ch == '\\' && i + 1 < limit) {
            const char esc = json[++i];
            switch (esc) {
                case '"':  decoded.push_back('"'); break;
                case '\\': decoded.push_back('\\'); break;
                case 'n':  decoded.push_back('\n'); break;
                case 'r':  decoded.push_back('\r'); break;
                case 't':  decoded.push_back('\t'); break;
                default:   decoded.push_back(esc); break;
            }
            continue;
        }
        if (ch == '"') {
            *out = std::move(decoded);
            return true;
        }
        decoded.push_back(ch);
    }
    return false;
}

bool ExtractObjectRange(const std::string& json, const char* key, size_t* out_begin, size_t* out_end) {
    const size_t pos = FindKeyValueStart(json, key);
    if (pos == std::string::npos || pos >= json.size() || json[pos] != '{') return false;
    int depth = 0;
    bool in_str = false;
    for (size_t i = pos; i < json.size(); ++i) {
        const char c = json[i];
        if (in_str) {
            if (c == '\\' && i + 1 < json.size()) {
                ++i;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                *out_begin = pos;
                *out_end = i + 1;
                return true;
            }
        }
    }
    return false;
}

}  // namespace

bool ParseRemoteTextContextJson(const std::string& json_line, RemoteTextContext* out_ctx) {
    if (!out_ctx) return false;
    float ver = 0.0f;
    if (!ExtractFloat(json_line, "v", &ver) || ver < 1.0f) {
        return false;
    }

    RemoteTextContext parsed{};
    parsed.connected = true;

    (void)ExtractBool(json_line, "ax_trusted", &parsed.ax_trusted);
    (void)ExtractBool(json_line, "editable", &parsed.editable);
    (void)ExtractBool(json_line, "secure", &parsed.secure);
    (void)ExtractBool(json_line, "multiline", &parsed.multiline);
    (void)ExtractBool(json_line, "has_selection", &parsed.has_selection);
    (void)ExtractString(json_line, "role", &parsed.role);

    std::string lang;
    if (ExtractString(json_line, "lang", &lang)) {
        parsed.lang_known = true;
        parsed.is_korean = (lang == "ko" || lang == "KO" || lang == "korean");
    }

    (void)ExtractFloat(json_line, "screen_w", &parsed.screen_w);
    (void)ExtractFloat(json_line, "screen_h", &parsed.screen_h);
    (void)ExtractFloat(json_line, "scale", &parsed.scale);
    if (parsed.scale < 0.5f || parsed.scale > 4.0f) {
        parsed.scale = 1.0f;
    }

    (void)ExtractFloat(json_line, "font_size", &parsed.font_size);
    (void)ExtractString(json_line, "font_family", &parsed.font_family);

    size_t c_beg = 0, c_end = 0;
    if (ExtractObjectRange(json_line, "caret", &c_beg, &c_end)) {
        (void)ExtractBool(json_line, "valid", &parsed.caret_valid, c_beg, c_end);
        (void)ExtractFloat(json_line, "x", &parsed.caret_x, c_beg, c_end);
        (void)ExtractFloat(json_line, "y", &parsed.caret_y, c_beg, c_end);
        (void)ExtractFloat(json_line, "w", &parsed.caret_w, c_beg, c_end);
        (void)ExtractFloat(json_line, "h", &parsed.caret_h, c_beg, c_end);
    }

    size_t b_beg = 0, b_end = 0;
    if (ExtractObjectRange(json_line, "box", &b_beg, &b_end)) {
        (void)ExtractBool(json_line, "valid", &parsed.box_valid, b_beg, b_end);
        (void)ExtractFloat(json_line, "x", &parsed.box_x, b_beg, b_end);
        (void)ExtractFloat(json_line, "y", &parsed.box_y, b_beg, b_end);
        (void)ExtractFloat(json_line, "w", &parsed.box_w, b_beg, b_end);
        (void)ExtractFloat(json_line, "h", &parsed.box_h, b_beg, b_end);
    }

    *out_ctx = std::move(parsed);
    return true;
}

TextHelperClient::~TextHelperClient() {
    Stop();
}

uint64_t TextHelperClient::SteadyNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void TextHelperClient::Start(const std::string& host, uint16_t port, const std::string& socks5_proxy) {
    Stop();
    if (host.empty() || port == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stop_requested_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    worker_ = std::thread(&TextHelperClient::WorkerMain, this, host, port, socks5_proxy);
}

void TextHelperClient::Stop() {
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
    {
        std::lock_guard<std::mutex> lk(ctx_mutex_);
        ctx_ = RemoteTextContext{};
    }
}

RemoteTextContext TextHelperClient::GetSnapshot(uint64_t max_age_ms) const {
    RemoteTextContext snap{};
    {
        std::lock_guard<std::mutex> lk(ctx_mutex_);
        snap = ctx_;
    }
    if (!connected_.load(std::memory_order_acquire) || !snap.connected) {
        snap.connected = false;
        return snap;
    }
    const uint64_t now_ms = SteadyNowMs();
    if (now_ms > snap.updated_steady_ms && (now_ms - snap.updated_steady_ms) > max_age_ms) {
        snap.connected = false;
    }
    return snap;
}

void TextHelperClient::WorkerMain(std::string host, uint16_t port, std::string socks5_proxy) {
    int backoff_ms = 1200;
    std::string line_buf;
    line_buf.reserve(512);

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

        backoff_ms = 1200;
        connected_.store(true, std::memory_order_release);
        line_buf.clear();

        while (!stop_requested_.load(std::memory_order_acquire)) {
            int wr = transport_.WaitReadable(250, &err);
            if (wr < 0) {
                break;
            }
            if (wr == 0) {
                continue;
            }
            char ch = 0;
            if (!transport_.ReadExact(&ch, 1, &err, 5000)) {
                break;
            }
            if (ch == '\n') {
                if (!line_buf.empty()) {
                    RemoteTextContext parsed{};
                    if (ParseRemoteTextContextJson(line_buf, &parsed)) {
                        std::lock_guard<std::mutex> lk(ctx_mutex_);
                        parsed.seq = ++seq_counter_;
                        parsed.updated_steady_ms = SteadyNowMs();
                        ctx_ = std::move(parsed);
                    }
                    line_buf.clear();
                }
            } else if (ch != '\r') {
                if (line_buf.size() < 4096u) {
                    line_buf.push_back(ch);
                } else {
                    line_buf.clear();
                }
            }
        }

        transport_.Close();
        connected_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(ctx_mutex_);
            ctx_.connected = false;
        }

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
