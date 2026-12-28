#include "chttp/http/http1_parser.hpp"
#include "chttp/core/simd.hpp"

#include <charconv>
#include <cstring>
#include <limits>

namespace chttp {

namespace {

CHTTP_FORCE_INLINE std::string_view trim_ows(std::string_view sv) noexcept {
    if (CHTTP_LIKELY(!sv.empty() && sv.front() == ' ')) {
        sv.remove_prefix(1);
        if (CHTTP_LIKELY(sv.empty() || (sv.front() != ' ' && sv.front() != '\t' &&
                                        sv.back() != ' ' && sv.back() != '\t'))) {
            return sv;
        }
    }
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

// Bare LF or NUL inside a header line is a smuggling vector (RFC 9112 §5);
// scan_header_line (below) rejects both fused into the line scan.

CHTTP_FORCE_INLINE bool has_invalid_header_name_char(std::string_view name) noexcept {
    for (unsigned char c : name) {
        const bool alpha = (c >= 0x61 && c <= 0x7A) || (c >= 0x41 && c <= 0x5A);
        const bool digit = c >= 0x30 && c <= 0x39;
        // RFC 9110 tchar punctuation: ! # $ % & ' * + - . ^ _ ` | ~
        const bool punctuation = c == 0x21 || c == 0x23 || c == 0x24 || c == 0x25 ||
            c == 0x26 || c == 0x27 || c == 0x2A || c == 0x2B || c == 0x2D ||
            c == 0x2E || c == 0x5E || c == 0x5F || c == 0x60 || c == 0x7C || c == 0x7E;
        if (!alpha && !digit && !punctuation) return true;
    }
    return false;
}

CHTTP_FORCE_INLINE bool valid_request_line(std::string_view line) noexcept {
    for (unsigned char c : line) {
        if (c < 0x20 || c == 0x7F) return false;
    }
    return true;
}

CHTTP_FORCE_INLINE bool has_invalid_header_value_char(std::string_view value) noexcept {
    for (unsigned char c : value) {
        if ((c < 0x20 && c != '\t') || c == 0x7F) return true;
    }
    return false;
}

CHTTP_FORCE_INLINE bool is_host_colon(const char* p) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        std::uint32_t w = 0;
        std::memcpy(&w, p, 4);
        return (w | 0x20202020u) == 0x74736F68u && p[4] == ':'; // "host:"
    } else {
        return ((static_cast<unsigned char>(p[0]) | 0x20u) == 'h') &&
               ((static_cast<unsigned char>(p[1]) | 0x20u) == 'o') &&
               ((static_cast<unsigned char>(p[2]) | 0x20u) == 's') &&
               ((static_cast<unsigned char>(p[3]) | 0x20u) == 't') &&
               p[4] == ':';
    }
}

CHTTP_FORCE_INLINE const char* find_cr_fast(const char* p, const char* end) noexcept {
    return simd::find_byte(p, static_cast<std::size_t>(end - p), '\r');
}

CHTTP_FORCE_INLINE const char* find_char_fast(const char* p, const char* end, char target) noexcept {
    return simd::find_byte(p, static_cast<std::size_t>(end - p), target);
}

// Single-pass header-line scan: finds CRLF end + first ':' while rejecting
// bare LF/NUL anywhere before the CR (smuggling guard fused into the same
// pass instead of a second scan over the value). `cr==nullptr && !bad`
// means "line not complete yet".
struct HeaderLineScan {
    const char* cr = nullptr;
    const char* colon = nullptr;
    bool        bad = false;
};

CHTTP_FORCE_INLINE HeaderLineScan scan_header_line(const char* p, const char* end) noexcept {
    HeaderLineScan r;
    const std::size_t len = static_cast<std::size_t>(end - p);
    std::size_t i = 0;
#if defined(__AVX2__)
    if (len >= 32) {
        const __m256i vcr  = _mm256_set1_epi8('\r');
        const __m256i vlf  = _mm256_set1_epi8('\n');
        const __m256i vnul = _mm256_set1_epi8('\0');
        const __m256i vcol = _mm256_set1_epi8(':');
        while (i + 32 <= len) {
            const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
            const unsigned crm = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vcr)));
            const unsigned spc = crm |
                static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vlf))) |
                static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vnul)));
            const unsigned cm = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vcol)));
            if (spc != 0) {
                const std::size_t first = static_cast<std::size_t>(std::countr_zero(spc));
                if ((crm & (1u << first)) != 0) {
                    r.cr = p + i + first;
                    if (!r.colon && cm != 0) {
                        const unsigned before = (first == 0) ? 0u : (cm & ((1u << first) - 1u));
                        if (before != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(before));
                    }
                    return r;
                }
                r.bad = true; // LF or NUL before any CR
                return r;
            }
            if (!r.colon && cm != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(cm));
            i += 32;
        }
    }
#endif
#if defined(__SSE2__)
    // Fast 16-byte SIMD path for typical single-request headers (e.g. "Host: 127.0.0.1:18080\r\n" = 23 B)
    // that fall just below the 32-byte AVX2 threshold.
    if (i + 16 <= len) {
        const __m128i vcr  = _mm_set1_epi8('\r');
        const __m128i vlf  = _mm_set1_epi8('\n');
        const __m128i vnul = _mm_set1_epi8('\0');
        const __m128i vcol = _mm_set1_epi8(':');
        while (i + 16 <= len) {
            const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
            const unsigned crm = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vcr)));
            const unsigned spc = crm |
                static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vlf))) |
                static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vnul)));
            const unsigned cm = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vcol)));
            if (spc != 0) {
                const std::size_t first = static_cast<std::size_t>(std::countr_zero(spc));
                if ((crm & (1u << first)) != 0) {
                    r.cr = p + i + first;
                    if (!r.colon && cm != 0) {
                        const unsigned before = (first == 0) ? 0u : (cm & ((1u << first) - 1u));
                        if (before != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(before));
                    }
                    return r;
                }
                r.bad = true;
                return r;
            }
            if (!r.colon && cm != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(cm));
            i += 16;
        }
    }
#endif
    // SWAR tail / small lines (also the NEON path): word-at-a-time
    // zero-byte detection for CR/LF/NUL (+colon tracked), candidate words
    // verified scalar-wise (SWAR borrow false positives can't escape).
    const std::uint64_t ones = 0x0101010101010101ULL;
    const std::uint64_t highs = 0x8080808080808080ULL;
    auto zero_hits = [&](std::uint64_t v, std::uint64_t bc) noexcept -> std::uint64_t {
        const std::uint64_t x = v ^ bc;
        return (x - ones) & ~x & highs;
    };
    const std::uint64_t bcr = ones * static_cast<std::uint64_t>(static_cast<unsigned char>('\r'));
    const std::uint64_t blf = ones * static_cast<std::uint64_t>(static_cast<unsigned char>('\n'));
    const std::uint64_t bnul = 0;
    const std::uint64_t bcol = ones * static_cast<std::uint64_t>(static_cast<unsigned char>(':'));
    while (i + 8 <= len) {
        std::uint64_t v = 0;
        std::memcpy(&v, p + i, 8);
        const std::uint64_t special = zero_hits(v, bcr) | zero_hits(v, blf) | zero_hits(v, bnul);
        if (special != 0 || (!r.colon && zero_hits(v, bcol) != 0)) {
            for (std::size_t j = 0; j < 8; ++j) {
                const char c = p[i + j];
                if (c == '\n' || c == '\0') { r.bad = true; return r; }
                if (c == '\r') { r.cr = p + i + j; return r; }
                if (c == ':' && !r.colon) r.colon = p + i + j;
            }
        }
        i += 8;
    }
    for (; i < len; ++i) {
        const char c = p[i];
        if (c == '\n' || c == '\0') { r.bad = true; return r; }
        if (c == '\r') { r.cr = p + i; return r; }
        if (c == ':' && !r.colon) r.colon = p + i;
    }
    return r;
}

CHTTP_FORCE_INLINE bool parse_size_dec(std::string_view sv, std::size_t& out) noexcept {
    if (CHTTP_UNLIKELY(sv.empty())) return false;
    constexpr std::size_t kMaxVal = (std::numeric_limits<std::size_t>::max)();
    std::size_t val = 0;
    for (char ch : sv) {
        const unsigned d = static_cast<unsigned>(ch - '0');
        if (CHTTP_UNLIKELY(d > 9u)) return false;
        if (CHTTP_UNLIKELY(val > (kMaxVal - d) / 10u)) return false;
        val = val * 10u + d;
    }
    out = val;
    return true;
}

