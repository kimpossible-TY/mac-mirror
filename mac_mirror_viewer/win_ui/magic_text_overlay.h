#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "../core_client/text_helper_client.h"
#include "../include/rfb_session.h"
#include "korean_ime_2bulsik.h"

namespace mac_mirror {

struct RgbColor {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

// Snapshot passed from ViewerApp to D3DRenderer on each frame to draw the
// seamless in-place Magic Text Overlay directly over the remote framebuffer.
struct MagicOverlayRenderState {
    bool active = false;
    float opacity = 0.0f;  // 0.0..1.0 (smooth fade on handoff)

    // Coordinates in remote framebuffer pixel space
    float caret_origin_x = 0.0f;
    float line_top = 0.0f;
    float line_height = 20.0f;
    float box_left = 0.0f;
    float box_right = 0.0f;
    float max_advance_fb = 0.0f;  // Widest typed extent so far (covers backspaced delayed glyphs)

    // Matched style sampled from clean pre-typing framebuffer (+ optional Mac helper)
    float font_size_fb = 15.0f;
    bool prefer_monospace = false;
    RgbColor bg_color{255, 255, 255};
    RgbColor fg_color{20, 20, 20};

    // Text currently buffered locally at 0ms
    std::u16string committed_utf16;
    std::u16string composing_utf16;
    bool caret_visible = true;

