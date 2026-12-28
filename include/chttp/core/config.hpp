#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <version>

// ============================================================================
// Platform: Linux only (epoll / io_uring). Chttp targets Linux servers
// (Oracle Cloud free tier: x86_64 E2 / ARM64 Ampere A1) exclusively —
// there is intentionally no Windows/macOS backend.
// ============================================================================
#if !defined(__linux__)
  #error "Chttp requires Linux (__linux__ not defined)"
#endif
#define CHTTP_PLATFORM_LINUX 1

#if defined(__x86_64__)
  #define CHTTP_ARCH_X64 1
#elif defined(__aarch64__)
  #define CHTTP_ARCH_ARM64 1
#endif

// ============================================================================
// Compiler Hints & Hot-Path Macros (GCC / Clang)
// ============================================================================
#if defined(__GNUC__) || defined(__clang__)
  #define CHTTP_LIKELY(x)   __builtin_expect(!!(x), 1)
  #define CHTTP_UNLIKELY(x) __builtin_expect(!!(x), 0)
  #define CHTTP_FORCE_INLINE inline __attribute__((always_inline))
  #define CHTTP_NOINLINE    __attribute__((noinline))
  #define CHTTP_HOT         __attribute__((hot))
  #define CHTTP_COLD        __attribute__((cold))
  #define CHTTP_RESTRICT    __restrict__
  #define CHTTP_PREFETCH_R(addr) __builtin_prefetch((addr), 0, 3)
  #define CHTTP_PREFETCH_W(addr) __builtin_prefetch((addr), 1, 3)
  #define CHTTP_UNREACHABLE() __builtin_unreachable()
#else
  #define CHTTP_LIKELY(x)   (x)
  #define CHTTP_UNLIKELY(x) (x)
  #define CHTTP_FORCE_INLINE inline
  #define CHTTP_NOINLINE
  #define CHTTP_HOT
  #define CHTTP_COLD
  #define CHTTP_RESTRICT
  #define CHTTP_PREFETCH_R(addr) (void)(addr)
  #define CHTTP_PREFETCH_W(addr) (void)(addr)
  #define CHTTP_UNREACHABLE() ((void)0)
#endif

// ============================================================================
// Hardware Cache & Tuning Constants
// ============================================================================
namespace chttp {

// Public pool and queue layouts must agree across independently tuned x86
// translation units. GCC's interference size may change with -mtune.
#if defined(CHTTP_ARCH_X64)
inline constexpr std::size_t kCacheLineSize = 64;
#elif defined(__cpp_lib_hardware_interference_size) && __cpp_lib_hardware_interference_size >= 201703L
inline constexpr std::size_t kCacheLineSize = std::hardware_destructive_interference_size;
#else
inline constexpr std::size_t kCacheLineSize = 64;
#endif

inline constexpr std::size_t kPageSize           = 4096;
inline constexpr std::size_t kDefaultArenaSize   = 8192;   // 8 KB per request arena
inline constexpr std::size_t kDefaultRecvBufSize = 16384;  // 16 KB power-of-2 ring buffer
inline constexpr std::size_t kDefaultSendBufSize = 16384;  // 16 KB power-of-2 ring buffer
inline constexpr std::size_t kMaxHeaders         = 64;
inline constexpr std::size_t kMaxRouteParams     = 16;
inline constexpr std::size_t kMaxUriLength       = 8192;
inline constexpr std::size_t kDefaultMaxConns    = 16384;
inline constexpr std::size_t kH2MaxFrameSize     = 16384;
inline constexpr std::size_t kH2HeaderTableSize  = 4096;   // Strict RAM cap per H2 conn

} // namespace chttp
