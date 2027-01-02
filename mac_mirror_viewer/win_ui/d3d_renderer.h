#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d2d1.h>
#include <d2d1_1.h>
#include <dwrite.h>

#include <cstdint>
#include <string>
#include <vector>

#include "frame_gen_mode.h"
#include "magic_text_overlay.h"
#include "plugin_overlay_renderer.h"
#include "plugin_protocol.h"
#include "rfb_session.h"
#include "predictive_scroll.h"
#include "scroll_compositor.h"
#include "app_switch_compositor.h"
#if __has_include("d3d_frame_interpolator.h")
#include "d3d_frame_interpolator.h"
#define MAC_MIRROR_HAS_FRAME_INTERPOLATOR 1
#else
#define MAC_MIRROR_HAS_FRAME_INTERPOLATOR 0
#endif
#if __has_include("periodic_anim_learner.h")
#include "periodic_anim_learner.h"
#define MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER 1
#else
#define MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER 0
#endif

namespace mac_mirror {

enum class ModalField : int {
    Username   = 0,
    Password   = 1,
    TargetHost = 2,
    Socks5     = 3,
};

struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    float width() const noexcept { return right - left; }
    float height() const noexcept { return bottom - top; }
    bool empty() const noexcept { return right <= left || bottom <= top; }
    bool contains(float x, float y) const noexcept {
        return !empty() && x >= left && x <= right && y >= top && y <= bottom;
    }
};

struct RenderUiState {
    float dpi_scale = 1.0f;
    bool fullscreen = true;
    bool swap_ctrl_cmd = true;
    float cursor_scale = 1.8f;
    float scroll_speed = 2.0f;
    FrameGenMode frame_gen_mode = FrameGenMode::Off;
    uint64_t now_ms = 0;

    float mouse_x = 0.0f;
    float mouse_y = 0.0f;
    bool mouse_in_window = true;

    SessionState session_state = SessionState::Connecting;
    SessionStats stats;

    // Login / Connection Modal
    bool show_modal = true;
    AuthKind auth_kind = AuthKind::AppleDiffieHellman;
    bool waiting_for_auth_input = false;
    bool show_advanced_settings = false;
    ModalField focused_field = ModalField::Username;
    bool caret_visible = true;

    std::string username_text;
    size_t password_char_count = 0;  // Only count passed to renderer; secret stays out of UI layer
    std::string target_host_text;
    std::string socks5_text;
    std::string status_or_error_text;
    bool is_error_banner = false;

    // Auto-hide Floating Pill HUD (0.0 = hidden, 1.0 = fully visible)
    float hud_reveal = 0.0f;
    bool hud_settings_open = false;
    bool dragging_cursor_slider = false;
    bool dragging_scroll_slider = false;

    // Seamless In-Place Magic Text Overlay
    bool magic_typing_enabled = true;
    bool magic_helper_connected = false;
    bool magic_helper_ax_trusted = false;
    MagicOverlayRenderState magic_overlay;

    // Bidirectional Audio state (Mac speaker -> Windows, Windows mic -> Mac virtual mic)
    bool audio_connected = false;
    bool audio_driver_mic_ready = false;
    bool audio_driver_speaker_ready = false;
    bool speaker_enabled = true;
    bool mic_enabled = true;
    bool mic_capturing = false;

    // Main display crop in remote framebuffer pixel coordinates when Mac has multiple displays.
    // Empty (w == 0 || h == 0) renders the full framebuffer.
    Rect display_crop{};

    // Generic pv:1 plugin UI primitives (card / badge / toast / action_bar).
    std::vector<PluginSurface> plugin_surfaces;
    bool plugin_secure_suppressed = false;
};

struct UiHitRegions {
    RectF remote_viewport;

    RectF modal_card;
    RectF modal_gear_button;
    RectF modal_username_field;
    RectF modal_password_field;
    RectF modal_host_field;
    RectF modal_socks5_field;
    RectF modal_connect_button;
    RectF modal_exit_button;

    RectF hud_pill;
    RectF hud_settings_button;
    RectF hud_settings_popover;
    RectF hud_slider_track;
    RectF hud_slider_hit_box;
    RectF hud_scroll_slider_track;
    RectF hud_scroll_slider_hit_box;
    RectF hud_quality_button;
    RectF hud_speaker_button;
    RectF hud_mic_button;
    RectF hud_framegen_button;
    RectF hud_magic_button;
    RectF hud_keymap_button;
    RectF hud_window_button;
    RectF hud_exit_button;

    std::vector<PluginHitTarget> plugin_hits;
};

class D3DRenderer {
public:
    D3DRenderer() = default;
    ~D3DRenderer();

    D3DRenderer(const D3DRenderer&) = delete;
    D3DRenderer& operator=(const D3DRenderer&) = delete;

    bool Initialize(HWND hwnd, uint32_t width, uint32_t height, float dpi_scale);
    void Shutdown();

    bool Resize(uint32_t width, uint32_t height, float dpi_scale);

