// AVX-512 kernels, compiled as a separate TU with -mavx512f/-mavx512bw and
// ONLY called after a runtime CPUID check (cpu_has_avx512). This keeps the
// main library at the portable x86-64-v3 baseline while Sapphire/Granite
// Rapids and Zen 4/5 hosts (GitHub runners, most modern servers) get 64 B
// vectors. Never executed on CPUs without AVX512F+BW.
#include "chttp/core/config.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace chttp::simd {

bool cpu_has_avx512() noexcept {
    return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw");
}

// Initialized once before main() — avoids any __cxa_guard check on hot calls.
extern const bool g_avx512_available = cpu_has_avx512();

const char* find_byte_avx512(const char* ptr, std::size_t len, char target) noexcept {
    const __m512i needle = _mm512_set1_epi8(target);
    std::size_t i = 0;
    while (i + 64 <= len) {
        const __m512i chunk = _mm512_loadu_si512(reinterpret_cast<const void*>(ptr + i));
        const __mmask64 m = _mm512_cmpeq_epi8_mask(chunk, needle);
        if (m != 0) {
            return ptr + i + static_cast<std::size_t>(std::countr_zero(static_cast<unsigned long long>(m)));
        }
        i += 64;
    }
    for (; i < len; ++i) {
        if (ptr[i] == target) return ptr + i;
    }
    return nullptr;
}

bool has_either_byte_avx512(const char* ptr, std::size_t len, char a, char b) noexcept {
    const __m512i na = _mm512_set1_epi8(a);
    const __m512i nb = _mm512_set1_epi8(b);
    std::size_t i = 0;
    while (i + 64 <= len) {
        const __m512i chunk = _mm512_loadu_si512(reinterpret_cast<const void*>(ptr + i));
        const __mmask64 m = _mm512_cmpeq_epi8_mask(chunk, na) | _mm512_cmpeq_epi8_mask(chunk, nb);
        if (m != 0) return true;
        i += 64;
    }
    for (; i < len; ++i) {
        if (ptr[i] == a || ptr[i] == b) return true;
    }
    return false;
}

void ws_xor_mask_avx512(std::uint8_t* data, std::size_t len, const std::uint8_t mask[4]) noexcept {
    std::uint32_t m32 = 0;
    std::memcpy(&m32, mask, 4);
    const __m512i mvec = _mm512_set1_epi32(static_cast<int>(m32));
    std::size_t i = 0;
    while (i + 64 <= len) {
        __m512i chunk = _mm512_loadu_si512(reinterpret_cast<void*>(data + i));
        chunk = _mm512_xor_si512(chunk, mvec);
        _mm512_storeu_si512(reinterpret_cast<void*>(data + i), chunk);
        i += 64;
    }
    for (; i < len; ++i) {
        data[i] ^= mask[i & 3];
    }
}

} // namespace chttp::simd
