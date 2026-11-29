#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace mac_mirror {

// Converts raw Win32 WM_MOUSEWHEEL / WM_MOUSEHWHEEL deltas (where one standard
// mouse detent is 120, and precision touchpads / smooth wheels emit small
// fractional deltas like 10..40) into responsive, direction-safe scroll steps
// (RFB fallback) or native macOS pixel deltas (mac-mirror-helper direct scroll).
class ScrollWheelAccumulator {
public:
    static constexpr int kStepDelta = 20;        // WHEEL_DELTA (120) / 6 -> crisp RFB scroll speed
    static constexpr uint64_t kIdleResetMs = 250u;
    static constexpr float kBasePixelsPerDetent = 84.0f;  // ~70-90px per Windows notch on macOS

    int Accumulate(int delta, uint64_t now_ms) noexcept {
        if (delta == 0) {
            return 0;
        }
        if (has_last_event_ && now_ms >= last_event_ms_ &&
            (now_ms - last_event_ms_) >= kIdleResetMs) {
            accum_ = 0;
        }
        if ((accum_ > 0 && delta < 0) || (accum_ < 0 && delta > 0)) {
            accum_ = 0;
        }
        has_last_event_ = true;
        last_event_ms_ = now_ms;

        accum_ += delta;
        const int steps = accum_ / kStepDelta;
        if (steps != 0) {
            accum_ -= steps * kStepDelta;
        }
        return steps;
    }

    // Converts a raw Win32 wheel delta into macOS logical pixels with smooth
    // velocity-aware acceleration for rapid mouse-wheel spinning (1.0x -> 1.8x).
    int AccumulatePixels(int delta, uint64_t now_ms) noexcept {
        if (delta == 0) {
            return 0;
        }
        const int sign = (delta > 0) ? 1 : -1;
        if (has_last_px_event_ && now_ms >= last_px_event_ms_) {
            const uint64_t dt = now_ms - last_px_event_ms_;
            if (dt >= kIdleResetMs || sign != last_px_sign_) {
                px_burst_streak_ = 0;
                px_remainder_ = 0.0f;
            } else if (dt <= 95u && std::abs(delta) >= 60) {
                px_burst_streak_ = std::min(px_burst_streak_ + 1, 6);
            } else if (dt > 140u && px_burst_streak_ > 0) {
                --px_burst_streak_;
            }
        } else {
            px_burst_streak_ = 0;
            px_remainder_ = 0.0f;
        }
        has_last_px_event_ = true;
        last_px_event_ms_ = now_ms;
        last_px_sign_ = sign;

        // 1.0x on single notch, smoothly ramping up to 1.8x during rapid continuous spin.
        const float accel = 1.0f + std::min(0.8f, static_cast<float>(px_burst_streak_) * 0.16f);
        const float raw_px = (static_cast<float>(delta) * (kBasePixelsPerDetent / 120.0f) * accel) + px_remainder_;
        int whole_px = static_cast<int>(std::trunc(raw_px));
        if (whole_px == 0 && std::fabs(raw_px) >= 0.5f) {
            whole_px = sign;
            px_remainder_ = 0.0f;
        } else {
            px_remainder_ = raw_px - static_cast<float>(whole_px);
        }
        return std::clamp(whole_px, -1200, 1200);
    }

    void Reset() noexcept {
        accum_ = 0;
        has_last_event_ = false;
        last_event_ms_ = 0;
        px_remainder_ = 0.0f;
        has_last_px_event_ = false;
        last_px_event_ms_ = 0;
        last_px_sign_ = 0;
        px_burst_streak_ = 0;
    }

    int remainder() const noexcept { return accum_; }

private:
    int accum_ = 0;
    bool has_last_event_ = false;
    uint64_t last_event_ms_ = 0;

    float px_remainder_ = 0.0f;
    bool has_last_px_event_ = false;
    uint64_t last_px_event_ms_ = 0;
    int last_px_sign_ = 0;
    int px_burst_streak_ = 0;
};

struct ScrollRegion {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
};

struct ScrollVisualState {
    bool active = false;
    bool has_prev_composite = false;  // True when prev_frame_bitmap_ aligns at (offset - last_d)
    ScrollRegion region{};            // Tightened moving viewport (stationary chrome trimmed out)
    float offset_x = 0.0f;            // Framebuffer-pixel horizontal glide offset decaying to 0
    float offset_y = 0.0f;            // Framebuffer-pixel vertical glide offset decaying to 0
    int last_dx = 0;                  // Exact dx of most recent detected scroll update
    int last_dy = 0;                  // Exact dy of most recent detected scroll update
};

