#pragma once

// ============================================================================
// Zero-Copy HTTP Cookie Parser & CRLF-Safe Set-Cookie Builder (RFC 6265)
// ============================================================================

#include "chttp/core/config.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace chttp::http {

namespace detail {

[[nodiscard]] inline std::string_view trim_cookie_ws(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

[[nodiscard]] inline bool valid_cookie_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        if (c <= 0x20 || c >= 0x7F || c == '=' || c == ';' || c == ',' ||
            c == '"' || c == '\\' || c == '(' || c == ')' || c == '<' ||
            c == '>' || c == '@' || c == ':' || c == '/' || c == '[' ||
            c == ']' || c == '?' || c == '{' || c == '}') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool valid_cookie_value(std::string_view val) noexcept {
    for (unsigned char c : val) {
        if (c < 0x21 || c >= 0x7F || c == ';' || c == ',' || c == '\\' || c == '"') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool valid_attr_value(std::string_view val) noexcept {
    if (val.empty()) return false;
    for (unsigned char c : val) {
        if (c < 0x20 || c >= 0x7F || c == ';') return false;
    }
    return true;
}

} // namespace detail

// Zero-copy lookup of a single cookie from a raw `Cookie:` header value.
[[nodiscard]] inline std::string_view get_cookie(std::string_view cookie_header,
                                                 std::string_view target_name) noexcept {
    std::size_t pos = 0;
    while (pos < cookie_header.size()) {
        const std::size_t semi = cookie_header.find(';', pos);
        std::string_view pair = (semi == std::string_view::npos)
            ? cookie_header.substr(pos)
            : cookie_header.substr(pos, semi - pos);
        pair = detail::trim_cookie_ws(pair);
        const std::size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view k = detail::trim_cookie_ws(pair.substr(0, eq));
            if (k == target_name) {
                std::string_view v = detail::trim_cookie_ws(pair.substr(eq + 1));
                if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
                    v.remove_prefix(1);
                    v.remove_suffix(1);
                }
                return v;
            }
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return {};
}

// Iterates every (name, value) pair in a raw `Cookie:` header without allocations.
template<typename Callback>
inline void for_each_cookie(std::string_view cookie_header, Callback&& cb) {
    std::size_t pos = 0;
    while (pos < cookie_header.size()) {
        const std::size_t semi = cookie_header.find(';', pos);
        std::string_view pair = (semi == std::string_view::npos)
            ? cookie_header.substr(pos)
            : cookie_header.substr(pos, semi - pos);
        pair = detail::trim_cookie_ws(pair);
        const std::size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view k = detail::trim_cookie_ws(pair.substr(0, eq));
            std::string_view v = detail::trim_cookie_ws(pair.substr(eq + 1));
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
                v.remove_prefix(1);
                v.remove_suffix(1);
            }
            if (!k.empty()) cb(k, v);
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
}

enum class SameSite { None, Lax, Strict };

struct CookieOptions {
    std::string_view path = "/";
    std::string_view domain{};
    std::int64_t     max_age = -1; // < 0 omits Max-Age
    bool             http_only = true;
    bool             secure = true;
    SameSite         same_site = SameSite::Lax;
};

// Builds a validated `Set-Cookie` header value. Returns empty string on
// invalid name/value/attribute (blocks CRLF & cookie-smuggling injection).
[[nodiscard]] inline std::string build_set_cookie(std::string_view name,
                                                  std::string_view value,
                                                  const CookieOptions& opts = {}) {
    if (!detail::valid_cookie_name(name) || !detail::valid_cookie_value(value)) return {};
    if (!opts.path.empty() && !detail::valid_attr_value(opts.path)) return {};
    if (!opts.domain.empty() && !detail::valid_attr_value(opts.domain)) return {};

    std::string out;
    out.reserve(name.size() + value.size() + opts.path.size() + opts.domain.size() + 64);
    out.append(name).push_back('=');
    out.append(value);
    if (!opts.path.empty()) out.append("; Path=").append(opts.path);
    if (!opts.domain.empty()) out.append("; Domain=").append(opts.domain);
    if (opts.max_age >= 0) out.append("; Max-Age=").append(std::to_string(opts.max_age));
    if (opts.http_only) out.append("; HttpOnly");
    if (opts.secure || opts.same_site == SameSite::None) out.append("; Secure");
    switch (opts.same_site) {
        case SameSite::Lax:    out.append("; SameSite=Lax"); break;
        case SameSite::Strict: out.append("; SameSite=Strict"); break;
        case SameSite::None:   out.append("; SameSite=None"); break;
    }
    return out;
}

} // namespace chttp::http
