#include "mirror_perf.h"
#include "d3d_renderer.h"

#ifdef _WIN32

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "cli_options.h"
#include "scroll_compositor.h"
#if __has_include("periodic_anim_learner.h")
#include "periodic_anim_learner.h"
#endif

namespace mac_mirror {

namespace {

template <typename T>
void SafeRelease(T*& ptr) noexcept {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

D2D1_COLOR_F RgbaHex(uint32_t rgb, float alpha = 1.0f) noexcept {
    const float r = static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(rgb & 0xFFu) / 255.0f;
    return D2D1::ColorF(r, g, b, alpha);
}

D2D1_RECT_F ToD2DRect(const RectF& r) noexcept {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

}  // namespace

D3DRenderer::~D3DRenderer() {
    Shutdown();
}

RectF D3DRenderer::ComputeAspectViewport(uint32_t client_w,
                                         uint32_t client_h,
                                         uint32_t fb_w,
                                         uint32_t fb_h) noexcept {
    const float cw = static_cast<float>(std::max(1u, client_w));
    const float ch = static_cast<float>(std::max(1u, client_h));
    // Default to Mac's native 16:10 aspect ratio before first ServerInit arrives.
    const float target_aspect = (fb_w > 0 && fb_h > 0)
                                    ? (static_cast<float>(fb_w) / static_cast<float>(fb_h))
                                    : (16.0f / 10.0f);
    const float win_aspect = cw / ch;

    float vp_w = cw;
    float vp_h = ch;
    if (win_aspect > target_aspect) {
        vp_h = ch;
        vp_w = vp_h * target_aspect;
    } else {
        vp_w = cw;
        vp_h = vp_w / target_aspect;
    }

    const float left = std::round((cw - vp_w) * 0.5f);
    const float top  = std::round((ch - vp_h) * 0.5f);
    return RectF{left, top, left + std::round(vp_w), top + std::round(vp_h)};
}

bool D3DRenderer::Initialize(HWND hwnd, uint32_t width, uint32_t height, float dpi_scale) {
    Shutdown();
    hwnd_ = hwnd;
    width_ = std::max(1u, width);
    height_ = std::max(1u, height);

    HRESULT hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr, reinterpret_cast<void**>(&d2d_factory_));
    if (FAILED(hr) || !d2d_factory_) {
        return false;
    }

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&dwrite_factory_));
    if (FAILED(hr) || !dwrite_factory_) {
        return false;
    }

    D2D1_STROKE_STYLE_PROPERTIES stroke_props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND,
        2.0f,
        D2D1_DASH_STYLE_SOLID,
        0.0f);
    hr = d2d_factory_->CreateStrokeStyle(stroke_props, nullptr, 0, &round_stroke_);
    if (FAILED(hr)) {
        return false;
    }

    if (!BuildCursorGeometry()) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = width_;
    sd.BufferDesc.Height = height_;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd_;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;  // Borderless fullscreen uses WS_POPUP + Windowed=TRUE for zero-flicker DWM & CopyFromScreen
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL created_level = D3D_FEATURE_LEVEL_11_0;
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    hr = D3D11CreateDeviceAndSwapChain(nullptr,
                                       D3D_DRIVER_TYPE_HARDWARE,
                                       nullptr,
                                       flags,
                                       levels,
                                       static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
                                       D3D11_SDK_VERSION,
                                       &sd,
                                       &swap_chain_,
                                       &d3d_device_,
                                       &created_level,
                                       &d3d_context_);
    if (FAILED(hr)) {
        // Fallback to WARP software rasterizer on headless / cloud VMs without hardware 3D adapter.
        hr = D3D11CreateDeviceAndSwapChain(nullptr,
                                           D3D_DRIVER_TYPE_WARP,
                                           nullptr,
                                           flags,
                                           levels,
                                           static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
                                           D3D11_SDK_VERSION,
                                           &sd,
                                           &swap_chain_,
                                           &d3d_device_,
                                           &created_level,
                                           &d3d_context_);
        if (FAILED(hr)) {
            return false;
        }
        is_warp_ = true;
    } else {
        IDXGIDevice* dxgi_dev = nullptr;
        if (SUCCEEDED(d3d_device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) &&
            dxgi_dev) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
                DXGI_ADAPTER_DESC desc = {};
                if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    // Microsoft Basic Render Driver (VendorId 0x1414, DeviceId 0x008C)
                    if (desc.VendorId == 0x1414 && desc.DeviceId == 0x008C) {
                        is_warp_ = true;
                    }
                }
                adapter->Release();
            }
            dxgi_dev->Release();
        }
    }

    // Prevent DXGI from intercepting Alt+Enter exclusive fullscreen transitions and cap frame queue latency to 1
    // so slow FrameGen frames never build up a 3-frame cursor tracking backlog.
    IDXGIDevice* dxgi_device = nullptr;
    if (SUCCEEDED(d3d_device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_device))) &&
        dxgi_device) {
        IDXGIDevice1* dxgi_dev1 = nullptr;
        if (SUCCEEDED(dxgi_device->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgi_dev1))) &&
            dxgi_dev1) {
            dxgi_dev1->SetMaximumFrameLatency(1u);
            dxgi_dev1->Release();
        }
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && adapter) {
            IDXGIFactory* dxgi_factory = nullptr;
            if (SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&dxgi_factory))) &&
                dxgi_factory) {
                dxgi_factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
                dxgi_factory->Release();
            }
            adapter->Release();
        }
        dxgi_device->Release();
    }

    if (!CreateSwapChainResources()) {
        return false;
    }
#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
    (void)frame_interp_.Initialize(d3d_device_, d3d_context_, is_warp_);
#endif
    if (!EnsureTextFormats(dpi_scale)) {
        return false;
    }
    return true;
}

void D3DRenderer::Shutdown() {
    ReleaseSwapChainResources();
#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
    frame_interp_.Shutdown();
#endif
#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
    SafeRelease(loop_roi_bitmap_);
    loop_bmp_w_ = 0;
    loop_bmp_h_ = 0;
    anim_learner_.Reset();
    loop_roi_scratch_.clear();
#endif

    SafeRelease(fmt_title_);
    SafeRelease(fmt_subtitle_);
    SafeRelease(fmt_label_);
    SafeRelease(fmt_input_);
    SafeRelease(fmt_button_);
    SafeRelease(fmt_hud_);
    SafeRelease(fmt_hud_bold_);
    SafeRelease(fmt_small_);
    SafeRelease(fmt_magic_);
    magic_fmt_px_ = 0.0f;
    text_dpi_scale_ = 0.0f;

    SafeRelease(mac_arrow_geom_);
    SafeRelease(round_stroke_);
    SafeRelease(dwrite_factory_);
    SafeRelease(d2d_factory_);

    SafeRelease(swap_chain_);
    SafeRelease(d3d_context_);
    SafeRelease(d3d_device_);
}

bool D3DRenderer::CreateSwapChainResources() {
    if (!swap_chain_ || !d2d_factory_) return false;

    IDXGISurface* dxgi_surface = nullptr;
    HRESULT hr = swap_chain_->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(&dxgi_surface));
    if (FAILED(hr) || !dxgi_surface) {
        return false;
    }

    // Use explicit 96 DPI on D2D render target so coordinates match 1:1 physical client pixels.
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    hr = d2d_factory_->CreateDxgiSurfaceRenderTarget(dxgi_surface, &props, &d2d_rt_);
    dxgi_surface->Release();
    if (FAILED(hr) || !d2d_rt_) {
        return false;
    }

    d2d_rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    d2d_rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);

    // Optional Direct2D 1.1 DeviceContext for multi-sample / anisotropic Retina texture scaling.
    d2d_rt_->QueryInterface(__uuidof(ID2D1DeviceContext), reinterpret_cast<void**>(&d2d_ctx_));

    hr = d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &brush_);
    if (FAILED(hr) || !brush_) {
        return false;
    }

    // Force remote texture re-upload onto new D2D render target on next frame.
    uploaded_frame_gen_ = 0;
    return true;
}

void D3DRenderer::ReleaseUploadSurface() {
    for (auto& slot : upload_stage_) SafeRelease(slot);
    SafeRelease(display_texture_);
    upload_slot_ = 0;
}

bool D3DRenderer::CreateUploadSurface(uint32_t width, uint32_t height) {
    if (width != 1920 || height != 1080) return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    for (auto& slot : upload_stage_) {
        if (FAILED(d3d_device_->CreateTexture2D(&desc, nullptr, &slot))) return false;
    }
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = 0;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(d3d_device_->CreateTexture2D(&desc, nullptr, &display_texture_))) return false;
    IDXGISurface* surface = nullptr;
    if (FAILED(display_texture_->QueryInterface(IID_PPV_ARGS(&surface)))) return false;
    const auto props = D2D1::BitmapProperties(
        D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    HRESULT hr = d2d_rt_->CreateSharedBitmap(__uuidof(IDXGISurface), surface, &props, &frame_bitmap_);
    surface->Release();
    return SUCCEEDED(hr) && frame_bitmap_;
}

ID3D11Texture2D* D3DRenderer::StageFullFrame(const FramebufferLock& fb) {
    if (!display_texture_) return nullptr;
    // WRITE (not DISCARD) waits for both GPU consumers before reusing a slot.
    // At 1080p two slots bound the CPU upload buffers to about 16 MiB.
    auto* stage = upload_stage_[upload_slot_];
    D3D11_MAPPED_SUBRESOURCE dst{};
    const auto start = mirror_perf::Clock::now();
    if (FAILED(d3d_context_->Map(stage, 0, D3D11_MAP_WRITE, 0, &dst))) return nullptr;
    const double wait = mirror_perf::ms(start);
    for (uint32_t y = 0; y < fb.height; ++y) {
        std::memcpy(static_cast<uint8_t*>(dst.pData) + y * dst.RowPitch,
                    fb.pixels_bgra + y * fb.stride_bytes, fb.width * 4u);
    }
    d3d_context_->Unmap(stage, 0);
    mirror_perf::record("stage", fb.generation, wait, upload_slot_);
    upload_slot_ ^= 1u;
    return stage;
}

void D3DRenderer::ReleaseSwapChainResources() {
    app_switch_.Reset();
#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
    frame_interp_.ReleaseRenderTargetInterop();
#endif
#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
    SafeRelease(loop_roi_bitmap_);
    loop_bmp_w_ = 0;
    loop_bmp_h_ = 0;
#endif
    SafeRelease(magic_tail_bitmap_);
    magic_tail_bmp_id_ = 0;
    magic_tail_bmp_w_ = 0;
    magic_tail_bmp_h_ = 0;
    SafeRelease(prev_frame_bitmap_);
    edge_bitmap_.Reset();
    has_prev_frame_bitmap_ = false;
    SafeRelease(frame_bitmap_);
    ReleaseUploadSurface();
    SafeRelease(brush_);
    SafeRelease(d2d_ctx_);
    SafeRelease(d2d_rt_);
    uploaded_frame_gen_ = 0;
}

