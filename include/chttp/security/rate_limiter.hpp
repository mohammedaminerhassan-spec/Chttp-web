#pragma once

// ============================================================================
// Lock-Free Token Bucket Rate Limiter (Zero-Allocation, Wait-Free Read Check)
// ----------------------------------------------------------------------------
// Inspired by Cinatra's rate_limiter.hpp, adapted for Chttp-web:
//   - No ASIO / async_simple dependencies, no exceptions, no heap alloc
//   - Uses integer nanosecond arithmetic with overflow protection
//   - Cache-line aligned atomic state to prevent false sharing
// ============================================================================

#include "chttp/core/config.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>

namespace chttp::security {

class alignas(kCacheLineSize) TokenBucketLimiter {
public:
    // rate_per_sec: sustained tokens/sec (> 0)
    // burst:        maximum tokens available at once (>= 1)
    explicit TokenBucketLimiter(double rate_per_sec, std::uint32_t burst) noexcept {
        configure(rate_per_sec, burst);
    }

    void configure(double rate_per_sec, std::uint32_t burst) noexcept {
        if (rate_per_sec <= 0.0 || burst == 0) {
            ns_per_token_ = 0;
            burst_ns_ = 0;
            next_free_ns_.store(0, std::memory_order_release);
            return;
        }
        const double ns_tok = 1e9 / rate_per_sec;
        constexpr double kMaxNs = static_cast<double>(std::numeric_limits<std::int64_t>::max() / 4);
        ns_per_token_ = (ns_tok < 1.0) ? 1 : (ns_tok > kMaxNs ? static_cast<std::int64_t>(kMaxNs)
                                                               : static_cast<std::int64_t>(ns_tok));
        const double burst_d = static_cast<double>(burst) * static_cast<double>(ns_per_token_);
        burst_ns_ = burst_d > kMaxNs ? static_cast<std::int64_t>(kMaxNs)
                                     : static_cast<std::int64_t>(burst_d);
        const std::int64_t now = steady_now_ns();
        next_free_ns_.store(now - burst_ns_, std::memory_order_release);
    }

    [[nodiscard]] bool allow(std::uint32_t tokens = 1) noexcept {
        return allow_at(steady_now_ns(), tokens);
    }

    [[nodiscard]] bool allow_at(std::int64_t now_ns, std::uint32_t tokens = 1) noexcept {
        if (CHTTP_UNLIKELY(tokens == 0)) return true;
        if (CHTTP_UNLIKELY(ns_per_token_ <= 0)) return false;

        // Guard tokens * ns_per_token_ against signed overflow.
        if (CHTTP_UNLIKELY(tokens > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / ns_per_token_))) {
            return false;
        }
        const std::int64_t cost_ns = static_cast<std::int64_t>(tokens) * ns_per_token_;
        if (CHTTP_UNLIKELY(cost_ns > burst_ns_)) return false;

        const std::int64_t min_last = now_ns - burst_ns_;
        std::int64_t old_last = next_free_ns_.load(std::memory_order_relaxed);
        for (;;) {
            const std::int64_t start = old_last > min_last ? old_last : min_last;
            if (start > std::numeric_limits<std::int64_t>::max() - cost_ns) return false;
            const std::int64_t updated = start + cost_ns;
            if (updated > now_ns) return false;
            if (next_free_ns_.compare_exchange_weak(
                    old_last, updated, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    // Returns nanoseconds until `tokens` become available (0 if allowed immediately).
    [[nodiscard]] std::int64_t retry_after_ns(std::int64_t now_ns, std::uint32_t tokens = 1) const noexcept {
        if (tokens == 0) return 0;
        if (ns_per_token_ <= 0) return std::numeric_limits<std::int64_t>::max();
        if (tokens > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / ns_per_token_)) {
            return std::numeric_limits<std::int64_t>::max();
        }
        const std::int64_t cost_ns = static_cast<std::int64_t>(tokens) * ns_per_token_;
        const std::int64_t min_last = now_ns - burst_ns_;
        const std::int64_t old_last = next_free_ns_.load(std::memory_order_relaxed);
        const std::int64_t start = old_last > min_last ? old_last : min_last;
        if (start > std::numeric_limits<std::int64_t>::max() - cost_ns) {
            return std::numeric_limits<std::int64_t>::max();
        }
        const std::int64_t updated = start + cost_ns;
        return updated > now_ns ? (updated - now_ns) : 0;
    }

    [[nodiscard]] static std::int64_t steady_now_ns() noexcept {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

private:
    std::int64_t ns_per_token_ = 0;
    std::int64_t burst_ns_ = 0;
    std::atomic<std::int64_t> next_free_ns_{0};
};

} // namespace chttp::security