    // Optional clean pre-typing pixel strip immediately to the right of the caret
    // (shifted rightward as text is inserted mid-sentence)
    uint64_t tail_capture_id = 0;
    uint32_t tail_w = 0;
    uint32_t tail_h = 0;
    const uint8_t* tail_bgra = nullptr;
};

struct MagicKeyDecision {
    bool overlay_active = false;
    bool use_ordered_tap = false;
    uint32_t group_id = 0;
    bool cancellable = false;
    uint32_t hold_ms = 0;
};

struct MagicBackspaceDecision {
    bool overlay_active = false;
    bool try_cancel_group = false;
    uint32_t cancel_group_id = 0;
    bool send_backspace_tap = true;
};

struct SampledInputStyle {
    RgbColor bg{255, 255, 255};
    RgbColor fg{20, 20, 20};
    float box_right_fb = 0.0f;
    bool has_right_tail = false;
    uint32_t tail_w = 0;
    uint32_t tail_h = 0;
    std::vector<uint8_t> tail_bgra;
};

struct DetectedCaretRect {
    bool valid = false;
    float x = 0.0f;
    float y = 0.0f;
    float h = 0.0f;
};

// Classifies whether an RFB RichCursor bitmap represents a text I-beam cursor (1x or 2x Retina).
inline bool ClassifyIBeamCursor(const CursorState& cursor) noexcept {
    if (!cursor.has_server_cursor || cursor.cursor_is_blank ||
        cursor.width < 3 || cursor.height < 10 || cursor.width > 96 || cursor.height > 128) {
        return false;
    }
    const size_t expected = static_cast<size_t>(cursor.width) * cursor.height * 4u;
    if (cursor.pixels_bgra.size() < expected) {
        return false;
    }

    int min_x = cursor.width;
    int max_x = -1;
    int min_y = cursor.height;
    int max_y = -1;
    std::vector<int> row_counts(cursor.height, 0);

    for (int y = 0; y < static_cast<int>(cursor.height); ++y) {
        for (int x = 0; x < static_cast<int>(cursor.width); ++x) {
            const size_t off = (static_cast<size_t>(y) * cursor.width + static_cast<size_t>(x)) * 4u;
            const uint8_t a = cursor.pixels_bgra[off + 3];
            if (a >= 128u) {
                ++row_counts[static_cast<size_t>(y)];
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
        }
    }

    if (max_x < min_x || max_y < min_y) {
        return false;
    }

    const int bw = max_x - min_x + 1;
    const int bh = max_y - min_y + 1;
    // I-beam is tall and relatively narrow (e.g. 9x19 at 1x, 18x38 or 24x48 at 2x Retina).
    if (bh < 11 || bh > 80 || bw < 3 || bw > 40) {
        return false;
    }
    if (static_cast<float>(bh) < static_cast<float>(bw) * 1.25f) {
        return false;
    }

    // Hotspot on macOS I-beam sits near the center of the glyph, NOT top-left like arrow pointers.
    const float rel_hx = static_cast<float>(static_cast<int>(cursor.hotspot_x) - min_x) / static_cast<float>(bw);
    const float rel_hy = static_cast<float>(static_cast<int>(cursor.hotspot_y) - min_y) / static_cast<float>(bh);
    if (rel_hx < 0.15f || rel_hx > 0.85f || rel_hy < 0.15f || rel_hy > 0.85f) {
        return false;
    }

    // Middle vertical stem should be narrower than full width and continuous across middle rows.
    const int mid_top = min_y + bh / 4;
    const int mid_bot = max_y - bh / 4;
    int mid_rows = 0;
    int mid_sum = 0;
    int non_empty_mid = 0;
    for (int y = mid_top; y <= mid_bot; ++y) {
        ++mid_rows;
        const int c = row_counts[static_cast<size_t>(y)];
        if (c > 0) ++non_empty_mid;
        mid_sum += c;
    }
    if (mid_rows <= 0 || non_empty_mid < mid_rows) {
        return false;
    }
    const float avg_mid_w = static_cast<float>(mid_sum) / static_cast<float>(mid_rows);
    if (avg_mid_w > static_cast<float>(bw) * 0.75f || avg_mid_w > 18.0f) {
        return false;
    }

    return true;
}

// Scans a small ROI around (anchor_x, anchor_y) comparing prev_fb vs curr_fb
// to detect a blinking vertical text caret (1..5 px wide, 10..56 px tall).
inline DetectedCaretRect DetectBlinkingCaretInRoi(const uint8_t* prev_bgra,
                                                  const uint8_t* curr_bgra,
                                                  uint32_t fb_w,
                                                  uint32_t fb_h,
                                                  uint32_t stride_bytes,
                                                  float anchor_x,
                                                  float anchor_y) noexcept {
    DetectedCaretRect out{};
    if (!prev_bgra || !curr_bgra || fb_w < 16 || fb_h < 16 || stride_bytes < fb_w * 4u) {
        return out;
    }

    constexpr int kHalfW = 56;
    constexpr int kHalfH = 34;
    const int x0 = std::max(0, static_cast<int>(anchor_x) - kHalfW);
    const int x1 = std::min(static_cast<int>(fb_w) - 1, static_cast<int>(anchor_x) + kHalfW);
    const int y0 = std::max(0, static_cast<int>(anchor_y) - kHalfH);
    const int y1 = std::min(static_cast<int>(fb_h) - 1, static_cast<int>(anchor_y) + kHalfH);
    if (x1 <= x0 || y1 <= y0) return out;

    int total_changed = 0;
    int best_col_run = 0;
    int best_col_x = -1;
    int best_col_y0 = 0;
    int best_col_y1 = 0;
    int active_cols = 0;

    for (int x = x0; x <= x1; ++x) {
        int cur_run = 0;
        int cur_y0 = y0;
        int max_run = 0;
        int max_y0 = y0;
        int max_y1 = y0;
        int col_changed = 0;

        for (int y = y0; y <= y1; ++y) {
            const size_t off = static_cast<size_t>(y) * stride_bytes + static_cast<size_t>(x) * 4u;
            const int db = std::abs(static_cast<int>(curr_bgra[off + 0]) - static_cast<int>(prev_bgra[off + 0]));
            const int dg = std::abs(static_cast<int>(curr_bgra[off + 1]) - static_cast<int>(prev_bgra[off + 1]));
            const int dr = std::abs(static_cast<int>(curr_bgra[off + 2]) - static_cast<int>(prev_bgra[off + 2]));
            if (dr + dg + db >= 40) {
                ++total_changed;
                ++col_changed;
                if (cur_run == 0) cur_y0 = y;
                ++cur_run;
                if (cur_run > max_run) {
                    max_run = cur_run;
                    max_y0 = cur_y0;
                    max_y1 = y;
                }
            } else {
                cur_run = 0;
            }
        }

        if (col_changed >= 8) {
            ++active_cols;
        }
        if (max_run > best_col_run) {
            best_col_run = max_run;
            best_col_x = x;
            best_col_y0 = max_y0;
            best_col_y1 = max_y1;
        }
        if (total_changed > 320 || active_cols > 6) {
            return out;
        }
    }

    if (best_col_x >= 0 && best_col_run >= 10 && best_col_run <= 58 && active_cols >= 1 && active_cols <= 5) {
        out.valid = true;
        out.x = static_cast<float>(best_col_x);
        out.y = static_cast<float>(best_col_y0);
        out.h = static_cast<float>(best_col_y1 - best_col_y0 + 1);
    }
    return out;
}

// Self-calibrating First-Keystroke Caret Lock:
// When a compact dirty rectangle arrives right after a printable keypress (e.g. after Cmd+L,
// Cmd+K, Tab, Enter, or in Electron/Terminal apps where AX didn't expose caret bounds),
// extracts the exact newly-drawn glyph bounds and locks the caret at its right edge!
inline DetectedCaretRect DetectTypedGlyphCaretInDirtyRect(const uint8_t* prev_bgra,
                                                          const uint8_t* curr_bgra,
                                                          uint32_t fb_w,
                                                          uint32_t fb_h,
                                                          uint32_t stride_bytes,
                                                          uint32_t dirty_x,
                                                          uint32_t dirty_y,
                                                          uint32_t dirty_w,
                                                          uint32_t dirty_h) noexcept {
    DetectedCaretRect out{};
    if (!prev_bgra || !curr_bgra || fb_w < 16 || fb_h < 16 || stride_bytes < fb_w * 4u) {
        return out;
    }
    if (dirty_w == 0 || dirty_h == 0 || dirty_w > 180 || dirty_h > 84) {
        return out;
    }
    const uint32_t x0 = std::min(dirty_x, fb_w);
    const uint32_t y0 = std::min(dirty_y, fb_h);
    const uint32_t x1 = std::min(fb_w, x0 + dirty_w);
    const uint32_t y1 = std::min(fb_h, y0 + dirty_h);
    if (x1 <= x0 + 2u || y1 <= y0 + 5u) return out;

    uint32_t min_x = x1;
    uint32_t max_x = 0;
    uint32_t min_y = y1;
    uint32_t max_y = 0;
    uint32_t changed = 0;

    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = static_cast<size_t>(y) * stride_bytes + static_cast<size_t>(x) * 4u;
            const int db = std::abs(static_cast<int>(curr_bgra[off + 0]) - static_cast<int>(prev_bgra[off + 0]));
            const int dg = std::abs(static_cast<int>(curr_bgra[off + 1]) - static_cast<int>(prev_bgra[off + 1]));
            const int dr = std::abs(static_cast<int>(curr_bgra[off + 2]) - static_cast<int>(prev_bgra[off + 2]));
            if (dr + dg + db >= 45) {
                ++changed;
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
        }
    }

    if (changed < 6u || changed > 2000u || max_x < min_x || max_y < min_y) {
        return out;
    }
    const uint32_t gw = max_x - min_x + 1u;
    const uint32_t gh = max_y - min_y + 1u;
    if (gw < 2u || gw > 84u || gh < 7u || gh > 58u) {
        return out;
    }

    out.valid = true;
    out.x = static_cast<float>(std::min<uint32_t>(fb_w - 4u, max_x + 2u));
    const float padded_h = std::clamp(static_cast<float>(gh) * 1.25f, 14.0f, 54.0f);
    const float center_y = static_cast<float>(min_y + max_y) * 0.5f;
    out.y = std::max(0.0f, center_y - padded_h * 0.5f);
    out.h = padded_h;
    return out;
}

// Samples exact background color, foreground text color, input right boundary,
// and optional pre-existing right-tail pixels directly from the clean framebuffer.
inline SampledInputStyle SampleInputStyleFromFramebuffer(const uint8_t* pixels_bgra,
                                                         uint32_t fb_w,
                                                         uint32_t fb_h,
                                                         uint32_t stride_bytes,
                                                         float caret_x,
                                                         float line_top,
                                                         float line_h,
                                                         float hint_box_right) {
    SampledInputStyle style{};
    if (!pixels_bgra || fb_w < 8 || fb_h < 8 || stride_bytes < fb_w * 4u) {
        style.box_right_fb = caret_x + 240.0f;
        return style;
    }

    const int cx = std::clamp(static_cast<int>(std::round(caret_x)), 0, static_cast<int>(fb_w) - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(line_top)), 0, static_cast<int>(fb_h) - 1);
    const int y1 = std::clamp(static_cast<int>(std::ceil(line_top + line_h)), y0 + 1, static_cast<int>(fb_h));