CHTTP_FORCE_INLINE bool header_has_token_icase(std::string_view val, std::string_view token) noexcept {
    while (!val.empty()) {
        const char* comma = simd::find_byte(val.data(), val.size(), ',');
        std::string_view part = comma ? val.substr(0, static_cast<std::size_t>(comma - val.data())) : val;
        if (simd::eq_icase(trim_ows(part), token)) return true;
        if (!comma) break;
        val.remove_prefix(static_cast<std::size_t>(comma - val.data()) + 1);
    }
    return false;
}

CHTTP_FORCE_INLINE bool is_chunked_encoding(std::string_view val) noexcept {
    // Reject ambiguous/stacked encodings (RFC 9112 smuggling guard):
    // accept only a single "chunked" transfer coding.
    return simd::eq_icase_lower_lit(trim_ows(val), "chunked");
}

CHTTP_FORCE_INLINE bool parse_size_hex(std::string_view sv, std::size_t& out) noexcept {
    if (sv.empty()) return false;
    if (const char* semi = simd::find_byte(sv.data(), sv.size(), ';')) {
        sv = sv.substr(0, static_cast<std::size_t>(semi - sv.data()));
    }
    sv = trim_ows(sv);
    if (sv.empty()) return false;
    std::size_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 16);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
    out = val;
    return true;
}

} // namespace

// ============================================================================
// Single-Pass Zero-Copy SIMD HTTP/1.1 Request Parser
// ----------------------------------------------------------------------------
// Scans the buffer ONCE (no redundant find_header_end pre-scan!), parsing
// method, target, query, version, headers, and semantic flags in one sweep.
// ============================================================================
ParseResult Http1Parser::parse_request(std::string_view buf, HttpRequest& out,
                                       std::size_t& consumed) noexcept {
    consumed = 0;
    out.reset();

    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    // 1. Parse request line: METHOD SP TARGET SP HTTP/1.x\r\n
    // AVX2 fast path: one 32-byte load yields CR/SP/? masks for the whole
    // line (the common case). Any doubt falls back to the generic path
    // below, which reproduces every Error/Incomplete outcome exactly.
    const char* p = nullptr;
    bool line_parsed_fast = false;
#if defined(__AVX2__)
    if (len >= 32) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data));
        const int cr_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8('\r')));
        if (CHTTP_LIKELY(cr_mask != 0)) {
            const std::size_t cr_pos = static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(cr_mask)));
            const int sp_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8(' ')));
            const unsigned sp_before = static_cast<unsigned>(sp_mask) & ((1u << cr_pos) - 1u);
            const unsigned sp_rest = sp_before & (sp_before - 1u);
            if (CHTTP_LIKELY(cr_pos + 1 < len && data[cr_pos + 1] == '\n' && sp_before != 0 && sp_rest != 0)) {
                const std::size_t sp1_pos = static_cast<std::size_t>(std::countr_zero(sp_before));
                // countr_zero(sp_rest) is already the absolute bit offset from `data`.
                const std::size_t sp2_pos = static_cast<std::size_t>(std::countr_zero(sp_rest));
                const std::size_t target_len = sp2_pos - sp1_pos - 1;
                const std::size_t ver_off = sp2_pos + 1;
                const std::size_t ver_len = cr_pos - ver_off;
                const HttpMethod m = (CHTTP_LIKELY(sp1_pos == 3 && data[0] == 'G' && data[1] == 'E' && data[2] == 'T'))
                                         ? HttpMethod::GET
                                         : parse_method({data, sp1_pos});
                std::uint64_t ver_word = 0;
                if (CHTTP_LIKELY(ver_len == 8)) std::memcpy(&ver_word, data + ver_off, 8);
                const bool is11 = (std::endian::native == std::endian::little)
                                      ? (ver_len == 8 && ver_word == 0x312E312F50545448ULL) // "HTTP/1.1"
                                      : (ver_len == 8 && std::memcmp(data + ver_off, "HTTP/1.1", 8) == 0);
                const bool is10 = !is11 && ((std::endian::native == std::endian::little)
                                      ? (ver_len == 8 && ver_word == 0x302E312F50545448ULL) // "HTTP/1.0"
                                      : (ver_len == 8 && std::memcmp(data + ver_off, "HTTP/1.0", 8) == 0));
                if (CHTTP_LIKELY(valid_request_line({data, cr_pos}) && m != HttpMethod::UNKNOWN && target_len > 0 && target_len <= kMaxUriLength && (is11 || is10))) {
                    out.method = m;
                    out.target = {data + sp1_pos + 1, target_len};
                    const int q_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8('?')));
                    if (CHTTP_UNLIKELY(q_mask != 0)) {
                        // '?' must lie strictly between sp1 and sp2 (inside target).
                        const unsigned q_range = ((1u << sp2_pos) - 1u) & ~((1u << (sp1_pos + 1)) - 1u);
                        const unsigned q_bits = static_cast<unsigned>(q_mask) & q_range;
                        if (q_bits != 0) {
                            const std::size_t q_pos = static_cast<std::size_t>(std::countr_zero(q_bits));
                            const std::size_t qrel = q_pos - (sp1_pos + 1);
                            out.path  = out.target.substr(0, qrel);
                            out.query = out.target.substr(qrel + 1);
                        } else {
                            out.path = out.target;
                        }
                    } else {
                        out.path = out.target;
                    }
                    out.minor_version = is11 ? 1 : 0;
                    out.keep_alive    = is11;
                    p = data + cr_pos + 2;
                    line_parsed_fast = true;
                }
            }
        }
    }
