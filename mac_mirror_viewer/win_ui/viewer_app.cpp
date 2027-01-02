#include "mirror_perf.h"
#include "viewer_app.h"

#ifdef _WIN32

#include <dwmapi.h>
#include <psapi.h>
#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "clipboard_text.h"

namespace mac_mirror {

namespace {

constexpr wchar_t kWindowClassName[] = L"MacMirrorViewerD3DWindow";

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

std::string WideToUtf8String(const std::wstring& w) {
    if (w.empty()) return std::string();
    int len = WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return std::string();
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], len, nullptr, nullptr);
    return out;
}

// Decodes RFB ServerCutText bytes as UTF-8 (macOS screensharingd) with automatic
// ISO-8859-1 fallback for legacy RFB servers.
std::wstring DecodeRfbCutTextToWide(const std::string& raw) {
    if (raw.empty()) return std::wstring();
    int len = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (len > 0) {
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(raw.size()), &out[0], len);
        return out;
    }
    std::wstring latin1;
    latin1.reserve(raw.size());
    for (char ch : raw) {
        latin1.push_back(static_cast<wchar_t>(static_cast<uint8_t>(ch)));
    }
    return latin1;
}

void EnableDarkTitleBar(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
}

}  // namespace

ViewerApp::ViewerApp(AppOptions options) : options_(std::move(options)) {
    renderer_.SetPredictiveScroll(options_.predictive_scroll);
    renderer_.SetPredictiveSwitch(options_.predictive_switch);
    active_config_.host = options_.host;
    active_config_.port = options_.port;
    active_config_.socks5_proxy = options_.socks5_proxy;
    active_config_.initial_quality = options_.prefs.quality_mode;
    active_config_.shared = true;
    active_config_.view_only = false;

    if (!active_config_.host.empty()) {
        modal_host_text_ = active_config_.host + ":" + std::to_string(active_config_.port);
    } else {
        modal_host_text_.clear();
        show_advanced_settings_ = true;
        focused_field_ = ModalField::TargetHost;
        banner_text_ = "대상 호스트(예: 100.x.y.z:5900)를 입력하고 연결해 주세요.";
    }
    modal_socks5_text_ = active_config_.socks5_proxy;
    if (!options_.auto_user.empty()) {
        modal_username_ = options_.auto_user;
    }
    if (options_.show_settings) {
        show_advanced_settings_ = true;
    }
    key_mapper_.SetSwapCtrlCmd(options_.prefs.swap_ctrl_cmd);
    magic_overlay_.SetEnabled(options_.prefs.magic_typing);
    helper_client_.SetPluginsEnabled(options_.plugins_enabled);
    audio_client_.SetSpeakerEnabled(options_.audio_enabled && options_.prefs.speaker_enabled);
    audio_client_.SetMicEnabled(options_.audio_enabled && options_.prefs.mic_enabled);
    if (options_.show_hud) {
        hud_wanted_ = true;
        hud_pinned_by_hotkey_ = true;
        hud_reveal_ = 1.0f;
    }
}

ViewerApp::~ViewerApp() {
    StopSession();
    renderer_.Shutdown();
    SecureWipeString(&modal_username_);
    SecureWipeString(&modal_password_);
    SecureWipeString(&last_synced_clipboard_utf8_);
    {
        std::lock_guard<std::mutex> lk(clipboard_mutex_);
        SecureWipeString(&pending_server_clipboard_);
        has_pending_server_clipboard_ = false;
    }
    oneshot_creds_.Wipe();
    auth_response_.Wipe();
}

uint64_t ViewerApp::NowMs() noexcept {
    return static_cast<uint64_t>(GetTickCount64());
}

float ViewerApp::QueryWindowDpiScale(HWND hwnd) const noexcept {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForWindow")));
        if (fn && hwnd) {
            UINT dpi = fn(hwnd);
            if (dpi >= 72 && dpi <= 480) {
                return static_cast<float>(dpi) / 96.0f;
            }
        }
    }
    HDC screen_dc = GetDC(nullptr);
    float scale = 1.0f;
    if (screen_dc) {
        int dpi_x = GetDeviceCaps(screen_dc, LOGPIXELSX);
        if (dpi_x >= 72 && dpi_x <= 480) {
            scale = static_cast<float>(dpi_x) / 96.0f;
        }
        ReleaseDC(nullptr, screen_dc);
    }
    return scale;
}

bool ViewerApp::CreateMainWindow(HINSTANCE hinstance) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &ViewerApp::StaticWndProc;
    wc.hInstance = hinstance;
    wc.hIcon = LoadIconW(hinstance, MAKEINTRESOURCEW(101));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = static_cast<HICON>(LoadImageW(hinstance, MAKEINTRESOURCEW(101), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;  // Prevent GDI background erase flicker over D3D11 SwapChain
    wc.lpszClassName = kWindowClassName;
    RegisterClassExW(&wc);

    POINT cursor_pt = {};
    GetCursorPos(&cursor_pt);
    HMONITOR hmon = MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) {
        mi.rcMonitor = RECT{0, 0, 1920, 1080};
        mi.rcWork = RECT{0, 0, 1920, 1040};
    }

    // Seed sensible 16:10-friendly windowed geometry on the active monitor's work area.
    const int work_w = std::max<int>(800, mi.rcWork.right - mi.rcWork.left);
    const int work_h = std::max<int>(600, mi.rcWork.bottom - mi.rcWork.top);
    const int win_h = static_cast<int>(work_h * 0.84);
    const int win_w = std::min<int>(static_cast<int>(work_w * 0.88), static_cast<int>(win_h * 1.55));
    saved_windowed_rect_.left = mi.rcWork.left + (work_w - win_w) / 2;
    saved_windowed_rect_.top = mi.rcWork.top + (work_h - win_h) / 2;
    saved_windowed_rect_.right = saved_windowed_rect_.left + win_w;
    saved_windowed_rect_.bottom = saved_windowed_rect_.top + win_h;
    has_saved_windowed_rect_ = true;

    const DWORD initial_style = options_.prefs.fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    const RECT initial_rect = options_.prefs.fullscreen ? mi.rcMonitor : saved_windowed_rect_;

    hwnd_ = CreateWindowExW(0,
                            kWindowClassName,
                            L"Mac Mirror",
                            initial_style,
                            initial_rect.left,
                            initial_rect.top,
                            initial_rect.right - initial_rect.left,
                            initial_rect.bottom - initial_rect.top,
                            nullptr,
                            nullptr,
                            hinstance,
                            this);
    if (!hwnd_) {
        return false;
    }

    // Disable Windows Korean/CJK IME interception so passwords & remote macOS shortcuts work cleanly.
    ImmAssociateContext(hwnd_, nullptr);
    EnableDarkTitleBar(hwnd_);
    clipboard_listener_registered_ = (AddClipboardFormatListener(hwnd_) != FALSE);
    last_observed_clipboard_seq_ = GetClipboardSequenceNumber();

    dpi_scale_ = QueryWindowDpiScale(hwnd_);

    RECT client_rc = {};
    GetClientRect(hwnd_, &client_rc);
    const uint32_t cw = static_cast<uint32_t>(std::max<LONG>(1, client_rc.right - client_rc.left));
    const uint32_t ch = static_cast<uint32_t>(std::max<LONG>(1, client_rc.bottom - client_rc.top));

    if (!renderer_.Initialize(hwnd_, cw, ch, dpi_scale_)) {
        return false;
    }

    // Initialize local cursor position from OS cursor (or centered inside client viewport).
    POINT client_pt = cursor_pt;
    if (ScreenToClient(hwnd_, &client_pt) &&
        client_pt.x > 0 && client_pt.y > 0 &&
        client_pt.x < static_cast<LONG>(cw) && client_pt.y < static_cast<LONG>(ch)) {
        mouse_x_ = static_cast<float>(client_pt.x);
        mouse_y_ = static_cast<float>(client_pt.y);
        mouse_initialized_ = true;
    } else {
        mouse_x_ = static_cast<float>(cw) * 0.52f;
        mouse_y_ = static_cast<float>(ch) * 0.54f;
    }

    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    return true;
}