    // 1. Dominant background color via quantized 8x8x8 RGB bucket voting around the caret
    //    (skipping [-2..+2] around caret_x so the caret line itself is excluded).
    constexpr int kBins = 8;
    std::array<uint32_t, kBins * kBins * kBins> counts{};
    std::array<uint64_t, kBins * kBins * kBins> sum_r{};
    std::array<uint64_t, kBins * kBins * kBins> sum_g{};
    std::array<uint64_t, kBins * kBins * kBins> sum_b{};

    const int sx0 = std::max(0, cx - 28);
    const int sx1 = std::min(static_cast<int>(fb_w) - 1, cx + 88);
    for (int y = y0; y < y1; ++y) {
        for (int x = sx0; x <= sx1; ++x) {
            if (std::abs(x - cx) <= 2) continue;
            const size_t off = static_cast<size_t>(y) * stride_bytes + static_cast<size_t>(x) * 4u;
            const uint8_t b = pixels_bgra[off + 0];
            const uint8_t g = pixels_bgra[off + 1];
            const uint8_t r = pixels_bgra[off + 2];
            const size_t bucket = (static_cast<size_t>(r >> 5) * 64u) +
                                  (static_cast<size_t>(g >> 5) * 8u) +
                                  static_cast<size_t>(b >> 5);
            counts[bucket] += 1u;
            sum_r[bucket] += r;
            sum_g[bucket] += g;
            sum_b[bucket] += b;
        }
    }

    size_t best_bucket = 0;
    uint32_t best_count = 0;
    for (size_t i = 0; i < counts.size(); ++i) {
        if (counts[i] > best_count) {
            best_count = counts[i];
            best_bucket = i;
        }
    }
    if (best_count > 0) {
        style.bg.r = static_cast<uint8_t>(sum_r[best_bucket] / best_count);
        style.bg.g = static_cast<uint8_t>(sum_g[best_bucket] / best_count);
        style.bg.b = static_cast<uint8_t>(sum_b[best_bucket] / best_count);
    }

    // 2. Sample foreground text color from high-contrast glyph strokes on the same line.
    const int fx0 = std::max(0, cx - 96);
    const int fx1 = std::min(static_cast<int>(fb_w) - 1, cx + 96);
    const int fy0 = std::min(y1 - 1, y0 + std::max(1, (y1 - y0) / 5));
    const int fy1 = std::max(fy0 + 1, y1 - std::max(1, (y1 - y0) / 5));
    uint64_t fg_r = 0, fg_g = 0, fg_b = 0, fg_w = 0;
    int fg_pixels = 0;
    for (int y = fy0; y < fy1; ++y) {
        for (int x = fx0; x <= fx1; ++x) {
            if (std::abs(x - cx) <= 2) continue;
            const size_t off = static_cast<size_t>(y) * stride_bytes + static_cast<size_t>(x) * 4u;
            const uint8_t b = pixels_bgra[off + 0];
            const uint8_t g = pixels_bgra[off + 1];
            const uint8_t r = pixels_bgra[off + 2];
            const int dist = std::abs(static_cast<int>(r) - static_cast<int>(style.bg.r)) +
                             std::abs(static_cast<int>(g) - static_cast<int>(style.bg.g)) +
                             std::abs(static_cast<int>(b) - static_cast<int>(style.bg.b));
            if (dist >= 120) {
                const uint64_t weight = static_cast<uint64_t>(dist);
                fg_r += static_cast<uint64_t>(r) * weight;
                fg_g += static_cast<uint64_t>(g) * weight;
                fg_b += static_cast<uint64_t>(b) * weight;
                fg_w += weight;
                ++fg_pixels;
            }
        }
    }