#endif
    if (!line_parsed_fast) {
        const char* line_end = find_cr_fast(data, end);
        if (CHTTP_UNLIKELY(!line_end)) {
            return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;
        if (CHTTP_UNLIKELY(!valid_request_line({data, static_cast<std::size_t>(line_end - data)}))) return ParseResult::Error;

        const char* sp1 = find_char_fast(data, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp1)) return ParseResult::Error;

        out.method = parse_method({data, static_cast<std::size_t>(sp1 - data)});
        if (CHTTP_UNLIKELY(out.method == HttpMethod::UNKNOWN)) return ParseResult::Error;

        const char* target_start = sp1 + 1;
        const char* sp2 = find_char_fast(target_start, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp2)) return ParseResult::Error;

        out.target = {target_start, static_cast<std::size_t>(sp2 - target_start)};
        if (CHTTP_UNLIKELY(out.target.empty() || out.target.size() > kMaxUriLength)) return ParseResult::Error;

        if (const char* q = find_char_fast(target_start, sp2, '?')) {
            const std::size_t qpos = static_cast<std::size_t>(q - target_start);
            out.path = out.target.substr(0, qpos);
            out.query = out.target.substr(qpos + 1);
        } else {
            out.path = out.target;
        }

        const std::size_t ver_len = static_cast<std::size_t>(line_end - (sp2 + 1));
        if (CHTTP_LIKELY(ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.1", 8) == 0)) {
            out.minor_version = 1;
            out.keep_alive = true;
        } else if (ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.0", 8) == 0) {
            out.minor_version = 0;
            out.keep_alive = false;
        } else {
            return ParseResult::Error;
        }
        p = line_end + 2;
    }

    // 2. Parse headers line-by-line until empty CRLF line (single pass!)
    std::size_t header_block_len = 0;
    bool has_content_length = false;
    bool has_transfer_encoding = false;
    bool has_host = false;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;

        // Fast empty-line check ("\r\n")
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        // Reject obs-fold (leading SP/HTAB) per RFC 9112 §5.2
        if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

        // Ultra-fast single-pass "Host: <val>\r\n" inline scan: skips the
        // generic SSE2/SWAR header scanner + colon lookup when the line is
        // "Host:" (present in virtually every HTTP/1.1 request).
        if (CHTTP_LIKELY(end - p >= 7 && is_host_colon(p))) {
            const char* vp = p + 5;
            const char* nl = nullptr;
            bool bad = false;
            while (vp < end) {
                const unsigned char ch = static_cast<unsigned char>(*vp);
                if (ch == '\r') { nl = vp; break; }
                if (CHTTP_UNLIKELY(ch == '\n' || ch == '\0')) { bad = true; break; }
                ++vp;
            }
            if (CHTTP_UNLIKELY(bad)) return ParseResult::Error;
            if (CHTTP_UNLIKELY(!nl)) {
                return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
            }
            if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(nl[1] != '\n' || has_host)) return ParseResult::Error;
            const std::string_view value = trim_ows({p + 5, static_cast<std::size_t>(nl - (p + 5))});
            if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;
            if (CHTTP_UNLIKELY(!out.headers.push_back(Header{{p, 4}, value}))) {
                return ParseResult::Error;
            }
            has_host = true;
            p = nl + 2;
            continue;
        }

        const HeaderLineScan scan = scan_header_line(p, end);
        if (CHTTP_UNLIKELY(scan.bad)) return ParseResult::Error; // bare LF/NUL before CR
        const char* nl = scan.cr;
        if (CHTTP_UNLIKELY(!nl)) {
            return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        const char* colon = scan.colon;
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
        // Bare LF/NUL anywhere before the CR was already rejected by the scan.
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});
        if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error; // Reject header flood (> kMaxHeaders)
        }

        // Switch on header name length (branch-minimal lowercase literal compare!)
        switch (name.size()) {
            case 4:
                if (simd::eq_icase_lower_lit(name, "host")) {
                    if (has_host) return ParseResult::Error;
                    has_host = true;
                }
                break;
            case 7:
                if (simd::eq_icase_lower_lit(name, "upgrade") &&
                    simd::eq_icase_lower_lit(value, "websocket")) {
                    out.is_websocket = true;
                }
                break;
            case 10:
                if (simd::eq_icase_lower_lit(name, "connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase_lower_lit(name, "content-length")) {
                    std::size_t cl = 0;
                    if (CHTTP_UNLIKELY(!parse_size_dec(value, cl))) return ParseResult::Error;
                    if (CHTTP_UNLIKELY(has_content_length && cl != out.content_length)) {
                        return ParseResult::Error; // Conflicting Content-Length (smuggling guard)
                    }
                    has_content_length = true;
                    out.content_length = cl;
                }
                break;
            case 17:
                if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                    if (CHTTP_UNLIKELY(has_transfer_encoding || !is_chunked_encoding(value))) {
                        return ParseResult::Error; // Reject duplicate or non-chunked TE
                    }
                    has_transfer_encoding = true;
                    out.chunked = true;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    // RFC 9112 §3.2: HTTP/1.1 requests MUST include Host
    if (CHTTP_UNLIKELY(out.minor_version == 1 && !has_host)) {
        return ParseResult::Error;
    }

    // Reject ANY Content-Length + Transfer-Encoding combination (RFC 9112 §6.3)
    if (CHTTP_UNLIKELY(has_transfer_encoding && has_content_length)) {
        return ParseResult::Error;
    }

    // 3. Extract body (overflow-safe subtraction check)
    if (CHTTP_UNLIKELY(out.chunked)) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (CHTTP_UNLIKELY(out.content_length > 0)) {
        if (len - header_block_len < out.content_length) {
            return ParseResult::Incomplete;
        }
        out.body = buf.substr(header_block_len, out.content_length);
        consumed = header_block_len + out.content_length;
        return ParseResult::Complete;
    }

    consumed = header_block_len;
    return ParseResult::Complete;
}

ParseResult Http1Parser::parse_request_incremental(std::string_view buf, HttpRequest& out,
                                                   std::size_t& consumed,
                                                   IncrementalState& st) noexcept {
    consumed = 0;
    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    if (!st.line_done) {
        const char* line_end = find_cr_fast(data, end);
        if (CHTTP_UNLIKELY(!line_end)) {
            return len > (kMaxUriLength + 1024) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;
        if (CHTTP_UNLIKELY(!valid_request_line({data, static_cast<std::size_t>(line_end - data)}))) return ParseResult::Error;

        const char* sp1 = find_char_fast(data, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp1)) return ParseResult::Error;
        st.method = parse_method({data, static_cast<std::size_t>(sp1 - data)});
        if (CHTTP_UNLIKELY(st.method == HttpMethod::UNKNOWN)) return ParseResult::Error;

        const char* target_start = sp1 + 1;
        const char* sp2 = find_char_fast(target_start, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp2)) return ParseResult::Error;

        st.target_off = static_cast<std::uint32_t>(target_start - data);
        st.target_len = static_cast<std::uint32_t>(sp2 - target_start);
        if (CHTTP_UNLIKELY(st.target_len == 0 || st.target_len > kMaxUriLength)) return ParseResult::Error;

        st.path_off = st.target_off;
        st.path_len = st.target_len;
        st.query_off = st.target_off + st.target_len;
        st.query_len = 0;
        if (const char* q = find_char_fast(target_start, sp2, '?')) {
            const std::size_t qpos = static_cast<std::size_t>(q - target_start);
            st.path_len = static_cast<std::uint32_t>(qpos);
            st.query_off = st.target_off + static_cast<std::uint32_t>(qpos) + 1;
            st.query_len = st.target_len - static_cast<std::uint32_t>(qpos) - 1;
        }

        const std::size_t ver_len = static_cast<std::size_t>(line_end - (sp2 + 1));
        if (CHTTP_LIKELY(ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.1", 8) == 0)) {
            st.minor_version = 1;
            st.keep_alive = true;
        } else if (ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.0", 8) == 0) {
            st.minor_version = 0;
            st.keep_alive = false;
        } else {
            return ParseResult::Error;
        }
        st.pos = static_cast<std::size_t>((line_end + 2) - data);
        st.line_done = true;
        st.stage = 1;
    }

    if (st.stage == 1) {
        for (;;) {
            if (CHTTP_UNLIKELY(st.pos >= len)) return ParseResult::Incomplete;
            const char* p = data + st.pos;

            if (p[0] == '\r') {
                if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
                if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
                st.header_end = static_cast<std::uint32_t>(st.pos + 2);
                st.pos += 2;
                st.headers_done = true;
                st.stage = 2;
                if (CHTTP_UNLIKELY(st.minor_version == 1 && !st.has_host)) return ParseResult::Error;
                if (CHTTP_UNLIKELY(st.has_te && st.has_cl)) return ParseResult::Error;
                break;
            }

            if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

            const HeaderLineScan scan = scan_header_line(p, end);
            if (CHTTP_UNLIKELY(scan.bad)) return ParseResult::Error;
            const char* nl = scan.cr;
            if (CHTTP_UNLIKELY(!nl)) {
                return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
            }
            if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

            std::string_view name;
            std::string_view value;
            if (CHTTP_LIKELY(nl - p >= 5 && is_host_colon(p))) {
                if (CHTTP_UNLIKELY(st.has_host)) return ParseResult::Error;
                name = {p, 4};
                value = trim_ows({p + 5, static_cast<std::size_t>(nl - (p + 5))});
                if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;
                if (CHTTP_UNLIKELY(!st.headers.push(HeaderOff{
                        static_cast<std::uint32_t>(name.data() - data), static_cast<std::uint32_t>(name.size()),
                        static_cast<std::uint32_t>(value.data() - data), static_cast<std::uint32_t>(value.size())}))) {
                    return ParseResult::Error;
                }
                st.has_host = true;
                st.pos = static_cast<std::size_t>((nl + 2) - data);
                continue;
            }

            const char* colon = scan.colon;
            if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;
            name = {p, static_cast<std::size_t>(colon - p)};
            if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
            value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});
            if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;
            if (CHTTP_UNLIKELY(!st.headers.push(HeaderOff{
                    static_cast<std::uint32_t>(name.data() - data), static_cast<std::uint32_t>(name.size()),
                    static_cast<std::uint32_t>(value.data() - data), static_cast<std::uint32_t>(value.size())}))) {
                return ParseResult::Error;
            }

            switch (name.size()) {
                case 4:
                    if (simd::eq_icase_lower_lit(name, "host")) {
                        if (st.has_host) return ParseResult::Error;
                        st.has_host = true;
                    }
                    break;
                case 6:
                    if (simd::eq_icase_lower_lit(name, "expect") &&
                        simd::eq_icase(value, "100-continue")) {
                        st.expect_100 = true;
                    }
                    break;
                case 7:
                    if (simd::eq_icase_lower_lit(name, "upgrade") &&
                        simd::eq_icase_lower_lit(value, "websocket")) {
                        st.is_websocket = true;
                    }
                    break;
                case 10:
                    if (simd::eq_icase_lower_lit(name, "connection")) {
                        if (header_has_token_icase(value, "close")) st.keep_alive = false;
                        else if (header_has_token_icase(value, "keep-alive")) st.keep_alive = true;
                    }
                    break;
                case 14:
                    if (simd::eq_icase_lower_lit(name, "content-length")) {
                        std::size_t cl = 0;
                        if (CHTTP_UNLIKELY(!parse_size_dec(value, cl))) return ParseResult::Error;
                        if (CHTTP_UNLIKELY(st.has_cl && cl != st.content_length)) return ParseResult::Error;
                        st.has_cl = true;
                        st.content_length = cl;
                    }
                    break;
                case 17:
                    if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                        if (CHTTP_UNLIKELY(st.has_te || !is_chunked_encoding(value))) return ParseResult::Error;
                        st.has_te = true;
                        st.chunked = true;
                    }
                    break;
                default:
                    break;
            }
            st.pos = static_cast<std::size_t>((nl + 2) - data);
        }
    }

    auto fill_out = [&](std::string_view body) noexcept {
        out.reset();
        out.method = st.method;
        out.minor_version = st.minor_version;
        out.keep_alive = st.keep_alive;
        out.chunked = st.chunked;
        out.is_websocket = st.is_websocket;
        out.content_length = st.content_length;
        out.target = {data + st.target_off, st.target_len};
        out.path = {data + st.path_off, st.path_len};
        out.query = {data + st.query_off, st.query_len};
        out.body = body;
        for (std::size_t i = 0; i < st.headers.count; ++i) {
            const HeaderOff& ho = st.headers.items[i];
            (void)out.headers.push_back(Header{{data + ho.name_off, ho.name_len},
                                               {data + ho.val_off, ho.val_len}});
        }
    };

    if (CHTTP_UNLIKELY(st.chunked)) {
        fill_out(buf.substr(st.header_end));
        consumed = st.header_end;
        return ParseResult::Complete;
    }
    if (CHTTP_UNLIKELY(st.content_length > 0)) {
        const std::size_t total = static_cast<std::size_t>(st.header_end) + st.content_length;
        if (len < total) return ParseResult::Incomplete;
        fill_out({data + st.header_end, st.content_length});
        consumed = total;
        return ParseResult::Complete;
    }
    fill_out({});
    consumed = st.header_end;
    return ParseResult::Complete;
}