bool D3DRenderer::Resize(uint32_t width, uint32_t height, float dpi_scale) {
    if (!swap_chain_) return false;
    const uint32_t new_w = std::max(1u, width);
    const uint32_t new_h = std::max(1u, height);

    EnsureTextFormats(dpi_scale);
    if (new_w == width_ && new_h == height_ && d2d_rt_) {
        return true;
    }

    ReleaseSwapChainResources();
    if (d3d_context_) {
        d3d_context_->ClearState();
        d3d_context_->Flush();
    }

    HRESULT hr = swap_chain_->ResizeBuffers(0, new_w, new_h, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        return false;
    }

    width_ = new_w;
    height_ = new_h;
    return CreateSwapChainResources();
}

bool D3DRenderer::EnsureTextFormats(float dpi_scale) {
    if (!dwrite_factory_) return false;
    const float s = std::clamp(dpi_scale, 0.75f, 4.0f);
    if (std::fabs(s - text_dpi_scale_) < 0.01f && fmt_title_) {
        return true;
    }

    SafeRelease(fmt_title_);
    SafeRelease(fmt_subtitle_);
    SafeRelease(fmt_label_);
    SafeRelease(fmt_input_);
    SafeRelease(fmt_button_);
    SafeRelease(fmt_hud_);
    SafeRelease(fmt_hud_bold_);
    SafeRelease(fmt_small_);

    auto make_fmt = [&](float px, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** out) -> bool {
        HRESULT hr = dwrite_factory_->CreateTextFormat(L"Segoe UI",
                                                       nullptr,
                                                       weight,
                                                       DWRITE_FONT_STYLE_NORMAL,
                                                       DWRITE_FONT_STRETCH_NORMAL,
                                                       px * s,
                                                       L"ko-KR",
                                                       out);
        if (FAILED(hr) || !*out) return false;
        (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    if (!make_fmt(20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmt_title_)) return false;
    if (!make_fmt(12.5f, DWRITE_FONT_WEIGHT_REGULAR, &fmt_subtitle_)) return false;
    if (!make_fmt(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmt_label_)) return false;
    if (!make_fmt(14.0f, DWRITE_FONT_WEIGHT_REGULAR, &fmt_input_)) return false;
    if (!make_fmt(14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmt_button_)) return false;
    if (!make_fmt(12.5f, DWRITE_FONT_WEIGHT_MEDIUM, &fmt_hud_)) return false;
    if (!make_fmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmt_hud_bold_)) return false;
    if (!make_fmt(11.0f, DWRITE_FONT_WEIGHT_REGULAR, &fmt_small_)) return false;

    text_dpi_scale_ = s;
    return true;
}

bool D3DRenderer::BuildCursorGeometry() {
    if (!d2d_factory_) return false;
    SafeRelease(mac_arrow_geom_);

    HRESULT hr = d2d_factory_->CreatePathGeometry(&mac_arrow_geom_);
    if (FAILED(hr) || !mac_arrow_geom_) return false;

    ID2D1GeometrySink* sink = nullptr;
    hr = mac_arrow_geom_->Open(&sink);
    if (FAILED(hr) || !sink) return false;

    // Authentic macOS pointer silhouette with tip hotspot at (0, 0), base height ~19.5px at 1.0x.
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(D2D1::Point2F(0.0f, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
    const D2D1_POINT_2F pts[] = {
        D2D1::Point2F(0.0f, 17.2f),
        D2D1::Point2F(4.3f, 13.1f),
        D2D1::Point2F(7.2f, 19.6f),
        D2D1::Point2F(9.6f, 18.5f),
        D2D1::Point2F(6.7f, 12.1f),
        D2D1::Point2F(12.4f, 12.1f),
    };
    sink->AddLines(pts, static_cast<UINT32>(sizeof(pts) / sizeof(pts[0])));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    hr = sink->Close();
    sink->Release();
    return SUCCEEDED(hr);
}

void D3DRenderer::SyncFramebuffer(RfbSession* session,
                                  uint64_t now_ms,
                                  MagicTextOverlayEngine* magic_overlay,
                                  FrameGenMode frame_gen_mode,
                                  const Rect& active_crop) {
    if (!session || !d2d_rt_) return;

    auto resolve_crop = [&](uint32_t w, uint32_t h, uint32_t* cx, uint32_t* cy, uint32_t* cw, uint32_t* ch) {
        *cx = 0;
        *cy = 0;
        *cw = w;
        *ch = h;
        if (w > 0 && h > 0 &&
            active_crop.w > 0 && active_crop.h > 0 &&
            active_crop.x < w && active_crop.y < h) {
            const uint32_t rw = std::min<uint32_t>(active_crop.w, w - active_crop.x);
            const uint32_t rh = std::min<uint32_t>(active_crop.h, h - active_crop.y);
            if (rw > 0 && rh > 0) {
                *cx = active_crop.x;
                *cy = active_crop.y;
                *cw = rw;
                *ch = rh;
            }
        }
    };

#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
    if (frame_gen_mode == FrameGenMode::Off) {
        if (frame_interp_.has_gpu_frame()) {
            frame_interp_.ResetPacer();
        }
    } else if (frame_bitmap_ && !prev_fb_bgra_.empty() && fb_width_ > 0 && fb_height_ > 0) {
        uint32_t cx = 0, cy = 0, cw = fb_width_, ch = fb_height_;
        resolve_crop(fb_width_, fb_height_, &cx, &cy, &cw, &ch);
        if (!frame_interp_.MatchesCrop(cx, cy, cw, ch)) {
            frame_interp_.PushFramePair(d2d_rt_,
                                        prev_fb_bgra_.data(),
                                        fb_width_,
                                        fb_height_,
                                        fb_width_ * 4u,
                                        {},
                                        Rect{},
                                        now_ms,
                                        active_crop);
        }
    }
#endif

    const uint64_t latest_gen = session->GetFrameGeneration();
    if (latest_gen == 0 || (latest_gen == uploaded_frame_gen_ && frame_bitmap_ != nullptr)) {
        return;
    }

    std::vector<Rect> dirty_rects;
    bool resized = false;
    const auto sync_start=mirror_perf::Clock::now();
    FramebufferLock fb = session->LockFramebuffer(&dirty_rects, &resized);
    if (!fb.pixels_bgra || fb.width == 0 || fb.height == 0 || fb.stride_bytes < fb.width * 4u) {
        return;
    }

    const size_t expected_bytes = static_cast<size_t>(fb.height) * fb.stride_bytes;
    const bool need_recreate = (!frame_bitmap_ || resized || fb.width != fb_width_ || fb.height != fb_height_);
    if (need_recreate) {
        SafeRelease(magic_tail_bitmap_);
        magic_tail_bmp_id_ = 0;
        magic_tail_bmp_w_ = 0;
        magic_tail_bmp_h_ = 0;
        SafeRelease(prev_frame_bitmap_);
        has_prev_frame_bitmap_ = false;
        SafeRelease(frame_bitmap_);
        ReleaseUploadSurface();
        scroll_interp_.Reset();
        app_switch_.Reset();
#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
        frame_interp_.ResetPacer();
#endif
#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
        anim_learner_.Reset();
        SafeRelease(loop_roi_bitmap_);
        loop_bmp_w_ = 0;
        loop_bmp_h_ = 0;
#endif
        D2D1_BITMAP_PROPERTIES bmp_props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        auto* initial = CreateUploadSurface(fb.width, fb.height) ? StageFullFrame(fb) : nullptr;
        if (initial) {
            d3d_context_->CopyResource(display_texture_, initial);
        } else {
            SafeRelease(frame_bitmap_);
            ReleaseUploadSurface();
            d2d_rt_->CreateBitmap(D2D1::SizeU(fb.width, fb.height), fb.pixels_bgra,
                                  fb.stride_bytes, &bmp_props, &frame_bitmap_);
        }
        if (frame_bitmap_) {
            (void)d2d_rt_->CreateBitmap(
                D2D1::SizeU(fb.width, fb.height), fb.pixels_bgra, fb.stride_bytes, &bmp_props, &prev_frame_bitmap_);
            has_prev_frame_bitmap_ = false;
            fb_width_ = fb.width;
            fb_height_ = fb.height;
            uploaded_frame_gen_ = fb.generation;
    mirror_perf::record("upload",uploaded_frame_gen_,mirror_perf::ms(sync_start));
            prev_fb_bgra_.assign(fb.pixels_bgra, fb.pixels_bgra + expected_bytes);
#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
            if (frame_gen_mode != FrameGenMode::Off) {
                const Rect full_bounds{
                    0u,
                    0u,
                    static_cast<uint16_t>(std::min<uint32_t>(fb.width, UINT16_MAX)),
                    static_cast<uint16_t>(std::min<uint32_t>(fb.height, UINT16_MAX)),
                };
                frame_interp_.PushFramePair(d2d_rt_,
                                            fb.pixels_bgra,
                                            fb.width,
                                            fb.height,
                                            fb.stride_bytes,
                                            {},
                                            full_bounds,
                                            now_ms,
                                            active_crop, initial);
            }
#endif
        }
        return;
    }

    const bool full = dirty_rects.empty() ||
        (dirty_rects.size() == 1 && !dirty_rects[0].x && !dirty_rects[0].y &&
         dirty_rects[0].w == fb.width && dirty_rects[0].h == fb.height);
    auto* staged = full ? StageFullFrame(fb) : nullptr;
    app_switch_.OnPixels(fb.generation);
    // Compute dirty bounding box before uploading so wheel-scroll translation detection
    // can compare prev_fb_bgra_ against the new framebuffer strictly within the changed area.
    ScrollRegion dirty_bounds{};
    if (dirty_rects.empty()) {
        dirty_bounds = ScrollRegion{0, 0, fb.width, fb.height};
    } else {
        uint32_t min_x = fb.width;
        uint32_t min_y = fb.height;
        uint32_t max_x = 0;
        uint32_t max_y = 0;
        for (const Rect& r : dirty_rects) {
            if (r.w == 0 || r.h == 0 || r.x >= fb.width || r.y >= fb.height) continue;
            const uint32_t right = std::min<uint32_t>(fb.width, static_cast<uint32_t>(r.x) + r.w);
            const uint32_t bottom = std::min<uint32_t>(fb.height, static_cast<uint32_t>(r.y) + r.h);
            if (right <= r.x || bottom <= r.y) continue;
            min_x = std::min<uint32_t>(min_x, r.x);
            min_y = std::min<uint32_t>(min_y, r.y);
            max_x = std::max<uint32_t>(max_x, right);
            max_y = std::max<uint32_t>(max_y, bottom);
        }
        if (max_x > min_x && max_y > min_y) {
            dirty_bounds = ScrollRegion{min_x, min_y, max_x - min_x, max_y - min_y};
        }
    }

    if (prev_fb_bgra_.size() == expected_bytes && dirty_bounds.w > 0 && dirty_bounds.h > 0) {
        scroll_interp_.OnFrameUpdated(
            now_ms, prev_fb_bgra_.data(), fb.pixels_bgra, fb.width, fb.height, fb.stride_bytes, dirty_bounds);
        if (magic_overlay) {
            magic_overlay->ObserveFrameDiff(prev_fb_bgra_.data(),
                                            fb.pixels_bgra,
                                            fb.width,
                                            fb.height,
                                            fb.stride_bytes,
                                            now_ms,
                                            fb.generation,
                                            dirty_bounds.x,
                                            dirty_bounds.y,
                                            dirty_bounds.w,
                                            dirty_bounds.h);
        }
    }

#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
    if (frame_gen_mode != FrameGenMode::Off) {
        const Rect interp_dirty_bounds{
            static_cast<uint16_t>(std::min<uint32_t>(dirty_bounds.x, UINT16_MAX)),
            static_cast<uint16_t>(std::min<uint32_t>(dirty_bounds.y, UINT16_MAX)),
            static_cast<uint16_t>(std::min<uint32_t>(dirty_bounds.w, UINT16_MAX)),
            static_cast<uint16_t>(std::min<uint32_t>(dirty_bounds.h, UINT16_MAX)),
        };
        frame_interp_.PushFramePair(d2d_rt_,
                                    fb.pixels_bgra,
                                    fb.width,
                                    fb.height,
                                    fb.stride_bytes,
                                    dirty_rects,
                                    interp_dirty_bounds,
                                    now_ms,
                                    active_crop, staged);
    }
#endif
#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
    if (dirty_bounds.w > 0 && dirty_bounds.h > 0) {
        anim_learner_.ObserveFrame(
            now_ms,
            fb.pixels_bgra,
            fb.width,
            fb.height,
            fb.stride_bytes,
            AnimRoi{dirty_bounds.x, dirty_bounds.y, dirty_bounds.w, dirty_bounds.h});
    }
#endif

    // Snapshot current GPU frame into prev_frame_bitmap_ before applying new dirty rects,
    // enabling zero-duplication dual-frame edge compositing during rigid 2D scroll glides.
    if (prev_frame_bitmap_ && frame_bitmap_) {
        uint32_t cx = 0, cy = 0, cw = fb.width, ch = fb.height;
        resolve_crop(fb.width, fb.height, &cx, &cy, &cw, &ch);
        if (cw < fb.width || ch < fb.height) {
            const D2D1_POINT_2U dst_pt = D2D1::Point2U(cx, cy);
            const D2D1_RECT_U src_rc = D2D1::RectU(cx, cy, cx + cw, cy + ch);
            if (SUCCEEDED(prev_frame_bitmap_->CopyFromBitmap(&dst_pt, frame_bitmap_, &src_rc))) {
                has_prev_frame_bitmap_ = true;
            }
        } else {
            if (SUCCEEDED(prev_frame_bitmap_->CopyFromBitmap(nullptr, frame_bitmap_, nullptr))) {
                has_prev_frame_bitmap_ = true;
            }
        }
    }

    if (staged) {
        d3d_context_->CopyResource(display_texture_, staged);
        prev_fb_bgra_.assign(fb.pixels_bgra, fb.pixels_bgra + expected_bytes);
    } else if (dirty_rects.empty()) {
        D2D1_RECT_U full_rect = D2D1::RectU(0, 0, fb.width, fb.height);
        frame_bitmap_->CopyFromMemory(&full_rect, fb.pixels_bgra, fb.stride_bytes);
        prev_fb_bgra_.assign(fb.pixels_bgra, fb.pixels_bgra + expected_bytes);
    } else {
        const bool update_prev = (prev_fb_bgra_.size() == expected_bytes);
        for (const Rect& r : dirty_rects) {
            if (r.w == 0 || r.h == 0 || r.x >= fb.width || r.y >= fb.height) continue;
            const uint32_t right = std::min<uint32_t>(fb.width, static_cast<uint32_t>(r.x) + r.w);
            const uint32_t bottom = std::min<uint32_t>(fb.height, static_cast<uint32_t>(r.y) + r.h);
            if (right <= r.x || bottom <= r.y) continue;

            D2D1_RECT_U dst = D2D1::RectU(r.x, r.y, right, bottom);
            const uint8_t* src_ptr =
                fb.pixels_bgra + static_cast<size_t>(r.y) * fb.stride_bytes + static_cast<size_t>(r.x) * 4u;
            frame_bitmap_->CopyFromMemory(&dst, src_ptr, fb.stride_bytes);

            if (update_prev) {
                const size_t row_bytes = static_cast<size_t>(right - r.x) * 4u;
                for (uint32_t row = r.y; row < bottom; ++row) {
                    const size_t off = static_cast<size_t>(row) * fb.stride_bytes + static_cast<size_t>(r.x) * 4u;
                    std::memcpy(prev_fb_bgra_.data() + off, fb.pixels_bgra + off, row_bytes);
                }
            }
        }
        if (!update_prev) {
            prev_fb_bgra_.assign(fb.pixels_bgra, fb.pixels_bgra + expected_bytes);
        }
    }
    for (const auto& update : dirty_rects) {
        if (app_switch_.Refresh(update,now_ms,[this](Rect r) {
            return CopyAppWindow(d2d_rt_,frame_bitmap_,r);
        })) break;
    }
    uploaded_frame_gen_ = fb.generation;
    mirror_perf::record("upload",uploaded_frame_gen_,mirror_perf::ms(sync_start));
}

bool D3DRenderer::RenderFrame(const RenderUiState& state, UiHitRegions* out_regions) {
    const auto render_start=mirror_perf::Clock::now();
    if (!d2d_rt_ || !swap_chain_ || !brush_) return false;
    EnsureTextFormats(state.dpi_scale);

    UiHitRegions regions = {};
    uint32_t crop_x = 0;
    uint32_t crop_y = 0;
    uint32_t crop_w = fb_width_;
    uint32_t crop_h = fb_height_;
    if (fb_width_ > 0 && fb_height_ > 0 &&
        state.display_crop.w > 0 && state.display_crop.h > 0 &&
        state.display_crop.x < fb_width_ && state.display_crop.y < fb_height_) {
        crop_x = state.display_crop.x;
        crop_y = state.display_crop.y;
        crop_w = std::min<uint32_t>(state.display_crop.w, fb_width_ - crop_x);
        crop_h = std::min<uint32_t>(state.display_crop.h, fb_height_ - crop_y);
        if (crop_w == 0 || crop_h == 0) {
            crop_x = 0;
            crop_y = 0;
            crop_w = fb_width_;
            crop_h = fb_height_;
        }
    }
    regions.remote_viewport = ComputeAspectViewport(width_, height_, crop_w, crop_h);

    const ScrollVisualState& sv = scroll_interp_.state();
    const bool rigid_scroll_active =
        !state.show_modal && !app_switch_.blocks_interpolation() && sv.active && sv.region.w > 0 && sv.region.h > 0 &&
        (std::fabs(sv.offset_x) >= ScrollMotionInterpolator::kSettleThresholdPx ||
         std::fabs(sv.offset_y) >= ScrollMotionInterpolator::kSettleThresholdPx);

#if MAC_MIRROR_HAS_FRAME_INTERPOLATOR
    // Rigid 2D scroll translation and active Magic Text Overlay take priority over
    // optical-flow / CNN warping so crisp typography never wobbles or smears.
    const bool bypass_frame_gen = app_switch_.blocks_interpolation() || rigid_scroll_active || scroll_interp_.BlocksFrameGen() ||
                                  (!state.show_modal && state.magic_overlay.active);
    ID2D1Bitmap* interp_bmp =
        (!state.show_modal && !bypass_frame_gen && state.frame_gen_mode != FrameGenMode::Off &&
         frame_interp_.MatchesCrop(crop_x, crop_y, crop_w, crop_h))
            ? frame_interp_.SynthesizeBeforeD2D(d2d_rt_, state.frame_gen_mode, state.now_ms)
            : nullptr;
#else
    ID2D1Bitmap* interp_bmp = nullptr;
#endif

#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
    AnimRoi loop_roi{};
    bool has_loop_roi = false;
    if (!state.show_modal && !app_switch_.blocks_interpolation() && !rigid_scroll_active && !scroll_interp_.BlocksFrameGen() &&
        state.frame_gen_mode != FrameGenMode::Off &&
        frame_bitmap_ && fb_width_ > 0 && fb_height_ > 0 &&
        anim_learner_.SynthesizeAt(state.now_ms, &loop_roi, &loop_roi_scratch_) &&
        loop_roi.w > 0 && loop_roi.h > 0 &&
        loop_roi.x < fb_width_ && loop_roi.y < fb_height_ &&
        loop_roi_scratch_.size() >= static_cast<size_t>(loop_roi.w) * loop_roi.h * 4u) {
        if (!loop_roi_bitmap_ || loop_bmp_w_ != loop_roi.w || loop_bmp_h_ != loop_roi.h) {
            SafeRelease(loop_roi_bitmap_);
            loop_bmp_w_ = 0;
            loop_bmp_h_ = 0;
            D2D1_BITMAP_PROPERTIES roi_props = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                96.0f,
                96.0f);
            HRESULT roi_hr = d2d_rt_->CreateBitmap(
                D2D1::SizeU(loop_roi.w, loop_roi.h), nullptr, 0, &roi_props, &loop_roi_bitmap_);
            if (SUCCEEDED(roi_hr) && loop_roi_bitmap_) {
                loop_bmp_w_ = loop_roi.w;
                loop_bmp_h_ = loop_roi.h;
            }
        }
        if (loop_roi_bitmap_) {
            D2D1_RECT_U copy_rc = D2D1::RectU(0, 0, loop_roi.w, loop_roi.h);
            if (SUCCEEDED(loop_roi_bitmap_->CopyFromMemory(
                    &copy_rc, loop_roi_scratch_.data(), loop_roi.w * 4u))) {
                has_loop_roi = true;
            }
        }
    }
#endif

    d2d_rt_->BeginDraw();
    d2d_rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    // #0B0D12 deep obsidian background
    d2d_rt_->Clear(RgbaHex(0x0B0D12, 1.0f));

    if (frame_bitmap_ && fb_width_ > 0 && fb_height_ > 0 && crop_w > 0 && crop_h > 0) {
        const float crop_xf = static_cast<float>(crop_x);
        const float crop_yf = static_cast<float>(crop_y);
        const float crop_wf = static_cast<float>(crop_w);
        const float crop_hf = static_cast<float>(crop_h);
        const D2D1_RECT_F dst_rect = ToD2DRect(regions.remote_viewport);
        const D2D1_RECT_F src_rect =
            D2D1::RectF(crop_xf, crop_yf, crop_xf + crop_wf, crop_yf + crop_hf);

        auto draw_bmp = [&](ID2D1Bitmap* bmp, const D2D1_RECT_F& dst, const D2D1_RECT_F& src) {
            if (d2d_ctx_) {
                const bool is_downscaling = (regions.remote_viewport.width() < crop_wf);
                const D2D1_INTERPOLATION_MODE interp = is_downscaling
                                                           ? D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR
                                                           : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
                d2d_ctx_->DrawBitmap(bmp, &dst, 1.0f, interp, &src, nullptr);
            } else {
                d2d_rt_->DrawBitmap(
                    bmp, dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
            }
        };

        if (interp_bmp != nullptr) {
            const D2D1_SIZE_F interp_sz = interp_bmp->GetSize();
            const D2D1_RECT_F interp_src = D2D1::RectF(0.0f, 0.0f, interp_sz.width, interp_sz.height);
            draw_bmp(interp_bmp, dst_rect, interp_src);
        } else {
            // 1. Always draw the full crisp framebuffer first (stationary headers, sidebars, chrome).
            draw_bmp(frame_bitmap_, dst_rect, src_rect);

            if (rigid_scroll_active) {
                DrawScrollLayers(d2d_rt_, brush_, frame_bitmap_,
                                 has_prev_frame_bitmap_ ? prev_frame_bitmap_ : nullptr,
                                 sv, dst_rect, src_rect, draw_bmp,
                                 scroll_interp_.edge().rows ? edge_bitmap_.Get() : nullptr);
            }
        }

#if MAC_MIRROR_HAS_PERIODIC_ANIM_LEARNER
        if (has_loop_roi && loop_roi_bitmap_) {
            const uint32_t vis_w = std::min<uint32_t>(loop_roi.w, fb_width_ - loop_roi.x);
            const uint32_t vis_h = std::min<uint32_t>(loop_roi.h, fb_height_ - loop_roi.y);
            const float sx = regions.remote_viewport.width() / crop_wf;
            const float sy = regions.remote_viewport.height() / crop_hf;
            const D2D1_RECT_F roi_dst = D2D1::RectF(
                regions.remote_viewport.left + (static_cast<float>(loop_roi.x) - crop_xf) * sx,
                regions.remote_viewport.top + (static_cast<float>(loop_roi.y) - crop_yf) * sy,
                regions.remote_viewport.left + (static_cast<float>(loop_roi.x + vis_w) - crop_xf) * sx,
                regions.remote_viewport.top + (static_cast<float>(loop_roi.y + vis_h) - crop_yf) * sy);
            const D2D1_RECT_F roi_src = D2D1::RectF(
                0.0f,
                0.0f,
                static_cast<float>(vis_w),
                static_cast<float>(vis_h));
            d2d_rt_->PushAxisAlignedClip(dst_rect, D2D1_ANTIALIAS_MODE_ALIASED);
            draw_bmp(loop_roi_bitmap_, roi_dst, roi_src);
            d2d_rt_->PopAxisAlignedClip();
        }
#endif
        if (!state.show_modal && !state.magic_overlay.active && state.session_state == SessionState::Connected) {
            DrawAppPreview(d2d_rt_,brush_,fmt_small_,app_switch_,dst_rect,src_rect,state.dpi_scale);
        }
    }

    if (!state.show_modal && state.magic_overlay.active && frame_bitmap_ && fb_width_ > 0 && fb_height_ > 0 &&
        crop_w > 0 && crop_h > 0) {
        DrawMagicTextOverlay(state,
                             regions.remote_viewport,
                             static_cast<float>(crop_x),
                             static_cast<float>(crop_y),
                             static_cast<float>(crop_w),
                             static_cast<float>(crop_h));
    }

    if (state.show_modal) {
        // Subtle dim vignette if frame existed behind modal
        if (frame_bitmap_) {
            brush_->SetColor(RgbaHex(0x080A0F, 0.72f));
            d2d_rt_->FillRectangle(
                D2D1::RectF(0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_)), brush_);
        }
        DrawLoginModal(state, &regions);
    }

    if (!state.show_modal && !state.plugin_surfaces.empty()) {
        DrawPluginOverlays(state,
                           &regions,
                           static_cast<float>(crop_x),
                           static_cast<float>(crop_y),
                           static_cast<float>(crop_w),
                           static_cast<float>(crop_h));
    }

    if (!state.show_modal && state.hud_reveal > 0.005f) {
        DrawFloatingHud(state, &regions);
    }

    // Zero-latency vector macOS arrow pointer rendered directly into SwapChain at 60/120Hz!
    if (!state.show_modal && state.mouse_in_window) {
        const float effective_scale = ClampCursorScale(state.cursor_scale) * std::clamp(state.dpi_scale, 0.75f, 4.0f);
        DrawMacVectorCursor(state.mouse_x, state.mouse_y, effective_scale);
    }

    HRESULT hr = d2d_rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        ReleaseSwapChainResources();
        CreateSwapChainResources();
        if (out_regions) *out_regions = regions;
        return false;
    }

    if (out_regions) {
        *out_regions = regions;
    }

    const UINT sync_interval = is_warp_ ? 0u : 1u;
    const double draw_ms=mirror_perf::ms(render_start);
    const auto present_start=mirror_perf::Clock::now();
    HRESULT present_hr = swap_chain_->Present(sync_interval, 0);
    mirror_perf::record("present",uploaded_frame_gen_,draw_ms,mirror_perf::ms(present_start),present_hr);
    const bool presented = present_hr != DXGI_STATUS_OCCLUDED && SUCCEEDED(present_hr) && SUCCEEDED(hr);
    if (presented && !state.show_modal && frame_bitmap_) scroll_interp_.OnPresented();
    return presented;
}

void D3DRenderer::DrawTextLine(const std::wstring& text,
                               IDWriteTextFormat* fmt,
                               const RectF& rect,
                               const D2D1_COLOR_F& color,
                               DWRITE_TEXT_ALIGNMENT h_align,
                               DWRITE_PARAGRAPH_ALIGNMENT v_align) {
    if (!d2d_rt_ || !brush_ || !fmt || text.empty() || rect.empty()) return;
    fmt->SetTextAlignment(h_align);
    fmt->SetParagraphAlignment(v_align);
    brush_->SetColor(color);
    d2d_rt_->DrawText(
        text.c_str(), static_cast<UINT32>(text.size()), fmt, ToD2DRect(rect), brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void D3DRenderer::DrawGearIcon(float cx,
                               float cy,
                               float radius,
                               const D2D1_COLOR_F& color,
                               float stroke_w) {
    if (!d2d_rt_ || !brush_) return;
    brush_->SetColor(color);

    const float body_r = radius * 0.68f;
    const float hole_r = radius * 0.30f;
    constexpr int kTeeth = 8;
    constexpr float kPi = 3.14159265f;

    for (int i = 0; i < kTeeth; ++i) {
        const float a = static_cast<float>(i) * (2.0f * kPi / static_cast<float>(kTeeth));
        const float x0 = cx + std::cos(a) * (body_r - stroke_w * 0.3f);
        const float y0 = cy + std::sin(a) * (body_r - stroke_w * 0.3f);
        const float x1 = cx + std::cos(a) * radius;
        const float y1 = cy + std::sin(a) * radius;
        d2d_rt_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), brush_, stroke_w * 1.35f, round_stroke_);
    }

    d2d_rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), body_r, body_r), brush_, stroke_w);
    d2d_rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), hole_r, hole_r), brush_, stroke_w * 0.85f);
}