    if (fg_pixels >= 8 && fg_w > 0) {
        style.fg.r = static_cast<uint8_t>(std::min<uint64_t>(255u, fg_r / fg_w));
        style.fg.g = static_cast<uint8_t>(std::min<uint64_t>(255u, fg_g / fg_w));
        style.fg.b = static_cast<uint8_t>(std::min<uint64_t>(255u, fg_b / fg_w));
    } else {
        const float luma = 0.299f * style.bg.r + 0.587f * style.bg.g + 0.114f * style.bg.b;
        if (luma > 135.0f) {
            style.fg = RgbColor{22, 24, 29};
        } else {
            style.fg = RgbColor{238, 242, 248};
        }
    }

    // 3. Determine right boundary of the text input field.
    const float max_fb_right = static_cast<float>(fb_w - 4u);
    if (hint_box_right > caret_x + 24.0f) {
        style.box_right_fb = std::min(max_fb_right, hint_box_right);
    } else {
        const int scan_y = std::clamp(y0 + 1, 0, static_cast<int>(fb_h) - 1);
        const int scan_limit = std::min(static_cast<int>(fb_w) - 4, cx + 560);
        int edge_x = scan_limit;
        int consecutive_diff = 0;
        for (int x = cx + 6; x < scan_limit; ++x) {
            const size_t off = static_cast<size_t>(scan_y) * stride_bytes + static_cast<size_t>(x) * 4u;
            const int dist = std::abs(static_cast<int>(pixels_bgra[off + 2]) - static_cast<int>(style.bg.r)) +
                             std::abs(static_cast<int>(pixels_bgra[off + 1]) - static_cast<int>(style.bg.g)) +
                             std::abs(static_cast<int>(pixels_bgra[off + 0]) - static_cast<int>(style.bg.b));
            if (dist > 36) {
                ++consecutive_diff;
                if (consecutive_diff >= 3 && x > cx + 64) {
                    edge_x = x - 3;
                    break;
                }
            } else {
                consecutive_diff = 0;
            }
        }
        style.box_right_fb = static_cast<float>(std::max(cx + 96, std::min(edge_x, static_cast<int>(fb_w) - 4)));
    }

    // 4. Capture right-side text strip if non-background text exists immediately right of caret.
    const int tail_x0 = std::min(static_cast<int>(fb_w) - 1, cx + 2);
    const int tail_x1 = std::min(static_cast<int>(std::floor(style.box_right_fb)), tail_x0 + 320);
    if (tail_x1 > tail_x0 + 4 && y1 > y0) {
        const uint32_t tw = static_cast<uint32_t>(tail_x1 - tail_x0);
        const uint32_t th = static_cast<uint32_t>(y1 - y0);
        int non_bg_count = 0;
        for (uint32_t row = 0; row < th; ++row) {
            for (uint32_t col = 0; col < tw; ++col) {
                const size_t off = static_cast<size_t>(y0 + static_cast<int>(row)) * stride_bytes +
                                   static_cast<size_t>(tail_x0 + static_cast<int>(col)) * 4u;
                const int dist = std::abs(static_cast<int>(pixels_bgra[off + 2]) - static_cast<int>(style.bg.r)) +
                                 std::abs(static_cast<int>(pixels_bgra[off + 1]) - static_cast<int>(style.bg.g)) +
                                 std::abs(static_cast<int>(pixels_bgra[off + 0]) - static_cast<int>(style.bg.b));
                if (dist >= 55) {
                    ++non_bg_count;
                }
            }
        }
        if (non_bg_count >= 6) {
            style.has_right_tail = true;
            style.tail_w = tw;
            style.tail_h = th;
            style.tail_bgra.resize(static_cast<size_t>(tw) * th * 4u);
            for (uint32_t row = 0; row < th; ++row) {
                const uint8_t* src = pixels_bgra +
                                     static_cast<size_t>(y0 + static_cast<int>(row)) * stride_bytes +
                                     static_cast<size_t>(tail_x0) * 4u;
                std::memcpy(style.tail_bgra.data() + static_cast<size_t>(row) * tw * 4u,
                            src,
                            static_cast<size_t>(tw) * 4u);
            }
        }
    }

