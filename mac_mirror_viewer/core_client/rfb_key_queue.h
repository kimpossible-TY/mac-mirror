#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <vector>

#include "../include/rfb_session.h"

namespace mac_mirror {

struct KeyWireEvent {
    uint32_t keysym = 0;
    bool down = false;
};

// Strict FIFO RFB keystroke queue with anti-burst pacing and unsent local cancellation.
//
// Why this exists:
// 1. macOS screensharingd + 2-Set Korean IME can drop or reorder rapid 0ms-coalesced TCP bursts
//    (especially BackSpace arriving right after a character key-down or during key rollover).
// 2. Enforcing clean FIFO ordering and ~10-14ms inter-tap spacing eliminates out-of-order
//    BackSpace glitches completely.
// 3. While the Magic Text Overlay is active, holding cancellable character taps briefly (~30ms)
//    allows immediate BackSpace to cancel unsent typos before they ever touch the network,
//    while non-cancellable barriers (Enter/Tab/Esc/arrows/modifiers/shortcuts) immediately
//    release all held items in strict FIFO order.
class RfbKeyQueue {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    static constexpr int kNormalTapSpacingMs    = 10;
    static constexpr int kBusyTapSpacingMs      = 6;
    static constexpr int kBacklogTapSpacingMs   = 4;
    static constexpr int kBackspaceGuardMs      = 14;
    static constexpr int kLangPreSwitchGuardMs  = 24;
    static constexpr int kLangSwitchGuardMs     = 55;
    static constexpr int kDefaultMagicHoldMs    = 32;

    void Clear() {
        queue_.clear();
        has_last_sent_ = false;
        last_sent_was_backspace_ = false;
        last_sent_was_lang_toggle_ = false;
        last_sent_time_ = TimePoint{};
        cancelled_count_ = 0;
        sent_count_ = 0;
    }

    // Enqueues an atomic printable/editing tap (KeyDown + KeyUp sent together cleanly).
    void EnqueueTap(uint32_t keysym,
                    uint32_t group_id,
                    bool cancellable,
                    uint32_t hold_ms,
                    TimePoint now) {
        if (keysym == 0) return;
        const bool is_bs = (keysym == rfb_keysym::kBackSpace);
        if (!cancellable || is_bs) {
            // Any barrier or real BackSpace flushes hold timers on preceding items so they
            // transmit immediately in FIFO order ahead of this item.
            FlushHoldTimers(now);
        }

        QueueItem item{};
        item.keysym = keysym;
        item.is_tap = true;
        item.down = true;
        item.group_id = group_id;
        item.cancellable = cancellable && !is_bs;
        item.release_at = (hold_ms > 0 && item.cancellable)
                              ? (now + std::chrono::milliseconds(hold_ms))
                              : now;
        queue_.push_back(item);
    }

    // Enqueues a raw RFB KeyEvent (modifier press/release, shortcuts, non-text keys).
    // Always acts as a strict FIFO barrier (never cancelled, flushes prior hold timers).
    void EnqueueRaw(uint32_t keysym, bool down, TimePoint now) {
        if (keysym == 0) return;
        FlushHoldTimers(now);

        QueueItem item{};
        item.keysym = keysym;
        item.is_tap = false;
        item.down = down;
        item.group_id = 0;
        item.cancellable = false;
        item.release_at = now;
        queue_.push_back(item);
    }

    // Enqueues a FIFO-ordered macOS input-source toggle barrier.
    // Flushes all preceding held keystrokes so they transmit before the switch,
    // and enforces kLangSwitchGuardMs before the next keystroke so fast typing
    // right after Han/Eng never arrives in the previous language.
    void EnqueueLanguageToggle(TimePoint now) {
        FlushHoldTimers(now);

        QueueItem item{};
        item.is_lang_toggle = true;
        item.release_at = now;
        queue_.push_back(item);
    }

    // Enqueues a non-cancellable FIFO settle delay barrier (e.g., when a just-in-time
    // side-channel clipboard sync was dispatched right before Cmd+V).
    void EnqueueBarrierDelay(uint32_t delay_ms, TimePoint now) {
        if (delay_ms == 0) return;
        FlushHoldTimers(now);

        QueueItem item{};
        item.is_delay_barrier = true;
        item.cancellable = false;
        item.release_at = now + std::chrono::milliseconds(delay_ms);
        queue_.push_back(item);
    }

    // Cancels the tail unsent cancellable tap if it belongs to group_id (with no barrier after it).
    // Returns true if the typo was absorbed locally before hitting the wire!
    bool TryCancelTailInGroup(uint32_t group_id) {
        if (group_id == 0 || queue_.empty()) {
            return false;
        }
        const QueueItem& tail = queue_.back();
        if (!tail.is_tap || !tail.cancellable || tail.group_id != group_id) {
            return false;
        }
        queue_.pop_back();
        ++cancelled_count_;
        return true;
    }

    // Releases all cancellable hold delays immediately (e.g. on focus loss, click, or command key).
    void FlushHoldTimers(TimePoint now) {
        for (auto& item : queue_) {
            if (item.cancellable && item.release_at > now) {
                item.release_at = now;
            }
        }
    }

