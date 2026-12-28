#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/pool.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>

namespace chttp {

// ============================================================================
// O(1) Hashed Timer Wheel (Zero Heap Allocation on Hot Path)
// ----------------------------------------------------------------------------
// Handles 100,000+ idle/keep-alive/request timeouts in O(1) per insert,
// O(1) per cancel, and O(expired) per tick.
// ============================================================================
class TimerWheel {
public:
    using Callback = void (*)(void* user_data) noexcept;

    struct TimerNode {
        TimerNode*    prev      = nullptr;
        TimerNode*    next      = nullptr;
        std::uint64_t expire_ms = 0;
        Callback      cb        = nullptr;
        void*         user_data = nullptr;
        std::uint16_t slot      = 0;
        bool          active    = false;
    };

    static constexpr std::size_t kWheelSlots = 256; // power of 2 (12.8 s @ 50 ms tick; longer timers wrap cleanly)
    static constexpr std::size_t kWheelMask  = kWheelSlots - 1;

    explicit TimerWheel(std::uint64_t tick_ms = 100, std::size_t max_timers = 16384) noexcept
        : tick_ms_(tick_ms == 0 ? 1 : tick_ms)
        , current_tick_(0)
        , last_now_ms_(0)
        , initialized_(false)
        , pool_(max_timers) {
        for (std::size_t i = 0; i < kWheelSlots; ++i) {
            buckets_[i] = nullptr;
        }
    }

    [[nodiscard]] CHTTP_FORCE_INLINE TimerNode* schedule(std::uint64_t delay_ms, Callback cb, void* user_data,
                                                         std::uint64_t now_ms) noexcept {
        // Align the wheel cursor with the caller's clock before inserting.
        if (!initialized_) {
            last_now_ms_ = now_ms;
            initialized_ = true;
        } else if (now_ms > last_now_ms_) {
            (void)tick(now_ms);
        }

        TimerNode* node = pool_.acquire();
        if (CHTTP_UNLIKELY(!node)) return nullptr;

        std::uint64_t ticks = delay_ms / tick_ms_ + (delay_ms % tick_ms_ != 0);
        if (ticks == 0) ticks = 1;

        node->expire_ms = delay_ms > (std::numeric_limits<std::uint64_t>::max)() - now_ms
                              ? (std::numeric_limits<std::uint64_t>::max)()
                              : now_ms + delay_ms;
        node->slot      = static_cast<std::uint16_t>((current_tick_ + ticks) & kWheelMask);
        node->cb        = cb;
        node->user_data = user_data;
        node->active    = true;
        link(node);
        return node;
    }

    CHTTP_FORCE_INLINE void cancel(TimerNode* node) noexcept {
        if (CHTTP_UNLIKELY(!node || !node->active)) return;
        unlink(node);
        node->active = false;
        pool_.release(node);
    }

    // Advance wheel and fire all expired callbacks (safe against re-entrant cancel)
    std::size_t tick(std::uint64_t now_ms) noexcept {
        if (!initialized_) {
            last_now_ms_ = now_ms;
            initialized_ = true;
            return 0;
        }
        if (now_ms <= last_now_ms_) return 0;

        std::uint64_t steps = (now_ms - last_now_ms_) / tick_ms_;
        if (steps == 0) return 0;
        // Cap BEFORE advancing last_now_ms_: if the loop was stalled for
        // >1 wheel span, only walk one span now and keep the remainder
        // accounted for the next tick (instead of skipping buckets).
        if (steps > kWheelSlots) steps = kWheelSlots;
        last_now_ms_ += steps * tick_ms_;

        std::size_t fired = 0;

        for (std::uint64_t s = 0; s < steps; ++s) {
            current_tick_ = (current_tick_ + 1) & kWheelMask;
            firing_list_ = buckets_[current_tick_];
            buckets_[current_tick_] = nullptr;

            while (firing_list_) {
                TimerNode* cur = firing_list_;
                firing_list_ = cur->next;
                if (firing_list_) firing_list_->prev = nullptr;
                cur->prev = nullptr;
                cur->next = nullptr;

                if (cur->expire_ms <= now_ms) {
                    Callback cb = cur->cb;
                    void* ud = cur->user_data;
                    cur->active = false;
                    pool_.release(cur);
                    if (cb) cb(ud);
                    ++fired;
                } else {
                    // Not yet expired (visited early or long timer beyond wheel span):
                    // re-insert by remaining ticks.
                    const std::uint64_t remain_ms = cur->expire_ms - now_ms;
                    std::uint64_t rticks = remain_ms / tick_ms_ + (remain_ms % tick_ms_ != 0);
                    if (rticks == 0) rticks = 1;
                    cur->slot = static_cast<std::uint16_t>((current_tick_ + rticks) & kWheelMask);
                    link(cur);
                }
            }
        }
        return fired;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE bool needs_tick(std::uint64_t now_ms) const noexcept {
        return !initialized_ || (now_ms > last_now_ms_ && (now_ms - last_now_ms_) >= tick_ms_);
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t active_timers() const noexcept { return pool_.active(); }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t bytes_reserved() const noexcept { return pool_.bytes_reserved(); }

private:
    CHTTP_FORCE_INLINE void link(TimerNode* node) noexcept {
        TimerNode*& head = buckets_[node->slot];
        node->prev = nullptr;
        node->next = head;
        if (head) head->prev = node;
        head = node;
    }

    CHTTP_FORCE_INLINE void unlink(TimerNode* node) noexcept {
        if (node->prev) {
            node->prev->next = node->next;
        } else if (node == firing_list_) {
            firing_list_ = node->next;
        } else {
            buckets_[node->slot] = node->next;
        }
        if (node->next) node->next->prev = node->prev;
        node->prev = nullptr;
        node->next = nullptr;
    }

    std::uint64_t                              tick_ms_;
    std::uint64_t                              current_tick_;
    std::uint64_t                              last_now_ms_;
    bool                                       initialized_;
    TimerNode*                                 firing_list_ = nullptr;
    TimerNode*                                 buckets_[kWheelSlots]{};
    ObjectPool<TimerNode, alignof(TimerNode)>  pool_;
};

} // namespace chttp