    return style;
}

inline bool FontFamilyLooksMonospace(const std::string& family) noexcept {
    if (family.empty()) return false;
    auto has_ci = [&](const char* needle) -> bool {
        const size_t nlen = std::strlen(needle);
        if (nlen == 0 || family.size() < nlen) return false;
        for (size_t i = 0; i + nlen <= family.size(); ++i) {
            bool match = true;
            for (size_t j = 0; j < nlen; ++j) {
                char a = family[i + j];
                char b = needle[j];
                if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
                if (a != b) {
                    match = false;
                    break;
                }
            }
            if (match) return true;
        }
        return false;
    };
    return has_ci("mono") || has_ci("menlo") || has_ci("monaco") ||
           has_ci("courier") || has_ci("consolas") || has_ci("fira") ||
           has_ci("jetbrains") || has_ci("hack") || has_ci("iosevka") ||
           has_ci("code");
}

// Hybrid Magic Text Overlay controller:
// Combines Mac Accessibility helper telemetry (exact caret, box, font, secure flag,
// authoritative ko/en language) with seamless client-side fallbacks:
//   1. RichCursor I-beam click anchor,
//   2. Blinking caret pixel diff detector around ANY recent click,
//   3. Self-calibrating First-Keystroke Caret Lock (locks onto key #1's glyph rect
//      so key #2+ runs at 0ms even in Electron/Chrome/Terminal or shortcut-focused inputs!).
class MagicTextOverlayEngine {
public:
    static constexpr uint64_t kClickAnchorTtlMs = 45000u;
    static constexpr uint64_t kVisualCaretTtlMs = 30000u;
    static constexpr uint64_t kProbeKeyWindowMs = 800u;
    static constexpr uint64_t kFadeDurationMs   = 90u;

    void SetEnabled(bool enabled) {
        enabled_ = enabled;
        if (!enabled_) {
            Dismiss();
        }
    }
    bool enabled() const noexcept { return enabled_; }
    bool active() const noexcept { return active_; }
    bool helper_connected() const noexcept { return helper_ctx_.connected; }
    bool helper_ax_trusted() const noexcept { return helper_ctx_.connected && helper_ctx_.ax_trusted; }
    InputLanguage language() const noexcept { return typing_.language(); }

    void ToggleLanguageLocal() noexcept {
        typing_.ToggleLanguage();
        ignore_helper_lang_until_ms_ = last_tick_ms_ + 450u;
    }

    void OnCursorUpdated(const CursorState& cursor) noexcept {
        cursor_is_ibeam_ = ClassifyIBeamCursor(cursor);
    }

    bool cursor_is_ibeam() const noexcept { return cursor_is_ibeam_; }

    // Called by D3DRenderer after measuring DirectWrite layout width (converted to fb pixels).
    void ReportRenderedAdvance(float advance_fb) noexcept {
        if (!active_) return;
        last_rendered_advance_fb_ = std::max(0.0f, advance_fb);
        if (last_rendered_advance_fb_ > max_rendered_advance_fb_) {
            max_rendered_advance_fb_ = last_rendered_advance_fb_;
        }
    }

    void UpdateHelperContext(const RemoteTextContext& ctx,
                             uint32_t fb_w,
                             uint32_t fb_h,
                             uint64_t now_ms) {
        last_tick_ms_ = now_ms;
        helper_ctx_ = ctx;
        fb_w_ = fb_w;
        fb_h_ = fb_h;

        if (!ctx.connected) {
            return;
        }

        // Security-first: ALWAYS suppress and dismiss in any password / secure input field!
        if (ctx.secure) {
            Dismiss();
            has_click_anchor_ = false;
            has_ibeam_click_ = false;
            has_visual_caret_ = false;
            has_probe_key_ = false;
            return;
        }

        // Sync authoritative macOS input source language (works even when ax_trusted == false!)
        if (ctx.lang_known && now_ms >= ignore_helper_lang_until_ms_) {
            const InputLanguage mac_lang = ctx.is_korean ? InputLanguage::Korean : InputLanguage::English;
            if (typing_.language() != mac_lang) {
                typing_.SetLanguage(mac_lang);
            }
        }
    }

    // Called on left mouse button down in remote framebuffer coordinates.
    // Records click position even if I-beam wasn't seen yet, so blinking-caret detection
    // can still lock on in Terminal / VS Code / Chrome / Electron!
    void OnRemoteLeftClick(uint16_t rx, uint16_t ry, uint64_t now_ms) {
        last_tick_ms_ = now_ms;
        Dismiss();

        has_click_anchor_ = true;
        click_anchor_x_ = static_cast<float>(rx);
        click_anchor_y_ = static_cast<float>(ry);
        click_anchor_ms_ = now_ms;
        has_ibeam_click_ = cursor_is_ibeam_ ||
                           (helper_ctx_.connected && helper_ctx_.ax_trusted &&
                            !helper_ctx_.secure && helper_ctx_.editable);
        has_visual_caret_ = false;
        has_probe_key_ = false;
    }

    // Called on pointer/wheel/command barriers that invalidate in-place text continuity.
    void OnBarrier(uint64_t now_ms) {
        last_tick_ms_ = now_ms;
        Dismiss();
        // Keep last_click_anchor_ cleared on major navigation barriers so stale positions aren't reused
        has_visual_caret_ = false;
        has_probe_key_ = false;
    }

