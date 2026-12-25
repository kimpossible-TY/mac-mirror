#include "plugin_protocol.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace mac_mirror {

namespace {

// Platform-independent Win32 VK constants (mirrors keymap_win32.h without circular header deps).
constexpr uint32_t kVkBack   = 0x08;
constexpr uint32_t kVkTab    = 0x09;
constexpr uint32_t kVkReturn = 0x0D;
constexpr uint32_t kVkEscape = 0x1B;
constexpr uint32_t kVkSpace  = 0x20;
constexpr uint32_t kVkPrior  = 0x21;
constexpr uint32_t kVkNext   = 0x22;
constexpr uint32_t kVkEnd    = 0x23;
constexpr uint32_t kVkHome   = 0x24;
constexpr uint32_t kVkLeft   = 0x25;
constexpr uint32_t kVkUp     = 0x26;
constexpr uint32_t kVkRight  = 0x27;
constexpr uint32_t kVkDown   = 0x28;
constexpr uint32_t kVkDelete = 0x2E;
constexpr uint32_t kVkF1     = 0x70;

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return s;
}

bool IsValidPluginId(const std::string& id) noexcept {
    if (id.empty() || id.size() > 32u) return false;
    const unsigned char c0 = static_cast<unsigned char>(id[0]);
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= '0' && c0 <= '9'))) return false;
    for (char ch : id) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