// High-precision 2D rigid translation interpolator for text & document scrolling.
//
// Key anti-motion-sickness features:
// 1. Multi-scale coarse-to-fine (16 -> 4 -> 1 px) vertical AND horizontal translation
//    detection up to +-520px (handles fast 2x Retina scrolls without teleporting).
// 2. Stationary-chrome viewport tightening: trims fixed sticky headers, tab bars,
//    sidebars, status bars, and scrollbars out of dirty_bounds so only the actual
//    scrolling text slab moves.
// 3. Dual-frame edge compositing metadata (offset - last_d for prev, offset for curr):
//    eliminates duplicated/ghosted text lines at viewport edges completely.
// 4. Interval-matched critically-damped velocity-preserving spring physics: eliminates
//    the jarring "fast-stop-lurch" pulsing of naive fixed-tau exponential decay over
//    high-RTT TCP/DERP links, gliding at steady native speed across consecutive frames.
// 5. Takes priority over optical-flow / Neural FrameGen during rigid text scrolls so
//    dense 1px typography stays 100% razor-sharp with zero per-block wobble.
class ScrollMotionInterpolator {
public:
    static constexpr uint64_t kWheelActiveWindowMs = 1400u;  // Covers full macOS momentum tail
    static constexpr uint32_t kMinRegionWidth = 160u;
    static constexpr uint32_t kMinRegionHeight = 120u;
    static constexpr int kMinScrollShiftPx = 4;
    static constexpr int kMaxScrollShiftPx = 520;
    static constexpr float kDefaultIntervalMs = 46.0f;
    static constexpr float kMinIntervalMs = 16.0f;
    static constexpr float kMaxIntervalMs = 130.0f;
    static constexpr float kDecayTauMs = 38.0f;
    static constexpr float kSettleThresholdPx = 0.35f;

    void NotifyVerticalWheel(uint64_t now_ms, int steps_vertical) noexcept {
        if (steps_vertical == 0) return;
        has_wheel_ = true;
        last_wheel_ms_ = now_ms;
        prefer_horizontal_ = false;
    }

    void NotifyHorizontalWheel(uint64_t now_ms, int steps_horizontal) noexcept {
        if (steps_horizontal == 0) return;
        has_wheel_ = true;
        last_wheel_ms_ = now_ms;
        prefer_horizontal_ = true;
    }

    // Arms scroll detection for non-wheel scroll triggers (PageUp/PageDown/arrows/scrollbar drag).
    void NotifyScrollInput(uint64_t now_ms) noexcept {
        has_wheel_ = true;
        last_wheel_ms_ = now_ms;
    }

    bool IsWheelActive(uint64_t now_ms) const noexcept {
        if (state_.active) {
            return true;  // Stay armed across continuous macOS inertial momentum frames
        }
        return has_wheel_ && now_ms >= last_wheel_ms_ &&
               (now_ms - last_wheel_ms_) <= kWheelActiveWindowMs;
    }

