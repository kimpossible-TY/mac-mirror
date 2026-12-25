#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "rfb_session.h"

namespace mac_mirror {

static constexpr size_t kMaxPluginMessageBytes = 65536u;
static constexpr size_t kMaxPluginSurfaces = 32u;
static constexpr size_t kMaxPluginProfiles = 32u;
static constexpr size_t kMaxPluginActions = 8u;
static constexpr size_t kMaxPluginKeyRules = 32u;
static constexpr size_t kMaxPluginPointerRules = 16u;
static constexpr uint32_t kPluginProtocolVersion = 1u;

// ============================================================================
// Minimal Strict JSON Value & Parser (zero external dependencies)
// ============================================================================

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool bool_val = false;
    double num_val = 0.0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::vector<std::pair<std::string, JsonValue>> obj_val;

    const JsonValue* Find(const char* key) const noexcept;
    bool IsNull() const noexcept { return type == Type::Null; }
    bool IsBool() const noexcept { return type == Type::Bool; }
    bool IsNumber() const noexcept { return type == Type::Number; }
    bool IsString() const noexcept { return type == Type::String; }
    bool IsArray() const noexcept { return type == Type::Array; }
    bool IsObject() const noexcept { return type == Type::Object; }

    bool GetBool(const char* key, bool fallback = false) const noexcept;
    double GetDouble(const char* key, double fallback = 0.0) const noexcept;
    int64_t GetInt(const char* key, int64_t fallback = 0) const noexcept;
    std::string GetString(const char* key, const std::string& fallback = "") const;
};

bool ParseJsonStrict(const std::string& input,
                     JsonValue* out,
                     size_t max_bytes = kMaxPluginMessageBytes,
                     int max_depth = 16);

std::string JsonEscape(const std::string& input);

// ============================================================================
// Generic UI Primitive & InputProfile Data Model (pv:1)
// ============================================================================

enum class PluginSurfaceKind {
    Card,
    Badge,
    Toast,
    ActionBar,
};

enum class PluginSeverity {
    Info,
    Warn,
    Danger,
};

enum class PluginAnchor {
    TopCenter,
    BottomCenter,
    TopRight,
    TopLeft,
    RemoteRect,
};

enum class PluginActionStyle {
    Primary,
    Danger,
    Ghost,
};

struct PluginShortcut {
    uint32_t vk = 0;
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool win = false;
    std::string display;

    bool valid() const noexcept { return vk != 0 && !(ctrl && alt); }
    bool Matches(uint32_t in_vk, bool in_ctrl, bool in_alt, bool in_shift, bool in_win) const noexcept {
        return valid() && vk == in_vk && ctrl == in_ctrl && alt == in_alt &&
               shift == in_shift && win == in_win;
    }
};

// Parses strings like "Enter", "Esc", "Ctrl+Shift+K", "Alt+1", "F5".
// Permanently rejects Ctrl+Alt+* (reserved for viewer global hotkeys) and modifier-only chords.
bool ParsePluginShortcut(const std::string& spec, PluginShortcut* out);

struct PluginActionButton {
    std::string id;
    std::string label;
    PluginShortcut shortcut{};
    bool has_shortcut = false;
    PluginActionStyle style = PluginActionStyle::Ghost;
};

struct PluginSurface {
    std::string plugin_id;
    std::string id;
    PluginSurfaceKind kind = PluginSurfaceKind::Card;
    PluginAnchor anchor = PluginAnchor::TopCenter;
    PluginSeverity severity = PluginSeverity::Info;
    std::string title;
    std::string body;
    uint32_t dot_color = 0;  // 0xRRGGBB
    bool has_dot_color = false;
    uint32_t remaining_ms = 0;
    uint32_t total_ms = 0;
    uint32_t ttl_ms = 0;
    uint64_t received_steady_ms = 0;
    bool capture_shortcuts = true;
    std::string click_action_id;
    Rect remote_rect{};
    bool has_remote_rect = false;
    std::vector<PluginActionButton> actions;
};

enum class TriStateOverride {
    Auto,
    ForceOff,
    ForceOn,
};

enum class PluginKeyRuleKind {
    RemapKeysym,
    TriggerAction,
};

struct PluginKeyRule {
    PluginShortcut from{};
    PluginKeyRuleKind kind = PluginKeyRuleKind::TriggerAction;
    uint32_t to_keysym = 0;
    bool to_ctrl = false;
    bool to_alt = false;
    bool to_shift = false;
    bool to_super = false;
    std::string action_id;
    std::string plugin_id;
};

enum class PluginPointerButton {
    Middle,
    X1,
    X2,
};

enum class PluginPointerActionKind {
    TriggerAction,
    RemoteKeysymHold,
    RemoteKeysymTap,
};

struct PluginPointerButtonRule {
    PluginPointerButton button = PluginPointerButton::X1;
    bool require_ctrl = false;
    bool require_alt = false;
    bool require_shift = false;
    PluginPointerActionKind kind = PluginPointerActionKind::TriggerAction;
    std::string action_id;
    uint32_t keysym = 0;
    bool mod_ctrl = false;
    bool mod_alt = false;
    bool mod_shift = false;
    bool mod_super = false;
    std::string plugin_id;
};