void AppendUtf8(std::string* out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out->push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out->push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out->push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out->push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

class JsonParser {
public:
    JsonParser(const std::string& input, int max_depth) : s_(input), max_depth_(max_depth) {}

    bool Parse(JsonValue* out) {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    void SkipWs() noexcept {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseHex4(uint32_t* out) noexcept {
        if (pos_ + 4u > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        *out = v;
        return true;
    }

    bool ParseString(std::string* out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out->clear();
        while (pos_ < s_.size()) {
            const unsigned char ch = static_cast<unsigned char>(s_[pos_++]);
            if (ch == '"') {
                return true;
            }
            if (ch < 0x20u) {
                return false;
            }
            if (ch != '\\') {
                out->push_back(static_cast<char>(ch));
                continue;
            }
            if (pos_ >= s_.size()) return false;
            const char esc = s_[pos_++];
            switch (esc) {
                case '"':  out->push_back('"'); break;
                case '\\': out->push_back('\\'); break;
                case '/':  out->push_back('/'); break;
                case 'b':  out->push_back('\b'); break;
                case 'f':  out->push_back('\f'); break;
                case 'n':  out->push_back('\n'); break;
                case 'r':  out->push_back('\r'); break;
                case 't':  out->push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!ParseHex4(&cp)) return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2u <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1u] == 'u') {
                            pos_ += 2u;
                            uint32_t low = 0;
                            if (!ParseHex4(&low) || low < 0xDC00u || low > 0xDFFFu) return false;
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                        } else {
                            return false;
                        }
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        return false;
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    bool ParseNumber(double* out) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        const std::string tok = s_.substr(start, pos_ - start);
        char* end_ptr = nullptr;
        const double val = std::strtod(tok.c_str(), &end_ptr);
        if (end_ptr != tok.c_str() + tok.size() || !std::isfinite(val)) return false;
        *out = val;
        return true;
    }

    bool ParseArray(JsonValue* out, int depth) {
        ++pos_;  // '['
        out->type = JsonValue::Type::Array;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            if (out->arr_val.size() >= 256u) return false;
            JsonValue elem;
            if (!ParseValue(&elem, depth + 1)) return false;
            out->arr_val.push_back(std::move(elem));
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
            SkipWs();
        }
        return false;
    }

    bool ParseObject(JsonValue* out, int depth) {
        ++pos_;  // '{'
        out->type = JsonValue::Type::Object;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            if (out->obj_val.size() >= 128u) return false;
            std::string key;
            if (!ParseString(&key)) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            SkipWs();
            JsonValue val;
            if (!ParseValue(&val, depth + 1)) return false;
            out->obj_val.emplace_back(std::move(key), std::move(val));
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
            SkipWs();
        }
        return false;
    }

    bool ParseValue(JsonValue* out, int depth) {
        if (depth > max_depth_ || pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') return ParseObject(out, depth);
        if (c == '[') return ParseArray(out, depth);
        if (c == '"') {
            out->type = JsonValue::Type::String;
            return ParseString(&out->str_val);
        }
        if (c == 't' && s_.compare(pos_, 4u, "true") == 0) {
            out->type = JsonValue::Type::Bool;
            out->bool_val = true;
            pos_ += 4u;
            return true;
        }
        if (c == 'f' && s_.compare(pos_, 5u, "false") == 0) {
            out->type = JsonValue::Type::Bool;
            out->bool_val = false;
            pos_ += 5u;
            return true;
        }
        if (c == 'n' && s_.compare(pos_, 4u, "null") == 0) {
            out->type = JsonValue::Type::Null;
            pos_ += 4u;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            out->type = JsonValue::Type::Number;
            return ParseNumber(&out->num_val);
        }
        return false;
    }

    const std::string& s_;
    int max_depth_;
    size_t pos_ = 0;
};

bool ParseHexColor(const std::string& s, uint32_t* out) noexcept {
    if (s.empty()) return false;
    size_t off = (s[0] == '#') ? 1u : 0u;
    if (s.size() - off != 6u) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < 6u; ++i) {
        const char c = s[off + i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
        else return false;
    }
    *out = v;
    return true;
}

uint32_t ResolveKeysymValue(const JsonValue* v) noexcept {
    if (!v) return 0;
    if (v->IsNumber()) {
        if (v->num_val > 0.0 && v->num_val <= 0x1FFFFFFF && std::floor(v->num_val) == v->num_val) {
            return static_cast<uint32_t>(v->num_val);
        }
        return 0;
    }
    if (!v->IsString() || v->str_val.empty()) return 0;
    const std::string& raw = v->str_val;
    if (raw.size() == 1u) {
        const unsigned char c = static_cast<unsigned char>(raw[0]);
        if (c >= 0x20u && c <= 0x7Eu) return static_cast<uint32_t>(c);
        return 0;
    }
    const std::string lower = ToLowerAscii(raw);
    if (lower == "return" || lower == "enter") return rfb_keysym::kReturn;
    if (lower == "escape" || lower == "esc") return rfb_keysym::kEscape;
    if (lower == "tab") return rfb_keysym::kTab;
    if (lower == "backspace") return rfb_keysym::kBackSpace;
    if (lower == "delete" || lower == "del") return rfb_keysym::kDelete;
    if (lower == "space") return 0x0020u;
    if (lower == "up") return rfb_keysym::kUp;
    if (lower == "down") return rfb_keysym::kDown;
    if (lower == "left") return rfb_keysym::kLeft;
    if (lower == "right") return rfb_keysym::kRight;
    if (lower == "home") return rfb_keysym::kHome;
    if (lower == "end") return rfb_keysym::kEnd;
    if (lower == "page_up" || lower == "pageup") return rfb_keysym::kPageUp;
    if (lower == "page_down" || lower == "pagedown") return rfb_keysym::kPageDown;
    if (lower == "plus") return '+';
    if (lower == "minus") return '-';
    if (lower == "equal") return '=';
    if (lower == "bracketleft") return '[';
    if (lower == "bracketright") return ']';
    if (lower.size() >= 2u && lower[0] == 'f') {
        int n = std::atoi(lower.c_str() + 1);
        if (n >= 1 && n <= 12) return rfb_keysym::kF1 + static_cast<uint32_t>(n - 1);
    }
    return 0;
}

TriStateOverride ParseTriState(const std::string& s) noexcept {
    const std::string l = ToLowerAscii(s);
    if (l == "off" || l == "false" || l == "disable" || l == "disabled") return TriStateOverride::ForceOff;
    if (l == "on" || l == "true" || l == "enable" || l == "enabled") return TriStateOverride::ForceOn;
    return TriStateOverride::Auto;
}

bool ParseInputProfileObject(const JsonValue& root, const std::string& plugin_id, PluginInputProfile* out) {
    PluginInputProfile p{};
    p.plugin_id = plugin_id;
    p.profile_id = root.GetString("profile_id", "default");
    if (p.profile_id.empty()) p.profile_id = "default";
    p.active = root.GetBool("active", true);
    const std::string scope = ToLowerAscii(root.GetString("scope", "foreground"));
    p.global_scope = (scope == "global");

    if (const JsonValue* ctx_arr = root.Find("target_contexts"); ctx_arr && ctx_arr->IsArray()) {
        for (const auto& item : ctx_arr->arr_val) {
            if (item.IsNumber() && item.num_val > 0.0 && item.num_val < 16777216.0 &&
                std::floor(item.num_val) == item.num_val) {
                p.target_contexts.push_back(static_cast<uint32_t>(item.num_val));
                if (p.target_contexts.size() >= 64u) break;
            }
        }
    }

    if (const JsonValue* mt = root.Find("magic_typing")) {
        if (mt->IsString()) p.magic_typing = ParseTriState(mt->str_val);
        else if (mt->IsBool()) p.magic_typing = mt->bool_val ? TriStateOverride::ForceOn : TriStateOverride::ForceOff;
    }
    if (const JsonValue* ps = root.Find("predictive_scroll")) {
        if (ps->IsString()) p.predictive_scroll = ParseTriState(ps->str_val);
        else if (ps->IsBool()) p.predictive_scroll = ps->bool_val ? TriStateOverride::ForceOn : TriStateOverride::ForceOff;
    }

    if (const JsonValue* karr = root.Find("key_rules"); karr && karr->IsArray()) {
        for (const auto& item : karr->arr_val) {
            if (!item.IsObject() || p.key_rules.size() >= kMaxPluginKeyRules) break;
            PluginShortcut from{};
            if (!ParsePluginShortcut(item.GetString("from"), &from)) continue;
            PluginKeyRule rule{};
            rule.from = std::move(from);
            rule.plugin_id = plugin_id;
            const std::string kind = ToLowerAscii(item.GetString("kind", "trigger_action"));
            if (kind == "remap_keysym" || kind == "remap") {
                rule.kind = PluginKeyRuleKind::RemapKeysym;
                rule.to_keysym = ResolveKeysymValue(item.Find("to_keysym"));
                if (rule.to_keysym == 0) continue;
                rule.to_ctrl = item.GetBool("to_ctrl", false);
                rule.to_alt = item.GetBool("to_alt", false);
                rule.to_shift = item.GetBool("to_shift", false);
                rule.to_super = item.GetBool("to_super", false);
            } else if (kind == "trigger_action" || kind == "action") {
                rule.kind = PluginKeyRuleKind::TriggerAction;
                rule.action_id = item.GetString("action_id");
                if (rule.action_id.empty()) continue;
            } else {
                continue;
            }
            p.key_rules.push_back(std::move(rule));
        }
    }

    if (const JsonValue* parr = root.Find("pointer_rules"); parr && parr->IsArray()) {
        for (const auto& item : parr->arr_val) {
            if (!item.IsObject() || p.pointer_rules.size() >= kMaxPluginPointerRules) break;
            PluginPointerButtonRule rule{};
            rule.plugin_id = plugin_id;
            const std::string btn = ToLowerAscii(item.GetString("button"));
            if (btn == "middle" || btn == "mbutton") rule.button = PluginPointerButton::Middle;
            else if (btn == "x1" || btn == "xbutton1" || btn == "back") rule.button = PluginPointerButton::X1;
            else if (btn == "x2" || btn == "xbutton2" || btn == "forward") rule.button = PluginPointerButton::X2;
            else continue;
            rule.require_ctrl = item.GetBool("ctrl", false);
            rule.require_alt = item.GetBool("alt", false);
            rule.require_shift = item.GetBool("shift", false);
            const std::string kind = ToLowerAscii(item.GetString("kind", "trigger_action"));
            if (kind == "remote_keysym_hold" || kind == "hold") {
                rule.kind = PluginPointerActionKind::RemoteKeysymHold;
                rule.keysym = ResolveKeysymValue(item.Find("keysym"));
                if (rule.keysym == 0) continue;
            } else if (kind == "remote_keysym_tap" || kind == "tap") {
                rule.kind = PluginPointerActionKind::RemoteKeysymTap;
                rule.keysym = ResolveKeysymValue(item.Find("keysym"));
                if (rule.keysym == 0) continue;
            } else if (kind == "trigger_action" || kind == "action") {
                rule.kind = PluginPointerActionKind::TriggerAction;
                rule.action_id = item.GetString("action_id");
                if (rule.action_id.empty()) continue;
            } else {
                continue;
            }
            rule.mod_ctrl = item.GetBool("mod_ctrl", false);
            rule.mod_alt = item.GetBool("mod_alt", false);
            rule.mod_shift = item.GetBool("mod_shift", false);
            rule.mod_super = item.GetBool("mod_super", false);
            p.pointer_rules.push_back(std::move(rule));
        }
    }

    if (const JsonValue* sr = root.Find("scroll_rule"); sr && sr->IsObject()) {
        PluginScrollRule s{};
        s.plugin_id = plugin_id;
        s.scale_v = std::clamp(static_cast<float>(sr->GetDouble("scale_v", 1.0)), 0.1f, 5.0f);
        s.scale_h = std::clamp(static_cast<float>(sr->GetDouble("scale_h", 1.0)), 0.1f, 5.0f);
        s.swap_axes = sr->GetBool("swap_axes", false);
        const std::string mode = ToLowerAscii(sr->GetString("mode", "normal"));
        if (mode == "wheel_to_keysym" || mode == "keysym") {
            s.mode = PluginScrollMode::WheelToKeysym;
            s.keysym_up = ResolveKeysymValue(sr->Find("keysym_up"));
            s.keysym_down = ResolveKeysymValue(sr->Find("keysym_down"));
            s.mod_ctrl = sr->GetBool("mod_ctrl", false);
            s.mod_alt = sr->GetBool("mod_alt", false);
            s.mod_shift = sr->GetBool("mod_shift", false);
            s.mod_super = sr->GetBool("mod_super", false);
            if (s.keysym_up == 0 && s.keysym_down == 0) s.mode = PluginScrollMode::Normal;
        } else if (mode == "wheel_to_action" || mode == "action") {
            s.mode = PluginScrollMode::WheelToAction;
            s.action_up = sr->GetString("action_up");
            s.action_down = sr->GetString("action_down");
            if (s.action_up.empty() && s.action_down.empty()) s.mode = PluginScrollMode::Normal;
        } else {
            s.mode = PluginScrollMode::Normal;
        }
        p.has_scroll_rule = true;
        p.scroll_rule = std::move(s);
    }

    *out = std::move(p);
    return true;
}

bool ParseSurfaceObject(const JsonValue& root,
                        const std::string& plugin_id,
                        uint64_t now_ms,
                        PluginSurface* out) {
    const std::string id = root.GetString("id");
    if (id.empty() || id.size() > 64u) return false;

    PluginSurface s{};
    s.plugin_id = plugin_id;
    s.id = id;
    s.received_steady_ms = now_ms;

    const std::string kind = ToLowerAscii(root.GetString("surface", root.GetString("kind", "card")));
    if (kind == "card") s.kind = PluginSurfaceKind::Card;
    else if (kind == "badge") s.kind = PluginSurfaceKind::Badge;
    else if (kind == "toast") s.kind = PluginSurfaceKind::Toast;
    else if (kind == "action_bar" || kind == "actionbar") s.kind = PluginSurfaceKind::ActionBar;
    else return false;

    const std::string anchor = ToLowerAscii(root.GetString("anchor", ""));
    if (anchor == "top_center") s.anchor = PluginAnchor::TopCenter;
    else if (anchor == "bottom_center") s.anchor = PluginAnchor::BottomCenter;
    else if (anchor == "top_right") s.anchor = PluginAnchor::TopRight;
    else if (anchor == "top_left") s.anchor = PluginAnchor::TopLeft;
    else if (anchor == "remote_rect") s.anchor = PluginAnchor::RemoteRect;
    else if (s.kind == PluginSurfaceKind::Badge) s.anchor = PluginAnchor::TopRight;
    else if (s.kind == PluginSurfaceKind::Toast || s.kind == PluginSurfaceKind::ActionBar) {
        s.anchor = PluginAnchor::BottomCenter;
    } else {
        s.anchor = PluginAnchor::TopCenter;
    }

    const std::string sev = ToLowerAscii(root.GetString("severity", "info"));
    if (sev == "warn" || sev == "warning") s.severity = PluginSeverity::Warn;
    else if (sev == "danger" || sev == "error" || sev == "critical") s.severity = PluginSeverity::Danger;
    else s.severity = PluginSeverity::Info;

    s.title = root.GetString("title");
    s.body = root.GetString("body");
    if (s.title.size() > 256u) s.title.resize(256u);
    if (s.body.size() > 1024u) s.body.resize(1024u);

    uint32_t dot_rgb = 0;
    if (ParseHexColor(root.GetString("dot_color"), &dot_rgb)) {
        s.dot_color = dot_rgb;
        s.has_dot_color = true;
    }

    const int64_t rem = root.GetInt("remaining_ms", 0);
    const int64_t tot = root.GetInt("total_ms", 0);
    const int64_t ttl = root.GetInt("ttl_ms", 0);
    s.remaining_ms = rem > 0 ? static_cast<uint32_t>(std::min<int64_t>(rem, 3600000)) : 0u;
    s.total_ms = tot > 0 ? static_cast<uint32_t>(std::min<int64_t>(tot, 3600000)) : 0u;
    s.ttl_ms = ttl > 0 ? static_cast<uint32_t>(std::min<int64_t>(ttl, 120000)) : 0u;
    if (s.kind == PluginSurfaceKind::Toast && s.ttl_ms == 0u) {
        s.ttl_ms = 3500u;
    }
    s.capture_shortcuts = root.GetBool("capture_shortcuts", true);
    s.click_action_id = root.GetString("click_action_id");

    if (const JsonValue* rr = root.Find("remote_rect"); rr && rr->IsObject()) {
        const int64_t rx = rr->GetInt("x", 0);
        const int64_t ry = rr->GetInt("y", 0);
        const int64_t rw = rr->GetInt("w", 0);
        const int64_t rh = rr->GetInt("h", 0);
        if (rw > 0 && rh > 0 && rx >= 0 && ry >= 0 && rx < 65535 && ry < 65535) {
            s.remote_rect.x = static_cast<uint16_t>(rx);
            s.remote_rect.y = static_cast<uint16_t>(ry);
            s.remote_rect.w = static_cast<uint16_t>(std::min<int64_t>(rw, 65535));
            s.remote_rect.h = static_cast<uint16_t>(std::min<int64_t>(rh, 65535));
            s.has_remote_rect = true;
        }
    }

    if (const JsonValue* actions = root.Find("actions"); actions && actions->IsArray()) {
        for (const auto& item : actions->arr_val) {
            if (!item.IsObject() || s.actions.size() >= kMaxPluginActions) break;
            PluginActionButton btn{};
            btn.id = item.GetString("id");
            btn.label = item.GetString("label");
            if (btn.id.empty() || btn.label.empty()) continue;
            if (btn.label.size() > 64u) btn.label.resize(64u);
            const std::string sc_str = item.GetString("shortcut");
            if (!sc_str.empty() && ParsePluginShortcut(sc_str, &btn.shortcut)) {
                btn.has_shortcut = true;
            }
            const std::string st = ToLowerAscii(item.GetString("style", "ghost"));
            if (st == "primary") btn.style = PluginActionStyle::Primary;
            else if (st == "danger") btn.style = PluginActionStyle::Danger;
            else btn.style = PluginActionStyle::Ghost;
            s.actions.push_back(std::move(btn));
        }
    }

    *out = std::move(s);
    return true;
}

}  // namespace

const JsonValue* JsonValue::Find(const char* key) const noexcept {
    if (type != Type::Object || !key) return nullptr;
    for (const auto& kv : obj_val) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

bool JsonValue::GetBool(const char* key, bool fallback) const noexcept {
    const JsonValue* v = Find(key);
    return (v && v->type == Type::Bool) ? v->bool_val : fallback;
}

double JsonValue::GetDouble(const char* key, double fallback) const noexcept {
    const JsonValue* v = Find(key);
    return (v && v->type == Type::Number) ? v->num_val : fallback;
}

int64_t JsonValue::GetInt(const char* key, int64_t fallback) const noexcept {
    const JsonValue* v = Find(key);
    if (!v || v->type != Type::Number) return fallback;
    if (!std::isfinite(v->num_val)) return fallback;
    return static_cast<int64_t>(std::llround(v->num_val));
}

std::string JsonValue::GetString(const char* key, const std::string& fallback) const {
    const JsonValue* v = Find(key);
    return (v && v->type == Type::String) ? v->str_val : fallback;
}

bool ParseJsonStrict(const std::string& input, JsonValue* out, size_t max_bytes, int max_depth) {
    if (!out || input.empty() || input.size() > max_bytes || max_depth <= 0) return false;
    JsonValue parsed;
    JsonParser parser(input, max_depth);
    if (!parser.Parse(&parsed)) return false;
    *out = std::move(parsed);
    return true;
}

std::string JsonEscape(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8u);
    for (unsigned char c : input) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool ParsePluginShortcut(const std::string& spec, PluginShortcut* out) {
    if (!out || spec.empty() || spec.size() > 64u) return false;
    PluginShortcut sc{};
    sc.display = spec;

    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= spec.size()) {
        size_t plus = spec.find('+', start);
        if (plus == std::string::npos) {
            parts.push_back(spec.substr(start));
            break;
        }
        parts.push_back(spec.substr(start, plus - start));
        start = plus + 1u;
    }
    if (parts.empty()) return false;

    std::string key_tok;
    for (size_t i = 0; i < parts.size(); ++i) {
        std::string tok = parts[i];
        while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.front()))) tok.erase(tok.begin());
        while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.back()))) tok.pop_back();
        if (tok.empty()) return false;
        const std::string lower = ToLowerAscii(tok);
        if (i + 1u < parts.size()) {
            if (lower == "ctrl" || lower == "control") sc.ctrl = true;
            else if (lower == "alt" || lower == "option" || lower == "opt") sc.alt = true;
            else if (lower == "shift") sc.shift = true;
            else if (lower == "win" || lower == "super" || lower == "meta" || lower == "cmd") sc.win = true;
            else return false;
        } else {
            key_tok = tok;
        }
    }

    // Reserve Ctrl+Alt+* permanently for viewer global hotkeys.
    if (sc.ctrl && sc.alt) return false;

    const std::string kl = ToLowerAscii(key_tok);
    if (kl == "enter" || kl == "return") sc.vk = kVkReturn;
    else if (kl == "esc" || kl == "escape") sc.vk = kVkEscape;
    else if (kl == "space") sc.vk = kVkSpace;
    else if (kl == "tab") sc.vk = kVkTab;
    else if (kl == "backspace" || kl == "back") sc.vk = kVkBack;
    else if (kl == "delete" || kl == "del") sc.vk = kVkDelete;
    else if (kl == "up") sc.vk = kVkUp;
    else if (kl == "down") sc.vk = kVkDown;
    else if (kl == "left") sc.vk = kVkLeft;
    else if (kl == "right") sc.vk = kVkRight;
    else if (kl == "home") sc.vk = kVkHome;
    else if (kl == "end") sc.vk = kVkEnd;
    else if (kl == "pageup" || kl == "page_up") sc.vk = kVkPrior;
    else if (kl == "pagedown" || kl == "page_down") sc.vk = kVkNext;
    else if (kl.size() == 1u && kl[0] >= 'a' && kl[0] <= 'z') {
        sc.vk = static_cast<uint32_t>('A' + (kl[0] - 'a'));
    } else if (kl.size() == 1u && kl[0] >= '0' && kl[0] <= '9') {
        sc.vk = static_cast<uint32_t>(kl[0]);
    } else if (kl.size() >= 2u && kl[0] == 'f') {
        int n = 0;
        for (size_t i = 1u; i < kl.size(); ++i) {
            if (kl[i] < '0' || kl[i] > '9') return false;
            n = n * 10 + (kl[i] - '0');
        }
        if (n < 1 || n > 12) return false;
        sc.vk = kVkF1 + static_cast<uint32_t>(n - 1);
    } else {
        return false;
    }

    *out = std::move(sc);
    return true;
}

