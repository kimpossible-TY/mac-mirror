#pragma once

#include "../core_client/text_helper_client.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <utility>

namespace mac_mirror {

// Coordinates are framebuffer pixels. The helper numbers are meaningful only
// within a single connection. No application titles or executable names.
struct AppWindow {
    uint32_t app = 0, window = 0;
    uint64_t epoch = 0;
    Rect bounds{};
    uint32_t prior = 0;  // Hint, never part of the window identity.
    uint32_t visible_prior = 0;
    bool operator==(const AppWindow& b) const noexcept {
        return app == b.app && window == b.window && epoch == b.epoch &&
               bounds.x == b.bounds.x && bounds.y == b.bounds.y &&
               bounds.w == b.bounds.w && bounds.h == b.bounds.h;
    }
    bool contains(uint32_t x, uint32_t y) const noexcept {
        return x >= bounds.x && y >= bounds.y && x-bounds.x < bounds.w && y-bounds.y < bounds.h;
    }
    uint64_t bytes() const noexcept { return uint64_t(bounds.w) * bounds.h * 4; }
};

// Only cache a fully visible window in the selected display. Reject uncertain
// geometry instead of silently capturing another monitor or the whole desktop.
inline AppWindow FocusedWindow(const RemoteTextContext& c, uint32_t w, uint32_t h, Rect crop = {}) {
    if (!c.connected || !c.connection_epoch || !c.ax_trusted || c.secure || !c.scroll_context ||
        !c.switch_window || !w || !h || w > 65535 || h > 65535) return {};
    double dx = c.desktop_x, dy = c.desktop_y, dw = c.desktop_w, dh = c.desktop_h;
    Rect screen{0,0,static_cast<uint16_t>(w),static_cast<uint16_t>(h)};
    if (c.displays.size() > 1) {
        const auto it = std::find_if(c.displays.begin(), c.displays.end(),
                                     [](const RemoteDisplayInfo& d) { return d.is_main; });
        if (it == c.displays.end() || !ComputeDisplayFramebufferRect(c, it-c.displays.begin(), w, h, &screen))
            return {};
        dx = it->x; dy = it->y; dw = it->w; dh = it->h;
    }
    const double x = c.switch_x-dx, y = c.switch_y-dy;
    if (!(dw > 0 && dh > 0 && std::isfinite(dw) && std::isfinite(dh) &&
          x >= 0 && y >= 0 && c.switch_w > 0 && c.switch_h > 0 &&
          x+c.switch_w <= dw && y+c.switch_h <= dh)) return {};
    const int l = screen.x + int(std::ceil(x*screen.w/dw));
    const int t = screen.y + int(std::ceil(y*screen.h/dh));
    const int r = screen.x + int(std::floor((x+c.switch_w)*screen.w/dw));
    const int b = screen.y + int(std::floor((y+c.switch_h)*screen.h/dh));
    if (r-l < 160 || b-t < 100 || (crop.w && crop.h &&
        (l < crop.x || t < crop.y || r > crop.x+crop.w || b > crop.y+crop.h))) return {};
    return {c.scroll_context, c.switch_window, c.connection_epoch,
            {uint16_t(l),uint16_t(t),uint16_t(r-l),uint16_t(b-t)}, c.learning ? c.switch_prior : 0u,
            c.learning ? c.visible_prior : 0u};
}

enum class SwitchIntent { CommandTab, ReverseTab, OutsideClick };

// Bounded online transition counts. In A-B-A-C-A, the app before A resolves
// ambiguity. Fall back to one-step history only if we have too little context.
class AppTransitions {
public:
    uint32_t Predict(uint32_t previous, uint32_t from, SwitchIntent kind) const noexcept {
        if (!from) return 0;
        for (int depth = previous ? 2 : 1; depth; --depth) {
            size_t votes = 0, total = 0;
            uint32_t best = 0;
            for (const auto& e : events_) {
                if (e.from != from || e.kind != kind || (depth == 2 && e.previous != previous)) continue;
                ++total;
                const auto count = static_cast<size_t>(std::count_if(events_.begin(),events_.end(),
                    [&](const Event& v) { return v.from == from && v.kind == kind && v.to == e.to &&
                                                (depth == 1 || v.previous == previous); }));
                if (count > votes) { best = e.to; votes = count; }
            }
            if (total >= 2) return votes*4 >= total*3 ? best : 0;
        }
        return 0;
    }
    void Learn(uint32_t previous, uint32_t from, uint32_t to, SwitchIntent kind) noexcept {
        if (!from || !to || from == to) return;
        events_[cursor_] = {previous,from,to,kind};
        cursor_ = (cursor_+1)%events_.size();
    }
private:
    struct Event { uint32_t previous = 0, from = 0, to = 0; SwitchIntent kind{}; };
    std::array<Event,32> events_{};
    size_t cursor_ = 0;
};

// Bitmap is an owning D2D bitmap handle in the viewer. This type never mutates
// the RFB decoder, input routing or the live texture. All calls run on the UI thread.
template<class Bitmap>
class AppSwitchCache {
public:
    static constexpr size_t kSlots = 6;
    static constexpr uint64_t kBudget = 96ull*1024*1024;
    static constexpr uint64_t kLifetime = 30000;
    static constexpr uint64_t kWait = 1800;
    static constexpr uint64_t kPreview = 650;

