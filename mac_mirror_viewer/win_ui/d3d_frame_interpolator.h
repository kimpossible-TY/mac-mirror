#pragma once

#include <cstdint>
#include "frame_gen_mode.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d2d1.h>
#include <vector>
#include "rfb_session.h"
#endif

namespace mac_mirror {

// Pure C++17 frame-generation pacer (cross-platform, unit-testable on macOS & Windows).
class FrameGenPacer {
public:
    static constexpr uint64_t kMinIntervalMs = 16u;
    static constexpr uint64_t kMaxIntervalMs = 140u;
    static constexpr uint64_t kDefaultIntervalMs = 45u;
    static constexpr uint64_t kIdleGapThresholdMs = 400u;
    static constexpr double kHighFpsBypassEnterMs = 30.0;
    static constexpr double kHighFpsBypassExitMs = 38.0;
    static constexpr uint32_t kMaxWorkingGridPixels = 640u * 360u;
    static constexpr uint32_t kMaxWorkingGridDim = 800u;

    static void ComputeWorkingGridSize(uint32_t full_w,
                                       uint32_t full_h,
                                       uint32_t* out_work_w,
                                       uint32_t* out_work_h) noexcept;
    static bool ComputeDirtyGridScissor(uint32_t full_w,
                                        uint32_t full_h,
                                        uint32_t grid_w,
                                        uint32_t grid_h,
                                        uint32_t dirty_x,
                                        uint32_t dirty_y,
                                        uint32_t dirty_w,
                                        uint32_t dirty_h,
                                        uint32_t halo_px,
                                        uint32_t* out_left,
                                        uint32_t* out_top,
                                        uint32_t* out_right,
                                        uint32_t* out_bottom) noexcept;
    static bool ShouldSkipFrameGenForDirtyRegion(uint32_t fb_w,
                                                 uint32_t fb_h,
                                                 uint32_t dirty_w,
                                                 uint32_t dirty_h) noexcept;
    static bool ShouldReuseCachedSynthesis(bool cached_valid,
                                           float alpha,
                                           float cached_alpha,
                                           FrameGenMode mode,
                                           FrameGenMode cached_mode) noexcept;

    void Reset() noexcept;
    void OnNewFrame(uint64_t now_ms) noexcept;
    bool SampleAlpha(uint64_t now_ms, FrameGenMode mode, float* out_alpha) const noexcept;
    bool IsAnimating(uint64_t now_ms, FrameGenMode mode) const noexcept;
    double interval_ms() const noexcept { return interval_ms_; }
    bool high_fps_bypass() const noexcept { return high_fps_bypass_; }

private:
    uint64_t last_frame_ms_ = 0;
    double interval_ms_ = static_cast<double>(kDefaultIntervalMs);
    uint32_t frame_count_ = 0;
    bool high_fps_bypass_ = false;
};

#ifdef _WIN32
class D3DFrameInterpolator {
public:
    D3DFrameInterpolator() = default;
    ~D3DFrameInterpolator();
    D3DFrameInterpolator(const D3DFrameInterpolator&) = delete;
    D3DFrameInterpolator& operator=(const D3DFrameInterpolator&) = delete;

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, bool is_warp = false);
    void Shutdown();
    void ReleaseRenderTargetInterop();

    bool PushFramePair(ID2D1RenderTarget* d2d_rt,
                       const uint8_t* curr_bgra,
                       uint32_t width,
                       uint32_t height,
                       uint32_t stride_bytes,
                       const std::vector<Rect>& dirty_rects,
                       const Rect& dirty_bounds,
                       uint64_t now_ms,
                       const Rect& active_crop = Rect{},
                       ID3D11Texture2D* staged_frame = nullptr);

    // Must be called BEFORE `d2d_rt->BeginDraw()`.
    // Synthesizes intermediate frame on GPU for `OpticalFlow` or `Neural` when `SampleAlpha` is active,
    // returning zero-copy shared `ID2D1Bitmap*` (or `nullptr` when settled/Off so caller draws native crisp bitmap).
    ID2D1Bitmap* SynthesizeBeforeD2D(ID2D1RenderTarget* d2d_rt,
                                     FrameGenMode mode,
                                     uint64_t now_ms);

    bool IsAnimating(FrameGenMode mode, uint64_t now_ms) const noexcept {
        return available_ && has_frame_pair_ && pacer_.IsAnimating(now_ms, mode);
    }
    bool is_available() const noexcept { return available_; }
    bool has_gpu_frame() const noexcept { return has_gpu_frame_; }
    bool MatchesCrop(uint32_t cx, uint32_t cy, uint32_t cw, uint32_t ch) const noexcept {
        return has_gpu_frame_ && crop_x_ == cx && crop_y_ == cy && tex_width_ == cw && tex_height_ == ch;
    }
    void ResetPacer() noexcept {
        pacer_.Reset();
        has_gpu_frame_ = false;
        has_frame_pair_ = false;
        pyr_prev_valid_ = false;
        pyr_curr_valid_ = false;
        flow_ready_ = false;
        neural_ready_ = false;
        cached_out_valid_ = false;
        dirty_local_x_ = 0;
        dirty_local_y_ = 0;
        dirty_local_w_ = 0;
        dirty_local_h_ = 0;
    }

private:
    struct RenderTarget2D {
        ID3D11Texture2D* tex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
    };

