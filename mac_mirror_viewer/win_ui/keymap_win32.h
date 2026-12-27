#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "magic_text_overlay.h"
#include "rfb_session.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mac_mirror {

// Standard Win32 virtual-key codes kept platform-independent so unit tests can
// validate Windows -> macOS key mapping on macOS/Linux as well as Windows.
namespace win_vk {
constexpr uint32_t kBack       = 0x08;
constexpr uint32_t kTab        = 0x09;
constexpr uint32_t kReturn     = 0x0D;
constexpr uint32_t kShift      = 0x10;
constexpr uint32_t kControl    = 0x11;
constexpr uint32_t kMenu       = 0x12;
constexpr uint32_t kPause      = 0x13;
constexpr uint32_t kCapital    = 0x14;
constexpr uint32_t kHangul     = 0x15;  // VK_KANA / VK_HANGUL
constexpr uint32_t kHanja      = 0x19;  // VK_KANJI / VK_HANJA
constexpr uint32_t kEscape     = 0x1B;
constexpr uint32_t kSpace      = 0x20;
constexpr uint32_t kPrior      = 0x21;
constexpr uint32_t kNext       = 0x22;
constexpr uint32_t kEnd        = 0x23;
constexpr uint32_t kHome       = 0x24;
constexpr uint32_t kLeft       = 0x25;
constexpr uint32_t kUp         = 0x26;
constexpr uint32_t kRight      = 0x27;
constexpr uint32_t kDown       = 0x28;
constexpr uint32_t kInsert     = 0x2D;
constexpr uint32_t kDelete     = 0x2E;
constexpr uint32_t kLWin       = 0x5B;
constexpr uint32_t kRWin       = 0x5C;
constexpr uint32_t kNumpad0    = 0x60;
constexpr uint32_t kNumpad1    = 0x61;
constexpr uint32_t kNumpad2    = 0x62;
constexpr uint32_t kNumpad3    = 0x63;
constexpr uint32_t kNumpad4    = 0x64;
constexpr uint32_t kNumpad5    = 0x65;
constexpr uint32_t kNumpad6    = 0x66;
constexpr uint32_t kNumpad7    = 0x67;
constexpr uint32_t kNumpad8    = 0x68;
constexpr uint32_t kNumpad9    = 0x69;
constexpr uint32_t kMultiply   = 0x6A;
constexpr uint32_t kAdd        = 0x6B;
constexpr uint32_t kSubtract   = 0x6D;
constexpr uint32_t kDecimal    = 0x6E;
constexpr uint32_t kDivide     = 0x6F;
constexpr uint32_t kF1         = 0x70;
constexpr uint32_t kF2         = 0x71;
constexpr uint32_t kF3         = 0x72;
constexpr uint32_t kF4         = 0x73;
constexpr uint32_t kF5         = 0x74;
constexpr uint32_t kF6         = 0x75;
constexpr uint32_t kF7         = 0x76;
constexpr uint32_t kF8         = 0x77;
constexpr uint32_t kF9         = 0x78;
constexpr uint32_t kF10        = 0x79;
constexpr uint32_t kF11        = 0x7A;
constexpr uint32_t kF12        = 0x7B;
constexpr uint32_t kScroll     = 0x91;
constexpr uint32_t kLShift     = 0xA0;
constexpr uint32_t kRShift     = 0xA1;
constexpr uint32_t kLControl   = 0xA2;
constexpr uint32_t kRControl   = 0xA3;
constexpr uint32_t kLMenu      = 0xA4;
constexpr uint32_t kRMenu      = 0xA5;
constexpr uint32_t kOem1       = 0xBA;
constexpr uint32_t kOemPlus    = 0xBB;
constexpr uint32_t kOemComma   = 0xBC;
constexpr uint32_t kOemMinus   = 0xBD;
constexpr uint32_t kOemPeriod  = 0xBE;
constexpr uint32_t kOem2       = 0xBF;
constexpr uint32_t kOem3       = 0xC0;
constexpr uint32_t kOem4       = 0xDB;
constexpr uint32_t kOem5       = 0xDC;
constexpr uint32_t kOem6       = 0xDD;
constexpr uint32_t kOem7       = 0xDE;
}  // namespace win_vk