void D3DRenderer::DrawInputField(const RectF& box,
                                 const std::wstring& label,
                                 const std::wstring& value_or_placeholder,
                                 bool is_placeholder,
                                 bool focused,
                                 bool show_caret,
                                 float dpi_scale) {
    const float s = std::clamp(dpi_scale, 0.75f, 4.0f);
    RectF label_rect{box.left, box.top - 21.0f * s, box.right, box.top - 3.0f * s};
    DrawTextLine(label, fmt_label_, label_rect, RgbaHex(0xB4BDD0, 1.0f));

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(box), 8.0f * s, 8.0f * s);
    if (focused) {
        D2D1_ROUNDED_RECT glow = D2D1::RoundedRect(
            D2D1::RectF(box.left - 2.0f * s, box.top - 2.0f * s, box.right + 2.0f * s, box.bottom + 2.0f * s),
            10.0f * s,
            10.0f * s);
        brush_->SetColor(RgbaHex(0x4F8CFF, 0.22f));
        d2d_rt_->FillRoundedRectangle(glow, brush_);
    }

    brush_->SetColor(RgbaHex(0x0E1118, 1.0f));
    d2d_rt_->FillRoundedRectangle(rr, brush_);

    brush_->SetColor(focused ? RgbaHex(0x4F8CFF, 1.0f) : RgbaHex(0x283044, 1.0f));
    d2d_rt_->DrawRoundedRectangle(rr, brush_, focused ? (1.6f * s) : (1.0f * s));

    std::wstring display = value_or_placeholder;
    if (focused && show_caret) {
        if (is_placeholder) {
            display = L"|";
        } else {
            display.push_back(L'|');
        }
    }

    RectF text_rect{box.left + 12.0f * s, box.top, box.right - 12.0f * s, box.bottom};
    const D2D1_COLOR_F text_color =
        (is_placeholder && !(focused && show_caret)) ? RgbaHex(0x566079, 1.0f) : RgbaHex(0xF2F5FC, 1.0f);
    DrawTextLine(display, fmt_input_, text_rect, text_color);
}

