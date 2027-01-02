#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cli_options.h"
#include "d3d_renderer.h"
#include "keymap_win32.h"
#include "magic_text_overlay.h"
#include "rfb_session.h"
#include "scroll_smoother.h"
#include "wasapi_audio.h"
#include "../core_client/audio_client.h"
#include "../core_client/plugin_protocol.h"
#include "../core_client/text_helper_client.h"

namespace mac_mirror {

class ViewerApp {
public:
    explicit ViewerApp(AppOptions options);
    ~ViewerApp();

    ViewerApp(const ViewerApp&) = delete;
    ViewerApp& operator=(const ViewerApp&) = delete;

    int Run(HINSTANCE hinstance);

private:
    static constexpr UINT kWmAppFrameReady       = WM_APP + 1;
    static constexpr UINT kWmAppSyncSession      = WM_APP + 2;
    static constexpr UINT kWmAppAuthPrompt       = WM_APP + 3;
    static constexpr UINT kWmAppServerClipboard  = WM_APP + 4;
    static constexpr UINT kWmAppPluginMessage    = WM_APP + 5;

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    LRESULT HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);

    bool CreateMainWindow(HINSTANCE hinstance);
    void ApplyWindowMode(bool fullscreen, bool initial_show);
    void ToggleFullscreen();
    void AdjustCursorScale(float delta);
    void SetCursorScaleFromSliderX(float client_x);
    void AdjustScrollSpeed(float delta);
    void SetScrollSpeedFromSliderX(float client_x);
    void CycleQualityMode();
    void CycleFrameGenMode();
    void SyncRemoteDisplays(const RemoteTextContext& helper_snap, uint32_t fb_w, uint32_t fb_h);
    void RecomputeActiveDisplayCrop(uint32_t fb_w, uint32_t fb_h);
    void SyncDesiredDisplayToHelper(uint64_t now_ms, uint64_t helper_epoch, bool force);
    void ToggleMagicTyping();
    void ToggleSwapCtrlCmd();
    void ToggleSpeaker();
    void ToggleMic();
    void PersistUiPrefs();

    bool SyncLocalClipboardToRemote(bool force);
    void ApplyPendingServerClipboard();
    bool TryWriteWindowsClipboardText(const std::wstring& wide_text);
    void ClearRemoteClipboardOnExit();

    void StartSession();
    void StopSession();
    void CancelPendingAuth();
    AuthCredentials OnWorkerAuthRequired(const AuthRequest& request);

    void SubmitLoginModal();
    void AdvanceModalFocus(bool reverse);
    std::string* ActiveModalFieldBuffer();
    void PasteClipboardIntoModalField();

    bool MapClientToRemote(float client_x, float client_y, uint16_t* out_x, uint16_t* out_y) const;
    bool IsPointOverHud(float x, float y) const noexcept;
    bool HitTestPluginUi(float x, float y, PluginHitTarget* out) const;
    void DrainPluginMessages();
    void ReleaseAllPluginInputs();
    void EmitPluginKeysymSequence(uint32_t keysym,
                                  bool ctrl,
                                  bool alt,
                                  bool shift,
                                  bool super,
                                  std::vector<uint32_t>* hold_out);
    void HandleRemoteMouseMove(float x, float y);
    void HandleRemoteMouseButton(float x, float y, uint8_t button_bit, bool down);
    void HandleRemoteMouseWheel(float x, float y, int delta, bool horizontal);

    void UpdateAnimationsAndTimers(uint64_t now_ms);
    void RenderNow();

    static uint64_t NowMs() noexcept;
    float QueryWindowDpiScale(HWND hwnd) const noexcept;

    AppOptions options_;
    ConnectionConfig active_config_;

    HWND hwnd_ = nullptr;
    float dpi_scale_ = 1.0f;
    RECT saved_windowed_rect_ = {};
    bool has_saved_windowed_rect_ = false;

    D3DRenderer renderer_;
    UiHitRegions hit_regions_ = {};
    Win32KeyMapper key_mapper_;

    std::unique_ptr<RfbSession> session_;
    std::atomic<bool> frame_msg_queued_{false};
    uint64_t last_rendered_frame_gen_ = 0;
    uint64_t last_observed_cursor_gen_ = 0;

    // Seamless in-place Magic Text Overlay + optional Mac Accessibility helper client
    TextHelperClient helper_client_;
    MagicTextOverlayEngine magic_overlay_;
    bool last_helper_connected_ = false;
    uint64_t last_learning_lease_ = 0;

