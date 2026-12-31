#pragma once

// ============================================================================
// Fast URL Percent-Encoding / Decoding (RFC 3986)
// ----------------------------------------------------------------------------
// - Branchless constexpr lookup tables (no locale dependency)
// - Strict %XX validation (rejects truncated or non-hex escapes)
// - Works with -fno-exceptions and supports zero-allocation output buffers
// ============================================================================

#include "chttp/core/config.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace chttp::http {

namespace detail {

constexpr auto kUnreserved = [] {
    std::array<bool, 256> t{};
    for (unsigned c = 'A'; c <= 'Z'; ++c) t[c] = true;
    for (unsigned c = 'a'; c <= 'z'; ++c) t[c] = true;
    for (unsigned c = '0'; c <= '9'; ++c) t[c] = true;
    t[static_cast<unsigned>('-')] = true;
    t[static_cast<unsigned>('_')] = true;
    t[static_cast<unsigned>('.')] = true;
    t[static_cast<unsigned>('~')] = true;
    return t;
}();

constexpr auto kHexVal = [] {
    std::array<std::int8_t, 256> t{};
    for (auto& v : t) v = -1;
    for (unsigned c = '0'; c <= '9'; ++c) t[c] = static_cast<std::int8_t>(c - '0');
    for (unsigned c = 'A'; c <= 'F'; ++c) t[c] = static_cast<std::int8_t>(c - 'A' + 10);
    for (unsigned c = 'a'; c <= 'f'; ++c) t[c] = static_cast<std::int8_t>(c - 'a' + 10);
    return t;
}();

inline constexpr char kHexDigits[] = "0123456789ABCDEF";

} // namespace detail

// Encodes into `dst[0..cap)`. Returns false if `cap` is insufficient.
[[nodiscard]] inline bool url_encode_to(std::string_view src, char* dst,
                                        std::size_t cap, std::size_t& out_len) noexcept {
    std::size_t pos = 0;
    for (unsigned char c : src) {
        if (detail::kUnreserved[c]) {
            if (CHTTP_UNLIKELY(pos >= cap)) return false;
            dst[pos++] = static_cast<char>(c);
        } else {
            if (CHTTP_UNLIKELY(pos + 3 > cap)) return false;
            dst[pos++] = '%';
            dst[pos++] = detail::kHexDigits[c >> 4];
            dst[pos++] = detail::kHexDigits[c & 0x0F];
        }
    }
    out_len = pos;
    return true;
}

[[nodiscard]] inline std::string url_encode(std::string_view src) {
    std::string out;
    out.reserve(src.size() + src.size() / 4);
    for (unsigned char c : src) {
        if (detail::kUnreserved[c]) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(detail::kHexDigits[c >> 4]);
            out.push_back(detail::kHexDigits[c & 0x0F]);
        }
    }
    return out;
}

// Decodes into `dst[0..cap)`. If `plus_as_space` is true (application/x-www-form-urlencoded),
// '+' decodes to ' '. Rejects truncated or invalid %XX sequences.
[[nodiscard]] inline bool url_decode_to(std::string_view src, char* dst,
                                        std::size_t cap, std::size_t& out_len,
                                        bool plus_as_space = true) noexcept {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < src.size(); ++i) {
        if (CHTTP_UNLIKELY(pos >= cap)) return false;
        const unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '%') {
            if (CHTTP_UNLIKELY(i + 2 >= src.size())) return false;
            const std::int8_t hi = detail::kHexVal[static_cast<unsigned char>(src[i + 1])];
            const std::int8_t lo = detail::kHexVal[static_cast<unsigned char>(src[i + 2])];
            if (CHTTP_UNLIKELY(hi < 0 || lo < 0)) return false;
            dst[pos++] = static_cast<char>((hi << 4) | lo);
            i += 2;
        } else if (plus_as_space && c == '+') {
            dst[pos++] = ' ';
        } else {
            dst[pos++] = static_cast<char>(c);
        }
    }
    out_len = pos;
    return true;
}

[[nodiscard]] inline bool url_decode(std::string_view src, std::string& out,
                                     bool plus_as_space = true) {
    out.clear();
    out.resize(src.size());
    std::size_t len = 0;
    if (!url_decode_to(src, out.data(), out.size(), len, plus_as_space)) {
        out.clear();
        return false;
    }
    out.resize(len);
    return true;
}

} // namespace chttp::http