struct KeyModifierState {
    bool shift = false;
    bool ctrl  = false;
    bool alt   = false;
    bool win   = false;
};

struct KeyEventStep {
    uint32_t keysym = 0;
    bool down = false;
};

class KeyMapEngine {
public:
    static constexpr uint64_t kRightAltTapMaxMs = 450u;
    static constexpr uint64_t kLangToggleDebounceMs = 160u;

    void SetSwapCtrlCmd(bool swap) noexcept { swap_ctrl_cmd_ = swap; }
    bool swap_ctrl_cmd() const noexcept { return swap_ctrl_cmd_; }

    void CancelPendingTap() noexcept { right_alt_tap_candidate_ = false; }

    bool IsRemoteAppSwitch(uint32_t vk, const KeyModifierState& mods) const noexcept {
        return vk == win_vk::kTab && !mods.alt &&
            (swap_ctrl_cmd_ ? mods.ctrl && !mods.win : mods.win && !mods.ctrl);
    }

    bool IsCommandKey(uint32_t vk) const noexcept {
        return swap_ctrl_cmd_ ? (vk == win_vk::kControl || vk == win_vk::kLControl || vk == win_vk::kRControl)
                              : (vk == win_vk::kLWin || vk == win_vk::kRWin);
    }

    bool IsRemotePasteShortcut(uint32_t vk, const KeyModifierState& mods) const noexcept {
        if (vk != 'V') return false;
        const bool alt_ok = !mods.alt || mods.shift;
        if (swap_ctrl_cmd_) {
            return mods.ctrl && alt_ok && !mods.win;
        }
        return mods.win && alt_ok && !mods.ctrl;
    }

    static bool IsModifierOnlyKey(uint32_t vk) noexcept {
        return vk == win_vk::kShift || vk == win_vk::kLShift || vk == win_vk::kRShift ||
               vk == win_vk::kControl || vk == win_vk::kLControl || vk == win_vk::kRControl ||
               vk == win_vk::kMenu || vk == win_vk::kLMenu || vk == win_vk::kRMenu ||
               vk == win_vk::kLWin || vk == win_vk::kRWin || vk == win_vk::kCapital;
    }

    static bool IsPlainBackspace(uint32_t vk, const KeyModifierState& mods) noexcept {
        return vk == win_vk::kBack && !mods.ctrl && !mods.alt && !mods.win;
    }

    bool IsLanguageToggleDown(uint32_t vk, bool is_repeat, const KeyModifierState& mods) const noexcept {
        // Allow Shift/Alt rollover and missing-WM_KEYUP bit-30 state on VK_HANGUL;
        // ProcessKeyDown applies time-based repeat filtering and debouncing.
        if (vk == win_vk::kHangul && !mods.ctrl && !mods.win) {
            return true;
        }
        if (is_repeat) return false;
        // macOS Control+Space shortcut (Win+Space when swap_ctrl_cmd is on, Ctrl+Space when off)
        if (vk == win_vk::kSpace && !mods.shift && !mods.alt) {
            return swap_ctrl_cmd_ ? (mods.win && !mods.ctrl) : (mods.ctrl && !mods.win);
        }
        return false;
    }

