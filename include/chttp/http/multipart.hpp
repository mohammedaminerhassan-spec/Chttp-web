#pragma once

// ============================================================================
// Zero-Copy Multipart Form-Data Parser (RFC 7578)
// ----------------------------------------------------------------------------
// Inspired by Cinatra & uWebSockets multipart parsers:
//   - Zero heap copy for part payloads (views point into caller body)
//   - Strict boundary length & part-count limits (DoS protection)
//   - Extracts Content-Disposition name & filename cleanly
// ============================================================================

#include "chttp/core/config.hpp"
#include "chttp/core/simd.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace chttp::http {

struct MultipartPart {
    std::string_view name;
    std::string_view filename;
    std::string_view content_type;
    std::string_view data;
};

namespace detail {

[[nodiscard]] inline std::string_view extract_param(std::string_view header_val,
                                                    std::string_view key) noexcept {
    std::size_t pos = 0;
    while (pos < header_val.size()) {
        const std::size_t semi = header_val.find(';', pos);
        std::string_view seg = (semi == std::string_view::npos)
            ? header_val.substr(pos)
            : header_val.substr(pos, semi - pos);
        while (!seg.empty() && (seg.front() == ' ' || seg.front() == '\t')) seg.remove_prefix(1);
        while (!seg.empty() && (seg.back() == ' ' || seg.back() == '\t')) seg.remove_suffix(1);
        const std::size_t eq = seg.find('=');
        if (eq != std::string_view::npos) {
            std::string_view k = seg.substr(0, eq);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.remove_suffix(1);
            if (simd::eq_icase(k, key)) {
                std::string_view v = seg.substr(eq + 1);
                while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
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

} // namespace detail

// Extracts the boundary parameter from a `Content-Type: multipart/form-data; boundary=...` header.
[[nodiscard]] inline std::string_view multipart_boundary(std::string_view content_type) noexcept {
    constexpr std::size_t kMaxBoundary = 70; // RFC 2046 §5.1.1
    if (content_type.size() < 19) return {};
    const std::string_view b = detail::extract_param(content_type, "boundary");
    if (b.empty() || b.size() > kMaxBoundary) return {};
    return b;
}

// Parses every part in `body` invoking `cb(const MultipartPart&)`.
// Returns false on malformed framing or if `max_parts` is exceeded.
template<typename Callback>
[[nodiscard]] inline bool parse_multipart(std::string_view body,
                                          std::string_view boundary,
                                          Callback&& cb,
                                          std::size_t max_parts = 128) {
    if (boundary.empty() || boundary.size() > 70) return false;
    std::string delim;
    delim.reserve(boundary.size() + 4);
    delim.append("--").append(boundary);

    std::size_t pos = body.find(delim);
    if (pos == std::string_view::npos) return false;
    pos += delim.size();

    std::size_t parts = 0;
    for (;;) {
        if (pos + 2 > body.size()) return false;
        // Closing boundary "--"
        if (body[pos] == '-' && body[pos + 1] == '-') return true;
        // Standard CRLF after boundary
        if (body[pos] != '\r' || body[pos + 1] != '\n') return false;
        pos += 2;

        if (++parts > max_parts) return false;

        const std::size_t hdr_end = body.find("\r\n\r\n", pos);
        if (hdr_end == std::string_view::npos) return false;
        const std::string_view hdrs = body.substr(pos, hdr_end - pos);
        pos = hdr_end + 4;

        // Parse part headers
        MultipartPart part{};
        std::size_t hp = 0;
        while (hp < hdrs.size()) {
            const std::size_t nl = hdrs.find("\r\n", hp);
            const std::string_view line = (nl == std::string_view::npos)
                ? hdrs.substr(hp)
                : hdrs.substr(hp, nl - hp);
            const std::size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                std::string_view hname = line.substr(0, colon);
                std::string_view hval = line.substr(colon + 1);
                while (!hval.empty() && (hval.front() == ' ' || hval.front() == '\t')) hval.remove_prefix(1);
                if (simd::eq_icase(hname, "content-disposition")) {
                    part.name = detail::extract_param(hval, "name");
                    part.filename = detail::extract_param(hval, "filename");
                } else if (simd::eq_icase(hname, "content-type")) {
                    part.content_type = hval;
                }
            }
            if (nl == std::string_view::npos) break;
            hp = nl + 2;
        }

        // Locate next "\r\n--boundary"
        std::size_t next = body.find(delim, pos);
        if (next == std::string_view::npos || next < pos + 2) return false;
        if (body[next - 2] != '\r' || body[next - 1] != '\n') return false;
        part.data = body.substr(pos, (next - 2) - pos);
        cb(part);
        pos = next + delim.size();
    }
}

} // namespace chttp::http