    // Called on each framebuffer diff to lock onto either:
    //  (a) a blinking vertical caret near the last mouse click, OR
    //  (b) the newly-drawn glyph of key #1 right after a printable keypress (First-Keystroke Lock).
    void ObserveFrameDiff(const uint8_t* prev_bgra,
                          const uint8_t* curr_bgra,
                          uint32_t fb_w,
                          uint32_t fb_h,
                          uint32_t stride_bytes,
                          uint64_t now_ms,
                          uint64_t fb_gen,
                          uint32_t dirty_x = 0,
                          uint32_t dirty_y = 0,
                          uint32_t dirty_w = 0,
                          uint32_t dirty_h = 0) {
        last_tick_ms_ = now_ms;
        fb_w_ = fb_w;
        fb_h_ = fb_h;
        latest_fb_gen_ = fb_gen;

        if (!enabled_ || active_) return;
        if (helper_ctx_.connected && helper_ctx_.secure) return;
        if (helper_ctx_.connected && helper_ctx_.ax_trusted && helper_ctx_.editable && helper_ctx_.caret_valid) {
            return;
        }

        // 1. Self-calibrating First-Keystroke Caret Lock (works after Cmd+L/Cmd+K/Tab/Enter too!)
        if (has_probe_key_ && now_ms <= probe_key_ms_ + kProbeKeyWindowMs &&
            dirty_w > 0 && dirty_h > 0) {
            DetectedCaretRect glyph_caret = DetectTypedGlyphCaretInDirtyRect(
                prev_bgra, curr_bgra, fb_w, fb_h, stride_bytes, dirty_x, dirty_y, dirty_w, dirty_h);
            if (glyph_caret.valid) {
                has_visual_caret_ = true;
                visual_caret_ = glyph_caret;
                visual_caret_ms_ = now_ms;
                has_probe_key_ = false;
                return;
            }
        }

        // 2. Blinking vertical caret detector around ANY recent left-click
        if (has_click_anchor_ && now_ms <= click_anchor_ms_ + kClickAnchorTtlMs) {
            DetectedCaretRect found = DetectBlinkingCaretInRoi(
                prev_bgra, curr_bgra, fb_w, fb_h, stride_bytes, click_anchor_x_, click_anchor_y_);
            if (found.valid) {
                has_visual_caret_ = true;
                visual_caret_ = found;
                visual_caret_ms_ = now_ms;
            }
        }
    }

    // Handles a printable ASCII character (0x20..0x7E) typed without Ctrl/Cmd/Alt modifiers.
    MagicKeyDecision OnPrintableChar(char ascii,
                                     uint64_t now_ms,
                                     const uint8_t* clean_fb_bgra,
                                     uint32_t fb_w,
                                     uint32_t fb_h,
                                     uint32_t stride_bytes) {
        last_tick_ms_ = now_ms;
        fb_w_ = fb_w;
        fb_h_ = fb_h;
        MagicKeyDecision decision{};

        if (!enabled_) {
            return decision;
        }
        if (helper_ctx_.connected && helper_ctx_.secure) {
            Dismiss();
            return decision;
        }

        if (!active_) {
            if (!TryActivate(now_ms, clean_fb_bgra, fb_w, fb_h, stride_bytes)) {
                // Arm First-Keystroke Caret Lock so key #1's dirty rect calibrates key #2+!
                has_probe_key_ = true;
                probe_key_ms_ = now_ms;
                return decision;
            }
        }

        has_probe_key_ = false;
        fading_out_ = false;
        opacity_ = 1.0f;
        last_edit_ms_ = now_ms;
        queue_drained_fb_gen_ = 0;

        LocalEchoKeyResult echo = typing_.ProcessAsciiChar(ascii);
        if (!echo.handled) {
            return decision;
        }

        decision.overlay_active = true;
        decision.use_ordered_tap = true;
        decision.group_id = echo.group_id;
        decision.cancellable = echo.cancellable;
        decision.hold_ms = echo.cancellable ? kActiveCancelHoldMs : 0u;
        return decision;
    }

    // Handles BackSpace while checking whether an unsent keystroke can be cancelled locally.
    MagicBackspaceDecision OnBackspace(uint64_t now_ms) {
        last_tick_ms_ = now_ms;
        MagicBackspaceDecision decision{};
        if (!active_) {
            return decision;
        }

        fading_out_ = false;
        opacity_ = 1.0f;
        last_edit_ms_ = now_ms;
        queue_drained_fb_gen_ = 0;

        LocalEchoBackspaceResult bs = typing_.ProcessBackspace();
        if (bs.kind == LocalEchoBackspaceResult::Kind::BeyondLocalBuffer) {
            Dismiss();
            decision.overlay_active = false;
            decision.send_backspace_tap = true;
            return decision;
        }

        decision.overlay_active = true;
        decision.try_cancel_group = bs.allow_local_cancel && (bs.group_id != 0);
        decision.cancel_group_id = bs.group_id;
        decision.send_backspace_tap = true;
        return decision;
    }

