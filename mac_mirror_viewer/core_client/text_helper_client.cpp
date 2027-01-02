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

bool ExtractArrayRange(const std::string& json, const char* key, size_t* out_begin, size_t* out_end) {
    const size_t pos = FindKeyValueStart(json, key);
    if (pos == std::string::npos || pos >= json.size() || json[pos] != '[') return false;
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
        } else if (c == '[') {
            ++depth;
        } else if (c == ']') {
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

std::string Base64Encode(const std::string& input) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2u) / 3u) * 4u);
    size_t i = 0;
    while (i < input.size()) {
        const uint32_t b0 = static_cast<uint8_t>(input[i++]);
        const bool has_b1 = (i < input.size());
        const uint32_t b1 = has_b1 ? static_cast<uint8_t>(input[i++]) : 0u;
        const bool has_b2 = (i < input.size());
        const uint32_t b2 = has_b2 ? static_cast<uint8_t>(input[i++]) : 0u;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlphabet[(triple >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(triple >> 12) & 0x3Fu]);
        out.push_back(has_b1 ? kAlphabet[(triple >> 6) & 0x3Fu] : '=');
        out.push_back(has_b2 ? kAlphabet[triple & 0x3Fu] : '=');
    }
    return out;
}

bool Base64Decode(const std::string& b64, std::string* out) {
    if (!out) return false;
    out->clear();
    if (b64.empty()) return true;

    auto decode_char = [](unsigned char c) noexcept -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    std::string clean;
    clean.reserve(b64.size());
    for (unsigned char c : b64) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        clean.push_back(static_cast<char>(c));
    }
    if (clean.empty()) return true;
    if ((clean.size() % 4u) != 0u) return false;

    out->reserve((clean.size() / 4u) * 3u);
    for (size_t i = 0; i < clean.size(); i += 4u) {
        const unsigned char c0 = static_cast<unsigned char>(clean[i + 0]);
        const unsigned char c1 = static_cast<unsigned char>(clean[i + 1]);
        const unsigned char c2 = static_cast<unsigned char>(clean[i + 2]);
        const unsigned char c3 = static_cast<unsigned char>(clean[i + 3]);

        const int v0 = decode_char(c0);
        const int v1 = decode_char(c1);
        if (v0 < 0 || v1 < 0) return false;

        if (c2 == '=') {
            if (c3 != '=' || (i + 4u) != clean.size()) return false;
            out->push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
        } else if (c3 == '=') {
            if ((i + 4u) != clean.size()) return false;
            const int v2 = decode_char(c2);
            if (v2 < 0) return false;
            out->push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
            out->push_back(static_cast<char>(((v1 & 0x0F) << 4) | (v2 >> 2)));
        } else {
            const int v2 = decode_char(c2);
            const int v3 = decode_char(c3);
            if (v2 < 0 || v3 < 0) return false;
            out->push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
            out->push_back(static_cast<char>(((v1 & 0x0F) << 4) | (v2 >> 2)));
            out->push_back(static_cast<char>(((v2 & 0x03) << 6) | v3));
        }
    }
    return true;
}

bool ParseHelperClipboardJson(const std::string& json_line, std::string* out_utf8) {
    if (!out_utf8) return false;
    std::string type;
    if (!ExtractString(json_line, "type", &type) || type != "clipboard") {
        return false;
    }
    std::string b64;
    if (!ExtractString(json_line, "b64", &b64) || b64.empty() || b64.size() > 750000u) {
        return false;
    }
    std::string decoded;
    if (!Base64Decode(b64, &decoded) || decoded.empty() || decoded.size() > 512u * 1024u) {
        return false;
    }
    *out_utf8 = std::move(decoded);
    return true;
}

