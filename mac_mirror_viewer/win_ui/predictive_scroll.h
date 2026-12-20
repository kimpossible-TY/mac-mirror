#pragma once

#include "scroll_smoother.h"
#include "document_tiles.h"

namespace mac_mirror {

enum class WheelSource { RfbSteps, HelperPixels };

struct WheelObservation {
    uint32_t app = 0;
    int source = 0, units = 0, dy = 0, latency = 0;
};

// Online calibration for the current connection. Tiles live only in volatile memory.
// Each profile estimates framebuffer pixels per *sent* input unit, not per raw
// Windows detent. This keeps the OS scroll multiplier and wheel acceleration
// out of the model. Only the existing rigid translation detector supplies labels.
class ScrollController {
public:
    explicit ScrollController(bool predictive = true) noexcept : enabled_(predictive) {}

    void Reset() noexcept {
        *this = ScrollController(enabled_);
    }

    void SetEnabled(bool enabled) noexcept {
        if (enabled_ != enabled) *this = ScrollController(enabled);
    }

    // The optional helper sends a session-local number, never an application name.
    bool SetContext(uint32_t app, bool secure, uint32_t step = 0, uint32_t pixel = 0,
                    uint32_t window = 0, uint64_t epoch = 0) noexcept {
        step_gain_ = app && !secure ? step / 1000.f : 0;
        pixel_gain_ = app && !secure ? pixel / 1000.f : 0;
        if (app == app_ && secure == secure_ && window == window_ && epoch == epoch_) return false;
        if (epoch != epoch_) profiles_ = {};
        motion_.Reset();
        epoch_ = epoch;
        window_ = window;
        feedback_ = {};
        tiles_.Reset();
        app_ = app;
        secure_ = secure;
        return CancelPrediction();
    }

    WheelObservation TakeFeedback() noexcept {
        const auto result = feedback_;
        feedback_ = {};
        return result;
    }
    const DocumentTiles::Edge& edge() const noexcept { return edge_; }
    void InvalidateDocument() noexcept { tiles_.Reset(); edge_ = {}; }

    bool CancelPrediction() noexcept {
        const bool redraw = preview_.active;
        pending_ = {};
        preview_ = {};
        edge_ = {};
        return redraw;
    }

    void NotifyScrollInput(uint64_t now) noexcept {
        InvalidateDocument();
        CancelPrediction();
        motion_.NotifyScrollInput(now);
    }

    void NotifyHorizontalWheel(uint64_t now, int units) noexcept {
        InvalidateDocument();
        CancelPrediction();
        motion_.NotifyHorizontalWheel(now, units);
    }

    void NotifyVerticalWheel(uint64_t now, int units, WheelSource source,
                             uint32_t x, uint32_t y, const uint8_t* bgra,
                             uint32_t w, uint32_t h, uint32_t stride) noexcept {
        if (!units) return;
        motion_.NotifyVerticalWheel(now, units);
        if (!enabled_ || secure_ || motion_.high_fps_bypass() || !bgra ||
            x >= w || y >= h || stride < w * 4u || w < 160 || h < 120 ||
            units < -4096 || units > 4096) {
            CancelPrediction();
            return;
        }

        // A uniform local paper color lets us hide missing rows without
        // stretching a glyph. It also separates light/dark views on legacy RFB.
        uint32_t rgb = 0;
        if (!PaperColor(bgra, stride, w, h, x, y, &rgb)) {
            CancelPrediction();
            return;
        }
        const Key key{app_, window_, rgb & 0xf8f8f8u, source, w, h};
        if (pending_.units && now >= pending_.at && now - pending_.at <= kMaxAgeMs) {
            // There are no per-wheel acknowledgements. Keep at most one bounded
            // preview, never divide an ambiguous partial frame by a whole burst.
            if (key == pending_.key && (units > 0) == (pending_.units > 0) &&
                (!preview_.active || Contains(preview_.region, x, y))) {
                pending_.burst = true;
                return;
            }
            CancelPrediction();
            return;
        }
        CancelPrediction();
        pending_ = {key, now, units, x, y, false};
        Profile* profile = Find(key, x, y);
        // A prior can shorten calibration, but cannot supply a scrollable region
        // or override a fresh observation from a different zoom or device.
        const float prior = source == WheelSource::RfbSteps ? step_gain_ : pixel_gain_;
        const bool warm = profile && prior > 0 && std::fabs(profile->gain-prior) <= 0.15f * prior;
        if (!profile || (profile->samples < 3 && !warm) || motion_.IsAnimating() ||
            profile->latency < 28 || now < profile->last || now - profile->last > 120000 ||
            std::abs(units) > 2 * profile->magnitude) return;

        const auto& region = profile->region;
        const float estimate = -units * profile->gain;
        const float cap = std::min(48.0f, region.h / 14.0f);
        const int lead = static_cast<int>(std::round(std::clamp(estimate * 0.55f, -cap, cap)));
        if (std::abs(lead) < 2) return;
        pending_.estimate = estimate;
        pending_.lead = lead;
        pending_.ramp = std::clamp(profile->latency * 0.4f, 40.0f, 110.0f);
        pending_.hold = static_cast<uint64_t>(std::clamp(profile->latency * 2 + 100, 250.0f, 1100.0f));
        preview_.active = preview_.preview = true;
        preview_.region = region;
        preview_.edge_rgb = rgb;
        if (window_ && epoch_) edge_ = tiles_.Lookup(now,region,lead);
        Advance(now);
    }