ParseResult Http1Parser::parse_response(std::string_view buf, HttpResponseView& out,
                                        std::size_t& consumed, bool head_only) noexcept {
    consumed = 0;
    out.reset();

    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    const char* line_end = simd::find_byte(data, len, '\r');
    if (CHTTP_UNLIKELY(!line_end)) {
        return len > 65536 ? ParseResult::Error : ParseResult::Incomplete;
    }
    if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
    if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;

    const std::string_view status_line(data, static_cast<std::size_t>(line_end - data));
    if (CHTTP_UNLIKELY(status_line.size() < 12 || has_invalid_header_value_char(status_line))) {
        return ParseResult::Error;
    }

    if (CHTTP_LIKELY(std::memcmp(status_line.data(), "HTTP/1.1", 8) == 0)) {
        out.minor_version = 1;
        out.keep_alive = true;
    } else if (std::memcmp(status_line.data(), "HTTP/1.0", 8) == 0) {
        out.minor_version = 0;
        out.keep_alive = false;
    } else {
        return ParseResult::Error;
    }

    if (CHTTP_UNLIKELY(status_line[8] != ' ')) return ParseResult::Error;
    int code = 0;
    const auto [ptr, ec] = std::from_chars(status_line.data() + 9, status_line.data() + 12, code, 10);
    if (ec != std::errc{} || ptr != status_line.data() + 12) return ParseResult::Error;
    out.status_code = code;

    if (status_line.size() > 13 && status_line[12] == ' ') {
        out.reason = status_line.substr(13);
    }

    const char* p = line_end + 2;
    std::size_t header_block_len = 0;
    bool has_content_length = false;
    bool has_transfer_encoding = false;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

        const HeaderLineScan scan = scan_header_line(p, end);
        if (CHTTP_UNLIKELY(scan.bad)) return ParseResult::Error;
        const char* nl = scan.cr;
        if (CHTTP_UNLIKELY(!nl)) {
            return len > 65536 ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        const char* colon = scan.colon;
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
        // Bare LF/NUL anywhere before the CR was already rejected by the scan.
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});
        if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error;
        }

        switch (name.size()) {
            case 10:
                if (simd::eq_icase_lower_lit(name, "connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase_lower_lit(name, "content-length")) {
                    std::size_t cl = 0;
                    if (!parse_size_dec(value, cl)) return ParseResult::Error;
                    if (has_content_length && cl != out.content_length) return ParseResult::Error;
                    has_content_length = true;
                    out.content_length = cl;
                }
                break;
            case 17:
                if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                    if (has_transfer_encoding) return ParseResult::Error;
                    has_transfer_encoding = true;
                    if (is_chunked_encoding(value)) out.chunked = true;
                    else return ParseResult::Error;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    if (CHTTP_UNLIKELY(has_transfer_encoding && has_content_length)) {
        return ParseResult::Error;
    }

    if (head_only || out.status_code == 204 || out.status_code == 304 ||
        (out.status_code >= 100 && out.status_code < 200)) {
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (out.chunked) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (out.content_length > 0) {
        if (len - header_block_len < out.content_length) {
            return ParseResult::Incomplete;
        }
        out.body = buf.substr(header_block_len, out.content_length);
        consumed = header_block_len + out.content_length;
        return ParseResult::Complete;
    }

    consumed = header_block_len;
    return ParseResult::Complete;
}

ParseResult Http1Parser::decode_chunked(std::string_view src, char* dst, std::size_t dst_cap,
                                        std::size_t& out_decoded, std::size_t& out_consumed) noexcept {
    out_decoded = 0;
    out_consumed = 0;

    std::size_t pos = 0;
    while (pos < src.size()) {
        const char* cr = simd::find_byte(src.data() + pos, src.size() - pos, '\r');
        if (!cr || static_cast<std::size_t>((cr - src.data()) + 1) >= src.size() || cr[1] != '\n') {
            return ParseResult::Incomplete;
        }
        const std::size_t line_len = static_cast<std::size_t>(cr - (src.data() + pos));
        std::size_t chunk_size = 0;
        if (!parse_size_hex(src.substr(pos, line_len), chunk_size)) {
            return ParseResult::Error;
        }
        pos += line_len + 2;

        if (chunk_size == 0) {
            // Validate trailer syntax before discarding it. Invalid trailer
            // fields must not be silently accepted as a valid message end.
            std::size_t trailer_count = 0;
            for (;;) {
                if (src.size() - pos < 2) return ParseResult::Incomplete;
                if (src[pos] == '\r' && src[pos + 1] == '\n') {
                    out_consumed = pos + 2;
                    return ParseResult::Complete;
                }
                const char* start = src.data() + pos;
                const std::size_t remain = src.size() - pos;
                const char* tcr = simd::find_byte(start, remain, '\r');
                const char* tlf = simd::find_byte(start, remain, '\n');
                const char* tnul = simd::find_byte(start, remain, '\0');
                if ((tlf && (!tcr || tlf < tcr)) || (tnul && (!tcr || tnul < tcr))) {
                    return ParseResult::Error;
                }
                if (!tcr) return ParseResult::Incomplete;
                if (static_cast<std::size_t>(tcr - src.data()) + 1 >= src.size()) return ParseResult::Incomplete;
                if (tcr[1] != '\n') return ParseResult::Error;

                const std::string_view line(start, static_cast<std::size_t>(tcr - start));
                if (line.empty() || line.front() == ' ' || line.front() == '\t' ||
                    ++trailer_count > kMaxHeaders) return ParseResult::Error;
                const std::size_t colon = line.find(':');
                if (colon == std::string_view::npos || colon == 0) return ParseResult::Error;
                const std::string_view name = line.substr(0, colon);
                if (has_invalid_header_name_char(name)) return ParseResult::Error;
                for (unsigned char ch : line.substr(colon + 1)) {
                    if ((ch < 0x20 && ch != '\t') || ch == 0x7F) return ParseResult::Error;
                }
                pos = static_cast<std::size_t>(tcr - src.data()) + 2;
            }
        }

        // Overflow-safe bounds checks.
        if (src.size() - pos < 2 || chunk_size > src.size() - pos - 2) return ParseResult::Incomplete;
        if (out_decoded > dst_cap || chunk_size > dst_cap - out_decoded || (chunk_size > 0 && !dst)) {
            return ParseResult::Error;
        }
        if (chunk_size > 0) std::memcpy(dst + out_decoded, src.data() + pos, chunk_size);
        out_decoded += chunk_size;
        pos += chunk_size;
        if (src[pos] != '\r' || src[pos + 1] != '\n') return ParseResult::Error;
        pos += 2;
    }
    return ParseResult::Incomplete;
}

} // namespace chttp

CHTTP_FORCE_INLINE bool valid_request_line(std::string_view line) noexcept {
    for (unsigned char c : line) {
        if (c < 0x20 || c == 0x7F) return false;
    }
    return true;
}

CHTTP_FORCE_INLINE bool has_invalid_header_value_char(std::string_view value) noexcept {
    for (unsigned char c : value) {
        if ((c < 0x20 && c != '\t') || c == 0x7F) return true;
    }
    return false;
}

CHTTP_FORCE_INLINE bool is_host_colon(const char* p) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        std::uint32_t w = 0;
        std::memcpy(&w, p, 4);
        return (w | 0x20202020u) == 0x74736F68u && p[4] == ':'; // "host:"
    } else {
        return ((static_cast<unsigned char>(p[0]) | 0x20u) == 'h') &&
               ((static_cast<unsigned char>(p[1]) | 0x20u) == 'o') &&
               ((static_cast<unsigned char>(p[2]) | 0x20u) == 's') &&
               ((static_cast<unsigned char>(p[3]) | 0x20u) == 't') &&
               p[4] == ':';
    }
}