void D3DRenderer::DrawLoginModal(const RenderUiState& state, UiHitRegions* regions) {
    const float s = std::clamp(state.dpi_scale, 0.75f, 4.0f);
    const float cw = static_cast<float>(width_);
    const float ch = static_cast<float>(height_);

    // Subtle top ambient blue glow behind card
    D2D1_ELLIPSE glow_ellipse =
        D2D1::Ellipse(D2D1::Point2F(cw * 0.5f, ch * 0.42f), 290.0f * s, 210.0f * s);
    brush_->SetColor(RgbaHex(0x3B82F6, 0.055f));
    d2d_rt_->FillEllipse(glow_ellipse, brush_);

    const bool show_auth_inputs = state.waiting_for_auth_input || state.is_error_banner;
    const bool show_user_field = show_auth_inputs && (state.auth_kind == AuthKind::AppleDiffieHellman);
    const bool show_pass_field = show_auth_inputs && (state.auth_kind != AuthKind::None);

    float card_h = 166.0f * s;  // Header + route badge + buttons + footer
    if (!state.status_or_error_text.empty() && (state.is_error_banner || !show_auth_inputs)) {
        card_h += 48.0f * s;
    }
    if (show_user_field) card_h += 68.0f * s;
    if (show_pass_field) card_h += 68.0f * s;
    if (state.show_advanced_settings) {
        card_h += 158.0f * s;
    }

    const float card_w = std::min(cw - 32.0f * s, 430.0f * s);
    const float card_left = std::round((cw - card_w) * 0.5f);
    const float card_top = std::round((ch - card_h) * 0.5f);
    const RectF card{card_left, card_top, card_left + card_w, card_top + card_h};
    regions->modal_card = card;

    // Soft layered drop shadow
    for (int i = 3; i >= 1; --i) {
        const float spread = static_cast<float>(i) * 5.0f * s;
        const float y_off = static_cast<float>(i) * 4.0f * s;
        D2D1_ROUNDED_RECT sh = D2D1::RoundedRect(
            D2D1::RectF(card.left - spread, card.top - spread * 0.4f + y_off, card.right + spread, card.bottom + spread + y_off),
            (16.0f + static_cast<float>(i) * 3.0f) * s,
            (16.0f + static_cast<float>(i) * 3.0f) * s);
        brush_->SetColor(RgbaHex(0x000000, 0.16f));
        d2d_rt_->FillRoundedRectangle(sh, brush_);
    }

    // #161922 frosted dark card body + crisp 1px border
    D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(ToD2DRect(card), 16.0f * s, 16.0f * s);
    brush_->SetColor(RgbaHex(0x161922, 0.98f));
    d2d_rt_->FillRoundedRectangle(card_rr, brush_);
    brush_->SetColor(RgbaHex(0x2A3144, 1.0f));
    d2d_rt_->DrawRoundedRectangle(card_rr, brush_, 1.1f * s);

    const float pad_x = 26.0f * s;
    const float inner_left = card.left + pad_x;
    const float inner_right = card.right - pad_x;
    float y = card.top + 22.0f * s;

    // Top-right ⚙ gear button
    RectF gear_btn{inner_right - 36.0f * s, y, inner_right, y + 36.0f * s};
    regions->modal_gear_button = gear_btn;
    const bool gear_hover = gear_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_ROUNDED_RECT gear_rr = D2D1::RoundedRect(ToD2DRect(gear_btn), 9.0f * s, 9.0f * s);
    brush_->SetColor(state.show_advanced_settings ? RgbaHex(0x223252, 1.0f)
                                                  : (gear_hover ? RgbaHex(0x252C3E, 1.0f) : RgbaHex(0x1D2230, 1.0f)));
    d2d_rt_->FillRoundedRectangle(gear_rr, brush_);
    brush_->SetColor(state.show_advanced_settings ? RgbaHex(0x4F8CFF, 1.0f) : RgbaHex(0x2E364B, 1.0f));
    d2d_rt_->DrawRoundedRectangle(gear_rr, brush_, 1.0f * s);
    DrawGearIcon((gear_btn.left + gear_btn.right) * 0.5f,
                 (gear_btn.top + gear_btn.bottom) * 0.5f,
                 8.5f * s,
                 state.show_advanced_settings ? RgbaHex(0x82B1FF, 1.0f) : RgbaHex(0xBCC5D8, 1.0f),
                 1.7f * s);

    // Title & subtitle
    DrawTextLine(L"Mac 화면 미러링",
                 fmt_title_,
                 RectF{inner_left, y - 2.0f * s, gear_btn.left - 8.0f * s, y + 26.0f * s},
                 RgbaHex(0xF5F7FC, 1.0f));

    std::wstring subtitle = L"macOS 화면 공유 로그인 (Apple DH)";
    if (!show_auth_inputs && !state.is_error_banner) {
        subtitle = L"Mac 화면 공유 서버에 연결하는 중...";
    } else if (state.auth_kind == AuthKind::VncPassword) {
        subtitle = L"VNC 비밀번호 인증";
    }
    std::string route_info = state.socks5_text.empty()
                                 ? ("Direct · " + state.target_host_text)
                                 : ("SOCKS5 " + state.socks5_text + " → " + state.target_host_text);
    subtitle += L"  ·  " + Utf8ToWideLocal(route_info);
    DrawTextLine(subtitle,
                 fmt_small_,
                 RectF{inner_left, y + 26.0f * s, inner_right, y + 44.0f * s},
                 RgbaHex(0x8B95AC, 1.0f));
    y += 56.0f * s;

    // Status or Error Banner
    if (!state.status_or_error_text.empty() && (state.is_error_banner || !show_auth_inputs)) {
        RectF banner{inner_left, y, inner_right, y + 36.0f * s};
        D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(ToD2DRect(banner), 8.0f * s, 8.0f * s);
        if (state.is_error_banner) {
            brush_->SetColor(RgbaHex(0x2D161D, 1.0f));
            d2d_rt_->FillRoundedRectangle(brr, brush_);
            brush_->SetColor(RgbaHex(0x7D2D3D, 1.0f));
            d2d_rt_->DrawRoundedRectangle(brr, brush_, 1.0f * s);
            DrawTextLine(Utf8ToWideLocal(state.status_or_error_text),
                         fmt_subtitle_,
                         RectF{banner.left + 12.0f * s, banner.top, banner.right - 12.0f * s, banner.bottom},
                         RgbaHex(0xFF8594, 1.0f));
        } else {
            brush_->SetColor(RgbaHex(0x182235, 1.0f));
            d2d_rt_->FillRoundedRectangle(brr, brush_);
            brush_->SetColor(RgbaHex(0x2D466E, 1.0f));
            d2d_rt_->DrawRoundedRectangle(brr, brush_, 1.0f * s);
            DrawTextLine(Utf8ToWideLocal(state.status_or_error_text),
                         fmt_subtitle_,
                         RectF{banner.left + 12.0f * s, banner.top, banner.right - 12.0f * s, banner.bottom},
                         RgbaHex(0x8AB8FF, 1.0f));
        }
        y += 48.0f * s;
    }

    // Username field (Apple DH)
    if (show_user_field) {
        y += 22.0f * s;
        RectF ubox{inner_left, y, inner_right, y + 40.0f * s};
        regions->modal_username_field = ubox;
        const bool empty = state.username_text.empty();
        DrawInputField(ubox,
                       L"Mac 사용자 이름",
                       empty ? L"macOS 계정 이름 입력" : Utf8ToWideLocal(state.username_text),
                       empty,
                       state.focused_field == ModalField::Username,
                       state.caret_visible,
                       s);
        y += 46.0f * s;
    }

    // Password field
    if (show_pass_field) {
        y += 22.0f * s;
        RectF pbox{inner_left, y, inner_right, y + 40.0f * s};
        regions->modal_password_field = pbox;
        const bool empty = (state.password_char_count == 0);
        std::wstring bullets(state.password_char_count, L'\u25CF');
        DrawInputField(pbox,
                       (state.auth_kind == AuthKind::VncPassword) ? L"VNC 암호" : L"암호",
                       empty ? L"암호 입력" : bullets,
                       empty,
                       state.focused_field == ModalField::Password,
                       state.caret_visible,
                       s);
        y += 46.0f * s;
    }

    // Collapsible ⚙ Advanced Target Host & SOCKS5 Proxy settings
    if (state.show_advanced_settings) {
        y += 6.0f * s;
        brush_->SetColor(RgbaHex(0x252C3E, 1.0f));
        d2d_rt_->DrawLine(
            D2D1::Point2F(inner_left, y), D2D1::Point2F(inner_right, y), brush_, 1.0f * s);
        y += 12.0f * s;

        y += 20.0f * s;
        RectF hbox{inner_left, y, inner_right, y + 38.0f * s};
        regions->modal_host_field = hbox;
        const bool host_empty = state.target_host_text.empty();
        DrawInputField(hbox,
                       L"대상 호스트 (IP:포트)",
                       host_empty ? L"100.x.y.z:5900" : Utf8ToWideLocal(state.target_host_text),
                       host_empty,
                       state.focused_field == ModalField::TargetHost,
                       state.caret_visible,
                       s);
        y += 44.0f * s;

        y += 20.0f * s;
        RectF sbox{inner_left, y, inner_right, y + 38.0f * s};
        regions->modal_socks5_field = sbox;
        const bool socks_empty = state.socks5_text.empty();
        DrawInputField(sbox,
                       L"SOCKS5 프록시 (선택)",
                       socks_empty ? L"직접 연결 (예: 127.0.0.1:1055)" : Utf8ToWideLocal(state.socks5_text),
                       socks_empty,
                       state.focused_field == ModalField::Socks5,
                       state.caret_visible,
                       s);
        y += 46.0f * s;
    } else {
        y += 6.0f * s;
    }

    // Action buttons row
    const float exit_w = 84.0f * s;
    const float gap = 10.0f * s;
    RectF connect_btn{inner_left, y, inner_right - exit_w - gap, y + 42.0f * s};
    RectF exit_btn{inner_right - exit_w, y, inner_right, y + 42.0f * s};
    regions->modal_connect_button = connect_btn;
    regions->modal_exit_button = exit_btn;

    const bool conn_hover = connect_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_ROUNDED_RECT conn_rr = D2D1::RoundedRect(ToD2DRect(connect_btn), 9.0f * s, 9.0f * s);
    brush_->SetColor(conn_hover ? RgbaHex(0x2563EB, 1.0f) : RgbaHex(0x3B82F6, 1.0f));
    d2d_rt_->FillRoundedRectangle(conn_rr, brush_);
    DrawTextLine(show_auth_inputs ? L"연결하기 (Enter)" : L"다시 연결 (Enter)",
                 fmt_button_,
                 connect_btn,
                 RgbaHex(0xFFFFFF, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_CENTER);

    const bool exit_hover = exit_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_ROUNDED_RECT exit_rr = D2D1::RoundedRect(ToD2DRect(exit_btn), 9.0f * s, 9.0f * s);
    brush_->SetColor(exit_hover ? RgbaHex(0x2B3347, 1.0f) : RgbaHex(0x1E2433, 1.0f));
    d2d_rt_->FillRoundedRectangle(exit_rr, brush_);
    brush_->SetColor(RgbaHex(0x303950, 1.0f));
    d2d_rt_->DrawRoundedRectangle(exit_rr, brush_, 1.0f * s);
    DrawTextLine(L"종료", fmt_button_, exit_btn, RgbaHex(0xD2D9E8, 1.0f), DWRITE_TEXT_ALIGNMENT_CENTER);

    y += 48.0f * s;
    DrawTextLine(L"Tab 이동 · Enter 연결 · Esc 종료  |  공용 PC 보안: 계정 정보 저장 안 함",
                 fmt_small_,
                 RectF{inner_left, y, inner_right, y + 18.0f * s},
                 RgbaHex(0x6D778F, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
}

void D3DRenderer::DrawFloatingHud(const RenderUiState& state, UiHitRegions* regions) {
    const float cw = static_cast<float>(width_);
    const float base_s = std::clamp(state.dpi_scale, 0.75f, 4.0f);
    // Ultra-slim pill fits comfortably even in narrow windows.
    const float s = std::min(base_s, std::max(0.55f, (cw - 24.0f) / 412.0f));

    const float pill_w = 400.0f * s;
    const float pill_h = 40.0f * s;
    const float target_top = 12.0f * s;
    const float hidden_top = -pill_h - 8.0f * s;
    const float ease = 1.0f - std::pow(1.0f - std::clamp(state.hud_reveal, 0.0f, 1.0f), 3.0f);
    const float pill_top = hidden_top + (target_top - hidden_top) * ease;
    const float pill_left = std::round((cw - pill_w) * 0.5f);

    RectF pill{pill_left, pill_top, pill_left + pill_w, pill_top + pill_h};
    regions->hud_pill = pill;
    const float radius = pill_h * 0.5f;

    // Soft floating shadow
    D2D1_ROUNDED_RECT shadow_rr = D2D1::RoundedRect(
        D2D1::RectF(pill.left - 3.0f * s, pill.top + 4.0f * s, pill.right + 3.0f * s, pill.bottom + 7.0f * s),
        radius + 3.0f * s,
        radius + 3.0f * s);
    brush_->SetColor(RgbaHex(0x000000, 0.42f));
    d2d_rt_->FillRoundedRectangle(shadow_rr, brush_);

    D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(ToD2DRect(pill), radius, radius);
    brush_->SetColor(RgbaHex(0x141822, 0.95f));
    d2d_rt_->FillRoundedRectangle(pill_rr, brush_);
    brush_->SetColor(RgbaHex(0x2E374D, 1.0f));
    d2d_rt_->DrawRoundedRectangle(pill_rr, brush_, 1.1f * s);

    const float cy = (pill.top + pill.bottom) * 0.5f;
    float x = pill.left + 14.0f * s;

    auto draw_divider = [&](float dx) {
        brush_->SetColor(RgbaHex(0x2B3347, 1.0f));
        d2d_rt_->DrawLine(
            D2D1::Point2F(dx, cy - 9.0f * s), D2D1::Point2F(dx, cy + 9.0f * s), brush_, 1.0f * s);
    };

    // 1. Connection status dot only (green / amber / red)
    D2D1_COLOR_F dot_color = RgbaHex(0x22C55E, 1.0f);
    if (state.session_state != SessionState::Connected) {
        dot_color = RgbaHex(0xF59E0B, 1.0f);
    } else if (state.stats.rtt_ms > 110.0) {
        dot_color = RgbaHex(0xEF4444, 1.0f);
    } else if (state.stats.rtt_ms > 45.0) {
        dot_color = RgbaHex(0xF59E0B, 1.0f);
    }

    brush_->SetColor(D2D1::ColorF(dot_color.r, dot_color.g, dot_color.b, 0.25f));
    d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 5.0f * s, cy), 6.5f * s, 6.5f * s), brush_);
    brush_->SetColor(dot_color);
    d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 5.0f * s, cy), 4.0f * s, 4.0f * s), brush_);
    x += 18.0f * s;
    draw_divider(x);
    x += 10.0f * s;

    // 2. [스피커 / 음소거] & [마이크 / 마이크 끔]
    RectF spk_btn{x, cy - 13.5f * s, x + 66.0f * s, cy + 13.5f * s};
    regions->hud_speaker_button = spk_btn;
    const bool spk_hover = spk_btn.contains(state.mouse_x, state.mouse_y);
    const bool spk_ready = state.audio_connected && state.audio_driver_speaker_ready;
    D2D1_ROUNDED_RECT spk_rr = D2D1::RoundedRect(ToD2DRect(spk_btn), 13.5f * s, 13.5f * s);
    if (state.speaker_enabled) {
        brush_->SetColor(spk_hover ? RgbaHex(0x1E3A4A, 1.0f) : RgbaHex(0x172B38, 1.0f));
        d2d_rt_->FillRoundedRectangle(spk_rr, brush_);
        brush_->SetColor(spk_ready ? RgbaHex(0x38BDF8, 0.80f) : RgbaHex(0x475569, 0.75f));
        d2d_rt_->DrawRoundedRectangle(spk_rr, brush_, 1.0f * s);
        DrawTextLine(L"스피커",
                     fmt_hud_bold_,
                     spk_btn,
                     spk_ready ? RgbaHex(0x7DD3FC, 1.0f) : RgbaHex(0xB4C0D4, 1.0f),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        brush_->SetColor(spk_hover ? RgbaHex(0x293247, 1.0f) : RgbaHex(0x1D2332, 1.0f));
        d2d_rt_->FillRoundedRectangle(spk_rr, brush_);
        brush_->SetColor(RgbaHex(0x313B52, 1.0f));
        d2d_rt_->DrawRoundedRectangle(spk_rr, brush_, 1.0f * s);
        DrawTextLine(L"음소거",
                     fmt_hud_,
                     spk_btn,
                     RgbaHex(0x8D97AD, 1.0f),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    x += 72.0f * s;

    RectF mic_btn{x, cy - 13.5f * s, x + 72.0f * s, cy + 13.5f * s};
    regions->hud_mic_button = mic_btn;
    const bool mic_hover = mic_btn.contains(state.mouse_x, state.mouse_y);
    const bool mic_ready = state.audio_connected && state.audio_driver_mic_ready;
    D2D1_ROUNDED_RECT mic_rr = D2D1::RoundedRect(ToD2DRect(mic_btn), 13.5f * s, 13.5f * s);
    if (state.mic_enabled && state.mic_capturing) {
        brush_->SetColor(mic_hover ? RgbaHex(0x4D1E28, 1.0f) : RgbaHex(0x3B1820, 1.0f));
        d2d_rt_->FillRoundedRectangle(mic_rr, brush_);
        brush_->SetColor(RgbaHex(0xF87171, 0.90f));
        d2d_rt_->DrawRoundedRectangle(mic_rr, brush_, 1.1f * s);
        brush_->SetColor(RgbaHex(0xEF4444, 1.0f));
        d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mic_btn.left + 12.0f * s, cy), 3.4f * s, 3.4f * s), brush_);
        DrawTextLine(L"마이크",
                     fmt_hud_bold_,
                     RectF{mic_btn.left + 14.0f * s, mic_btn.top, mic_btn.right - 4.0f * s, mic_btn.bottom},
                     RgbaHex(0xFCA5A5, 1.0f),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (state.mic_enabled) {
        brush_->SetColor(mic_hover ? RgbaHex(0x1E3A34, 1.0f) : RgbaHex(0x162D28, 1.0f));
        d2d_rt_->FillRoundedRectangle(mic_rr, brush_);
        brush_->SetColor(mic_ready ? RgbaHex(0x34D399, 0.80f) : RgbaHex(0x475569, 0.75f));
        d2d_rt_->DrawRoundedRectangle(mic_rr, brush_, 1.0f * s);
        DrawTextLine(L"마이크",
                     fmt_hud_bold_,
                     mic_btn,
                     mic_ready ? RgbaHex(0x6EE7B7, 1.0f) : RgbaHex(0xB4C0D4, 1.0f),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        brush_->SetColor(mic_hover ? RgbaHex(0x293247, 1.0f) : RgbaHex(0x1D2332, 1.0f));
        d2d_rt_->FillRoundedRectangle(mic_rr, brush_);
        brush_->SetColor(RgbaHex(0x313B52, 1.0f));
        d2d_rt_->DrawRoundedRectangle(mic_rr, brush_, 1.0f * s);
        DrawTextLine(L"마이크 끔",
                     fmt_hud_,
                     mic_btn,
                     RgbaHex(0x8D97AD, 1.0f),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    x += 82.0f * s;
    draw_divider(x);
    x += 10.0f * s;

    // 3. [창모드 / 전체화면]
    RectF win_btn{x, cy - 13.5f * s, x + 72.0f * s, cy + 13.5f * s};
    regions->hud_window_button = win_btn;
    const bool win_hover = win_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_ROUNDED_RECT win_rr = D2D1::RoundedRect(ToD2DRect(win_btn), 13.5f * s, 13.5f * s);
    brush_->SetColor(win_hover ? RgbaHex(0x293247, 1.0f) : RgbaHex(0x1D2332, 1.0f));
    d2d_rt_->FillRoundedRectangle(win_rr, brush_);
    brush_->SetColor(RgbaHex(0x313B52, 1.0f));
    d2d_rt_->DrawRoundedRectangle(win_rr, brush_, 1.0f * s);
    DrawTextLine(state.fullscreen ? L"창모드" : L"전체화면",
                 fmt_hud_,
                 win_btn,
                 RgbaHex(0xE4E9F5, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
    x += 78.0f * s;

    // 4. [⚙] Settings popover toggle
    RectF gear_btn{x, cy - 13.5f * s, x + 30.0f * s, cy + 13.5f * s};
    regions->hud_settings_button = gear_btn;
    const bool gear_hover = gear_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_ROUNDED_RECT gear_rr = D2D1::RoundedRect(ToD2DRect(gear_btn), 13.5f * s, 13.5f * s);
    brush_->SetColor(state.hud_settings_open ? RgbaHex(0x223252, 1.0f)
                                             : (gear_hover ? RgbaHex(0x293247, 1.0f) : RgbaHex(0x1D2332, 1.0f)));
    d2d_rt_->FillRoundedRectangle(gear_rr, brush_);
    brush_->SetColor(state.hud_settings_open ? RgbaHex(0x4F8CFF, 0.90f) : RgbaHex(0x313B52, 1.0f));
    d2d_rt_->DrawRoundedRectangle(gear_rr, brush_, 1.0f * s);
    DrawGearIcon((gear_btn.left + gear_btn.right) * 0.5f,
                 cy,
                 6.8f * s,
                 state.hud_settings_open ? RgbaHex(0x82B1FF, 1.0f) : RgbaHex(0xC2CBDE, 1.0f),
                 1.45f * s);
    x += 38.0f * s;
    draw_divider(x);
    x += 10.0f * s;

    // 5. [종료]
    RectF quit_btn{x, cy - 13.5f * s, x + 54.0f * s, cy + 13.5f * s};
    regions->hud_exit_button = quit_btn;
    const bool quit_hover = quit_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_ROUNDED_RECT quit_rr = D2D1::RoundedRect(ToD2DRect(quit_btn), 13.5f * s, 13.5f * s);
    brush_->SetColor(quit_hover ? RgbaHex(0x3F1D28, 1.0f) : RgbaHex(0x271820, 1.0f));
    d2d_rt_->FillRoundedRectangle(quit_rr, brush_);
    brush_->SetColor(RgbaHex(0x612938, 1.0f));
    d2d_rt_->DrawRoundedRectangle(quit_rr, brush_, 1.0f * s);
    DrawTextLine(L"종료",
                 fmt_hud_bold_,
                 quit_btn,
                 RgbaHex(0xFF8090, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_CENTER);

    // Collapsible ⚙ Settings Popover (secondary controls tucked cleanly out of the main bar)
    if (!state.hud_settings_open || state.hud_reveal < 0.35f) {
        return;
    }

    const float pop_w = std::min(cw - 24.0f * s, 296.0f * s);
    const float pop_h = 264.0f * s;
    const float pop_top = pill.bottom + 8.0f * s;
    const float pop_left = std::clamp(
        pill.right - pop_w, 12.0f * s, std::max(12.0f * s, cw - pop_w - 12.0f * s));
    RectF pop{pop_left, pop_top, pop_left + pop_w, pop_top + pop_h};
    regions->hud_settings_popover = pop;

    // Soft popover shadow + frosted dark glass card
    D2D1_ROUNDED_RECT pop_sh = D2D1::RoundedRect(
        D2D1::RectF(pop.left - 4.0f * s, pop.top + 5.0f * s, pop.right + 4.0f * s, pop.bottom + 9.0f * s),
        16.0f * s,
        16.0f * s);
    brush_->SetColor(RgbaHex(0x000000, 0.45f));
    d2d_rt_->FillRoundedRectangle(pop_sh, brush_);

    D2D1_ROUNDED_RECT pop_rr = D2D1::RoundedRect(ToD2DRect(pop), 14.0f * s, 14.0f * s);
    brush_->SetColor(RgbaHex(0x141822, 0.97f));
    d2d_rt_->FillRoundedRectangle(pop_rr, brush_);
    brush_->SetColor(RgbaHex(0x2E374D, 1.0f));
    d2d_rt_->DrawRoundedRectangle(pop_rr, brush_, 1.1f * s);

    const float px0 = pop.left + 16.0f * s;
    const float px1 = pop.right - 16.0f * s;
    const float track_w = std::max(40.0f * s, px1 - px0);
    const float track_h = 4.0f * s;
    float py = pop.top + 14.0f * s;

    // Popover Header: title on left, subtle FPS/RTT diagnostics on right
    DrawTextLine(L"설정",
                 fmt_hud_bold_,
                 RectF{px0, py, px0 + 80.0f * s, py + 20.0f * s},
                 RgbaHex(0xEDF1FA, 1.0f));
    char stat_buf[64] = {};
    if (state.stats.video_active) {
        std::snprintf(stat_buf,sizeof(stat_buf),"H.264  %.0f FPS",state.stats.fps);
    } else if (state.stats.frames_received > 0) {
        std::snprintf(stat_buf,
                      sizeof(stat_buf),
                      "%.0f FPS \xC2\xB7 %.0f ms",
                      std::max(0.0, state.stats.fps),
                      std::max(0.0, state.stats.rtt_ms));
    } else {
        std::snprintf(stat_buf, sizeof(stat_buf), "-- FPS \xC2\xB7 -- ms");
    }
    DrawTextLine(Utf8ToWideLocal(stat_buf),
                 fmt_small_,
                 RectF{px0 + 80.0f * s, py, px1, py + 20.0f * s},
                 RgbaHex(0x8B95AC, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
    py += 26.0f * s;

    brush_->SetColor(RgbaHex(0x252C3E, 1.0f));
    d2d_rt_->DrawLine(D2D1::Point2F(px0, py), D2D1::Point2F(px1, py), brush_, 1.0f * s);
    py += 10.0f * s;

    // Row 1: 커서 크기 slider
    DrawTextLine(L"커서 크기",
                 fmt_hud_,
                 RectF{px0, py, px0 + 120.0f * s, py + 18.0f * s},
                 RgbaHex(0xAEB8CE, 1.0f));
    char scale_txt[32] = {};
    std::snprintf(scale_txt, sizeof(scale_txt), "%.1fx", static_cast<double>(ClampCursorScale(state.cursor_scale)));
    DrawTextLine(Utf8ToWideLocal(scale_txt),
                 fmt_hud_bold_,
                 RectF{px1 - 60.0f * s, py, px1, py + 18.0f * s},
                 RgbaHex(0x88B8FF, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
    py += 26.0f * s;

    RectF track{px0, py - track_h * 0.5f, px0 + track_w, py + track_h * 0.5f};
    regions->hud_slider_track = track;
    regions->hud_slider_hit_box = RectF{px0 - 6.0f * s, py - 12.0f * s, px1 + 6.0f * s, py + 12.0f * s};
    brush_->SetColor(RgbaHex(0x2B3347, 1.0f));
    d2d_rt_->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRect(track), 2.0f * s, 2.0f * s), brush_);
    const float norm = (ClampCursorScale(state.cursor_scale) - 1.0f) / 3.0f;
    const float thumb_x = track.left + norm * track_w;
    RectF active_track{track.left, track.top, thumb_x, track.bottom};
    if (!active_track.empty()) {
        brush_->SetColor(RgbaHex(0x4F8CFF, 1.0f));
        d2d_rt_->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRect(active_track), 2.0f * s, 2.0f * s), brush_);
    }
    const bool slider_hover =
        state.dragging_cursor_slider || regions->hud_slider_hit_box.contains(state.mouse_x, state.mouse_y);
    const float thumb_r = (slider_hover ? 6.8f : 5.6f) * s;
    brush_->SetColor(RgbaHex(0x4F8CFF, 0.30f));
    d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, py), thumb_r + 2.5f * s, thumb_r + 2.5f * s), brush_);
    brush_->SetColor(RgbaHex(0xFFFFFF, 1.0f));
    d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, py), thumb_r, thumb_r), brush_);
    py += 18.0f * s;

    // Row 2: 스크롤 속도 slider
    DrawTextLine(L"스크롤 속도",
                 fmt_hud_,
                 RectF{px0, py, px0 + 120.0f * s, py + 18.0f * s},
                 RgbaHex(0xAEB8CE, 1.0f));
    char scroll_txt[32] = {};
    std::snprintf(scroll_txt, sizeof(scroll_txt), "%.1fx", static_cast<double>(ClampScrollSpeed(state.scroll_speed)));
    DrawTextLine(Utf8ToWideLocal(scroll_txt),
                 fmt_hud_bold_,
                 RectF{px1 - 60.0f * s, py, px1, py + 18.0f * s},
                 RgbaHex(0x6EE7B7, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
    py += 26.0f * s;

    RectF strack{px0, py - track_h * 0.5f, px0 + track_w, py + track_h * 0.5f};
    regions->hud_scroll_slider_track = strack;
    regions->hud_scroll_slider_hit_box = RectF{px0 - 6.0f * s, py - 12.0f * s, px1 + 6.0f * s, py + 12.0f * s};
    brush_->SetColor(RgbaHex(0x2B3347, 1.0f));
    d2d_rt_->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRect(strack), 2.0f * s, 2.0f * s), brush_);
    const float snorm = (ClampScrollSpeed(state.scroll_speed) - 0.5f) / 4.5f;
    const float sthumb_x = strack.left + snorm * track_w;
    RectF sactive_track{strack.left, strack.top, sthumb_x, strack.bottom};
    if (!sactive_track.empty()) {
        brush_->SetColor(RgbaHex(0x34D399, 1.0f));
        d2d_rt_->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRect(sactive_track), 2.0f * s, 2.0f * s), brush_);
    }
    const bool sslider_hover =
        state.dragging_scroll_slider || regions->hud_scroll_slider_hit_box.contains(state.mouse_x, state.mouse_y);
    const float sthumb_r = (sslider_hover ? 6.8f : 5.6f) * s;
    brush_->SetColor(RgbaHex(0x34D399, 0.30f));
    d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sthumb_x, py), sthumb_r + 2.5f * s, sthumb_r + 2.5f * s), brush_);
    brush_->SetColor(RgbaHex(0xFFFFFF, 1.0f));
    d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sthumb_x, py), sthumb_r, sthumb_r), brush_);
    py += 18.0f * s;

    brush_->SetColor(RgbaHex(0x252C3E, 1.0f));
    d2d_rt_->DrawLine(D2D1::Point2F(px0, py), D2D1::Point2F(px1, py), brush_, 1.0f * s);
    py += 10.0f * s;

    // Row 3: 단축키 매핑 (Ctrl↔⌘)
    DrawTextLine(L"단축키 매핑",
                 fmt_hud_,
                 RectF{px0, py, px1 - 104.0f * s, py + 28.0f * s},
                 RgbaHex(0xAEB8CE, 1.0f));
    RectF km_btn{px1 - 96.0f * s, py, px1, py + 28.0f * s};
    regions->hud_keymap_button = km_btn;
    const bool km_hover = km_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_ROUNDED_RECT km_rr = D2D1::RoundedRect(ToD2DRect(km_btn), 14.0f * s, 14.0f * s);
    if (state.swap_ctrl_cmd) {
        brush_->SetColor(km_hover ? RgbaHex(0x25385A, 1.0f) : RgbaHex(0x1D2B45, 1.0f));
        d2d_rt_->FillRoundedRectangle(km_rr, brush_);
        brush_->SetColor(RgbaHex(0x4F8CFF, 0.80f));
        d2d_rt_->DrawRoundedRectangle(km_rr, brush_, 1.0f * s);
        DrawTextLine(L"Ctrl\u2194\u2318",
                     fmt_hud_bold_,
                     km_btn,
                     RgbaHex(0x8CC0FF, 1.0f),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        brush_->SetColor(km_hover ? RgbaHex(0x293247, 1.0f) : RgbaHex(0x1D2332, 1.0f));
        d2d_rt_->FillRoundedRectangle(km_rr, brush_);
        brush_->SetColor(RgbaHex(0x313B52, 1.0f));
        d2d_rt_->DrawRoundedRectangle(km_rr, brush_, 1.0f * s);
        DrawTextLine(L"Ctrl=Ctrl",
                     fmt_hud_,
                     km_btn,
                     RgbaHex(0xAEB8CE, 1.0f),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    py += 36.0f * s;

    // Row 4: 화질 모드 (Adaptive / Sharp / Turbo)
    DrawTextLine(L"화질 모드",
                 fmt_hud_,
                 RectF{px0, py, px1 - 104.0f * s, py + 28.0f * s},
                 RgbaHex(0xAEB8CE, 1.0f));
    RectF q_btn{px1 - 96.0f * s, py, px1, py + 28.0f * s};
    regions->hud_quality_button = q_btn;
    const bool q_hover = q_btn.contains(state.mouse_x, state.mouse_y);
    D2D1_COLOR_F q_accent = RgbaHex(0x38BDF8, 1.0f);
    if (state.stats.quality_mode == QualityMode::Sharp) {
        q_accent = RgbaHex(0xA78BFA, 1.0f);
    } else if (state.stats.quality_mode == QualityMode::Turbo) {
        q_accent = RgbaHex(0x34D399, 1.0f);
    }
    D2D1_ROUNDED_RECT q_rr = D2D1::RoundedRect(ToD2DRect(q_btn), 14.0f * s, 14.0f * s);
    brush_->SetColor(q_hover ? RgbaHex(0x253048, 1.0f) : RgbaHex(0x1C2334, 1.0f));
    d2d_rt_->FillRoundedRectangle(q_rr, brush_);
    brush_->SetColor(D2D1::ColorF(q_accent.r, q_accent.g, q_accent.b, 0.65f));
    d2d_rt_->DrawRoundedRectangle(q_rr, brush_, 1.0f * s);
    DrawTextLine(Utf8ToWideLocal(QualityModeToString(state.stats.quality_mode)),
                 fmt_hud_bold_,
                 q_btn,
                 q_accent,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
    py += 36.0f * s;

    // Footer shortcut hint
    DrawTextLine(L"Ctrl+Alt+A 스피커 · M 마이크 · F 창모드",
                 fmt_small_,
                 RectF{px0, py, px1, pop.bottom - 8.0f * s},
                 RgbaHex(0x6D778F, 1.0f),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
}

void D3DRenderer::DrawPluginOverlays(const RenderUiState& state,
                                     UiHitRegions* regions,
                                     float crop_x,
                                     float crop_y,
                                     float crop_w,
                                     float crop_h) {
    if (!regions) return;
    PluginOverlayDrawInput in{};
    in.width = width_;
    in.height = height_;
    in.dpi_scale = state.dpi_scale;
    in.hud_reveal = state.hud_reveal;
    in.mouse_x = state.mouse_x;
    in.mouse_y = state.mouse_y;
    in.now_ms = state.now_ms;
    in.secure_suppressed = state.plugin_secure_suppressed;
    in.remote_viewport = PluginRectF{
        regions->remote_viewport.left,
        regions->remote_viewport.top,
        regions->remote_viewport.right,
        regions->remote_viewport.bottom,
    };
    in.crop_x = crop_x;
    in.crop_y = crop_y;
    in.crop_w = crop_w;
    in.crop_h = crop_h;
    in.surfaces = &state.plugin_surfaces;
    DrawPluginOverlaysD2D(d2d_factory_,
                          d2d_rt_,
                          brush_,
                          round_stroke_,
                          dwrite_factory_,
                          fmt_hud_,
                          fmt_hud_bold_,
                          fmt_small_,
                          in,
                          &regions->plugin_hits);
}

bool D3DRenderer::EnsureMagicTextFormat(float font_px, bool monospace) {
    if (!dwrite_factory_) return false;
    const float clamped_px = std::clamp(font_px, 9.0f, 64.0f);
    if (fmt_magic_ && magic_fmt_mono_ == monospace && std::fabs(magic_fmt_px_ - clamped_px) < 0.35f) {
        return true;
    }
    SafeRelease(fmt_magic_);
    const wchar_t* family = monospace ? L"Consolas" : L"Malgun Gothic";
    HRESULT hr = dwrite_factory_->CreateTextFormat(family,
                                                   nullptr,
                                                   DWRITE_FONT_WEIGHT_REGULAR,
                                                   DWRITE_FONT_STYLE_NORMAL,
                                                   DWRITE_FONT_STRETCH_NORMAL,
                                                   clamped_px,
                                                   L"ko-KR",
                                                   &fmt_magic_);
    if (FAILED(hr) || !fmt_magic_) {
        hr = dwrite_factory_->CreateTextFormat(L"Segoe UI",
                                               nullptr,
                                               DWRITE_FONT_WEIGHT_REGULAR,
                                               DWRITE_FONT_STYLE_NORMAL,
                                               DWRITE_FONT_STRETCH_NORMAL,
                                               clamped_px,
                                               L"ko-KR",
                                               &fmt_magic_);
        if (FAILED(hr) || !fmt_magic_) {
            return false;
        }
    }
    fmt_magic_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt_magic_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    fmt_magic_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    magic_fmt_px_ = clamped_px;
    magic_fmt_mono_ = monospace;
    return true;
}

void D3DRenderer::DrawMagicTextOverlay(const RenderUiState& state,
                                       const RectF& remote_viewport,
                                       float crop_x,
                                       float crop_y,
                                       float crop_w,
                                       float crop_h) {
    const MagicOverlayRenderState& mo = state.magic_overlay;
    if (!d2d_rt_ || !dwrite_factory_ || !brush_ || !mo.active || mo.opacity <= 0.01f) {
        return;
    }
    if (crop_w <= 0.0f || crop_h <= 0.0f || remote_viewport.empty()) {
        return;
    }

    const float sx = remote_viewport.width() / crop_w;
    const float sy = remote_viewport.height() / crop_h;

    const float origin_x = remote_viewport.left + (mo.caret_origin_x - crop_x) * sx;
    const float line_top = remote_viewport.top + (mo.line_top - crop_y) * sy;
    const float line_h = std::max(10.0f, mo.line_height * sy);
    const float line_bot = line_top + line_h;

    const float clip_left = std::max(remote_viewport.left, remote_viewport.left + (mo.box_left - crop_x) * sx);
    const float clip_right = std::min(remote_viewport.right, remote_viewport.left + (mo.box_right - crop_x) * sx);
    if (clip_right <= clip_left + 8.0f || line_bot <= remote_viewport.top || line_top >= remote_viewport.bottom) {
        return;
    }

    const float font_px = std::clamp(mo.font_size_fb * sy, 9.0f, 64.0f);
    if (!EnsureMagicTextFormat(font_px, mo.prefer_monospace)) {
        return;
    }

    // Build UTF-16 text (wchar_t is 16-bit UTF-16 on Windows, identical to char16_t)
    std::wstring display_text;
    display_text.reserve(mo.committed_utf16.size() + mo.composing_utf16.size());
    for (char16_t ch : mo.committed_utf16) {
        display_text.push_back(static_cast<wchar_t>(ch));
    }
    const UINT32 comp_start = static_cast<UINT32>(display_text.size());
    for (char16_t ch : mo.composing_utf16) {
        display_text.push_back(static_cast<wchar_t>(ch));
    }
    const UINT32 comp_len = static_cast<UINT32>(mo.composing_utf16.size());

    IDWriteTextLayout* layout = nullptr;
    float text_advance = 0.0f;
    if (!display_text.empty()) {
        HRESULT hr = dwrite_factory_->CreateTextLayout(display_text.c_str(),
                                                       static_cast<UINT32>(display_text.size()),
                                                       fmt_magic_,
                                                       8192.0f,
                                                       line_h,
                                                       &layout);
        if (SUCCEEDED(hr) && layout) {
            DWRITE_TEXT_METRICS metrics = {};
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                text_advance = metrics.widthIncludingTrailingWhitespace;
            }
        }
    }

    // Upload clean right-tail pixel strip once per capture ID (for mid-sentence insertions)
    if (mo.tail_bgra && mo.tail_w > 0 && mo.tail_h > 0 && mo.tail_capture_id != 0) {
        if (!magic_tail_bitmap_ || magic_tail_bmp_id_ != mo.tail_capture_id ||
            magic_tail_bmp_w_ != mo.tail_w || magic_tail_bmp_h_ != mo.tail_h) {
            SafeRelease(magic_tail_bitmap_);
            magic_tail_bmp_id_ = 0;
            magic_tail_bmp_w_ = 0;
            magic_tail_bmp_h_ = 0;
            D2D1_BITMAP_PROPERTIES tail_props = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
            HRESULT thr = d2d_rt_->CreateBitmap(
                D2D1::SizeU(mo.tail_w, mo.tail_h), mo.tail_bgra, mo.tail_w * 4u, &tail_props, &magic_tail_bitmap_);
            if (SUCCEEDED(thr) && magic_tail_bitmap_) {
                magic_tail_bmp_id_ = mo.tail_capture_id;
                magic_tail_bmp_w_ = mo.tail_w;
                magic_tail_bmp_h_ = mo.tail_h;
            }
        }
    }

    // If typed text grows beyond the input box right edge, shift left so the caret stays visible.
    const float max_caret_x = clip_right - 4.0f;
    float draw_origin_x = origin_x;
    if (draw_origin_x + text_advance > max_caret_x) {
        draw_origin_x = max_caret_x - text_advance;
    }

    last_magic_advance_fb_ = (sx > 0.001f) ? (text_advance / sx) : 0.0f;

    const float mask_left = std::max(clip_left, std::min(origin_x - 2.0f, draw_origin_x - 2.0f));
    const float max_adv_vp = std::max(text_advance, mo.max_advance_fb * sx);
    const bool has_tail = (magic_tail_bitmap_ != nullptr && mo.tail_bgra != nullptr &&
                           magic_tail_bmp_id_ == mo.tail_capture_id);
    const float mask_right = has_tail
                                 ? clip_right
                                 : std::min(clip_right, std::max(origin_x, draw_origin_x) + max_adv_vp + 36.0f);
    const D2D1_RECT_F clip_rect = D2D1::RectF(clip_left, line_top - 2.0f, clip_right, line_bot + 2.0f);
    const D2D1_RECT_F mask_rect = D2D1::RectF(mask_left, line_top - 1.0f, mask_right, line_bot + 1.0f);

    const float alpha = std::clamp(mo.opacity, 0.0f, 1.0f);
    const D2D1_COLOR_F bg_col = D2D1::ColorF(
        static_cast<float>(mo.bg_color.r) / 255.0f,
        static_cast<float>(mo.bg_color.g) / 255.0f,
        static_cast<float>(mo.bg_color.b) / 255.0f,
        alpha);
    const D2D1_COLOR_F fg_col = D2D1::ColorF(
        static_cast<float>(mo.fg_color.r) / 255.0f,
        static_cast<float>(mo.fg_color.g) / 255.0f,
        static_cast<float>(mo.fg_color.b) / 255.0f,
        alpha);

    d2d_rt_->PushAxisAlignedClip(clip_rect, D2D1_ANTIALIAS_MODE_ALIASED);

    // 1. Camouflage patch matching the exact remote input background hides delayed server glyphs.
    brush_->SetColor(bg_col);
    d2d_rt_->FillRectangle(mask_rect, brush_);

    // 2. Shift pre-existing text right of the caret smoothly rightward as characters are inserted.
    if (magic_tail_bitmap_ && mo.tail_bgra && magic_tail_bmp_id_ == mo.tail_capture_id) {
        const float tail_x = draw_origin_x + text_advance + 1.5f;
        const float tail_w_vp = static_cast<float>(mo.tail_w) * sx;
        const float tail_h_vp = static_cast<float>(mo.tail_h) * sy;
        if (tail_x < clip_right) {
            const D2D1_RECT_F tail_dst = D2D1::RectF(tail_x, line_top, tail_x + tail_w_vp, line_top + tail_h_vp);
            const D2D1_RECT_F tail_src = D2D1::RectF(
                0.0f, 0.0f, static_cast<float>(mo.tail_w), static_cast<float>(mo.tail_h));
            d2d_rt_->DrawBitmap(magic_tail_bitmap_, tail_dst, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, tail_src);
        }
    }

    // 3. Render 0ms locally-buffered English + Korean text via DirectWrite ClearType.
    if (layout) {
        brush_->SetColor(fg_col);
        d2d_rt_->DrawTextLayout(
            D2D1::Point2F(draw_origin_x, line_top), layout, brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);

        // 4. Draw subtle macOS-style composition underline beneath an active Korean syllable.
        if (comp_len > 0) {
            DWRITE_HIT_TEST_METRICS hm = {};
            UINT32 actual_count = 0;
            if (SUCCEEDED(layout->HitTestTextRange(comp_start, comp_len, 0.0f, 0.0f, &hm, 1, &actual_count)) &&
                actual_count > 0 && hm.width > 1.0f) {
                const float ul_y = std::min(line_bot - 1.0f, line_top + hm.top + hm.height - 0.5f);
                brush_->SetColor(D2D1::ColorF(fg_col.r, fg_col.g, fg_col.b, alpha * 0.72f));
                d2d_rt_->DrawLine(D2D1::Point2F(draw_origin_x + hm.left, ul_y),
                                  D2D1::Point2F(draw_origin_x + hm.left + hm.width, ul_y),
                                  brush_,
                                  std::max(1.2f, 1.35f * sy));
            }
        }
    }

    // 5. Crisp native-feel blinking text caret right after the typed characters.
    if (mo.caret_visible) {
        const float caret_x = std::clamp(draw_origin_x + text_advance + 0.5f, clip_left + 1.0f, clip_right - 1.0f);
        const float caret_pad = std::max(1.0f, line_h * 0.08f);
        brush_->SetColor(D2D1::ColorF(fg_col.r, fg_col.g, fg_col.b, alpha * 0.92f));
        d2d_rt_->DrawLine(D2D1::Point2F(caret_x, line_top + caret_pad),
                          D2D1::Point2F(caret_x, line_bot - caret_pad),
                          brush_,
                          std::max(1.2f, 1.5f * sx));
    }

    d2d_rt_->PopAxisAlignedClip();
    SafeRelease(layout);
}

void D3DRenderer::DrawMacVectorCursor(float x, float y, float scale) {
    if (!d2d_rt_ || !brush_ || !mac_arrow_geom_) return;
    const float s = std::clamp(scale, 0.75f, 16.0f);

    // 1. Two-pass soft macOS drop shadow
    d2d_rt_->SetTransform(
        D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(x + 1.1f * s, y + 1.9f * s));
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f));
    d2d_rt_->DrawGeometry(mac_arrow_geom_, brush_, 2.4f, round_stroke_);
    d2d_rt_->FillGeometry(mac_arrow_geom_, brush_);

    d2d_rt_->SetTransform(
        D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(x + 0.5f * s, y + 0.9f * s));
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f));
    d2d_rt_->FillGeometry(mac_arrow_geom_, brush_);

    // 2. Crisp anti-aliased white border + deep black macOS arrow body at exact subpixel tip (x, y)
    d2d_rt_->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(x, y));
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f));
    d2d_rt_->DrawGeometry(mac_arrow_geom_, brush_, 2.15f, round_stroke_);

    brush_->SetColor(RgbaHex(0x06070A, 1.0f));
    d2d_rt_->FillGeometry(mac_arrow_geom_, brush_);

    d2d_rt_->SetTransform(D2D1::Matrix3x2F::Identity());
}

}  // namespace mac_mirror
#endif
