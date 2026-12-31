#pragma once

// ============================================================================
// HTTP/2 Client over TLS (ALPN "h2") — reuses Chttp's own h2::HpackCodec
// ----------------------------------------------------------------------------
// - Single-threaded, zero external HTTP/2 library dependency
// - Supports GET, HEAD, POST, PUT, PATCH, DELETE over HTTPS with strict TLS
//   verification and bounded header/body memory budgets
// - Controlled via CMake: -DCHTTP_ENABLE_HTTP2_CLIENT=ON (requires TLS)
// ============================================================================

#include "chttp/http/http_client.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace chttp {

class Http2Client {
public:
    explicit Http2Client(std::uint32_t timeout_ms = 30000,
                         std::size_t max_body_bytes = 64u << 20) noexcept
        : timeout_ms_(timeout_ms), max_body_bytes_(max_body_bytes) {}

    [[nodiscard]] ClientResponse request(HttpMethod method,
                                         std::string_view url,
                                         std::string_view body = {},
                                         std::string_view content_type = {},
                                         const Header* extra = nullptr,
                                         std::size_t extra_count = 0) const noexcept;

    [[nodiscard]] ClientResponse get(std::string_view url) const noexcept {
        return request(HttpMethod::GET, url);
    }

    [[nodiscard]] ClientResponse post(std::string_view url,
                                      std::string_view body,
                                      std::string_view content_type = "application/json") const noexcept {
        return request(HttpMethod::POST, url, body, content_type);
    }

private:
    std::uint32_t timeout_ms_;
    std::size_t   max_body_bytes_;
};

} // namespace chttp
