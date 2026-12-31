#pragma once

#include "chttp/http/http_types.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace chttp {

enum class ParseResult : std::int8_t {
    Complete   = 0,
    Incomplete = 1,
    Error      = -1
};

// ============================================================================
// Zero-Copy SIMD HTTP/1.1 Parser
// ----------------------------------------------------------------------------
// - Zero heap allocations
// - All strings are std::string_view slices into caller's recv buffer
// - Uses AVX2/SSE2 CRLF scanning from chttp/core/simd.hpp
// ============================================================================
class Http1Parser {
public:
    // Validate handler-provided HTTP/1.x fields before serializing them.
    [[nodiscard]] static bool valid_response_field(const Header& field) noexcept;

    // Parse HTTP/1.x request headers + optional body.
    // On Complete, `consumed` receives total bytes consumed (headers + body).
    [[nodiscard]] static ParseResult parse_request(std::string_view buf, HttpRequest& out,
                                                   std::size_t& consumed) noexcept;

    // Server variant: on Incomplete, progress is the validated header size
    // when only the fixed-length body is missing, otherwise zero.
    [[nodiscard]] static ParseResult parse_request_progress(std::string_view buf, HttpRequest& out,
                                                            std::size_t& progress) noexcept;

    // Parse HTTP/1.x response headers + optional body. With head_only=true
    // (HEAD responses), completes right after the header block: Content-Length
    // describes a body that is never sent.
    [[nodiscard]] static ParseResult parse_response(std::string_view buf, HttpResponseView& out,
                                                    std::size_t& consumed, bool head_only = false) noexcept;

    // Append raw fragments to the same logical buffer between calls. Complete
    // chunks are compacted into its prefix and never decoded again. The
    // cursor stores offsets, so moving/reallocating the buffer is safe.
    [[nodiscard]] static bool parse_chunk_size(std::string_view line, std::size_t& size) noexcept;

    struct ChunkCursor {
        std::size_t wire = 0;
        std::size_t decoded = 0;
    };
    [[nodiscard]] static ParseResult decode_chunked_inplace(char* data, std::size_t size,
                                                           std::size_t limit, ChunkCursor& cursor) noexcept;

    // Decode HTTP/1.1 chunked transfer-encoding payload into `dst`.
    [[nodiscard]] static ParseResult decode_chunked(std::string_view src, char* dst, std::size_t dst_cap,
                                                    std::size_t& out_decoded, std::size_t& out_consumed) noexcept;

    // ========================================================================
    // Incremental (resumable) request parser for split/drip-fed requests.
    // State stores only offsets into the caller's accumulated buffer (which
    // may reallocate between feeds — offsets stay valid), so a request
    // arriving byte-by-byte costs O(line) work per chunk instead of the
    // O(n^2) full-reparse of the stateless API. Already-parsed header lines
    // are never rescanned. On Complete, `out` views point into THIS feed's
    // buffer. Chunked requests are reported Complete at the header block
    // (body = remaining bytes) so callers can fall back to decode_chunked.
    // ========================================================================
    struct HeaderOff {
        std::uint32_t name_off = 0;
        std::uint32_t name_len = 0;
        std::uint32_t val_off  = 0;
        std::uint32_t val_len  = 0;
    };

    struct IncrementalState {
        std::uint8_t stage = 0; // 0=request line, 1=headers, 2=body
        std::size_t  pos = 0;   // resume offset (current header line start)
        bool         line_done = false;
        HttpMethod   method = HttpMethod::UNKNOWN;
        std::uint8_t minor_version = 1;
        bool         keep_alive = true;
        bool         chunked = false;
        bool         is_websocket = false;
        std::size_t  content_length = 0;
        std::uint32_t target_off = 0, target_len = 0;
        std::uint32_t path_off = 0, path_len = 0;
        std::uint32_t query_off = 0, query_len = 0;
        std::uint32_t header_end = 0;
        bool         has_host = false;
        bool         has_cl = false;
        bool         has_te = false;
        bool         connection_close = false;
        bool         headers_done = false;
        bool         expect_100 = false;
        struct OffList {
            HeaderOff items[kMaxHeaders]{};
            std::size_t count = 0;
            void clear() noexcept { count = 0; }
            [[nodiscard]] bool push(HeaderOff h) noexcept {
                if (count >= kMaxHeaders) return false;
                items[count++] = h;
                return true;
            }
        };
        OffList      headers;

        void reset() noexcept {
            stage = 0;
            pos = 0;
            line_done = false;
            method = HttpMethod::UNKNOWN;
            minor_version = 1;
            keep_alive = true;
            chunked = false;
            is_websocket = false;
            content_length = 0;
            target_off = target_len = path_off = path_len = query_off = query_len = 0;
            header_end = 0;
            has_host = has_cl = has_te = connection_close = headers_done = expect_100 = false;
            headers.clear();
        }
    };

    [[nodiscard]] static ParseResult parse_request_incremental(std::string_view buf, HttpRequest& out,
                                                               std::size_t& consumed,
                                                               IncrementalState& st) noexcept;
};

} // namespace chttp