const PluginKeyRule* EffectiveInputProfile::MatchKeyRule(uint32_t vk,
                                                         bool ctrl,
                                                         bool alt,
                                                         bool shift,
                                                         bool win) const noexcept {
    if (!active || (ctrl && alt)) return nullptr;
    for (auto it = key_rules.rbegin(); it != key_rules.rend(); ++it) {
        if (it->from.Matches(vk, ctrl, alt, shift, win)) {
            return &(*it);
        }
    }
    return nullptr;
}

const PluginPointerButtonRule* EffectiveInputProfile::MatchPointerButton(PluginPointerButton btn,
                                                                           bool ctrl,
                                                                           bool alt,
                                                                           bool shift) const noexcept {
    if (!active) return nullptr;
    for (auto it = pointer_rules.rbegin(); it != pointer_rules.rend(); ++it) {
        if (it->button == btn && it->require_ctrl == ctrl &&
            it->require_alt == alt && it->require_shift == shift) {
            return &(*it);
        }
    }
    return nullptr;
}

bool ParsePluginMessageJson(const std::string& json_line, uint64_t now_ms, PluginMessage* out) {
    if (!out || json_line.empty() || json_line.size() > kMaxPluginMessageBytes) return false;
    // Fast-path rejection for legacy v:1 context / clipboard lines before full parse.
    if (json_line.find("\"pv\"") == std::string::npos ||
        json_line.find("\"plugin.") == std::string::npos) {
        return false;
    }

    JsonValue root;
    if (!ParseJsonStrict(json_line, &root, kMaxPluginMessageBytes, 16) || !root.IsObject()) {
        return false;
    }
    // Reject any line carrying legacy "v" field so namespaces remain strictly disjoint.
    if (root.Find("v") != nullptr) return false;
    const JsonValue* pv = root.Find("pv");
    if (!pv || !pv->IsNumber() || pv->num_val != static_cast<double>(kPluginProtocolVersion)) {
        return false;
    }

    const std::string type = root.GetString("type");
    const std::string plugin_id = root.GetString("plugin");
    if (!IsValidPluginId(plugin_id)) return false;

    PluginMessage msg{};
    msg.plugin_id = plugin_id;

    if (type == "plugin.ui.upsert") {
        msg.kind = PluginMessage::Kind::UiUpsert;
        if (!ParseSurfaceObject(root, plugin_id, now_ms, &msg.surface)) return false;
        msg.surface_id = msg.surface.id;
    } else if (type == "plugin.ui.remove") {
        msg.kind = PluginMessage::Kind::UiRemove;
        msg.surface_id = root.GetString("id");
        if (msg.surface_id.empty()) return false;
    } else if (type == "plugin.ui.clear") {
        msg.kind = PluginMessage::Kind::UiClear;
    } else if (type == "plugin.input.profile") {
        msg.kind = PluginMessage::Kind::InputProfile;
        if (!ParseInputProfileObject(root, plugin_id, &msg.input_profile)) return false;
        msg.profile_id = msg.input_profile.profile_id;
    } else if (type == "plugin.input.clear") {
        msg.kind = PluginMessage::Kind::InputClear;
        msg.profile_id = root.GetString("profile_id");
    } else {
        return false;
    }

    *out = std::move(msg);
    return true;
}