    // Detects vertical pixel translation `dy` where `curr[y]` matches `prev[y + dy]`.
    // Positive `dy`: content moved UP (scrolling down). Negative `dy`: content moved DOWN.
    // Returns 0 if the region is not a high-confidence pure vertical translation.
    static int DetectVerticalTranslation(const uint8_t* prev_bgra,
                                         const uint8_t* curr_bgra,
                                         uint32_t fb_w,
                                         uint32_t fb_h,
                                         uint32_t stride_bytes,
                                         const ScrollRegion& region) noexcept {
        if (!prev_bgra || !curr_bgra || fb_w == 0 || fb_h == 0 || stride_bytes < fb_w * 4u) {
            return 0;
        }
        if (region.x >= fb_w || region.y >= fb_h) return 0;
        const uint32_t rx = region.x;
        const uint32_t ry = region.y;
        const uint32_t rw = std::min(region.w, fb_w - rx);
        const uint32_t rh = std::min(region.h, fb_h - ry);
        if (rw < kMinRegionWidth || rh < kMinRegionHeight) {
            return 0;
        }

        // Sample the central 2/3 horizontally to avoid scrollbars/gutter borders.
        const uint32_t x_start = rx + rw / 6u;
        const uint32_t x_end = rx + rw - rw / 6u;
        if (x_end <= x_start + 16u) return 0;

        // Allow up to 45% of region height (capped at kMaxScrollShiftPx) for fast Retina scrolls.
        const int max_dy = std::min<int>(kMaxScrollShiftPx, static_cast<int>((rh * 9u) / 20u));
        if (max_dy < kMinScrollShiftPx) return 0;

        constexpr uint32_t kNumRows = 16u;
        const uint32_t fine_x_step = std::max<uint32_t>(2u, (x_end - x_start) / 64u);

        // Compute directional 2D pixel MAD over rows where both cy and cy + dy remain inside [ry, ry + rh).
        auto compute_mad = [&](int dy, uint32_t x_step) -> float {
            const uint32_t y_lo = (dy < 0) ? (ry + static_cast<uint32_t>(-dy)) : ry;
            const uint32_t y_hi = (dy > 0) ? (ry + rh - static_cast<uint32_t>(dy)) : (ry + rh);
            // Skip 8% top/bottom margin inside overlap to ignore sticky headers/footers during search.
            const uint32_t span = (y_hi > y_lo) ? (y_hi - y_lo) : 0u;
            if (span < 24u) return 255.0f;
            const uint32_t margin = std::min<uint32_t>(span / 10u, 24u);
            const uint32_t sy0 = y_lo + margin;
            const uint32_t sy1 = y_hi - margin;
            if (sy1 <= sy0 + 8u) return 255.0f;

            uint64_t sum_abs = 0;
            uint64_t samples = 0;
            const uint32_t sspan = sy1 - sy0;
            for (uint32_t r = 0; r < kNumRows; ++r) {
                const uint32_t cy = sy0 + (r * sspan) / kNumRows;
                const uint32_t py = static_cast<uint32_t>(static_cast<int>(cy) + dy);
                const uint8_t* crow = curr_bgra + static_cast<size_t>(cy) * stride_bytes;
                const uint8_t* prow = prev_bgra + static_cast<size_t>(py) * stride_bytes;
                for (uint32_t x = x_start; x < x_end; x += x_step) {
                    const size_t off = static_cast<size_t>(x) * 4u;
                    const int cl = (static_cast<int>(crow[off]) +
                                    static_cast<int>(crow[off + 1]) * 2 +
                                    static_cast<int>(crow[off + 2])) >> 2;
                    const int pl = (static_cast<int>(prow[off]) +
                                    static_cast<int>(prow[off + 1]) * 2 +
                                    static_cast<int>(prow[off + 2])) >> 2;
                    sum_abs += static_cast<uint64_t>(std::abs(cl - pl));
                    ++samples;
                }
            }
            return (samples > 0) ? (static_cast<float>(sum_abs) / static_cast<float>(samples)) : 255.0f;
        };

        const float mad_zero = compute_mad(0, fine_x_step);
        if (mad_zero < 6.0f) {
            return 0;  // Region barely changed (or is blank/uniform)
        }

        // Stage 1: Exact 1px-resolution 4-band row-signature projection across [-max_dy, +max_dy].
        // Never skips thin 1px text strokes even on large +-520px Retina scrolls!
        constexpr uint32_t kBands = 4u;
        const uint32_t band_w = std::max<uint32_t>(1u, (x_end - x_start) / kBands);
        const uint32_t band_step = std::max<uint32_t>(2u, band_w / 12u);
        std::vector<uint8_t> sig_prev(static_cast<size_t>(rh) * kBands, 0u);
        std::vector<uint8_t> sig_curr(static_cast<size_t>(rh) * kBands, 0u);
        for (uint32_t row = 0; row < rh; ++row) {
            const uint8_t* prow = prev_bgra + static_cast<size_t>(ry + row) * stride_bytes;
            const uint8_t* crow = curr_bgra + static_cast<size_t>(ry + row) * stride_bytes;
            for (uint32_t b = 0; b < kBands; ++b) {
                const uint32_t bx0 = x_start + b * band_w;
                const uint32_t bx1 = (b + 1u == kBands) ? x_end : std::min(x_end, bx0 + band_w);
                uint32_t sp = 0;
                uint32_t sc = 0;
                uint32_t cnt = 0;
                for (uint32_t x = bx0; x < bx1; x += band_step) {
                    const size_t off = static_cast<size_t>(x) * 4u;
                    sp += static_cast<uint32_t>((static_cast<int>(prow[off]) +
                                                 static_cast<int>(prow[off + 1]) * 2 +
                                                 static_cast<int>(prow[off + 2])) >> 2);
                    sc += static_cast<uint32_t>((static_cast<int>(crow[off]) +
                                                 static_cast<int>(crow[off + 1]) * 2 +
                                                 static_cast<int>(crow[off + 2])) >> 2);
                    ++cnt;
                }
                const size_t idx = static_cast<size_t>(row) * kBands + b;
                sig_prev[idx] = (cnt > 0) ? static_cast<uint8_t>(sp / cnt) : 0u;
                sig_curr[idx] = (cnt > 0) ? static_cast<uint8_t>(sc / cnt) : 0u;
            }
        }

        constexpr int kTopK = 4;
        std::array<int, kTopK> top_dy{};
        std::array<float, kTopK> top_sig_mad{};
        top_sig_mad.fill(255.0f);

        constexpr uint32_t kSigRows = 24u;
        for (int dy = -max_dy; dy <= max_dy; ++dy) {
            if (std::abs(dy) < kMinScrollShiftPx) continue;
            const uint32_t y_lo = (dy < 0) ? static_cast<uint32_t>(-dy) : 0u;
            const uint32_t y_hi = (dy > 0) ? (rh - static_cast<uint32_t>(dy)) : rh;
            const uint32_t span = (y_hi > y_lo) ? (y_hi - y_lo) : 0u;
            if (span < 24u) continue;
            const uint32_t margin = std::min<uint32_t>(span / 10u, 24u);
            const uint32_t sy0 = y_lo + margin;
            const uint32_t sy1 = y_hi - margin;
            if (sy1 <= sy0 + 8u) continue;

            uint32_t sum_abs = 0;
            const uint32_t sspan = sy1 - sy0;
            for (uint32_t r = 0; r < kSigRows; ++r) {
                const uint32_t cy = sy0 + (r * sspan) / kSigRows;
                const uint32_t py = static_cast<uint32_t>(static_cast<int>(cy) + dy);
                const size_t coff = static_cast<size_t>(cy) * kBands;
                const size_t poff = static_cast<size_t>(py) * kBands;
                for (uint32_t b = 0; b < kBands; ++b) {
                    sum_abs += static_cast<uint32_t>(std::abs(
                        static_cast<int>(sig_curr[coff + b]) - static_cast<int>(sig_prev[poff + b])));
                }
            }
            const float smad = static_cast<float>(sum_abs) / static_cast<float>(kSigRows * kBands);
            if (smad < top_sig_mad[kTopK - 1]) {
                int ins = kTopK - 1;
                while (ins > 0 && smad < top_sig_mad[ins - 1]) {
                    top_sig_mad[ins] = top_sig_mad[ins - 1];
                    top_dy[ins] = top_dy[ins - 1];
                    --ins;
                }
                top_sig_mad[ins] = smad;
                top_dy[ins] = dy;
            }
        }

        // Stage 2: Exact 2D pixel verification around the top signature candidates
        int best_dy = 0;
        float best_mad = 255.0f;
        for (int k = 0; k < kTopK; ++k) {
            if (top_dy[k] == 0 || top_sig_mad[k] > 18.0f) continue;
            for (int delta = -1; delta <= 1; ++delta) {
                const int cand = top_dy[k] + delta;
                if (std::abs(cand) < kMinScrollShiftPx || std::abs(cand) > max_dy) continue;
                const float mad = compute_mad(cand, fine_x_step);
                if (mad < best_mad) {
                    best_mad = mad;
                    best_dy = cand;
                }
            }
        }

        // Strict confidence gate: reject scaling, 3D perspective (Stage Manager), and tab switches.
        if (best_dy == 0 || best_mad > 3.8f || best_mad > mad_zero * 0.25f) {
            return 0;
        }
        return best_dy;
    }