CHTTP_FORCE_INLINE const char* find_cr_fast(const char* p, const char* end) noexcept {
    return simd::find_byte(p, static_cast<std::size_t>(end - p), '\r');
}

CHTTP_FORCE_INLINE const char* find_char_fast(const char* p, const char* end, char target) noexcept {
    return simd::find_byte(p, static_cast<std::size_t>(end - p), target);
}

// Single-pass header-line scan: finds CRLF end + first ':' while rejecting
// bare LF/NUL anywhere before the CR (smuggling guard fused into the same
// pass instead of a second scan over the value). `cr==nullptr && !bad`
// means "line not complete yet".
struct HeaderLineScan {
    const char* cr = nullptr;
    const char* colon = nullptr;
    bool        bad = false;
};

CHTTP_FORCE_INLINE HeaderLineScan scan_header_line(const char* p, const char* end) noexcept {
    HeaderLineScan r;
    const std::size_t len = static_cast<std::size_t>(end - p);
    std::size_t i = 0;
#if defined(__AVX2__)
    if (len >= 32) {
        const __m256i vcr  = _mm256_set1_epi8('\r');
        const __m256i vlf  = _mm256_set1_epi8('\n');
        const __m256i vnul = _mm256_set1_epi8('\0');
        const __m256i vcol = _mm256_set1_epi8(':');
        while (i + 32 <= len) {
            const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
            const unsigned crm = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vcr)));
            const unsigned spc = crm |
                static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vlf))) |
                static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vnul)));
            const unsigned cm = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, vcol)));
            if (spc != 0) {
                const std::size_t first = static_cast<std::size_t>(std::countr_zero(spc));
                if ((crm & (1u << first)) != 0) {
                    r.cr = p + i + first;
                    if (!r.colon && cm != 0) {
                        const unsigned before = (first == 0) ? 0u : (cm & ((1u << first) - 1u));
                        if (before != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(before));
                    }
                    return r;
                }
                r.bad = true; // LF or NUL before any CR
                return r;
            }
            if (!r.colon && cm != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(cm));
            i += 32;
        }
    }
#endif
#if defined(__SSE2__)
    // Fast 16-byte SIMD path for typical single-request headers (e.g. "Host: 127.0.0.1:18080\r\n" = 23 B)
    // that fall just below the 32-byte AVX2 threshold.
    if (i + 16 <= len) {
        const __m128i vcr  = _mm_set1_epi8('\r');
        const __m128i vlf  = _mm_set1_epi8('\n');
        const __m128i vnul = _mm_set1_epi8('\0');
        const __m128i vcol = _mm_set1_epi8(':');
        while (i + 16 <= len) {
            const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
            const unsigned crm = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vcr)));
            const unsigned spc = crm |
                static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vlf))) |
                static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vnul)));
            const unsigned cm = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, vcol)));
            if (spc != 0) {
                const std::size_t first = static_cast<std::size_t>(std::countr_zero(spc));
                if ((crm & (1u << first)) != 0) {
                    r.cr = p + i + first;
                    if (!r.colon && cm != 0) {
                        const unsigned before = (first == 0) ? 0u : (cm & ((1u << first) - 1u));
                        if (before != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(before));
                    }
                    return r;
                }
                r.bad = true;
                return r;
            }
            if (!r.colon && cm != 0) r.colon = p + i + static_cast<std::size_t>(std::countr_zero(cm));
            i += 16;
        }
    }
#endif
    // SWAR tail / small lines (also the NEON path): word-at-a-time
    // zero-byte detection for CR/LF/NUL (+colon tracked), candidate words
    // verified scalar-wise (SWAR borrow false positives can't escape).
    const std::uint64_t ones = 0x0101010101010101ULL;
    const std::uint64_t highs = 0x8080808080808080ULL;
    auto zero_hits = [&](std::uint64_t v, std::uint64_t bc) noexcept -> std::uint64_t {
        const std::uint64_t x = v ^ bc;
        return (x - ones) & ~x & highs;
    };
    const std::uint64_t bcr = ones * static_cast<std::uint64_t>(static_cast<unsigned char>('\r'));
    const std::uint64_t blf = ones * static_cast<std::uint64_t>(static_cast<unsigned char>('\n'));
    const std::uint64_t bnul = 0;
    const std::uint64_t bcol = ones * static_cast<std::uint64_t>(static_cast<unsigned char>(':'));
    while (i + 8 <= len) {
        std::uint64_t v = 0;
        std::memcpy(&v, p + i, 8);
        const std::uint64_t special = zero_hits(v, bcr) | zero_hits(v, blf) | zero_hits(v, bnul);
        if (special != 0 || (!r.colon && zero_hits(v, bcol) != 0)) {
            for (std::size_t j = 0; j < 8; ++j) {
                const char c = p[i + j];
                if (c == '\n' || c == '\0') { r.bad = true; return r; }
                if (c == '\r') { r.cr = p + i + j; return r; }
                if (c == ':' && !r.colon) r.colon = p + i + j;
            }
        }
        i += 8;
    }
    for (; i < len; ++i) {
        const char c = p[i];
        if (c == '\n' || c == '\0') { r.bad = true; return r; }
        if (c == '\r') { r.cr = p + i; return r; }
        if (c == ':' && !r.colon) r.colon = p + i;
    }
    return r;
}

CHTTP_FORCE_INLINE bool parse_size_dec(std::string_view sv, std::size_t& out) noexcept {
    if (CHTTP_UNLIKELY(sv.empty())) return false;
    constexpr std::size_t kMaxVal = (std::numeric_limits<std::size_t>::max)();
    std::size_t val = 0;
    for (char ch : sv) {
        const unsigned d = static_cast<unsigned>(ch - '0');
        if (CHTTP_UNLIKELY(d > 9u)) return false;
        if (CHTTP_UNLIKELY(val > (kMaxVal - d) / 10u)) return false;
        val = val * 10u + d;
    }
    out = val;
    return true;
}

CHTTP_FORCE_INLINE bool header_has_token_icase(std::string_view val, std::string_view token) noexcept {
    while (!val.empty()) {
        const char* comma = simd::find_byte(val.data(), val.size(), ',');
        std::string_view part = comma ? val.substr(0, static_cast<std::size_t>(comma - val.data())) : val;
        if (simd::eq_icase(trim_ows(part), token)) return true;
        if (!comma) break;
        val.remove_prefix(static_cast<std::size_t>(comma - val.data()) + 1);
    }
    return false;
}