    // Updates last_sent_time_ once a language toggle (helper or RFB chord) finishes transmitting
    // so kLangSwitchGuardMs is measured from completion rather than dispatch start.
    void MarkLangToggleFinished(TimePoint now) noexcept {
        if (has_last_sent_ && last_sent_was_lang_toggle_ && now > last_sent_time_) {
            last_sent_time_ = now;
        }
    }

    // Pops the next due wire event(s) at `now`.
    // Returns true if at least one wire event (or a language-toggle barrier) was popped.
    // When false and queue is non-empty, `*out_next_wake` is set to the earliest wake time.
    bool PopDue(TimePoint now,
                std::vector<KeyWireEvent>* out_events,
                TimePoint* out_next_wake,
                bool* out_is_lang_toggle = nullptr) {
        if (out_events) out_events->clear();
        if (out_is_lang_toggle) *out_is_lang_toggle = false;
        if (queue_.empty()) {
            return false;
        }

        const QueueItem& front = queue_.front();
        TimePoint ready_at = front.release_at;

        if (has_last_sent_) {
            const int spacing_ms = ComputeSpacingMs(front);
            if (spacing_ms > 0) {
                const TimePoint paced_at = last_sent_time_ + std::chrono::milliseconds(spacing_ms);
                if (paced_at > ready_at) {
                    ready_at = paced_at;
                }
            }
        }

        if (now < ready_at) {
            if (out_next_wake) *out_next_wake = ready_at;
            return false;
        }

        const QueueItem item = front;
        queue_.pop_front();

        if (item.is_delay_barrier) {
            return true;
        }

        if (item.is_lang_toggle) {
            if (out_is_lang_toggle) *out_is_lang_toggle = true;
            has_last_sent_ = true;
            last_sent_time_ = now;
            last_sent_was_backspace_ = false;
            last_sent_was_lang_toggle_ = true;
            ++sent_count_;
            return true;
        }

        if (out_events) {
            if (item.is_tap) {
                out_events->push_back(KeyWireEvent{item.keysym, true});
                out_events->push_back(KeyWireEvent{item.keysym, false});
            } else {
                out_events->push_back(KeyWireEvent{item.keysym, item.down});
            }
        }

        has_last_sent_ = true;
        last_sent_time_ = now;
        last_sent_was_backspace_ = (item.keysym == rfb_keysym::kBackSpace);
        last_sent_was_lang_toggle_ = false;
        ++sent_count_;
        return true;
    }

    bool Empty() const noexcept { return queue_.empty(); }
    size_t PendingCount() const noexcept { return queue_.size(); }
    uint64_t CancelledCount() const noexcept { return cancelled_count_; }
    uint64_t SentCount() const noexcept { return sent_count_; }
    bool HasLastSent() const noexcept { return has_last_sent_; }
    TimePoint LastSentTime() const noexcept { return last_sent_time_; }

private:
    struct QueueItem {
        uint32_t keysym = 0;
        bool is_tap = false;
        bool is_lang_toggle = false;
        bool is_delay_barrier = false;
        bool down = false;
        uint32_t group_id = 0;
        bool cancellable = false;
        TimePoint release_at{};
    };

    static bool IsModifierKeysym(uint32_t sym) noexcept {
        return sym == rfb_keysym::kShiftL || sym == rfb_keysym::kShiftR ||
               sym == rfb_keysym::kControlL || sym == rfb_keysym::kControlR ||
               sym == rfb_keysym::kMetaL || sym == rfb_keysym::kMetaR ||
               sym == rfb_keysym::kAltL || sym == rfb_keysym::kAltR ||
               sym == rfb_keysym::kSuperL || sym == rfb_keysym::kSuperR;
    }

    int ComputeSpacingMs(const QueueItem& next) const noexcept {
        if (next.is_delay_barrier) {
            return 0;
        }
        // Give macOS TISSelectInputSource / TSM a brief settle window so immediate typing
        // after Han/Eng never arrives in the previous language.
        if (last_sent_was_lang_toggle_) {
            return kLangSwitchGuardMs;
        }
        // Let preceding RFB keystrokes (and Right Alt KeyUp) finish arriving on port 5900
        // before dispatching toggle_lang on the helper side-channel (port 5901).
        if (next.is_lang_toggle) {
            return kLangPreSwitchGuardMs;
        }
        // Modifiers should never stall shortcuts (e.g. Cmd+C, Ctrl+Space).
        if (!next.is_tap && IsModifierKeysym(next.keysym)) {
            return 0;
        }
        // Protect BackSpace ordering on macOS screensharingd + 2-Set Korean IME.
        if (next.keysym == rfb_keysym::kBackSpace || last_sent_was_backspace_) {
            return kBackspaceGuardMs;
        }
        // Raw KeyUp right after its KeyDown does not need full tap spacing.
        if (!next.is_tap && !next.down) {
            return 2;
        }
        const size_t depth = queue_.size();
        if (depth > 32u) return kBacklogTapSpacingMs;
        if (depth > 12u) return kBusyTapSpacingMs;
        return kNormalTapSpacingMs;
    }

    std::deque<QueueItem> queue_;
    bool has_last_sent_ = false;
    bool last_sent_was_backspace_ = false;
    bool last_sent_was_lang_toggle_ = false;
    TimePoint last_sent_time_{};
    uint64_t cancelled_count_ = 0;
    uint64_t sent_count_ = 0;
};

}  // namespace mac_mirror