std::string FormatPluginHelloJson() {
    return "{\"cmd\":\"plugin_hello\",\"pv\":1,\"caps\":[\"ui.card\",\"ui.badge\",\"ui.toast\",\"ui.action_bar\",\"input.profile\"]}\n";
}

std::string FormatPluginEventJson(const std::string& plugin_id,
                                  const std::string& kind,
                                  const std::string& surface_id,
                                  const std::string& action_id) {
    return "{\"cmd\":\"plugin_event\",\"pv\":1,\"plugin\":\"" + JsonEscape(plugin_id) +
           "\",\"kind\":\"" + JsonEscape(kind) +
           "\",\"surface_id\":\"" + JsonEscape(surface_id) +
           "\",\"action_id\":\"" + JsonEscape(action_id) + "\"}\n";
}

bool PluginStateStore::ApplyMessage(const PluginMessage& msg) {
    switch (msg.kind) {
        case PluginMessage::Kind::ResetAll: {
            const bool had_any = !surfaces_.empty() || !profiles_.empty();
            ResetAll();
            return had_any;
        }
        case PluginMessage::Kind::UiUpsert: {
            auto it = std::find_if(surfaces_.begin(), surfaces_.end(), [&](const PluginSurface& s) {
                return s.plugin_id == msg.surface.plugin_id && s.id == msg.surface.id;
            });
            if (it != surfaces_.end()) {
                *it = msg.surface;
                return true;
            }
            if (surfaces_.size() >= kMaxPluginSurfaces) {
                surfaces_.erase(surfaces_.begin());
            }
            surfaces_.push_back(msg.surface);
            return true;
        }
        case PluginMessage::Kind::UiRemove: {
            const size_t before = surfaces_.size();
            surfaces_.erase(
                std::remove_if(surfaces_.begin(), surfaces_.end(), [&](const PluginSurface& s) {
                    return s.plugin_id == msg.plugin_id && s.id == msg.surface_id;
                }),
                surfaces_.end());
            return surfaces_.size() != before;
        }
        case PluginMessage::Kind::UiClear: {
            const size_t before = surfaces_.size();
            surfaces_.erase(
                std::remove_if(surfaces_.begin(), surfaces_.end(), [&](const PluginSurface& s) {
                    return s.plugin_id == msg.plugin_id;
                }),
                surfaces_.end());
            return surfaces_.size() != before;
        }
        case PluginMessage::Kind::InputProfile: {
            auto it = std::find_if(profiles_.begin(), profiles_.end(), [&](const PluginInputProfile& p) {
                return p.plugin_id == msg.input_profile.plugin_id && p.profile_id == msg.input_profile.profile_id;
            });
            if (it != profiles_.end()) {
                *it = msg.input_profile;
                return true;
            }
            if (profiles_.size() >= kMaxPluginProfiles) {
                profiles_.erase(profiles_.begin());
            }
            profiles_.push_back(msg.input_profile);
            return true;
        }
        case PluginMessage::Kind::InputClear: {
            const size_t before = profiles_.size();
            profiles_.erase(
                std::remove_if(profiles_.begin(), profiles_.end(), [&](const PluginInputProfile& p) {
                    if (p.plugin_id != msg.plugin_id) return false;
                    return msg.profile_id.empty() || p.profile_id == msg.profile_id;
                }),
                profiles_.end());
            return profiles_.size() != before;
        }
    }
    return false;
}