    explicit AppSwitchCache(bool enabled = true) : enabled_(enabled) {}
    bool enabled() const { return enabled_; }
    void SetEnabled(bool on) { if (enabled_ != on) *this = AppSwitchCache(on); }
    void Reset() { *this = AppSwitchCache(enabled_); }
    bool Cancel() {
        const bool visible = preview_ != kSlots;
        preview_ = kSlots;
        pending_ = {};
        fetching_ = {};
        return visible;
    }
    bool waiting() const { return pending_.active || preview_ != kSlots; }
    const AppWindow& current() const { return current_; }
    uint32_t predicted() const { return pending_.prediction; }
    bool visible() const { return preview_ != kSlots; }
    void OnPixels(uint64_t generation) {
        if (generation == generation_) return;
        generation_ = generation;
        bypass_ = visible();
        preview_ = kSlots;
        have_frame_ = true;
    }
    bool blocks_interpolation() const { return visible() || bypass_; }
    const Bitmap& image() const { return slots_[preview_].bitmap; }
    uint64_t bytes() const {
        uint64_t total = 0;
        for (const auto& e : slots_) total += e.view.bytes();
        return total;
    }

    // Observe the latest helper identity *and* decoded generation before drawing.
    // If pixels win the race we can still learn, but must not cover them later.
    bool Observe(AppWindow next, uint64_t now, uint64_t generation) {
        if (!enabled_) return false;
        const bool before = visible();
        if (!next.app || !next.window || !next.epoch || !generation ||
            (current_.app && current_.epoch != next.epoch) || now < last_time_) {
            if (current_.app) Reset();
            return before;
        }
        last_time_ = now;
        OnPixels(generation);
        if (visible() && now >= until_) preview_ = kSlots;
        if (pending_.active && now-pending_.start >= kWait) pending_ = {};
        for (auto& e : slots_) {
            if (e.view.app && now-e.captured >= kLifetime) {
                if (visible() && &e == &slots_[preview_]) preview_ = kSlots;
                e = {};
            }
        }
        if (current_ == next) {
            current_.prior = next.prior;
            current_.visible_prior = next.visible_prior;
            if (fetching_.window != next.visible_prior || fetching_.app != next.prior ||
                now-started_ >= 2500) fetching_ = {};
            return before != visible();
        }

        preview_ = kSlots;
        fetching_ = {};
        const bool switched = current_.app && next.app != current_.app;
        if (switched && pending_.active && pending_.committed) {
            model_.Learn(previous_, current_.app, next.app, pending_.kind);
            if (pending_.prediction == next.app && generation == pending_.generation) {
                auto* hit = Find(next.app);
                if (hit && hit->view == next) {
                    preview_ = static_cast<size_t>(hit-slots_.data());
                    until_ = now + kPreview;
                }
            }
        }
        // A different window or a layout change invalidates the old association.
        if (auto* slot = Find(next.app); slot && !(slot->view == next)) *slot = {};
        have_frame_ = !current_.app || (pending_.active && pending_.committed &&
                                       generation != pending_.generation);
        if (switched) previous_ = current_.app;
        current_ = next;
        since_ = now;
        pending_ = {};
        return before || visible();
    }

