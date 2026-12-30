#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/core/socket.hpp"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <csignal>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

namespace chttp {

bool net_init() noexcept {
    std::signal(SIGPIPE, SIG_IGN);
    return true;
}

void net_shutdown() noexcept {}

std::uint64_t steady_now_ms() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::uint64_t steady_now_ns() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

void TcpSocket::close() noexcept {
    if (fd_ == kInvalidSocket) return;
    ::close(fd_);
    fd_ = kInvalidSocket;
}

bool TcpSocket::set_nonblocking(bool enable) noexcept {
    if (!valid()) return false;
    int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) return false;
    flags = enable ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return ::fcntl(fd_, F_SETFL, flags) == 0;
}

bool TcpSocket::set_nodelay(bool enable) noexcept {
    if (!valid()) return false;
    int v = enable ? 1 : 0;
    return ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &v, sizeof(v)) == 0;
}

bool TcpSocket::set_reuse_addr(bool enable) noexcept {
    if (!valid()) return false;
    int v = enable ? 1 : 0;
    return ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &v, sizeof(v)) == 0;
}

bool TcpSocket::set_reuse_port(bool enable) noexcept {
#if defined(SO_REUSEPORT)
    if (!valid()) return false;
    int v = enable ? 1 : 0;
    return ::setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &v, sizeof(v)) == 0;
#else
    (void)enable;
    return true;
#endif
}

bool TcpSocket::set_recv_buf(int bytes) noexcept {
    if (!valid()) return false;
    return ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) == 0;
}

bool TcpSocket::set_send_buf(int bytes) noexcept {
    if (!valid()) return false;
    return ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) == 0;
}

bool TcpSocket::set_keepalive(bool enable) noexcept {
    if (!valid()) return false;
    int v = enable ? 1 : 0;
    return ::setsockopt(fd_, SOL_SOCKET, SO_KEEPALIVE, &v, sizeof(v)) == 0;
}

bool TcpSocket::set_quickack(bool enable) noexcept {
    if (!valid()) return false;
#if defined(TCP_QUICKACK)
    int v = enable ? 1 : 0;
    return ::setsockopt(fd_, IPPROTO_TCP, TCP_QUICKACK, &v, sizeof(v)) == 0;
#else
    (void)enable;
    return true;
#endif
}

bool TcpSocket::set_recv_timeout_ms(std::uint32_t ms) noexcept {
    if (!valid()) return false;
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>(ms % 1000) * 1000;
    return ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
}

bool TcpSocket::set_send_timeout_ms(std::uint32_t ms) noexcept {
    if (!valid()) return false;
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>(ms % 1000) * 1000;
    return ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
}

bool TcpSocket::set_busy_poll(int usec) noexcept {
    if (!valid()) return false;
    int v = usec;
    return ::setsockopt(fd_, SOL_SOCKET, SO_BUSY_POLL, &v, sizeof(v)) == 0;
}

bool TcpSocket::shutdown(int how) noexcept {
    if (!valid()) return false;
    return ::shutdown(fd_, how) == 0;
}