    bool TryResolvePrintableTap(uint32_t vk,
                                bool extended,
                                bool is_right_shift,
                                const KeyModifierState& mods,
                                uint32_t unicode_ascii,
                                uint32_t* out_keysym,
                                char* out_ascii) const noexcept {
        if (mods.ctrl || mods.alt || mods.win) return false;
        if (IsModifierOnlyKey(vk) || vk == win_vk::kHangul || vk == win_vk::kHanja ||
            vk == win_vk::kBack || vk == win_vk::kTab || vk == win_vk::kReturn ||
            vk == win_vk::kEscape || vk == win_vk::kDelete || vk == win_vk::kInsert) {
            return false;
        }
        const uint32_t sym = ResolveKeysym(vk, extended, is_right_shift, mods, unicode_ascii);
        if (sym >= 0x20u && sym <= 0x7Eu) {
            if (out_keysym) *out_keysym = sym;
            if (out_ascii) *out_ascii = static_cast<char>(sym);
            return true;
        }
        return false;
    }

    void MarkScanConsumedAsTap(uint32_t scancode, bool extended) {
        right_alt_tap_candidate_ = false;
        const uint16_t scan_id = MakeScanId(scancode, extended);
        if (scan_id != 0) {
            ordered_tap_scans_.insert(scan_id);
        }
    }

    bool last_key_down_toggled_lang() const noexcept { return last_key_down_toggled_lang_; }
    bool last_key_up_toggled_lang() const noexcept { return last_key_up_toggled_lang_; }

    std::vector<KeyEventStep> ProcessKeyDown(uint32_t vk,
                                             uint32_t scancode,
                                             bool extended,
                                             bool is_repeat,
                                             bool is_right_shift,
                                             const KeyModifierState& mods,
                                             uint32_t unicode_ascii,
                                             uint64_t now_ms) {
        std::vector<KeyEventStep> out;
        last_key_down_toggled_lang_ = false;
        const bool is_right_alt = IsRightAltKey(vk, extended);
        if (!is_right_alt) {
            right_alt_tap_candidate_ = false;
        }

        // Korean Hangul key (VK_HANGUL / 0x15): send atomic macOS input-source toggle.
        // Windows 103/106 keyboards frequently omit WM_KEYUP for scancode 0xF2, leaving
        // lParam bit 30 (is_repeat) stuck at 1 on subsequent real presses, and Korean 101
        // Type 1 drivers / fast typists can overlap with Shift or Alt.
        if (vk == win_vk::kHangul) {
            if (!mods.ctrl && !mods.win) {
                const bool repeat_blocked =
                    is_repeat &&
                    (hangul_seen_keyup_ ||
                     (has_last_hangul_down_ && now_ms >= last_hangul_down_ms_ &&
                      (now_ms - last_hangul_down_ms_) < kLangToggleDebounceMs));
                has_last_hangul_down_ = true;
                last_hangul_down_ms_ = now_ms;
                if (!repeat_blocked) {
                    const size_t before = out.size();
                    EmitInputSourceToggle(&out, now_ms);
                    if (out.size() > before) {
                        last_key_down_toggled_lang_ = true;
                    }
                }
            }
            return out;
        }

        // Korean Hanja key (VK_HANJA / 0x19): send atomic macOS Option+Return.
        if (vk == win_vk::kHanja) {
            if (!is_repeat && !mods.ctrl && !mods.alt && !mods.win) {
                EmitAtomicChord(&out, rfb_keysym::kAltL, rfb_keysym::kReturn);
            }
            return out;
        }

        const uint16_t scan_id = MakeScanId(scancode, extended);
        auto existing = active_by_scan_.find(scan_id);
        if (existing != active_by_scan_.end()) {
            out.push_back(KeyEventStep{existing->second, true});
            return out;
        }

        // Track clean Right Alt press so US-layout / 101-key Windows keyboards
        // (where physical Han/Eng sends Right Alt) also toggle macOS input source on tap,
        // including fast typing rollover from a preceding character or Shift key, while
        // still acting as macOS Option_R whenever chorded with a subsequent key or mouse.
        if (is_right_alt && !is_repeat && !mods.ctrl && !mods.win &&
            !HasBlockingModifierActive()) {
            right_alt_tap_candidate_ = true;
            right_alt_down_ms_ = now_ms;
        }

        const uint32_t sym = ResolveKeysym(vk, extended, is_right_shift, mods, unicode_ascii);
        if (sym != 0) {
            if (scan_id != 0) {
                active_by_scan_[scan_id] = sym;
            }
            out.push_back(KeyEventStep{sym, true});
        }
        return out;
    }