CHTTP_FORCE_INLINE bool is_chunked_encoding(std::string_view val) noexcept {
    // Reject ambiguous/stacked encodings (RFC 9112 smuggling guard):
    // accept only a single "chunked" transfer coding.
    return simd::eq_icase_lower_lit(trim_ows(val), "chunked");
}

CHTTP_FORCE_INLINE bool parse_size_hex(std::string_view sv, std::size_t& out) noexcept {
    if (sv.empty()) return false;
    if (const char* semi = simd::find_byte(sv.data(), sv.size(), ';')) {
        sv = sv.substr(0, static_cast<std::size_t>(semi - sv.data()));
    }
    sv = trim_ows(sv);
    if (sv.empty()) return false;
    std::size_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 16);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
    out = val;
    return true;
}

} // namespace

// ============================================================================
// Single-Pass Zero-Copy SIMD HTTP/1.1 Request Parser
// ----------------------------------------------------------------------------
// Scans the buffer ONCE (no redundant find_header_end pre-scan!), parsing
// method, target, query, version, headers, and semantic flags in one sweep.
// ============================================================================
ParseResult Http1Parser::parse_request(std::string_view buf, HttpRequest& out,
                                       std::size_t& consumed) noexcept {
    consumed = 0;
    out.reset();

    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    // 1. Parse request line: METHOD SP TARGET SP HTTP/1.x\r\n
    // AVX2 fast path: one 32-byte load yields CR/SP/? masks for the whole
    // line (the common case). Any doubt falls back to the generic path
    // below, which reproduces every Error/Incomplete outcome exactly.
    const char* p = nullptr;
    bool line_parsed_fast = false;
#if defined(__AVX2__)
    if (len >= 32) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data));
        const int cr_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8('\r')));
        if (CHTTP_LIKELY(cr_mask != 0)) {
            const std::size_t cr_pos = static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(cr_mask)));
            const int sp_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8(' ')));
            const unsigned sp_before = static_cast<unsigned>(sp_mask) & ((1u << cr_pos) - 1u);
            const unsigned sp_rest = sp_before & (sp_before - 1u);
            if (CHTTP_LIKELY(cr_pos + 1 < len && data[cr_pos + 1] == '\n' && sp_before != 0 && sp_rest != 0)) {
                const std::size_t sp1_pos = static_cast<std::size_t>(std::countr_zero(sp_before));
                // countr_zero(sp_rest) is already the absolute bit offset from `data`.
                const std::size_t sp2_pos = static_cast<std::size_t>(std::countr_zero(sp_rest));
                const std::size_t target_len = sp2_pos - sp1_pos - 1;
                const std::size_t ver_off = sp2_pos + 1;
                const std::size_t ver_len = cr_pos - ver_off;
                const HttpMethod m = (CHTTP_LIKELY(sp1_pos == 3 && data[0] == 'G' && data[1] == 'E' && data[2] == 'T'))
                                         ? HttpMethod::GET
                                         : parse_method({data, sp1_pos});
                std::uint64_t ver_word = 0;
                if (CHTTP_LIKELY(ver_len == 8)) std::memcpy(&ver_word, data + ver_off, 8);
                const bool is11 = (std::endian::native == std::endian::little)
                                      ? (ver_len == 8 && ver_word == 0x312E312F50545448ULL) // "HTTP/1.1"
                                      : (ver_len == 8 && std::memcmp(data + ver_off, "HTTP/1.1", 8) == 0);
                const bool is10 = !is11 && ((std::endian::native == std::endian::little)
                                      ? (ver_len == 8 && ver_word == 0x302E312F50545448ULL) // "HTTP/1.0"
                                      : (ver_len == 8 && std::memcmp(data + ver_off, "HTTP/1.0", 8) == 0));
                if (CHTTP_LIKELY(valid_request_line({data, cr_pos}) && m != HttpMethod::UNKNOWN && target_len > 0 && target_len <= kMaxUriLength && (is11 || is10))) {
                    out.method = m;
                    out.target = {data + sp1_pos + 1, target_len};
                    const int q_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8('?')));
                    if (CHTTP_UNLIKELY(q_mask != 0)) {
                        // '?' must lie strictly between sp1 and sp2 (inside target).
                        const unsigned q_range = ((1u << sp2_pos) - 1u) & ~((1u << (sp1_pos + 1)) - 1u);
                        const unsigned q_bits = static_cast<unsigned>(q_mask) & q_range;
                        if (q_bits != 0) {
                            const std::size_t q_pos = static_cast<std::size_t>(std::countr_zero(q_bits));
                            const std::size_t qrel = q_pos - (sp1_pos + 1);
                            out.path  = out.target.substr(0, qrel);
                            out.query = out.target.substr(qrel + 1);
                        } else {
                            out.path = out.target;
                        }
                    } else {
                        out.path = out.target;
                    }
                    out.minor_version = is11 ? 1 : 0;
                    out.keep_alive    = is11;
                    p = data + cr_pos + 2;
                    line_parsed_fast = true;
                }
            }
        }
    }