bool ParseRemoteTextContextJson(const std::string& json_line, RemoteTextContext* out_ctx) {
    if (!out_ctx) return false;
    float ver = 0.0f;
    if (!ExtractFloat(json_line, "v", &ver) || ver < 1.0f) {
        return false;
    }

    RemoteTextContext parsed{};
    parsed.connected = true;

    const bool trust_known = ExtractBool(json_line, "ax_trusted", &parsed.ax_trusted);
    (void)ExtractBool(json_line, "editable", &parsed.editable);
    const bool secure_known = ExtractBool(json_line, "secure", &parsed.secure);
    float context = 0;
    if (!parsed.secure && ExtractFloat(json_line, "scroll_context", &context) &&
        context > 0 && context < 16777216.0f && std::floor(context) == context) {
        parsed.scroll_context = static_cast<uint32_t>(context);
    }
    float window = 0;
    if (parsed.scroll_context && trust_known && parsed.ax_trusted && secure_known && !parsed.secure &&
        ExtractFloat(json_line, "switch_window", &window) && window > 0 && window < 16777216.0f &&
        std::floor(window) == window &&
        ExtractFloat(json_line, "switch_x", &parsed.switch_x) && ExtractFloat(json_line, "switch_y", &parsed.switch_y) &&
        ExtractFloat(json_line, "switch_w", &parsed.switch_w) && ExtractFloat(json_line, "switch_h", &parsed.switch_h) &&
        parsed.switch_w > 0 && parsed.switch_h > 0) {
        parsed.switch_window = static_cast<uint32_t>(window);
        if (ExtractBool(json_line, "learning", &parsed.learning) && parsed.learning) {
            auto positive = [&](const char* key, float upper) -> uint32_t {
                float n = 0;
                return ExtractFloat(json_line,key,&n) && n > 0 && n <= upper && n == std::floor(n)
                    ? static_cast<uint32_t>(n) : 0;
            };
            parsed.switch_prior = positive("switch_prior",16777215.f);
            if (parsed.switch_prior == parsed.scroll_context) parsed.switch_prior = 0;
            if (parsed.switch_prior) parsed.visible_prior = positive("visible_prior",16777215.f);
            parsed.step_gain_milli = positive("step_gain_milli",4096000.f);
            parsed.pixel_gain_milli = positive("pixel_gain_milli",4096000.f);
        }
    }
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
    (void)ExtractFloat(json_line, "desktop_x", &parsed.desktop_x);
    (void)ExtractFloat(json_line, "desktop_y", &parsed.desktop_y);
    (void)ExtractFloat(json_line, "desktop_w", &parsed.desktop_w);
    (void)ExtractFloat(json_line, "desktop_h", &parsed.desktop_h);
    (void)ExtractFloat(json_line, "scale", &parsed.scale);
    if (parsed.scale < 0.5f || parsed.scale > 4.0f) {
        parsed.scale = 1.0f;
    }

    size_t d_beg = 0, d_end = 0;
    if (ExtractArrayRange(json_line, "displays", &d_beg, &d_end)) {
        bool in_str = false;
        int depth = 0;
        size_t obj_start = std::string::npos;
        for (size_t i = d_beg + 1; i + 1 < d_end; ++i) {
            const char c = json_line[i];
            if (in_str) {
                if (c == '\\' && i + 1 < d_end) {
                    ++i;
                } else if (c == '"') {
                    in_str = false;
                }
                continue;
            }
            if (c == '"') {
                in_str = true;
            } else if (c == '{') {
                if (depth == 0) obj_start = i;
                ++depth;
            } else if (c == '}') {
                --depth;
                if (depth == 0 && obj_start != std::string::npos) {
                    const size_t obj_end = i + 1;
                    RemoteDisplayInfo d{};
                    float id_f = 0.0f;
                    if (ExtractFloat(json_line, "id", &id_f, obj_start, obj_end) && id_f >= 0.0f) {
                        d.id = static_cast<uint32_t>(std::llround(id_f));
                    }
                    (void)ExtractFloat(json_line, "x", &d.x, obj_start, obj_end);
                    (void)ExtractFloat(json_line, "y", &d.y, obj_start, obj_end);
                    (void)ExtractFloat(json_line, "w", &d.w, obj_start, obj_end);
                    (void)ExtractFloat(json_line, "h", &d.h, obj_start, obj_end);
                    (void)ExtractFloat(json_line, "scale", &d.scale, obj_start, obj_end);
                    if (d.scale < 0.5f || d.scale > 4.0f) d.scale = 1.0f;
                    (void)ExtractBool(json_line, "main", &d.is_main, obj_start, obj_end);
                    if (d.w >= 1.0f && d.h >= 1.0f && parsed.displays.size() < 16u) {
                        parsed.displays.push_back(d);
                    }
                    obj_start = std::string::npos;
                }
            }
        }
    }

    // Derive desktop bounds from displays if omitted
    if ((parsed.desktop_w < 1.0f || parsed.desktop_h < 1.0f) && !parsed.displays.empty()) {
        float min_x = parsed.displays[0].x;
        float min_y = parsed.displays[0].y;
        float max_x = parsed.displays[0].x + parsed.displays[0].w;
        float max_y = parsed.displays[0].y + parsed.displays[0].h;
        for (size_t i = 1; i < parsed.displays.size(); ++i) {
            min_x = std::min(min_x, parsed.displays[i].x);
            min_y = std::min(min_y, parsed.displays[i].y);
            max_x = std::max(max_x, parsed.displays[i].x + parsed.displays[i].w);
            max_y = std::max(max_y, parsed.displays[i].y + parsed.displays[i].h);
        }
        parsed.desktop_x = min_x;
        parsed.desktop_y = min_y;
        parsed.desktop_w = std::max(1.0f, max_x - min_x);
        parsed.desktop_h = std::max(1.0f, max_y - min_y);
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

bool ComputeDisplayFramebufferRect(const RemoteTextContext& ctx,
                                   size_t display_index,
                                   uint32_t fb_w,
                                   uint32_t fb_h,
                                   Rect* out_rect) noexcept {
    if (!out_rect || fb_w == 0 || fb_h == 0 || display_index >= ctx.displays.size()) {
        return false;
    }

    const size_t n = ctx.displays.size();
    std::vector<double> pw(n, 0.0);
    std::vector<double> ph(n, 0.0);
    std::vector<double> px(n, 0.0);
    std::vector<double> py(n, 0.0);

    double min_lx = ctx.displays[0].x;
    double min_ly = ctx.displays[0].y;
    for (size_t i = 0; i < n; ++i) {
        const RemoteDisplayInfo& d = ctx.displays[i];
        if (d.w < 1.0f || d.h < 1.0f) {
            return false;
        }
        const double sc = (d.scale >= 0.5f && d.scale <= 4.0f) ? static_cast<double>(d.scale) : 1.0;
        pw[i] = std::max(1.0, std::round(static_cast<double>(d.w) * sc));
        ph[i] = std::max(1.0, std::round(static_cast<double>(d.h) * sc));
        min_lx = std::min(min_lx, static_cast<double>(d.x));
        min_ly = std::min(min_ly, static_cast<double>(d.y));
    }

    // macOS screensharingd packs each display at its backing pixel resolution (w * scale, h * scale)
    // in topological left-to-right / top-to-bottom order.
    std::vector<size_t> order_x(n);
    std::vector<size_t> order_y(n);
    for (size_t i = 0; i < n; ++i) {
        order_x[i] = i;
        order_y[i] = i;
    }
    std::sort(order_x.begin(), order_x.end(), [&](size_t a, size_t b) {
        if (std::fabs(ctx.displays[a].x - ctx.displays[b].x) > 0.5f) {
            return ctx.displays[a].x < ctx.displays[b].x;
        }
        return ctx.displays[a].y < ctx.displays[b].y;
    });
    std::sort(order_y.begin(), order_y.end(), [&](size_t a, size_t b) {
        if (std::fabs(ctx.displays[a].y - ctx.displays[b].y) > 0.5f) {
            return ctx.displays[a].y < ctx.displays[b].y;
        }
        return ctx.displays[a].x < ctx.displays[b].x;
    });

    for (size_t idx = 0; idx < n; ++idx) {
        const size_t i = order_x[idx];
        const RemoteDisplayInfo& di = ctx.displays[i];
        bool has_left = false;
        double best_x = 0.0;
        for (size_t prev = 0; prev < idx; ++prev) {
            const size_t j = order_x[prev];
            const RemoteDisplayInfo& dj = ctx.displays[j];
            if (static_cast<double>(dj.x) + static_cast<double>(dj.w) <= static_cast<double>(di.x) + 1.0) {
                has_left = true;
                best_x = std::max(best_x, px[j] + pw[j]);
            }
        }
        if (has_left) {
            px[i] = best_x;
        } else if (static_cast<double>(di.x) > min_lx + 0.5) {
            const double sc = (di.scale >= 0.5f && di.scale <= 4.0f) ? static_cast<double>(di.scale) : 1.0;
            px[i] = std::round((static_cast<double>(di.x) - min_lx) * sc);
        }
    }

    for (size_t idx = 0; idx < n; ++idx) {
        const size_t i = order_y[idx];
        const RemoteDisplayInfo& di = ctx.displays[i];
        bool has_above = false;
        double best_y = 0.0;
        for (size_t prev = 0; prev < idx; ++prev) {
            const size_t j = order_y[prev];
            const RemoteDisplayInfo& dj = ctx.displays[j];
            if (static_cast<double>(dj.y) + static_cast<double>(dj.h) <= static_cast<double>(di.y) + 1.0) {
                has_above = true;
                best_y = std::max(best_y, py[j] + ph[j]);
            }
        }
        if (has_above) {
            py[i] = best_y;
        } else if (static_cast<double>(di.y) > min_ly + 0.5) {
            const double sc = (di.scale >= 0.5f && di.scale <= 4.0f) ? static_cast<double>(di.scale) : 1.0;
            py[i] = std::round((static_cast<double>(di.y) - min_ly) * sc);
        }
    }

    double total_pw = 1.0;
    double total_ph = 1.0;
    for (size_t i = 0; i < n; ++i) {
        total_pw = std::max(total_pw, px[i] + pw[i]);
        total_ph = std::max(total_ph, py[i] + ph[i]);
    }

    const double sx = static_cast<double>(fb_w) / total_pw;
    const double sy = static_cast<double>(fb_h) / total_ph;

    const long long x0_raw = std::llround(px[display_index] * sx);
    const long long y0_raw = std::llround(py[display_index] * sy);
    const long long x1_raw = std::llround((px[display_index] + pw[display_index]) * sx);
    const long long y1_raw = std::llround((py[display_index] + ph[display_index]) * sy);

    const uint32_t x0 = static_cast<uint32_t>(std::clamp<long long>(x0_raw, 0, static_cast<long long>(fb_w) - 1));
    const uint32_t y0 = static_cast<uint32_t>(std::clamp<long long>(y0_raw, 0, static_cast<long long>(fb_h) - 1));
    const uint32_t x1 = static_cast<uint32_t>(std::clamp<long long>(x1_raw, static_cast<long long>(x0) + 1, static_cast<long long>(fb_w)));
    const uint32_t y1 = static_cast<uint32_t>(std::clamp<long long>(y1_raw, static_cast<long long>(y0) + 1, static_cast<long long>(fb_h)));

    out_rect->x = static_cast<uint16_t>(x0);
    out_rect->y = static_cast<uint16_t>(y0);
    out_rect->w = static_cast<uint16_t>(x1 - x0);
    out_rect->h = static_cast<uint16_t>(y1 - y0);
    return (out_rect->w > 0 && out_rect->h > 0);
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

bool TextHelperClient::SendToggleLanguage() {
    if (!connected_.load(std::memory_order_acquire)) {
        return false;
    }
    static constexpr char kCmd[] = "{\"cmd\":\"toggle_lang\"}\n";
    return transport_.SendAll(kCmd, sizeof(kCmd) - 1u);
}

bool TextHelperClient::SendLearningLease(bool active) {
    const std::string cmd = active ? "{\"cmd\":\"learn_open\"}\n" : "{\"cmd\":\"learn_close\"}\n";
    return IsConnected() && transport_.SendAll(cmd.data(), cmd.size());
}

bool TextHelperClient::SendWheelFeedback(uint32_t app, int source, int units, int dy, int latency) {
    if (!app || !IsConnected()) return false;
    const auto cmd = "{\"cmd\":\"learn_wheel\",\"ctx\":" + std::to_string(app) +
        ",\"source\":" + std::to_string(source) + ",\"units\":" + std::to_string(units) +
        ",\"dy\":" + std::to_string(dy) + ",\"latency\":" + std::to_string(latency) + "}\n";
    return transport_.SendAll(cmd.data(), cmd.size());
}

bool TextHelperClient::SendScrollPixels(int32_t dy, int32_t dx) {
    if (!connected_.load(std::memory_order_acquire)) {
        return false;
    }
    if (dy == 0 && dx == 0) {
        return true;
    }
    const int32_t cdy = std::clamp<int32_t>(dy, -1200, 1200);
    const int32_t cdx = std::clamp<int32_t>(dx, -1200, 1200);
    const std::string cmd =
        "{\"cmd\":\"scroll\",\"dy\":" + std::to_string(cdy) +
        ",\"dx\":" + std::to_string(cdx) + "}\n";
    return transport_.SendAll(cmd.data(), cmd.size());
}

void TextHelperClient::SetClipboardCallback(std::function<void(const std::string& utf8_text)> cb) {
    std::lock_guard<std::mutex> lk(cb_mutex_);
    clipboard_cb_ = std::move(cb);
}

void TextHelperClient::SetPluginMessageCallback(std::function<void(const PluginMessage& msg)> cb) {
    std::lock_guard<std::mutex> lk(cb_mutex_);
    plugin_cb_ = std::move(cb);
}

bool TextHelperClient::SendPluginEvent(const std::string& plugin_id,
                                       const std::string& kind,
                                       const std::string& surface_id,
                                       const std::string& action_id) {
    if (!connected_.load(std::memory_order_acquire) || !plugins_enabled_.load(std::memory_order_acquire)) {
        return false;
    }
    const std::string cmd = FormatPluginEventJson(plugin_id, kind, surface_id, action_id);
    return transport_.SendAll(cmd.data(), cmd.size());
}

bool TextHelperClient::SendClipboardUtf8(const std::string& utf8_text) {
    if (!connected_.load(std::memory_order_acquire)) {
        return false;
    }
    if (utf8_text.empty() || utf8_text.size() > 512u * 1024u) {
        return false;
    }
    const std::string b64 = Base64Encode(utf8_text);
    const std::string cmd = "{\"cmd\":\"set_clipboard\",\"b64\":\"" + b64 + "\"}\n";
    return transport_.SendAll(cmd.data(), cmd.size());
}

bool TextHelperClient::SendSetDisplay(uint32_t pixel_w, uint32_t pixel_h, int scale) {
    if (!connected_.load(std::memory_order_acquire)) {
        return false;
    }
    if (pixel_w == 0 || pixel_h == 0) {
        return false;
    }
    const uint32_t cw = std::clamp<uint32_t>(pixel_w, 640u, 5120u) & ~1u;
    const uint32_t ch = std::clamp<uint32_t>(pixel_h, 480u, 2880u) & ~1u;
    const int cs = (scale >= 2) ? 2 : 1;
    const std::string cmd =
        "{\"cmd\":\"set_display\",\"w\":" + std::to_string(cw) +
        ",\"h\":" + std::to_string(ch) +
        ",\"scale\":" + std::to_string(cs) + "}\n";
    return transport_.SendAll(cmd.data(), cmd.size());
}

bool TextHelperClient::SendClearDisplay() {
    if (!connected_.load(std::memory_order_acquire)) {
        return false;
    }
    static constexpr char kCmd[] = "{\"cmd\":\"clear_display\"}\n";
    return transport_.SendAll(kCmd, sizeof(kCmd) - 1u);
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
        ++connection_epoch_;
        connected_.store(true, std::memory_order_release);
        line_buf.clear();

        if (plugins_enabled_.load(std::memory_order_acquire)) {
            const std::string hello = FormatPluginHelloJson();
            (void)transport_.SendAll(hello.data(), hello.size());
        }

        while (!stop_requested_.load(std::memory_order_acquire)) {
            int wr = transport_.WaitReadable(250, &err);
            if (wr < 0) {
                break;
            }
            if (wr == 0) {
                continue;
            }
            if (!transport_.ReadLine(&line_buf, 1536u * 1024u, &err, 5000)) {
                break;
            }
            if (line_buf.empty()) {
                continue;
            }
            PluginMessage plugin_msg{};
            if (plugins_enabled_.load(std::memory_order_acquire) &&
                ParsePluginMessageJson(line_buf, SteadyNowMs(), &plugin_msg)) {
                std::function<void(const PluginMessage&)> cb;
                {
                    std::lock_guard<std::mutex> lk(cb_mutex_);
                    cb = plugin_cb_;
                }
                if (cb) {
                    cb(plugin_msg);
                }
            } else {
                std::string clip_utf8;
                if (ParseHelperClipboardJson(line_buf, &clip_utf8)) {
                    std::function<void(const std::string&)> cb;
                    {
                        std::lock_guard<std::mutex> lk(cb_mutex_);
                        cb = clipboard_cb_;
                    }
                    if (cb) {
                        cb(clip_utf8);
                    }
                } else {
                    RemoteTextContext parsed{};
                    if (ParseRemoteTextContextJson(line_buf, &parsed)) {
                        std::lock_guard<std::mutex> lk(ctx_mutex_);
                        parsed.seq = ++seq_counter_;
                        // Do not reuse a cache across a password prompt or a loss of
                        // accessibility, even if the UI missed that intermediate update.
                        if (ctx_.switch_window && !parsed.switch_window) ++connection_epoch_;
                        parsed.connection_epoch = connection_epoch_;
                        parsed.updated_steady_ms = SteadyNowMs();
                        ctx_ = std::move(parsed);
                    }
                }
            }
            line_buf.clear();
        }

        transport_.Close();
        connected_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(ctx_mutex_);
            ctx_.connected = false;
        }
        {
            std::function<void(const PluginMessage&)> cb;
            {
                std::lock_guard<std::mutex> lk(cb_mutex_);
                cb = plugin_cb_;
            }
            if (cb) {
                PluginMessage reset{};
                reset.kind = PluginMessage::Kind::ResetAll;
                cb(reset);
            }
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