    bool OnFrameUpdated(uint64_t now, const uint8_t* prev, const uint8_t* curr,
                        uint32_t w, uint32_t h, uint32_t stride, const ScrollRegion& dirty) noexcept {
        compensated_ = false;
        const auto prior = pending_.key.source==WheelSource::RfbSteps ? step_gain_ : pixel_gain_;
        const int hint = (window_ && epoch_ && !pending_.burst && pending_.units && now>=pending_.at &&
                          now-pending_.at<=kMaxAgeMs && pending_.key.w==w && pending_.key.h==h) ?
                             int(std::round(-pending_.units*prior)) : 0;
        const bool moved = motion_.OnFrameUpdated(now, prev, curr, w, h, stride, dirty, pending_.units != 0,hint);
        if (!pending_.units) {
            InvalidateDocument();
            return moved;
        }
        if (motion_.high_fps_bypass() || now < pending_.at || now - pending_.at > kMaxAgeMs ||
            pending_.key.w != w || pending_.key.h != h) {
            InvalidateDocument();
            CancelPrediction();
            return moved;
        }
        if (!moved && (dirty.w < ScrollMotionInterpolator::kMinRegionWidth ||
                       dirty.h < ScrollMotionInterpolator::kMinRegionHeight)) {
            InvalidateDocument();
            return false;  // A caret blink is not a reply to a wheel.
        }

        Profile* profile = Find(pending_.key, pending_.x, pending_.y);
        const auto& actual = motion_.state();
        const int dy = actual.last_dy;
        const bool match = moved && dy && (dy > 0) != (pending_.units > 0) &&
                           Contains(actual.region, pending_.x, pending_.y);
        if (match && !actual.last_dx && !pending_.burst && window_ && epoch_)
            tiles_.Observe(now,prev,curr,w,h,stride,actual.region,dy);
        else
            InvalidateDocument();
        if (match) {
            // A render tick may race a frame upload. Only subtract the last
            // successful presentation, never the next (still undrawn) offset.
            if (pending_.presented && Similar(preview_.region, actual.region)) {
                motion_.CreditVerticalPreview(pending_.presented, preview_.edge_rgb);
                compensated_ = true;
            }
            if (!pending_.burst) {
                if (app_ && !secure_ && now > pending_.at) {
                    feedback_ = {app_, static_cast<int>(pending_.key.source), pending_.units,
                                 dy, static_cast<int>(now-pending_.at)};
                }
                if (!profile) profile = Allocate();
                const float gain = -static_cast<float>(dy) / pending_.units;
                const float latency = static_cast<float>(now - pending_.at);
                const bool stable = profile->samples && now >= profile->last && now - profile->last <= 120000 &&
                    Similar(profile->region, actual.region) &&
                    std::fabs(gain - profile->gain) <= 0.25f * profile->gain;
                const float alpha = stable ? 0.25f : 1.0f;
                profile->key = pending_.key;
                profile->region = actual.region;
                profile->gain += alpha * (gain - profile->gain);
                profile->latency += alpha * (latency - profile->latency);
                profile->magnitude = std::abs(pending_.units);
                profile->samples = stable ? std::min(32, profile->samples + 1) : 1;
                profile->last = now;
            }
        } else if (profile) {
            // Boundary, reversed direction, app change, content reflow or zoom.
            *profile = {};
        }
        CancelPrediction();
        return moved;
    }

    // Return true for the last redraw too, so no fractional offset or exposed
    // edge can remain on screen when the connection goes idle.
    bool Advance(uint64_t now) noexcept {
        const bool was_moving = motion_.IsAnimating();
        motion_.Advance(now);
        if (!pending_.units) return was_moving;
        if (now < pending_.at) return CancelPrediction() || was_moving;
        const uint64_t age = now - pending_.at;
        if (age > kMaxAgeMs || (preview_.active && age >= pending_.hold + kReturnMs)) {
            if (auto* profile = Find(pending_.key, pending_.x, pending_.y)) *profile = {};
            return CancelPrediction() || was_moving;
        }
        if (!preview_.active) return was_moving;
        // Small initial step on the input tick. Ease out, hold while waiting,
        // then glide back if the server never scrolls (e.g. end of document).
        const float u = std::min(1.0f, (static_cast<float>(age) + 6.0f) / pending_.ramp);
        float fraction = 1.0f - (1.0f-u)*(1.0f-u)*(1.0f-u);
        if (age > pending_.hold) {
            const float t = static_cast<float>(age - pending_.hold) / kReturnMs;
            fraction = 1.0f - t*t*(3.0f - 2.0f*t);
        }
        const float old = preview_.offset_y;
        preview_.offset_y = -std::round(pending_.lead * fraction);
        return old != preview_.offset_y || was_moving;
    }

