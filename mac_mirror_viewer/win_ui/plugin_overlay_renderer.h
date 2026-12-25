#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../core_client/plugin_protocol.h"

namespace mac_mirror {

struct PluginRectF {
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

struct PluginHitTarget {
    PluginRectF rect;
    std::string plugin_id;
    std::string surface_id;
    std::string action_id;
    bool is_surface_body = false;
};

struct PluginOverlayDrawInput {
    uint32_t width = 0;
    uint32_t height = 0;
    float dpi_scale = 1.0f;
    float hud_reveal = 0.0f;
    float mouse_x = -1000.0f;
    float mouse_y = -1000.0f;
    uint64_t now_ms = 0;
    bool secure_suppressed = false;
    PluginRectF remote_viewport{};
    float crop_x = 0.0f;
    float crop_y = 0.0f;
    float crop_w = 0.0f;
    float crop_h = 0.0f;
    const std::vector<PluginSurface>* surfaces = nullptr;
};

namespace plugin_overlay_detail {

inline D2D1_COLOR_F RgbaHex(uint32_t rgb, float alpha = 1.0f) noexcept {
    const float r = static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(rgb & 0xFFu) / 255.0f;
    return D2D1::ColorF(r, g, b, alpha);
}

inline D2D1_RECT_F ToD2DRect(const PluginRectF& r) noexcept {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

inline void DrawLineText(ID2D1RenderTarget* rt,
                         ID2D1SolidColorBrush* brush,
                         IDWriteFactory* dwrite_factory,
                         const std::wstring& text,
                         IDWriteTextFormat* fmt,
                         const PluginRectF& rect,
                         const D2D1_COLOR_F& color,
                         DWRITE_TEXT_ALIGNMENT h_align = DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT v_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER) {
    if (!rt || !brush || !dwrite_factory || !fmt || text.empty() || rect.empty()) return;
    IDWriteTextLayout* layout = nullptr;
    if (FAILED(dwrite_factory->CreateTextLayout(
            text.c_str(),
            static_cast<UINT32>(text.size()),
            fmt,
            std::max(1.0f, rect.width()),
            std::max(1.0f, rect.height()),
            &layout)) ||
        !layout) {
        return;
    }
    layout->SetTextAlignment(h_align);
    layout->SetParagraphAlignment(v_align);
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    brush->SetColor(color);
    rt->DrawTextLayout(D2D1::Point2F(rect.left, rect.top),
                       layout,
                       brush,
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
    layout->Release();
}

}  // namespace plugin_overlay_detail

inline void DrawPluginCountdownRing(ID2D1Factory* factory,
                                    ID2D1RenderTarget* rt,
                                    ID2D1SolidColorBrush* brush,
                                    ID2D1StrokeStyle* round_stroke,
                                    float cx,
                                    float cy,
                                    float radius,
                                    float stroke_w,
                                    float ratio,
                                    const D2D1_COLOR_F& track_color,
                                    const D2D1_COLOR_F& active_color) {
    if (!rt || !brush || !factory) return;
    brush->SetColor(track_color);
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), brush, stroke_w);