    // Detects horizontal pixel translation `dx` where `curr[x]` matches `prev[x + dx]`.
    // Positive `dx`: content moved LEFT (scrolling right). Negative `dx`: content moved RIGHT.
    static int DetectHorizontalTranslation(const uint8_t* prev_bgra,
                                           const uint8_t* curr_bgra,
                                           uint32_t fb_w,
                                           uint32_t fb_h,
                                           uint32_t stride_bytes,
                                           const ScrollRegion& region) noexcept {
        if (!prev_bgra || !curr_bgra || fb_w == 0 || fb_h == 0 || stride_bytes < fb_w * 4u) {
            return 0;
        }
        if (region.x >= fb_w || region.y >= fb_h) return 0;
        const uint32_t rx = region.x;
        const uint32_t ry = region.y;
        const uint32_t rw = std::min(region.w, fb_w - rx);
        const uint32_t rh = std::min(region.h, fb_h - ry);
        if (rw < kMinRegionWidth || rh < kMinRegionHeight) {
            return 0;
        }

        const uint32_t y_start = ry + rh / 6u;
        const uint32_t y_end = ry + rh - rh / 6u;
        if (y_end <= y_start + 16u) return 0;

        const int max_dx = std::min<int>(kMaxScrollShiftPx, static_cast<int>((rw * 9u) / 20u));
        if (max_dx < kMinScrollShiftPx) return 0;

        constexpr uint32_t kNumCols = 16u;
        const uint32_t fine_y_step = std::max<uint32_t>(2u, (y_end - y_start) / 64u);

        auto compute_mad = [&](int dx, uint32_t y_step) -> float {
            const uint32_t x_lo = (dx < 0) ? (rx + static_cast<uint32_t>(-dx)) : rx;
            const uint32_t x_hi = (dx > 0) ? (rx + rw - static_cast<uint32_t>(dx)) : (rx + rw);
            const uint32_t span = (x_hi > x_lo) ? (x_hi - x_lo) : 0u;
            if (span < 24u) return 255.0f;
            const uint32_t margin = std::min<uint32_t>(span / 10u, 24u);
            const uint32_t sx0 = x_lo + margin;
            const uint32_t sx1 = x_hi - margin;
            if (sx1 <= sx0 + 8u) return 255.0f;

            uint64_t sum_abs = 0;
            uint64_t samples = 0;
            const uint32_t sspan = sx1 - sx0;
            for (uint32_t y = y_start; y < y_end; y += y_step) {
                const uint8_t* crow = curr_bgra + static_cast<size_t>(y) * stride_bytes;
                const uint8_t* prow = prev_bgra + static_cast<size_t>(y) * stride_bytes;
                for (uint32_t c = 0; c < kNumCols; ++c) {
                    const uint32_t cx = sx0 + (c * sspan) / kNumCols;
                    const uint32_t px = static_cast<uint32_t>(static_cast<int>(cx) + dx);
                    const size_t coff = static_cast<size_t>(cx) * 4u;
                    const size_t poff = static_cast<size_t>(px) * 4u;
                    const int cl = (static_cast<int>(crow[coff]) +
                                    static_cast<int>(crow[coff + 1]) * 2 +
                                    static_cast<int>(crow[coff + 2])) >> 2;
                    const int pl = (static_cast<int>(prow[poff]) +
                                    static_cast<int>(prow[poff + 1]) * 2 +
                                    static_cast<int>(prow[poff + 2])) >> 2;
                    sum_abs += static_cast<uint64_t>(std::abs(cl - pl));
                    ++samples;
                }
            }
            return (samples > 0) ? (static_cast<float>(sum_abs) / static_cast<float>(samples)) : 255.0f;
        };

        const float mad_zero = compute_mad(0, fine_y_step);
        if (mad_zero < 6.0f) {
            return 0;
        }

        // Stage 1: Exact 1px-resolution 4-band column-signature projection across [-max_dx, +max_dx]
        constexpr uint32_t kBands = 4u;
        const uint32_t band_h = std::max<uint32_t>(1u, (y_end - y_start) / kBands);
        const uint32_t band_step = std::max<uint32_t>(2u, band_h / 12u);
        std::vector<uint8_t> sig_prev(static_cast<size_t>(rw) * kBands, 0u);
        std::vector<uint8_t> sig_curr(static_cast<size_t>(rw) * kBands, 0u);
        for (uint32_t col = 0; col < rw; ++col) {
            const size_t xoff = static_cast<size_t>(rx + col) * 4u;
            for (uint32_t b = 0; b < kBands; ++b) {
                const uint32_t by0 = y_start + b * band_h;
                const uint32_t by1 = (b + 1u == kBands) ? y_end : std::min(y_end, by0 + band_h);
                uint32_t sp = 0;
                uint32_t sc = 0;
                uint32_t cnt = 0;
                for (uint32_t y = by0; y < by1; y += band_step) {
                    const size_t off = static_cast<size_t>(y) * stride_bytes + xoff;
                    sp += static_cast<uint32_t>((static_cast<int>(prev_bgra[off]) +
                                                 static_cast<int>(prev_bgra[off + 1]) * 2 +
                                                 static_cast<int>(prev_bgra[off + 2])) >> 2);
                    sc += static_cast<uint32_t>((static_cast<int>(curr_bgra[off]) +
                                                 static_cast<int>(curr_bgra[off + 1]) * 2 +
                                                 static_cast<int>(curr_bgra[off + 2])) >> 2);
                    ++cnt;
                }
                const size_t idx = static_cast<size_t>(col) * kBands + b;
                sig_prev[idx] = (cnt > 0) ? static_cast<uint8_t>(sp / cnt) : 0u;
                sig_curr[idx] = (cnt > 0) ? static_cast<uint8_t>(sc / cnt) : 0u;
            }
        }

        constexpr int kTopK = 4;
        std::array<int, kTopK> top_dx{};
        std::array<float, kTopK> top_sig_mad{};
        top_sig_mad.fill(255.0f);

        constexpr uint32_t kSigCols = 24u;
        for (int dx = -max_dx; dx <= max_dx; ++dx) {
            if (std::abs(dx) < kMinScrollShiftPx) continue;
            const uint32_t x_lo = (dx < 0) ? static_cast<uint32_t>(-dx) : 0u;
            const uint32_t x_hi = (dx > 0) ? (rw - static_cast<uint32_t>(dx)) : rw;
            const uint32_t span = (x_hi > x_lo) ? (x_hi - x_lo) : 0u;
            if (span < 24u) continue;
            const uint32_t margin = std::min<uint32_t>(span / 10u, 24u);
            const uint32_t sx0 = x_lo + margin;
            const uint32_t sx1 = x_hi - margin;
            if (sx1 <= sx0 + 8u) continue;

            uint32_t sum_abs = 0;
            const uint32_t sspan = sx1 - sx0;
            for (uint32_t c = 0; c < kSigCols; ++c) {
                const uint32_t cx = sx0 + (c * sspan) / kSigCols;
                const uint32_t px = static_cast<uint32_t>(static_cast<int>(cx) + dx);
                const size_t coff = static_cast<size_t>(cx) * kBands;
                const size_t poff = static_cast<size_t>(px) * kBands;
                for (uint32_t b = 0; b < kBands; ++b) {
                    sum_abs += static_cast<uint32_t>(std::abs(
                        static_cast<int>(sig_curr[coff + b]) - static_cast<int>(sig_prev[poff + b])));
                }
            }
            const float smad = static_cast<float>(sum_abs) / static_cast<float>(kSigCols * kBands);
            if (smad < top_sig_mad[kTopK - 1]) {
                int ins = kTopK - 1;
                while (ins > 0 && smad < top_sig_mad[ins - 1]) {
                    top_sig_mad[ins] = top_sig_mad[ins - 1];
                    top_dx[ins] = top_dx[ins - 1];
                    --ins;
                }
                top_sig_mad[ins] = smad;
                top_dx[ins] = dx;
            }
        }

        int best_dx = 0;
        float best_mad = 255.0f;
        for (int k = 0; k < kTopK; ++k) {
            if (top_dx[k] == 0 || top_sig_mad[k] > 18.0f) continue;
            for (int delta = -1; delta <= 1; ++delta) {
                const int cand = top_dx[k] + delta;
                if (std::abs(cand) < kMinScrollShiftPx || std::abs(cand) > max_dx) continue;
                const float mad = compute_mad(cand, fine_y_step);
                if (mad < best_mad) {
                    best_mad = mad;
                    best_dx = cand;
                }
            }
        }

        if (best_dx == 0 || best_mad > 3.8f || best_mad > mad_zero * 0.25f) {
            return 0;
        }
        return best_dx;
    }

