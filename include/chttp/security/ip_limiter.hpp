#pragma once

// ============================================================================
// Bounded Per-IP Connection & Request Limiter (DoS Protection)
// ----------------------------------------------------------------------------
// - Uses SipHash-2-4 to resist hash-collision attacks from untrusted IPs
// - Hard upper bound on tracked IP entries (prevents memory exhaustion)
// - Thread-safe via fixed cache-line padded shards (low contention on multi-core)
// - Zero-allocation fast path when IP is already tracked
// ============================================================================

#include "chttp/core/config.hpp"
#include "chttp/security/siphash.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace chttp::security {

class IpConnLimiter {
public:
    static constexpr std::size_t kShards = 16;

    explicit IpConnLimiter(std::uint32_t max_conns_per_ip = 64,
                           std::size_t max_tracked_ips = 65536) noexcept
        : max_per_ip_(max_conns_per_ip),
          max_per_shard_(max_tracked_ips >= kShards ? max_tracked_ips / kShards : 1) {}

    // Returns true if the IP is allowed to open another connection.
    // Callers MUST pair every successful try_acquire(ip) with release(ip).
    [[nodiscard]] bool try_acquire(std::string_view ip) noexcept {
        if (max_per_ip_ == 0) return false;
        const std::uint64_t h = siphash_2_4(ip);
        Shard& s = shards_[h & (kShards - 1)];
        std::lock_guard lock(s.mu);
        auto it = s.counts.find(ip);
        if (it == s.counts.end()) {
            // Hard bound against IP-spoofing memory exhaustion.
            if (CHTTP_UNLIKELY(s.counts.size() >= max_per_shard_)) return false;
            s.counts.emplace(std::string(ip), 1u);
            return true;
        }
        if (it->second >= max_per_ip_) return false;
        ++it->second;
        return true;
    }

    void release(std::string_view ip) noexcept {
        const std::uint64_t h = siphash_2_4(ip);
        Shard& s = shards_[h & (kShards - 1)];
        std::lock_guard lock(s.mu);
        auto it = s.counts.find(ip);
        if (it == s.counts.end()) return;
        if (it->second <= 1) {
            s.counts.erase(it);
        } else {
            --it->second;
        }
    }

    [[nodiscard]] std::uint32_t current(std::string_view ip) const noexcept {
        const std::uint64_t h = siphash_2_4(ip);
        const Shard& s = shards_[h & (kShards - 1)];
        std::lock_guard lock(s.mu);
        auto it = s.counts.find(ip);
        return it == s.counts.end() ? 0u : it->second;
    }

    [[nodiscard]] std::size_t tracked_ips() const noexcept {
        std::size_t total = 0;
        for (const auto& s : shards_) {
            std::lock_guard lock(s.mu);
            total += s.counts.size();
        }
        return total;
    }

private:
    struct TransparentEq {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
    };

    struct alignas(kCacheLineSize) Shard {
        mutable std::mutex mu;
        std::unordered_map<std::string, std::uint32_t, SecureStringHash, TransparentEq> counts;
    };

    std::uint32_t max_per_ip_;
    std::size_t max_per_shard_;
    std::array<Shard, kShards> shards_;
};

} // namespace chttp::security
