// AVX-512 kernels, compiled as a separate TU with -mavx512f/-mavx512bw and
// ONLY called after a runtime CPUID check (cpu_has_avx512). This keeps the
// main library at the portable x86-64-v3 baseline while Sapphire/Granite
// Rapids and Zen 4/5 hosts (GitHub runners, most modern servers) get 64 B
// vectors. Never executed on CPUs without AVX512F+BW.
#include "chttp/core/config.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cpuid.h>
#include <cstring>
#include <immintrin.h>

namespace chttp::simd {

bool cpu_has_avx512() noexcept {
    // Zig's static musl runtime does not provide the __cpu_model object
    // used by __builtin_cpu_supports. Check CPU and OS support once at startup.
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
    constexpr unsigned avx_os = (1u << 28) | (1u << 27); // AVX and OSXSAVE
    if ((ecx & avx_os) != avx_os) return false;
    constexpr unsigned xstate = 0xe6; // XMM, YMM, opmask, ZMM_hi256, hi16_ZMM
    if ((_xgetbv(0) & xstate) != xstate) return false;
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
    unsigned required = (1u << 16) | (1u << 30); // AVX512F and AVX512BW
    // Zig compiles this translation unit for x86_64_v4. Also guard any
    // additional AVX-512 subsets the compiler is free to use.
#if defined(__AVX512DQ__)
    required |= 1u << 17;
#endif
#if defined(__AVX512CD__)
    required |= 1u << 28;
#endif
#if defined(__AVX512VL__)
    required |= 1u << 31;
#endif
    return (ebx & required) == required;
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