void PluginStateStore::ResetAll() {
    surfaces_.clear();
    profiles_.clear();
}

uint32_t PluginStateStore::ComputeRemainingMs(const PluginSurface& s, uint64_t now_ms) noexcept {
    if (s.remaining_ms == 0u) return 0u;
    if (now_ms <= s.received_steady_ms) return s.remaining_ms;
    const uint64_t elapsed = now_ms - s.received_steady_ms;
    if (elapsed >= static_cast<uint64_t>(s.remaining_ms)) return 0u;
    return static_cast<uint32_t>(static_cast<uint64_t>(s.remaining_ms) - elapsed);
}

bool PluginStateStore::Tick(uint64_t now_ms) {
    const size_t before = surfaces_.size();
    surfaces_.erase(
        std::remove_if(surfaces_.begin(), surfaces_.end(), [&](const PluginSurface& s) {
            if (s.kind == PluginSurfaceKind::Toast && s.ttl_ms > 0u) {
                return now_ms >= s.received_steady_ms + static_cast<uint64_t>(s.ttl_ms);
            }
            if (s.kind == PluginSurfaceKind::Card && s.total_ms > 0u && s.remaining_ms > 0u) {
                return now_ms > s.received_steady_ms + static_cast<uint64_t>(s.remaining_ms) + 3000u;
            }
            return false;
        }),
        surfaces_.end());
    return surfaces_.size() != before;
}

