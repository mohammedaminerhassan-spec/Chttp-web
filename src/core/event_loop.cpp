#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/core/event_loop.hpp"

#include <sched.h>
#include <sys/epoll.h>
#include <unistd.h>

#if defined(__x86_64__)
  #include <immintrin.h>
  #define CHTTP_CPU_PAUSE() _mm_pause()
#elif defined(__aarch64__)
  #define CHTTP_CPU_PAUSE() __asm__ volatile("yield" ::: "memory")
#else
  #define CHTTP_CPU_PAUSE() ((void)0)
#endif

namespace chttp {

EventLoop::EventLoop(std::size_t max_fds) noexcept
    // Timer pool sized for idle + ws-ping timers per connection (2 slots
    // per fd) + slack, so schedule() cannot starve at max connections.
    : timers_(50, max_fds * 2 + 64) {
    // Start compact (128 slots) to minimize idle RSS; grows lazily on demand.
    slots_.reserve(max_fds < 128 ? max_fds : 128);
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
}

EventLoop::~EventLoop() noexcept {
    if (epoll_fd_ >= 0) ::close(epoll_fd_);
}

std::uint64_t EventLoop::add(chttp_socket_t fd, std::uint32_t events, EventCallback cb, void* user_data) noexcept {
    if (fd < 0 || !cb || epoll_fd_ < 0) return 0;

    std::uint32_t slot = 0;
    if (!free_slots_.empty()) {
        slot = free_slots_.back();
        free_slots_.pop_back();
    } else {
        slot = static_cast<std::uint32_t>(slots_.size());
        slots_.emplace_back();
    }
    FdEntry& e = slots_[slot];
    const std::uint32_t gen = e.gen != 0 ? e.gen : 1;
    e.gen = gen;
    const std::uint64_t handle = make_handle(slot, gen);

    epoll_event ev{};
    ev.data.u64 = handle;
    ev.events = ((events & kEvRead) ? static_cast<std::uint32_t>(EPOLLIN) : 0u) |
                ((events & kEvWrite) ? static_cast<std::uint32_t>(EPOLLOUT) : 0u) |
                static_cast<std::uint32_t>(EPOLLERR | EPOLLHUP | EPOLLET);
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
        // Roll the slot back to the free list (bump generation so any
        // handle minted from this attempt can never validate).
        e.gen = gen + 1 != 0 ? gen + 1 : 1;
        e.in_use = false;
        e.fd = kInvalidSocket;
        e.cb = nullptr;
        free_slots_.push_back(slot);
        return 0;
    }
    e.fd = fd;
    e.events = events;
    e.cb = cb;
    e.user_data = user_data;
    e.in_use = true;
    ++active_count_;
    return handle;
}

bool EventLoop::modify_handle(std::uint64_t handle, std::uint32_t events) noexcept {
    FdEntry* e = lookup(handle);
    if (!e) return false;
    if (e->events == events) return true; // skip redundant syscall
    epoll_event ev{};
    ev.data.u64 = handle;
    ev.events = ((events & kEvRead) ? static_cast<std::uint32_t>(EPOLLIN) : 0u) |
                ((events & kEvWrite) ? static_cast<std::uint32_t>(EPOLLOUT) : 0u) |
                static_cast<std::uint32_t>(EPOLLERR | EPOLLHUP | EPOLLET);
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, e->fd, &ev) != 0) return false;
    e->events = events;
    return true;
}

bool EventLoop::remove_handle(std::uint64_t handle) noexcept {
    FdEntry* e = lookup(handle);
    if (!e) return false;
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0xFFFFFFFFu);
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, e->fd, nullptr);
    e->in_use = false;
    e->fd = kInvalidSocket;
    e->cb = nullptr;
    e->user_data = nullptr;
    e->events = 0;
    e->gen = e->gen + 1 != 0 ? e->gen + 1 : 1; // invalidate outstanding handles
    free_slots_.push_back(slot);
    --active_count_;
    return true;
}

int EventLoop::poll_once(int timeout_ms, std::uint64_t now_ms_hint) noexcept {
    if (epoll_fd_ < 0) return -1;
    static constexpr int kMaxEvents = 256;
    epoll_event evs[kMaxEvents];
    int n = 0;
    // Spin-before-block (adaptive): a few plain non-blocking rechecks catch
    // the closed-loop client's next request at zero syscall extra cost
    // beyond epoll_wait itself. Only if we are still empty do we pause,
    // and sched_yield is reserved for the tail of the budget — on a
    // dedicated/pinned core yielding early just burns syscalls.
    if (timeout_ms > 0 && had_events_ && spin_iters_ > 0) {
        for (int s = 0; s < spin_iters_; ++s) {
            n = ::epoll_wait(epoll_fd_, evs, kMaxEvents, 0);
            if (n != 0) break;
            if (s >= 16) {
                ::sched_yield();
            } else if (s >= 4) {
                CHTTP_CPU_PAUSE();
            }
        }
    }
    if (n == 0) n = ::epoll_wait(epoll_fd_, evs, kMaxEvents, timeout_ms);
    had_events_ = n > 0;
    if (n > 0) {
        // Dispatch directly from the kernel array. The handle embedded in
        // each event is revalidated against the slot table, which guards
        // against an earlier callback in this batch having closed (and
        // possibly reused) that registration.
        for (int i = 0; i < n; ++i) {
            const std::uint64_t handle = evs[i].data.u64;
            FdEntry* ep = lookup(handle);
            if (!ep) continue;
            const FdEntry e = *ep; // snapshot: callback may mutate slots_
            if (!e.cb) continue;
            std::uint32_t flags = kEvNone;
            if (evs[i].events & EPOLLIN)  flags |= kEvRead;
            if (evs[i].events & EPOLLOUT) flags |= kEvWrite;
            if (evs[i].events & EPOLLERR) flags |= kEvError;
            if (evs[i].events & EPOLLHUP) flags |= kEvHup;
            e.cb(e.fd, flags, e.user_data);
        }
    }
    if (now_ms_hint == 0 || timers_.needs_tick(now_ms_hint)) {
        timers_.tick(now_ms_hint ? now_ms_hint : steady_now_ms());
    }
    return n;
}

void EventLoop::run() noexcept {
    running_.store(true, std::memory_order_release);
    while (running_.load(std::memory_order_acquire)) {
        poll_once(10);
    }
}

} // namespace chttp
