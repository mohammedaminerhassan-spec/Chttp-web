#pragma once

// ============================================================================
// Opt-in HTTP/3 Server (OpenSSL 3.5+ QUIC + libnghttp3)
// ----------------------------------------------------------------------------
// Controlled via CMake: -DCHTTP_ENABLE_HTTP3=ON (requires TLS + OpenSSL >= 3.5
// and libnghttp3 >= 1.6). Reuses Chttp's Router so handlers stay identical
// across HTTP/1.1, HTTP/2, and HTTP/3.
// ============================================================================

#include "chttp/http/router.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace chttp {

struct Http3ServerConfig {
    std::string   host           = "0.0.0.0";
    std::uint16_t port           = 8443;
    std::string   cert_pem_path;
    std::string   key_pem_path;
    std::size_t   max_body_size  = 10 * 1024 * 1024;
    std::size_t   max_header_size = 65536;
    std::size_t   max_conns      = 4096;
};

class Http3Server {
public:
    explicit Http3Server(Http3ServerConfig cfg = {}) noexcept : cfg_(std::move(cfg)) {}
    ~Http3Server() noexcept { request_stop(); }

    Http3Server(const Http3Server&) = delete;
    Http3Server& operator=(const Http3Server&) = delete;

    [[nodiscard]] Router& router() noexcept { return router_; }
    [[nodiscard]] const Router& router() const noexcept { return router_; }
    [[nodiscard]] const Http3ServerConfig& config() const noexcept { return cfg_; }

    void request_stop() noexcept { stop_.store(true, std::memory_order_release); }
    [[nodiscard]] bool stop_requested() const noexcept { return stop_.load(std::memory_order_acquire); }

    // Runs the HTTP/3 QUIC listener loop until request_stop() is called.
    // Returns false if OpenSSL QUIC / cert / UDP bind fails.
    [[nodiscard]] bool run() noexcept;

private:
    Http3ServerConfig cfg_;
    Router            router_;
    std::atomic<bool> stop_{false};
};

} // namespace chttp