    // Tightens `dirty_bounds` by trimming stationary sticky headers, footers, sidebars,
    // and scrollbars so fixed UI chrome NEVER wobbles during text scroll glide.
    static ScrollRegion RefineScrollRegion(const uint8_t* prev_bgra,
                                           const uint8_t* curr_bgra,
                                           uint32_t fb_w,
                                           uint32_t fb_h,
                                           uint32_t stride_bytes,
                                           const ScrollRegion& bounds,
                                           int dx,
                                           int dy) noexcept {
        if (!prev_bgra || !curr_bgra || (dx == 0 && dy == 0)) {
            return bounds;
        }
        const uint32_t rx = std::min(bounds.x, fb_w);
        const uint32_t ry = std::min(bounds.y, fb_h);
        const uint32_t rw = std::min(bounds.w, fb_w - rx);
        const uint32_t rh = std::min(bounds.h, fb_h - ry);
        if (rw < kMinRegionWidth || rh < kMinRegionHeight) {
            return bounds;
        }

        auto luma_at = [&](const uint8_t* fb, uint32_t x, uint32_t y) noexcept -> int {
            const size_t off = static_cast<size_t>(y) * stride_bytes + static_cast<size_t>(x) * 4u;
            return (static_cast<int>(fb[off]) +
                    static_cast<int>(fb[off + 1]) * 2 +
                    static_cast<int>(fb[off + 2])) >> 2;
        };

        // Helper: returns true if edge row `y` (inside [probe_x0, probe_x1)) is unchanged between frames
        // (covers both textured sticky headers/footers and static solid chrome margins).
        const uint32_t probe_x0 = rx + rw / 6u;
        const uint32_t probe_x1 = rx + rw - rw / 6u;
        const uint32_t x_step = std::max<uint32_t>(4u, (probe_x1 - probe_x0) / 32u);
        auto is_row_stationary = [&](uint32_t y) noexcept -> bool {
            uint64_t diff_static = 0;
            uint64_t n = 0;
            for (uint32_t x = probe_x0; x < probe_x1; x += x_step) {
                diff_static += static_cast<uint64_t>(std::abs(luma_at(curr_bgra, x, y) - luma_at(prev_bgra, x, y)));
                ++n;
            }
            if (n == 0) return false;
            return (static_cast<float>(diff_static) / static_cast<float>(n)) <= 1.8f;
        };

        uint32_t top = ry;
        uint32_t bottom = ry + rh;
        const uint32_t max_trim_y = rh / 3u;
        // Trim sticky header rows from top (in 2px steps for speed)
        for (uint32_t step = 0; step + 2u < max_trim_y && top + kMinRegionHeight < bottom; step += 2u) {
            if (is_row_stationary(top)) {
                top += 2u;
            } else {
                break;
            }
        }
        // Trim stationary status bar / footer rows from bottom
        for (uint32_t step = 0; step + 2u < max_trim_y && top + kMinRegionHeight < bottom; step += 2u) {
            if (is_row_stationary(bottom - 1u)) {
                bottom -= 2u;
            } else {
                break;
            }
        }

        // Trim stationary left sidebar / right scrollbar columns (both textured and solid chrome)
        const uint32_t probe_y0 = top + (bottom - top) / 6u;
        const uint32_t probe_y1 = bottom - (bottom - top) / 6u;
        const uint32_t y_step = std::max<uint32_t>(4u, (probe_y1 - probe_y0) / 32u);
        auto is_col_stationary = [&](uint32_t x) noexcept -> bool {
            uint64_t diff_static = 0;
            uint64_t n = 0;
            for (uint32_t y = probe_y0; y < probe_y1; y += y_step) {
                diff_static += static_cast<uint64_t>(std::abs(luma_at(curr_bgra, x, y) - luma_at(prev_bgra, x, y)));
                ++n;
            }
            if (n == 0) return false;
            return (static_cast<float>(diff_static) / static_cast<float>(n)) <= 1.8f;
        };

        uint32_t left = rx;
        uint32_t right = rx + rw;
        const uint32_t max_trim_x = rw / 3u;
        for (uint32_t step = 0; step + 2u < max_trim_x && left + kMinRegionWidth < right; step += 2u) {
            if (is_col_stationary(left)) {
                left += 2u;
            } else {
                break;
            }
        }
        for (uint32_t step = 0; step + 2u < max_trim_x && left + kMinRegionWidth < right; step += 2u) {
            if (is_col_stationary(right - 1u)) {
                right -= 2u;
            } else {
                break;
            }
        }

        if (right > left + kMinRegionWidth && bottom > top + kMinRegionHeight) {
            return ScrollRegion{left, top, right - left, bottom - top};
        }
        return ScrollRegion{rx, ry, rw, rh};
    }