void ViewerApp::ApplyWindowMode(bool fullscreen, bool initial_show) {
    if (!hwnd_) return;

    if (fullscreen) {
        if (!options_.prefs.fullscreen && !initial_show) {
            GetWindowRect(hwnd_, &saved_windowed_rect_);
            has_saved_windowed_rect_ = true;
        }
        HMONITOR hmon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(hwnd_,
                         HWND_TOP,
                         mi.rcMonitor.left,
                         mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
        }
    } else {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        const RECT& r = saved_windowed_rect_;
        SetWindowPos(hwnd_,
                     HWND_NOTOPMOST,
                     r.left,
                     r.top,
                     std::max<LONG>(640, r.right - r.left),
                     std::max<LONG>(420, r.bottom - r.top),
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }

    options_.prefs.fullscreen = fullscreen;
    last_window_resize_ms_ = NowMs();
    needs_render_ = true;
}

void ViewerApp::ToggleFullscreen() {
    ApplyWindowMode(!options_.prefs.fullscreen, false);
    PersistUiPrefs();
}

void ViewerApp::AdjustCursorScale(float delta) {
    const float next = std::round(ClampCursorScale(options_.prefs.cursor_scale + delta) * 10.0f) / 10.0f;
    options_.prefs.cursor_scale = next;
    PersistUiPrefs();

    if (!show_modal_) {
        hud_wanted_ = true;
        hud_last_active_ms_ = NowMs();
        hud_peek_duration_ms_ = 1500;
    }
    needs_render_ = true;
}

void ViewerApp::SetCursorScaleFromSliderX(float client_x) {
    const RectF& tr = hit_regions_.hud_slider_track;
    if (tr.width() <= 1.0f) return;
    const float t = std::clamp((client_x - tr.left) / tr.width(), 0.0f, 1.0f);
    const float raw = 1.0f + t * 3.0f;
    options_.prefs.cursor_scale = std::round(ClampCursorScale(raw) * 10.0f) / 10.0f;
    hud_last_active_ms_ = NowMs();
    needs_render_ = true;
}

void ViewerApp::AdjustScrollSpeed(float delta) {
    renderer_.CancelScrollPrediction();
    const float next = std::round(ClampScrollSpeed(options_.prefs.scroll_speed + delta) * 10.0f) / 10.0f;
    options_.prefs.scroll_speed = next;
    PersistUiPrefs();

    if (!show_modal_) {
        hud_wanted_ = true;
        hud_last_active_ms_ = NowMs();
        hud_peek_duration_ms_ = 1500;
    }
    needs_render_ = true;
}

void ViewerApp::SetScrollSpeedFromSliderX(float client_x) {
    renderer_.CancelScrollPrediction();
    const RectF& tr = hit_regions_.hud_scroll_slider_track;
    if (tr.width() <= 1.0f) return;
    const float t = std::clamp((client_x - tr.left) / tr.width(), 0.0f, 1.0f);
    const float raw = 0.5f + t * 4.5f;
    options_.prefs.scroll_speed = std::round(ClampScrollSpeed(raw) * 10.0f) / 10.0f;
    hud_last_active_ms_ = NowMs();
    needs_render_ = true;
}

void ViewerApp::CycleQualityMode() {
    QualityMode next = QualityMode::Adaptive;
    switch (options_.prefs.quality_mode) {
        case QualityMode::Adaptive: next = QualityMode::Sharp; break;
        case QualityMode::Sharp:    next = QualityMode::Turbo; break;
        case QualityMode::Turbo:    next = QualityMode::Adaptive; break;
    }
    options_.prefs.quality_mode = next;
    active_config_.initial_quality = next;
    if (session_) {
        session_->SetQualityMode(next);
    }
    PersistUiPrefs();
    hud_last_active_ms_ = NowMs();
    needs_render_ = true;
}

void ViewerApp::CycleFrameGenMode() {
    options_.prefs.frame_gen_mode = NextFrameGenMode(options_.prefs.frame_gen_mode);
    PersistUiPrefs();

    if (!show_modal_) {
        hud_wanted_ = true;
        hud_last_active_ms_ = NowMs();
        hud_peek_duration_ms_ = 1500;
    }
    needs_render_ = true;
}

void ViewerApp::RecomputeActiveDisplayCrop(uint32_t fb_w, uint32_t fb_h) {
    Rect next_crop{};
    const size_t n = last_display_ctx_.displays.size();
    if (n >= 2u && fb_w > 0 && fb_h > 0) {
        size_t main_idx = 0;
        for (size_t i = 0; i < n; ++i) {
            if (last_display_ctx_.displays[i].is_main) {
                main_idx = i;
                break;
            }
        }
        Rect computed{};
        if (ComputeDisplayFramebufferRect(last_display_ctx_, main_idx, fb_w, fb_h, &computed)) {
            next_crop = computed;
        }
    }

    last_crop_fb_w_ = fb_w;
    last_crop_fb_h_ = fb_h;

    if (next_crop.x != active_display_crop_.x || next_crop.y != active_display_crop_.y ||
        next_crop.w != active_display_crop_.w || next_crop.h != active_display_crop_.h) {
        active_display_crop_ = next_crop;
        mirror_perf::record("crop",0,next_crop.w,next_crop.h,fb_w,fb_h);
        renderer_.ResetScrollAnimation();
        renderer_.ResetAppSwitch();
        if (session_) {
            session_->SetUpdateRegion(active_display_crop_);
        }
        needs_render_ = true;
    }
}

void ViewerApp::SyncRemoteDisplays(const RemoteTextContext& helper_snap, uint32_t fb_w, uint32_t fb_h) {
    if (!helper_snap.connected || helper_snap.displays.empty()) {
        if (!last_display_ctx_.displays.empty() || active_display_crop_.w > 0 || active_display_crop_.h > 0) {
            last_display_ctx_ = RemoteTextContext{};
            active_display_crop_ = Rect{};
            renderer_.ResetScrollAnimation();
            renderer_.ResetAppSwitch();
            if (session_) {
                session_->SetUpdateRegion(Rect{});
            }
            needs_render_ = true;
        }
        return;
    }

    const bool changed =
        (last_display_ctx_.displays != helper_snap.displays) ||
        (std::fabs(last_display_ctx_.desktop_x - helper_snap.desktop_x) > 0.5f) ||
        (std::fabs(last_display_ctx_.desktop_y - helper_snap.desktop_y) > 0.5f) ||
        (std::fabs(last_display_ctx_.desktop_w - helper_snap.desktop_w) > 0.5f) ||
        (std::fabs(last_display_ctx_.desktop_h - helper_snap.desktop_h) > 0.5f) ||
        (last_crop_fb_w_ != fb_w) || (last_crop_fb_h_ != fb_h);

    if (changed) {
        last_display_ctx_.connected = true;
        last_display_ctx_.screen_w = helper_snap.screen_w;
        last_display_ctx_.screen_h = helper_snap.screen_h;
        last_display_ctx_.desktop_x = helper_snap.desktop_x;
        last_display_ctx_.desktop_y = helper_snap.desktop_y;
        last_display_ctx_.desktop_w = helper_snap.desktop_w;
        last_display_ctx_.desktop_h = helper_snap.desktop_h;
        last_display_ctx_.displays = helper_snap.displays;

        RecomputeActiveDisplayCrop(fb_w, fb_h);
    }
}

void ViewerApp::SyncDesiredDisplayToHelper(uint64_t now_ms, uint64_t helper_epoch, bool force) {
    if (!hwnd_ || !options_.prefs.match_display || !helper_client_.IsConnected() || IsIconic(hwnd_)) {
        return;
    }

    uint32_t target_w = 0;
    uint32_t target_h = 0;
    if (options_.prefs.fullscreen) {
        HMONITOR hmon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            target_w = static_cast<uint32_t>(std::max<LONG>(0, mi.rcMonitor.right - mi.rcMonitor.left));
            target_h = static_cast<uint32_t>(std::max<LONG>(0, mi.rcMonitor.bottom - mi.rcMonitor.top));
        }
    }
    if (target_w == 0 || target_h == 0) {
        RECT cr = {};
        if (GetClientRect(hwnd_, &cr)) {
            target_w = static_cast<uint32_t>(std::max<LONG>(0, cr.right - cr.left));
            target_h = static_cast<uint32_t>(std::max<LONG>(0, cr.bottom - cr.top));
        }
    }
    if (target_w < 640u || target_h < 480u) {
        return;
    }
    target_w = std::clamp<uint32_t>(target_w, 640u, 5120u) & ~1u;
    target_h = std::clamp<uint32_t>(target_h, 480u, 2880u) & ~1u;
    int target_scale = (dpi_scale_ >= 1.5f) ? 2 : 1;
    if (options_.stream_height != 0) {
        target_h = options_.stream_height;
        target_w = target_h * 16 / 9;
        target_scale = 1;
    }

    const bool epoch_changed = (helper_epoch != 0 && helper_epoch != last_sent_display_epoch_);
    const bool size_changed =
        (target_w != last_sent_display_w_) ||
        (target_h != last_sent_display_h_) ||
        (target_scale != last_sent_display_scale_);

    if (!force && !epoch_changed && !size_changed) {
        return;
    }
    if (!force && !epoch_changed && last_window_resize_ms_ != 0 &&
        now_ms >= last_window_resize_ms_ && (now_ms - last_window_resize_ms_) < 350u) {
        return;
    }

    if (helper_client_.SendSetDisplay(target_w, target_h, target_scale)) {
        mirror_perf::record("display_request",0,target_w,target_h,target_scale);
        last_sent_display_w_ = target_w;
        last_sent_display_h_ = target_h;
        last_sent_display_scale_ = target_scale;
        last_sent_display_epoch_ = helper_epoch;
    }
}

void ViewerApp::ToggleMagicTyping() {
    options_.prefs.magic_typing = !options_.prefs.magic_typing;
    magic_overlay_.SetEnabled(options_.prefs.magic_typing);
    if (session_) {
        session_->FlushPendingKeys();
    }
    PersistUiPrefs();

    if (!show_modal_) {
        hud_wanted_ = true;
        hud_last_active_ms_ = NowMs();
        hud_peek_duration_ms_ = 1500;
    }
    needs_render_ = true;
}

void ViewerApp::ToggleSwapCtrlCmd() {
    app_chooser_open_ = false;
    renderer_.CancelAppSwitch();
    if (session_) {
        key_mapper_.ReleaseAll(session_.get());
    }
    options_.prefs.swap_ctrl_cmd = !options_.prefs.swap_ctrl_cmd;
    key_mapper_.SetSwapCtrlCmd(options_.prefs.swap_ctrl_cmd);
    PersistUiPrefs();

    if (!show_modal_) {
        hud_wanted_ = true;
        hud_last_active_ms_ = NowMs();
        hud_peek_duration_ms_ = 1500;
    }
    needs_render_ = true;
}

void ViewerApp::ToggleSpeaker() {
    options_.prefs.speaker_enabled = !options_.prefs.speaker_enabled;
    audio_client_.SetSpeakerEnabled(options_.audio_enabled && options_.prefs.speaker_enabled);
    PersistUiPrefs();

    if (!show_modal_) {
        hud_wanted_ = true;
        hud_last_active_ms_ = NowMs();
        hud_peek_duration_ms_ = 1500;
    }
    needs_render_ = true;
}

void ViewerApp::ToggleMic() {
    options_.prefs.mic_enabled = !options_.prefs.mic_enabled;
    audio_client_.SetMicEnabled(options_.audio_enabled && options_.prefs.mic_enabled);
    PersistUiPrefs();

    if (!show_modal_) {
        hud_wanted_ = true;
        hud_last_active_ms_ = NowMs();
        hud_peek_duration_ms_ = 1500;
    }
    needs_render_ = true;
}

void ViewerApp::PersistUiPrefs() {
    SaveUiPrefsToDisk(options_.prefs);
}

bool ViewerApp::SyncLocalClipboardToRemote(bool force) {
    if (!hwnd_ || !session_ || show_modal_ || session_->GetState() != SessionState::Connected) {
        return false;
    }

    const DWORD seq = GetClipboardSequenceNumber();
    if (has_written_remote_clipboard_ && seq == last_written_clipboard_seq_) {
        last_observed_clipboard_seq_ = seq;
        pending_local_clipboard_retries_ = 0;
        pending_local_clipboard_force_ = false;
        return false;
    }
    if (!force && seq == last_observed_clipboard_seq_) {
        pending_local_clipboard_retries_ = 0;
        pending_local_clipboard_force_ = false;
        return false;
    }
    if (has_modal_pasted_clipboard_ && seq == modal_pasted_clipboard_seq_) {
        last_observed_clipboard_seq_ = seq;
        pending_local_clipboard_retries_ = 0;
        pending_local_clipboard_force_ = false;
        return false;
    }

    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        last_observed_clipboard_seq_ = seq;
        pending_local_clipboard_retries_ = 0;
        pending_local_clipboard_force_ = false;
        return false;
    }
    if (!OpenClipboard(hwnd_)) {
        if (pending_local_clipboard_retries_ == 0) {
            pending_local_clipboard_retries_ = 5;
        }
        pending_local_clipboard_force_ = pending_local_clipboard_force_ || force;
        next_local_clipboard_retry_ms_ = NowMs() + 50u;
        return false;
    }

    std::wstring wide_text;
    HANDLE hdata = GetClipboardData(CF_UNICODETEXT);
    if (hdata) {
        const wchar_t* wptr = static_cast<const wchar_t*>(GlobalLock(hdata));
        if (wptr) {
            constexpr size_t kMaxWideChars = 512u * 1024u;
            size_t n = wcsnlen(wptr, kMaxWideChars);
            wide_text.assign(wptr, n);
            GlobalUnlock(hdata);
        }
    }
    CloseClipboard();

    pending_local_clipboard_retries_ = 0;
    pending_local_clipboard_force_ = false;
    last_observed_clipboard_seq_ = seq;
    if (wide_text.empty()) {
        return false;
    }

    std::string utf8 = NormalizeLineEndingsToLf(WideToUtf8String(wide_text));
    if (utf8.empty() || utf8.size() > 1024u * 1024u) {
        return false;
    }
    if (!force && utf8 == last_synced_clipboard_utf8_) {
        return false;
    }

    last_synced_clipboard_utf8_ = utf8;
    has_written_remote_clipboard_ = false;
    // Prefer lossless UTF-8 side-channel via mac-mirror-helper; sending RFB ClientCutText
    // in parallel would cause macOS screensharingd to overwrite NSPasteboard with Latin-1.
    if (!helper_client_.SendClipboardUtf8(utf8)) {
        session_->SendClientCutText(utf8);
    }
    return true;
}