namespace {

// Numeric IPv4 fast path: the overwhelmingly common "127.0.0.1"/"0.0.0.0"
// cases never touch getaddrinfo/NSS.
bool resolve_ipv4(std::string_view host, std::uint16_t port, bool passive_any,
                  sockaddr_storage& out, socklen_t& out_len) noexcept {
    sockaddr_in ain{};
    ain.sin_family = AF_INET;
    ain.sin_port = htons(port);
    if (CHTTP_UNLIKELY(host.empty() || host == "0.0.0.0")) {
        if (!passive_any) return false;
        ain.sin_addr.s_addr = INADDR_ANY;
    } else {
        const std::string hs(host);
        if (::inet_pton(AF_INET, hs.c_str(), &ain.sin_addr) != 1) return false;
    }
    std::memcpy(&out, &ain, sizeof(ain));
    out_len = static_cast<socklen_t>(sizeof(ain));
    return true;
}

// Numeric IPv6 fast path: "::1", "::", or bracketed "[::1]".
bool resolve_ipv6(std::string_view host, std::uint16_t port, bool passive_any,
                  sockaddr_storage& out, socklen_t& out_len) noexcept {
    std::string_view h = host;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    sockaddr_in6 ain6{};
    ain6.sin6_family = AF_INET6;
    ain6.sin6_port = htons(port);
    if (CHTTP_UNLIKELY(h.empty() || h == "::")) {
        if (!passive_any) return false;
        ain6.sin6_addr = in6addr_any;
    } else {
        const std::string hs(h);
        if (::inet_pton(AF_INET6, hs.c_str(), &ain6.sin6_addr) != 1) return false;
    }
    std::memcpy(&out, &ain6, sizeof(ain6));
    out_len = static_cast<socklen_t>(sizeof(ain6));
    return true;
}

// DNS fallback via getaddrinfo (AF_UNSPEC: first usable result wins).
bool resolve_via_getaddrinfo(std::string_view host, std::uint16_t port, bool passive,
                             sockaddr_storage& out, socklen_t& out_len) noexcept {
    std::string_view h = host;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    const std::string host_str(h);
    const std::string port_str = std::to_string(port);
    addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (passive) hints.ai_flags = AI_PASSIVE;
    addrinfo* res = nullptr;
    const bool any_node = passive && (host_str.empty() || host_str == "0.0.0.0" || host_str == "::");
    const char* node = any_node ? nullptr : host_str.c_str();
    if (::getaddrinfo(node, port_str.c_str(), &hints, &res) != 0 || !res) return false;
    bool ok = false;
    for (const addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        if (rp->ai_addrlen > 0 && rp->ai_addrlen <= sizeof(out)) {
            std::memcpy(&out, rp->ai_addr, rp->ai_addrlen);
            out_len = static_cast<socklen_t>(rp->ai_addrlen);
            ok = true;
            break;
        }
    }
    ::freeaddrinfo(res);
    return ok;
}

bool resolve_host(std::string_view host, std::uint16_t port, bool passive,
                  sockaddr_storage& out, socklen_t& out_len) noexcept {
    if (resolve_ipv4(host, port, passive, out, out_len)) return true;
    if (resolve_ipv6(host, port, passive, out, out_len)) return true;
    return resolve_via_getaddrinfo(host, port, passive, out, out_len);
}

} // namespace

bool resolve_endpoint(std::string_view host, std::uint16_t port, bool passive,
                      void* out, std::size_t out_cap, std::uint32_t& out_len) noexcept {
    if (!out || out_cap < sizeof(sockaddr_storage)) return false;
    sockaddr_storage ss{};
    socklen_t len = 0;
    if (!resolve_host(host, port, passive, ss, len)) return false;
    std::memcpy(out, &ss, len);
    out_len = static_cast<std::uint32_t>(len);
    return true;
}

TcpSocket TcpSocket::listen_tcp(std::string_view host, std::uint16_t port, int backlog, bool reuse_port) noexcept {
    sockaddr_storage addr{};
    socklen_t addrlen = 0;
    if (!resolve_host(host, port, true, addr, addrlen)) return {};
    const int family = addr.ss_family != 0 ? addr.ss_family : AF_INET;

    const int s = ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0) return {};
    TcpSocket sock(s);

    sock.set_reuse_addr(true);
    if (reuse_port) sock.set_reuse_port(true);
    // Dual-stack: an IPv6 wildcard listener also accepts IPv4 clients.
    if (family == AF_INET6) {
        int v6only = 0;
        ::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    }
    sock.set_nodelay(true);

    if (::bind(sock.native_handle(), reinterpret_cast<sockaddr*>(&addr), addrlen) != 0) return {};
    if (::listen(sock.native_handle(), backlog) != 0) return {};
    return sock;
}