    bool CompilePipelineShaders();
    bool CreatePipelineStatesAndWeights();
    bool EnsureFrameResources(uint32_t width, uint32_t height);
    void ReleaseFrameResources();
    bool EnsureSharedBitmap(ID2D1RenderTarget* d2d_rt);
    void UpdatePassParams(float alpha,
                          bool use_rgb_residual,
                          uint32_t src_w,
                          uint32_t src_h,
                          uint32_t dst_w,
                          uint32_t dst_h);

    bool available_ = false;
    bool is_warp_ = false;
    bool has_gpu_frame_ = false;
    bool has_frame_pair_ = false;
    bool pyr_prev_valid_ = false;
    bool pyr_curr_valid_ = false;
    bool flow_ready_ = false;
    bool neural_ready_ = false;
    bool cached_out_valid_ = false;
    float cached_out_alpha_ = -1.0f;
    FrameGenMode cached_out_mode_ = FrameGenMode::Off;
    FrameGenPacer pacer_;

    uint32_t crop_x_ = 0;
    uint32_t crop_y_ = 0;
    uint32_t dirty_local_x_ = 0;
    uint32_t dirty_local_y_ = 0;
    uint32_t dirty_local_w_ = 0;
    uint32_t dirty_local_h_ = 0;

    uint32_t tex_width_ = 0;
    uint32_t tex_height_ = 0;
    uint32_t half_width_ = 0;
    uint32_t half_height_ = 0;
    uint32_t qtr_width_ = 0;
    uint32_t qtr_height_ = 0;
    uint32_t eig_width_ = 0;
    uint32_t eig_height_ = 0;

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    ID3D11Query* gpu_done_query_ = nullptr;
    bool gpu_query_in_flight_ = false;

    // SM4.0 shaders (`vs_4_0` + `ps_4_0`)
    ID3D11VertexShader* vs_fullscreen_ = nullptr;
    ID3D11PixelShader* ps_downsample_half_ = nullptr;
    ID3D11PixelShader* ps_downsample_pyr_ = nullptr;
    ID3D11PixelShader* ps_flow_coarse_eig_ = nullptr;
    ID3D11PixelShader* ps_flow_refine_qtr_ = nullptr;
    ID3D11PixelShader* ps_flow_refine_half_ = nullptr;
    ID3D11PixelShader* ps_neural_conv1_ = nullptr;
    ID3D11PixelShader* ps_neural_conv2_ = nullptr;
    ID3D11PixelShader* ps_neural_conv3_ = nullptr;
    ID3D11PixelShader* ps_warp_ = nullptr;

    ID3D11SamplerState* linear_sampler_ = nullptr;
    ID3D11SamplerState* point_sampler_ = nullptr;
    ID3D11RasterizerState* rasterizer_state_ = nullptr;
    ID3D11BlendState* blend_state_ = nullptr;
    ID3D11DepthStencilState* depth_state_ = nullptr;

    ID3D11Buffer* params_cb_ = nullptr;
    ID3D11Buffer* cb_conv1_ = nullptr;
    ID3D11Buffer* cb_conv2_ = nullptr;
    ID3D11Buffer* cb_conv3_ = nullptr;

    // Full-resolution input & synthesized output textures (`B8G8R8A8_UNORM`)
    ID3D11Texture2D* prev_tex_ = nullptr;
    ID3D11ShaderResourceView* prev_srv_ = nullptr;
    ID3D11Texture2D* curr_tex_ = nullptr;
    ID3D11ShaderResourceView* curr_srv_ = nullptr;

    RenderTarget2D out_rt_;

    // 3-Level feature pyramid (`R16G16B16A16_FLOAT`: luma, dx, dy, grad_mag)
    RenderTarget2D pyr_prev_half_;
    RenderTarget2D pyr_curr_half_;
    RenderTarget2D pyr_prev_qtr_;
    RenderTarget2D pyr_curr_qtr_;
    RenderTarget2D pyr_prev_eig_;
    RenderTarget2D pyr_curr_eig_;

    // 3-Level coarse-to-fine optical flow (`R16G16B16A16_FLOAT`)
    RenderTarget2D flow_eig_;
    RenderTarget2D flow_qtr_;
    RenderTarget2D flow_half_coarse_;

    // 1/2-Resolution 3-layer residual CNN buffers (`R16G16B16A16_FLOAT`)
    RenderTarget2D hidden1_[4];
    RenderTarget2D hidden2_[4];
    RenderTarget2D flow_half_refined_;
    RenderTarget2D rgb_residual_;

    // Zero-copy IDXGISurface <-> Direct2D shared bitmap interop
    ID2D1Bitmap* out_d2d_bitmap_ = nullptr;
    ID2D1RenderTarget* bound_d2d_rt_ = nullptr;
};
#endif

}  // namespace mac_mirror