    // Processes an incoming framebuffer update. Returns true if smooth scroll interpolation activated.
    bool OnFrameUpdated(uint64_t now_ms,
                        const uint8_t* prev_bgra,
                        const uint8_t* curr_bgra,
                        uint32_t fb_w,
                        uint32_t fb_h,
                        uint32_t stride_bytes,
                        const ScrollRegion& dirty_bounds) noexcept {
        if (!IsWheelActive(now_ms)) {
            if (dirty_bounds.w >= kMinRegionWidth && dirty_bounds.h >= kMinRegionHeight) {
                ResetAnimation();
            }
            return false;
        }

        Advance(now_ms);

        int dx = 0;
        int dy = 0;
        if (prefer_horizontal_) {
            dx = DetectHorizontalTranslation(prev_bgra, curr_bgra, fb_w, fb_h, stride_bytes, dirty_bounds);
            if (dx == 0) {
                dy = DetectVerticalTranslation(prev_bgra, curr_bgra, fb_w, fb_h, stride_bytes, dirty_bounds);
            }
        } else {
            dy = DetectVerticalTranslation(prev_bgra, curr_bgra, fb_w, fb_h, stride_bytes, dirty_bounds);
            if (dy == 0) {
                dx = DetectHorizontalTranslation(prev_bgra, curr_bgra, fb_w, fb_h, stride_bytes, dirty_bounds);
            }
        }

        if (dx == 0 && dy == 0) {
            if (dirty_bounds.w >= kMinRegionWidth && dirty_bounds.h >= kMinRegionHeight) {
                ResetAnimation();
            }
            return false;
        }

        // Update live inter-frame scroll arrival interval EMA for velocity-matched gliding
        if (has_last_scroll_frame_ && now_ms > last_scroll_frame_ms_) {
            const float raw_dt = static_cast<float>(now_ms - last_scroll_frame_ms_);
            if (raw_dt >= 8.0f && raw_dt <= 240.0f) {
                const float clamped_dt = std::clamp(raw_dt, kMinIntervalMs, kMaxIntervalMs);
                ema_interval_ms_ = ema_interval_ms_ * 0.65f + clamped_dt * 0.35f;
            }
        }
        has_last_scroll_frame_ = true;
        last_scroll_frame_ms_ = now_ms;

        const ScrollRegion tightened = RefineScrollRegion(
            prev_bgra, curr_bgra, fb_w, fb_h, stride_bytes, dirty_bounds, dx, dy);

        float next_ox = static_cast<float>(dx);
        float next_oy = static_cast<float>(dy);
        const bool was_active = state_.active;
        if (was_active) {
            // Reversal resets residual opposite-direction offset cleanly for snappy responsiveness
            if ((state_.offset_x * next_ox) < 0.0f) {
                vel_x_ = 0.0f;
            } else {
                next_ox += state_.offset_x;
            }
            if ((state_.offset_y * next_oy) < 0.0f) {
                vel_y_ = 0.0f;
            } else {
                next_oy += state_.offset_y;
            }
            next_ox = std::clamp(next_ox, -static_cast<float>(kMaxScrollShiftPx), static_cast<float>(kMaxScrollShiftPx));
            next_oy = std::clamp(next_oy, -static_cast<float>(kMaxScrollShiftPx), static_cast<float>(kMaxScrollShiftPx));
        } else {
            // Seed initial velocity to true scroll speed (-d / interval) instead of 0 or 2.3x spike,
            // so the very first frame begins gliding smoothly at steady speed.
            const float seed_interval = std::max(24.0f, ema_interval_ms_);
            vel_x_ = -next_ox / seed_interval;
            vel_y_ = -next_oy / seed_interval;
        }

        state_.active = true;
        state_.has_prev_composite = true;
        state_.region = tightened;
        state_.offset_x = next_ox;
        state_.offset_y = next_oy;
        state_.last_dx = dx;
        state_.last_dy = dy;
        last_tick_ms_ = now_ms;
        return true;
    }