    std::vector<KeyEventStep> ProcessKeyUp(uint32_t vk,
                                           uint32_t scancode,
                                           bool extended,
                                           bool is_right_shift,
                                           const KeyModifierState& mods,
                                           uint32_t unicode_ascii,
                                           uint64_t now_ms) {
        std::vector<KeyEventStep> out;
        last_key_up_toggled_lang_ = false;
        if (vk == win_vk::kHangul) {
            hangul_seen_keyup_ = true;
            return out;
        }
        if (vk == win_vk::kHanja) {
            return out;
        }

        const uint16_t scan_id = MakeScanId(scancode, extended);
        if (scan_id != 0 && ordered_tap_scans_.erase(scan_id) > 0) {
            return out;
        }
        uint32_t sym = 0;
        auto it = active_by_scan_.find(scan_id);
        if (it != active_by_scan_.end()) {
            sym = it->second;
            active_by_scan_.erase(it);
        } else {
            sym = ResolveKeysym(vk, extended, is_right_shift, mods, unicode_ascii);
        }

        if (sym != 0) {
            out.push_back(KeyEventStep{sym, false});
        }

        if (IsRightAltKey(vk, extended) && right_alt_tap_candidate_) {
            right_alt_tap_candidate_ = false;
            if (now_ms >= right_alt_down_ms_ && (now_ms - right_alt_down_ms_) <= kRightAltTapMaxMs) {
                const size_t before = out.size();
                EmitInputSourceToggle(&out, now_ms);
                if (out.size() > before) {
                    last_key_up_toggled_lang_ = true;
                }
            }
        }
        return out;
    }

    std::vector<KeyEventStep> ReleaseAllEvents() {
        right_alt_tap_candidate_ = false;
        last_key_down_toggled_lang_ = false;
        last_key_up_toggled_lang_ = false;
        ordered_tap_scans_.clear();
        std::vector<KeyEventStep> out;
        out.reserve(active_by_scan_.size());
        for (const auto& kv : active_by_scan_) {
            out.push_back(KeyEventStep{kv.second, false});
        }
        active_by_scan_.clear();
        return out;
    }

private:
    static uint16_t MakeScanId(uint32_t scancode, bool extended) noexcept {
        return static_cast<uint16_t>((scancode & 0xFFu) | (extended ? 0x0100u : 0u));
    }

    static bool IsRightAltKey(uint32_t vk, bool extended) noexcept {
        return vk == win_vk::kRMenu || (vk == win_vk::kMenu && extended);
    }

    bool IsKeysymActive(uint32_t keysym) const noexcept {
        for (const auto& kv : active_by_scan_) {
            if (kv.second == keysym) return true;
        }
        return false;
    }

    bool HasBlockingModifierActive() const noexcept {
        for (const auto& kv : active_by_scan_) {
            const uint32_t sym = kv.second;
            if (sym == rfb_keysym::kControlL || sym == rfb_keysym::kControlR ||
                sym == rfb_keysym::kSuperL || sym == rfb_keysym::kSuperR ||
                sym == rfb_keysym::kMetaL || sym == rfb_keysym::kMetaR ||
                sym == rfb_keysym::kAltL) {
                return true;
            }
        }
        return false;
    }

    void EmitAtomicChord(std::vector<KeyEventStep>* out, uint32_t modifier_sym, uint32_t key_sym) {
        const bool mod_already_down = IsKeysymActive(modifier_sym);
        if (!mod_already_down) {
            out->push_back(KeyEventStep{modifier_sym, true});
        }
        out->push_back(KeyEventStep{key_sym, true});
        out->push_back(KeyEventStep{key_sym, false});
        if (!mod_already_down) {
            out->push_back(KeyEventStep{modifier_sym, false});
        }
    }