bool ViewerApp::TryWriteWindowsClipboardText(const std::wstring& wide_text) {
    if (!hwnd_ || !OpenClipboard(hwnd_)) {
        return false;
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        return false;
    }

    const size_t bytes = (wide_text.size() + 1u) * sizeof(wchar_t);
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hmem) {
        CloseClipboard();
        return false;
    }
    void* dst = GlobalLock(hmem);
    if (!dst) {
        GlobalFree(hmem);
        CloseClipboard();
        return false;
    }
    if (!wide_text.empty()) {
        std::memcpy(dst, wide_text.data(), wide_text.size() * sizeof(wchar_t));
    }
    static_cast<wchar_t*>(dst)[wide_text.size()] = L'\0';
    GlobalUnlock(hmem);

    if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
        GlobalFree(hmem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

void ViewerApp::ApplyPendingServerClipboard() {
    if (!hwnd_ || show_modal_) {
        pending_clipboard_retries_ = 0;
        return;
    }

    std::string raw_text;
    {
        std::lock_guard<std::mutex> lk(clipboard_mutex_);
        if (!has_pending_server_clipboard_) {
            pending_clipboard_retries_ = 0;
            return;
        }
        raw_text = pending_server_clipboard_;
    }

    if (raw_text.empty()) {
        std::lock_guard<std::mutex> lk(clipboard_mutex_);
        has_pending_server_clipboard_ = false;
        pending_clipboard_retries_ = 0;
        return;
    }

    std::wstring decoded_wide = DecodeRfbCutTextToWide(raw_text);
    std::string normalized_lf = NormalizeLineEndingsToLf(WideToUtf8String(decoded_wide));
    if (normalized_lf == last_synced_clipboard_utf8_ && !normalized_lf.empty()) {
        std::lock_guard<std::mutex> lk(clipboard_mutex_);
        has_pending_server_clipboard_ = false;
        SecureWipeString(&pending_server_clipboard_);
        pending_clipboard_retries_ = 0;
        return;
    }

    std::string crlf_utf8 = NormalizeLineEndingsToCrlf(normalized_lf);
    std::wstring wide_crlf = DecodeRfbCutTextToWide(crlf_utf8);
    if (TryWriteWindowsClipboardText(wide_crlf)) {
        last_synced_clipboard_utf8_ = std::move(normalized_lf);
        last_written_clipboard_seq_ = GetClipboardSequenceNumber();
        last_observed_clipboard_seq_ = last_written_clipboard_seq_;
        has_written_remote_clipboard_ = true;
        pending_clipboard_retries_ = 0;
        std::lock_guard<std::mutex> lk(clipboard_mutex_);
        has_pending_server_clipboard_ = false;
        SecureWipeString(&pending_server_clipboard_);
    } else if (pending_clipboard_retries_ > 0) {
        --pending_clipboard_retries_;
        next_clipboard_retry_ms_ = NowMs() + 50u;
    }
}

void ViewerApp::ClearRemoteClipboardOnExit() {
    if (!hwnd_ || !has_written_remote_clipboard_) {
        return;
    }
    if (GetClipboardSequenceNumber() == last_written_clipboard_seq_) {
        if (OpenClipboard(hwnd_)) {
            EmptyClipboard();
            CloseClipboard();
        }
    }
    has_written_remote_clipboard_ = false;
    SecureWipeString(&last_synced_clipboard_utf8_);
}

void ViewerApp::CancelPendingAuth() {
    std::lock_guard<std::mutex> lk(auth_mutex_);
    if (auth_waiting_) {
        auth_cancelled_ = true;
        auth_response_.Wipe();
        auth_response_.cancelled = true;
        auth_cv_.notify_all();
    }
}

void ViewerApp::StopSession() {
    app_chooser_open_ = false;
    hud_settings_open_ = false;
    renderer_.ResetScrollAnimation();
    renderer_.ResetAppSwitch();
    wheel_accum_v_.Reset();
    wheel_accum_h_.Reset();
    CancelPendingAuth();
    wasapi_audio_.Stop();
    audio_client_.Stop();
    ReleaseAllPluginInputs();
    helper_client_.SetPluginMessageCallback(nullptr);
    helper_client_.SetClipboardCallback(nullptr);
    if (options_.prefs.match_display) {
        (void)helper_client_.SendClearDisplay();
    }
    helper_client_.Stop();
    last_sent_display_w_ = 0;
    last_sent_display_h_ = 0;
    last_sent_display_scale_ = 0;
    last_sent_display_epoch_ = 0;
    {
        std::lock_guard<std::mutex> lk(plugin_msg_mutex_);
        pending_plugin_msgs_.clear();
    }
    plugin_state_.ResetAll();
    magic_overlay_.Dismiss();
    last_observed_cursor_gen_ = 0;
    last_helper_connected_ = false;
    if (session_) {
        key_mapper_.ReleaseAll(session_.get());
        session_->Stop();
    }
}

void ViewerApp::StartSession() {
    StopSession();
    renderer_.NotifyUserInteraction();
    if (!session_) {
        session_ = RfbSession::Create();
    }

    {
        std::lock_guard<std::mutex> lk(event_mutex_);
        latest_session_state_ = SessionState::Connecting;
        latest_status_text_ = "Mac 화면 공유 서버에 연결 중...";
        latest_is_error_ = false;
        latest_is_auth_failure_ = false;
        session_event_dirty_ = true;
    }

    show_modal_ = true;
    waiting_for_auth_input_ = false;
    banner_is_error_ = false;
    banner_text_ = "Mac 화면 공유 서버에 연결 중...";
    last_rendered_frame_gen_ = 0;
    needs_render_ = true;

    SessionCallbacks cb;
    cb.on_auth_required = [this](const AuthRequest& req) -> AuthCredentials {
        return OnWorkerAuthRequired(req);
    };

    cb.on_state_changed = [this](SessionState st, const std::string& msg) {
        {
            std::lock_guard<std::mutex> lk(event_mutex_);
            latest_session_state_ = st;
            if (!msg.empty() && !latest_is_error_) {
                latest_status_text_ = msg;
            }
            session_event_dirty_ = true;
        }
        if (hwnd_) {
            PostMessageW(hwnd_, kWmAppSyncSession, 0, 0);
        }
    };

    cb.on_connected = [this](uint32_t /*w*/, uint32_t /*h*/, const std::string& /*desktop*/) {
        {
            std::lock_guard<std::mutex> lk(event_mutex_);
            latest_session_state_ = SessionState::Connected;
            latest_is_error_ = false;
            latest_status_text_.clear();
            session_event_dirty_ = true;
        }
        if (hwnd_) {
            PostMessageW(hwnd_, kWmAppSyncSession, 0, 0);
        }
    };

    cb.on_frame_updated = [this](uint64_t /*gen*/) {
        if (hwnd_ && !frame_msg_queued_.exchange(true, std::memory_order_acq_rel)) {
            PostMessageW(hwnd_, kWmAppFrameReady, 0, 0);
        }
    };

    cb.on_server_cut_text = [this](const std::string& text) {
        if (helper_client_.IsConnected()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lk(clipboard_mutex_);
            pending_server_clipboard_ = text;
            has_pending_server_clipboard_ = true;
        }
        if (hwnd_) {
            PostMessageW(hwnd_, kWmAppServerClipboard, 0, 0);
        }
    };

    helper_client_.SetClipboardCallback([this](const std::string& utf8_text) {
        {
            std::lock_guard<std::mutex> lk(clipboard_mutex_);
            pending_server_clipboard_ = utf8_text;
            has_pending_server_clipboard_ = true;
        }
        if (hwnd_) {
            PostMessageW(hwnd_, kWmAppServerClipboard, 0, 0);
        }
    });

    helper_client_.SetPluginMessageCallback([this](const PluginMessage& msg) {
        {
            std::lock_guard<std::mutex> lk(plugin_msg_mutex_);
            if (pending_plugin_msgs_.size() < 256u) {
                pending_plugin_msgs_.push_back(msg);
            }
        }
        if (hwnd_) {
            PostMessageW(hwnd_, kWmAppPluginMessage, 0, 0);
        }
    });

    cb.on_error = [this](const std::string& err, bool is_auth_failure) {
        {
            std::lock_guard<std::mutex> lk(event_mutex_);
            latest_session_state_ = SessionState::Error;
            latest_status_text_ = err.empty() ? "연결이 종료되었습니다." : err;
            latest_is_error_ = true;
            latest_is_auth_failure_ = is_auth_failure;
            session_event_dirty_ = true;
        }
        if (hwnd_) {
            PostMessageW(hwnd_, kWmAppSyncSession, 0, 0);
        }
    };

    session_->Start(active_config_, std::move(cb));
}

AuthCredentials ViewerApp::OnWorkerAuthRequired(const AuthRequest& request) {
    // 1. Check automated test environment credentials on initial connect attempt.
    if (!auto_env_attempted_ && !options_.auto_pass_env.empty()) {
        auto_env_attempted_ = true;
        std::string env_pass;
        if (ReadEnvVarUtf8(options_.auto_pass_env, &env_pass)) {
            AuthCredentials auto_creds;
            auto_creds.cancelled = false;
            auto_creds.username = options_.auto_user;
            auto_creds.password = env_pass;
            SecureWipeString(&env_pass);
            if (request.kind != AuthKind::AppleDiffieHellman || !auto_creds.username.empty()) {
                return auto_creds;
            }
        }
    }

    // 2. Check one-shot credentials submitted alongside host/SOCKS5 change or reconnect.
    {
        std::unique_lock<std::mutex> lk(auth_mutex_);
        if (has_oneshot_creds_) {
            has_oneshot_creds_ = false;
            AuthCredentials out = std::move(oneshot_creds_);
            oneshot_creds_.Wipe();
            return out;
        }

        auth_waiting_ = true;
        auth_submitted_ = false;
        auth_cancelled_ = false;
        pending_auth_req_ = request;
        auth_response_.Wipe();

        if (hwnd_) {
            PostMessageW(hwnd_, kWmAppAuthPrompt, static_cast<WPARAM>(request.kind), 0);
        }

        auth_cv_.wait(lk, [this]() { return auth_submitted_ || auth_cancelled_; });
        auth_waiting_ = false;

        AuthCredentials result = std::move(auth_response_);
        auth_response_.Wipe();
        if (auth_cancelled_) {
            result.Wipe();
            result.cancelled = true;
        }
        return result;
    }
}

void ViewerApp::SubmitLoginModal() {
    std::string parsed_host;
    uint16_t parsed_port = active_config_.port;
    if (!ParseHostPortString(modal_host_text_, &parsed_host, &parsed_port, 5900)) {
        banner_is_error_ = true;
        banner_text_ = "올바른 대상 호스트 형식(예: 100.x.y.z:5900)을 입력해 주세요.";
        show_advanced_settings_ = true;
        focused_field_ = ModalField::TargetHost;
        needs_render_ = true;
        return;
    }

    std::string normalized_socks5;
    if (!modal_socks5_text_.empty()) {
        std::string shost;
        uint16_t sport = 1055;
        if (!ParseHostPortString(modal_socks5_text_, &shost, &sport, 1055)) {
            banner_is_error_ = true;
            banner_text_ = "올바른 SOCKS5 주소(예: 127.0.0.1:1055)를 입력하거나 비워 주세요.";
            show_advanced_settings_ = true;
            focused_field_ = ModalField::Socks5;
            needs_render_ = true;
            return;
        }
        normalized_socks5 = shost + ":" + std::to_string(sport);
    }

    const bool route_changed = (parsed_host != active_config_.host) ||
                               (parsed_port != active_config_.port) ||
                               (normalized_socks5 != active_config_.socks5_proxy);

    const bool need_user = waiting_for_auth_input_ && (modal_auth_kind_ == AuthKind::AppleDiffieHellman);
    const bool need_pass = waiting_for_auth_input_ && (modal_auth_kind_ != AuthKind::None);

    if (!route_changed && need_user && modal_username_.empty()) {
        banner_is_error_ = true;
        banner_text_ = "Mac 사용자 이름을 입력해 주세요.";
        focused_field_ = ModalField::Username;
        needs_render_ = true;
        return;
    }
    if (!route_changed && need_pass && modal_password_.empty()) {
        banner_is_error_ = true;
        banner_text_ = "암호를 입력해 주세요.";
        focused_field_ = ModalField::Password;
        needs_render_ = true;
        return;
    }

    // Check if worker thread is currently paused inside OnWorkerAuthRequired with unchanged route.
    {
        std::lock_guard<std::mutex> lk(auth_mutex_);
        if (auth_waiting_ && !route_changed) {
            auth_response_.cancelled = false;
            auth_response_.username = modal_username_;
            auth_response_.password = modal_password_;
            auth_submitted_ = true;
            auth_cv_.notify_all();

            // Scrub password from UI buffer immediately on submit; keep username only until session ends.
            SecureWipeString(&modal_password_);
            waiting_for_auth_input_ = false;
            banner_is_error_ = false;
            banner_text_ = "인증 확인 중...";
            needs_render_ = true;
            return;
        }
    }

    // Otherwise update route config and reconnect cleanly (carrying entered credentials in-memory if provided).
    active_config_.host = parsed_host;
    active_config_.port = parsed_port;
    active_config_.socks5_proxy = normalized_socks5;
    modal_host_text_ = active_config_.host + ":" + std::to_string(active_config_.port);
    modal_socks5_text_ = active_config_.socks5_proxy;

    {
        std::lock_guard<std::mutex> lk(auth_mutex_);
        if (!modal_password_.empty()) {
            oneshot_creds_.cancelled = false;
            oneshot_creds_.username = modal_username_;
            oneshot_creds_.password = modal_password_;
            has_oneshot_creds_ = true;
            SecureWipeString(&modal_password_);
        } else {
            has_oneshot_creds_ = false;
            oneshot_creds_.Wipe();
        }
    }

    StartSession();
}

void ViewerApp::AdvanceModalFocus(bool reverse) {
    const bool show_auth_inputs = waiting_for_auth_input_ || banner_is_error_;
    std::vector<ModalField> order;
    if (show_auth_inputs && modal_auth_kind_ == AuthKind::AppleDiffieHellman) {
        order.push_back(ModalField::Username);
    }
    if (show_auth_inputs && modal_auth_kind_ != AuthKind::None) {
        order.push_back(ModalField::Password);
    }
    if (show_advanced_settings_) {
        order.push_back(ModalField::TargetHost);
        order.push_back(ModalField::Socks5);
    }
    if (order.empty()) return;

    auto it = std::find(order.begin(), order.end(), focused_field_);
    if (it == order.end()) {
        focused_field_ = order.front();
    } else {
        const ptrdiff_t idx = it - order.begin();
        const ptrdiff_t n = static_cast<ptrdiff_t>(order.size());
        const ptrdiff_t next_idx = reverse ? ((idx - 1 + n) % n) : ((idx + 1) % n);
        focused_field_ = order[static_cast<size_t>(next_idx)];
    }
    needs_render_ = true;
}

std::string* ViewerApp::ActiveModalFieldBuffer() {
    const bool show_auth_inputs = waiting_for_auth_input_ || banner_is_error_;
    switch (focused_field_) {
        case ModalField::Username:
            return (show_auth_inputs && modal_auth_kind_ == AuthKind::AppleDiffieHellman) ? &modal_username_ : nullptr;
        case ModalField::Password:
            return (show_auth_inputs && modal_auth_kind_ != AuthKind::None) ? &modal_password_ : nullptr;
        case ModalField::TargetHost:
            return show_advanced_settings_ ? &modal_host_text_ : nullptr;
        case ModalField::Socks5:
            return show_advanced_settings_ ? &modal_socks5_text_ : nullptr;
    }
    return nullptr;
}

void ViewerApp::PasteClipboardIntoModalField() {
    std::string* target = ActiveModalFieldBuffer();
    if (!target || !hwnd_) return;
    if (!OpenClipboard(hwnd_)) return;

    HANDLE hdata = GetClipboardData(CF_UNICODETEXT);
    if (hdata) {
        const wchar_t* wptr = static_cast<const wchar_t*>(GlobalLock(hdata));
        if (wptr) {
            std::wstring clean;
            for (size_t i = 0; wptr[i] != L'\0' && i < 256; ++i) {
                if (wptr[i] != L'\r' && wptr[i] != L'\n' && wptr[i] != L'\t') {
                    clean.push_back(wptr[i]);
                }
            }
            GlobalUnlock(hdata);
            std::string utf8 = WideToUtf8String(clean);
            if (target->size() + utf8.size() <= 256) {
                target->append(utf8);
            }
            SecureWipeString(&utf8);
            volatile wchar_t* vp = clean.empty() ? nullptr : &clean[0];
            for (size_t i = 0; i < clean.size(); ++i) vp[i] = 0;
            modal_pasted_clipboard_seq_ = GetClipboardSequenceNumber();
            has_modal_pasted_clipboard_ = true;
            needs_render_ = true;
        }
    }
    CloseClipboard();
}

bool ViewerApp::MapClientToRemote(float client_x,
                                  float client_y,
                                  uint16_t* out_x,
                                  uint16_t* out_y) const {
    const uint32_t fb_w = renderer_.remote_fb_width();
    const uint32_t fb_h = renderer_.remote_fb_height();
    const RectF& vp = hit_regions_.remote_viewport;
    if (fb_w == 0 || fb_h == 0 || vp.width() <= 1.0f || vp.height() <= 1.0f) {
        return false;
    }
    uint32_t crop_x = 0;
    uint32_t crop_y = 0;
    uint32_t crop_w = fb_w;
    uint32_t crop_h = fb_h;
    if (active_display_crop_.w > 0 && active_display_crop_.h > 0 &&
        active_display_crop_.x < fb_w && active_display_crop_.y < fb_h) {
        crop_x = active_display_crop_.x;
        crop_y = active_display_crop_.y;
        crop_w = std::min<uint32_t>(active_display_crop_.w, fb_w - crop_x);
        crop_h = std::min<uint32_t>(active_display_crop_.h, fb_h - crop_y);
        if (crop_w == 0 || crop_h == 0) {
            crop_x = 0;
            crop_y = 0;
            crop_w = fb_w;
            crop_h = fb_h;
        }
    }
    const float rel_x = std::clamp((client_x - vp.left) / vp.width(), 0.0f, 1.0f);
    const float rel_y = std::clamp((client_y - vp.top) / vp.height(), 0.0f, 1.0f);
    const uint32_t rx = std::min<uint32_t>(
        fb_w - 1u, crop_x + std::min<uint32_t>(crop_w - 1u, static_cast<uint32_t>(rel_x * static_cast<float>(crop_w))));
    const uint32_t ry = std::min<uint32_t>(
        fb_h - 1u, crop_y + std::min<uint32_t>(crop_h - 1u, static_cast<uint32_t>(rel_y * static_cast<float>(crop_h))));
    *out_x = static_cast<uint16_t>(rx);
    *out_y = static_cast<uint16_t>(ry);
    return true;
}

bool ViewerApp::IsPointOverHud(float x, float y) const noexcept {
    if (hud_reveal_ <= 0.25f) return false;
    if (hit_regions_.hud_pill.contains(x, y)) return true;
    if (hud_settings_open_ && hit_regions_.hud_settings_popover.contains(x, y)) return true;
    return false;
}

bool ViewerApp::HitTestPluginUi(float x, float y, PluginHitTarget* out) const {
    for (auto it = hit_regions_.plugin_hits.rbegin(); it != hit_regions_.plugin_hits.rend(); ++it) {
        if (it->rect.contains(x, y)) {
            if (out) *out = *it;
            return true;
        }
    }
    return false;
}

void ViewerApp::DrainPluginMessages() {
    std::vector<PluginMessage> batch;
    {
        std::lock_guard<std::mutex> lk(plugin_msg_mutex_);
        batch.swap(pending_plugin_msgs_);
    }
    if (batch.empty()) return;
    const uint64_t now_ms = NowMs();
    bool changed = false;
    for (auto& msg : batch) {
        if (msg.kind == PluginMessage::Kind::UiUpsert) {
            msg.surface.received_steady_ms = now_ms;
        }
        if (plugin_state_.ApplyMessage(msg)) {
            changed = true;
        }
    }
    if (changed) {
        needs_render_ = true;
    }
}

void ViewerApp::ReleaseAllPluginInputs() {
    consumed_plugin_scans_.clear();
    if (session_) {
        for (const auto& kv : active_plugin_remaps_) {
            for (auto it = kv.second.rbegin(); it != kv.second.rend(); ++it) {
                session_->SendKeyEvent(*it, false);
            }
        }
        for (const auto& kv : held_pointer_keysyms_) {
            for (auto it = kv.second.rbegin(); it != kv.second.rend(); ++it) {
                session_->SendKeyEvent(*it, false);
            }
        }
    }
    active_plugin_remaps_.clear();
    held_pointer_keysyms_.clear();
    plugin_wheel_accum_v_ = 0;
    plugin_wheel_accum_h_ = 0;
}

void ViewerApp::EmitPluginKeysymSequence(uint32_t keysym,
                                         bool ctrl,
                                         bool alt,
                                         bool shift,
                                         bool super,
                                         std::vector<uint32_t>* hold_out) {
    if (!session_ || keysym == 0) return;
    std::vector<uint32_t> mods;
    if (ctrl) mods.push_back(rfb_keysym::kControlL);
    if (alt) mods.push_back(rfb_keysym::kAltL);
    if (shift) mods.push_back(rfb_keysym::kShiftL);
    if (super) mods.push_back(rfb_keysym::kSuperL);
    if (hold_out) {
        hold_out->clear();
        for (uint32_t m : mods) {
            session_->SendKeyEvent(m, true);
            hold_out->push_back(m);
        }
        session_->SendKeyEvent(keysym, true);
        hold_out->push_back(keysym);
    } else {
        for (uint32_t m : mods) session_->SendKeyEvent(m, true);
        session_->SendKeyEvent(keysym, true);
        session_->SendKeyEvent(keysym, false);
        for (auto it = mods.rbegin(); it != mods.rend(); ++it) session_->SendKeyEvent(*it, false);
    }
}

void ViewerApp::HandleRemoteMouseMove(float x, float y) {
    if (!session_ || show_modal_) return;
    if (IsPointOverHud(x, y)) {
        return;
    }
    PluginHitTarget hit{};
    if (HitTestPluginUi(x, y, &hit)) {
        return;
    }
    uint16_t rx = 0, ry = 0;
    if (MapClientToRemote(x, y, &rx, &ry)) {
        if ((remote_button_mask_ & rfb_button::kLeft) != 0) {
            renderer_.NotifyScrollInput(NowMs());
        }
        session_->SendPointerEvent(rx, ry, remote_button_mask_);
    }
}

void ViewerApp::HandleRemoteMouseButton(float x, float y, uint8_t button_bit, bool down) {
    if (down) {
        if (renderer_.CancelScrollPrediction()) needs_render_ = true;
        if (renderer_.CancelAppSwitch()) needs_render_ = true;
        remote_button_mask_ |= button_bit;
    } else {
        remote_button_mask_ &= static_cast<uint8_t>(~button_bit);
    }
    if (!session_ || show_modal_) return;
    if (down) {
        renderer_.NotifyUserInteraction();
    }
    uint16_t rx = 0, ry = 0;
    if (MapClientToRemote(x, y, &rx, &ry)) {
        if (down) {
            if (button_bit == rfb_button::kLeft) {
                if (options_.predictive_switch && !app_chooser_open_ && remote_button_mask_ == rfb_button::kLeft &&
                    !magic_overlay_.active() && session_->GetState() == SessionState::Connected) {
                    const auto now = NowMs();
                    const auto gen = session_->GetFrameGeneration();
                    renderer_.ObserveApp(helper_client_.GetSnapshot(1800), active_display_crop_, now, gen);
                    renderer_.BeginAppSwitch(SwitchIntent::OutsideClick, now, gen, rx, ry);
                }
                magic_overlay_.OnRemoteLeftClick(rx, ry, NowMs());
            } else {
                magic_overlay_.OnBarrier(NowMs());
            }
            session_->FlushPendingKeys();
            needs_render_ = true;
        }
        session_->SendPointerEvent(rx, ry, remote_button_mask_);
    }
}

void ViewerApp::HandleRemoteMouseWheel(float x, float y, int delta, bool horizontal) {
    if (renderer_.CancelAppSwitch()) needs_render_ = true;
    if (!session_ || show_modal_) return;
    if (IsPointOverHud(x, y)) return;

    const RemoteTextContext ctx = helper_client_.GetSnapshot();
    const bool secure = ctx.connected && ctx.secure;
    const EffectiveInputProfile profile =
        plugin_state_.ResolveInputProfile(ctx.connected ? ctx.scroll_context : 0u, secure);
    float scale_mult = 1.0f;
    if (profile.has_scroll_rule) {
        if (profile.scroll_rule.swap_axes) {
            horizontal = !horizontal;
        }
        scale_mult = horizontal ? profile.scroll_rule.scale_h : profile.scroll_rule.scale_v;
    }

    renderer_.NotifyUserInteraction();
    if (magic_overlay_.active()) {
        magic_overlay_.OnBarrier(NowMs());
        session_->FlushPendingKeys();
        needs_render_ = true;
    }

    const uint64_t now_ms = NowMs();
    if (profile.has_scroll_rule &&
        (profile.scroll_rule.mode == PluginScrollMode::WheelToKeysym ||
         profile.scroll_rule.mode == PluginScrollMode::WheelToAction)) {
        if (now_ms >= plugin_wheel_last_ms_ && (now_ms - plugin_wheel_last_ms_) > 250u) {
            plugin_wheel_accum_v_ = 0;
            plugin_wheel_accum_h_ = 0;
        }
        plugin_wheel_last_ms_ = now_ms;
        int& acc = horizontal ? plugin_wheel_accum_h_ : plugin_wheel_accum_v_;
        acc += delta;
        while (std::abs(acc) >= 120) {
            const bool up = (acc > 0);
            acc += up ? -120 : 120;
            const auto& sr = profile.scroll_rule;
            if (sr.mode == PluginScrollMode::WheelToKeysym) {
                const uint32_t sym = up ? sr.keysym_up : sr.keysym_down;
                if (sym != 0) {
                    EmitPluginKeysymSequence(sym, sr.mod_ctrl, sr.mod_alt, sr.mod_shift, sr.mod_super, nullptr);
                }
            } else {
                const std::string& act = up ? sr.action_up : sr.action_down;
                if (!act.empty()) {
                    helper_client_.SendPluginEvent(sr.plugin_id, "wheel", "", act);
                }
            }
        }
        return;
    }

    int effective_delta = delta;
    if (scale_mult != 1.0f && delta != 0) {
        effective_delta = static_cast<int>(std::lround(static_cast<float>(delta) * scale_mult));
        if (effective_delta == 0) effective_delta = (delta > 0) ? 1 : -1;
    }

    ScrollWheelAccumulator* accum = horizontal ? &wheel_accum_h_ : &wheel_accum_v_;
    const float scroll_speed = ClampScrollSpeed(options_.prefs.scroll_speed);
    uint16_t rx = 0, ry = 0;
    const bool mapped = MapClientToRemote(x, y, &rx, &ry);
    const auto notify_wheel = [&](int units, WheelSource source) {
        if (horizontal) {
            renderer_.NotifyHorizontalWheel(now_ms, units);
        } else if (profile.ShouldSuppressPredictiveScroll() ||
                   !mapped || remote_button_mask_ || !hit_regions_.remote_viewport.contains(x, y) ||
                   (GetKeyState(VK_CONTROL) & 0x8000) || (GetKeyState(VK_SHIFT) & 0x8000) ||
                   (GetKeyState(VK_MENU) & 0x8000) || session_->GetState() != SessionState::Connected) {
            renderer_.NotifyScrollInput(now_ms);
        } else {
            renderer_.SetScrollContext(ctx);
            renderer_.NotifyVerticalWheel(now_ms, units, source, rx, ry);
        }
        // The first preview must not wait for kWmAppFrameReady.
        needs_render_ = true;
    };

    // Fast path: when mac-mirror-helper is connected with Accessibility permission,
    // inject native pixel-level macOS CGEvent scroll directly over port 5901 (0ms throttle,
    // smooth trackpad-like velocity & precision touchpad support).
    if (helper_client_.IsConnected() && magic_overlay_.helper_ax_trusted()) {
        const int px = accum->AccumulatePixels(effective_delta, now_ms, scroll_speed);
        if (px == 0) return;
        // Win32 WM_MOUSEWHEEL: +delta = scroll up -> macOS CGEvent wheel1 > 0 = scroll up.
        // Win32 WM_MOUSEHWHEEL: +delta = scroll right -> macOS CGEvent wheel2 < 0 = scroll right.
        const int32_t dy = horizontal ? 0 : px;
        const int32_t dx = horizontal ? -px : 0;
        if (helper_client_.SendScrollPixels(dy, dx)) {
            notify_wheel(px, WheelSource::HelperPixels);
            return;
        }
    }

    // Fallback path (no helper / no AX trust): RFB button 4/5/6/7 wheel clicks with
    // user scroll_speed scaling, 6ms pacing, and multi-click batching.
    const int steps = accum->Accumulate(effective_delta, now_ms, scroll_speed);
    if (steps == 0) return;

    if (mapped) {
        session_->SendWheelEvent(rx, ry, horizontal ? 0 : steps, horizontal ? steps : 0, remote_button_mask_);
        notify_wheel(steps, WheelSource::RfbSteps);
    }
}

LRESULT CALLBACK ViewerApp::StaticWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    ViewerApp* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = static_cast<ViewerApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<ViewerApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleMessage(msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT ViewerApp::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps = {};
            BeginPaint(hwnd_, &ps);
            EndPaint(hwnd_, &ps);
            needs_render_ = true;
            return 0;
        }

        case WM_SIZE: {
            if (wparam == SIZE_MINIMIZED) renderer_.ResetAppSwitch();
            const uint32_t w = LOWORD(lparam);
            const uint32_t h = HIWORD(lparam);
            if (w > 0 && h > 0 && wparam != SIZE_MINIMIZED) {
                dpi_scale_ = QueryWindowDpiScale(hwnd_);
                renderer_.Resize(w, h, dpi_scale_);
                last_window_resize_ms_ = NowMs();
                if (!mouse_initialized_) {
                    mouse_x_ = static_cast<float>(w) * 0.52f;
                    mouse_y_ = static_cast<float>(h) * 0.54f;
                }
                needs_render_ = true;
            }
            return 0;
        }

        case WM_DPICHANGED: {
            dpi_scale_ = static_cast<float>(HIWORD(wparam)) / 96.0f;
            last_window_resize_ms_ = NowMs();
            const auto* suggested = reinterpret_cast<const RECT*>(lparam);
            if (suggested && !options_.prefs.fullscreen) {
                SetWindowPos(hwnd_,
                             nullptr,
                             suggested->left,
                             suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            needs_render_ = true;
            return 0;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lparam) == HTCLIENT) {
                if (!show_modal_) {
                    // Hide OS cursor inside the live session window; D3D renders zero-lag vector macOS cursor!
                    SetCursor(nullptr);
                    return TRUE;
                }
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;
        }

        case WM_SETFOCUS: {
            SyncLocalClipboardToRemote(false);
            return 0;
        }

        case WM_CLIPBOARDUPDATE: {
            SyncLocalClipboardToRemote(false);
            return 0;
        }

        case WM_KILLFOCUS: {
            app_chooser_open_ = false;
            hud_settings_open_ = false;
            renderer_.ResetAppSwitch();
            renderer_.CancelScrollPrediction();
            remote_button_mask_ = 0;
            dragging_slider_ = false;
            dragging_scroll_slider_ = false;
            wheel_accum_v_.Reset();
            wheel_accum_h_.Reset();
            magic_overlay_.OnBarrier(NowMs());
            ReleaseAllPluginInputs();
            if (session_) {
                session_->FlushPendingKeys();
                key_mapper_.ReleaseAll(session_.get());
            }
            needs_render_ = true;
            return 0;
        }

        case kWmAppFrameReady: {
            frame_msg_queued_.store(false, std::memory_order_release);
            needs_render_ = true;
            return 0;
        }

        case kWmAppServerClipboard: {
            pending_clipboard_retries_ = 5;
            next_clipboard_retry_ms_ = 0;
            ApplyPendingServerClipboard();
            return 0;
        }

        case kWmAppPluginMessage: {
            DrainPluginMessages();
            return 0;
        }

        case kWmAppAuthPrompt: {
            hud_settings_open_ = false;
            renderer_.ResetScrollAnimation();
            renderer_.ResetAppSwitch();
            modal_auth_kind_ = static_cast<AuthKind>(wparam);
            show_modal_ = true;
            waiting_for_auth_input_ = true;
            banner_is_error_ = false;
            banner_text_.clear();
            if (modal_auth_kind_ == AuthKind::AppleDiffieHellman && modal_username_.empty()) {
                focused_field_ = ModalField::Username;
            } else {
                focused_field_ = ModalField::Password;
            }
            needs_render_ = true;
            return 0;
        }

        case kWmAppSyncSession: {
            SessionState st = SessionState::Connecting;
            std::string text;
            bool is_err = false;
            bool is_auth_fail = false;
            {
                std::lock_guard<std::mutex> lk(event_mutex_);
                st = latest_session_state_;
                text = latest_status_text_;
                is_err = latest_is_error_;
                is_auth_fail = latest_is_auth_failure_;
                session_event_dirty_ = false;
            }

            if (st == SessionState::Connected) {
                show_modal_ = false;
                waiting_for_auth_input_ = false;
                banner_is_error_ = false;
                banner_text_.clear();
                // Scrub username from memory too once session is authenticated and live!
                SecureWipeString(&modal_username_);
                SecureWipeString(&modal_password_);
                // Push existing Windows text clipboard to Mac unless it was used for Login Modal credentials.
                SyncLocalClipboardToRemote(true);
                // Start silent side-channel connection to optional Mac Accessibility helper.
                if (options_.helper_enabled && !active_config_.host.empty() && options_.helper_port > 0) {
                    helper_client_.Start(active_config_.host, options_.helper_port, active_config_.socks5_proxy);
                }
                // Start bidirectional audio stream (Mac speaker -> Windows, Windows mic -> Mac virtual mic).
                if (options_.audio_enabled && !active_config_.host.empty() && options_.audio_port > 0) {
                    audio_client_.SetSpeakerEnabled(options_.prefs.speaker_enabled);
                    audio_client_.SetMicEnabled(options_.prefs.mic_enabled);
                    audio_client_.Start(active_config_.host, options_.audio_port, active_config_.socks5_proxy);
                    wasapi_audio_.Start(&audio_client_);
                }
            } else if (is_err || st == SessionState::Error) {
                hud_settings_open_ = false;
                wasapi_audio_.Stop();
                audio_client_.Stop();
                renderer_.ResetScrollAnimation();
                renderer_.ResetAppSwitch();
                show_modal_ = true;
                waiting_for_auth_input_ = true;
                banner_is_error_ = true;
                banner_text_ = text;
                if (is_auth_fail) {
                    focused_field_ = (modal_auth_kind_ == AuthKind::AppleDiffieHellman && modal_username_.empty())
                                         ? ModalField::Username
                                         : ModalField::Password;
                }
            } else if (!waiting_for_auth_input_ && !text.empty()) {
                banner_is_error_ = false;
                banner_text_ = text;
            }
            needs_render_ = true;
            return 0;
        }

        case WM_MOUSEMOVE: {
            const float mx = static_cast<float>(GET_X_LPARAM(lparam));
            const float my = static_cast<float>(GET_Y_LPARAM(lparam));
            mouse_x_ = mx;
            mouse_y_ = my;
            mouse_in_window_ = true;
            mouse_initialized_ = true;
            needs_render_ = true;

            TRACKMOUSEEVENT tme = {};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            TrackMouseEvent(&tme);

            if (dragging_slider_) {
                SetCursorScaleFromSliderX(mx);
                return 0;
            }
            if (dragging_scroll_slider_) {
                SetScrollSpeedFromSliderX(mx);
                return 0;
            }

            if (!show_modal_) {
                // Top 6px trigger reveals the Floating Pill HUD smoothly.
                if (my <= 6.0f * dpi_scale_) {
                    hud_wanted_ = true;
                    hud_pointer_entered_ = true;
                    hud_last_active_ms_ = NowMs();
                    hud_peek_duration_ms_ = 1200;
                } else if (hud_wanted_ &&
                           (hit_regions_.hud_pill.contains(mx, my) ||
                            (hud_settings_open_ && hit_regions_.hud_settings_popover.contains(mx, my)))) {
                    hud_pointer_entered_ = true;
                    hud_last_active_ms_ = NowMs();
                    hud_peek_duration_ms_ = 1200;
                }
                HandleRemoteMouseMove(mx, my);
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            if (!options_.prefs.fullscreen) {
                mouse_in_window_ = false;
                needs_render_ = true;
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd_);
            const float mx = static_cast<float>(GET_X_LPARAM(lparam));
            const float my = static_cast<float>(GET_Y_LPARAM(lparam));
            mouse_x_ = mx;
            mouse_y_ = my;
            mouse_initialized_ = true;
            needs_render_ = true;

            if (show_modal_) {
                if (hit_regions_.modal_gear_button.contains(mx, my)) {
                    show_advanced_settings_ = !show_advanced_settings_;
                    if (show_advanced_settings_ && !waiting_for_auth_input_) {
                        focused_field_ = ModalField::TargetHost;
                    }
                } else if (hit_regions_.modal_username_field.contains(mx, my)) {
                    focused_field_ = ModalField::Username;
                } else if (hit_regions_.modal_password_field.contains(mx, my)) {
                    focused_field_ = ModalField::Password;
                } else if (show_advanced_settings_ && hit_regions_.modal_host_field.contains(mx, my)) {
                    focused_field_ = ModalField::TargetHost;
                } else if (show_advanced_settings_ && hit_regions_.modal_socks5_field.contains(mx, my)) {
                    focused_field_ = ModalField::Socks5;
                } else if (hit_regions_.modal_connect_button.contains(mx, my)) {
                    SubmitLoginModal();
                } else if (hit_regions_.modal_exit_button.contains(mx, my)) {
                    DestroyWindow(hwnd_);
                }
                return 0;
            }

            if (IsPointOverHud(mx, my)) {
                hud_last_active_ms_ = NowMs();
                hud_pointer_entered_ = true;
                if (hit_regions_.hud_settings_button.contains(mx, my)) {
                    hud_settings_open_ = !hud_settings_open_;
                    hud_wanted_ = true;
                } else if (hud_settings_open_ && hit_regions_.hud_slider_hit_box.contains(mx, my)) {
                    dragging_slider_ = true;
                    SetCapture(hwnd_);
                    SetCursorScaleFromSliderX(mx);
                } else if (hud_settings_open_ && hit_regions_.hud_scroll_slider_hit_box.contains(mx, my)) {
                    dragging_scroll_slider_ = true;
                    SetCapture(hwnd_);
                    SetScrollSpeedFromSliderX(mx);
                } else if (hud_settings_open_ && hit_regions_.hud_quality_button.contains(mx, my)) {
                    CycleQualityMode();
                } else if (hit_regions_.hud_speaker_button.contains(mx, my)) {
                    ToggleSpeaker();
                } else if (hit_regions_.hud_mic_button.contains(mx, my)) {
                    ToggleMic();
                } else if (hit_regions_.hud_framegen_button.contains(mx, my)) {
                    CycleFrameGenMode();
                } else if (hit_regions_.hud_magic_button.contains(mx, my)) {
                    ToggleMagicTyping();
                } else if (hud_settings_open_ && hit_regions_.hud_keymap_button.contains(mx, my)) {
                    ToggleSwapCtrlCmd();
                } else if (hit_regions_.hud_window_button.contains(mx, my)) {
                    ToggleFullscreen();
                } else if (hit_regions_.hud_exit_button.contains(mx, my)) {
                    DestroyWindow(hwnd_);
                }
                return 0;
            }
            if (hud_settings_open_) {
                hud_settings_open_ = false;
                hud_last_active_ms_ = NowMs();
                needs_render_ = true;
                return 0;
            }

            {
                const RemoteTextContext helper_snap = helper_client_.GetSnapshot();
                const bool secure = helper_snap.connected && helper_snap.secure;
                PluginHitTarget hit{};
                if (!secure && HitTestPluginUi(mx, my, &hit)) {
                    if (!hit.is_surface_body && !hit.action_id.empty()) {
                        magic_overlay_.OnBarrier(NowMs());
                        if (session_) session_->FlushPendingKeys();
                        helper_client_.SendPluginEvent(hit.plugin_id, "action", hit.surface_id, hit.action_id);
                    }
                    needs_render_ = true;
                    return 0;
                }
                std::vector<std::pair<std::string, std::string>> dismissed;
                if (plugin_state_.DismissActionBars(&dismissed)) {
                    for (const auto& d : dismissed) {
                        helper_client_.SendPluginEvent(d.first, "dismiss", d.second, "");
                    }
                    needs_render_ = true;
                }
            }

            key_mapper_.CancelPendingTap();
            SetCapture(hwnd_);
            HandleRemoteMouseButton(mx, my, rfb_button::kLeft, true);
            return 0;
        }

        case WM_LBUTTONUP: {
            const float mx = static_cast<float>(GET_X_LPARAM(lparam));
            const float my = static_cast<float>(GET_Y_LPARAM(lparam));
            if (dragging_slider_ || dragging_scroll_slider_) {
                dragging_slider_ = false;
                dragging_scroll_slider_ = false;
                ReleaseCapture();
                PersistUiPrefs();
                needs_render_ = true;
                return 0;
            }
            if (!show_modal_) {
                HandleRemoteMouseButton(mx, my, rfb_button::kLeft, false);
                if (remote_button_mask_ == 0) {
                    ReleaseCapture();
                }
            }
            return 0;
        }

        case WM_RBUTTONDOWN: {
            if (!show_modal_) {
                const float mx = static_cast<float>(GET_X_LPARAM(lparam));
                const float my = static_cast<float>(GET_Y_LPARAM(lparam));
                if (hud_settings_open_ && !IsPointOverHud(mx, my)) {
                    hud_settings_open_ = false;
                    needs_render_ = true;
                    return 0;
                }
                if (!IsPointOverHud(mx, my)) {
                    key_mapper_.CancelPendingTap();
                    SetCapture(hwnd_);
                    HandleRemoteMouseButton(mx, my, rfb_button::kRight, true);
                }
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            if (!show_modal_) {
                HandleRemoteMouseButton(
                    static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)), rfb_button::kRight, false);
                if (remote_button_mask_ == 0) ReleaseCapture();
            }
            return 0;
        }

        case WM_MBUTTONDOWN: {
            if (!show_modal_) {
                const float mx = static_cast<float>(GET_X_LPARAM(lparam));
                const float my = static_cast<float>(GET_Y_LPARAM(lparam));
                if (!IsPointOverHud(mx, my)) {
                    const RemoteTextContext ctx = helper_client_.GetSnapshot();
                    const bool secure = ctx.connected && ctx.secure;
                    const EffectiveInputProfile profile =
                        plugin_state_.ResolveInputProfile(ctx.connected ? ctx.scroll_context : 0u, secure);
                    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (const auto* pr = profile.MatchPointerButton(PluginPointerButton::Middle, ctrl, alt, shift)) {
                        magic_overlay_.OnBarrier(NowMs());
                        if (session_) session_->FlushPendingKeys();
                        if (pr->kind == PluginPointerActionKind::TriggerAction) {
                            helper_client_.SendPluginEvent(pr->plugin_id, "pointer", "", pr->action_id);
                        } else if (pr->kind == PluginPointerActionKind::RemoteKeysymTap) {
                            EmitPluginKeysymSequence(pr->keysym, pr->mod_ctrl, pr->mod_alt, pr->mod_shift, pr->mod_super, nullptr);
                        } else if (pr->kind == PluginPointerActionKind::RemoteKeysymHold) {
                            std::vector<uint32_t> held;
                            EmitPluginKeysymSequence(pr->keysym, pr->mod_ctrl, pr->mod_alt, pr->mod_shift, pr->mod_super, &held);
                            held_pointer_keysyms_[0] = std::move(held);
                        }
                        return 0;
                    }
                    key_mapper_.CancelPendingTap();
                    SetCapture(hwnd_);
                    HandleRemoteMouseButton(mx, my, rfb_button::kMiddle, true);
                }
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            if (!show_modal_) {
                auto it = held_pointer_keysyms_.find(0);
                if (it != held_pointer_keysyms_.end()) {
                    if (session_) {
                        for (auto rit = it->second.rbegin(); rit != it->second.rend(); ++rit) {
                            session_->SendKeyEvent(*rit, false);
                        }
                    }
                    held_pointer_keysyms_.erase(it);
                    return 0;
                }
                HandleRemoteMouseButton(
                    static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)), rfb_button::kMiddle, false);
                if (remote_button_mask_ == 0) ReleaseCapture();
            }
            return 0;
        }

        case WM_XBUTTONDOWN: {
            if (!show_modal_) {
                const WORD xb = GET_XBUTTON_WPARAM(wparam);
                const PluginPointerButton pbtn = (xb == XBUTTON2) ? PluginPointerButton::X2 : PluginPointerButton::X1;
                const int key_id = (xb == XBUTTON2) ? 2 : 1;
                const RemoteTextContext ctx = helper_client_.GetSnapshot();
                const bool secure = ctx.connected && ctx.secure;
                const EffectiveInputProfile profile =
                    plugin_state_.ResolveInputProfile(ctx.connected ? ctx.scroll_context : 0u, secure);
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (const auto* pr = profile.MatchPointerButton(pbtn, ctrl, alt, shift)) {
                    magic_overlay_.OnBarrier(NowMs());
                    if (session_) session_->FlushPendingKeys();
                    if (pr->kind == PluginPointerActionKind::TriggerAction) {
                        helper_client_.SendPluginEvent(pr->plugin_id, "pointer", "", pr->action_id);
                    } else if (pr->kind == PluginPointerActionKind::RemoteKeysymTap) {
                        EmitPluginKeysymSequence(pr->keysym, pr->mod_ctrl, pr->mod_alt, pr->mod_shift, pr->mod_super, nullptr);
                    } else if (pr->kind == PluginPointerActionKind::RemoteKeysymHold) {
                        std::vector<uint32_t> held;
                        EmitPluginKeysymSequence(pr->keysym, pr->mod_ctrl, pr->mod_alt, pr->mod_shift, pr->mod_super, &held);
                        held_pointer_keysyms_[key_id] = std::move(held);
                    }
                    return TRUE;
                }
            }
            break;
        }

        case WM_XBUTTONUP: {
            if (!show_modal_) {
                const WORD xb = GET_XBUTTON_WPARAM(wparam);
                const int key_id = (xb == XBUTTON2) ? 2 : 1;
                auto it = held_pointer_keysyms_.find(key_id);
                if (it != held_pointer_keysyms_.end()) {
                    if (session_) {
                        for (auto rit = it->second.rbegin(); rit != it->second.rend(); ++rit) {
                            session_->SendKeyEvent(*rit, false);
                        }
                    }
                    held_pointer_keysyms_.erase(it);
                    return TRUE;
                }
            }
            break;
        }

        case WM_MOUSEWHEEL: {
            mirror_perf::record("wheel");
            POINT pt = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ScreenToClient(hwnd_, &pt);
            HandleRemoteMouseWheel(
                static_cast<float>(pt.x), static_cast<float>(pt.y), GET_WHEEL_DELTA_WPARAM(wparam), false);
            return 0;
        }

        case WM_MOUSEHWHEEL: {
            POINT pt = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ScreenToClient(hwnd_, &pt);
            HandleRemoteMouseWheel(
                static_cast<float>(pt.x), static_cast<float>(pt.y), GET_WHEEL_DELTA_WPARAM(wparam), true);
            return 0;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (!KeyMapEngine::IsModifierOnlyKey(static_cast<uint32_t>(wparam)) &&
                renderer_.CancelAppSwitch()) needs_render_ = true;
            if (renderer_.CancelScrollPrediction()) needs_render_ = true;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool alt  = (GetKeyState(VK_MENU) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

            // Global viewer hotkeys: Ctrl+Alt+Space, Ctrl+Alt+F, Ctrl+Alt+K, Ctrl+Alt+=, Ctrl+Alt+-
            if (ctrl && alt) {
                if (wparam == VK_SPACE) {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    if (!show_modal_) {
                        hud_wanted_ = !hud_wanted_;
                        if (!hud_wanted_) hud_settings_open_ = false;
                        hud_pinned_by_hotkey_ = hud_wanted_;
                        hud_pointer_entered_ = false;
                        hud_last_active_ms_ = NowMs();
                        needs_render_ = true;
                    }
                    return 0;
                }
                if (wparam == 'F') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    ToggleFullscreen();
                    return 0;
                }
                if (wparam == 'K') {
                    ToggleSwapCtrlCmd();
                    return 0;
                }
                if (wparam == 'G') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    CycleFrameGenMode();
                    return 0;
                }
                if (wparam == 'T') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    ToggleMagicTyping();
                    return 0;
                }
                if (wparam == 'A') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    ToggleSpeaker();
                    return 0;
                }
                if (wparam == 'M') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    ToggleMic();
                    return 0;
                }
                if (wparam == VK_OEM_PLUS || wparam == VK_ADD || wparam == '=' || wparam == '+') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    AdjustCursorScale(+0.2f);
                    return 0;
                }
                if (wparam == VK_OEM_MINUS || wparam == VK_SUBTRACT || wparam == '-') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    AdjustCursorScale(-0.2f);
                    return 0;
                }
                if (wparam == VK_OEM_6 || wparam == ']') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    AdjustScrollSpeed(+0.2f);
                    return 0;
                }
                if (wparam == VK_OEM_4 || wparam == '[') {
                    if (session_) key_mapper_.ReleaseAll(session_.get());
                    AdjustScrollSpeed(-0.2f);
                    return 0;
                }
            }

            if (show_modal_) {
                if (wparam == VK_ESCAPE) {
                    DestroyWindow(hwnd_);
                    return 0;
                }
                if (wparam == VK_RETURN) {
                    SubmitLoginModal();
                    return 0;
                }
                if (wparam == VK_TAB) {
                    AdvanceModalFocus(shift);
                    return 0;
                }
                if (ctrl && wparam == 'V') {
                    PasteClipboardIntoModalField();
                    return 0;
                }
                if ((ctrl && wparam == VK_OEM_COMMA) || wparam == VK_F2) {
                    show_advanced_settings_ = !show_advanced_settings_;
                    needs_render_ = true;
                    return 0;
                }
                if (wparam == VK_BACK) {
                    std::string* buf = ActiveModalFieldBuffer();
                    if (buf && !buf->empty()) {
                        if (ctrl) {
                            SecureWipeString(buf);
                        } else {
                            // Erase trailing UTF-8 codepoint cleanly.
                            while (!buf->empty() && (static_cast<uint8_t>(buf->back()) & 0xC0u) == 0x80u) {
                                buf->back() = '\0';
                                buf->pop_back();
                            }
                            if (!buf->empty()) {
                                buf->back() = '\0';
                                buf->pop_back();
                            }
                        }
                        needs_render_ = true;
                    }
                    return 0;
                }
                return 0;
            }

            if (!show_modal_ && hud_settings_open_ && wparam == VK_ESCAPE) {
                hud_settings_open_ = false;
                hud_last_active_ms_ = NowMs();
                needs_render_ = true;
                return 0;
            }

            if (session_) {
                const bool win_down = ((GetKeyState(VK_LWIN) & 0x8000) != 0) ||
                                      ((GetKeyState(VK_RWIN) & 0x8000) != 0);
                const bool is_repeat = (lparam & (1LL << 30)) != 0;
                const uint32_t scancode = (static_cast<uint32_t>(lparam) >> 16) & 0xFFu;
                const bool extended = (lparam & (1LL << 24)) != 0;
                const uint16_t scan_id = static_cast<uint16_t>((scancode & 0xFFu) | (extended ? 0x0100u : 0u));

                const RemoteTextContext helper_snap = helper_client_.GetSnapshot();
                const bool secure = helper_snap.connected && helper_snap.secure;

                // Level 5: active generic plugin UI surface shortcuts (disabled under secure input).
                if (!is_repeat && !secure) {
                    PluginStateStore::ShortcutMatch sm{};
                    if (plugin_state_.MatchSurfaceShortcut(
                            static_cast<uint32_t>(wparam), ctrl, alt, shift, win_down, secure, &sm)) {
                        magic_overlay_.OnBarrier(NowMs());
                        session_->FlushPendingKeys();
                        consumed_plugin_scans_.insert(scan_id);
                        if (sm.is_dismiss) {
                            std::vector<std::pair<std::string, std::string>> dismissed;
                            (void)plugin_state_.DismissActionBars(&dismissed);
                            for (const auto& d : dismissed) {
                                helper_client_.SendPluginEvent(d.first, "dismiss", d.second, "");
                            }
                        } else {
                            helper_client_.SendPluginEvent(sm.plugin_id, "action", sm.surface_id, sm.action_id);
                        }
                        needs_render_ = true;
                        return 0;
                    }
                }

                // Level 6: 0ms InputProfile key rules (disabled under secure input).
                const EffectiveInputProfile profile =
                    plugin_state_.ResolveInputProfile(helper_snap.connected ? helper_snap.scroll_context : 0u, secure);
                if (!secure) {
                    if (const auto* kr = profile.MatchKeyRule(
                            static_cast<uint32_t>(wparam), ctrl, alt, shift, win_down)) {
                        magic_overlay_.OnBarrier(NowMs());
                        session_->FlushPendingKeys();
                        if (kr->kind == PluginKeyRuleKind::TriggerAction) {
                            if (!is_repeat) {
                                helper_client_.SendPluginEvent(kr->plugin_id, "hotkey", "", kr->action_id);
                            }
                            consumed_plugin_scans_.insert(scan_id);
                            return 0;
                        }
                        if (kr->kind == PluginKeyRuleKind::RemapKeysym) {
                            if (!is_repeat) {
                                std::vector<uint32_t> held;
                                EmitPluginKeysymSequence(
                                    kr->to_keysym, kr->to_ctrl, kr->to_alt, kr->to_shift, kr->to_super, &held);
                                active_plugin_remaps_[scan_id] = std::move(held);
                            }
                            return 0;
                        }
                    }
                }

                renderer_.NotifyUserInteraction();
                if (!magic_overlay_.active() &&
                    (wparam == VK_PRIOR || wparam == VK_NEXT || wparam == VK_UP || wparam == VK_DOWN ||
                     wparam == VK_HOME || wparam == VK_END || wparam == VK_SPACE)) {
                    renderer_.NotifyScrollInput(NowMs());
                }
                // A second Tab while Command is held cycles the app chooser.
                // Do not treat the chooser image as a new foreground window.
                if (options_.predictive_switch && key_mapper_.IsRemoteAppSwitch(wparam)) {
                    if (!app_chooser_open_ && !is_repeat && !magic_overlay_.active() &&
                        session_->GetState() == SessionState::Connected) {
                        const auto now = NowMs();
                        const auto gen = session_->GetFrameGeneration();
                        renderer_.ObserveApp(helper_client_.GetSnapshot(1800), active_display_crop_, now, gen);
                        renderer_.BeginAppSwitch(shift ? SwitchIntent::ReverseTab : SwitchIntent::CommandTab,
                                                 now, gen);
                    }
                    app_chooser_open_ = true;
                }
                if (key_mapper_.IsRemotePasteShortcut(wparam)) {
                    const bool just_synced = SyncLocalClipboardToRemote(false);
                    if (just_synced && helper_client_.IsConnected()) {
                        session_->EnqueueSyncDelay(40u);
                    }
                }
                MagicTextOverlayEngine* magic_ptr = &magic_overlay_;
                if (profile.ShouldSuppressMagicTyping()) {
                    if (magic_overlay_.active()) {
                        magic_overlay_.OnBarrier(NowMs());
                        session_->FlushPendingKeys();
                        needs_render_ = true;
                    }
                    magic_ptr = nullptr;
                }
                if (key_mapper_.HandleKeyDownWithMagic(session_.get(),
                                                       magic_ptr,
                                                       renderer_.last_fb_bgra(),
                                                       renderer_.remote_fb_width(),
                                                       renderer_.remote_fb_height(),
                                                       renderer_.last_fb_stride(),
                                                       wparam,
                                                       lparam,
                                                       NowMs(),
                                                       [this]() { return helper_client_.SendToggleLanguage(); })) {
                    needs_render_ = true;
                }
            }
            return 0;
        }

        case WM_KEYUP:
        case WM_SYSKEYUP: {
            if (!show_modal_ && session_) {
                const uint32_t scancode = (static_cast<uint32_t>(lparam) >> 16) & 0xFFu;
                const bool extended = (lparam & (1LL << 24)) != 0;
                const uint16_t scan_id = static_cast<uint16_t>((scancode & 0xFFu) | (extended ? 0x0100u : 0u));
                if (consumed_plugin_scans_.erase(scan_id) > 0) {
                    return 0;
                }
                auto remap_it = active_plugin_remaps_.find(scan_id);
                if (remap_it != active_plugin_remaps_.end()) {
                    for (auto rit = remap_it->second.rbegin(); rit != remap_it->second.rend(); ++rit) {
                        session_->SendKeyEvent(*rit, false);
                    }
                    active_plugin_remaps_.erase(remap_it);
                    return 0;
                }
                if (app_chooser_open_ && key_mapper_.IsCommandKey(wparam)) {
                    app_chooser_open_ = false;
                    renderer_.CommitAppSwitch(NowMs(), session_->GetFrameGeneration());
                }
                key_mapper_.HandleKeyUp(session_.get(),
                                        wparam,
                                        lparam,
                                        NowMs(),
                                        &magic_overlay_,
                                        [this]() { return helper_client_.SendToggleLanguage(); });
            }
            return 0;
        }

        case WM_SYSCHAR:
            // Prevent Windows Alt+Space / Alt+key system menu popup or MessageBeep ding.
            return 0;

        case WM_SYSCOMMAND:
            if ((wparam & 0xFFF0) == SC_KEYMENU) {
                return 0;
            }
            break;

        case WM_CHAR: {
            if (show_modal_) {
                const wchar_t ch = static_cast<wchar_t>(wparam);
                if (ch >= 0x20 && ch != 0x7F) {
                    std::string* buf = ActiveModalFieldBuffer();
                    if (buf && buf->size() < 256) {
                        std::wstring ws(1, ch);
                        std::string u8 = WideToUtf8String(ws);
                        buf->append(u8);
                        SecureWipeString(&u8);
                        needs_render_ = true;
                    }
                }
                return 0;
            }
            return 0;
        }

        case WM_DESTROY: {
            if (clipboard_listener_registered_) {
                RemoveClipboardFormatListener(hwnd_);
                clipboard_listener_registered_ = false;
            }
            ClearRemoteClipboardOnExit();
            StopSession();
            PostQuitMessage(0);
            return 0;
        }

        default:
            break;
    }

    return DefWindowProcW(hwnd_, msg, wparam, lparam);
}