    // At most one bounded refresh per dwell. Only non-overlapping windows
    // previously observed on this connection are eligible. No new transport.
    Rect Prefetch(uint64_t now) {
        if (!enabled_ || waiting() || !current_.prior || !current_.visible_prior ||
            now < since_+500 || started_ >= since_ || now < started_+3000) return {};
        auto* slot = Find(current_.prior);
        if (!slot || slot->view.window != current_.visible_prior || slot->view.epoch != current_.epoch ||
            slot->view.bytes() > 8u*1024u*1024u) return {};
        auto a = current_.bounds, b = slot->view.bounds;
        if (a.x < b.x+b.w && b.x < a.x+a.w && a.y < b.y+b.h && b.y < a.y+a.h) return {};
        fetching_ = slot->view;
        started_ = now;
        return b;
    }

    template<class Copy>
    bool Refresh(Rect update, uint64_t now, Copy copy) {
        if (!fetching_.app || waiting() || now < started_ || now-started_ >= 2500 ||
            current_.visible_prior != fetching_.window || current_.prior != fetching_.app) return false;
        const auto r = fetching_.bounds;
        if (update.x > r.x || update.y > r.y || update.x+update.w < r.x+r.w ||
            update.y+update.h < r.y+r.h) return false;
        auto* slot = Find(fetching_.app);
        if (!slot || !(slot->view == fetching_)) return false;
        Bitmap image = copy(r);
        fetching_ = {};
        if (!image) return false;
        slot->bitmap = std::move(image);
        slot->captured = now;
        return true;
    }

    template<class Copy>
    void Begin(SwitchIntent intent, uint64_t now, uint64_t generation, Copy copy) {
        Cancel();
        if (!enabled_ || !current_.app || generation_ != generation || now < since_) return;
        // Snapshot only on deliberate switch gestures, before sending the
        // event. Never replace the live pixels with an overlay or a preview.
        const auto cost = current_.bytes();
        if (auto* old = Find(current_.app)) *old = {};
        if (have_frame_ && now-since_ >= 100 && cost && cost <= kBudget) {
            auto oldest = [&]() {
                return std::min_element(slots_.begin(),slots_.end(), [](const Slot& a,const Slot& b) {
                    return a.captured < b.captured;
                });
            };
            while (bytes()+cost > kBudget) {
                auto it = std::min_element(slots_.begin(),slots_.end(), [](const Slot& a,const Slot& b) {
                    if (!a.view.app || !b.view.app) return a.view.app > b.view.app;
                    return a.captured < b.captured;
                });
                *it = {};
            }
            auto slot = oldest();
            *slot = {};
            Bitmap bitmap = copy(current_.bounds);
            if (bitmap) *slot = {current_, now, std::move(bitmap)};
        }
        pending_ = {true, intent == SwitchIntent::OutsideClick, intent, now, generation,
                    model_.Predict(previous_,current_.app,intent)};
        // Warm the first few gestures from durable history. The usual exact
        // helper/window/generation checks still precede any visible preview.
        if (!pending_.prediction && current_.prior && Find(current_.prior))
            pending_.prediction = current_.prior;
    }

    // A Cmd+Tab switch commits when Command is released. Ignore any app
    // switcher frames received while the user was still holding the key.
    void Commit(uint64_t now, uint64_t generation) {
        if (!pending_.active || pending_.committed) return;
        if (now < pending_.start || now-pending_.start >= kWait) { Cancel(); return; }
        pending_.committed = true;
        pending_.generation = generation;
        pending_.start = now;
    }
private:
    struct Slot { AppWindow view{}; uint64_t captured = 0; Bitmap bitmap{}; };
    struct Pending {
        bool active = false, committed = false;
        SwitchIntent kind{};
        uint64_t start = 0, generation = 0;
        uint32_t prediction = 0;
    };
    Slot* Find(uint32_t app) {
        for (auto& s : slots_) if (s.view.app == app) return &s;
        return nullptr;
    }
    bool enabled_ = true, have_frame_ = false, bypass_ = false;
    uint64_t generation_ = 0, since_ = 0, until_ = 0, last_time_ = 0;
    uint32_t previous_ = 0;
    AppWindow current_{};
    AppWindow fetching_{};
    uint64_t started_ = 0;
    AppTransitions model_{};
    Pending pending_{};
    std::array<Slot,kSlots> slots_{};
    size_t preview_ = kSlots;
};

} // namespace mac_mirror
