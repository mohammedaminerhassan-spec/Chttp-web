#pragma once

// ============================================================================
// Optional HTTP gzip / deflate Compression (zlib-backed)
// ----------------------------------------------------------------------------
// Enabled via CMake: -DCHTTP_ENABLE_COMPRESSION=ON (requires zlib).
// Features:
//   - Hard `max_output_bytes` cap on decompression (zip-bomb protection)
//   - Accept-Encoding negotiation helper (zero allocation)
//   - Zero overhead when disabled (CHTTP_ENABLE_COMPRESSION=OFF)
// ============================================================================

#include "chttp/core/config.hpp"

#include <cstddef>
#include <limits>
#include <string>
#include <string_view>

#if defined(CHTTP_ENABLE_COMPRESSION) && CHTTP_ENABLE_COMPRESSION
  #include <zlib.h>
#endif

namespace chttp::http {

// Zero-allocation check for `gzip` token inside an Accept-Encoding header.
[[nodiscard]] inline bool accepts_gzip(std::string_view accept_encoding) noexcept {
    return accept_encoding.find("gzip") != std::string_view::npos;
}

#if defined(CHTTP_ENABLE_COMPRESSION) && CHTTP_ENABLE_COMPRESSION

// Compresses `input` using gzip (windowBits = 15 + 16).
// `level` in [1..9] (default 1 for lowest latency & highest RPS).
[[nodiscard]] inline bool gzip_compress(std::string_view input,
                                        std::string& out,
                                        int level = 1) noexcept {
    out.clear();
    if (input.size() > std::numeric_limits<uInt>::max()) return false;
    if (level < 1) level = 1;
    if (level > 9) level = 9;

    z_stream zs{};
    if (deflateInit2(&zs, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }

    const uLong bound = deflateBound(&zs, static_cast<uLong>(input.size()));
    out.resize(bound);
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());

    const int rc = deflate(&zs, Z_FINISH);
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        out.clear();
        return false;
    }
    out.resize(zs.total_out);
    return true;
}

// Decompresses gzip input with a hard output cap to defeat zip-bomb attacks.
[[nodiscard]] inline bool gzip_decompress(std::string_view input,
                                          std::string& out,
                                          std::size_t max_output_bytes = 16u << 20) noexcept {
    out.clear();
    if (max_output_bytes == 0 || input.size() > std::numeric_limits<uInt>::max()) return false;

    z_stream zs{};
    if (inflateInit2(&zs, 15 + 16) != Z_OK) {
        return false;
    }

    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());

    char chunk[16384];
    int rc = Z_OK;
    do {
        zs.next_out = reinterpret_cast<Bytef*>(chunk);
        zs.avail_out = sizeof(chunk);
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            inflateEnd(&zs);
            out.clear();
            return false;
        }
        const std::size_t produced = sizeof(chunk) - zs.avail_out;
        if (produced > max_output_bytes - out.size()) {
            inflateEnd(&zs);
            out.clear();
            return false; // Zip-bomb / budget exceeded
        }
        out.append(chunk, produced);
    } while (rc != Z_STREAM_END);

    inflateEnd(&zs);
    return true;
}

#endif // CHTTP_ENABLE_COMPRESSION

} // namespace chttp::http
