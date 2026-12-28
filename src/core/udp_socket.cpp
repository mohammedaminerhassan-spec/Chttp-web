#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/core/udp_socket.hpp"

#include <cerrno>
#include <cstring>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace chttp {

namespace {

bool valid_udp_endpoint(const void* storage, std::size_t len) noexcept {
    if (!storage || len < sizeof(sa_family_t) || len > sizeof(sockaddr_storage)) return false;
    const auto* sa = static_cast<const sockaddr*>(storage);
    if (sa->sa_family == AF_INET) return len >= sizeof(sockaddr_in);
    if (sa->sa_family == AF_INET6) return len >= sizeof(sockaddr_in6);
    return false;
}

} // namespace

std::uint16_t UdpEndpoint::port() const noexcept {
    if (!valid_udp_endpoint(storage, len)) return 0;
    const auto* sa = reinterpret_cast<const sockaddr*>(storage);
    if (sa->sa_family == AF_INET) {
        return ntohs(reinterpret_cast<const sockaddr_in*>(sa)->sin_port);
    }
    if (sa->sa_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(sa)->sin6_port);
    }
    return 0;
}

std::string UdpEndpoint::address_string() const {
    if (!valid_udp_endpoint(storage, len)) return {};
    const auto* sa = reinterpret_cast<const sockaddr*>(storage);
    char buf[INET6_ADDRSTRLEN]{};
    const void* src = nullptr;
    if (sa->sa_family == AF_INET) {
        src = &reinterpret_cast<const sockaddr_in*>(sa)->sin_addr;
    } else if (sa->sa_family == AF_INET6) {
        src = &reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr;
    } else {
        return {};
    }
    if (!::inet_ntop(sa->sa_family, src, buf, sizeof(buf))) return {};
    return std::string(buf);
}

void UdpSocket::close() noexcept {
    if (fd_ == kInvalidSocket) return;
    ::close(fd_);
    fd_ = kInvalidSocket;
}

bool UdpSocket::set_nonblocking(bool enable) noexcept {
    if (!valid()) return false;
    int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) return false;
    flags = enable ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return ::fcntl(fd_, F_SETFL, flags) == 0;
}

bool UdpSocket::set_recv_buf(int bytes) noexcept {
    if (!valid()) return false;
    return ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) == 0;
}

bool UdpSocket::set_send_buf(int bytes) noexcept {
    if (!valid()) return false;
    return ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) == 0;
}

bool UdpSocket::bind(std::string_view host, std::uint16_t port, bool nonblocking) noexcept {
    close();
    sockaddr_storage ss{};
    std::uint32_t slen = 0;
    if (!resolve_endpoint(host, port, true, &ss, sizeof(ss), slen)) return false;
    const int family = ss.ss_family != 0 ? ss.ss_family : AF_INET;
    const int flags = SOCK_DGRAM | SOCK_CLOEXEC | (nonblocking ? SOCK_NONBLOCK : 0);
    const int fd = ::socket(family, flags, 0);
    if (fd < 0) return false;
    fd_ = fd;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&ss), static_cast<socklen_t>(slen)) != 0) {
        close();
        return false;
    }
    return true;
}

bool UdpSocket::connect_to(const UdpEndpoint& ep) noexcept {
    if (!valid() || !ep.valid() || !valid_udp_endpoint(ep.storage, ep.len)) return false;
    return ::connect(fd_, reinterpret_cast<const sockaddr*>(ep.storage),
                     static_cast<socklen_t>(ep.len)) == 0;
}

IoResult UdpSocket::recv_from(UdpEndpoint& from, std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!valid() || cap == 0 || !dst) return IoResult::Error;
    sockaddr_storage ss{};
    socklen_t slen = sizeof(ss);
    ssize_t n;
    do {
        slen = sizeof(ss);
        n = ::recvfrom(fd_, dst, cap, 0, reinterpret_cast<sockaddr*>(&ss), &slen);
    } while (n < 0 && errno == EINTR);
    if (n >= 0) {
        if (slen > sizeof(from.storage) || !valid_udp_endpoint(&ss, slen)) return IoResult::Error;
        out_read = static_cast<std::size_t>(n); // Empty UDP datagrams are valid.
        std::memset(from.storage, 0, sizeof(from.storage));
        std::memcpy(from.storage, &ss, slen <= sizeof(from.storage) ? slen : sizeof(from.storage));
        from.len = slen;
        return IoResult::Ok;
    }
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) return IoResult::WouldBlock;
    return IoResult::Error;
}

IoResult UdpSocket::send_to(const UdpEndpoint& to, const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept {
    out_sent = 0;
    if (!valid() || !to.valid() || !valid_udp_endpoint(to.storage, to.len) ||
        (len > 0 && !src)) return IoResult::Error;
    ssize_t n;
    do {
        n = ::sendto(fd_, src, len, MSG_NOSIGNAL,
                     reinterpret_cast<const sockaddr*>(to.storage),
                     static_cast<socklen_t>(to.len));
    } while (n < 0 && errno == EINTR);
    if (n >= 0) {
        out_sent = static_cast<std::size_t>(n); // Empty UDP datagrams are valid.
        return IoResult::Ok;
    }
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) return IoResult::WouldBlock;
    return IoResult::Error;
}

IoResult UdpSocket::send(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept {
    out_sent = 0;
    if (!valid() || (len > 0 && !src)) return IoResult::Error;
    ssize_t n;
    do { n = ::send(fd_, src, len, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    if (n >= 0) {
        out_sent = static_cast<std::size_t>(n); // Empty UDP datagrams are valid.
        return IoResult::Ok;
    }
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) return IoResult::WouldBlock;
    return IoResult::Error;
}

IoResult UdpSocket::recv(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!valid() || cap == 0 || !dst) return IoResult::Error;
    ssize_t n;
    do { n = ::recv(fd_, dst, cap, 0); } while (n < 0 && errno == EINTR);
    if (n >= 0) {
        out_read = static_cast<std::size_t>(n); // Empty UDP datagrams are valid.
        return IoResult::Ok;
    }
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) return IoResult::WouldBlock;
    return IoResult::Error;
}

} // namespace chttp