void ViewerApp::UpdateAnimationsAndTimers(uint64_t now_ms) {
    if (last_anim_tick_ms_ == 0) {
        last_anim_tick_ms_ = now_ms;
    }
    const float dt = std::clamp(static_cast<float>(now_ms - last_anim_tick_ms_) * 0.001f, 0.0f, 0.1f);
    last_anim_tick_ms_ = now_ms;

    // Sync real OS pointer position if moved externally (e.g. SendInput / SetCursorPos in automation)
    if (hwnd_ && !show_modal_) {
        POINT os_pt = {};
        if (GetCursorPos(&os_pt) && ScreenToClient(hwnd_, &os_pt)) {
            if (os_pt.x >= 0 && os_pt.y >= 0 &&
                os_pt.x < static_cast<LONG>(renderer_.width()) &&
                os_pt.y < static_cast<LONG>(renderer_.height())) {
                const float nx = static_cast<float>(os_pt.x);
                const float ny = static_cast<float>(os_pt.y);
                if (std::fabs(nx - mouse_x_) >= 0.5f || std::fabs(ny - mouse_y_) >= 0.5f) {
                    mouse_x_ = nx;
                    mouse_y_ = ny;
                    mouse_in_window_ = true;
                    if (ny <= 6.0f * dpi_scale_) {
                        hud_wanted_ = true;
                        hud_pointer_entered_ = true;
                        hud_last_active_ms_ = now_ms;
                        hud_peek_duration_ms_ = 1200;
                    }
                    needs_render_ = true;
                }
            }
        }
    }

    // Retry deferred Mac -> Windows clipboard write if OpenClipboard was momentarily locked.
    if (pending_clipboard_retries_ > 0 && now_ms >= next_clipboard_retry_ms_) {
        ApplyPendingServerClipboard();
    }
    // Retry deferred Windows -> Mac clipboard read if OpenClipboard was momentarily locked.
    if (pending_local_clipboard_retries_ > 0 && now_ms >= next_local_clipboard_retry_ms_) {
        const int remaining = pending_local_clipboard_retries_ - 1;
        const bool force = pending_local_clipboard_force_;
        SyncLocalClipboardToRemote(force);
        if (pending_local_clipboard_retries_ > 0) {
            pending_local_clipboard_retries_ = remaining;
            next_local_clipboard_retry_ms_ = (remaining > 0) ? (now_ms + 50u) : 0u;
            if (remaining == 0) {
                pending_local_clipboard_force_ = false;
            }
        }
    }

    // Check if new RFB frame arrived
    if (session_ && session_->GetFrameGeneration() != last_rendered_frame_gen_) {
        needs_render_ = true;
    }

    // Sync server RichCursor (I-beam classifier) and optional Mac Accessibility helper state
    if (!show_modal_ && session_) {
        const uint64_t cgen = session_->GetCursorGeneration();
        if (cgen != last_observed_cursor_gen_) {
            last_observed_cursor_gen_ = cgen;
            magic_overlay_.OnCursorUpdated(session_->GetCursorState());
        }

        const RemoteTextContext helper_snap = helper_client_.GetSnapshot();
        if (helper_snap.connected && helper_snap.learning && (options_.predictive_scroll || options_.predictive_switch)
            && GetFocus() == hwnd_ && !IsIconic(hwnd_) && session_->GetState() == SessionState::Connected) {
            if (!last_learning_lease_ || now_ms - last_learning_lease_ >= 2500) {
                if (helper_client_.SendLearningLease(true)) last_learning_lease_ = now_ms;
            }
        } else {
            if (last_learning_lease_) helper_client_.SendLearningLease(false);
            last_learning_lease_ = 0;
        }
        if (renderer_.SetScrollContext(helper_snap)) {
            needs_render_ = true;
        }
        SyncRemoteDisplays(helper_snap, renderer_.remote_fb_width(), renderer_.remote_fb_height());
        if (helper_snap.connected) {
            SyncDesiredDisplayToHelper(now_ms, helper_snap.connection_epoch, false);
        }
        if (options_.predictive_switch) {
            const auto helper_now = TextHelperClient::SteadyNowMs();
            if (GetFocus() == hwnd_ && !IsIconic(hwnd_) && session_->GetState() == SessionState::Connected &&
                helper_snap.connected && helper_now <= helper_snap.updated_steady_ms + 1800) {
                if (renderer_.ObserveApp(helper_snap, active_display_crop_, now_ms,
                                         session_->GetFrameGeneration())) needs_render_ = true;
                if (helper_snap.visible_prior && !renderer_.IsScrollAnimating()) {
                    const auto request = renderer_.PrefetchVisibleApp(now_ms);
                    if (request.w && request.h) session_->RequestVisibleRefresh(request);
                }
            } else {
                if (renderer_.WaitingForSwitch()) needs_render_ = true;
                renderer_.ResetAppSwitch();
            }
        }
        magic_overlay_.UpdateHelperContext(
            helper_snap, renderer_.remote_fb_width(), renderer_.remote_fb_height(), now_ms);
        if (helper_snap.connected != last_helper_connected_) {
            last_helper_connected_ = helper_snap.connected;
            if (last_helper_connected_) {
                SyncLocalClipboardToRemote(true);
            }
            if (hud_reveal_ > 0.01f) {
                needs_render_ = true;
            }
        }

        const SessionStats st = session_->GetStats();
        if (magic_overlay_.Tick(now_ms,
                                session_->GetPendingKeyCount(),
                                session_->GetKeyQueueIdleMs(),
                                st.rtt_ms,
                                session_->GetFrameGeneration())) {
            needs_render_ = true;
        }
    }

    // Auto-hide Floating Pill HUD (~1.2s after pointer leaves HUD; paused while settings popover is open)
    if (!show_modal_ && hud_wanted_ && !dragging_slider_ && !dragging_scroll_slider_ && !hud_settings_open_) {
        const bool hovering_hud = (mouse_y_ <= 8.0f * dpi_scale_) ||
                                  hit_regions_.hud_pill.contains(mouse_x_, mouse_y_);
        if (hovering_hud) {
            hud_pointer_entered_ = true;
            hud_last_active_ms_ = now_ms;
        } else if (!hud_pinned_by_hotkey_ || hud_pointer_entered_) {
            if (now_ms >= hud_last_active_ms_ + hud_peek_duration_ms_) {
                hud_wanted_ = false;
                hud_pinned_by_hotkey_ = false;
                hud_pointer_entered_ = false;
                needs_render_ = true;
            }
        }
    }

    const float target_reveal = (!show_modal_ && hud_wanted_) ? 1.0f : 0.0f;
    if (std::fabs(hud_reveal_ - target_reveal) > 0.004f) {
        const float step = dt / 0.17f;
        if (hud_reveal_ < target_reveal) {
            hud_reveal_ = std::min(target_reveal, hud_reveal_ + step);
        } else {
            hud_reveal_ = std::max(target_reveal, hud_reveal_ - step);
        }
        needs_render_ = true;
    }

    if (!show_modal_ && renderer_.AdvanceScrollAnimation(now_ms)) {
        needs_render_ = true;
    }
    if (!show_modal_) {
        if (plugin_state_.Tick(now_ms)) {
            needs_render_ = true;
        }
        if (plugin_state_.HasActiveAnimations(now_ms) && now_ms - last_plugin_anim_tick_ms_ >= 33u) {
            last_plugin_anim_tick_ms_ = now_ms;
            needs_render_ = true;
        }
    }
    if (!show_modal_ && options_.prefs.frame_gen_mode != FrameGenMode::Off &&
        (renderer_.IsFrameGenAnimating(options_.prefs.frame_gen_mode, now_ms) ||
         renderer_.IsPeriodicLoopLocked(now_ms))) {
        needs_render_ = true;
    }

    // Refresh HUD diagnostics every 250ms while settings popover is open, 1000ms for slim status dot,
    // or blink modal/magic caret every 500ms.
    const uint64_t refresh_period =
        (show_modal_ || magic_overlay_.active())
            ? 500u
            : ((hud_reveal_ > 0.01f) ? (hud_settings_open_ ? 250u : 1000u) : 0u);
    if (refresh_period > 0 && now_ms - last_stats_refresh_ms_ >= refresh_period) {
        last_stats_refresh_ms_ = now_ms;
        needs_render_ = true;
    }
}