#endif
    if (!line_parsed_fast) {
        const char* line_end = find_cr_fast(data, end);
        if (CHTTP_UNLIKELY(!line_end)) {
            return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;
        if (CHTTP_UNLIKELY(!valid_request_line({data, static_cast<std::size_t>(line_end - data)}))) return ParseResult::Error;

        const char* sp1 = find_char_fast(data, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp1)) return ParseResult::Error;

        out.method = parse_method({data, static_cast<std::size_t>(sp1 - data)});
        if (CHTTP_UNLIKELY(out.method == HttpMethod::UNKNOWN)) return ParseResult::Error;

        const char* target_start = sp1 + 1;
        const char* sp2 = find_char_fast(target_start, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp2)) return ParseResult::Error;

        out.target = {target_start, static_cast<std::size_t>(sp2 - target_start)};
        if (CHTTP_UNLIKELY(out.target.empty() || out.target.size() > kMaxUriLength)) return ParseResult::Error;

        if (const char* q = find_char_fast(target_start, sp2, '?')) {
            const std::size_t qpos = static_cast<std::size_t>(q - target_start);
            out.path = out.target.substr(0, qpos);
            out.query = out.target.substr(qpos + 1);
        } else {
            out.path = out.target;
        }

        const std::size_t ver_len = static_cast<std::size_t>(line_end - (sp2 + 1));
        if (CHTTP_LIKELY(ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.1", 8) == 0)) {
            out.minor_version = 1;
            out.keep_alive = true;
        } else if (ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.0", 8) == 0) {
            out.minor_version = 0;
            out.keep_alive = false;
        } else {
            return ParseResult::Error;
        }
        p = line_end + 2;
    }

    // 2. Parse headers line-by-line until empty CRLF line (single pass!)
    std::size_t header_block_len = 0;
    bool has_content_length = false;
    bool has_transfer_encoding = false;
    bool has_host = false;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;

        // Fast empty-line check ("\r\n")
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        // Reject obs-fold (leading SP/HTAB) per RFC 9112 §5.2
        if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

        // Ultra-fast single-pass "Host: <val>\r\n" inline scan: skips the
        // generic SSE2/SWAR header scanner + colon lookup when the line is
        // "Host:" (present in virtually every HTTP/1.1 request).
        if (CHTTP_LIKELY(end - p >= 7 && is_host_colon(p))) {
            const char* vp = p + 5;
            const char* nl = nullptr;
            bool bad = false;
            while (vp < end) {
                const unsigned char ch = static_cast<unsigned char>(*vp);
                if (ch == '\r') { nl = vp; break; }
                if (CHTTP_UNLIKELY(ch == '\n' || ch == '\0')) { bad = true; break; }
                ++vp;
            }
            if (CHTTP_UNLIKELY(bad)) return ParseResult::Error;
            if (CHTTP_UNLIKELY(!nl)) {
                return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
            }
            if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(nl[1] != '\n' || has_host)) return ParseResult::Error;
            const std::string_view value = trim_ows({p + 5, static_cast<std::size_t>(nl - (p + 5))});
            if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;
            if (CHTTP_UNLIKELY(!out.headers.push_back(Header{{p, 4}, value}))) {
                return ParseResult::Error;
            }
            has_host = true;
            p = nl + 2;
            continue;
        }

        const HeaderLineScan scan = scan_header_line(p, end);
        if (CHTTP_UNLIKELY(scan.bad)) return ParseResult::Error; // bare LF/NUL before CR
        const char* nl = scan.cr;
        if (CHTTP_UNLIKELY(!nl)) {
            return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        const char* colon = scan.colon;
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
        // Bare LF/NUL anywhere before the CR was already rejected by the scan.
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});
        if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error; // Reject header flood (> kMaxHeaders)
        }

        // Switch on header name length (branch-minimal lowercase literal compare!)
        switch (name.size()) {
            case 4:
                if (simd::eq_icase_lower_lit(name, "host")) {
                    if (has_host) return ParseResult::Error;
                    has_host = true;
                }
                break;
            case 7:
                if (simd::eq_icase_lower_lit(name, "upgrade") &&
                    simd::eq_icase_lower_lit(value, "websocket")) {
                    out.is_websocket = true;
                }
                break;
            case 10:
                if (simd::eq_icase_lower_lit(name, "connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase_lower_lit(name, "content-length")) {
                    std::size_t cl = 0;
                    if (CHTTP_UNLIKELY(!parse_size_dec(value, cl))) return ParseResult::Error;
                    if (CHTTP_UNLIKELY(has_content_length && cl != out.content_length)) {
                        return ParseResult::Error; // Conflicting Content-Length (smuggling guard)
                    }
                    has_content_length = true;
                    out.content_length = cl;
                }
                break;
            case 17:
                if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                    if (CHTTP_UNLIKELY(has_transfer_encoding || !is_chunked_encoding(value))) {
                        return ParseResult::Error; // Reject duplicate or non-chunked TE
                    }
                    has_transfer_encoding = true;
                    out.chunked = true;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    // RFC 9112 §3.2: HTTP/1.1 requests MUST include Host
    if (CHTTP_UNLIKELY(out.minor_version == 1 && !has_host)) {
        return ParseResult::Error;
    }

    // Reject ANY Content-Length + Transfer-Encoding combination (RFC 9112 §6.3)
    if (CHTTP_UNLIKELY(has_transfer_encoding && has_content_length)) {
        return ParseResult::Error;
    }

    // 3. Extract body (overflow-safe subtraction check)
    if (CHTTP_UNLIKELY(out.chunked)) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (CHTTP_UNLIKELY(out.content_length > 0)) {
        if (len - header_block_len < out.content_length) {
            return ParseResult::Incomplete;
        }
        out.body = buf.substr(header_block_len, out.content_length);
        consumed = header_block_len + out.content_length;
        return ParseResult::Complete;
    }

    consumed = header_block_len;
    return ParseResult::Complete;
}

ParseResult Http1Parser::parse_request_incremental(std::string_view buf, HttpRequest& out,
                                                   std::size_t& consumed,
                                                   IncrementalState& st) noexcept {
    consumed = 0;
    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    if (!st.line_done) {
        const char* line_end = find_cr_fast(data, end);
        if (CHTTP_UNLIKELY(!line_end)) {
            return len > (kMaxUriLength + 1024) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;
        if (CHTTP_UNLIKELY(!valid_request_line({data, static_cast<std::size_t>(line_end - data)}))) return ParseResult::Error;

        const char* sp1 = find_char_fast(data, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp1)) return ParseResult::Error;
        st.method = parse_method({data, static_cast<std::size_t>(sp1 - data)});
        if (CHTTP_UNLIKELY(st.method == HttpMethod::UNKNOWN)) return ParseResult::Error;

        const char* target_start = sp1 + 1;
        const char* sp2 = find_char_fast(target_start, line_end, ' ');
        if (CHTTP_UNLIKELY(!sp2)) return ParseResult::Error;

        st.target_off = static_cast<std::uint32_t>(target_start - data);
        st.target_len = static_cast<std::uint32_t>(sp2 - target_start);
        if (CHTTP_UNLIKELY(st.target_len == 0 || st.target_len > kMaxUriLength)) return ParseResult::Error;

        st.path_off = st.target_off;
        st.path_len = st.target_len;
        st.query_off = st.target_off + st.target_len;
        st.query_len = 0;
        if (const char* q = find_char_fast(target_start, sp2, '?')) {
            const std::size_t qpos = static_cast<std::size_t>(q - target_start);
            st.path_len = static_cast<std::uint32_t>(qpos);
            st.query_off = st.target_off + static_cast<std::uint32_t>(qpos) + 1;
            st.query_len = st.target_len - static_cast<std::uint32_t>(qpos) - 1;
        }

        const std::size_t ver_len = static_cast<std::size_t>(line_end - (sp2 + 1));
        if (CHTTP_LIKELY(ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.1", 8) == 0)) {
            st.minor_version = 1;
            st.keep_alive = true;
        } else if (ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.0", 8) == 0) {
            st.minor_version = 0;
            st.keep_alive = false;
        } else {
            return ParseResult::Error;
        }
        st.pos = static_cast<std::size_t>((line_end + 2) - data);
        st.line_done = true;
        st.stage = 1;
    }

    if (st.stage == 1) {
        for (;;) {
            if (CHTTP_UNLIKELY(st.pos >= len)) return ParseResult::Incomplete;
            const char* p = data + st.pos;

            if (p[0] == '\r') {
                if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
                if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
                st.header_end = static_cast<std::uint32_t>(st.pos + 2);
                st.pos += 2;
                st.headers_done = true;
                st.stage = 2;
                if (CHTTP_UNLIKELY(st.minor_version == 1 && !st.has_host)) return ParseResult::Error;
                if (CHTTP_UNLIKELY(st.has_te && st.has_cl)) return ParseResult::Error;
                break;
            }

            if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

            const HeaderLineScan scan = scan_header_line(p, end);
            if (CHTTP_UNLIKELY(scan.bad)) return ParseResult::Error;
            const char* nl = scan.cr;
            if (CHTTP_UNLIKELY(!nl)) {
                return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
            }
            if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

            std::string_view name;
            std::string_view value;
            if (CHTTP_LIKELY(nl - p >= 5 && is_host_colon(p))) {
                if (CHTTP_UNLIKELY(st.has_host)) return ParseResult::Error;
                name = {p, 4};
                value = trim_ows({p + 5, static_cast<std::size_t>(nl - (p + 5))});
                if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;
                if (CHTTP_UNLIKELY(!st.headers.push(HeaderOff{
                        static_cast<std::uint32_t>(name.data() - data), static_cast<std::uint32_t>(name.size()),
                        static_cast<std::uint32_t>(value.data() - data), static_cast<std::uint32_t>(value.size())}))) {
                    return ParseResult::Error;
                }
                st.has_host = true;
                st.pos = static_cast<std::size_t>((nl + 2) - data);
                continue;
            }

            const char* colon = scan.colon;
            if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;
            name = {p, static_cast<std::size_t>(colon - p)};
            if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
            value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});
            if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;
            if (CHTTP_UNLIKELY(!st.headers.push(HeaderOff{
                    static_cast<std::uint32_t>(name.data() - data), static_cast<std::uint32_t>(name.size()),
                    static_cast<std::uint32_t>(value.data() - data), static_cast<std::uint32_t>(value.size())}))) {
                return ParseResult::Error;
            }

            switch (name.size()) {
                case 4:
                    if (simd::eq_icase_lower_lit(name, "host")) {
                        if (st.has_host) return ParseResult::Error;
                        st.has_host = true;
                    }
                    break;
                case 6:
                    if (simd::eq_icase_lower_lit(name, "expect") &&
                        simd::eq_icase(value, "100-continue")) {
                        st.expect_100 = true;
                    }
                    break;
                case 7:
                    if (simd::eq_icase_lower_lit(name, "upgrade") &&
                        simd::eq_icase_lower_lit(value, "websocket")) {
                        st.is_websocket = true;
                    }
                    break;
                case 10:
                    if (simd::eq_icase_lower_lit(name, "connection")) {
                        if (header_has_token_icase(value, "close")) st.keep_alive = false;
                        else if (header_has_token_icase(value, "keep-alive")) st.keep_alive = true;
                    }
                    break;
                case 14:
                    if (simd::eq_icase_lower_lit(name, "content-length")) {
                        std::size_t cl = 0;
                        if (CHTTP_UNLIKELY(!parse_size_dec(value, cl))) return ParseResult::Error;
                        if (CHTTP_UNLIKELY(st.has_cl && cl != st.content_length)) return ParseResult::Error;
                        st.has_cl = true;
                        st.content_length = cl;
                    }
                    break;
                case 17:
                    if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                        if (CHTTP_UNLIKELY(st.has_te || !is_chunked_encoding(value))) return ParseResult::Error;
                        st.has_te = true;
                        st.chunked = true;
                    }
                    break;
                default:
                    break;
            }
            st.pos = static_cast<std::size_t>((nl + 2) - data);
        }
    }

    auto fill_out = [&](std::string_view body) noexcept {
        out.reset();
        out.method = st.method;
        out.minor_version = st.minor_version;
        out.keep_alive = st.keep_alive;
        out.chunked = st.chunked;
        out.is_websocket = st.is_websocket;
        out.content_length = st.content_length;
        out.target = {data + st.target_off, st.target_len};
        out.path = {data + st.path_off, st.path_len};
        out.query = {data + st.query_off, st.query_len};
        out.body = body;
        for (std::size_t i = 0; i < st.headers.count; ++i) {
            const HeaderOff& ho = st.headers.items[i];
            (void)out.headers.push_back(Header{{data + ho.name_off, ho.name_len},
                                               {data + ho.val_off, ho.val_len}});
        }
    };

    if (CHTTP_UNLIKELY(st.chunked)) {
        fill_out(buf.substr(st.header_end));
        consumed = st.header_end;
        return ParseResult::Complete;
    }
    if (CHTTP_UNLIKELY(st.content_length > 0)) {
        const std::size_t total = static_cast<std::size_t>(st.header_end) + st.content_length;
        if (len < total) return ParseResult::Incomplete;
        fill_out({data + st.header_end, st.content_length});
        consumed = total;
        return ParseResult::Complete;
    }
    fill_out({});
    consumed = st.header_end;
    return ParseResult::Complete;
}