    const float clamped = std::clamp(ratio, 0.0f, 1.0f);
    if (clamped <= 0.001f) return;
    brush->SetColor(active_color);
    if (clamped >= 0.999f) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), brush, stroke_w);
        return;
    }

    constexpr float kPi = 3.14159265358979323846f;
    const float start_angle = -kPi * 0.5f;
    const float sweep = clamped * 2.0f * kPi;
    const float end_angle = start_angle + sweep;

    ID2D1PathGeometry* geom = nullptr;
    if (FAILED(factory->CreatePathGeometry(&geom)) || !geom) return;
    ID2D1GeometrySink* sink = nullptr;
    if (SUCCEEDED(geom->Open(&sink)) && sink) {
        const D2D1_POINT_2F p0 = D2D1::Point2F(cx + std::cos(start_angle) * radius,
                                               cy + std::sin(start_angle) * radius);
        const D2D1_POINT_2F p1 = D2D1::Point2F(cx + std::cos(end_angle) * radius,
                                               cy + std::sin(end_angle) * radius);
        sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(
            p1,
            D2D1::SizeF(radius, radius),
            0.0f,
            D2D1_SWEEP_DIRECTION_CLOCKWISE,
            (sweep > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (SUCCEEDED(sink->Close())) {
            rt->DrawGeometry(geom, brush, stroke_w, round_stroke);
        }
        sink->Release();
    }
    geom->Release();
}

inline void DrawPluginOverlaysD2D(ID2D1Factory* d2d_factory,
                                  ID2D1RenderTarget* d2d_rt,
                                  ID2D1SolidColorBrush* brush,
                                  ID2D1StrokeStyle* round_stroke,
                                  IDWriteFactory* dwrite_factory,
                                  IDWriteTextFormat* fmt_hud,
                                  IDWriteTextFormat* fmt_hud_bold,
                                  IDWriteTextFormat* fmt_small,
                                  const PluginOverlayDrawInput& in,
                                  std::vector<PluginHitTarget>* out_hits) {
    using namespace plugin_overlay_detail;
    if (!d2d_rt || !brush || !in.surfaces || in.surfaces->empty() || in.secure_suppressed) return;
    const float cw = static_cast<float>(in.width);
    const float ch = static_cast<float>(in.height);
    const float s = std::clamp(in.dpi_scale, 0.75f, 4.0f);

    auto severity_color = [](PluginSeverity sev) noexcept -> uint32_t {
        switch (sev) {
            case PluginSeverity::Warn:   return 0xF59E0B;
            case PluginSeverity::Danger: return 0xEF4444;
            default:                     return 0x38BDF8;
        }
    };

    auto measure_text_w = [&](const std::wstring& txt, IDWriteTextFormat* fmt, float max_w) -> float {
        if (!dwrite_factory || !fmt || txt.empty()) return 0.0f;
        IDWriteTextLayout* layout = nullptr;
        float w = 0.0f;
        if (SUCCEEDED(dwrite_factory->CreateTextLayout(
                txt.c_str(), static_cast<UINT32>(txt.size()), fmt, max_w, 40.0f * s, &layout)) &&
            layout) {
            DWRITE_TEXT_METRICS m = {};
            if (SUCCEEDED(layout->GetMetrics(&m))) {
                w = m.widthIncludingTrailingWhitespace;
            }
            layout->Release();
        }
        return w;
    };

    float top_center_y = (in.hud_reveal > 0.05f ? 62.0f : 22.0f) * s;
    float top_right_y = 18.0f * s;
    float top_left_y = 18.0f * s;
    float bottom_center_y = ch - 22.0f * s;

    auto map_remote_rect = [&](const Rect& rr) -> PluginRectF {
        if (in.crop_w <= 0.0f || in.crop_h <= 0.0f || in.remote_viewport.empty()) {
            return PluginRectF{};
        }
        const float sx = in.remote_viewport.width() / in.crop_w;
        const float sy = in.remote_viewport.height() / in.crop_h;
        return PluginRectF{
            in.remote_viewport.left + (static_cast<float>(rr.x) - in.crop_x) * sx,
            in.remote_viewport.top + (static_cast<float>(rr.y) - in.crop_y) * sy,
            in.remote_viewport.left + (static_cast<float>(rr.x + rr.w) - in.crop_x) * sx,
            in.remote_viewport.top + (static_cast<float>(rr.y + rr.h) - in.crop_y) * sy,
        };
    };

    for (const auto& surf : *in.surfaces) {
        const uint32_t accent_hex = surf.has_dot_color ? surf.dot_color : severity_color(surf.severity);

        if (surf.kind == PluginSurfaceKind::Badge) {
            const std::wstring label = Utf8ToWide(surf.title.empty() ? surf.body : surf.title);
            const float text_w = measure_text_w(label, fmt_small, 260.0f * s);
            const float bw = std::clamp(text_w + 34.0f * s, 68.0f * s, 280.0f * s);
            const float bh = 26.0f * s;
            float left = cw - bw - 16.0f * s;
            float top = top_right_y;
            if (surf.anchor == PluginAnchor::TopLeft) {
                left = 16.0f * s;
                top = top_left_y;
                top_left_y += bh + 8.0f * s;
            } else if (surf.anchor == PluginAnchor::TopCenter) {
                left = std::round((cw - bw) * 0.5f);
                top = top_center_y;
                top_center_y += bh + 8.0f * s;
            } else if (surf.anchor == PluginAnchor::BottomCenter) {
                left = std::round((cw - bw) * 0.5f);
                top = bottom_center_y - bh;
                bottom_center_y = top - 8.0f * s;
            } else if (surf.anchor == PluginAnchor::RemoteRect && surf.has_remote_rect) {
                const PluginRectF mr = map_remote_rect(surf.remote_rect);
                if (!mr.empty()) {
                    left = std::clamp(mr.left, 12.0f * s, std::max(12.0f * s, cw - bw - 12.0f * s));
                    top = std::clamp(mr.top, 12.0f * s, std::max(12.0f * s, ch - bh - 12.0f * s));
                } else {
                    top_right_y += bh + 8.0f * s;
                }
            } else {
                top_right_y += bh + 8.0f * s;
            }

            PluginRectF br{left, top, left + bw, top + bh};
            const bool clickable = !surf.click_action_id.empty();
            const bool hover = clickable && br.contains(in.mouse_x, in.mouse_y);
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(br), bh * 0.5f, bh * 0.5f);
            brush->SetColor(hover ? RgbaHex(0x1E2638, 0.96f) : RgbaHex(0x141822, 0.90f));
            d2d_rt->FillRoundedRectangle(rr, brush);
            brush->SetColor(RgbaHex(accent_hex, 0.65f));
            d2d_rt->DrawRoundedRectangle(rr, brush, 1.0f * s);
            brush->SetColor(RgbaHex(accent_hex, 1.0f));
            d2d_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(br.left + 12.0f * s, (br.top + br.bottom) * 0.5f),
                                              3.5f * s, 3.5f * s), brush);
            DrawLineText(d2d_rt, brush, dwrite_factory, label, fmt_small,
                         PluginRectF{br.left + 21.0f * s, br.top, br.right - 9.0f * s, br.bottom},
                         RgbaHex(0xE8EDF7, 1.0f));
            if (clickable && out_hits) {
                out_hits->push_back(PluginHitTarget{br, surf.plugin_id, surf.id, surf.click_action_id, false});
            }
            continue;
        }

        if (surf.kind == PluginSurfaceKind::Toast) {
            const uint64_t end_ms = surf.received_steady_ms + static_cast<uint64_t>(surf.ttl_ms);
            if (surf.ttl_ms > 0u && in.now_ms >= end_ms) continue;
            float alpha = 1.0f;
            if (surf.ttl_ms > 0u && end_ms > in.now_ms && (end_ms - in.now_ms) < 250u) {
                alpha = static_cast<float>(end_ms - in.now_ms) / 250.0f;
            }
            const std::wstring text = Utf8ToWide(
                (!surf.title.empty() && !surf.body.empty()) ? (surf.title + " · " + surf.body)
                                                            : (surf.title.empty() ? surf.body : surf.title));
            const float text_w = measure_text_w(text, fmt_hud, cw - 80.0f * s);
            const float tw = std::clamp(text_w + 38.0f * s, 140.0f * s, std::max(140.0f * s, cw - 40.0f * s));
            const float th = 34.0f * s;
            const float left = std::round((cw - tw) * 0.5f);
            const float top = bottom_center_y - th;
            bottom_center_y = top - 10.0f * s;

            PluginRectF tr{left, top, left + tw, top + th};
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(tr), 17.0f * s, 17.0f * s);
            brush->SetColor(RgbaHex(0x141822, 0.94f * alpha));
            d2d_rt->FillRoundedRectangle(rr, brush);
            brush->SetColor(RgbaHex(accent_hex, 0.75f * alpha));
            d2d_rt->DrawRoundedRectangle(rr, brush, 1.1f * s);
            brush->SetColor(RgbaHex(accent_hex, alpha));
            d2d_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tr.left + 14.0f * s, (tr.top + tr.bottom) * 0.5f),
                                              3.8f * s, 3.8f * s), brush);
            DrawLineText(d2d_rt, brush, dwrite_factory, text, fmt_hud,
                         PluginRectF{tr.left + 25.0f * s, tr.top, tr.right - 12.0f * s, tr.bottom},
                         RgbaHex(0xEDF1FA, alpha));
            continue;
        }

        if (surf.kind == PluginSurfaceKind::ActionBar) {
            if (surf.actions.empty()) continue;
            const float pad_x = 12.0f * s;
            const float gap = 8.0f * s;
            const float btn_h = 30.0f * s;
            const float bar_h = btn_h + 14.0f * s;
            std::vector<float> btn_ws;
            btn_ws.reserve(surf.actions.size());
            float total_w = pad_x * 2.0f;
            for (size_t i = 0; i < surf.actions.size(); ++i) {
                const auto& act = surf.actions[i];
                std::wstring lbl = Utf8ToWide(act.label);
                if (act.has_shortcut && !act.shortcut.display.empty()) {
                    lbl += L" [" + Utf8ToWide(act.shortcut.display) + L"]";
                }
                const float bw = std::clamp(measure_text_w(lbl, fmt_hud_bold, 220.0f * s) + 22.0f * s,
                                            68.0f * s, 240.0f * s);
                btn_ws.push_back(bw);
                total_w += bw + (i > 0 ? gap : 0.0f);
            }
            const float max_w = std::max(180.0f * s, cw - 24.0f * s);
            const float bar_w = std::min(total_w, max_w);
            const float left = std::round((cw - bar_w) * 0.5f);
            float top = bottom_center_y - bar_h;
            if (surf.anchor == PluginAnchor::TopCenter) {
                top = top_center_y;
                top_center_y += bar_h + 10.0f * s;
            } else {
                bottom_center_y = top - 10.0f * s;
            }
            PluginRectF bar{left, top, left + bar_w, top + bar_h};
            D2D1_ROUNDED_RECT sh = D2D1::RoundedRect(
                D2D1::RectF(bar.left - 3.0f * s, bar.top + 4.0f * s, bar.right + 3.0f * s, bar.bottom + 7.0f * s),
                14.0f * s, 14.0f * s);
            brush->SetColor(RgbaHex(0x000000, 0.42f));
            d2d_rt->FillRoundedRectangle(sh, brush);
            D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(ToD2DRect(bar), 12.0f * s, 12.0f * s);
            brush->SetColor(RgbaHex(0x141822, 0.96f));
            d2d_rt->FillRoundedRectangle(brr, brush);
            brush->SetColor(RgbaHex(accent_hex, 0.65f));
            d2d_rt->DrawRoundedRectangle(brr, brush, 1.1f * s);
            if (out_hits) {
                out_hits->push_back(PluginHitTarget{bar, surf.plugin_id, surf.id, "", true});
            }

            float bx = bar.left + pad_x;
            const float by = bar.top + 7.0f * s;
            for (size_t i = 0; i < surf.actions.size(); ++i) {
                const auto& act = surf.actions[i];
                const float bw = btn_ws[i];
                if (bx + bw > bar.right - pad_x + 2.0f * s) break;
                PluginRectF btn_rc{bx, by, bx + bw, by + btn_h};
                const bool hover = btn_rc.contains(in.mouse_x, in.mouse_y);
                uint32_t bg = hover ? 0x293247 : 0x1D2332;
                uint32_t border = 0x3A4560;
                uint32_t fg = 0xE4E9F5;
                if (act.style == PluginActionStyle::Primary) {
                    bg = hover ? 0x2563EB : 0x1D4ED8;
                    border = 0x60A5FA;
                    fg = 0xFFFFFF;
                } else if (act.style == PluginActionStyle::Danger) {
                    bg = hover ? 0x991B1B : 0x4C1D24;
                    border = 0xF87171;
                    fg = 0xFECACA;
                }
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(btn_rc), 8.0f * s, 8.0f * s);
                brush->SetColor(RgbaHex(bg, 1.0f));
                d2d_rt->FillRoundedRectangle(rr, brush);
                brush->SetColor(RgbaHex(border, 0.90f));
                d2d_rt->DrawRoundedRectangle(rr, brush, 1.0f * s);
                std::wstring lbl = Utf8ToWide(act.label);
                if (act.has_shortcut && !act.shortcut.display.empty()) {
                    lbl += L" [" + Utf8ToWide(act.shortcut.display) + L"]";
                }
                DrawLineText(d2d_rt, brush, dwrite_factory, lbl, fmt_hud_bold, btn_rc, RgbaHex(fg, 1.0f), DWRITE_TEXT_ALIGNMENT_CENTER);
                if (out_hits) {
                    out_hits->push_back(PluginHitTarget{btn_rc, surf.plugin_id, surf.id, act.id, false});
                }
                bx += bw + gap;
            }
            continue;
        }

        // PluginSurfaceKind::Card
        const float card_w = std::clamp(440.0f * s, 260.0f * s, std::max(260.0f * s, cw - 32.0f * s));
        const float pad = 16.0f * s;
        const bool has_ring = (surf.total_ms > 0u);
        const float ring_r = 16.0f * s;
        const float text_x_off = has_ring ? (ring_r * 2.0f + 14.0f * s) : 0.0f;
        const float inner_w = std::max(120.0f * s, card_w - pad * 2.0f - text_x_off);

        const std::wstring body_w = Utf8ToWide(surf.body);
        IDWriteTextLayout* body_layout = nullptr;
        float body_h = 0.0f;
        if (!body_w.empty() && dwrite_factory && fmt_hud) {
            if (SUCCEEDED(dwrite_factory->CreateTextLayout(
                    body_w.c_str(),
                    static_cast<UINT32>(body_w.size()),
                    fmt_hud,
                    inner_w,
                    66.0f * s,
                    &body_layout)) &&
                body_layout) {
                body_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                DWRITE_TEXT_METRICS bm = {};
                if (SUCCEEDED(body_layout->GetMetrics(&bm))) {
                    body_h = std::min(66.0f * s, std::ceil(bm.height) + 4.0f * s);
                }
            }
        }

        const float actions_h = surf.actions.empty() ? 0.0f : (32.0f * s + 12.0f * s);
        const float title_h = 22.0f * s;
        const float content_h = std::max(has_ring ? ring_r * 2.0f : 0.0f,
                                         title_h + (body_h > 0.0f ? (body_h + 4.0f * s) : 0.0f));
        const float card_h = pad * 2.0f + content_h + actions_h;

        float left = std::round((cw - card_w) * 0.5f);
        float top = top_center_y;
        if (surf.anchor == PluginAnchor::BottomCenter) {
            top = bottom_center_y - card_h;
            bottom_center_y = top - 12.0f * s;
        } else if (surf.anchor == PluginAnchor::TopRight) {
            left = std::max(12.0f * s, cw - card_w - 16.0f * s);
            top = top_right_y;
            top_right_y += card_h + 10.0f * s;
        } else if (surf.anchor == PluginAnchor::TopLeft) {
            left = 16.0f * s;
            top = top_left_y;
            top_left_y += card_h + 10.0f * s;
        } else if (surf.anchor == PluginAnchor::RemoteRect && surf.has_remote_rect) {
            const PluginRectF mr = map_remote_rect(surf.remote_rect);
            if (!mr.empty()) {
                left = std::clamp(mr.left, 12.0f * s, std::max(12.0f * s, cw - card_w - 12.0f * s));
                top = std::clamp(mr.top, 12.0f * s, std::max(12.0f * s, ch - card_h - 12.0f * s));
            } else {
                top_center_y += card_h + 12.0f * s;
            }
        } else {
            top_center_y += card_h + 12.0f * s;
        }

        PluginRectF card{left, top, left + card_w, top + card_h};
        D2D1_ROUNDED_RECT sh = D2D1::RoundedRect(
            D2D1::RectF(card.left - 4.0f * s, card.top + 6.0f * s, card.right + 4.0f * s, card.bottom + 10.0f * s),
            16.0f * s, 16.0f * s);
        brush->SetColor(RgbaHex(0x000000, 0.50f));
        d2d_rt->FillRoundedRectangle(sh, brush);

        D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(ToD2DRect(card), 14.0f * s, 14.0f * s);
        brush->SetColor(RgbaHex(0x141822, 0.96f));
        d2d_rt->FillRoundedRectangle(crr, brush);
        brush->SetColor(RgbaHex(accent_hex, 0.85f));
        d2d_rt->DrawRoundedRectangle(crr, brush, 1.35f * s);
        if (out_hits) {
            out_hits->push_back(PluginHitTarget{card, surf.plugin_id, surf.id, "", true});
        }

        const float tx = card.left + pad + text_x_off;
        const float ty = card.top + pad;

        if (has_ring) {
            const uint32_t rem_ms = PluginStateStore::ComputeRemainingMs(surf, in.now_ms);
            const float ratio = static_cast<float>(rem_ms) / static_cast<float>(std::max(1u, surf.total_ms));
            const float rcx = card.left + pad + ring_r;
            const float rcy = ty + ring_r + 2.0f * s;
            DrawPluginCountdownRing(d2d_factory, d2d_rt, brush, round_stroke,
                                    rcx, rcy, ring_r, 3.0f * s, ratio,
                                    RgbaHex(0x2B3347, 1.0f), RgbaHex(accent_hex, 1.0f));
            const uint32_t secs = (rem_ms + 999u) / 1000u;
            wchar_t sec_buf[16] = {};
            std::swprintf(sec_buf, 16, L"%u", secs);
            DrawLineText(d2d_rt, brush, dwrite_factory, sec_buf, fmt_hud_bold,
                         PluginRectF{rcx - ring_r, rcy - ring_r, rcx + ring_r, rcy + ring_r},
                         RgbaHex(0xEDF1FA, 1.0f), DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        DrawLineText(d2d_rt, brush, dwrite_factory, Utf8ToWide(surf.title), fmt_hud_bold,
                     PluginRectF{tx, ty, card.right - pad, ty + title_h},
                     RgbaHex(0xF8FAFC, 1.0f));

        if (body_layout) {
            brush->SetColor(RgbaHex(0xCBD5E1, 1.0f));
            d2d_rt->DrawTextLayout(
                D2D1::Point2F(tx, ty + title_h + 2.0f * s),
                body_layout,
                brush,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            body_layout->Release();
        }

        if (!surf.actions.empty()) {
            const float btn_h = 32.0f * s;
            const float by = card.bottom - pad - btn_h;
            const float gap = 8.0f * s;
            float bx = card.right - pad;
            for (auto it = surf.actions.rbegin(); it != surf.actions.rend(); ++it) {
                const auto& act = *it;
                std::wstring lbl = Utf8ToWide(act.label);
                if (act.has_shortcut && !act.shortcut.display.empty()) {
                    lbl += L" [" + Utf8ToWide(act.shortcut.display) + L"]";
                }
                const float bw = std::clamp(measure_text_w(lbl, fmt_hud_bold, 220.0f * s) + 26.0f * s,
                                            82.0f * s, 220.0f * s);
                bx -= bw;
                if (bx < card.left + pad) break;
                PluginRectF btn_rc{bx, by, bx + bw, by + btn_h};
                const bool hover = btn_rc.contains(in.mouse_x, in.mouse_y);
                uint32_t bg = hover ? 0x293247 : 0x1D2332;
                uint32_t border = 0x3A4560;
                uint32_t fg = 0xE4E9F5;
                if (act.style == PluginActionStyle::Primary) {
                    bg = hover ? 0x2563EB : 0x1D4ED8;
                    border = 0x60A5FA;
                    fg = 0xFFFFFF;
                } else if (act.style == PluginActionStyle::Danger) {
                    bg = hover ? 0x991B1B : 0x4C1D24;
                    border = 0xF87171;
                    fg = 0xFECACA;
                }
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(btn_rc), 8.0f * s, 8.0f * s);
                brush->SetColor(RgbaHex(bg, 1.0f));
                d2d_rt->FillRoundedRectangle(rr, brush);
                brush->SetColor(RgbaHex(border, 0.90f));
                d2d_rt->DrawRoundedRectangle(rr, brush, 1.0f * s);
                DrawLineText(d2d_rt, brush, dwrite_factory, lbl, fmt_hud_bold, btn_rc, RgbaHex(fg, 1.0f), DWRITE_TEXT_ALIGNMENT_CENTER);
                if (out_hits) {
                    out_hits->push_back(PluginHitTarget{btn_rc, surf.plugin_id, surf.id, act.id, false});
                }
                bx -= gap;
            }
        }
    }
}

}  // namespace mac_mirror
#endif