void ViewerApp::RenderNow() {
    if (!hwnd_) return;

    const uint64_t now_ms = NowMs();
    renderer_.SyncFramebuffer(
        session_.get(), now_ms, &magic_overlay_, options_.prefs.frame_gen_mode, active_display_crop_);
    const auto measured = renderer_.TakeWheelFeedback();
    if (measured.app && last_learning_lease_ && GetFocus() == hwnd_) {
        const auto ctx = helper_client_.GetSnapshot(1800);
        if (ctx.connected && ctx.learning && ctx.scroll_context == measured.app && !ctx.secure)
            helper_client_.SendWheelFeedback(measured.app, measured.source, measured.units, measured.dy, measured.latency);
    }
    if (session_) {
        last_rendered_frame_gen_ = session_->GetFrameGeneration();
    }

    RenderUiState ui;
    ui.dpi_scale = dpi_scale_;
    ui.fullscreen = options_.prefs.fullscreen;
    ui.swap_ctrl_cmd = options_.prefs.swap_ctrl_cmd;
    ui.cursor_scale = options_.prefs.cursor_scale;
    ui.scroll_speed = options_.prefs.scroll_speed;
    ui.frame_gen_mode = options_.prefs.frame_gen_mode;
    ui.now_ms = now_ms;
    ui.mouse_x = mouse_x_;
    ui.mouse_y = mouse_y_;
    ui.mouse_in_window = mouse_in_window_;

    if (session_) {
        ui.stats = session_->GetStats();
        ui.session_state = ui.stats.state;
    } else {
        ui.session_state = SessionState::Disconnected;
        ui.stats.quality_mode = options_.prefs.quality_mode;
    }

    ui.show_modal = show_modal_;
    ui.auth_kind = modal_auth_kind_;
    ui.waiting_for_auth_input = waiting_for_auth_input_;
    ui.show_advanced_settings = show_advanced_settings_;
    ui.focused_field = focused_field_;
    ui.caret_visible = ((now_ms / 500u) % 2u) == 0u;
    ui.username_text = modal_username_;
    ui.password_char_count = modal_password_.size();
    ui.target_host_text = modal_host_text_;
    ui.socks5_text = modal_socks5_text_;
    ui.status_or_error_text = banner_text_;
    ui.is_error_banner = banner_is_error_;
    ui.hud_reveal = hud_reveal_;
    ui.hud_settings_open = hud_settings_open_;
    ui.dragging_cursor_slider = dragging_slider_;
    ui.dragging_scroll_slider = dragging_scroll_slider_;
    ui.magic_typing_enabled = options_.prefs.magic_typing;
    ui.magic_helper_connected = magic_overlay_.helper_connected();
    ui.magic_helper_ax_trusted = magic_overlay_.helper_ax_trusted();
    ui.magic_overlay = magic_overlay_.BuildRenderState(now_ms);
    const AudioClientStatus audio_st = audio_client_.GetStatus();
    ui.audio_connected = audio_st.connected;
    ui.audio_driver_mic_ready = audio_st.driver_mic_ready;
    ui.audio_driver_speaker_ready = audio_st.driver_speaker_ready;
    ui.speaker_enabled = options_.audio_enabled && options_.prefs.speaker_enabled;
    ui.mic_enabled = options_.audio_enabled && options_.prefs.mic_enabled;
    ui.mic_capturing = wasapi_audio_.IsMicCapturing();
    ui.display_crop = active_display_crop_;
    {
        const RemoteTextContext helper_snap = helper_client_.GetSnapshot();
        ui.plugin_surfaces = plugin_state_.SnapshotSurfaces();
        ui.plugin_secure_suppressed = helper_snap.connected && helper_snap.secure;
    }

    renderer_.RenderFrame(ui, &hit_regions_);
    if (ui.magic_overlay.active) {
        magic_overlay_.ReportRenderedAdvance(renderer_.last_magic_advance_fb());
    }
    needs_render_ = false;
    last_present_ms_ = NowMs();
}