    // Uploads any new dirty rectangles from session if GetFrameGeneration() advanced.
    void SyncFramebuffer(RfbSession* session,
                         uint64_t now_ms,
                         MagicTextOverlayEngine* magic_overlay = nullptr,
                         FrameGenMode frame_gen_mode = FrameGenMode::Off,
                         const Rect& active_crop = Rect{});

    const uint8_t* last_fb_bgra() const noexcept {
        return prev_fb_bgra_.empty() ? nullptr : prev_fb_bgra_.data();
    }
    uint32_t last_fb_stride() const noexcept { return fb_width_ * 4u; }

    void SetPredictiveSwitch(bool enabled) { app_switch_.SetEnabled(enabled); }
    void ResetAppSwitch() { app_switch_.Reset(); }
    bool CancelAppSwitch() { return app_switch_.Cancel(); }
    bool WaitingForSwitch() const { return app_switch_.waiting(); }
    Rect PrefetchVisibleApp(uint64_t now) { return app_switch_.Prefetch(now); }
    bool ObserveApp(const RemoteTextContext& ctx, Rect crop, uint64_t now, uint64_t generation) {
        if (!app_switch_.enabled()) return false;
        return app_switch_.Observe(FocusedWindow(ctx, fb_width_, fb_height_, crop), now, generation);
    }
    void BeginAppSwitch(SwitchIntent kind, uint64_t now, uint64_t generation, uint32_t x=0, uint32_t y=0) {
        if (!app_switch_.enabled() || !frame_bitmap_ || generation != uploaded_frame_gen_ ||
            (kind == SwitchIntent::OutsideClick && app_switch_.current().contains(x,y))) return;
        app_switch_.Begin(kind, now, generation, [this](Rect r) {
            return CopyAppWindow(d2d_rt_, frame_bitmap_, r);
        });
    }
    void CommitAppSwitch(uint64_t now, uint64_t generation) { app_switch_.Commit(now,generation); }

    // Rigid 2D scroll translation smoothing hooks (priority over optical-flow/CNN during text scrolls).
    void SetPredictiveScroll(bool enabled) noexcept { scroll_interp_.SetEnabled(enabled); }
    bool SetScrollContext(const RemoteTextContext& c) noexcept {
        bool redraw = scroll_interp_.SetContext(c.connected ? c.scroll_context : 0, c.connected && c.secure,
                                 c.step_gain_milli, c.pixel_gain_milli, c.switch_window, c.connection_epoch);
        if (!scroll_interp_.edge().rows) edge_bitmap_.Reset();
        return redraw;
    }
    WheelObservation TakeWheelFeedback() noexcept { return scroll_interp_.TakeFeedback(); }
    bool CancelScrollPrediction() noexcept {
        edge_bitmap_.Reset();
        scroll_interp_.InvalidateDocument();
        return scroll_interp_.CancelPrediction();
    }
    void NotifyVerticalWheel(uint64_t now_ms, int units, WheelSource source,
                             uint32_t x, uint32_t y) noexcept {
        scroll_interp_.NotifyVerticalWheel(now_ms, units, source, x, y,
                                          last_fb_bgra(), fb_width_, fb_height_, last_fb_stride());
        edge_bitmap_ = UploadEdge(d2d_rt_,scroll_interp_.edge());
    }
    void NotifyHorizontalWheel(uint64_t now_ms, int steps_horizontal) noexcept {
        scroll_interp_.NotifyHorizontalWheel(now_ms, steps_horizontal);
    }
    void NotifyScrollInput(uint64_t now_ms) noexcept {
        scroll_interp_.NotifyScrollInput(now_ms);
    }
    bool AdvanceScrollAnimation(uint64_t now_ms) noexcept {
        return scroll_interp_.Advance(now_ms);
    }
    bool IsScrollAnimating() const noexcept {
        return scroll_interp_.IsAnimating();
    }
    void ResetScrollAnimation() noexcept {
        scroll_interp_.Reset();
    }

    bool IsFrameGenAnimating(FrameGenMode mode, uint64_t now_ms) const noexcept {
#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
        return !app_switch_.blocks_interpolation() && !scroll_interp_.BlocksFrameGen() && frame_interp_.IsAnimating(mode, now_ms);
#else
        (void)mode;
        (void)now_ms;
        return false;
#endif
    }

    void NotifyUserInteraction() noexcept {
#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
        anim_learner_.NotifyUserInteraction();
#endif
    }

    bool IsPeriodicLoopLocked(uint64_t now_ms) const noexcept {
#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
        return !app_switch_.blocks_interpolation() && !scroll_interp_.BlocksFrameGen() && anim_learner_.IsLocked(now_ms);
#else
        (void)now_ms;
        return false;
#endif
    }

    // Renders background, remote Mac texture, Login Modal / Floating Pill HUD, and vector macOS cursor.
    // Returns true if Present succeeded without occlusion.
    bool RenderFrame(const RenderUiState& state, UiHitRegions* out_regions);
    float last_magic_advance_fb() const noexcept { return last_magic_advance_fb_; }