    // Generic pv:1 plugin UI & 0ms InputProfile state
    std::mutex plugin_msg_mutex_;
    std::vector<PluginMessage> pending_plugin_msgs_;
    PluginStateStore plugin_state_;
    std::unordered_set<uint16_t> consumed_plugin_scans_;
    std::unordered_map<uint16_t, std::vector<uint32_t>> active_plugin_remaps_;
    std::unordered_map<int, std::vector<uint32_t>> held_pointer_keysyms_;
    int plugin_wheel_accum_v_ = 0;
    int plugin_wheel_accum_h_ = 0;
    uint64_t plugin_wheel_last_ms_ = 0;
    uint64_t last_plugin_anim_tick_ms_ = 0;

    // Bidirectional audio client (port 5902) + Windows WASAPI capture/render engine
    AudioClient audio_client_;
    WasapiAudioEngine wasapi_audio_;

    // Main-display crop state (populated by mac-mirror-helper when Mac has multiple displays)
    RemoteTextContext last_display_ctx_{};
    Rect active_display_crop_{};
    uint32_t last_crop_fb_w_ = 0;
    uint32_t last_crop_fb_h_ = 0;

    // Virtual display matching state (viewer -> mac-mirror-helper)
    uint32_t last_sent_display_w_ = 0;
    uint32_t last_sent_display_h_ = 0;
    int last_sent_display_scale_ = 0;
    uint64_t last_sent_display_epoch_ = 0;
    uint64_t last_window_resize_ms_ = 0;

    // Cross-thread session status / error synchronization
    std::mutex event_mutex_;
    SessionState latest_session_state_ = SessionState::Connecting;
    std::string latest_status_text_ = "Mac 화면 공유 서버에 연결 중...";
    bool latest_is_error_ = false;
    bool latest_is_auth_failure_ = false;
    bool session_event_dirty_ = true;

    // Worker <-> UI auth handoff
    std::mutex auth_mutex_;
    std::condition_variable auth_cv_;
    bool auth_waiting_ = false;
    bool auth_submitted_ = false;
    bool auth_cancelled_ = false;
    AuthRequest pending_auth_req_;
    AuthCredentials auth_response_;

    bool has_oneshot_creds_ = false;
    AuthCredentials oneshot_creds_;
    bool auto_env_attempted_ = false;

    // Login Modal UI state (username & password wiped on submit/destroy!)
    bool show_modal_ = true;
    AuthKind modal_auth_kind_ = AuthKind::AppleDiffieHellman;
    bool waiting_for_auth_input_ = false;
    bool show_advanced_settings_ = false;
    ModalField focused_field_ = ModalField::Username;
    std::string modal_username_;
    std::string modal_password_;
    std::string modal_host_text_;
    std::string modal_socks5_text_;
    std::string banner_text_;
    bool banner_is_error_ = false;

    // Auto-hide Floating Pill HUD state
    bool hud_wanted_ = false;
    bool hud_pinned_by_hotkey_ = false;
    bool hud_pointer_entered_ = false;
    bool hud_settings_open_ = false;
    float hud_reveal_ = 0.0f;
    uint64_t hud_last_active_ms_ = 0;
    uint64_t hud_peek_duration_ms_ = 1200;
    bool dragging_slider_ = false;
    bool dragging_scroll_slider_ = false;

    // Pointer & wheel tracking
    float mouse_x_ = 0.0f;
    float mouse_y_ = 0.0f;
    bool mouse_in_window_ = true;
    bool mouse_initialized_ = false;
    uint8_t remote_button_mask_ = 0;
    bool app_chooser_open_ = false;
    ScrollWheelAccumulator wheel_accum_v_;
    ScrollWheelAccumulator wheel_accum_h_;

    // Render loop pacing
    bool needs_render_ = true;
    uint64_t last_anim_tick_ms_ = 0;
    uint64_t last_stats_refresh_ms_ = 0;
    uint64_t last_present_ms_ = 0;

    // Bidirectional Windows <-> Mac clipboard synchronization
    bool clipboard_listener_registered_ = false;
    std::mutex clipboard_mutex_;
    std::string pending_server_clipboard_;
    bool has_pending_server_clipboard_ = false;
    int pending_clipboard_retries_ = 0;
    uint64_t next_clipboard_retry_ms_ = 0;
    int pending_local_clipboard_retries_ = 0;
    uint64_t next_local_clipboard_retry_ms_ = 0;
    bool pending_local_clipboard_force_ = false;
    std::string last_synced_clipboard_utf8_;
    DWORD last_observed_clipboard_seq_ = 0;
    DWORD last_written_clipboard_seq_ = 0;
    bool has_written_remote_clipboard_ = false;
    DWORD modal_pasted_clipboard_seq_ = 0;
    bool has_modal_pasted_clipboard_ = false;
};

}  // namespace mac_mirror
#endif
