#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/core/timer_wheel.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <mutex>

namespace chttp {

enum EventFlags : std::uint32_t {
    kEvNone  = 0,
    kEvRead  = 1u << 0,
    kEvWrite = 1u << 1,
    kEvError = 1u << 2,
    kEvHup   = 1u << 3,
    kEvReadClosed = 1u << 4 // Opt-in peer write shutdown (EPOLLRDHUP)
};

using EventCallback = void (*)(chttp_socket_t fd, std::uint32_t events, void* user_data) noexcept;

// ============================================================================
// Thread-per-core Linux epoll reactor (edge-triggered + spin-before-block).
//
// Registration is handle-based: add() returns an opaque 64-bit handle
// (generation<<32 | slot) that stays valid for modify/remove even if the
// entry table grows. The kernel readiness word carries the handle, so
// dispatch never needs an fd->index array (no cache-miss lookup, no
// resize-by-fd blowup). Handles are generation-checked: a stale handle
// (connection closed and slot reused) is rejected instead of corrupting
// the new registration.
// ============================================================================
class alignas(kCacheLineSize) EventLoop {
public:
    explicit EventLoop(std::size_t max_fds = 4096) noexcept;
    ~EventLoop() noexcept;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    // Returns a non-zero handle, or 0 on failure.
    [[nodiscard]] std::uint64_t add(chttp_socket_t fd, std::uint32_t events, EventCallback cb, void* user_data) noexcept;
    bool modify_handle(std::uint64_t handle, std::uint32_t events) noexcept;
    // Ask epoll to recheck readiness when a callback yields before EAGAIN.
    [[nodiscard]] bool rearm_handle(std::uint64_t handle) noexcept;
    bool remove_handle(std::uint64_t handle) noexcept;

    // Poll once with timeout_ms; returns number of events dispatched.
    // `now_ms_hint` (0 = read the clock) is forwarded to the timer wheel;
    // callers with a cached clock should also tick() after refreshing it.
    int poll_once(int timeout_ms = 10, std::uint64_t now_ms_hint = 0) noexcept;
    void tick_timers(std::uint64_t now_ms) noexcept { timers_.tick(now_ms); }

    // Thread-safe bounded FIFO. The caller keeps user_data alive until dispatch.
    // post() and stop() may run off-loop. Registration, timers and polling
    // belong to a single owner thread. Never recursively poll from a callback.
    using Task = void (*)(void*) noexcept;
    static constexpr std::size_t kMaxPendingTasks = 4096;
    [[nodiscard]] bool post(Task fn, void* user_data = nullptr) noexcept;

    // Run until stop() is called
    void run() noexcept;
    void stop() noexcept;
    [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

    [[nodiscard]] TimerWheel& timers() noexcept { return timers_; }
    [[nodiscard]] std::size_t active_fds() const noexcept { return active_count_; }
    void set_spin_iters(int n) noexcept {
        spin_iters_ = n < 0 ? 0 : n;
        spin_budget_ = 0;
    }

private:
    struct FdEntry {
        EventCallback  cb        = nullptr;
        void*          user_data = nullptr;
        chttp_socket_t fd        = kInvalidSocket;
        std::uint32_t  events    = 0;
        std::uint32_t  gen       = 1;
        bool           in_use    = false;
    };

    bool update_interest(std::uint64_t handle, FdEntry& entry, std::uint32_t events) noexcept;

    [[nodiscard]] static std::uint64_t make_handle(std::uint32_t slot, std::uint32_t gen) noexcept {
        return (static_cast<std::uint64_t>(gen) << 32) | static_cast<std::uint64_t>(slot);
    }
    [[nodiscard]] FdEntry* lookup(std::uint64_t handle) noexcept {
        const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0xFFFFFFFFu);
        const std::uint32_t gen = static_cast<std::uint32_t>(handle >> 32);
        if (slot >= slots_.size()) return nullptr;
        FdEntry& e = slots_[slot];
        if (!e.in_use || e.gen != gen) return nullptr;
        return &e;
    }

    std::atomic<bool>     running_{false};
    TimerWheel            timers_;
    std::vector<FdEntry>  slots_;
    std::vector<std::uint32_t> free_slots_;
    std::size_t           active_count_ = 0;
    int                   spin_iters_ = 32;
    int                   spin_budget_ = 0;

    int epoll_fd_ = -1;
    int wake_fd_ = -1;
    struct Work { Task fn; void* arg; };
    std::mutex task_mutex_;
    std::vector<Work> pending_, ready_;
    bool wake() noexcept;
    void run_tasks() noexcept;
};

} // namespace chttp