    void EmitInputSourceToggle(std::vector<KeyEventStep>* out, uint64_t now_ms) {
        if (has_last_lang_toggle_ && now_ms >= last_lang_toggle_ms_ &&
            (now_ms - last_lang_toggle_ms_) < kLangToggleDebounceMs) {
            return;
        }
        has_last_lang_toggle_ = true;
        last_lang_toggle_ms_ = now_ms;
        EmitAtomicChord(out, rfb_keysym::kControlL, 0x0020u);
    }

    uint32_t ResolveControlKeysym(bool right) const noexcept {
        if (swap_ctrl_cmd_) {
            return right ? rfb_keysym::kSuperR : rfb_keysym::kSuperL;
        }
        return right ? rfb_keysym::kControlR : rfb_keysym::kControlL;
    }

    uint32_t ResolveWinKeysym(bool right) const noexcept {
        if (swap_ctrl_cmd_) {
            return right ? rfb_keysym::kControlR : rfb_keysym::kControlL;
        }
        return right ? rfb_keysym::kSuperR : rfb_keysym::kSuperL;
    }

    uint32_t ResolveKeysym(uint32_t vk,
                           bool extended,
                           bool is_right_shift,
                           const KeyModifierState& mods,
                           uint32_t unicode_ascii) const noexcept {
        if (vk == win_vk::kShift) {
            return is_right_shift ? rfb_keysym::kShiftR : rfb_keysym::kShiftL;
        }
        if (vk == win_vk::kControl) {
            return ResolveControlKeysym(extended);
        }
        if (vk == win_vk::kMenu) {
            return extended ? rfb_keysym::kAltR : rfb_keysym::kAltL;
        }

        switch (vk) {
            case win_vk::kLShift:   return rfb_keysym::kShiftL;
            case win_vk::kRShift:   return rfb_keysym::kShiftR;
            case win_vk::kLControl: return ResolveControlKeysym(false);
            case win_vk::kRControl: return ResolveControlKeysym(true);
            case win_vk::kLMenu:    return rfb_keysym::kAltL;
            case win_vk::kRMenu:    return rfb_keysym::kAltR;
            case win_vk::kLWin:     return ResolveWinKeysym(false);
            case win_vk::kRWin:     return ResolveWinKeysym(true);
            case win_vk::kCapital:  return rfb_keysym::kCapsLock;
            case win_vk::kBack:     return rfb_keysym::kBackSpace;
            case win_vk::kTab:      return rfb_keysym::kTab;
            case win_vk::kReturn:   return rfb_keysym::kReturn;
            case win_vk::kEscape:   return rfb_keysym::kEscape;
            case win_vk::kDelete:   return rfb_keysym::kDelete;
            case win_vk::kInsert:   return rfb_keysym::kInsert;
            case win_vk::kHome:     return rfb_keysym::kHome;
            case win_vk::kEnd:      return rfb_keysym::kEnd;
            case win_vk::kPrior:    return rfb_keysym::kPageUp;
            case win_vk::kNext:     return rfb_keysym::kPageDown;
            case win_vk::kLeft:     return rfb_keysym::kLeft;
            case win_vk::kUp:       return rfb_keysym::kUp;
            case win_vk::kRight:    return rfb_keysym::kRight;
            case win_vk::kDown:     return rfb_keysym::kDown;
            case win_vk::kPause:    return rfb_keysym::kPause;
            case win_vk::kScroll:   return rfb_keysym::kScrollLock;
            case win_vk::kSpace:    return 0x0020u;
            case win_vk::kF1:       return rfb_keysym::kF1;
            case win_vk::kF2:       return rfb_keysym::kF2;
            case win_vk::kF3:       return rfb_keysym::kF3;
            case win_vk::kF4:       return rfb_keysym::kF4;
            case win_vk::kF5:       return rfb_keysym::kF5;
            case win_vk::kF6:       return rfb_keysym::kF6;
            case win_vk::kF7:       return rfb_keysym::kF7;
            case win_vk::kF8:       return rfb_keysym::kF8;
            case win_vk::kF9:       return rfb_keysym::kF9;
            case win_vk::kF10:      return rfb_keysym::kF10;
            case win_vk::kF11:      return rfb_keysym::kF11;
            case win_vk::kF12:      return rfb_keysym::kF12;
            case win_vk::kNumpad0:  return '0';
            case win_vk::kNumpad1:  return '1';
            case win_vk::kNumpad2:  return '2';
            case win_vk::kNumpad3:  return '3';
            case win_vk::kNumpad4:  return '4';
            case win_vk::kNumpad5:  return '5';
            case win_vk::kNumpad6:  return '6';
            case win_vk::kNumpad7:  return '7';
            case win_vk::kNumpad8:  return '8';
            case win_vk::kNumpad9:  return '9';
            case win_vk::kMultiply: return '*';
            case win_vk::kAdd:      return '+';
            case win_vk::kSubtract: return '-';
            case win_vk::kDecimal:  return '.';
            case win_vk::kDivide:   return '/';
            default: break;
        }

        if (!mods.ctrl && !mods.alt && !mods.win && unicode_ascii >= 0x20u && unicode_ascii <= 0x7Eu) {
            return unicode_ascii;
        }

        // Deliberately use physical Shift only (not local Windows Caps Lock state),
        // because macOS manages its own Caps Lock / ABC switching state and uppercase
        // keysyms would trigger shifted Korean double-consonants (ㄲ/ㄸ/ㅃ/ㅆ/ㅉ).
        if (vk >= 'A' && vk <= 'Z') {
            return mods.shift ? vk : (vk - 'A' + 'a');
        }
        if (vk >= '0' && vk <= '9') {
            if (!mods.shift) return vk;
            static const char kShiftedDigits[10] = {')', '!', '@', '#', '$', '%', '^', '&', '*', '('};
            return static_cast<uint32_t>(kShiftedDigits[vk - '0']);
        }

        switch (vk) {
            case win_vk::kOemMinus:  return mods.shift ? '_' : '-';
            case win_vk::kOemPlus:   return mods.shift ? '+' : '=';
            case win_vk::kOem4:      return mods.shift ? '{' : '[';
            case win_vk::kOem6:      return mods.shift ? '}' : ']';
            case win_vk::kOem5:      return mods.shift ? '|' : '\\';
            case win_vk::kOem1:      return mods.shift ? ':' : ';';
            case win_vk::kOem7:      return mods.shift ? '"' : '\'';
            case win_vk::kOemComma:  return mods.shift ? '<' : ',';
            case win_vk::kOemPeriod: return mods.shift ? '>' : '.';
            case win_vk::kOem2:      return mods.shift ? '?' : '/';
            case win_vk::kOem3:      return mods.shift ? '~' : '`';
            default: break;
        }
        return 0;
    }

