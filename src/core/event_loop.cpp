#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/core/event_loop.hpp"

#include <sched.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <cerrno>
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

namespace {
std::uint32_t epoll_mask(std::uint32_t events) noexcept {
    std::uint32_t mask = EPOLLERR | EPOLLHUP | EPOLLET;
    if (events & kEvRead) mask |= EPOLLIN;
    if (events & kEvWrite) mask |= EPOLLOUT;
    if (events & kEvReadClosed) mask |= EPOLLRDHUP;
    return mask;
}
} // namespace

EventLoop::EventLoop(std::size_t max_fds) noexcept
    // Timer pool sized for idle + ws-ping timers per connection (2 slots
    // per fd) + slack, so schedule() cannot starve at max connections.
    : timers_(50, max_fds * 2 + 64) {
    // Reserve capacity without constructing entries or touching all their pages.
#if defined(CHTTP_MAX_PERFORMANCE) && CHTTP_MAX_PERFORMANCE
    const auto initial = max_fds < 4096 ? max_fds : 4096;
    free_slots_.reserve(initial);
#else
    const auto initial = max_fds < 128 ? max_fds : 128;
#endif
    slots_.reserve(initial);
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) return;
    // Handle zero is reserved. Wakeups never consume a user registration.
    wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    epoll_event ev{};
    ev.events = EPOLLIN;
    if (wake_fd_ >= 0 && ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &ev) != 0) {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
}

EventLoop::~EventLoop() noexcept {
    if (wake_fd_ >= 0) ::close(wake_fd_);
    if (epoll_fd_ >= 0) ::close(epoll_fd_);
}

bool EventLoop::wake() noexcept {
    if (wake_fd_ < 0) return false;
    const std::uint64_t one = 1;
    ssize_t n;
    do { n = ::write(wake_fd_, &one, sizeof(one)); } while (n < 0 && errno == EINTR);
    return n == sizeof(one) || (n < 0 && errno == EAGAIN);
}

bool EventLoop::post(Task fn, void* arg) noexcept {
    if (!fn || wake_fd_ < 0) return false;
    std::lock_guard lock(task_mutex_);
    if (pending_.size() >= kMaxPendingTasks) return false;
    // One wakeup per batch. The consumer takes this lock before swapping.
    if (pending_.empty() && !wake()) return false;
    pending_.push_back({fn, arg});
    return true;
}

void EventLoop::run_tasks() noexcept {
    std::uint64_t count;
    while (::read(wake_fd_, &count, sizeof(count)) < 0 && errno == EINTR) {}
    {
        std::lock_guard lock(task_mutex_);
        pending_.swap(ready_);
    }
    for (auto task : ready_) task.fn(task.arg);
    ready_.clear();
}

void EventLoop::stop() noexcept {
    running_.store(false, std::memory_order_release);
    wake();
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
    ev.events = epoll_mask(events);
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
    return update_interest(handle, *e, events);
}

bool EventLoop::rearm_handle(std::uint64_t handle) noexcept {
    FdEntry* e = lookup(handle);
    return e && update_interest(handle, *e, e->events);
}

bool EventLoop::update_interest(std::uint64_t handle, FdEntry& entry, std::uint32_t events) noexcept {
    epoll_event ev{};
    ev.data.u64 = handle;
    ev.events = epoll_mask(events);
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, entry.fd, &ev) != 0) return false;
    entry.events = events;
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
    // Earn extra nonblocking probes when they actually find work. After a
    // miss, back off so an idle worker gives the CPU to other runnable tasks.
    if (timeout_ms > 0 && spin_budget_ > 0) {
        for (int s = 0; s < spin_budget_; ++s) {
            n = ::epoll_wait(epoll_fd_, evs, kMaxEvents, 0);
            if (n != 0) break;
            if (s >= 4) CHTTP_CPU_PAUSE();
        }
        if (n == 0) spin_budget_ /= 2;
    }
    if (n == 0) n = ::epoll_wait(epoll_fd_, evs, kMaxEvents, timeout_ms);
    if (n < 0 && errno == EINTR) n = 0;
    if (n <= 0) spin_budget_ = 0;
    else if (spin_budget_ < spin_iters_) ++spin_budget_;
    if (n > 0) {
        // Dispatch directly from the kernel array. The handle embedded in
        // each event is revalidated against the slot table, which guards
        // against an earlier callback in this batch having closed (and
        // possibly reused) that registration.
        for (int i = 0; i < n; ++i) {
#if defined(CHTTP_MAX_PERFORMANCE) && CHTTP_MAX_PERFORMANCE && (defined(__GNUC__) || defined(__clang__))
            // Warm the next connection while this callback is in the kernel.
            // No pointers survive the callback. Dispatch still validates generation.
            if (i + 2 < n) {
                if (auto* next = lookup(evs[i + 2].data.u64); next && next->user_data)
                    __builtin_prefetch(next->user_data, 0, 2);
            }
#endif
            const std::uint64_t handle = evs[i].data.u64;
            if (CHTTP_UNLIKELY(handle == 0)) { run_tasks(); continue; }
            FdEntry* ep = lookup(handle);
            if (!ep) continue;
            // The callback can reallocate slots_. Read its arguments before
            // dispatch and never touch the entry after the call.
            const auto cb = ep->cb;
            if (!cb) continue;
            std::uint32_t flags = kEvNone;
            if (evs[i].events & EPOLLIN)  flags |= kEvRead;
            if (evs[i].events & EPOLLOUT) flags |= kEvWrite;
            if (evs[i].events & EPOLLERR) flags |= kEvError;
            if (evs[i].events & EPOLLHUP) flags |= kEvHup;
            if (evs[i].events & EPOLLRDHUP) flags |= kEvReadClosed;
            cb(ep->fd, flags, ep->user_data);
        }
    }
    if (now_ms_hint == 0 || timers_.needs_tick(now_ms_hint)) {
        timers_.tick(now_ms_hint ? now_ms_hint : steady_now_ms());
    }
    return n;
}

void EventLoop::run() noexcept {
    if (epoll_fd_ < 0) return; // epoll creation failed
    running_.store(true, std::memory_order_release);
    while (running_.load(std::memory_order_acquire)) {
        if (poll_once(10) < 0) break;
    }
    running_.store(false, std::memory_order_release);
}

} // namespace chttp