bool PluginStateStore::HasActiveAnimations(uint64_t now_ms) const noexcept {
    for (const auto& s : surfaces_) {
        if (s.kind == PluginSurfaceKind::Card && s.total_ms > 0u && ComputeRemainingMs(s, now_ms) > 0u) {
            return true;
        }
        if (s.kind == PluginSurfaceKind::Toast && s.ttl_ms > 0u &&
            now_ms < s.received_steady_ms + static_cast<uint64_t>(s.ttl_ms)) {
            return true;
        }
    }
    return false;
}

std::vector<PluginSurface> PluginStateStore::SnapshotSurfaces() const {
    return surfaces_;
}

bool PluginStateStore::DismissActionBars(std::vector<std::pair<std::string, std::string>>* dismissed_out) {
    const size_t before = surfaces_.size();
    surfaces_.erase(
        std::remove_if(surfaces_.begin(), surfaces_.end(), [&](const PluginSurface& s) {
            if (s.kind == PluginSurfaceKind::ActionBar) {
                if (dismissed_out) {
                    dismissed_out->emplace_back(s.plugin_id, s.id);
                }
                return true;
            }
            return false;
        }),
        surfaces_.end());
    return surfaces_.size() != before;
}

bool PluginStateStore::MatchSurfaceShortcut(uint32_t vk,
                                            bool ctrl,
                                            bool alt,
                                            bool shift,
                                            bool win,
                                            bool secure,
                                            ShortcutMatch* out) const {
    if (secure || (ctrl && alt)) return false;
    for (auto it = surfaces_.rbegin(); it != surfaces_.rend(); ++it) {
        const PluginSurface& s = *it;
        if (!s.capture_shortcuts) continue;
        if (s.kind != PluginSurfaceKind::Card && s.kind != PluginSurfaceKind::ActionBar) continue;
        for (const auto& btn : s.actions) {
            if (btn.has_shortcut && btn.shortcut.Matches(vk, ctrl, alt, shift, win)) {
                if (out) {
                    out->plugin_id = s.plugin_id;
                    out->surface_id = s.id;
                    out->action_id = btn.id;
                    out->is_dismiss = false;
                }
                return true;
            }
        }
        if (s.kind == PluginSurfaceKind::ActionBar && vk == kVkEscape &&
            !ctrl && !alt && !shift && !win) {
            if (out) {
                out->plugin_id = s.plugin_id;
                out->surface_id = s.id;
                out->action_id.clear();
                out->is_dismiss = true;
            }
            return true;
        }
    }
    return false;
}