    // Advances the interval-matched critically-damped spring glide (zero overshoot, zero velocity spike).
    // Returns true while still animating (caller should redraw).
    bool Advance(uint64_t now_ms) noexcept {
        if (!state_.active) {
            return false;
        }
        if (now_ms > last_tick_ms_) {
            const float total_dt = static_cast<float>(std::min<uint64_t>(now_ms - last_tick_ms_, 100u));
            last_tick_ms_ = now_ms;

            // Adaptive natural time constant scaled to live RFB frame arrival cadence
            const float tau_ms = std::clamp(ema_interval_ms_ * 0.85f, 30.0f, 76.0f);
            const float omega = 2.0f / tau_ms;  // Critically-damped natural frequency

            // Exact closed-form critically-damped spring step (unconditionally stable, frame-rate independent)
            const float exp_term = std::exp(-omega * total_dt);
            auto step_axis = [&](float& pos, float& vel) noexcept {
                const float c1 = pos;
                const float c2 = vel + omega * pos;
                const float next_pos = (c1 + c2 * total_dt) * exp_term;
                const float next_vel = (c2 - omega * (c1 + c2 * total_dt)) * exp_term;
                // Guarantee zero overshoot past 0
                if ((pos > 0.0f && next_pos < 0.0f) || (pos < 0.0f && next_pos > 0.0f)) {
                    pos = 0.0f;
                    vel = 0.0f;
                } else {
                    pos = next_pos;
                    vel = next_vel;
                }
            };

            step_axis(state_.offset_x, vel_x_);
            step_axis(state_.offset_y, vel_y_);
        }

        if (std::fabs(state_.offset_x) < kSettleThresholdPx &&
            std::fabs(state_.offset_y) < kSettleThresholdPx) {
            state_.active = false;
            state_.has_prev_composite = false;
            state_.offset_x = 0.0f;
            state_.offset_y = 0.0f;
            state_.last_dx = 0;
            state_.last_dy = 0;
            vel_x_ = 0.0f;
            vel_y_ = 0.0f;
            return false;
        }
        return true;
    }

