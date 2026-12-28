#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/socket.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace chttp {

// Resolved UDP endpoint (IPv4 or IPv6). Produced by UdpSocket::recv_from
// or filled manually via resolve_endpoint().
struct UdpEndpoint {
    // sockaddr_storage layout is in <sys/socket.h> but this header stays
    // allocation-free of OS headers: storage is opaque 128-byte blob with
    // the family/length tracked explicitly.
    alignas(8) std::uint8_t storage[128]{};
    std::uint32_t len = 0;

    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] std::string address_string() const; // "127.0.0.1" / "::1"
    [[nodiscard]] bool valid() const noexcept { return len >= 16 && len <= sizeof(storage); }
};

// Minimal Linux UDP socket: bind / recv_from / send_to / connect, with
// optional non-blocking mode for EventLoop integration (user_data pattern).
class UdpSocket {
public:
    UdpSocket() noexcept = default;
    ~UdpSocket() noexcept { close(); }

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    UdpSocket(UdpSocket&& other) noexcept : fd_(other.fd_) { other.fd_ = kInvalidSocket; }
    UdpSocket& operator=(UdpSocket&& other) noexcept {
        if (this != &other) {
            close();
            fd_ = other.fd_;
            other.fd_ = kInvalidSocket;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept { return fd_ != kInvalidSocket; }
    [[nodiscard]] chttp_socket_t native_handle() const noexcept { return fd_; }
    void close() noexcept;

    // Resolve + bind. Host may be IPv4/IPv6 literal or hostname.
    bool bind(std::string_view host, std::uint16_t port, bool nonblocking = true) noexcept;
    bool connect_to(const UdpEndpoint& ep) noexcept;

    IoResult recv_from(UdpEndpoint& from, std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept;
    IoResult send_to(const UdpEndpoint& to, const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept;
    IoResult send(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept;
    IoResult recv(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept;

    bool set_nonblocking(bool enable = true) noexcept;
    bool set_recv_buf(int bytes) noexcept;
    bool set_send_buf(int bytes) noexcept;

private:
    chttp_socket_t fd_ = kInvalidSocket;
};

} // namespace chttp