TcpSocket TcpSocket::accept_one() noexcept {
    if (!valid()) return {};
    int c;
    do {
        c = ::accept4(fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    } while (c < 0 && errno == EINTR);
    if (c < 0) return {};
    TcpSocket client(c);
    // TCP_NODELAY is inherited from the listening socket on Linux.
    return client;
}

static TcpSocket connect_address(sockaddr_storage addr, socklen_t addrlen,
                                 std::uint32_t timeout_ms, bool nonblocking) noexcept {
    const int family = addr.ss_family;

    const int s = ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0) return {};
    TcpSocket sock(s);

    sock.set_nodelay(true);

    const int cr = ::connect(sock.native_handle(), reinterpret_cast<sockaddr*>(&addr), addrlen);
    if (cr != 0) {
        const int err = errno;
        if (err != EAGAIN && err != EWOULDBLOCK && err != EINPROGRESS && err != EINTR) return {};
        // A blocking caller must not receive a socket whose connect is pending.
        if (!nonblocking || timeout_ms > 0) {
            struct pollfd pfd{};
            pfd.fd = sock.native_handle();
            pfd.events = POLLOUT;
            const auto deadline = steady_now_ms() + timeout_ms;
            int pr;
            for (;;) {
                int timeout = -1;
                if (timeout_ms != 0) {
                    const auto now = steady_now_ms();
                    if (now >= deadline) return {};
                    const auto remaining = deadline - now;
                    timeout = remaining > static_cast<std::uint64_t>(INT_MAX)
                    ? INT_MAX : static_cast<int>(remaining);
                }
                pr = ::poll(&pfd, 1, timeout);
                if (pr > 0) break;
                if (pr < 0 && errno != EINTR) return {};
                if (pr == 0 && timeout_ms == 0) return {};
            }
            int so_err = 0;
            socklen_t sl = sizeof(so_err);
            if (::getsockopt(sock.native_handle(), SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0) return {};
            if (so_err != 0) return {};
        }
    }

    if (!nonblocking && !sock.set_nonblocking(false)) return {};
    return sock;
}

TcpSocket TcpSocket::connect_tcp(std::string_view host, std::uint16_t port,
                                 std::uint32_t timeout_ms, bool nonblocking) noexcept {
    sockaddr_storage addr{};
    socklen_t len = 0;
    if (resolve_ipv4(host, port, false, addr, len) || resolve_ipv6(host, port, false, addr, len))
        return connect_address(addr, len, timeout_ms, nonblocking);

    const auto deadline = steady_now_ms() + timeout_ms;
    addrinfo hints{}, *list = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (::getaddrinfo(std::string(host).c_str(), std::to_string(port).c_str(), &hints, &list) != 0)
        return {};
    TcpSocket result;
    for (auto* item = list; item; item = item->ai_next) {
        if (!item->ai_addr || item->ai_addrlen > sizeof(addr)) continue;
        std::memcpy(&addr, item->ai_addr, item->ai_addrlen);
        auto remaining = timeout_ms;
        if (timeout_ms) {
            const auto now = steady_now_ms();
            if (now >= deadline) break;
            remaining = static_cast<std::uint32_t>(deadline - now);
        }
        result = connect_address(addr, item->ai_addrlen, remaining, nonblocking);
        if (result.valid()) break;
    }
    ::freeaddrinfo(list);
    return result;
}

IoResult TcpSocket::recv_some(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!valid() || cap == 0) return IoResult::Error;
    ssize_t n;
    do { n = ::recv(fd_, dst, cap, 0); } while (n < 0 && errno == EINTR);
    if (n > 0) {
        out_read = static_cast<std::size_t>(n);
        return IoResult::Ok;
    }
    if (n == 0) return IoResult::Eof;
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) return IoResult::WouldBlock;
    return IoResult::Error;
}