    void ResetAnimation() noexcept {
        state_.active = false;
        state_.has_prev_composite = false;
        state_.offset_x = 0.0f;
        state_.offset_y = 0.0f;
        state_.last_dx = 0;
        state_.last_dy = 0;
        vel_x_ = 0.0f;
        vel_y_ = 0.0f;
    }

    void Reset() noexcept {
        ResetAnimation();
        has_wheel_ = false;
        prefer_horizontal_ = false;
        last_wheel_ms_ = 0;
        last_tick_ms_ = 0;
        has_last_scroll_frame_ = false;
        last_scroll_frame_ms_ = 0;
        ema_interval_ms_ = kDefaultIntervalMs;
    }

    const ScrollVisualState& state() const noexcept { return state_; }
    bool IsAnimating() const noexcept { return state_.active; }
    float ema_interval_ms() const noexcept { return ema_interval_ms_; }

private:
    bool has_wheel_ = false;
    bool prefer_horizontal_ = false;
    uint64_t last_wheel_ms_ = 0;
    uint64_t last_tick_ms_ = 0;
    bool has_last_scroll_frame_ = false;
    uint64_t last_scroll_frame_ms_ = 0;
    float ema_interval_ms_ = kDefaultIntervalMs;
    float vel_x_ = 0.0f;
    float vel_y_ = 0.0f;
    ScrollVisualState state_{};
};

}  // namespace mac_mirror
