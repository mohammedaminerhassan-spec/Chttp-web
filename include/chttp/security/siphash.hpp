#pragma once

// ============================================================================
// SipHash-2-4 Keyed PRF (Hash-DoS Resistance)
// ----------------------------------------------------------------------------
// Adapted for Chttp-web from Cinatra's secure_string_hash.hpp with:
//   - Linux getrandom(2) CSPRNG key generation (no exceptions, works with
//     -fno-exceptions and CHTTP_MINIMAL_RAM=ON)
//   - Branchless memcpy loads (strict-aliasing & alignment safe)
//   - Transparent std::string_view hash functor for heterogeneous lookups
// ============================================================================

#include "chttp/core/config.hpp"

#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#if defined(__linux__)
  #include <sys/random.h>
#endif

namespace chttp::security {

namespace detail {

CHTTP_FORCE_INLINE constexpr std::uint64_t rotl64(std::uint64_t v, int bits) noexcept {
    return (v << bits) | (v >> (64 - bits));
}

CHTTP_FORCE_INLINE std::uint64_t load_le64(const unsigned char* p) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, p, 8);
    if constexpr (std::endian::native == std::endian::big) {
        v = __builtin_bswap64(v);
    }
    return v;
}

CHTTP_FORCE_INLINE constexpr std::uint64_t splitmix64(std::uint64_t& state) noexcept {
    std::uint64_t z = (state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

inline std::array<std::uint64_t, 2> make_process_sip_key() noexcept {
    std::array<std::uint64_t, 2> key{0, 0};
#if defined(__linux__)
    std::size_t got = 0;
    auto* out = reinterpret_cast<std::uint8_t*>(key.data());
    while (got < sizeof(key)) {
        const ssize_t n = ::getrandom(out + got, sizeof(key) - got, 0);
        if (n > 0) {
            got += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (got == sizeof(key)) return key;
#endif
    static int addr_entropy = 0;
    std::uint64_t seed = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    seed ^= reinterpret_cast<std::uintptr_t>(&addr_entropy);
    return {splitmix64(seed), splitmix64(seed)};
}

} // namespace detail

[[nodiscard]] inline const std::array<std::uint64_t, 2>& process_siphash_key() noexcept {
    static const auto k = detail::make_process_sip_key();
    return k;
}

[[nodiscard]] inline std::uint64_t siphash_2_4(std::string_view input,
                                               std::uint64_t k0,
                                               std::uint64_t k1) noexcept {
    std::uint64_t v0 = UINT64_C(0x736f6d6570736575) ^ k0;
    std::uint64_t v1 = UINT64_C(0x646f72616e646f6d) ^ k1;
    std::uint64_t v2 = UINT64_C(0x6c7967656e657261) ^ k0;
    std::uint64_t v3 = UINT64_C(0x7465646279746573) ^ k1;

    auto sip_round = [&]() CHTTP_FORCE_INLINE {
        v0 += v1; v1 = detail::rotl64(v1, 13); v1 ^= v0; v0 = detail::rotl64(v0, 32);
        v2 += v3; v3 = detail::rotl64(v3, 16); v3 ^= v2;
        v0 += v3; v3 = detail::rotl64(v3, 21); v3 ^= v0;
        v2 += v1; v1 = detail::rotl64(v1, 17); v1 ^= v2; v2 = detail::rotl64(v2, 32);
    };

    const auto* data = reinterpret_cast<const unsigned char*>(input.data());
    std::size_t rem = input.size();
    while (rem >= 8) {
        const std::uint64_t m = detail::load_le64(data);
        v3 ^= m;
        sip_round();
        sip_round();
        v0 ^= m;
        data += 8;
        rem -= 8;
    }

    std::uint64_t b = static_cast<std::uint64_t>(input.size()) << 56;
    switch (rem) {
        case 7: b |= static_cast<std::uint64_t>(data[6]) << 48; [[fallthrough]];
        case 6: b |= static_cast<std::uint64_t>(data[5]) << 40; [[fallthrough]];
        case 5: b |= static_cast<std::uint64_t>(data[4]) << 32; [[fallthrough]];
        case 4: b |= static_cast<std::uint64_t>(data[3]) << 24; [[fallthrough]];
        case 3: b |= static_cast<std::uint64_t>(data[2]) << 16; [[fallthrough]];
        case 2: b |= static_cast<std::uint64_t>(data[1]) << 8;  [[fallthrough]];
        case 1: b |= static_cast<std::uint64_t>(data[0]);       [[fallthrough]];
        case 0: break;
    }

    v3 ^= b;
    sip_round();
    sip_round();
    v0 ^= b;
    v2 ^= 0xff;
    sip_round();
    sip_round();
    sip_round();
    sip_round();
    return v0 ^ v1 ^ v2 ^ v3;
}

[[nodiscard]] inline std::uint64_t siphash_2_4(std::string_view input) noexcept {
    const auto& k = process_siphash_key();
    return siphash_2_4(input, k[0], k[1]);
}

// Transparent hash functor for unordered containers with string_view lookups.
struct SecureStringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return static_cast<std::size_t>(siphash_2_4(sv));
    }
    [[nodiscard]] std::size_t operator()(const std::string& s) const noexcept {
        return static_cast<std::size_t>(siphash_2_4(s));
    }
    [[nodiscard]] std::size_t operator()(const char* s) const noexcept {
        return s ? static_cast<std::size_t>(siphash_2_4(std::string_view(s))) : 0;
    }
};

} // namespace chttp::security
