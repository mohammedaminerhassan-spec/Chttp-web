#pragma once
#include "chttp/http/http_client.hpp"

namespace chttp {

// Explicit HTTPS over QUIC. One connection per call. Use on a worker
// dedicated to transfers, outside the server reactor.
class Http3Client {
public:
    explicit Http3Client(std::uint32_t timeout_ms = 30000,
                         std::size_t max_bytes = 64u << 20) noexcept
        : timeout_(timeout_ms), limit_(max_bytes) {}

    [[nodiscard]] ClientResponse get(std::string_view url, const BodySink& sink = {}) const;

private:
    std::uint32_t timeout_;
    std::size_t limit_;
};

} // namespace chttp
