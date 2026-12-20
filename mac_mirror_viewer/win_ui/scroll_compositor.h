#pragma once

#ifdef _WIN32
#include <d2d1.h>
#include <wrl/client.h>
#include "document_tiles.h"
#include "scroll_smoother.h"

namespace mac_mirror {

using EdgeBitmap = Microsoft::WRL::ComPtr<ID2D1Bitmap>;
inline EdgeBitmap UploadEdge(ID2D1RenderTarget* target, const DocumentTiles::Edge& edge) {
    EdgeBitmap image;
    if (!target || edge.bgra.empty()) return image;
    const auto props = D2D1::BitmapProperties(D2D1::PixelFormat(
        DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_IGNORE),96,96);
    if (FAILED(target->CreateBitmap(D2D1::SizeU(edge.width,edge.rows),
            edge.bgra.data(),edge.width*4,&props,&image))) return {};
    return image;
}

// Draw over the unmodified framebuffer. Shared with the offscreen L4 test.
template <typename DrawBitmap>
void DrawScrollLayers(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                      ID2D1Bitmap* curr, ID2D1Bitmap* prev, const ScrollVisualState& sv,
                      const D2D1_RECT_F& dst_rect, const D2D1_RECT_F& src, DrawBitmap draw_bmp,
                      ID2D1Bitmap* tile = nullptr) {
    const float crop_xf = src.left, crop_yf = src.top;
    const float crop_wf = src.right - src.left, crop_hf = src.bottom - src.top;
    const float sx = (dst_rect.right - dst_rect.left) / crop_wf;
    const float sy = (dst_rect.bottom - dst_rect.top) / crop_hf;
    const D2D1_RECT_F clip_dst = D2D1::RectF(
        dst_rect.left + (static_cast<float>(sv.region.x) - crop_xf) * sx,
        dst_rect.top + (static_cast<float>(sv.region.y) - crop_yf) * sy,
        dst_rect.left + (static_cast<float>(sv.region.x + sv.region.w) - crop_xf) * sx,
        dst_rect.top + (static_cast<float>(sv.region.y + sv.region.h) - crop_yf) * sy);
    const D2D1_RECT_F region_src = D2D1::RectF(
        static_cast<float>(sv.region.x),
        static_cast<float>(sv.region.y),
        static_cast<float>(sv.region.x + sv.region.w),
        static_cast<float>(sv.region.y + sv.region.h));

    const float dx_vp = sv.offset_x * sx;
    const float dy_vp = sv.offset_y * sy;

    target->PushAxisAlignedClip(dst_rect, D2D1_ANTIALIAS_MODE_ALIASED);
    target->PushAxisAlignedClip(clip_dst, D2D1_ANTIALIAS_MODE_ALIASED);

    // A reversed scroll can reveal rows seen just before this exact viewport.
    // Missing or invalid tiles always fall back to the sampled paper color.
    if (sv.preview) {
        const D2D1_COLOR_F saved = brush->GetColor();
        brush->SetColor(D2D1::ColorF(sv.edge_rgb));
        D2D1_RECT_F edge = clip_dst;
        if (dy_vp < 0) edge.top = edge.bottom + dy_vp;
        else edge.bottom = edge.top + dy_vp;
        target->FillRectangle(edge, brush);
        brush->SetColor(saved);
        if (tile && sv.offset_y != 0) {
            const auto dim = tile->GetPixelSize();
            const float rows = std::abs(sv.offset_y);
            if (rows <= dim.height && dim.width == sv.region.w) {
                const float y = sv.offset_y > 0 ? dim.height-rows : 0;
                draw_bmp(tile,edge,D2D1::RectF(0,y,static_cast<float>(dim.width),y+rows));
            }
        }
    }

    // Layer A: Exiting edge from previous frame aligned seamlessly at (offset - last_d)
    if (prev && sv.has_prev_composite) {
        const float prev_dx_vp = (sv.offset_x - static_cast<float>(sv.last_dx)) * sx;
        const float prev_dy_vp = (sv.offset_y - static_cast<float>(sv.last_dy)) * sy;
        const D2D1_RECT_F prev_shifted_dst = D2D1::RectF(
            clip_dst.left + prev_dx_vp,
            clip_dst.top + prev_dy_vp,
            clip_dst.right + prev_dx_vp,
            clip_dst.bottom + prev_dy_vp);
        draw_bmp(prev, prev_shifted_dst, region_src);
    }

    // Layer B: Current frame gliding smoothly toward 0, clipped to valid non-duplicated region
    const D2D1_RECT_F curr_valid_clip = D2D1::RectF(
        clip_dst.left + std::max(0.0f, dx_vp),
        clip_dst.top + std::max(0.0f, dy_vp),
        clip_dst.right + std::min(0.0f, dx_vp),
        clip_dst.bottom + std::min(0.0f, dy_vp));
    if (curr_valid_clip.right > curr_valid_clip.left &&
        curr_valid_clip.bottom > curr_valid_clip.top) {
        const D2D1_RECT_F shifted_dst = D2D1::RectF(
            clip_dst.left + dx_vp,
            clip_dst.top + dy_vp,
            clip_dst.right + dx_vp,
            clip_dst.bottom + dy_vp);
        target->PushAxisAlignedClip(curr_valid_clip, D2D1_ANTIALIAS_MODE_ALIASED);
        draw_bmp(curr, shifted_dst, region_src);
        target->PopAxisAlignedClip();
    }

    target->PopAxisAlignedClip();
    target->PopAxisAlignedClip();
}

}  // namespace mac_mirror
#endif