    uint32_t width() const noexcept { return width_; }
    uint32_t height() const noexcept { return height_; }
    uint32_t remote_fb_width() const noexcept { return fb_width_; }
    uint32_t remote_fb_height() const noexcept { return fb_height_; }
    bool is_warp_driver() const noexcept { return is_warp_; }

    static RectF ComputeAspectViewport(uint32_t client_w,
                                       uint32_t client_h,
                                       uint32_t fb_w,
                                       uint32_t fb_h) noexcept;

private:
    bool CreateSwapChainResources();
    void ReleaseSwapChainResources();
    bool CreateUploadSurface(uint32_t width, uint32_t height);
    void ReleaseUploadSurface();
    ID3D11Texture2D* StageFullFrame(const FramebufferLock& fb);
    ID3D11Texture2D* upload_stage_[2]{};
    ID3D11Texture2D* display_texture_ = nullptr;
    unsigned upload_slot_ = 0;
    bool EnsureTextFormats(float dpi_scale);
    bool BuildCursorGeometry();

    void DrawLoginModal(const RenderUiState& state, UiHitRegions* regions);
    void DrawGearIcon(float cx, float cy, float radius, const D2D1_COLOR_F& color, float stroke_w);
    void DrawInputField(const RectF& box,
                        const std::wstring& label,
                        const std::wstring& value_or_placeholder,
                        bool is_placeholder,
                        bool focused,
                        bool show_caret,
                        float dpi_scale);
    void DrawFloatingHud(const RenderUiState& state, UiHitRegions* regions);
    void DrawPluginOverlays(const RenderUiState& state,
                            UiHitRegions* regions,
                            float crop_x,
                            float crop_y,
                            float crop_w,
                            float crop_h);
    void DrawMagicTextOverlay(const RenderUiState& state,
                              const RectF& remote_viewport,
                              float crop_x,
                              float crop_y,
                              float crop_w,
                              float crop_h);
    bool EnsureMagicTextFormat(float font_px, bool monospace);
    void DrawMacVectorCursor(float x, float y, float scale);

    void DrawTextLine(const std::wstring& text,
                      IDWriteTextFormat* fmt,
                      const RectF& rect,
                      const D2D1_COLOR_F& color,
                      DWRITE_TEXT_ALIGNMENT h_align = DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT v_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    HWND hwnd_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool is_warp_ = false;

    ID3D11Device* d3d_device_ = nullptr;
    ID3D11DeviceContext* d3d_context_ = nullptr;
    IDXGISwapChain* swap_chain_ = nullptr;

    ID2D1Factory* d2d_factory_ = nullptr;
    ID2D1RenderTarget* d2d_rt_ = nullptr;
    ID2D1DeviceContext* d2d_ctx_ = nullptr;
    ID2D1SolidColorBrush* brush_ = nullptr;
    ID2D1StrokeStyle* round_stroke_ = nullptr;
    ID2D1PathGeometry* mac_arrow_geom_ = nullptr;

    ID2D1Bitmap* frame_bitmap_ = nullptr;
    ID2D1Bitmap* prev_frame_bitmap_ = nullptr;
    bool has_prev_frame_bitmap_ = false;
    uint32_t fb_width_ = 0;
    uint32_t fb_height_ = 0;
    uint64_t uploaded_frame_gen_ = 0;
    std::vector<uint8_t> prev_fb_bgra_;
    ScrollController scroll_interp_;
    EdgeBitmap edge_bitmap_;
    GpuAppSwitch app_switch_;
#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
    D3DFrameInterpolator frame_interp_;
#endif
#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
    PeriodicAnimLearner anim_learner_;
    ID2D1Bitmap* loop_roi_bitmap_ = nullptr;
    uint32_t loop_bmp_w_ = 0;
    uint32_t loop_bmp_h_ = 0;
    std::vector<uint8_t> loop_roi_scratch_;
#endif

    IDWriteFactory* dwrite_factory_ = nullptr;
    float text_dpi_scale_ = 0.0f;
    IDWriteTextFormat* fmt_title_ = nullptr;
    IDWriteTextFormat* fmt_subtitle_ = nullptr;
    IDWriteTextFormat* fmt_label_ = nullptr;
    IDWriteTextFormat* fmt_input_ = nullptr;
    IDWriteTextFormat* fmt_button_ = nullptr;
    IDWriteTextFormat* fmt_hud_ = nullptr;
    IDWriteTextFormat* fmt_hud_bold_ = nullptr;
    IDWriteTextFormat* fmt_small_ = nullptr;

    IDWriteTextFormat* fmt_magic_ = nullptr;
    float magic_fmt_px_ = 0.0f;
    bool magic_fmt_mono_ = false;
    ID2D1Bitmap* magic_tail_bitmap_ = nullptr;
    uint64_t magic_tail_bmp_id_ = 0;
    uint32_t magic_tail_bmp_w_ = 0;
    uint32_t magic_tail_bmp_h_ = 0;
    float last_magic_advance_fb_ = 0.0f;
};

}  // namespace mac_mirror
#endif
