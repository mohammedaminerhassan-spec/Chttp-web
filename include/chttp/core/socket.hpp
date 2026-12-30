#pragma once

#include "chttp/core/config.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <span>
#include <sys/uio.h>

namespace chttp {

using chttp_socket_t = int;
inline constexpr chttp_socket_t kInvalidSocket = -1;

enum class IoResult : std::uint8_t {
    Ok = 0,
    WouldBlock,
    Eof,
    Error
};

// Initialize/cleanup OS networking (SIGPIPE ignore on POSIX)
bool net_init() noexcept;
void net_shutdown() noexcept;

// High-performance monotonic clock in milliseconds / nanoseconds
[[nodiscard]] std::uint64_t steady_now_ms() noexcept;
[[nodiscard]] std::uint64_t steady_now_ns() noexcept;

// Resolve a host (IPv4 literal / IPv6 literal / hostname, AF_UNSPEC with
// Happy-Eyeballs-style first-result preference) into a sockaddr_storage.
// `out` must point to storage of at least sizeof(sockaddr_storage).
[[nodiscard]] bool resolve_endpoint(std::string_view host, std::uint16_t port, bool passive,
                                    void* out, std::size_t out_cap, std::uint32_t& out_len) noexcept;

using DnsCallback = void (*)(void* user, bool ok, const void* addr, std::uint32_t addr_len) noexcept;

// Async DNS resolution on a small internal thread pool (2 threads) with a
// 30 s in-memory cache. The callback receives a pointer to a
// sockaddr_storage owned by the resolver job: copy it inside the callback.
// On a cache hit the callback may run synchronously on the calling thread.
// Callbacks run on resolver threads: they must NOT touch EventLoop state
// directly (use EventLoop::post to hand off an owned copy).
[[nodiscard]] bool dns_resolve_async(std::string_view host, std::uint16_t port,
                                     DnsCallback cb, void* user) noexcept;

// Low-level tuned TCP socket helpers (Linux only)
class TcpSocket {
public:
    TcpSocket() noexcept = default;
    explicit TcpSocket(chttp_socket_t fd) noexcept : fd_(fd) {}
    ~TcpSocket() noexcept { close(); }

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    TcpSocket(TcpSocket&& other) noexcept : fd_(other.fd_) { other.fd_ = kInvalidSocket; }
    TcpSocket& operator=(TcpSocket&& other) noexcept {
        if (this != &other) {
            close();
            fd_ = other.fd_;
            other.fd_ = kInvalidSocket;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept { return fd_ != kInvalidSocket; }
    [[nodiscard]] chttp_socket_t native_handle() const noexcept { return fd_; }
    [[nodiscard]] chttp_socket_t release() noexcept {
        chttp_socket_t old = fd_;
        fd_ = kInvalidSocket;
        return old;
    }

    void close() noexcept;

    // Tuning flags for ultra-low latency & max RPS
    bool set_nonblocking(bool enable = true) noexcept;
    bool set_nodelay(bool enable = true) noexcept;
    bool set_reuse_addr(bool enable = true) noexcept;
    bool set_reuse_port(bool enable = true) noexcept;
    bool set_recv_buf(int bytes) noexcept;
    bool set_send_buf(int bytes) noexcept;
    // SO_KEEPALIVE (Linux): enable TCP keepalive probes on this socket.
    bool set_keepalive(bool enable = true) noexcept;
    // TCP_QUICKACK (Linux): disable delayed-ACK for the next receives.
    bool set_quickack(bool enable = true) noexcept;
    // SO_RCVTIMEO/SO_SNDTIMEO (0 = infinite). Blocking sockets only.
    bool set_recv_timeout_ms(std::uint32_t ms) noexcept;
    bool set_send_timeout_ms(std::uint32_t ms) noexcept;
    // SO_BUSY_POLL budget in microseconds (Linux; no-op on EPERM).
    bool set_busy_poll(int usec) noexcept;

    // Server bind + listen (IPv4, IPv6 dual-stack, or hostname)
    static TcpSocket listen_tcp(std::string_view host, std::uint16_t port, int backlog = 4096,
                                  bool reuse_port = true) noexcept;

    // Non-blocking accept
    [[nodiscard]] TcpSocket accept_one() noexcept;

    // Client connect. Nonblocking + timeout_ms==0 may return while pending;
    // blocking + timeout_ms==0 waits indefinitely.
    static TcpSocket connect_tcp(std::string_view host, std::uint16_t port,
                                   std::uint32_t timeout_ms = 5000, bool nonblocking = true) noexcept;

    // Zero-copy raw read/write (single syscall each)
    IoResult recv_some(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept;
    IoResult send_some(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept;

    // Scatter/gather without concatenating protocol headers and payloads.
    // The byte count can stop partway through any segment. At least one
    // segment must be nonempty. Callers retain all storage.
    IoResult sendv_some(std::span<const iovec> segments, std::size_t& sent) noexcept;
    IoResult recvv_some(std::span<const iovec> segments, std::size_t& received) noexcept;

    // Blocking send loop (for sockets in blocking mode / with SO_SNDTIMEO):
    // retries on EINTR, stops at the first WouldBlock/Error with `out_sent`
    // reporting bytes written so far.
    bool send_all_blocking(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept;

    // shutdown(how): 0=SHUT_RD, 1=SHUT_WR, 2=SHUT_RDWR
    bool shutdown(int how) noexcept;

private:
    chttp_socket_t fd_ = kInvalidSocket;
};

// A listening socket is a TcpSocket with accept_one(); this alias documents
// intent at call sites.
using TcpListener = TcpSocket;

} // namespace chttp