EffectiveInputProfile PluginStateStore::ResolveInputProfile(uint32_t scroll_context, bool secure) const {
    EffectiveInputProfile out{};
    if (secure) return out;

    auto merge = [&](const PluginInputProfile& p) {
        out.active = true;
        if (p.magic_typing != TriStateOverride::Auto) {
            out.magic_typing = p.magic_typing;
        }
        if (p.predictive_scroll != TriStateOverride::Auto) {
            out.predictive_scroll = p.predictive_scroll;
        }
        for (const auto& kr : p.key_rules) {
            out.key_rules.push_back(kr);
        }
        for (const auto& pr : p.pointer_rules) {
            out.pointer_rules.push_back(pr);
        }
        if (p.has_scroll_rule) {
            out.has_scroll_rule = true;
            out.scroll_rule = p.scroll_rule;
        }
    };

    // Pass 1: active global profiles.
    for (const auto& p : profiles_) {
        if (p.active && p.global_scope) {
            merge(p);
        }
    }
    // Pass 2: active foreground profiles matching current anonymous scroll_context (higher priority).
    if (scroll_context != 0u) {
        for (const auto& p : profiles_) {
            if (!p.active || p.global_scope) continue;
            if (std::find(p.target_contexts.begin(), p.target_contexts.end(), scroll_context) !=
                p.target_contexts.end()) {
                merge(p);
            }
        }
    }
    return out;
}

}  // namespace mac_mirror