    // Advances fade-out / seamless handoff timers. Returns true if overlay visual state changed.
    bool Tick(uint64_t now_ms,
              size_t pending_keys,
              uint64_t queue_idle_ms,
              double rtt_ms,
              uint64_t current_fb_gen) {
        last_tick_ms_ = now_ms;
        latest_fb_gen_ = current_fb_gen;
        if (!active_) {
            return false;
        }

        if (pending_keys > 0) {
            fading_out_ = false;
            opacity_ = 1.0f;
            queue_drained_fb_gen_ = 0;
            return false;
        }

        if (queue_drained_fb_gen_ == 0) {
            queue_drained_fb_gen_ = current_fb_gen;
        }

        // Wait a natural inter-word pause (480..950ms) after the last keystroke + queue drain
        // so typing consecutive words stays inside ONE rock-steady 0ms overlay session!
        const double safe_rtt = std::clamp(rtt_ms, 20.0, 350.0);
        const uint64_t min_idle_ms = static_cast<uint64_t>(std::clamp(safe_rtt * 2.0 + 420.0, 480.0, 950.0));
        const uint64_t edit_idle_ms = (now_ms >= last_edit_ms_) ? (now_ms - last_edit_ms_) : 0u;
        const bool server_frame_arrived = (current_fb_gen > queue_drained_fb_gen_);
        const bool ready_to_handoff =
            (edit_idle_ms >= min_idle_ms && queue_idle_ms >= min_idle_ms && server_frame_arrived) ||
            (edit_idle_ms >= min_idle_ms + 360u && queue_idle_ms >= min_idle_ms + 280u);

        if (!fading_out_) {
            if (ready_to_handoff) {
                fading_out_ = true;
                fade_start_ms_ = now_ms;
                return true;
            }
            return false;
        }

        const uint64_t fade_elapsed = (now_ms >= fade_start_ms_) ? (now_ms - fade_start_ms_) : 0u;
        if (fade_elapsed >= kFadeDurationMs) {
            // Advance fallback caret right to the end of what we just typed so resuming
            // typing on the same line after a pause picks up at the exact pixel!
            if (last_rendered_advance_fb_ > 1.0f && fb_w_ > 16u) {
                const float next_x = std::min(static_cast<float>(fb_w_ - 8u),
                                              caret_origin_x_ + last_rendered_advance_fb_);
                has_visual_caret_ = true;
                visual_caret_.valid = true;
                visual_caret_.x = next_x;
                visual_caret_.y = line_top_;
                visual_caret_.h = line_height_;
                visual_caret_ms_ = now_ms;
                if (has_click_anchor_) {
                    click_anchor_x_ = next_x;
                    click_anchor_ms_ = now_ms;
                }
            }
            Dismiss();
            return true;
        }

        const float next_alpha = 1.0f - (static_cast<float>(fade_elapsed) / static_cast<float>(kFadeDurationMs));
        if (std::fabs(next_alpha - opacity_) > 0.01f) {
            opacity_ = std::clamp(next_alpha, 0.0f, 1.0f);
            return true;
        }
        return false;
    }

    MagicOverlayRenderState BuildRenderState(uint64_t now_ms) const {
        MagicOverlayRenderState out{};
        if (!active_) return out;

        out.active = true;
        out.opacity = opacity_;
        out.caret_origin_x = caret_origin_x_;
        out.line_top = line_top_;
        out.line_height = line_height_;
        out.box_left = box_left_;
        out.box_right = box_right_;
        out.max_advance_fb = max_rendered_advance_fb_;
        out.font_size_fb = font_size_fb_;
        out.prefer_monospace = prefer_monospace_;
        out.bg_color = bg_color_;
        out.fg_color = fg_color_;
        out.committed_utf16 = typing_.CommittedTextUtf16();
        out.composing_utf16 = typing_.ComposingTextUtf16();
        out.caret_visible = ((now_ms / 500u) % 2u) == 0u;
        if (has_right_tail_ && !tail_bgra_.empty()) {
            out.tail_capture_id = tail_capture_id_;
            out.tail_w = tail_w_;
            out.tail_h = tail_h_;
            out.tail_bgra = tail_bgra_.data();
        }
        return out;
    }

    void Dismiss() {
        active_ = false;
        fading_out_ = false;
        opacity_ = 0.0f;
        queue_drained_fb_gen_ = 0;
        last_rendered_advance_fb_ = 0.0f;
        max_rendered_advance_fb_ = 0.0f;
        typing_.Clear();
        has_right_tail_ = false;
        tail_bgra_.clear();
        tail_w_ = 0;
        tail_h_ = 0;
    }

private:
    static constexpr uint32_t kActiveCancelHoldMs = 24u;