enum class PluginScrollMode {
    Normal,
    WheelToKeysym,
    WheelToAction,
};

struct PluginScrollRule {
    float scale_v = 1.0f;
    float scale_h = 1.0f;
    bool swap_axes = false;
    PluginScrollMode mode = PluginScrollMode::Normal;
    uint32_t keysym_up = 0;
    uint32_t keysym_down = 0;
    bool mod_ctrl = false;
    bool mod_alt = false;
    bool mod_shift = false;
    bool mod_super = false;
    std::string action_up;
    std::string action_down;
    std::string plugin_id;
};

struct PluginInputProfile {
    std::string plugin_id;
    std::string profile_id;
    bool active = true;
    bool global_scope = false;
    std::vector<uint32_t> target_contexts;
    TriStateOverride magic_typing = TriStateOverride::Auto;
    TriStateOverride predictive_scroll = TriStateOverride::Auto;
    std::vector<PluginKeyRule> key_rules;
    std::vector<PluginPointerButtonRule> pointer_rules;
    bool has_scroll_rule = false;
    PluginScrollRule scroll_rule{};
};

struct EffectiveInputProfile {
    bool active = false;
    TriStateOverride magic_typing = TriStateOverride::Auto;
    TriStateOverride predictive_scroll = TriStateOverride::Auto;
    std::vector<PluginKeyRule> key_rules;
    std::vector<PluginPointerButtonRule> pointer_rules;
    bool has_scroll_rule = false;
    PluginScrollRule scroll_rule{};

    bool ShouldSuppressMagicTyping() const noexcept {
        return active && magic_typing == TriStateOverride::ForceOff;
    }
    bool ShouldSuppressPredictiveScroll() const noexcept {
        return active && predictive_scroll == TriStateOverride::ForceOff;
    }

    const PluginKeyRule* MatchKeyRule(uint32_t vk,
                                      bool ctrl,
                                      bool alt,
                                      bool shift,
                                      bool win) const noexcept;

    const PluginPointerButtonRule* MatchPointerButton(PluginPointerButton btn,
                                                      bool ctrl,
                                                      bool alt,
                                                      bool shift) const noexcept;
};

struct PluginMessage {
    enum class Kind {
        UiUpsert,
        UiRemove,
        UiClear,
        InputProfile,
        InputClear,
        ResetAll,
    };

    Kind kind = Kind::ResetAll;
    std::string plugin_id;
    std::string surface_id;
    std::string profile_id;
    PluginSurface surface{};
    PluginInputProfile input_profile{};
};

// Parses a pv:1 NDJSON line emitted by mac-mirror-helper PluginBroker.
// Requires "pv": 1 and "type" starting with "plugin."; ignores/rejects "v": 1 legacy context lines.
bool ParsePluginMessageJson(const std::string& json_line, uint64_t now_ms, PluginMessage* out);

std::string FormatPluginHelloJson();
std::string FormatPluginEventJson(const std::string& plugin_id,
                                  const std::string& kind,
                                  const std::string& surface_id,
                                  const std::string& action_id);

// ============================================================================
// Thread-Constrained UI & InputProfile State Store (used on viewer UI thread)
// ============================================================================

class PluginStateStore {
public:
    struct ShortcutMatch {
        std::string plugin_id;
        std::string surface_id;
        std::string action_id;
        bool is_dismiss = false;
    };

    bool ApplyMessage(const PluginMessage& msg);
    void ResetAll();

    // Expires toasts past ttl_ms and stale cards past remaining_ms + 3000ms grace.
    bool Tick(uint64_t now_ms);

    // True while any visible card has a running countdown or any toast is fading out.
    bool HasActiveAnimations(uint64_t now_ms) const noexcept;

    std::vector<PluginSurface> SnapshotSurfaces() const;
    size_t surface_count() const noexcept { return surfaces_.size(); }
    size_t profile_count() const noexcept { return profiles_.size(); }

    static uint32_t ComputeRemainingMs(const PluginSurface& s, uint64_t now_ms) noexcept;

    // Dismisses all visible ActionBar surfaces, appending (plugin_id, surface_id) pairs.
    bool DismissActionBars(std::vector<std::pair<std::string, std::string>>* dismissed_out = nullptr);

    // Returns true if (vk, mods) matched a visible Card/ActionBar shortcut (or Esc on ActionBar).
    // Always returns false when secure == true or (ctrl && alt).
    bool MatchSurfaceShortcut(uint32_t vk,
                              bool ctrl,
                              bool alt,
                              bool shift,
                              bool win,
                              bool secure,
                              ShortcutMatch* out) const;

    // Resolves effective 0ms InputProfile for the active anonymous scroll_context.
    // Always returns an empty profile when secure == true.
    EffectiveInputProfile ResolveInputProfile(uint32_t scroll_context, bool secure) const;

private:
    std::vector<PluginSurface> surfaces_;
    std::vector<PluginInputProfile> profiles_;
};

}  // namespace mac_mirror