int ViewerApp::Run(HINSTANCE hinstance) {
    if (!CreateMainWindow(hinstance)) {
        MessageBoxW(nullptr,
                    L"Direct3D 11 / Direct2D 초기화에 실패했습니다.",
                    L"Mac Mirror Viewer",
                    MB_ICONERROR | MB_OK);
        return 1;
    }

    // Persist initial non-sensitive UI preferences if explicitly passed via CLI.
    if (options_.cursor_scale_set || options_.scroll_speed_set || options_.quality_set ||
        options_.frame_gen_set || options_.fullscreen_set || options_.swap_ctrl_cmd_set ||
        options_.magic_typing_set || options_.speaker_set || options_.mic_set) {
        PersistUiPrefs();
    }

    // Render initial dark backdrop + connecting card immediately before network handshake begins!
    RenderNow();

    // Immediately initiate connection on startup when --host was provided;
    // otherwise keep the Login Modal open with Target Host focused.
    if (!active_config_.host.empty()) {
        StartSession();
    }

    MSG msg = {};
    bool running = true;
    while (running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running) break;

        const uint64_t now_ms = NowMs();
        UpdateAnimationsAndTimers(now_ms);
        // Numeric telemetry independent of Present, including when minimized.
        static const bool trace_memory = _wgetenv(L"MAC_MIRROR_TRACE") != nullptr;
        static uint64_t next_sample_ms = 0;
        if (trace_memory && now_ms >= next_sample_ms) {
            next_sample_ms = now_ms + 250;
            PROCESS_MEMORY_COUNTERS_EX pm{};
            if (GetProcessMemoryInfo(GetCurrentProcess(),
                    reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm))) {
                constexpr double mib = 1024.0 * 1024.0;
                mirror_perf::record("memory", last_rendered_frame_gen_, pm.PrivateUsage / mib,
                    pm.WorkingSetSize / mib, pm.PeakPagefileUsage / mib, IsIconic(hwnd_),
                    GetForegroundWindow() == hwnd_);
            }
        }

        // Keep receiving into the latest framebuffer, but avoid queuing GPU
        // uploads while the minimized swap chain cannot present. WM_SIZE
        // requests a redraw with the newest frame when the window returns.
        if (IsIconic(hwnd_)) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
            continue;
        }
        if (needs_render_) {
            // On software WARP adapter, cap redraws to ~60Hz (16ms) so RFB decode gets full CPU headroom.
            if (renderer_.is_warp_driver() && now_ms - last_present_ms_ < 15u) {
                const DWORD rem = static_cast<DWORD>(15u - (now_ms - last_present_ms_));
                MsgWaitForMultipleObjects(0, nullptr, FALSE, rem, QS_ALLINPUT);
                continue;
            }
            RenderNow();
            continue;
        }

        const bool loop_locked =
            !show_modal_ && (options_.prefs.frame_gen_mode != FrameGenMode::Off) &&
            renderer_.IsPeriodicLoopLocked(now_ms);
        const bool fg_animating =
            !show_modal_ &&
            (renderer_.IsFrameGenAnimating(options_.prefs.frame_gen_mode, now_ms) || loop_locked);
        const bool scroll_animating = !show_modal_ && renderer_.IsScrollAnimating();
        const bool animating =
            std::fabs(hud_reveal_ - ((!show_modal_ && hud_wanted_) ? 1.0f : 0.0f)) > 0.004f ||
            scroll_animating || fg_animating || (!show_modal_ && magic_overlay_.active());
        const bool plugin_animating = !show_modal_ && plugin_state_.HasActiveAnimations(now_ms);
        DWORD wait_ms = 200;
        if (renderer_.WaitingForSwitch()) {
            wait_ms = 8;
        } else if (animating) {
            wait_ms = (scroll_animating || fg_animating) ? 8 : 14;
        } else if (plugin_animating) {
            wait_ms = 33;
        } else if (pending_clipboard_retries_ > 0 || pending_local_clipboard_retries_ > 0) {
            wait_ms = 50;
        } else if (!show_modal_ && hud_wanted_) {
            wait_ms = 60;
        } else if (show_modal_) {
            wait_ms = 120;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, wait_ms, QS_ALLINPUT);
    }

    StopSession();
    return static_cast<int>(msg.wParam);
}

}  // namespace mac_mirror
#endif