    const ScrollVisualState& state() const noexcept {
        return preview_.active ? preview_ : motion_.state();
    }
    bool IsAnimating() const noexcept { return preview_.active || motion_.IsAnimating(); }
    void OnPresented() noexcept {
        if (preview_.active) pending_.presented = shown_pixels();
    }
    bool BlocksFrameGen() const noexcept { return compensated_ || preview_.active; }
    int shown_pixels() const noexcept { return -static_cast<int>(preview_.offset_y); }
    float estimate_pixels() const noexcept { return pending_.estimate; }

private:
    static constexpr uint64_t kMaxAgeMs = ScrollMotionInterpolator::kWheelActiveWindowMs;
    static constexpr uint64_t kReturnMs = 100;
    struct Key {
        uint32_t app, window, paper;
        WheelSource source;
        uint32_t w, h;
        bool operator==(const Key& r) const noexcept {
            return app == r.app && window == r.window && paper == r.paper &&
                   source == r.source && w == r.w && h == r.h;
        }
    };
    struct Profile {
        Key key{};
        ScrollRegion region{};
        float gain = 0, latency = 0;
        int magnitude = 0, samples = 0;
        uint64_t last = 0;
    };
    struct Pending {
        Key key{};
        uint64_t at = 0;
        int units = 0;
        uint32_t x = 0, y = 0;
        bool burst = false;
        float estimate = 0;
        int lead = 0;
        float ramp = 0;
        uint64_t hold = 0;
        int presented = 0;
    };

    static bool Contains(const ScrollRegion& r, uint32_t x, uint32_t y) noexcept {
        return x >= r.x && y >= r.y && x - r.x < r.w && y - r.y < r.h;
    }
    static bool Similar(const ScrollRegion& a, const ScrollRegion& b) noexcept {
        const uint32_t x = std::max(a.x, b.x), y = std::max(a.y, b.y);
        const uint32_t right = std::min(a.x+a.w, b.x+b.w), bottom = std::min(a.y+a.h, b.y+b.h);
        return right > x && bottom > y && (right-x)*4 >= 3*std::max(a.w,b.w) &&
               (bottom-y)*4 >= 3*std::max(a.h,b.h);
    }

    static bool PaperColor(const uint8_t* pixels, uint32_t stride, uint32_t w, uint32_t h,
                           uint32_t x, uint32_t y, uint32_t* color) noexcept {
        // Median of a small, fixed grid plus a majority check rejects photos.
        std::array<uint32_t, 81> grid{};
        size_t n = 0;
        x = std::clamp(x, 52u, w-53u);
        y = std::clamp(y, 44u, h-45u);
        for (unsigned row = 0; row < 9; ++row) {
            const uint8_t* line = pixels + size_t(y - 44 + row*11) * stride;
            for (unsigned col = 0; col < 9; ++col) {
                const uint8_t* p = line + size_t(x - 52 + col*13) * 4;
                grid[n++] = (uint32_t(p[2]) << 16) | (uint32_t(p[1]) << 8) | p[0];
            }
        }
        std::nth_element(grid.begin(), grid.begin()+40, grid.end());
        *color = grid[40];
        return std::count(grid.begin(), grid.end(), *color) > 40;
    }
    Profile* Find(const Key& key, uint32_t x, uint32_t y) noexcept {
        for (auto& p : profiles_) {
            if (p.samples && p.key == key && Contains(p.region, x, y)) return &p;
        }
        return nullptr;
    }
    Profile* Allocate() noexcept {
        return &*std::min_element(profiles_.begin(), profiles_.end(),
            [](const Profile& a, const Profile& b) { return a.last < b.last; });
    }

    bool enabled_;
    bool compensated_ = false;
    bool secure_ = false;
    uint32_t app_ = 0;
    uint32_t window_ = 0;
    uint64_t epoch_ = 0;
    float step_gain_ = 0, pixel_gain_ = 0;
    WheelObservation feedback_{};
    DocumentTiles tiles_;
    DocumentTiles::Edge edge_;
    ScrollMotionInterpolator motion_;
    ScrollVisualState preview_{};
    Pending pending_{};
    std::array<Profile, 16> profiles_{};
};

} // namespace mac_mirror