    bool swap_ctrl_cmd_ = true;
    bool right_alt_tap_candidate_ = false;
    uint64_t right_alt_down_ms_ = 0;
    bool has_last_lang_toggle_ = false;
    uint64_t last_lang_toggle_ms_ = 0;
    bool hangul_seen_keyup_ = false;
    bool has_last_hangul_down_ = false;
    uint64_t last_hangul_down_ms_ = 0;
    bool last_key_down_toggled_lang_ = false;
    bool last_key_up_toggled_lang_ = false;
    std::unordered_map<uint16_t, uint32_t> active_by_scan_;
    std::unordered_set<uint16_t> ordered_tap_scans_;
};

#ifdef _WIN32
class Win32KeyMapper {
public:
    void SetSwapCtrlCmd(bool swap) noexcept { engine_.SetSwapCtrlCmd(swap); }
    bool swap_ctrl_cmd() const noexcept { return engine_.swap_ctrl_cmd(); }
    bool IsRemoteAppSwitch(WPARAM vk) const noexcept {
        return engine_.IsRemoteAppSwitch(static_cast<uint32_t>(vk), QueryModifiers());
    }
    bool IsCommandKey(WPARAM vk) const noexcept { return engine_.IsCommandKey(static_cast<uint32_t>(vk)); }