    bool TryActivate(uint64_t now_ms,
                     const uint8_t* clean_fb_bgra,
                     uint32_t fb_w,
                     uint32_t fb_h,
                     uint32_t stride_bytes) {
        if (fb_w < 32 || fb_h < 32) return false;

        float anchor_x = 0.0f;
        float line_top = 0.0f;
        float line_h = 20.0f;
        float box_left = 0.0f;
        float box_right_hint = 0.0f;
        float font_px = 0.0f;
        bool mono = false;
        bool found_location = false;

        const float sx = (helper_ctx_.connected && helper_ctx_.screen_w > 1.0f)
                             ? (static_cast<float>(fb_w) / helper_ctx_.screen_w)
                             : 1.0f;
        const float sy = (helper_ctx_.connected && helper_ctx_.screen_h > 1.0f)
                             ? (static_cast<float>(fb_h) / helper_ctx_.screen_h)
                             : 1.0f;

        if (helper_ctx_.connected) {
            if (helper_ctx_.secure) {
                return false;
            }
            // Only use Helper geometry when AX is actually trusted and reports an editable element;
            // NEVER block client fallback when ax_trusted==false or Electron/Terminal lacks AX info!
            if (helper_ctx_.ax_trusted && helper_ctx_.editable) {
                if (helper_ctx_.has_selection) {
                    return false;  // Let the first replacement keystroke clear the selection cleanly
                }
                mono = FontFamilyLooksMonospace(helper_ctx_.font_family);
                if (helper_ctx_.box_valid) {
                    box_left = std::clamp(helper_ctx_.box_x * sx, 0.0f, static_cast<float>(fb_w - 4u));
                    box_right_hint = std::clamp((helper_ctx_.box_x + helper_ctx_.box_w) * sx - 4.0f,
                                                box_left + 20.0f,
                                                static_cast<float>(fb_w - 4u));
                }
                if (helper_ctx_.caret_valid && helper_ctx_.caret_h > 4.0f) {
                    anchor_x = std::clamp(helper_ctx_.caret_x * sx, 2.0f, static_cast<float>(fb_w - 8u));
                    line_top = std::clamp(helper_ctx_.caret_y * sy, 0.0f, static_cast<float>(fb_h - 8u));
                    line_h = std::clamp(helper_ctx_.caret_h * sy, 12.0f, 64.0f);
                    found_location = true;
                }
                if (helper_ctx_.font_size > 5.0f) {
                    font_px = std::clamp(helper_ctx_.font_size * sy, 10.0f, 52.0f);
                }
            }
        }

        // Fallback 1: visual blinking caret OR First-Keystroke glyph lock
        if (!found_location && has_visual_caret_ && now_ms <= visual_caret_ms_ + kVisualCaretTtlMs) {
            anchor_x = visual_caret_.x;
            line_top = visual_caret_.y;
            line_h = std::clamp(visual_caret_.h, 12.0f, 56.0f);
            found_location = true;
        }

        // Fallback 2: recent I-beam click anchor (or click inside helper editable box)
        if (!found_location && has_click_anchor_ && has_ibeam_click_ &&
            now_ms <= click_anchor_ms_ + kClickAnchorTtlMs) {
            const float default_h = (fb_h >= 1600u) ? 28.0f : 18.0f;
            anchor_x = click_anchor_x_;
            line_h = default_h;
            line_top = std::max(0.0f, click_anchor_y_ - line_h * 0.5f);
            found_location = true;
        }

        if (!found_location) {
            return false;
        }

        if (font_px <= 1.0f) {
            font_px = std::clamp(line_h * 0.76f, 11.0f, 44.0f);
        }

        SampledInputStyle style = SampleInputStyleFromFramebuffer(
            clean_fb_bgra, fb_w, fb_h, stride_bytes, anchor_x, line_top, line_h, box_right_hint);

        caret_origin_x_ = anchor_x;
        line_top_ = line_top;
        line_height_ = line_h;
        box_left_ = (box_left > 0.0f && box_left <= anchor_x) ? box_left : std::max(0.0f, anchor_x - 4.0f);
        box_right_ = std::max(anchor_x + 48.0f, style.box_right_fb);
        font_size_fb_ = font_px;
        prefer_monospace_ = mono;
        bg_color_ = style.bg;
        fg_color_ = style.fg;
        has_right_tail_ = style.has_right_tail;
        tail_w_ = style.tail_w;
        tail_h_ = style.tail_h;
        tail_bgra_ = std::move(style.tail_bgra);
        if (has_right_tail_) {
            ++tail_capture_id_;
        }

        last_rendered_advance_fb_ = 0.0f;
        max_rendered_advance_fb_ = 0.0f;
        typing_.Clear();
        active_ = true;
        fading_out_ = false;
        opacity_ = 1.0f;
        last_edit_ms_ = now_ms;
        queue_drained_fb_gen_ = 0;
        return true;
    }

    bool enabled_ = true;
    bool active_ = false;
    bool fading_out_ = false;
    float opacity_ = 0.0f;
    uint64_t fade_start_ms_ = 0;
    uint64_t last_edit_ms_ = 0;
    uint64_t last_tick_ms_ = 0;
    uint64_t ignore_helper_lang_until_ms_ = 0;
    uint64_t latest_fb_gen_ = 0;
    uint64_t queue_drained_fb_gen_ = 0;

    uint32_t fb_w_ = 0;
    uint32_t fb_h_ = 0;

    RemoteTextContext helper_ctx_{};
    bool cursor_is_ibeam_ = false;

    bool has_click_anchor_ = false;
    bool has_ibeam_click_ = false;
    float click_anchor_x_ = 0.0f;
    float click_anchor_y_ = 0.0f;
    uint64_t click_anchor_ms_ = 0;

    bool has_visual_caret_ = false;
    DetectedCaretRect visual_caret_{};
    uint64_t visual_caret_ms_ = 0;

    bool has_probe_key_ = false;
    uint64_t probe_key_ms_ = 0;

    // Active overlay style & layout (framebuffer coordinates)
    float caret_origin_x_ = 0.0f;
    float line_top_ = 0.0f;
    float line_height_ = 20.0f;
    float box_left_ = 0.0f;
    float box_right_ = 0.0f;
    float font_size_fb_ = 15.0f;
    bool prefer_monospace_ = false;
    RgbColor bg_color_{255, 255, 255};
    RgbColor fg_color_{20, 20, 20};
    float last_rendered_advance_fb_ = 0.0f;
    float max_rendered_advance_fb_ = 0.0f;

    bool has_right_tail_ = false;
    uint64_t tail_capture_id_ = 0;
    uint32_t tail_w_ = 0;
    uint32_t tail_h_ = 0;
    std::vector<uint8_t> tail_bgra_;

    LocalTypingBuffer typing_;
};

}  // namespace mac_mirror