ParseResult Http1Parser::parse_response(std::string_view buf, HttpResponseView& out,
                                        std::size_t& consumed, bool head_only) noexcept {
    consumed = 0;
    out.reset();

    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    const char* line_end = simd::find_byte(data, len, '\r');
    if (CHTTP_UNLIKELY(!line_end)) {
        return len > 65536 ? ParseResult::Error : ParseResult::Incomplete;
    }
    if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
    if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;

    const std::string_view status_line(data, static_cast<std::size_t>(line_end - data));
    if (CHTTP_UNLIKELY(status_line.size() < 12)) return ParseResult::Error;

    if (CHTTP_LIKELY(std::memcmp(status_line.data(), "HTTP/1.1", 8) == 0)) {
        out.minor_version = 1;
        out.keep_alive = true;
    } else if (std::memcmp(status_line.data(), "HTTP/1.0", 8) == 0) {
        out.minor_version = 0;
        out.keep_alive = false;
    } else {
        return ParseResult::Error;
    }

    if (CHTTP_UNLIKELY(status_line[8] != ' ')) return ParseResult::Error;
    int code = 0;
    const auto [ptr, ec] = std::from_chars(status_line.data() + 9, status_line.data() + 12, code, 10);
    if (ec != std::errc{} || ptr != status_line.data() + 12) return ParseResult::Error;
    out.status_code = code;

    if (status_line.size() > 13 && status_line[12] == ' ') {
        out.reason = status_line.substr(13);
    }

    const char* p = line_end + 2;
    std::size_t header_block_len = 0;
    bool has_content_length = false;
    bool has_transfer_encoding = false;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

        const HeaderLineScan scan = scan_header_line(p, end);
        if (CHTTP_UNLIKELY(scan.bad)) return ParseResult::Error;
        const char* nl = scan.cr;
        if (CHTTP_UNLIKELY(!nl)) {
            return len > 65536 ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        const char* colon = scan.colon;
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
        // Bare LF/NUL anywhere before the CR was already rejected by the scan.
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});
        if (CHTTP_UNLIKELY(has_invalid_header_value_char(value))) return ParseResult::Error;

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error;
        }

        switch (name.size()) {
            case 10:
                if (simd::eq_icase_lower_lit(name, "connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase_lower_lit(name, "content-length")) {
                    std::size_t cl = 0;
                    if (!parse_size_dec(value, cl)) return ParseResult::Error;
                    if (has_content_length && cl != out.content_length) return ParseResult::Error;
                    has_content_length = true;
                    out.content_length = cl;
                }
                break;
            case 17:
                if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                    if (has_transfer_encoding) return ParseResult::Error;
                    has_transfer_encoding = true;
                    if (is_chunked_encoding(value)) out.chunked = true;
                    else return ParseResult::Error;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    if (CHTTP_UNLIKELY(has_transfer_encoding && has_content_length)) {
        return ParseResult::Error;
    }

    if (head_only || out.status_code == 204 || out.status_code == 304 ||
        (out.status_code >= 100 && out.status_code < 200)) {
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (out.chunked) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (out.content_length > 0) {
        if (len - header_block_len < out.content_length) {
            return ParseResult::Incomplete;
        }
        out.body = buf.substr(header_block_len, out.content_length);
        consumed = header_block_len + out.content_length;
        return ParseResult::Complete;
    }

    consumed = header_block_len;
    return ParseResult::Complete;
}

ParseResult Http1Parser::decode_chunked(std::string_view src, char* dst, std::size_t dst_cap,
                                        std::size_t& out_decoded, std::size_t& out_consumed) noexcept {
    out_decoded = 0;
    out_consumed = 0;

    std::size_t pos = 0;
    while (pos < src.size()) {
        const char* cr = simd::find_byte(src.data() + pos, src.size() - pos, '\r');
        if (!cr || static_cast<std::size_t>((cr - src.data()) + 1) >= src.size() || cr[1] != '\n') {
            return ParseResult::Incomplete;
        }
        const std::size_t line_len = static_cast<std::size_t>(cr - (src.data() + pos));
        std::size_t chunk_size = 0;
        if (!parse_size_hex(src.substr(pos, line_len), chunk_size)) {
            return ParseResult::Error;
        }
        pos += line_len + 2;

        if (chunk_size == 0) {
            // Validate trailer syntax before discarding it. Invalid trailer
            // fields must not be silently accepted as a valid message end.
            std::size_t trailer_count = 0;
            for (;;) {
                if (src.size() - pos < 2) return ParseResult::Incomplete;
                if (src[pos] == '\r' && src[pos + 1] == '\n') {
                    out_consumed = pos + 2;
                    return ParseResult::Complete;
                }
                const char* start = src.data() + pos;
                const std::size_t remain = src.size() - pos;
                const char* tcr = simd::find_byte(start, remain, '\r');
                const char* tlf = simd::find_byte(start, remain, '\n');
                const char* tnul = simd::find_byte(start, remain, '\0');
                if ((tlf && (!tcr || tlf < tcr)) || (tnul && (!tcr || tnul < tcr))) {
                    return ParseResult::Error;
                }
                if (!tcr) return ParseResult::Incomplete;
                if (static_cast<std::size_t>(tcr - src.data()) + 1 >= src.size()) return ParseResult::Incomplete;
                if (tcr[1] != '\n') return ParseResult::Error;

                const std::string_view line(start, static_cast<std::size_t>(tcr - start));
                if (line.empty() || line.front() == ' ' || line.front() == '\t' ||
                    ++trailer_count > kMaxHeaders) return ParseResult::Error;
                const std::size_t colon = line.find(':');
                if (colon == std::string_view::npos || colon == 0) return ParseResult::Error;
                const std::string_view name = line.substr(0, colon);
                if (has_invalid_header_name_char(name)) return ParseResult::Error;
                for (unsigned char ch : line.substr(colon + 1)) {
                    if ((ch < 0x20 && ch != '\t') || ch == 0x7F) return ParseResult::Error;
                }
                pos = static_cast<std::size_t>(tcr - src.data()) + 2;
            }
        }

        // Overflow-safe bounds checks.
        if (src.size() - pos < 2 || chunk_size > src.size() - pos - 2) return ParseResult::Incomplete;
        if (out_decoded > dst_cap || chunk_size > dst_cap - out_decoded || (chunk_size > 0 && !dst)) {
            return ParseResult::Error;
        }
        if (chunk_size > 0) std::memcpy(dst + out_decoded, src.data() + pos, chunk_size);
        out_decoded += chunk_size;
        pos += chunk_size;
        if (src[pos] != '\r' || src[pos + 1] != '\n') return ParseResult::Error;
        pos += 2;
    }
    return ParseResult::Incomplete;
}

} // namespace chttp
