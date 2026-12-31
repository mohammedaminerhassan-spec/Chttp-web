#pragma once

// ============================================================================
// WebSocket RFC 6455 Security, Negotiation & RFC 7692 permessage-deflate
// ----------------------------------------------------------------------------
// - RFC 6455 Close status codes + strict payload/UTF-8 validation
// - Zero-alloc Origin allowlist check & Sec-WebSocket-Protocol negotiation
// - Optional permessage-deflate (raw DEFLATE, trailing 00 00 ff ff handled,
//   hard `max_output_bytes` zip-bomb cap) when CHTTP_ENABLE_COMPRESSION=ON
// ============================================================================

#include "chttp/core/config.hpp"
#include "chttp/core/simd.hpp"
#include "chttp/ws/websocket.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#if defined(CHTTP_ENABLE_COMPRESSION) && CHTTP_ENABLE_COMPRESSION
  #include <zlib.h>
#endif

namespace chttp::ws {

// RFC 6455 §7.4.1 Close status codes
enum class CloseCode : std::uint16_t {
    Normal           = 1000,
    GoingAway        = 1001,
    ProtocolError    = 1002,
    UnsupportedData  = 1003,
    NoStatusRcvd     = 1005, // MUST NOT be sent on wire
    AbnormalClosure  = 1006, // MUST NOT be sent on wire
    InvalidPayload   = 1007,
    PolicyViolation  = 1008,
    MessageTooBig    = 1009,
    MandatoryExt     = 1010,
    InternalError    = 1011,
    TlsHandshake     = 1015  // MUST NOT be sent on wire
};

[[nodiscard]] constexpr bool is_valid_wire_close_code(std::uint16_t code) noexcept {
    if (code >= 3000 && code <= 4999) return true; // library / app-registered
    switch (code) {
        case 1000: case 1001: case 1002: case 1003:
        case 1007: case 1008: case 1009: case 1010:
        case 1011:
            return true;
        default:
            return false;
    }
}

// Encodes a Close frame payload (2-byte big-endian code + optional UTF-8 reason).
// Max control frame payload is 125 bytes (RFC 6455 §5.5).
[[nodiscard]] inline std::size_t build_close_payload(CloseCode code,
                                                     std::string_view reason,
                                                     std::uint8_t* dst,
                                                     std::size_t cap) noexcept {
    const std::uint16_t raw = static_cast<std::uint16_t>(code);
    if (!dst || cap < 2 || !is_valid_wire_close_code(raw)) return 0;
    if (reason.size() > 123 || reason.size() + 2 > cap) return 0;
    if (!reason.empty() && !validate_utf8(reason)) return 0;
    dst[0] = static_cast<std::uint8_t>((raw >> 8) & 0xFF);
    dst[1] = static_cast<std::uint8_t>(raw & 0xFF);
    if (!reason.empty()) {
        std::memcpy(dst + 2, reason.data(), reason.size());
    }
    return 2 + reason.size();
}

// Validates and parses an incoming Close frame payload.
[[nodiscard]] inline bool parse_close_payload(std::string_view payload,
                                              std::uint16_t& out_code,
                                              std::string_view& out_reason) noexcept {
    if (payload.empty()) {
        out_code = static_cast<std::uint16_t>(CloseCode::NoStatusRcvd);
        out_reason = {};
        return true;
    }
    if (payload.size() == 1 || payload.size() > 125) return false;
    const std::uint16_t code = static_cast<std::uint16_t>(
        (static_cast<std::uint8_t>(payload[0]) << 8) |
        static_cast<std::uint8_t>(payload[1]));
    if (!is_valid_wire_close_code(code)) return false;
    const std::string_view reason = payload.substr(2);
    if (!reason.empty() && !validate_utf8(reason)) return false;
    out_code = code;
    out_reason = reason;
    return true;
}

// Case-insensitive Origin allowlist check (empty allowlist denies all).
[[nodiscard]] inline bool check_ws_origin(std::string_view origin,
                                          std::span<const std::string_view> allowed_origins) noexcept {
    if (origin.empty() || allowed_origins.empty()) return false;
    for (std::string_view allowed : allowed_origins) {
        if (simd::eq_icase(origin, allowed)) return true;
    }
    return false;
}

// Selects the first client-offered Sec-WebSocket-Protocol token accepted by
// `server_supported`. Zero allocations.
[[nodiscard]] inline std::string_view select_ws_subprotocol(
    std::string_view client_header,
    std::span<const std::string_view> server_supported) noexcept {
    if (client_header.empty() || server_supported.empty()) return {};
    std::size_t pos = 0;
    while (pos < client_header.size()) {
        const std::size_t comma = client_header.find(',', pos);
        std::string_view tok = (comma == std::string_view::npos)
            ? client_header.substr(pos)
            : client_header.substr(pos, comma - pos);
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.remove_prefix(1);
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.remove_suffix(1);
        for (std::string_view s : server_supported) {
            if (tok == s) return s;
        }
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return {};
}

#if defined(CHTTP_ENABLE_COMPRESSION) && CHTTP_ENABLE_COMPRESSION

// RFC 7692 permessage-deflate stateless compressor (raw DEFLATE, strips 00 00 ff ff).
[[nodiscard]] inline bool deflate_ws_message(std::string_view input,
                                             std::string& out,
                                             int level = 1) noexcept {
    out.clear();
    if (input.size() > std::numeric_limits<uInt>::max()) return false;
    if (level < 1) level = 1;
    if (level > 9) level = 9;

    z_stream zs{};
    if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    const uLong bound = deflateBound(&zs, static_cast<uLong>(input.size())) + 8;
    out.resize(bound);
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());

    const int rc = deflate(&zs, Z_SYNC_FLUSH);
    deflateEnd(&zs);
    if (rc != Z_OK && rc != Z_STREAM_END) {
        out.clear();
        return false;
    }
    out.resize(zs.total_out);
    // RFC 7692 §7.2.1: remove the trailing 0x00 0x00 0xFF 0xFF sync marker.
    if (out.size() >= 4 &&
        static_cast<std::uint8_t>(out[out.size() - 4]) == 0x00 &&
        static_cast<std::uint8_t>(out[out.size() - 3]) == 0x00 &&
        static_cast<std::uint8_t>(out[out.size() - 2]) == 0xFF &&
        static_cast<std::uint8_t>(out[out.size() - 1]) == 0xFF) {
        out.resize(out.size() - 4);
    }
    return true;
}

// RFC 7692 permessage-deflate stateless decompressor with zip-bomb cap.
[[nodiscard]] inline bool inflate_ws_message(std::string_view input,
                                             std::string& out,
                                             std::size_t max_output_bytes = 16u << 20) noexcept {
    out.clear();
    if (max_output_bytes == 0 || input.size() + 4 > std::numeric_limits<uInt>::max()) {
        return false;
    }
    static constexpr std::uint8_t kTail[4] = {0x00, 0x00, 0xFF, 0xFF};

    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK) return false;

    auto pump = [&](const std::uint8_t* src, std::size_t len) noexcept -> bool {
        zs.next_in = const_cast<Bytef*>(src);
        zs.avail_in = static_cast<uInt>(len);
        char chunk[16384];
        while (zs.avail_in > 0) {
            zs.next_out = reinterpret_cast<Bytef*>(chunk);
            zs.avail_out = sizeof(chunk);
            const int rc = inflate(&zs, Z_SYNC_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) return false;
            const std::size_t produced = sizeof(chunk) - zs.avail_out;
            if (produced > max_output_bytes - out.size()) return false;
            out.append(chunk, produced);
            if (rc == Z_STREAM_END) return true;
        }
        return true;
    };

    const bool ok = pump(reinterpret_cast<const std::uint8_t*>(input.data()), input.size()) &&
                    pump(kTail, sizeof(kTail));
    inflateEnd(&zs);
    if (!ok) out.clear();
    return ok;
}

#endif // CHTTP_ENABLE_COMPRESSION

} // namespace chttp::ws