    void CancelPendingTap() noexcept { engine_.CancelPendingTap(); }

    bool IsRemotePasteShortcut(WPARAM vk_param) const noexcept {
        return engine_.IsRemotePasteShortcut(static_cast<uint32_t>(vk_param), QueryModifiers());
    }

    void HandleKeyDown(RfbSession* session, WPARAM vk_param, LPARAM lparam, uint64_t now_ms) {
        (void)HandleKeyDownWithMagic(session, nullptr, nullptr, 0, 0, 0, vk_param, lparam, now_ms);
    }

    // Dispatches WM_KEYDOWN through MagicTextOverlay + ordered FIFO key queue.
    // Returns true if the local Magic Text Overlay visual state changed.
    bool HandleKeyDownWithMagic(RfbSession* session,
                                MagicTextOverlayEngine* magic,
                                const uint8_t* clean_fb,
                                uint32_t fb_w,
                                uint32_t fb_h,
                                uint32_t fb_stride,
                                WPARAM vk_param,
                                LPARAM lparam,
                                uint64_t now_ms,
                                std::function<bool()> fast_lang_toggle = nullptr) {
        if (!session) return false;
        const uint32_t vk = static_cast<uint32_t>(vk_param);
        const uint32_t scancode = (static_cast<uint32_t>(lparam) >> 16) & 0xFFu;
        const bool extended = (lparam & (1LL << 24)) != 0;
        const bool is_repeat = (lparam & (1LL << 30)) != 0;
        const bool is_right_shift = (vk == VK_SHIFT && scancode != 0) &&
                                    (MapVirtualKeyW(scancode, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT);
        const KeyModifierState mods = QueryModifiers();
        const uint32_t ascii = ResolveUnicodeAscii(vk, scancode, mods);

        bool overlay_dirty = false;

        if (magic && vk == win_vk::kSpace && engine_.IsLanguageToggleDown(vk, is_repeat, mods)) {
            magic->ToggleLanguageLocal();
            overlay_dirty = magic->active();
        }

        // Bare BackSpace: attempt instant local cancellation of unsent typo; otherwise send
        // as an ordered atomic tap with anti-reorder pacing guard.
        if (KeyMapEngine::IsPlainBackspace(vk, mods)) {
            if (magic && magic->active()) {
                MagicBackspaceDecision bs = magic->OnBackspace(now_ms);
                overlay_dirty = true;
                if (bs.try_cancel_group && session->TryCancelPendingKeyInGroup(bs.cancel_group_id)) {
                    engine_.MarkScanConsumedAsTap(scancode, extended);
                    return true;
                }
            }
            session->EnqueueKeyTap(rfb_keysym::kBackSpace, 0, false, 0);
            engine_.MarkScanConsumedAsTap(scancode, extended);
            return overlay_dirty;
        }

        // Printable ASCII (English or Korean 2-bulsik jamo) without Ctrl/Alt/Win modifiers
        if (magic && magic->enabled()) {
            uint32_t sym = 0;
            char ch = 0;
            if (engine_.TryResolvePrintableTap(vk, extended, is_right_shift, mods, ascii, &sym, &ch)) {
                MagicKeyDecision dec = magic->OnPrintableChar(ch, now_ms, clean_fb, fb_w, fb_h, fb_stride);
                if (dec.use_ordered_tap) {
                    session->EnqueueKeyTap(sym, dec.group_id, dec.cancellable, dec.hold_ms);
                    engine_.MarkScanConsumedAsTap(scancode, extended);
                    return true;
                }
            }
        }

        // Non-modifier control/navigation/shortcut key dismisses the overlay and flushes FIFO queue.
        if (magic && magic->active() && !KeyMapEngine::IsModifierOnlyKey(vk) &&
            !engine_.IsLanguageToggleDown(vk, is_repeat, mods)) {
            magic->OnBarrier(now_ms);
            session->FlushPendingKeys();
            overlay_dirty = true;
        }

        auto steps = engine_.ProcessKeyDown(
            vk, scancode, extended, is_repeat, is_right_shift, mods, ascii, now_ms);
        if (engine_.last_key_down_toggled_lang()) {
            session->EnqueueLanguageToggle(std::move(fast_lang_toggle));
            if (magic) {
                magic->ToggleLanguageLocal();
                overlay_dirty = overlay_dirty || magic->active();
            }
            return overlay_dirty;
        }
        for (const auto& step : steps) {
            session->SendKeyEvent(step.keysym, step.down);
        }
        return overlay_dirty;
    }

    void HandleKeyUp(RfbSession* session,
                     WPARAM vk_param,
                     LPARAM lparam,
                     uint64_t now_ms,
                     MagicTextOverlayEngine* magic = nullptr,
                     std::function<bool()> fast_lang_toggle = nullptr) {
        if (!session) return;
        const uint32_t vk = static_cast<uint32_t>(vk_param);
        const uint32_t scancode = (static_cast<uint32_t>(lparam) >> 16) & 0xFFu;
        const bool extended = (lparam & (1LL << 24)) != 0;
        const bool is_right_shift = (vk == VK_SHIFT && scancode != 0) &&
                                    (MapVirtualKeyW(scancode, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT);
        const KeyModifierState mods = QueryModifiers();
        const uint32_t ascii = ResolveUnicodeAscii(vk, scancode, mods);

        auto steps = engine_.ProcessKeyUp(vk, scancode, extended, is_right_shift, mods, ascii, now_ms);
        if (engine_.last_key_up_toggled_lang()) {
            // Release Right Alt cleanly first, then execute FIFO-ordered fast language toggle
            // (or cleanly spaced RFB Control+Space fallback if helper is unavailable).
            if (!steps.empty() && steps[0].keysym == rfb_keysym::kAltR && !steps[0].down) {
                session->SendKeyEvent(steps[0].keysym, false);
            }
            session->EnqueueLanguageToggle(std::move(fast_lang_toggle));
            if (magic) {
                magic->ToggleLanguageLocal();
            }
            return;
        }
        for (const auto& step : steps) {
            session->SendKeyEvent(step.keysym, step.down);
        }
    }

    void ReleaseAll(RfbSession* session) {
        auto steps = engine_.ReleaseAllEvents();
        if (!session) return;
        for (const auto& step : steps) {
            session->SendKeyEvent(step.keysym, step.down);
        }
    }

private:
    static KeyModifierState QueryModifiers() noexcept {
        KeyModifierState mods{};
        mods.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        mods.ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        mods.alt   = (GetKeyState(VK_MENU) & 0x8000) != 0;
        mods.win   = ((GetKeyState(VK_LWIN) & 0x8000) != 0) ||
                     ((GetKeyState(VK_RWIN) & 0x8000) != 0);
        return mods;
    }

    static uint32_t ResolveUnicodeAscii(uint32_t vk, uint32_t scancode, const KeyModifierState& mods) noexcept {
        if (mods.ctrl || mods.alt || mods.win) {
            return 0;
        }
        BYTE key_state[256] = {};
        if (!GetKeyboardState(key_state)) {
            return 0;
        }
        // Ignore Windows Caps Lock toggle so macOS handles Caps Lock & Korean 2-Set natively.
        key_state[VK_CAPITAL] = 0;
        wchar_t chars[4] = {};
        int rc = ToUnicode(vk, scancode, key_state, chars, 4, 0);
        if (rc == 1 && chars[0] >= 0x20 && chars[0] <= 0x7E) {
            return static_cast<uint32_t>(chars[0]);
        }
        return 0;
    }

    KeyMapEngine engine_;
};
#endif

}  // namespace mac_mirror
