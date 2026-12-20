#pragma once

#ifdef _WIN32
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include "app_switch.h"

namespace mac_mirror {

using WindowBitmap = Microsoft::WRL::ComPtr<ID2D1Bitmap>;
using GpuAppSwitch = AppSwitchCache<WindowBitmap>;

inline WindowBitmap CopyAppWindow(ID2D1RenderTarget* target, ID2D1Bitmap* live, Rect r) {
    if (!target || !live || !r.w || !r.h) return {};
    const auto size = live->GetPixelSize();
    if (uint32_t(r.x)+r.w > size.width || uint32_t(r.y)+r.h > size.height) return {};
    const auto props = D2D1::BitmapProperties(live->GetPixelFormat(),96,96);
    WindowBitmap image;
    if (FAILED(target->CreateBitmap(D2D1::SizeU(r.w,r.h), nullptr, 0, &props, &image))) return {};
    const auto src = D2D1::RectU(r.x,r.y,r.x+r.w,r.y+r.h);
    if (FAILED(image->CopyFromBitmap(nullptr,live,&src))) return {};
    return image;
}

// Composite only the verified foreground window. The badge is local and is
// never included in the captured bitmap, the decoder or the prediction input.
inline bool DrawAppPreview(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                           IDWriteTextFormat* font, const GpuAppSwitch& cache,
                           D2D1_RECT_F dst, D2D1_RECT_F src, float dpi = 1.0f) {
    if (!cache.visible() || !font || !target || !brush || src.right <= src.left || src.bottom <= src.top)
        return false;
    const Rect region = cache.current().bounds;
    const float sx = (dst.right-dst.left)/(src.right-src.left);
    const float sy = (dst.bottom-dst.top)/(src.bottom-src.top);
    const auto dest = D2D1::RectF(dst.left+(region.x-src.left)*sx, dst.top+(region.y-src.top)*sy,
        dst.left+(region.x+region.w-src.left)*sx, dst.top+(region.y+region.h-src.top)*sy);
    if (dest.right-dest.left < 96*dpi || dest.bottom-dest.top < 48*dpi) return false;
    target->PushAxisAlignedClip(dst,D2D1_ANTIALIAS_MODE_ALIASED);
    target->DrawBitmap(cache.image().Get(),dest,1,D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    const auto color = brush->GetColor();
    brush->SetColor(D2D1::ColorF(0x182638,0.96f));
    const auto label = D2D1::RectF(dest.right-92*dpi,dest.top,dest.right,dest.top+24*dpi);
    target->FillRectangle(label,brush);
    brush->SetColor(D2D1::ColorF(0xFFFFFFu));
    const auto align = font->GetTextAlignment();
    const auto vertical = font->GetParagraphAlignment();
    font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const wchar_t text[] = L"이전 화면";
    target->DrawText(text, ARRAYSIZE(text)-1, font, label, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    font->SetTextAlignment(align);
    font->SetParagraphAlignment(vertical);
    brush->SetColor(color);
    target->PopAxisAlignedClip();
    return true;
}

} // namespace mac_mirror
#endif