IoResult TcpSocket::send_some(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept {
    out_sent = 0;
    if (!valid() || len == 0) return IoResult::Error;
    ssize_t n;
    do { n = ::send(fd_, src, len, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    if (n > 0) {
        out_sent = static_cast<std::size_t>(n);
        return IoResult::Ok;
    }
    if (n == 0) return IoResult::WouldBlock;
    const int err = errno;
    if (err == EAGAIN || err == EWOULDBLOCK) return IoResult::WouldBlock;
    return IoResult::Error;
}

namespace {

template<bool Send>
IoResult transfer_vector(int fd, std::span<const iovec> segments, std::size_t& bytes) noexcept {
    bytes = 0;
    if (fd < 0 || segments.empty() || segments.size() > IOV_MAX) return IoResult::Error;
    while (!segments.empty() && !segments.front().iov_len) segments = segments.subspan(1);
    if (segments.empty()) return IoResult::Error;
    msghdr msg{};
    // Neither system call modifies the iovec descriptors.
    msg.msg_iov = const_cast<iovec*>(segments.data());
    msg.msg_iovlen = segments.size();
    ssize_t n;
    do {
        if constexpr (Send) n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
        else n = ::recvmsg(fd, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? IoResult::WouldBlock : IoResult::Error;
    if (!n) return Send ? IoResult::WouldBlock : IoResult::Eof;
    bytes = static_cast<std::size_t>(n);
    return IoResult::Ok;
}

} // namespace

IoResult TcpSocket::sendv_some(std::span<const iovec> segments, std::size_t& sent) noexcept {
    return transfer_vector<true>(fd_, segments, sent);
}

IoResult TcpSocket::recvv_some(std::span<const iovec> segments, std::size_t& received) noexcept {
    return transfer_vector<false>(fd_, segments, received);
}

bool TcpSocket::send_all_blocking(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept {
    out_sent = 0;
    while (out_sent < len) {
        std::size_t n = 0;
        const IoResult r = send_some(src + out_sent, len - out_sent, n);
        if (r != IoResult::Ok) return false;
        out_sent += n;
    }
    return true;
}

// ============================================================================
// Async DNS: tiny 2-thread pool + 30 s cache (never on EventLoop threads)
// ============================================================================
namespace {

struct DnsPool {
    struct Job {
        std::string host;
        std::uint16_t port = 0;
        DnsCallback cb = nullptr;
        void* user = nullptr;
    };
    struct CacheEntry {
        sockaddr_storage addr{};
        std::uint32_t len = 0;
        std::uint64_t expire_ms = 0;
    };

    std::mutex mu;
    std::condition_variable cv;
    std::deque<Job> queue;
    std::unordered_map<std::string, CacheEntry> cache;
    std::thread workers[2];
    bool started = false;
    bool stop = false;

    void start_locked() {
        if (started) return;
        started = true;
        for (auto& t : workers) {
            t = std::thread([this]() { worker_loop(); });
        }
    }

    void worker_loop() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [this]() { return stop || !queue.empty(); });
                if (queue.empty()) {
                    if (stop) return;
                    continue;
                }
                job = std::move(queue.front());
                queue.pop_front();
            }
            sockaddr_storage ss{};
            socklen_t slen = 0;
            const bool ok = resolve_host(job.host, job.port, false, ss, slen);
            if (ok) {
                const std::string key = job.host + '#' + std::to_string(job.port);
                std::lock_guard<std::mutex> lk(mu);
                CacheEntry e;
                e.addr = ss;
                e.len = static_cast<std::uint32_t>(slen);
                e.expire_ms = steady_now_ms() + 30000;
                if (cache.size() >= 4096) {
                    const auto now = steady_now_ms();
                    std::erase_if(cache, [now](const auto& kv) { return kv.second.expire_ms <= now; });
                    if (cache.size() >= 4096) cache.erase(cache.begin());
                }
                cache[key] = e;
            }
            if (job.cb) job.cb(job.user, ok, ok ? static_cast<const void*>(&ss) : nullptr,
                               ok ? static_cast<std::uint32_t>(slen) : 0u);
        }
    }

    ~DnsPool() {
        {
            std::lock_guard<std::mutex> lk(mu);
            stop = true;
        }
        cv.notify_all();
        for (auto& t : workers) {
            if (t.joinable()) t.join();
        }
    }
};

DnsPool& dns_pool() {
    static DnsPool pool;
    return pool;
}

} // namespace

bool dns_resolve_async(std::string_view host, std::uint16_t port, DnsCallback cb, void* user) noexcept {
    if (!cb || host.empty()) return false;
    DnsPool& pool = dns_pool();
    bool hit = false;
    sockaddr_storage hit_addr{};
    std::uint32_t hit_len = 0;
    {
        std::lock_guard<std::mutex> lk(pool.mu);
        pool.start_locked();
        const std::string key = std::string(host) + '#' + std::to_string(port);
        auto it = pool.cache.find(key);
        if (it != pool.cache.end()) {
            if (steady_now_ms() < it->second.expire_ms) {
                hit = true;
                hit_addr = it->second.addr;
                hit_len = it->second.len;
            } else {
                if (pool.queue.size() >= 4096) return false;
                pool.cache.erase(it);
                DnsPool::Job job;
                job.host = std::string(host);
                job.port = port;
                job.cb = cb;
                job.user = user;
                pool.queue.push_back(std::move(job));
            }
        } else {
            if (pool.queue.size() >= 4096) return false;
            DnsPool::Job job;
            job.host = std::string(host);
            job.port = port;
            job.cb = cb;
            job.user = user;
            pool.queue.push_back(std::move(job));
        }
    }
    if (hit) {
        cb(user, true, &hit_addr, hit_len);
        return true;
    }
    pool.cv.notify_one();
    return true;
}

} // namespace chttp
