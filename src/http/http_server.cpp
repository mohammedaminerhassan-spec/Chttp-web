#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/http/http_server.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <limits>

#if defined(__AVX2__)
  #include <immintrin.h>
#endif

#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/uio.h>
#if defined(__GLIBC__)
  #include <malloc.h> // malloc_trim
#endif

namespace chttp {

namespace {

constexpr bool over_budget(std::size_t used, std::size_t add, std::size_t limit) noexcept {
    return used > limit || add > limit - used;
}
constexpr std::size_t wire_limit(const ServerConfig& cfg) noexcept {
    return over_budget(cfg.max_body_size, cfg.max_header_size, SIZE_MAX)
        ? SIZE_MAX : cfg.max_body_size + cfg.max_header_size;
}
thread_local HttpServer* current_server = nullptr;
constexpr std::uint32_t kClientRead = kEvRead | kEvReadClosed;

// 2-digit decimal LUT for ultra-fast Content-Length formatting (0..99).
inline constexpr char kDigits2[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

void pin_current_thread_to_core(std::size_t worker_id) noexcept {
    // Intersect with the process affinity mask (containers/cpusets):
    // hardware_concurrency() alone can name CPUs we are not allowed on.
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0) return;
    int count = 0;
    for (int i = 0; i < CPU_SETSIZE; ++i) {
        if (CPU_ISSET(i, &allowed)) ++count;
    }
    if (count == 0) return;
    const std::size_t want = worker_id % static_cast<std::size_t>(count);
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    std::size_t seen = 0;
    for (int i = 0; i < CPU_SETSIZE; ++i) {
        if (!CPU_ISSET(i, &allowed)) continue;
        if (seen == want) {
            CPU_SET(i, &cpuset);
            break;
        }
        ++seen;
    }
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
}

// Inline small copy: word stores for n<=64 avoid a libc memcpy PLT call.
CHTTP_FORCE_INLINE void copy_bytes(char* dst, const char* src, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t v = 0;
        std::memcpy(&v, src + i, 8);
        std::memcpy(dst + i, &v, 8);
    }
    for (; i < n; ++i) dst[i] = src[i];
}

// Word-at-a-time copy for the ~100 B template prefix: straight-line 8-byte
// loads/stores plus one overlapping tail word beat a libc memcpy PLT call.
// Buffers are always distinct (template -> cork), so overlap is safe.
CHTTP_FORCE_INLINE void copy_words(char* dst, const char* src, std::size_t n) noexcept {
    if (CHTTP_UNLIKELY(n < 16)) { copy_bytes(dst, src, n); return; }
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t v = 0;
        std::memcpy(&v, src + i, 8);
        std::memcpy(dst + i, &v, 8);
    }
    if (i < n) {
        std::uint64_t v = 0;
        std::memcpy(&v, src + n - 8, 8);
        std::memcpy(dst + n - 8, &v, 8);
    }
}

CHTTP_FORCE_INLINE void add_relaxed(std::atomic<std::uint64_t>& ctr, std::uint64_t delta) noexcept {
    ctr.store(ctr.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
}

// Overlapping-word inline copy for short bodies (0..64 B): zero byte loop for >=8 B.
CHTTP_FORCE_INLINE void copy_small(char* dst, const char* src, std::size_t n) noexcept {
    if (n <= 8) {
        if (n >= 4) {
            std::uint32_t a = 0, b = 0;
            std::memcpy(&a, src, 4);
            std::memcpy(&b, src + n - 4, 4);
            std::memcpy(dst, &a, 4);
            std::memcpy(dst + n - 4, &b, 4);
        } else if (n > 0) {
            dst[0] = src[0];
            if (n >= 2) dst[1] = src[1];
            if (n == 3) dst[2] = src[2];
        }
        return;
    }
    if (n <= 16) {
        std::uint64_t a = 0, b = 0;
        std::memcpy(&a, src, 8);
        std::memcpy(&b, src + n - 8, 8);
        std::memcpy(dst, &a, 8);
        std::memcpy(dst + n - 8, &b, 8);
        return;
    }
    if (n <= 32) {
        std::uint64_t a = 0, b = 0, c = 0, d = 0;
        std::memcpy(&a, src, 8);
        std::memcpy(&b, src + 8, 8);
        std::memcpy(&c, src + n - 16, 8);
        std::memcpy(&d, src + n - 8, 8);
        std::memcpy(dst, &a, 8);
        std::memcpy(dst + 8, &b, 8);
        std::memcpy(dst + n - 16, &c, 8);
        std::memcpy(dst + n - 8, &d, 8);
        return;
    }
    std::memcpy(dst, src, n);
}

// Fast copy for HeaderTemplate::prefix (160 B buffer, len <= 128).
// Caller ensures dst has at least 128 writable bytes when using the AVX2 path.
CHTTP_FORCE_INLINE void copy_prefix_fast(char* dst, const char* src, std::size_t n) noexcept {
#if defined(__AVX2__)
    if (CHTTP_LIKELY(n <= 128)) {
        const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src));
        const __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 32));

        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 32), v1);
        if (n <= 64) return;
        const __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 64));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 64), v2);
        if (n > 96) {
            const __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 96));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 96), v3);
        }
        return;
    }
#endif
    copy_words(dst, src, n);
}

CHTTP_FORCE_INLINE bool header_has_token_icase(std::string_view val, std::string_view token) noexcept {
    while (!val.empty()) {
        const char* comma = simd::find_byte(val.data(), val.size(), ',');
        std::string_view part = comma ? val.substr(0, static_cast<std::size_t>(comma - val.data())) : val;
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
        if (simd::eq_icase(part, token)) return true;
        if (!comma) break;
        val.remove_prefix(static_cast<std::size_t>(comma - val.data()) + 1);
    }
    return false;
}

CHTTP_FORCE_INLINE int template_kind(std::string_view type) noexcept {
    if (type.size() == sizeof(Response::kCtTextPlain) - 1 &&
        (type.data() == Response::kCtTextPlain || type == Response::kCtTextPlain)) return 0;
    if (type.size() == sizeof(Response::kCtAppJson) - 1 &&
        (type.data() == Response::kCtAppJson || type == Response::kCtAppJson)) return 1;
    return -1;
}

} // namespace

HttpServer::HttpServer(ServerConfig cfg) noexcept
    : cfg_(std::move(cfg)) {
    if (cfg_.threads == 0) cfg_.threads = 1;
    workers_.reserve(cfg_.threads);
    for (std::size_t i = 0; i < cfg_.threads; ++i) {
        workers_.push_back(std::make_unique<Worker>(this, i, cfg_));
    }
}

HttpServer::~HttpServer() noexcept {
    stop();
}

void HttpServer::on_websocket(std::string_view path, WsMessageHandler handler) {
    ws_path_ = std::string(path);
    ws_handler_ = std::move(handler);
}

bool HttpServer::enable_tls(std::string_view cert_pem_path, std::string_view key_pem_path) noexcept {
    if (!tls_ctx_.init_server(cert_pem_path, key_pem_path, true)) return false;
    tls_enabled_ = true;
    return true;
}

bool HttpServer::bind() noexcept {
    if (!cfg_.max_conns || !cfg_.recv_buf_size || !cfg_.send_buf_size || !cfg_.max_queued_bytes) return false;
    if (listen_sock_.valid()) return true;
    for (const auto& w : workers_)
        if (!w->recv_buf.data() || !w->send_buf.data() || !w->conn_pool.available()) return false;
    net_init();
    listen_sock_ = TcpSocket::listen_tcp(cfg_.host, cfg_.port, cfg_.backlog, true);
    if (!listen_sock_.valid()) return false;

    sockaddr_storage addr{};
    socklen_t alen = sizeof(addr);
    if (::getsockname(listen_sock_.native_handle(),
                      reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
        if (addr.ss_family == AF_INET) {
            bound_port_ = ntohs(reinterpret_cast<sockaddr_in*>(&addr)->sin_port);
        } else if (addr.ss_family == AF_INET6) {
            bound_port_ = ntohs(reinterpret_cast<sockaddr_in6*>(&addr)->sin6_port);
        }
    }
#if defined(__GLIBC__)
    // Return transient startup heap pages (router registration, worker
    // construction churn) to the OS before serving: lower idle RSS.
    ::malloc_trim(0);
#endif
    return true;
}

void HttpServer::spawn_worker(Worker* w, bool own_listen_sock) noexcept {
    w->listen_ready.store(0, std::memory_order_relaxed);
    w->thread = std::thread([this, w, own_listen_sock]() {
        if (cfg_.pin_threads) pin_current_thread_to_core(w->id);
        chttp_socket_t lfd = listen_sock_.native_handle();
#if defined(CHTTP_PLATFORM_LINUX)
        if (own_listen_sock && cfg_.threads > 1 && bound_port_ > 0) {
            w->listen_sock = TcpSocket::listen_tcp(cfg_.host, bound_port_, cfg_.backlog, true);
            if (w->listen_sock.valid()) lfd = w->listen_sock.native_handle();
        }
#else
        (void)own_listen_sock;
#endif
        const std::uint64_t lh = w->loop.add(lfd, kEvRead, &HttpServer::on_accept_ev, w);
        w->listen_ready.store(lh ? 1 : -1, std::memory_order_release);
        w->listen_ready.notify_one();
        if (lh) {
            serve_worker(w);
            w->loop.remove_handle(lh);
        } else request_stop();
        w->listen_sock.close();
    });
}

bool HttpServer::run() noexcept {
    if (!listen_sock_.valid() && !bind()) return false;
    if (stop_requested_.load(std::memory_order_acquire)) return true;
    running_.store(true, std::memory_order_release);
    if (stop_requested_.load(std::memory_order_acquire)) {
        running_.store(false, std::memory_order_release);
        return true;
    }

    // Spawn secondary workers if threads > 1
    for (std::size_t i = 1; i < workers_.size(); ++i) {
        spawn_worker(workers_[i].get(), true);
    }

    // Primary worker runs on caller thread
    Worker* main_w = workers_[0].get();
    if (cfg_.pin_threads) pin_current_thread_to_core(main_w->id);
    const std::uint64_t lh = main_w->loop.add(listen_sock_.native_handle(), kEvRead, &HttpServer::on_accept_ev, main_w);
    if (lh) {
        serve_worker(main_w);
        main_w->loop.remove_handle(lh);
    } else request_stop();

    for (std::size_t i = 1; i < workers_.size(); ++i) {
        if (workers_[i]->thread.joinable()) workers_[i]->thread.join();
    }
    for (std::size_t i = 1; i < workers_.size(); ++i)
        if (workers_[i]->listen_ready.load(std::memory_order_acquire) < 0) return false;
    return lh != 0;
}

bool HttpServer::start_async() noexcept {
    if (!listen_sock_.valid() && !bind()) return false;
    if (running_.load(std::memory_order_acquire)) return true;
    if (stop_requested_.load(std::memory_order_acquire)) return true;

    running_.store(true, std::memory_order_release);
    for (auto& wp : workers_) {
        spawn_worker(wp.get(), wp->id > 0);
    }
    for (auto& wp : workers_) {
        wp->listen_ready.wait(0, std::memory_order_acquire);
        if (wp->listen_ready.load(std::memory_order_acquire) < 0) {
            stop();
            return false;
        }
    }
    return true;
}

void HttpServer::stop() noexcept {
    if (current_server == this) { request_stop(); return; }
    running_.store(false, std::memory_order_release);
    for (auto& wp : workers_) {
        wp->loop.stop();
    }
    // Only start_async owns a thread for worker zero. run() joins its
    // secondary workers itself. request_stop may already have cleared running_.
    if (!workers_.empty() && workers_[0]->thread.joinable()) {
        for (auto& wp : workers_) {
            if (wp->thread.joinable()) wp->thread.join();
        }
    }
    stop_requested_.store(false, std::memory_order_release);
    listen_sock_.close();
}

ServerStats HttpServer::stats() const noexcept {
    ServerStats s;
    s.conn_struct_size = sizeof(Connection);
    for (const auto& wp : workers_) {
        s.total_requests  += wp->total_requests.load(std::memory_order_relaxed);
        s.total_bytes_in  += wp->total_bytes_in.load(std::memory_order_relaxed);
        s.total_bytes_out += wp->total_bytes_out.load(std::memory_order_relaxed);
        s.active_conns    += wp->active_conns.load(std::memory_order_relaxed);
        s.pool_bytes      += wp->conn_pool.bytes_reserved();
        s.ws_messages_in  += wp->ws_messages_in.load(std::memory_order_relaxed);
        s.ws_messages_out += wp->ws_messages_out.load(std::memory_order_relaxed);
    }
    return s;
}

void HttpServer::on_accept_ev(chttp_socket_t, std::uint32_t events, void* ud) noexcept {
    if (events & kEvRead) {
        auto* w = static_cast<Worker*>(ud);
        w->server->handle_accept(w);
    }
}

void HttpServer::on_client_ev(chttp_socket_t, std::uint32_t events, void* ud) noexcept {
    auto* conn = static_cast<Connection*>(ud);
    conn->worker->server->handle_client_io(conn, events);
}

void HttpServer::cancel_request_timer(Connection* conn) noexcept {
    if (conn->request_timer) {
        conn->worker->loop.timers().cancel(conn->request_timer);
        conn->request_timer = nullptr;
    }
    conn->request_start_ms = 0;
}

void HttpServer::arm_request_timer(Connection* conn, bool headers_done) noexcept {
    const auto now = conn->worker->now_ms ? conn->worker->now_ms : steady_now_ms();
    if (!conn->request_start_ms) conn->request_start_ms = now;
    auto delay = cfg_.request_timeout_ms;
    if (!headers_done && cfg_.header_timeout_ms && (!delay || cfg_.header_timeout_ms < delay))
        delay = cfg_.header_timeout_ms;
    const auto start = conn->request_start_ms;
    if (conn->request_timer) {
        if (delay && conn->request_timer->expire_ms - start == delay) return;
        conn->worker->loop.timers().cancel(conn->request_timer);
        conn->request_timer = nullptr;
    }
    if (!delay) return;
    const auto elapsed = now - start;
    conn->request_timer = conn->worker->loop.timers().schedule(
        delay > elapsed ? delay - elapsed : 0, &HttpServer::on_request_timeout, conn, now);
    if (!conn->request_timer) conn->state = ConnState::Closing;
}

void HttpServer::on_request_timeout(void* ud) noexcept {
    auto* conn = static_cast<Connection*>(ud);
    conn->request_timer = nullptr;
    if (conn->state != ConnState::Http) return;
    auto* server = conn->worker->server;
    static constexpr char timeout[] = "HTTP/1.1 408 Request Timeout\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    server->reset_http_inc(conn);
    server->write_or_queue(conn, timeout, sizeof(timeout) - 1);
    conn->state = ConnState::Closing;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (conn->uring_send_pending) return;
#endif
    if (!server->queued_tx_bytes(conn)) server->close_conn(conn);
    else server->set_read_interest(conn, false);
}

void HttpServer::on_idle_timeout(void* ud) noexcept {
    auto* conn = static_cast<Connection*>(ud);
    conn->idle_timer = nullptr;
    auto* w = conn->worker;
    auto* server = w->server;
    const auto timeout = server->cfg_.idle_timeout_ms;
    const auto elapsed = w->now_ms - conn->last_active_ms;
    // Active sockets keep their original wheel node until it fires.
    if (elapsed < timeout) {
        conn->idle_timer = w->loop.timers().schedule(timeout - elapsed, &HttpServer::on_idle_timeout,
                                                     conn, w->now_ms);
        if (conn->idle_timer) return;
    }
    server->close_conn(conn);
}

void HttpServer::on_ws_ping_timeout(void* ud) noexcept {
    auto* conn = static_cast<Connection*>(ud);
    conn->ws_ping_timer = nullptr;
    Worker* w = conn->worker;
    HttpServer* srv = w->server;
    if (srv->cfg_.ws_ping_interval_ms == 0 || conn->state != ConnState::WebSocket) return;
    if (conn->ws_awaiting_pong) {
        srv->close_conn(conn); // peer ignored the previous ping: dead conn
        return;
    }
    std::uint8_t ping_frame[4];
    const std::size_t n = ws::encode_frame(ping_frame, sizeof(ping_frame), ws::Opcode::Ping, nullptr, 0);
    srv->write_or_queue(conn, ping_frame, n);
    conn->ws_awaiting_pong = true;
    conn->ws_ping_timer = w->loop.timers().schedule(
        srv->cfg_.ws_ping_interval_ms, &HttpServer::on_ws_ping_timeout, conn,
        w->now_ms ? w->now_ms : steady_now_ms());
}

void HttpServer::arm_idle_timer(Worker* w, Connection* conn) noexcept {
    if (cfg_.idle_timeout_ms > 0) {
        conn->last_active_ms = w->now_ms ? w->now_ms : steady_now_ms();
        conn->idle_timer = w->loop.timers().schedule(
            cfg_.idle_timeout_ms, &HttpServer::on_idle_timeout, conn, conn->last_active_ms);
    }
}

HttpServer::Connection* HttpServer::setup_accepted(Worker* w, TcpSocket client, bool& pool_exhausted) noexcept {
    pool_exhausted = false;
    Connection* conn = w->conn_pool.acquire();
    if (CHTTP_UNLIKELY(!conn)) {
        pool_exhausted = true;
        return nullptr; // client closes via TcpSocket destruction
    }
    add_relaxed(w->active_conns, 1);
    conn->sock   = std::move(client);
    conn->worker = w;
    if (cfg_.sock_recv_buf > 0) conn->sock.set_recv_buf(cfg_.sock_recv_buf);
    if (cfg_.sock_send_buf > 0) conn->sock.set_send_buf(cfg_.sock_send_buf);
    conn->sock.set_quickack(true); // avoid delayed-ACK stalls on new conns
    // Link into the worker active list (O(1) unlink in close_conn,
    // full iteration for graceful drain at shutdown).
    conn->list_prev = nullptr;
    conn->list_next = w->conn_head;
    if (w->conn_head) w->conn_head->list_prev = conn;
    w->conn_head = conn;
    conn->in_conn_list = true;
    if (cfg_.busy_poll_us > 0) {
        static std::atomic<bool> s_busy_poll_denied{false};
        if (!s_busy_poll_denied.load(std::memory_order_relaxed)) {
            if (!conn->sock.set_busy_poll(cfg_.busy_poll_us) && errno == EPERM) {
                s_busy_poll_denied.store(true, std::memory_order_relaxed);
            }
        }
    }
    if (tls_enabled_) {
        conn->tls = new (std::nothrow) ServerTls(tls_ctx_);
        if (!conn->tls || !conn->tls->valid()) {
            unlink_conn(conn);
            w->conn_pool.release(conn);
            w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
            return nullptr;
        }
        conn->state = ConnState::TlsHandshake;
    } else {
        conn->state = ConnState::Http;
    }
    return conn;
}

void HttpServer::handle_accept(Worker* w) noexcept {
    w->accept_deferred = false;
    TcpSocket& lsock = w->listen_sock.valid() ? w->listen_sock : listen_sock_;
    // Drain accept queue completely until WouldBlock (required for Linux EPOLLET)
    for (;;) {
        // Check BEFORE accept_one: accepting then failing to park the fd would
        // drop a queued connection. Defer instead (drained when a slot frees).
        if (w->conn_pool.available() == 0) {
            w->accept_deferred = true;
            break;
        }
        TcpSocket client = lsock.accept_one();
        if (!client.valid()) break;

        bool pool_exhausted = false;
        Connection* conn = setup_accepted(w, std::move(client), pool_exhausted);
        if (CHTTP_UNLIKELY(!conn)) {
            if (pool_exhausted) {
                // EPOLLET will not re-fire for already-queued connections:
                // remember to drain the backlog when a slot frees (serve_worker).
                w->accept_deferred = true;
                break;
            }
            continue;
        }

        conn->loop_handle = w->loop.add(conn->sock.native_handle(), kClientRead, &HttpServer::on_client_ev, conn);
        if (conn->loop_handle == 0) {
            unlink_conn(conn);
            w->conn_pool.release(conn);
            w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
            continue;
        }
        arm_idle_timer(w, conn);
    }
}

void HttpServer::refresh_time(Worker* w) noexcept {
    // One cheap vDSO read per batch. A fixed poll count can lag by seconds
    // when events arrive just before each wait would time out.
    const auto now = steady_now_ms();
    if (now == w->now_ms) return;
    w->now_ms = now;
    if (w->loop.timers().needs_tick(now)) w->loop.timers().tick(now);
    if (cfg_.send_date_header && now - w->last_date_ms >= 1000) {
        w->last_date_ms = now;
        DateCache::refresh();
        w->date_sec_cached = DateCache::current_sec();
    }
}

void HttpServer::serve_worker(Worker* w) noexcept {
    struct Owner {
        HttpServer* previous = current_server;
        ~Owner() { current_server = previous; }
    } owner;
    current_server = this;
    // A restart can replace the router's entries and invalidate stored views.
    w->get_size = 0;
    w->last_route = {};
    for (auto& slot : w->route_cache) slot = {};
    w->now_ms = steady_now_ms();
    w->last_date_ms = w->now_ms;
    if (cfg_.send_date_header) {
        DateCache::refresh();
        w->date_sec_cached = DateCache::current_sec();
    }
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (cfg_.use_io_uring && init_uring(w)) {
        uring_loop(w);
        return;
    }
#endif
    while (running_.load(std::memory_order_acquire)) {
        const int nev = w->loop.poll_once(50, w->now_ms);
        if (nev < 0) { request_stop(); break; }
        refresh_time(w);
        // Publish plain hot-path counters once per batch for stats() readers.
        if (nev > 0) {
            w->total_requests.store(w->reqs_plain, std::memory_order_relaxed);
            w->total_bytes_in.store(w->bytes_in_plain, std::memory_order_relaxed);
            w->total_bytes_out.store(w->bytes_out_plain, std::memory_order_relaxed);
            w->ws_messages_in.store(w->ws_in_plain, std::memory_order_relaxed);
            w->ws_messages_out.store(w->ws_out_plain, std::memory_order_relaxed);
        }
        // A slot may have freed (close in the batch above): drain the accept
        // backlog that EPOLLET will not re-notify for already-queued conns.
        if (w->accept_deferred && w->conn_pool.available() > 0) {
            w->accept_deferred = false;
            handle_accept(w);
        }
    }
    // Graceful drain: flush what we can, then FIN+close every live conn
    // (instead of leaking fds in the pool slab at shutdown).
    drain_worker_conns(w);
    w->total_requests.store(w->reqs_plain, std::memory_order_relaxed);
    w->total_bytes_in.store(w->bytes_in_plain, std::memory_order_relaxed);
    w->total_bytes_out.store(w->bytes_out_plain, std::memory_order_relaxed);
    w->ws_messages_in.store(w->ws_in_plain, std::memory_order_relaxed);
    w->ws_messages_out.store(w->ws_out_plain, std::memory_order_relaxed);
}

void HttpServer::drain_worker_conns(Worker* w) noexcept {
    while (w->conn_head != nullptr) {
        Connection* conn = w->conn_head; // close_conn unlinks it
        if (conn->tls) {
            conn->tls->shutdown();
            drain_tls_tx(conn);
        } else if (queued_tx_bytes(conn) > 0) {
            conn->state = ConnState::Closing;
            flush_pending(conn); // one best-effort send attempt
        }
        if (conn->sock.valid()) conn->sock.shutdown(2);
        close_conn(conn);
    }
}

void HttpServer::unlink_conn(Connection* conn) noexcept {
    if (!conn || !conn->in_conn_list) return;
    Worker* w = conn->worker;
    if (conn->list_prev) {
        conn->list_prev->list_next = conn->list_next;
    } else if (w) {
        w->conn_head = conn->list_next;
    }
    if (conn->list_next) conn->list_next->list_prev = conn->list_prev;
    conn->list_prev = nullptr;
    conn->list_next = nullptr;
    conn->in_conn_list = false;
}

void HttpServer::release_partial_rx(Connection* conn) noexcept {
    if (!conn || !conn->partial_rx) return;
    conn->worker->release_partial_buf(conn->partial_rx);
    conn->partial_rx = nullptr;
}

void HttpServer::reset_http_inc(Connection* conn) noexcept {
    if (!conn) return;
    cancel_request_timer(conn);
    if (conn->inc) {
        conn->worker->release_inc_state(conn->inc);
        conn->inc = nullptr;
    }
    conn->request_start_ms = 0;
    conn->chunks = {};
    conn->total_len_cached = 0;
    release_partial_rx(conn);
}

void HttpServer::conn_want_write(Connection* conn) noexcept {
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    Worker* w = conn->worker;
    if (w->uring_mode) {
        if (!conn->uring_poll_pending) uring_submit_poll(w, conn);
        return;
    }
#endif
    set_read_interest(conn, !conn->read_paused);
}

void HttpServer::set_read_interest(Connection* conn, bool want_read) noexcept {
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (conn->worker->uring_mode) return; // recv gated by read_paused in uring_submit_recv
#endif
    std::uint32_t ev = want_read ? kClientRead : 0u;
    if (queued_tx_bytes(conn) > 0) ev |= kEvWrite;
    if (ev == 0) ev = kEvWrite;
    conn->worker->loop.modify_handle(conn->loop_handle, ev);
}

// Resume reading/processing after backpressure drains below the low watermark.
void HttpServer::maybe_resume_read(Connection* conn) noexcept {
    if (!conn->read_paused) return;
    if (queued_tx_bytes(conn) > cfg_.max_pending_tx / 4) return;
    conn->read_paused = false;
    if (conn->state == ConnState::Closing) return;
    if (conn->partial_rx != nullptr && !conn->partial_rx->empty()) {
        if (conn->state == ConnState::Http) {
            process_http(conn, reinterpret_cast<std::uint8_t*>(conn->partial_rx->data()),
                         conn->partial_rx->size());
        } else if (conn->state == ConnState::Http2) {
            process_h2(conn, reinterpret_cast<std::uint8_t*>(conn->partial_rx->data()),
                       conn->partial_rx->size());
        } else if (conn->state == ConnState::WebSocket) {
            process_ws(conn, reinterpret_cast<std::uint8_t*>(conn->partial_rx->data()),
                       conn->partial_rx->size());
        }
    }
    // TLS may still hold already-decrypted bytes inside OpenSSL's internal buffer
    // (or encrypted bytes fed while read_paused in io_uring) that will NOT trigger
    // another readiness wakeup.
    if (conn->tls != nullptr && !conn->read_paused && conn->state != ConnState::Closing) {
        if (resume_tls(conn)) conn->state = ConnState::Closing;
    }
    if (conn->read_paused || conn->state == ConnState::Closing) return; // re-paused while processing
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (conn->worker->uring_mode) {
        uring_submit_recv(conn->worker, conn);
        return;
    }
#endif
    set_read_interest(conn, true);
}

void HttpServer::process_read_data(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
        Worker* w = conn->worker;
        const auto now = w->now_ms ? w->now_ms : steady_now_ms();
        if (conn->request_timer && now >= conn->request_timer->expire_ms) {
            cancel_request_timer(conn);
            reset_http_inc(conn);
            static constexpr char timeout[] = "HTTP/1.1 408 Request Timeout\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            write_or_queue(conn, timeout, sizeof(timeout) - 1);
            conn->state = ConnState::Closing;
            return;
        }
        // A single read can contain the tail of this request and the next one.
        if (len > cfg_.max_total_partial_bytes ||
            w->partial_bytes > cfg_.max_total_partial_bytes - len ||
            (conn->state != ConnState::Http &&
             over_budget(conn->partial_rx->size(), len, wire_limit(cfg_)))) {
            conn->state = ConnState::Closing;
            return;
        }
        conn->partial_rx->append(reinterpret_cast<const char*>(data), len);
        w->partial_bytes += len;
        auto* ptr = reinterpret_cast<std::uint8_t*>(conn->partial_rx->data());
        const std::size_t plen = conn->partial_rx->size();
        if (conn->state == ConnState::Http) process_http(conn, ptr, plen);
        else if (conn->state == ConnState::Http2) process_h2(conn, ptr, plen);
        else if (conn->state == ConnState::WebSocket) process_ws(conn, ptr, plen);
    } else {
        if (conn->state == ConnState::Http) process_http(conn, data, len);
        else if (conn->state == ConnState::Http2) process_h2(conn, data, len);
        else if (conn->state == ConnState::WebSocket) process_ws(conn, data, len);
    }
}

// Returns true when the connection must close (handshake/decrypt failure).
bool HttpServer::feed_tls(Connection* conn, const std::uint8_t* data, std::size_t len) noexcept {
    Worker* w = conn->worker;
    if (conn->tls->feed_encrypted(data, len) != len) return true; // BIO backpressure/failure: never drop bytes silently
    if (conn->state == ConnState::TlsHandshake) {
        TlsStatus hs = conn->tls->do_handshake();
        if (!drain_tls_tx(conn)) return true;
        if (hs == TlsStatus::Ok) {
            if (conn->tls->negotiated_alpn() == "h2") {
                h2::Settings settings;
                settings.max_header_list_size = static_cast<std::uint32_t>(
                    std::min<std::size_t>(cfg_.max_header_size, UINT32_MAX));
                conn->h2 = new (std::nothrow) h2::Session(h2::Session::Role::Server, settings,
                                                         cfg_.max_body_size);
                if (!conn->h2) return true;
                conn->h2->set_request_handler([this, w](std::uint32_t, const HttpRequest& req, Response& resp) {
                    RouteParamList params;
                    const RouteEntry* entry = router_.match_entry(req.method, req.path, params);
                    if (params.empty()) {
                        router_.dispatch(entry, req, resp);
                        if (resp.body_writer)
                            resp.materialize_writer(w->send_buf.data(), w->send_buf.size());
                    } else {
                        HttpRequest routed = req;
                        routed.params = params;
                        router_.dispatch(entry, routed, resp);
                        // The writer context may refer to the routed request.
                        if (resp.body_writer)
                            resp.materialize_writer(w->send_buf.data(), w->send_buf.size());
                    }
                    w->reqs_plain += 1;
                });
                conn->h2->start();
                if (conn->h2->out_size() > 0) {
                    write_or_queue(conn, conn->h2->out_data(), conn->h2->out_size());
                    conn->h2->consume_out(conn->h2->out_size());
                }
                conn->state = ConnState::Http2;
            } else {
                conn->state = ConnState::Http;
            }
        } else if (hs == TlsStatus::Error || hs == TlsStatus::Closed) {
            return true;
        } else {
            return false; // WantRead/WantWrite: needs more encrypted bytes
        }
    }
    return resume_tls(conn);
}

bool HttpServer::resume_tls(Connection* conn) noexcept {
    Worker* w = conn->worker;
    ServerTls& tls = *conn->tls;
    if (tls.retry_len) {
        // OpenSSL requires the original bytes and length on retry. The
        // remaining queued replies may be encrypted together afterwards.
        std::string backlog;
        backlog.swap(tls.pending_plain);
        const auto first = tls.retry_len;
        tls.retry_len = 0;
        if (!write_or_queue(conn, backlog.data(), first)) return true;
        if (backlog.size() > first &&
            !write_or_queue(conn, backlog.data() + first, backlog.size() - first)) return true;
        if (tls.retry_len) return false;
        if (conn->state == ConnState::TlsDrain) {
            conn->state = ConnState::Closing;
            return false;
        }
    }
    // Decrypt all available TLS records (worker-owned scratch, not stack).
    if (CHTTP_UNLIKELY(w->tls_plain.size() == 0)) {
        w->tls_plain = RawBuf<std::uint8_t>(16384);
    }
    std::uint8_t* plain = w->tls_plain.data();
    if (CHTTP_UNLIKELY(!plain)) return true;
    while (conn->state != ConnState::Closing && !conn->read_paused) {
        std::size_t dn = 0;
        TlsStatus st = conn->tls->read(plain, 16384, dn);
        if (st == TlsStatus::Ok && dn > 0) {
            process_read_data(conn, plain, dn);
            if (tls.retry_len) {
                if (conn->state == ConnState::Closing) conn->state = ConnState::TlsDrain;
                break;
            }
        } else if (st == TlsStatus::WantRead || st == TlsStatus::WantWrite) {
            return !drain_tls_tx(conn);
        } else {
            return true;
        }
    }
    return false;
}

bool HttpServer::drain_tls_tx(Connection* conn) noexcept {
    if (!conn->tls) return true;
    if (CHTTP_UNLIKELY(conn->worker->tls_enc.size() == 0)) {
        conn->worker->tls_enc = RawBuf<std::uint8_t>(16384);
    }
    std::uint8_t* enc_buf = conn->worker->tls_enc.data();
    if (CHTTP_UNLIKELY(!enc_buf)) return false;
    for (;;) {
        const std::size_t n = conn->tls->drain_encrypted(enc_buf, 16384);
        if (n == 0) break;
        if (!write_raw_or_queue(conn, enc_buf, n)) return false;
    }
    return true;
}

void HttpServer::reclaim_sent_prefix(Connection* conn) noexcept {
    // A continuously busy socket may never fully drain. Compact only when
    // the discarded prefix pays for moving the remaining bytes.
    if (conn->tx_offset >= 65536 && conn->tx_offset >= queued_tx_bytes(conn)) {
        conn->pending_tx->erase(0, conn->tx_offset);
        conn->tx_offset = 0;
    }
}

bool HttpServer::write_raw_or_queue(Connection* conn, const void* data, std::size_t len) noexcept {
    if (len == 0) return true;
    Worker* w = conn->worker;

    const std::size_t hard_cap = cfg_.max_queued_bytes;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    // Preserve strict TCP byte order: if an IORING_OP_SEND is already in flight
    // (or backpressure data is queued), append to pending_tx and drain on completion.
    if (w->uring_mode && conn->uring_send_pending) {
        if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string();
        if (CHTTP_UNLIKELY(!conn->pending_tx || len > hard_cap || queued_tx_bytes(conn) > hard_cap - len)) {
            conn->state = ConnState::Closing;
            return false;
        }
        reclaim_sent_prefix(conn);
        conn->pending_tx->append(static_cast<const char*>(data), len);
        if (queued_tx_bytes(conn) > cfg_.max_pending_tx) conn->read_paused = true;
        return true;
    }
#endif

    // If there is already queued backpressure data, append to pending_tx
    if (CHTTP_UNLIKELY(conn->pending_tx != nullptr && !conn->pending_tx->empty())) {
        if (CHTTP_UNLIKELY(len > hard_cap || queued_tx_bytes(conn) > hard_cap - len)) {
            conn->state = ConnState::Closing;
            return false;
        }
        reclaim_sent_prefix(conn);
        conn->pending_tx->append(static_cast<const char*>(data), len);
        if (queued_tx_bytes(conn) > cfg_.max_pending_tx) {
            conn->read_paused = true;
            set_read_interest(conn, false);
        }
        return true;
    }

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    // Batched io_uring send fast path: copies into a lazily-touched slab slice
    // and rides the same io_uring_enter as recv/accept/timeout (zero extra syscall!).
    if (w->uring_mode && conn->tls == nullptr && !conn->uring_deferred &&
        len <= static_cast<std::size_t>(UringState::kTxSliceSize)) {
        if (uring_submit_send(w, conn, data, len)) return true;
        // Fall through to synchronous send if tx slab or SQ is momentarily exhausted.
    }
#endif

    // Fast path: single non-blocking send with ZERO allocation!
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    const int fd = conn->sock.native_handle();
    if (CHTTP_LIKELY(fd >= 0)) {
        const ssize_t n = ::send(fd, ptr, len, MSG_NOSIGNAL);
        if (CHTTP_LIKELY(n == static_cast<ssize_t>(len))) {
            w->bytes_out_plain += len;
            return true;
        }
        std::size_t sent_total = 0;
        if (n > 0) {
            sent_total = static_cast<std::size_t>(n);
            w->bytes_out_plain += sent_total;
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            conn->state = ConnState::Closing;
            return false;
        }
        while (sent_total < len) {
            std::size_t nsent = 0;
            // After EAGAIN, queue immediately instead of repeating send.
            IoResult r = (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                ? IoResult::WouldBlock
                : conn->sock.send_some(ptr + sent_total, len - sent_total, nsent);
            if (r == IoResult::Ok) {
                sent_total += nsent;
                w->bytes_out_plain += nsent;
            } else if (r == IoResult::WouldBlock) {
                const std::size_t rem = len - sent_total;
                if (rem > hard_cap) { conn->state = ConnState::Closing; return false; }
                if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string();
                if (CHTTP_UNLIKELY(!conn->pending_tx)) {
                    conn->state = ConnState::Closing;
                    return false;
                }
                conn->pending_tx->assign(reinterpret_cast<const char*>(ptr + sent_total), rem);
                conn->tx_offset = 0;
                if (rem > cfg_.max_pending_tx) conn->read_paused = true;
                conn_want_write(conn);
                return true;
            } else {
                conn->state = ConnState::Closing;
                return false;
            }
        }
        return true;
    }
    conn->state = ConnState::Closing;
    return false;
}

// Borrow the response only for the synchronous call. A short write must
// own its unsent suffix before the handler scratch can be reused.
bool HttpServer::send_large(Connection* conn, std::string_view header, std::string_view body) noexcept {
    if (conn->pending_tx) {
        // Append directly behind older replies without staging a second
        // copy in tx_scratch. Check the whole reply before appending.
        const auto cap = cfg_.max_queued_bytes;
        const auto queued = queued_tx_bytes(conn);
        if (header.size() > cap || body.size() > cap - header.size()) {
            conn->state = ConnState::Closing;
            return false;
        }
        const auto len = header.size() + body.size();
        if (len > cap || queued > cap - len) {
            conn->state = ConnState::Closing;
            return false;
        }
        auto& queue = *conn->pending_tx;
        reclaim_sent_prefix(conn);
        queue.append(header);
        queue.append(body);
        if (!conn->read_paused && queued + len > cfg_.max_pending_tx) {
            conn->read_paused = true;
            set_read_interest(conn, false);
        }
        return true;
    }
    iovec parts[] = {{const_cast<char*>(header.data()), header.size()},
                     {const_cast<char*>(body.data()), body.size()}};
    msghdr msg{};
    msg.msg_iov = parts;
    msg.msg_iovlen = 2;
    ssize_t n;
    do {
        n = ::sendmsg(conn->sock.native_handle(), &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            conn->state = ConnState::Closing;
            return false;
        }
        n = 0;
    }
    const auto sent = static_cast<std::size_t>(n);
    conn->worker->bytes_out_plain += sent;
    const auto remaining = header.size() + body.size() - sent;
    if (!remaining) return true;
    if (remaining > cfg_.max_queued_bytes) { conn->state = ConnState::Closing; return false; }
    conn->pending_tx = new (std::nothrow) std::string();
    if (!conn->pending_tx) {
        conn->state = ConnState::Closing;
        return false;
    }
    auto& queue = *conn->pending_tx;
    queue.reserve(remaining);
    if (sent < header.size()) queue.append(header.substr(sent));
    else body.remove_prefix(sent - header.size());
    queue.append(body);
    conn->tx_offset = 0;
    if (remaining > cfg_.max_pending_tx) conn->read_paused = true;
    conn_want_write(conn);
    return true;
}

bool HttpServer::write_or_queue(Connection* conn, const void* data, std::size_t len) noexcept {
    if (len == 0) return true;
    if (CHTTP_UNLIKELY(conn->tls != nullptr)) {
        auto& tls = *conn->tls;
        auto defer = [&](const void* bytes, std::size_t size) noexcept {
            const auto limit = cfg_.max_queued_bytes;
            if (size > limit || tls.pending_plain.size() > limit - size) {
                tls.retry_len = 0;
                tls.pending_plain.clear();
                conn->state = ConnState::Closing;
                return false;
            }
            if (!tls.retry_len) tls.retry_len = size;
            tls.pending_plain.append(static_cast<const char*>(bytes), size);
            return true;
        };
        if (tls.retry_len) return defer(data, len);
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        std::size_t off = 0;
        while (off < len) {
            std::size_t nw = 0;
            TlsStatus st = conn->tls->write(ptr + off, len - off, nw);
            if (!drain_tls_tx(conn)) {
                conn->state = ConnState::Closing;
                return false;
            }
            if (st == TlsStatus::Ok) {
                off += nw;
            } else if (st == TlsStatus::WantWrite || st == TlsStatus::WantRead) {
                if (st == TlsStatus::WantRead) return defer(ptr + off, len - off);
                continue;
            } else {
                conn->state = ConnState::Closing;
                return false;
            }
        }
        return true;
    }
    return write_raw_or_queue(conn, data, len);
}

void HttpServer::flush_pending(Connection* conn) noexcept {
    if (!conn->pending_tx || conn->pending_tx->empty()) return;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (conn->worker->uring_mode && conn->uring_send_pending) return;
#endif
    Worker* w = conn->worker;
    const auto* base = reinterpret_cast<const std::uint8_t*>(conn->pending_tx->data());
    const std::size_t total = conn->pending_tx->size();

    while (conn->tx_offset < total) {
        std::size_t nsent = 0;
        IoResult r = conn->sock.send_some(base + conn->tx_offset, total - conn->tx_offset, nsent);
        if (r == IoResult::Ok) {
            conn->tx_offset += nsent;
            w->bytes_out_plain += nsent;
        } else if (r == IoResult::WouldBlock) {
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
            if (w->uring_mode) conn_want_write(conn); // re-arm POLLOUT (epoll ET re-arms via modify in write path)
#endif
            maybe_resume_read(conn);
            return;
        } else {
            // A fatal send failure cannot be drained by another writable event.
            conn->pending_tx->clear();
            conn->tx_offset = 0;
            conn->state = ConnState::Closing;
            return;
        }
    }
    // Reclaim heap memory immediately once drained to keep idle RAM tiny!
    delete conn->pending_tx;
    conn->pending_tx = nullptr;
    conn->tx_offset = 0;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (w->uring_mode) {
        // The CQE owner checks for close after this returns. Releasing the
        // slot here would leave it inspecting an already destroyed connection.
        if (conn->state != ConnState::Closing) maybe_resume_read(conn);
        return;
    }
#endif
    if (conn->read_paused) maybe_resume_read(conn);
    else if (conn->state != ConnState::Closing) w->loop.modify_handle(conn->loop_handle, kClientRead);
}

void HttpServer::handle_client_io(Connection* conn, std::uint32_t events) noexcept {
    if (events & (kEvError | kEvHup)) {
        close_conn(conn);
        return;
    }

    Worker* w = conn->worker;

    if ((events & kClientRead) && !conn->read_paused && conn->state != ConnState::Closing) {
        std::size_t bytes_this_turn = 0;
        // A short TCP read drains the available bytes. A FIN arriving later
        // generates its own edge. If FIN was already reported, drain to EOF.
        for (;;) {
            std::size_t nread = 0;
            IoResult r = conn->sock.recv_some(w->recv_buf.data(), w->recv_buf.size(), nread);
            if (r == IoResult::Ok) {
                w->bytes_in_plain += nread;

                conn->last_active_ms = w->now_ms;

                if (CHTTP_UNLIKELY(conn->tls != nullptr)) {
                    if (feed_tls(conn, w->recv_buf.data(), nread)) conn->state = ConnState::Closing;
                } else {
                    process_read_data(conn, w->recv_buf.data(), nread);
                }
                if (conn->state == ConnState::Closing || conn->read_paused) break;
                if (nread < w->recv_buf.size() && !(events & kEvReadClosed)) break;
                // A constantly readable socket must yield to other connections
                // and timers. Keep draining if the readiness recheck fails.
                bytes_this_turn += nread;
                if (bytes_this_turn >= 64 * 1024 && w->loop.rearm_handle(conn->loop_handle)) break;
            } else if (r == IoResult::WouldBlock) {
                break;
            } else {
                conn->state = ConnState::Closing;
                break;
            }
        }
        if (conn->state == ConnState::Closing && queued_tx_bytes(conn) != 0) {
            set_read_interest(conn, false);
        }
    }

    if (events & kEvWrite) {
        flush_pending(conn);
    }

    if (conn->state == ConnState::Closing && (!conn->pending_tx || conn->pending_tx->empty())) {
        close_conn(conn);
    }
}

// Preserve validated fixed-length headers before partial_rx can move.
// All views produced by parse_request_progress refer to this request.
static void remember_headers(Http1Parser::IncrementalState& state, const HttpRequest& req,
                             const char* start, std::size_t header_size) noexcept {
    auto offset = [start](std::string_view field) {
        return field.empty() ? 0u : static_cast<std::uint32_t>(field.data() - start);
    };
    state.line_done = state.headers_done = true;
    state.stage = 2;
    state.pos = header_size;
    state.header_end = static_cast<std::uint32_t>(header_size);
    state.method = req.method;
    state.minor_version = req.minor_version;
    state.keep_alive = req.keep_alive;
    state.is_websocket = req.is_websocket;
    state.content_length = req.content_length;
    state.has_cl = true;
    state.target_off = offset(req.target);
    state.target_len = static_cast<std::uint32_t>(req.target.size());
    state.path_off = offset(req.path);
    state.path_len = static_cast<std::uint32_t>(req.path.size());
    state.query_off = offset(req.query);
    state.query_len = static_cast<std::uint32_t>(req.query.size());
    for (const auto& h : req.headers) {
        // Both containers have the same kMaxHeaders bound.
        (void)state.headers.push({offset(h.name), static_cast<std::uint32_t>(h.name.size()),
                                  offset(h.value), static_cast<std::uint32_t>(h.value.size())});
    }
}

CHTTP_NOINLINE void HttpServer::retry_body(Worker* w, std::size_t body_cap, std::size_t blen) noexcept {
    auto& resp = w->resp_scratch;
    // Reuse uninitialized worker storage. send_large owns
    // any unsent bytes before this storage is reused.
    auto& scratch = w->writer_scratch;
    if (body_cap < Worker::kScratchLimit && blen <= Worker::kScratchLimit) {
        if (!scratch.data()) scratch = RawBuf<char>(Worker::kScratchLimit);
        if (scratch.data()) resp.materialize_writer(scratch.data(), scratch.size());
    }
    if (resp.body_writer) resp.retry_writer(body_cap, blen);
}

CHTTP_NOINLINE void HttpServer::save_incomplete(Connection* conn, std::string_view view,
                                                std::size_t offset, std::size_t consumed) noexcept {
    auto* w = conn->worker;
    const auto& req = w->req_scratch;
    const auto max_body = cfg_.max_body_size;
    const bool headers_complete = consumed != 0;
    if (headers_complete) {
        if (CHTTP_UNLIKELY(consumed > cfg_.max_header_size)) {
            char err_buf[256];
            Http1Builder b(err_buf, sizeof(err_buf));
            auto resp_sv = b.build_response(431, "text/plain", "Request Header Fields Too Large", false);
            write_or_queue(conn, resp_sv.data(), resp_sv.size());
            conn->state = ConnState::Closing;
            return;
        }
    }

    // Reject oversized bodies before sending 100 Continue.
    if (CHTTP_UNLIKELY(req.content_length > max_body)) {
        char err_buf[256];
        Http1Builder b(err_buf, sizeof(err_buf));
        auto resp_sv = b.build_response(413, "text/plain", "Payload Too Large", false);
        write_or_queue(conn, resp_sv.data(), resp_sv.size());
        conn->state = ConnState::Closing;
        return;
    }

    // RFC 9110 §10.1.1: answer Expect: 100-continue as soon as the
    // header has been parsed so the client can send the body now.
    if (headers_complete && !conn->expect_continue_sent) {
        const std::string_view exp = req.get_header("Expect");
        if (!exp.empty() && simd::eq_icase(exp, "100-continue")) {
            static constexpr char k100[] = "HTTP/1.1 100 Continue\r\n\r\n";
            write_or_queue(conn, k100, sizeof(k100) - 1);
            conn->expect_continue_sent = true;
        }
    }
    // Enforce max_header_size when headers aren't terminated yet (slowloris guard).
    const std::size_t cap = headers_complete
        ? (max_body > (std::numeric_limits<std::size_t>::max)() - cfg_.max_header_size
               ? (std::numeric_limits<std::size_t>::max)()
               : max_body + cfg_.max_header_size)
        : cfg_.max_header_size;
    if (CHTTP_UNLIKELY(view.size() > cap)) {
        char err_buf[256];
        Http1Builder b(err_buf, sizeof(err_buf));
        const int code = headers_complete ? 413 : 431;
        auto resp_sv = b.build_response(code, "text/plain",
                                        code == 431 ? "Request Header Fields Too Large" : "Payload Too Large",
                                        false);
        write_or_queue(conn, resp_sv.data(), resp_sv.size());
        conn->state = ConnState::Closing;
        return;
    }
    // Wait for the next input before parsing fragmented headers.
    // For a split body, the validated offsets survive buffer growth.
    if (!conn->inc && !req.chunked && consumed <= UINT32_MAX) {
        conn->inc = w->acquire_inc_state();
        if (conn->inc) {
            conn->inc->reset();
            if (headers_complete) remember_headers(*conn->inc, req, view.data(), consumed);
        }
    }
    if (!conn->partial_rx) {
        if (over_budget(w->partial_bytes, view.size(), cfg_.max_total_partial_bytes)) {
            conn->state = ConnState::Closing;
            return;
        }
        conn->partial_rx = w->acquire_partial_buf();
        if (!conn->partial_rx) {
            conn->state = ConnState::Closing;
            return;
        }
        conn->partial_rx->assign(view.data(), view.size());
        w->partial_bytes += conn->partial_rx->size();
        conn->request_start_ms = w->now_ms ? w->now_ms : steady_now_ms();
    } else if (offset > 0) {
        const std::size_t before = conn->partial_rx->size();
        conn->partial_rx->erase(0, offset);
        w->partial_bytes -= (before - conn->partial_rx->size());
    }
    arm_request_timer(conn, headers_complete);
    if (!conn->inc && headers_complete && req.content_length <= SIZE_MAX - consumed)
        conn->total_len_cached = consumed + req.content_length;
}

void HttpServer::process_http(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    Worker* w = conn->worker;
    std::size_t offset = 0;

    // Fast response batching (corking) into worker's shared send_buf!
    std::size_t cork_pos = 0;
    const std::size_t cork_cap = w->send_buf.size();
    HttpRequest& req = w->req_scratch;
    Response& resp = w->resp_scratch;
    const bool has_mw = router_.has_middleware();
    const bool send_date = cfg_.send_date_header;
    const std::size_t max_body = cfg_.max_body_size;
    const std::size_t max_pending_tx = cfg_.max_pending_tx;
    const std::int64_t date_sec = send_date ? w->date_sec_cached : 0;
    const char* buf_end = reinterpret_cast<const char*>(data) + len;
    struct ReqFlusher {
        std::uint64_t& dst;
        std::uint64_t  n = 0;
        ~ReqFlusher() noexcept { if (n) dst += n; }
    } batch_reqs{w->reqs_plain};

    auto flush_cork = [&]() noexcept {
        if (cork_pos == 0) return;
        write_or_queue(conn, w->send_buf.data(), cork_pos);
        cork_pos = 0;
    };

    // A fresh recv can reuse the scratch offsets only at exactly the same
    // address, after comparing the entire previously validated request.
    // A fragmented request, TLS or a different buffer invalidates this key.
    if (data != w->recv_buf.data() || conn->inc || conn->partial_rx) w->get_size = 0;
    std::string_view previous_get(w->get_key, w->get_size);
    const RouteEntry* previous_entry = w->get_entry;
    // One extra exact match for alternating routes in this read only.
    // No request views from this slot survive a buffer change.
    std::string_view alternate_get, alternate_path;
    Header alternate_host{};
    const RouteEntry* alternate_entry = nullptr;
    while (offset < len && conn->state == ConnState::Http) {
        std::string_view view(reinterpret_cast<const char*>(data + offset), len - offset);

        std::size_t consumed = 0;
        ParseResult pr = ParseResult::Incomplete;
        bool parsed_inc = false;

        bool repeated = !previous_get.empty() && view.starts_with(previous_get);
        if (!repeated && offset && !previous_get.empty() && previous_entry &&
            !has_mw && req.minor_version == 1 && req.params.empty() &&
            req.headers.size() == 1 && req.target == req.path && req.query.empty() &&
            simd::eq_icase(req.headers[0].name, "host")) {
            // Both views describe complete, bodyless HTTP/1.1 GETs with only
            // Host. Restore every field that may differ, then run the handler.
            if (alternate_entry && view.starts_with(alternate_get)) {
                std::swap(previous_get, alternate_get);
                std::swap(previous_entry, alternate_entry);
                std::swap(req.path, alternate_path);
                req.target = req.path;
                std::swap(req.headers[0], alternate_host);
                w->get_size = 0;
                repeated = true;
            } else {
                alternate_get = previous_get;
                alternate_path = req.path;
                alternate_host = req.headers[0];
                alternate_entry = previous_entry;
            }
        }
        bool dispatched = false;
        if (CHTTP_LIKELY(repeated)) {
            consumed = previous_get.size();
            pr = ParseResult::Complete;

            // Only reuse the validated request and header layout. Each GET
            // still executes the handler and produces its own response.
            if (!has_mw && previous_entry && previous_entry->raw &&
                !conn->partial_rx && !conn->pending_tx && !conn->request_timer &&
                !conn->expect_continue_sent && !conn->tls &&
                cork_pos + 320 <= std::min(cork_cap, max_pending_tx)) {
                // Nothing is sent until the batch ends. Check transport state
                // once, but validate each request and each generated response.
                const auto handler = previous_entry->raw;
                const auto limit = std::min(cork_cap, max_pending_tx);
                do {
                    std::size_t written = 0;
                    resp.reset();
                    handler(req, resp);
                    dispatched = true;
                    const int kind = template_kind(resp.content_type);
                    if (kind >= 0 && resp.status_code == 200 && resp.extra_headers.empty() &&
                        !resp.content_length_override && resp.body_owned.capacity() <= Worker::kScratchLimit) {
                        auto& tmpl = w->templates[kind][true];
                        if (tmpl.prefix_len && tmpl.date_sec == date_sec && tmpl.suffix_len == 4 &&
                            tmpl.server_hdr == cfg_.send_server_header) {
                            char* dst = w->send_buf.data() + cork_pos;
                            if (!resp.body_writer) {
                                const auto payload = resp.body();
                                if (payload.size() == tmpl.full_body_len && payload.size() <= 64) {
                                    if (!cork_pos && consumed == view.size() &&
                                        tmpl.full_len + payload.size() <= sizeof(tmpl.full_hdr)) {
                                        copy_small(tmpl.full_hdr + tmpl.full_len, payload.data(), payload.size());
                                        write_raw_or_queue(conn, tmpl.full_hdr, tmpl.full_len + payload.size());
                                        ++batch_reqs.n;
                                        return;
                                    }
                                    copy_prefix_fast(dst, tmpl.full_hdr, tmpl.full_len);
                                    copy_small(dst + tmpl.full_len, payload.data(), payload.size());
                                    written = tmpl.full_len + payload.size();
                                }
                            } else {
                                // Reuse the complete wire header, never the payload.
                                // Copy it before serialization: the SIMD copy can
                                // extend a few bytes past the end of the header.
                                const bool cached = tmpl.full_body_len != static_cast<std::size_t>(-1);
                                const auto header = cached ? tmpl.full_len
                                                           : tmpl.prefix_len + tmpl.writer_digits + 4;
                                if (cached) copy_prefix_fast(dst, tmpl.full_hdr, header);
                                else copy_prefix_fast(dst, tmpl.prefix, tmpl.prefix_len);
                                const auto available = limit - cork_pos - header - 20;
                                std::size_t n = 0;
                                resp.body_writer(resp.body_writer_ctx, dst + header, available, n);
                                if (CHTTP_LIKELY(n <= available && n == tmpl.full_body_len)) {
                                    written = header + n;
                                } else if (n <= available) {
                                    char* length = dst + tmpl.prefix_len;
                                    char number[24];
                                    const auto end = std::to_chars(number, number + sizeof(number), n).ptr;
                                    const auto digits = static_cast<std::size_t>(end - number);
                                    const auto actual = tmpl.prefix_len + digits + 4;
                                    if (actual != header) std::memmove(dst + actual, dst + header, n);
                                    copy_bytes(length, number, digits);
                                    std::memcpy(length + digits, "\r\n\r\n", 4);
                                    tmpl.writer_digits = static_cast<std::uint8_t>(digits);
                                    if (actual <= sizeof(tmpl.full_hdr)) {
                                        std::memcpy(tmpl.full_hdr, dst, actual);
                                        tmpl.full_len = actual;
                                        tmpl.full_body_len = n;
                                    }
                                    written = actual + n;
                                }
                            }
                        }
                    }
                    if (!written) break; // generic path owns this response
                    cork_pos += written;
                    offset += consumed;
                    ++batch_reqs.n;
                    if (offset == len) {
                        write_raw_or_queue(conn, w->send_buf.data(), cork_pos);
                        return;
                    }
                    dispatched = false;
                    view.remove_prefix(consumed);
                } while (limit - cork_pos >= 320 && view.starts_with(previous_get));
                if (!dispatched) continue;
            }
        } else if (CHTTP_UNLIKELY(conn->inc != nullptr)) {
            w->get_size = 0;
            // Resumable incremental parse of a split request: header lines
            // already consumed are never rescanned (offsets in `inc`).
            Http1Parser::IncrementalState* st = conn->inc;
            pr = Http1Parser::parse_request_incremental(view, req, consumed, *st);
            // Incremental parsing already reconstructs chunked header views.
            // Keep the offsets until the final chunk, even if partial_rx moves.
            if (pr == ParseResult::Incomplete) {
                if (st->headers_done && st->header_end > cfg_.max_header_size) {
                    char err_buf[256];
                    Http1Builder b(err_buf, sizeof(err_buf));
                    auto resp_sv = b.build_response(431, "text/plain", "Request Header Fields Too Large", false);
                    flush_cork();
                    write_or_queue(conn, resp_sv.data(), resp_sv.size());
                    reset_http_inc(conn);
                    conn->state = ConnState::Closing;
                    return;
                }
                if (st->headers_done && st->content_length > max_body) {
                    char err_buf[256];
                    Http1Builder b(err_buf, sizeof(err_buf));
                    auto resp_sv = b.build_response(413, "text/plain", "Payload Too Large", false);
                    flush_cork();
                    write_or_queue(conn, resp_sv.data(), resp_sv.size());
                    reset_http_inc(conn);
                    conn->state = ConnState::Closing;
                    return;
                }
                if (st->headers_done && st->expect_100 && !conn->expect_continue_sent) {
                    flush_cork();
                    static constexpr char k100[] = "HTTP/1.1 100 Continue\r\n\r\n";
                    write_or_queue(conn, k100, sizeof(k100) - 1);
                    conn->expect_continue_sent = true;
                }
                const std::size_t cap = st->headers_done
                    ? (max_body > (std::numeric_limits<std::size_t>::max)() - cfg_.max_header_size
                           ? (std::numeric_limits<std::size_t>::max)()
                           : max_body + cfg_.max_header_size)
                    : cfg_.max_header_size;
                if (CHTTP_UNLIKELY(view.size() > cap)) {
                    char err_buf[256];
                    Http1Builder b(err_buf, sizeof(err_buf));
                    const int code = st->headers_done ? 413 : 431;
                    auto resp_sv = b.build_response(code, "text/plain",
                                                    code == 431 ? "Request Header Fields Too Large" : "Payload Too Large",
                                                    false);
                    flush_cork();
                    write_or_queue(conn, resp_sv.data(), resp_sv.size());
                    reset_http_inc(conn);
                    conn->state = ConnState::Closing;
                    return;
                }
                arm_request_timer(conn, st->headers_done);
                flush_cork();
                return;
            } else if (pr == ParseResult::Complete) {
                parsed_inc = true;
            } else {
                req.content_length = 0; // Error path: don't let a stale CL win the 413 check below
            }
        } else {
            w->get_size = 0;
            // Incremental-parse shortcut: headers already parsed on a previous
            // chunk and the exact total length is known — while the body is still
            // arriving, skip the full reparse (was O(n^2) on slow-drip bodies).
            if (CHTTP_UNLIKELY(conn->total_len_cached > 0)) {
                if (view.size() < conn->total_len_cached) {
                    flush_cork();
                    return;
                }
                conn->chunks = {};
                conn->total_len_cached = 0;
            }
            pr = Http1Parser::parse_request_progress(view, req, consumed);
        }

        if (CHTTP_UNLIKELY(pr == ParseResult::Incomplete)) {
            flush_cork();
            if (conn->state == ConnState::Http) save_incomplete(conn, view, offset, consumed);
            return;
        }

        // Enforce the configured header limit even when the entire request,
        // including its headers, arrived in a single read and parsed Complete.
        const std::size_t header_bytes = req.chunked
            ? consumed
            : (consumed >= req.body.size() ? consumed - req.body.size() : 0);
        if (CHTTP_UNLIKELY(!repeated && header_bytes > cfg_.max_header_size)) {
            char err_buf[256];
            Http1Builder b(err_buf, sizeof(err_buf));
            auto resp_sv = b.build_response(431, "text/plain", "Request Header Fields Too Large", false);
            flush_cork();
            write_or_queue(conn, resp_sv.data(), resp_sv.size());
            conn->state = ConnState::Closing;
            break;
        }

        if (CHTTP_UNLIKELY(!repeated && req.content_length > max_body)) {
            char err_buf[256];
            Http1Builder b(err_buf, sizeof(err_buf));
            auto resp_sv = b.build_response(413, "text/plain", "Payload Too Large", false);
            flush_cork();
            write_or_queue(conn, resp_sv.data(), resp_sv.size());
            conn->state = ConnState::Closing;
            break;
        }

        if (pr == ParseResult::Error) {
            char err_buf[256];
            Http1Builder b(err_buf, sizeof(err_buf));
            auto resp_sv = b.build_response(400, "text/plain", "Bad Request", false);
            flush_cork();
            write_or_queue(conn, resp_sv.data(), resp_sv.size());
            conn->state = ConnState::Closing;
            break;
        }

        // WebSocket Upgrade (RFC 6455)
        if (CHTTP_UNLIKELY(!repeated && req.is_websocket && !ws_path_.empty() && req.path == ws_path_)) {
            const std::string_view key  = req.get_header("Sec-WebSocket-Key");
            const std::string_view ver  = req.get_header("Sec-WebSocket-Version");
            const std::string_view conn_hdr = req.get_header("Connection");
            const bool valid_ws = req.method == HttpMethod::GET &&
                                  req.minor_version == 1 && ver == "13" &&
                                  key.size() == 24 && key.ends_with("==") &&
                                  key.substr(0, 22).find_first_not_of(
                                      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/") == std::string_view::npos &&
                                  std::string_view("AQgw").find(key[21]) != std::string_view::npos &&
                                  header_has_token_icase(conn_hdr, "upgrade");
            if (valid_ws && ws_guard_ && !ws_guard_(req)) {
                flush_cork();
                static constexpr char denied[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                write_or_queue(conn, denied, sizeof(denied)-1);
                conn->state = ConnState::Closing;
                return;
            }
            if (valid_ws) {
                cancel_request_timer(conn);
                flush_cork();
                char hs_buf[512];
                std::size_t n = ws::build_handshake_response(key, hs_buf, sizeof(hs_buf));
                if (n > 0) {
                    write_or_queue(conn, hs_buf, n);
                    conn->state = ConnState::WebSocket;
                    if (cfg_.ws_ping_interval_ms > 0) {
                        conn->ws_ping_timer = w->loop.timers().schedule(
                            cfg_.ws_ping_interval_ms, &HttpServer::on_ws_ping_timeout, conn,
                            w->now_ms ? w->now_ms : steady_now_ms());
                    }
                    offset += consumed;
                    // Process any pipelined WS frames right away (erase HTTP prefix first so partial_rx stays aligned!)
                    if (offset < len) {
                        if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
                            const std::size_t before = conn->partial_rx->size();
                            conn->partial_rx->erase(0, offset);
                            w->partial_bytes -= (before - conn->partial_rx->size());
                            process_ws(conn, reinterpret_cast<std::uint8_t*>(conn->partial_rx->data()),
                                       conn->partial_rx->size());
                        } else {
                            process_ws(conn, data + offset, len - offset);
                        }
                        // HTTP incremental state ends at upgrade (buffer may
                        // now be owned by the WS partial path: don't release it).
                        if (conn->inc) {
                            w->release_inc_state(conn->inc);
                            conn->inc = nullptr;
                            conn->request_start_ms = 0;
                        }
                        return;
                    }
                    break;
                }
            }
        }

        if (CHTTP_UNLIKELY(!repeated && req.chunked)) {
            // Only the body prefix moves. Request headers and the next
            // pipelined request remain at their original wire offsets.
            char* dec_buf = reinterpret_cast<char*>(data + offset + consumed);
            const auto cr = Http1Parser::decode_chunked_inplace(
                dec_buf, req.body.size(), max_body, conn->chunks);
            if (cr == ParseResult::Incomplete) {
                if (CHTTP_UNLIKELY(view.size() > wire_limit(cfg_))) {
                    char err_buf[256];
                    Http1Builder b(err_buf, sizeof(err_buf));
                    auto resp_sv = b.build_response(413, "text/plain", "Payload Too Large", false);
                    flush_cork();
                    write_or_queue(conn, resp_sv.data(), resp_sv.size());
                    conn->state = ConnState::Closing;
                    return;
                }
                if (!conn->expect_continue_sent && req.body.empty() &&
                    simd::eq_icase(req.get_header("Expect"), "100-continue")) {
                    flush_cork();
                    static constexpr char interim[] = "HTTP/1.1 100 Continue\r\n\r\n";
                    if (!write_or_queue(conn, interim, sizeof(interim) - 1)) return;
                    conn->expect_continue_sent = true;
                }
                if (!conn->partial_rx) {
                    if (over_budget(w->partial_bytes, view.size(), cfg_.max_total_partial_bytes)) {
                        flush_cork();
                        conn->state = ConnState::Closing;
                        return;
                    }
                    conn->partial_rx = w->acquire_partial_buf();
                    if (!conn->partial_rx) {
                        flush_cork();
                        conn->state = ConnState::Closing;
                        return;
                    }
                    conn->partial_rx->assign(view.data(), view.size());
                    w->partial_bytes += conn->partial_rx->size();
                    conn->request_start_ms = w->now_ms ? w->now_ms : steady_now_ms();
                } else if (offset > 0) {
                    const std::size_t before = conn->partial_rx->size();
                    conn->partial_rx->erase(0, offset);
                    w->partial_bytes -= (before - conn->partial_rx->size());
                }
                arm_request_timer(conn, true);
                if (!conn->inc) {
                    conn->inc = w->acquire_inc_state();
                    if (conn->inc) {
                        conn->inc->reset();
                        std::size_t header_len = 0;
                        if (Http1Parser::parse_request_incremental(*conn->partial_rx, req,
                                header_len, *conn->inc) != ParseResult::Complete) {
                            w->release_inc_state(conn->inc);
                            conn->inc = nullptr;
                        }
                    }
                }
                flush_cork();
                return;
            }
            if (cr == ParseResult::Error) {
                char err_buf[256];
                Http1Builder b(err_buf, sizeof(err_buf));
                auto resp_sv = b.build_response(400, "text/plain", "Bad Request", false);
                flush_cork();
                write_or_queue(conn, resp_sv.data(), resp_sv.size());
                conn->state = ConnState::Closing;
                break;
            }
            req.body = {dec_buf, conn->chunks.decoded};
            req.content_length = conn->chunks.decoded;
            consumed += conn->chunks.wire;
            conn->chunks = {};
        }

        if (CHTTP_UNLIKELY(conn->request_timer != nullptr)) cancel_request_timer(conn);

        // Route & invoke handler. Static routes (<=16 B paths) check the L0
        // last-route entry first (skips hashing on repeated/pipelined traffic),
        // then the per-worker word-key cache.
        if (!dispatched) resp.reset();
        const RouteEntry* entry = nullptr;
        if (CHTTP_LIKELY(repeated)) {
            entry = previous_entry;
        } else if (CHTTP_LIKELY(req.path.size() <= 16 && buf_end - req.path.data() >= 16 &&
                         std::endian::native == std::endian::little)) {
            const std::size_t plen = req.path.size();
            std::uint64_t lo = 0, hi = 0;
            std::memcpy(&lo, req.path.data(), 8);
            if (plen < 8) {
                lo &= (plen == 0) ? 0ULL : ((1ULL << (plen * 8)) - 1ULL);
            } else if (plen > 8) {
                std::memcpy(&hi, req.path.data() + 8, 8);
                if (plen < 16) hi &= ((1ULL << ((plen - 8) * 8)) - 1ULL);
            }
            if (CHTTP_LIKELY(w->last_route.valid && w->last_route.method == req.method &&
                             w->last_route.len == plen && w->last_route.lo == lo &&
                             w->last_route.hi == hi)) {
                entry = w->last_route.entry;
            } else {
                // Mix low bytes too: short paths previously all indexed slot zero.
                const auto key = lo ^ std::rotl(hi, 29) ^ (plen * 0x100000001b3ULL)
                               ^ static_cast<std::uint64_t>(req.method);
                auto& slot = w->route_cache[(key * 0x9e3779b97f4a7c15ULL) >> (64 - Worker::kRouteBits)];
                if (CHTTP_LIKELY(slot.valid && slot.method == req.method && slot.len == plen &&
                                 slot.lo == lo && slot.hi == hi)) {
                    entry = slot.entry;
                    w->last_route = slot;
                } else {
                    entry = router_.match_entry(req.method, req.path, req.params);
                    if (entry != nullptr && req.params.empty()) {
                        slot.lo = lo; slot.hi = hi; slot.len = static_cast<std::uint8_t>(plen);
                        slot.entry = entry; slot.method = req.method; slot.valid = true;
                        w->last_route = slot;
                    }
                }
            }
        } else {
            entry = router_.match_entry(req.method, req.path, req.params);
        }

        if (!repeated) {
            previous_get = {};
            if (!parsed_inc && req.method == HttpMethod::GET && req.keep_alive &&
                !req.is_websocket && !req.chunked && req.body.empty()) {
                // Keep cookies, credentials and query data out of the worker key.
                if (offset == 0 && data == w->recv_buf.data() && consumed <= sizeof(w->get_key) &&
                    req.minor_version == 1 && entry && req.params.empty() &&
                    req.headers.size() == 1 && req.query.empty()) {
                    // All views point into recv_buf at the same offsets on a hit.
                    std::memcpy(w->get_key, data, consumed);
                    w->get_size = consumed;
                    w->get_entry = entry;
                }
                if (consumed < view.size()) {
                    previous_get = view.substr(0, consumed);
                    previous_entry = entry;
                }
            }
        }

        // Inline fast path: no middleware + stateless raw handler pointer.
        if (!dispatched) {
            if (CHTTP_LIKELY(!has_mw && entry != nullptr && entry->raw != nullptr)) {
                entry->raw(req, resp);
            } else {
                router_.dispatch(entry, req, resp);
            }
        }

        const bool add_server = cfg_.send_server_header && resp.extra_headers.empty();
        const int kind = template_kind(resp.content_type);
        const bool single_extra = req.keep_alive && resp.extra_headers.size() == 1 &&
            resp.extra_headers[0].name.size() <= 24 &&
            resp.extra_headers[0].value.size() <= 24 - resp.extra_headers[0].name.size();
        const bool cached_extra = single_extra && kind >= 0 &&
            w->templates[kind][true].matches_extra(resp.extra_headers[0]);

        // A changed field must pass validation before it can enter the template.
        bool valid_fields = kind >= 0 ||
            Http1Parser::valid_response_field({"Content-Type", resp.content_type});
        if (!resp.extra_headers.empty() && !cached_extra) {
            for (const auto& field : resp.extra_headers) {
                if (!Http1Parser::valid_response_field(field)) {
                    valid_fields = false;
                    break;
                }
            }
        }
        if (CHTTP_UNLIKELY(!valid_fields)) {
            resp.reset();
            resp.text("Internal Server Error", 500);
            req.keep_alive = false;
            w->get_size = 0;
        }

        // HEAD: Content-Length announces the would-be body size, no body sent.
        const bool head_request = req.method == HttpMethod::HEAD;
        std::string_view full_body;
        std::string_view body;
        if (resp.body_writer == nullptr) {
            full_body = resp.body();
            body = head_request ? std::string_view{} : full_body;
        }
        bool built_fast = false;

        // Header prefix/suffix are strictly synced to DateCache::current_sec().
        if (CHTTP_LIKELY(resp.status_code == 200 && (resp.extra_headers.empty() || single_extra) &&
                         !head_request && !resp.content_length_override.has_value())) {
            if (CHTTP_LIKELY(kind >= 0)) {
                auto& tmpl = w->templates[kind][req.keep_alive];
                if (CHTTP_UNLIKELY(date_sec != tmpl.date_sec || !tmpl.prefix_len ||
                                   tmpl.server_hdr != add_server)) {
                    Http1Builder tb(tmpl.prefix, sizeof(tmpl.prefix));
                    tb.write_raw("HTTP/1.1 200 OK\r\n", 17);
                    if (send_date) tb.write_raw(DateCache::header_line());
                    if (add_server) tb.write_raw("Server: Chttp\r\n", 15);
                    tb.write_raw("Content-Type: ", 14);
                    tb.write_raw(resp.content_type);
                    tb.write_raw("\r\nContent-Length: ", 18);
                    tmpl.prefix_len = tb.size();
                    if (!req.keep_alive) {
                        tmpl.suffix_len = 23;
                        std::memcpy(tmpl.suffix, "\r\nConnection: close\r\n\r\n", 23);
                    }
                    tmpl.date_sec      = date_sec;
                    tmpl.server_hdr    = add_server;
                    tmpl.full_body_len = static_cast<std::size_t>(-1);
                }
                if (single_extra) {
                    if (!cached_extra) {
                        const Header& h = resp.extra_headers[0];
                        Http1Builder suffix(tmpl.suffix, sizeof(tmpl.suffix));
                        suffix.write_raw("\r\n", 2);
                        suffix.write_header(h.name, h.value);
                        suffix.write_raw("\r\n", 2);
                        tmpl.suffix_len = suffix.size();
                        tmpl.extra_name_len = static_cast<std::uint8_t>(h.name.size());
                        tmpl.full_body_len = static_cast<std::size_t>(-1);
                    }
                } else if (req.keep_alive && tmpl.suffix_len != 4) {
                    std::memcpy(tmpl.suffix, "\r\n\r\n", 4);
                    tmpl.suffix_len = 4;
                    tmpl.extra_name_len = 0;
                    tmpl.full_body_len = static_cast<std::size_t>(-1);
                }
                if (resp.body_writer != nullptr) {
                    // Direct-to-cork writer with cached digit-width prediction:
                    // steady-state JSON responses hit zero memmove (digits drop
                    // straight into the exact reserved slot).
                    const std::size_t est_digits = tmpl.writer_digits;
                    const std::size_t hdr_reserve = tmpl.prefix_len + est_digits + tmpl.suffix_len;
                    if (cork_pos + hdr_reserve + 128 > cork_cap) flush_cork();
                    if (cork_pos + hdr_reserve + 128 <= cork_cap) {
                        char* base = w->send_buf.data() + cork_pos;
                        copy_prefix_fast(base, tmpl.prefix, tmpl.prefix_len);
                        char* len_dst = base + tmpl.prefix_len;
                        char* suf_dst = len_dst + est_digits;
                        if (CHTTP_LIKELY(tmpl.suffix_len == 4)) {
                            std::memcpy(suf_dst, "\r\n\r\n", 4);
                        } else {
                            copy_bytes(suf_dst, tmpl.suffix, tmpl.suffix_len);
                        }
                        char* body_dst = suf_dst + tmpl.suffix_len;
                        const std::size_t body_cap = cork_cap - (cork_pos + hdr_reserve);
                        std::size_t blen = 0;
                        resp.body_writer(resp.body_writer_ctx, body_dst, body_cap, blen);
                        if (CHTTP_UNLIKELY(blen > body_cap)) {
                            retry_body(w, body_cap, blen);
                            full_body = body = resp.body();
                        } else {
                            // Zero-temp fast path for the overwhelmingly common
                            // steady-state 2-digit Content-Length (10..99 B).
                            if (CHTTP_LIKELY(est_digits == 2 && blen >= 10 && blen < 100)) {
                                std::memcpy(len_dst, kDigits2 + blen * 2, 2);
                                cork_pos += tmpl.prefix_len + 2 + tmpl.suffix_len + blen;
                                built_fast = true;
                            } else {
                                char numbuf[24];
                                std::size_t numlen = 0;
                                if (blen < 10) {
                                    numbuf[0] = static_cast<char>('0' + blen);
                                    numlen = 1;
                                } else if (blen < 100) {
                                    std::memcpy(numbuf, kDigits2 + blen * 2, 2);
                                    numlen = 2;
                                } else {
                                    const auto [np, ec] = std::to_chars(numbuf, numbuf + sizeof(numbuf), blen);
                                    (void)ec;
                                    numlen = static_cast<std::size_t>(np - numbuf);
                                }
                                const std::size_t final_len = tmpl.prefix_len + numlen + tmpl.suffix_len + blen;
                                if (CHTTP_LIKELY(cork_pos + final_len <= cork_cap)) {
                                    if (CHTTP_UNLIKELY(numlen != est_digits)) {
                                        // The suffix and body move together.
                                        std::memmove(len_dst + numlen, suf_dst, tmpl.suffix_len + blen);
                                        if (numlen >= 1 && numlen <= 20) {
                                            tmpl.writer_digits = static_cast<std::uint8_t>(numlen);
                                        }
                                    }
                                    copy_bytes(len_dst, numbuf, numlen);
                                    cork_pos += final_len;
                                    built_fast = true;
                                }
                            }
                        }
                    }
                } else {
                    const std::size_t blen = body.size();
                    if (CHTTP_LIKELY(blen == tmpl.full_body_len && blen <= 64 &&
                                     tmpl.full_len + blen <= sizeof(tmpl.full_hdr) &&
                                     cork_pos == 0 && consumed == view.size() &&
                                     req.keep_alive && !conn->partial_rx && !conn->inc &&
                                     !conn->expect_continue_sent && !conn->tls &&
                                     resp.body_owned.capacity() <= Worker::kScratchLimit)) {
                        // Send straight from the cached header's tail. The handler
                        // ran above, so even same-size dynamic bodies are refreshed.
                        copy_small(tmpl.full_hdr + tmpl.full_len, body.data(), blen);
                        write_raw_or_queue(conn, tmpl.full_hdr, tmpl.full_len + blen);
                        ++batch_reqs.n;
                        return;
                    }
                    if (CHTTP_LIKELY(blen == tmpl.full_body_len &&
                                     cork_pos + tmpl.full_len + blen <= cork_cap &&
                                     cork_pos + 128 <= cork_cap)) {
                        // Ultra-hot path: 1 AVX2 header copy + 1 inline body copy (0 digit formatting!).
                        char* dst = w->send_buf.data() + cork_pos;
                        copy_prefix_fast(dst, tmpl.full_hdr, tmpl.full_len);
                        dst += tmpl.full_len;
                        if (CHTTP_LIKELY(blen <= 64)) {
                            copy_small(dst, body.data(), blen);
                        } else {
                            std::memcpy(dst, body.data(), blen);
                        }
                        cork_pos += tmpl.full_len + blen;
                        built_fast = true;
                    } else {
                        const std::size_t max_est = tmpl.prefix_len + 24 + tmpl.suffix_len + blen;
                        if (CHTTP_LIKELY(cork_pos + max_est <= cork_cap && cork_pos + 128 <= cork_cap)) {
                            char* dst = w->send_buf.data() + cork_pos;
                            copy_prefix_fast(dst, tmpl.prefix, tmpl.prefix_len);
                            dst += tmpl.prefix_len;
                            if (CHTTP_LIKELY(blen < 100)) {
                                if (blen < 10) {
                                    *dst++ = static_cast<char>('0' + blen);
                                } else {
                                    std::memcpy(dst, kDigits2 + blen * 2, 2);
                                    dst += 2;
                                }
                            } else {
                                const auto [p, ec] = std::to_chars(dst, dst + 24, blen);
                                dst = p;
                                (void)ec;
                            }
                            if (CHTTP_LIKELY(tmpl.suffix_len == 4)) {
                                std::memcpy(dst, "\r\n\r\n", 4);
                                dst += 4;
                            } else {
                                copy_bytes(dst, tmpl.suffix, tmpl.suffix_len);
                                dst += tmpl.suffix_len;
                            }
                            const std::size_t hdr_len = static_cast<std::size_t>(dst - (w->send_buf.data() + cork_pos));
                            if (CHTTP_LIKELY(hdr_len <= sizeof(tmpl.full_hdr))) {
                                std::memcpy(tmpl.full_hdr, w->send_buf.data() + cork_pos, hdr_len);
                                tmpl.full_len      = hdr_len;
                                tmpl.full_body_len = blen;
                            }
                            if (CHTTP_LIKELY(blen <= 64)) {
                                copy_small(dst, body.data(), blen);
                            } else {
                                std::memcpy(dst, body.data(), blen);
                            }
                            cork_pos += hdr_len + blen;
                            built_fast = true;
                        }
                    }
                }
            }
        }

        if (!built_fast) {
            if (add_server) resp.extra_headers.push_back({"Server", "Chttp"});
            // The fast path only accepts 200. Keep other status handling here.
            const bool no_content = resp.status_code == 204 || resp.status_code == 304;
            if (resp.status_code < 200 || resp.status_code > 599) {
                resp.reset();
                resp.text("Internal Server Error", 500);
                req.keep_alive = false;
                w->get_size = 0;
                full_body = resp.body();
                body = head_request ? std::string_view{} : full_body;
            } else if (no_content) {
                body = {};
                full_body = {};
            } else if (resp.body_writer != nullptr) {
                resp.materialize_writer();
                full_body = resp.body();
                body = head_request ? std::string_view{} : full_body;
            }
            // Exact wire size (mirrors Http1Builder::build_response): the old
            // body+256+64/extra guess could under-size the builder and
            // silently drop the whole response on long extra headers.
            auto digits10 = [](std::size_t v) noexcept {
                std::size_t d = 1;
                while (v >= 10) { v /= 10; ++d; }
                return d;
            };
            const std::size_t clen = resp.content_length_override.value_or(head_request ? full_body.size() : body.size());
            const auto wire_length = no_content ? resp.content_length_override : std::optional<std::size_t>{clen};
            std::size_t need = body.size();
            need += (resp.status_code == 200)
                        ? 17
                        : (9 + digits10(static_cast<std::size_t>(resp.status_code)) + 1 +
                           status_reason(resp.status_code).size() + 2);
            if (cfg_.send_date_header) need += 37;
            if (!resp.content_type.empty()) {
                need += 14 + resp.content_type.size() + 18 + digits10(clen);
            } else {
                need += 16 + digits10(clen);
            }
            if (req.keep_alive && resp.extra_headers.empty()) {
                need += 4;
            } else {
                need += req.keep_alive ? 2 : 21;
                for (const auto& h : resp.extra_headers) need += h.name.size() + 2 + h.value.size() + 2;
                need += 2;
            }
            if (CHTTP_LIKELY(cork_pos + need <= cork_cap)) {
                Http1Builder builder(w->send_buf.data() + cork_pos, cork_cap - cork_pos);
                auto wire = builder.build_response(
                    resp.status_code, resp.content_type, body,
                    req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                    wire_length, cfg_.send_date_header);
                cork_pos += wire.size();
            } else {
                flush_cork();
                if (need <= cork_cap) {
                    Http1Builder builder(w->send_buf.data(), cork_cap);
                    auto wire = builder.build_response(
                        resp.status_code, resp.content_type, body,
                        req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                        wire_length, cfg_.send_date_header);
                    cork_pos = wire.size();
                } else if (!conn->tls && !body.empty() &&
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
                           !w->uring_mode &&
#endif
                           need - body.size() <= cork_cap) {
                    Http1Builder builder(w->send_buf.data(), cork_cap);
                    auto header = builder.build_response(
                        resp.status_code, resp.content_type, {},
                        req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                        wire_length, cfg_.send_date_header);
                    if (header.empty()) conn->state = ConnState::Closing;
                    else send_large(conn, header, body);
                } else {
                    // Keep the common working set after an oversized response.
                    std::string& scratch = w->tx_scratch;
                    if (scratch.size() < need) scratch.resize(need);
                    Http1Builder builder(scratch.data(), need);
                    auto wire = builder.build_response(
                        resp.status_code, resp.content_type, body,
                        req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                        wire_length, cfg_.send_date_header);
                    if (!wire.empty()) write_or_queue(conn, wire.data(), wire.size());
                    if (scratch.capacity() > Worker::kScratchLimit) std::string{}.swap(scratch);
                }
            }
        }

        if (CHTTP_UNLIKELY(resp.body_owned.capacity() > Worker::kScratchLimit)) {
            resp.body_view = {};
            std::string{}.swap(resp.body_owned);
        }
        // A completed keep-alive request needs no pipeline bookkeeping.
        if (CHTTP_LIKELY(offset + consumed == len && req.keep_alive &&
                         !conn->partial_rx && !conn->inc && !conn->expect_continue_sent)) {
            ++batch_reqs.n;
            flush_cork();
            return;
        }
        if (parsed_inc) {
            if (conn->inc) {
                w->release_inc_state(conn->inc);
                conn->inc = nullptr;
            }
            conn->request_start_ms = 0;
            conn->chunks = {};
            conn->total_len_cached = 0;
            if (consumed < len && conn->partial_rx != nullptr &&
                data == reinterpret_cast<std::uint8_t*>(conn->partial_rx->data())) {
                // Pipelined remainder already in the partial buffer: shift
                // it to the front once and continue parsing from there.
                const std::size_t before = conn->partial_rx->size();
                conn->partial_rx->erase(0, consumed);
                w->partial_bytes -= (before - conn->partial_rx->size());
                data = reinterpret_cast<std::uint8_t*>(conn->partial_rx->data());
                len = conn->partial_rx->size();
                buf_end = reinterpret_cast<const char*>(data) + len;
                offset = 0;
            } else {
                const bool has_remainder = consumed < len;
                release_partial_rx(conn);
                offset = has_remainder ? consumed : len;
            }
        } else {
            offset += consumed;
        }
        if (CHTTP_UNLIKELY(conn->expect_continue_sent)) conn->expect_continue_sent = false;
        batch_reqs.n += 1;

        if (CHTTP_UNLIKELY(!req.keep_alive)) {
            conn->state = ConnState::Closing;
            break;
        }

        // Read backpressure: skip queued-bytes math unless pending_tx exists or cork exceeds cap.
        if (CHTTP_UNLIKELY((conn->pending_tx != nullptr || cork_pos > max_pending_tx) &&
                           over_budget(queued_tx_bytes(conn), cork_pos, max_pending_tx))) {
            flush_cork();
            if (queued_tx_bytes(conn) > cfg_.max_pending_tx) {
                if (offset < len) {
                    if (!conn->partial_rx) {
                        if (!over_budget(w->partial_bytes, len - offset, cfg_.max_total_partial_bytes)) {
                            conn->partial_rx = w->acquire_partial_buf();
                            if (conn->partial_rx) {
                                conn->partial_rx->assign(reinterpret_cast<const char*>(data + offset), len - offset);
                                w->partial_bytes += conn->partial_rx->size();
                                conn->request_start_ms = w->now_ms ? w->now_ms : steady_now_ms();
                            }
                        }
                    } else if (offset > 0) {
                        const std::size_t before = conn->partial_rx->size();
                        conn->partial_rx->erase(0, offset);
                        w->partial_bytes -= (before - conn->partial_rx->size());
                    }
                    if (!conn->partial_rx) conn->state = ConnState::Closing;
                } else if (conn->partial_rx) {
                    // A resumed pipeline may hit the high watermark exactly
                    // on its last request. Do not replay it on the next drain.
                    reset_http_inc(conn);
                }
                if (conn->state != ConnState::Closing) {
                    conn->read_paused = true;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
                    if (w->uring_mode) conn_want_write(conn);
                    else set_read_interest(conn, false);
#else
                    set_read_interest(conn, false);
#endif
                }
                return;
            }
        }
    }

    flush_cork();

    if (CHTTP_UNLIKELY(conn->partial_rx != nullptr || conn->inc != nullptr)) {
        reset_http_inc(conn);
    }
}

void HttpServer::process_h2(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    if (!conn->h2) {
        conn->state = ConnState::Closing;
        return;
    }
    if (!conn->h2->feed(data, len)) {
        if (conn->h2->out_size() > 0) {
            write_or_queue(conn, conn->h2->out_data(), conn->h2->out_size());
            conn->h2->consume_out(conn->h2->out_size());
        }
        conn->state = ConnState::Closing;
        return;
    }
    if (conn->h2->out_size() > 0) {
        write_or_queue(conn, conn->h2->out_data(), conn->h2->out_size());
        conn->h2->consume_out(conn->h2->out_size());
    }
}

void HttpServer::process_ws(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    Worker* w = conn->worker;
    std::size_t offset = 0;
    std::size_t cork_pos = 0;
    const std::size_t cork_cap = w->send_buf.size();
    auto flush_cork = [&]() noexcept {
        if (cork_pos == 0) return;
        write_or_queue(conn, w->send_buf.data(), cork_pos);
        cork_pos = 0;
    };

    while (offset < len && conn->state == ConnState::WebSocket) {
        ws::Frame frame;
        std::size_t consumed = 0;
        const auto message_limit = cfg_.max_ws_message_size ? cfg_.max_ws_message_size : cfg_.max_body_size;
        const std::size_t buffered = conn->ws_frag ? conn->ws_frag->size() : 0;
        const auto remaining = buffered <= message_limit ? message_limit - buffered : 0;
        ws::DecodeStatus st = ws::decode_frame(data + offset, len - offset, frame, consumed, true, remaining);

        if (st == ws::DecodeStatus::Incomplete) {
            flush_cork();
            std::string_view rem(reinterpret_cast<const char*>(data + offset), len - offset);
            if (!conn->partial_rx) {
                if (over_budget(w->partial_bytes, rem.size(), cfg_.max_total_partial_bytes)) {
                    conn->state = ConnState::Closing;
                    return;
                }
                conn->partial_rx = w->acquire_partial_buf();
                if (!conn->partial_rx) {
                    conn->state = ConnState::Closing;
                    return;
                }
                conn->partial_rx->assign(rem.data(), rem.size());
                w->partial_bytes += conn->partial_rx->size();
            } else if (offset > 0) {
                const std::size_t before = conn->partial_rx->size();
                conn->partial_rx->erase(0, offset);
                w->partial_bytes -= (before - conn->partial_rx->size());
            }
            return;
        }
        if (st == ws::DecodeStatus::Error || !frame.masked) {
            // RFC 6455: client->server frames MUST be masked
            conn->state = ConnState::Closing;
            break;
        }

        w->ws_in_plain += 1;

        // Deliver one complete (possibly reassembled) data message.
        auto deliver = [&](ws::Opcode op, std::string_view payload) -> bool {
            if (cfg_.validate_ws_utf8 && op == ws::Opcode::Text &&
                CHTTP_UNLIKELY(!ws::validate_utf8(payload))) {
                conn->state = ConnState::Closing;
                return false;
            }
            if (ws_handler_) {
                std::string& reply = w->ws_reply_scratch;
                reply.clear();
                ws::Opcode reply_op = op;
                ws_handler_(op, payload, reply, reply_op);
                if (!reply.empty()) {
                    if (reply.size() > (std::numeric_limits<std::size_t>::max)() - 16) {
                        conn->state = ConnState::Closing;
                        return false;
                    }
                    const std::size_t need = reply.size() + 16;
                    if (need <= cork_cap) {
                        if (cork_pos + need > cork_cap) flush_cork();
                        auto* dst = reinterpret_cast<std::uint8_t*>(w->send_buf.data() + cork_pos);
                        const std::size_t n = ws::encode_frame(dst, cork_cap - cork_pos, reply_op, reply.data(), reply.size(), true, false);
                        if (n > 0) {
                            cork_pos += n;
                            w->ws_out_plain += 1;
                        }
                    } else {
                        flush_cork();
                        // Reuse the worker TX scratch (was a fresh string alloc).
                        if (w->tx_scratch.size() < need) w->tx_scratch.resize(need);
                        auto* dst = reinterpret_cast<std::uint8_t*>(w->tx_scratch.data());
                        const std::size_t n = ws::encode_frame(dst, need, reply_op, reply.data(), reply.size(), true, false);
                        if (n > 0) {
                            write_or_queue(conn, dst, n);
                            w->ws_out_plain += 1;
                        }
                    }
                }
                if (CHTTP_UNLIKELY(w->tx_scratch.capacity() > Worker::kScratchLimit)) {
                    std::string{}.swap(w->tx_scratch);
                }
                if (CHTTP_UNLIKELY(reply.capacity() > 65536)) {
                    std::string{}.swap(reply);
                }
            }
            return true;
        };

        if (frame.opcode == ws::Opcode::Close) {
            flush_cork();
            std::uint8_t close_frame[4];
            std::size_t n = ws::encode_frame(close_frame, sizeof(close_frame), ws::Opcode::Close, nullptr, 0);
            write_or_queue(conn, close_frame, n);
            conn->state = ConnState::Closing;
            break;
        } else if (frame.opcode == ws::Opcode::Ping) {
            if (cork_pos + 132 > cork_cap) flush_cork();
            auto* pong_buf = reinterpret_cast<std::uint8_t*>(w->send_buf.data() + cork_pos);
            std::size_t n = ws::encode_frame(pong_buf, cork_cap - cork_pos, ws::Opcode::Pong,
                                             frame.payload, frame.payload_len < 125 ? frame.payload_len : 125);
            cork_pos += n;
        } else if (frame.opcode == ws::Opcode::Pong) {
            conn->ws_awaiting_pong = false;
        } else if (frame.opcode == ws::Opcode::Continuation) {
            if (CHTTP_UNLIKELY(conn->ws_frag == nullptr ||
                               conn->ws_frag->size() > message_limit ||
                               frame.payload_len > message_limit - conn->ws_frag->size())) {
                conn->state = ConnState::Closing;
                break;
            }
            conn->ws_frag->append(reinterpret_cast<const char*>(frame.payload), frame.payload_len);
            if (frame.fin) {
                const ws::Opcode msg_op = conn->ws_frag_opcode;
                std::string* frag = conn->ws_frag;
                conn->ws_frag = nullptr;
                const bool ok = deliver(msg_op, *frag);
                delete frag;
                if (CHTTP_UNLIKELY(!ok)) break;
            }
        } else if (frame.opcode == ws::Opcode::Text || frame.opcode == ws::Opcode::Binary) {
            if (CHTTP_UNLIKELY(conn->ws_frag != nullptr)) {
                // New data frame while a fragmented message is incomplete.
                conn->state = ConnState::Closing;
                break;
            }
            if (!frame.fin) {
                if (CHTTP_UNLIKELY(frame.payload_len > message_limit)) {
                    conn->state = ConnState::Closing;
                    break;
                }
                conn->ws_frag = new (std::nothrow) std::string(frame.as_text());
                if (CHTTP_UNLIKELY(conn->ws_frag == nullptr)) {
                    conn->state = ConnState::Closing;
                    break;
                }
                conn->ws_frag_opcode = frame.opcode;
            } else if (CHTTP_UNLIKELY(frame.payload_len > message_limit ||
                                      !deliver(frame.opcode, frame.as_text()))) {
                conn->state = ConnState::Closing;
                break;
            }
        }
        offset += consumed;
        if (CHTTP_UNLIKELY(conn->read_paused && offset < len)) {
            flush_cork();
            if (!conn->partial_rx) {
                if (over_budget(w->partial_bytes, len - offset, cfg_.max_total_partial_bytes)) {
                    conn->state = ConnState::Closing;
                    return;
                }
                conn->partial_rx = w->acquire_partial_buf();
                if (!conn->partial_rx) {
                    conn->state = ConnState::Closing;
                    return;
                }
                conn->partial_rx->assign(reinterpret_cast<const char*>(data + offset), len - offset);
                w->partial_bytes += conn->partial_rx->size();
            } else {
                const std::size_t before = conn->partial_rx->size();
                conn->partial_rx->erase(0, offset);
                w->partial_bytes -= (before - conn->partial_rx->size());
            }
            return;
        }
    }

    flush_cork();
    if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
        release_partial_rx(conn);
    }
}

void HttpServer::close_conn(Connection* conn) noexcept {
    if (!conn) return;
    cancel_request_timer(conn);
    Worker* w = conn->worker;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (w->uring_mode) {
        if (conn->uring_deferred) return; // release happens at last CQE
        if (conn->uring_in_wait && w->uring) {
            auto& wr = w->uring->wait_recv;
            for (std::size_t i = w->uring->wait_head; i < wr.size(); ++i) {
                if (wr[i] == conn) { wr[i] = nullptr; break; }
            }
            conn->uring_in_wait = false;
        }
        if (conn->uring_ops > 0) {
            conn->uring_deferred = true;
            w->deferred.push_back(conn);
            w->ws_hub.unsubscribe_all(conn);
            if (conn->idle_timer) { w->loop.timers().cancel(conn->idle_timer); conn->idle_timer = nullptr; }
            if (conn->ws_ping_timer) { w->loop.timers().cancel(conn->ws_ping_timer); conn->ws_ping_timer = nullptr; }
            conn->ws_awaiting_pong = false;
            ::shutdown(conn->sock.native_handle(), SHUT_RDWR);
            conn->state = ConnState::Closing;
            return;
        }
    }
#endif
    w->ws_hub.unsubscribe_all(conn);
    if (conn->idle_timer) {
        w->loop.timers().cancel(conn->idle_timer);
        conn->idle_timer = nullptr;
    }
    if (conn->ws_ping_timer) {
        w->loop.timers().cancel(conn->ws_ping_timer);
        conn->ws_ping_timer = nullptr;
    }
    conn->ws_awaiting_pong = false;
    reset_http_inc(conn); // return pooled partial buffer + parser state first
    w->loop.remove_handle(conn->loop_handle);
    conn->loop_handle = 0;
    conn->sock.close();
    unlink_conn(conn);
    w->conn_pool.release(conn);
    w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)

// ============================================================================
// io_uring backend: batched receives AND sends across connections with ONE
// io_uring_enter per batch (vs ~2 syscalls/req under epoll).
// TLS and oversized writes fall back cleanly to synchronous send while
// keeping strict TCP byte ordering. Any setup failure falls back to epoll.
// ============================================================================

bool HttpServer::init_uring(Worker* w) noexcept {
    static_assert(alignof(Connection) >= 8, "io_uring user_data uses low 3 tag bits");
    if (w->uring) return w->uring_mode;
    auto u = std::make_unique<UringState>();
    // Prefer SQPOLL when explicitly requested (kernel thread submits without
    // io_uring_enter on busy pipelines); otherwise modern single-issuer
    // deferred-taskrun flags (Linux 6.1+). Always fall back gracefully.
    bool ring_ready = false;
#if defined(IORING_SETUP_SQPOLL)
    if (cfg_.uring_sqpoll) {
        struct io_uring_params params{};
        params.flags = IORING_SETUP_SQPOLL;
        params.sq_thread_idle = 2000;
        if (::io_uring_queue_init_params(1024, &u->ring, &params) == 0) {
            ring_ready = true;
        }
    }
#endif
    unsigned uring_flags = 0;
#if defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
    uring_flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
  #if defined(IORING_SETUP_COOP_TASKRUN)
    uring_flags |= IORING_SETUP_COOP_TASKRUN;
  #endif
#endif
    if (!ring_ready &&
        (uring_flags == 0 || ::io_uring_queue_init(1024, &u->ring, uring_flags) != 0) &&
        ::io_uring_queue_init(1024, &u->ring, 0) != 0 &&
        ::io_uring_queue_init(512, &u->ring, 0) != 0) {
        return false;
    }
    u->slices = static_cast<std::uint8_t*>(
        aligned_alloc_bytes(static_cast<std::size_t>(UringState::kSliceCount) * UringState::kSliceSize, kCacheLineSize));
    u->tx_slices = static_cast<std::uint8_t*>(
        aligned_alloc_bytes(static_cast<std::size_t>(UringState::kTxSliceCount) * UringState::kTxSliceSize, kCacheLineSize));
    if (!u->slices || !u->tx_slices) {
        ::io_uring_queue_exit(&u->ring);
        if (u->slices) { aligned_free_bytes(u->slices); u->slices = nullptr; }
        if (u->tx_slices) { aligned_free_bytes(u->tx_slices); u->tx_slices = nullptr; }
        return false;
    }
#if defined(IORING_RECV_MULTISHOT) && defined(IOSQE_BUFFER_SELECT)
    // Provided buffer ring + multishot recv: idle connections hold ZERO buffer
    // slices, and active pipelines never re-arm recv per packet.
    int br_err = 0;
    u->buf_ring = ::io_uring_setup_buf_ring(&u->ring, UringState::kSliceCount, UringState::kBgid, 0, &br_err);
    if (u->buf_ring) {
        const int mask = ::io_uring_buf_ring_mask(UringState::kSliceCount);
        for (int i = 0; i < UringState::kSliceCount; ++i) {
            ::io_uring_buf_ring_add(u->buf_ring,
                                    u->slices + static_cast<std::size_t>(i) * UringState::kSliceSize,
                                    UringState::kSliceSize,
                                    static_cast<unsigned short>(i), mask, i);
        }
        ::io_uring_buf_ring_advance(u->buf_ring, UringState::kSliceCount);
        u->multishot_recv = true;
    }
#endif
    if (!u->multishot_recv && cfg_.max_conns > UringState::kSliceCount) {
        // Without a provided buffer ring, a posted single-shot receive owns one
        // slice even while idle; fall back to epoll when max_conns exceeds it.
        ::io_uring_queue_exit(&u->ring);
        aligned_free_bytes(u->slices); u->slices = nullptr;
        aligned_free_bytes(u->tx_slices); u->tx_slices = nullptr;
        return false;
    }
    for (int i = UringState::kSliceCount - 1; i >= 0; --i) u->free_slices[u->free_count++] = i;
    for (int i = UringState::kTxSliceCount - 1; i >= 0; --i) u->free_tx[u->free_tx_count++] = i;
    u->initialized = true;
    w->uring = std::move(u);
    w->uring_mode = true;
    return true;
}

bool HttpServer::uring_submit_send(Worker* w, Connection* conn, const void* data, std::size_t len) noexcept {
    UringState& u = *w->uring;
    if (CHTTP_UNLIKELY(u.free_tx_count == 0)) return false;
    io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
    if (CHTTP_UNLIKELY(!sqe)) return false;
    const int slot = u.free_tx[--u.free_tx_count];
    std::uint8_t* dst = u.tx_slices + static_cast<std::size_t>(slot) * UringState::kTxSliceSize;
    std::memcpy(dst, data, len);
    u.tx_ops[slot] = UringState::TxOp{conn, 0, len};
    ::io_uring_prep_send(sqe, conn->sock.native_handle(), dst, len, MSG_NOSIGNAL);
    // slot+1: slot 0 would encode ud==2, colliding with the timeout sentinel.
    ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(((static_cast<std::uintptr_t>(slot) + 1) << 3) | 2u));
    conn->uring_send_pending = true;
    ++conn->uring_ops;
    return true;
}

void HttpServer::maybe_release_deferred(Worker* w, Connection* conn) noexcept {
    if (!conn->uring_deferred || conn->uring_ops != 0) return;
    conn->uring_deferred = false;
    auto& vec = w->deferred;
    for (std::size_t i = 0; i < vec.size(); ++i) {
        if (vec[i] == conn) { vec[i] = vec.back(); vec.pop_back(); break; }
    }
    reset_http_inc(conn);
    unlink_conn(conn);
    w->conn_pool.release(conn);
    w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

void HttpServer::uring_submit_recv(Worker* w, Connection* conn) noexcept {
    if (conn->uring_deferred || conn->read_paused || conn->state == ConnState::Closing ||
        conn->uring_slice >= 0 || conn->uring_recv_active || conn->uring_in_wait) return;
    UringState& u = *w->uring;
#if defined(IORING_RECV_MULTISHOT) && defined(IOSQE_BUFFER_SELECT)
    if (u.multishot_recv) {
        io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
        if (!sqe) {
            ::io_uring_submit(&u.ring);
            sqe = ::io_uring_get_sqe(&u.ring);
            if (!sqe) {
                conn->uring_in_wait = true;
                u.wait_recv.push_back(conn);
                return;
            }
        }
        ::io_uring_prep_recv_multishot(sqe, conn->sock.native_handle(), nullptr, 0, 0);
        sqe->buf_group = UringState::kBgid;
        sqe->flags |= IOSQE_BUFFER_SELECT;
        ::io_uring_sqe_set_data(sqe, conn);
        conn->uring_recv_active = true;
        ++conn->uring_ops;
        return;
    }
#endif
    if (u.free_count == 0) {
        conn->uring_in_wait = true;
        u.wait_recv.push_back(conn);
        return;
    }
    io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
    if (!sqe) {
        ::io_uring_submit(&u.ring);
        sqe = ::io_uring_get_sqe(&u.ring);
        if (!sqe) {
            conn->uring_in_wait = true;
            u.wait_recv.push_back(conn);
            return;
        }
    }
    const int slice = u.free_slices[--u.free_count];
    conn->uring_slice = slice;
    ::io_uring_prep_recv(sqe, conn->sock.native_handle(),
                         u.slices + static_cast<std::size_t>(slice) * UringState::kSliceSize,
                         UringState::kSliceSize, 0);
    ::io_uring_sqe_set_data(sqe, conn);
    ++conn->uring_ops;
}

void HttpServer::uring_submit_poll(Worker* w, Connection* conn) noexcept {
    UringState& u = *w->uring;
    io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
    if (!sqe) {
        ::io_uring_submit(&u.ring);
        sqe = ::io_uring_get_sqe(&u.ring);
        if (!sqe) {
            conn->state = ConnState::Closing;
            if (conn->pending_tx) conn->pending_tx->clear();
            conn->tx_offset = 0;
            return;
        }
    }
    ::io_uring_prep_poll_add(sqe, conn->sock.native_handle(), POLLOUT);
    ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(conn) | 1u));
    conn->uring_poll_pending = true;
    ++conn->uring_ops;
}

void HttpServer::uring_loop(Worker* w) noexcept {
    UringState& u = *w->uring;
    io_uring& ring = u.ring;

    auto recycle_slice = [&u](Connection* conn) noexcept {
        if (conn->uring_slice >= 0) {
            u.free_slices[u.free_count++] = conn->uring_slice;
            conn->uring_slice = -1;
        }
    };
    auto submit_accept = [&]() noexcept {
        if (u.accept_pending) return;
        TcpSocket& ls = w->listen_sock.valid() ? w->listen_sock : listen_sock_;
        if (!ls.valid()) return;
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring);
        if (!sqe) { ::io_uring_submit(&ring); sqe = ::io_uring_get_sqe(&ring); if (!sqe) return; }
        ::io_uring_prep_accept(sqe, ls.native_handle(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(static_cast<std::uintptr_t>(1)));
        u.accept_pending = true;
    };
    auto submit_timeout = [&]() noexcept {
        if (u.timeout_pending) return;
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring);
        if (!sqe) { ::io_uring_submit(&ring); sqe = ::io_uring_get_sqe(&ring); if (!sqe) return; }
        ::io_uring_prep_timeout(sqe, &u.timeout_ts, 0, 0);
        ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(static_cast<std::uintptr_t>(2)));
        u.timeout_pending = true;
    };
    auto enqueue_wait_recv = [&u](Connection* c) noexcept {
        if (!c->uring_in_wait && !c->uring_deferred && c->state != ConnState::Closing) {
            c->uring_in_wait = true;
            u.wait_recv.push_back(c);
        }
    };
    auto drain_wait_recv = [&]() noexcept {
        const auto end = u.wait_recv.size();
        while (u.wait_head < end && u.free_count > 0) {
            Connection* c = u.wait_recv[u.wait_head++];
            if (!c) continue; // removed by close_conn()
            c->uring_in_wait = false;
            if (c->uring_deferred || c->state == ConnState::Closing) {
                maybe_release_deferred(w, c);
                continue;
            }
            uring_submit_recv(w, c);
        }
        if (u.wait_head >= 1024 && u.wait_head < u.wait_recv.size()) {
            u.wait_recv.erase(u.wait_recv.begin(), u.wait_recv.begin() + u.wait_head);
            u.wait_head = 0;
        }
        if (u.wait_head >= u.wait_recv.size()) {
            u.wait_recv.clear();
            u.wait_head = 0;
        }
    };

    auto can_close_now = [](Connection* c) noexcept {
        return !c->uring_send_pending && (!c->pending_tx || c->pending_tx->empty());
    };
    auto drain_pending_accepts = [&]() noexcept {
        while (u.pending_accept_head < u.pending_accept_fds.size() && w->conn_pool.available() > 0) {
            const int fd = u.pending_accept_fds[u.pending_accept_head++];
            bool exhausted = false;
            Connection* conn = setup_accepted(w, TcpSocket(fd), exhausted);
            if (conn) {
                arm_idle_timer(w, conn);
                uring_submit_recv(w, conn);
            } else if (exhausted) {
                break; // unreachable given the available() pre-check (same thread); fd already closed
            }
        }
        if (u.pending_accept_head >= 1024 && u.pending_accept_head < u.pending_accept_fds.size()) {
            u.pending_accept_fds.erase(u.pending_accept_fds.begin(), u.pending_accept_fds.begin() + u.pending_accept_head);
            u.pending_accept_head = 0;
        }
        if (u.pending_accept_head >= u.pending_accept_fds.size()) {
            u.pending_accept_fds.clear();
            u.pending_accept_head = 0;
        }
    };
    bool had_events = false;
    while (running_.load(std::memory_order_acquire)) {
        drain_pending_accepts();
        submit_accept();
        submit_timeout();
        drain_wait_recv();

        struct io_uring_cqe* cqe = nullptr;
        if ((!had_events || cfg_.epoll_spin_iters <= 0) && ::io_uring_sq_ready(&ring) > 0) {
            // Submit queued ops AND wait in one single io_uring_enter syscall.
            if (::io_uring_submit_and_wait(&ring, 1) < 0) continue;
            if (::io_uring_peek_cqe(&ring, &cqe) != 0) continue;
        } else {
            // Always flush queued sends/recvs before peeking or spinning.
            if (::io_uring_sq_ready(&ring)) ::io_uring_submit(&ring);
            int rc = ::io_uring_peek_cqe(&ring, &cqe);
            if (rc != 0) {
                if (had_events && cfg_.epoll_spin_iters > 0) {
                    for (int s = 0; s < cfg_.epoll_spin_iters; ++s) {
                        if (::io_uring_peek_cqe(&ring, &cqe) == 0) break;
                        if (s >= 4) {
#if defined(__x86_64__)
                            __builtin_ia32_pause();
#elif defined(__aarch64__)
                            __asm__ volatile("yield" ::: "memory");
#endif
                        }
                    }
                }
                if (!cqe && ::io_uring_wait_cqe_nr(&ring, &cqe, 1) != 0) continue;
            }
        }

        int data_cqes = 0;
        // Release the CQ head once per bounded batch, then submit any
        // accumulated sends and receives before processing the next batch.
        unsigned head, completed = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            void* ud = ::io_uring_cqe_get_data(cqe);
            const auto ud_val = reinterpret_cast<std::uintptr_t>(ud);
            const int res = cqe->res;
            if (ud_val == 1u) {
                u.accept_pending = false;
                if (res >= 0) {
                    if (w->conn_pool.available() == 0) {
                        // Park the fd (FIFO, bounded to max_conns) instead of dropping or exhausting RLIMIT_NOFILE.
                        const std::size_t parked = u.pending_accept_fds.size() - u.pending_accept_head;
                        if (parked < cfg_.max_conns) {
                            u.pending_accept_fds.push_back(res);
                        } else {
                            ::close(res);
                        }
                    } else {
                        bool exhausted = false;
                        Connection* conn = setup_accepted(w, TcpSocket(res), exhausted);
                        if (conn) {
                            arm_idle_timer(w, conn);
                            uring_submit_recv(w, conn);
                        }
                        // exhausted is unreachable here (available() checked above,
                        // same thread owns the pool); setup failure = TLS reject.
                        // Drain any additional queued accepts in this same wakeup.
                        if (!exhausted) {
                            TcpSocket& ls = w->listen_sock.valid() ? w->listen_sock : listen_sock_;
                            for (;;) {
                                if (w->conn_pool.available() == 0) break;
                                TcpSocket extra = ls.accept_one();
                                if (!extra.valid()) break;
                                bool ex2 = false;
                                Connection* c2 = setup_accepted(w, std::move(extra), ex2);
                                if (!c2) { if (ex2) break; continue; }
                                arm_idle_timer(w, c2);
                                uring_submit_recv(w, c2);
                            }
                        }
                    }
                }
            } else if (ud_val == 2u) {
                u.timeout_pending = false;
            } else if ((ud_val & 7u) == 2u && (ud_val >> 3) >= 1 &&
                       (ud_val >> 3) <= static_cast<std::uintptr_t>(UringState::kTxSliceCount)) {
                // Batched IORING_OP_SEND completion (slot encoded as slot+1).
                const int slot = static_cast<int>(ud_val >> 3) - 1;
                UringState::TxOp& op = u.tx_ops[slot];
                Connection* conn = op.conn;
                --conn->uring_ops;
                conn->uring_send_pending = false;
                if (conn->uring_deferred) {
                    op.conn = nullptr;
                    u.free_tx[u.free_tx_count++] = slot;
                    maybe_release_deferred(w, conn);
                } else if (res > 0) {
                    w->bytes_out_plain += static_cast<std::uint64_t>(res);
                    const std::size_t nsent = static_cast<std::size_t>(res);
                    if (CHTTP_UNLIKELY(nsent < op.len)) {
                        // Partial send: re-submit the remaining bytes from the same slice.
                        op.off += nsent;
                        op.len -= nsent;
                        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring);
                        if (sqe) {
                            std::uint8_t* ptr = u.tx_slices +
                                static_cast<std::size_t>(slot) * UringState::kTxSliceSize + op.off;
                            ::io_uring_prep_send(sqe, conn->sock.native_handle(), ptr, op.len, MSG_NOSIGNAL);
                            ::io_uring_sqe_set_data(sqe, ud);
                            conn->uring_send_pending = true;
                            ++conn->uring_ops;
                        } else {
                            // Fallback: prepend unsent tail to pending_tx and arm POLLOUT.
                            const char* ptr = reinterpret_cast<const char*>(
                                u.tx_slices + static_cast<std::size_t>(slot) * UringState::kTxSliceSize + op.off);
                            if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string(ptr, op.len);
                            else conn->pending_tx->insert(conn->tx_offset, ptr, op.len);
                            op.conn = nullptr;
                            u.free_tx[u.free_tx_count++] = slot;
                            if (CHTTP_UNLIKELY(!conn->pending_tx)) { conn->state = ConnState::Closing; close_conn(conn); }
                            else conn_want_write(conn);
                        }
                    } else {
                        op.conn = nullptr;
                        u.free_tx[u.free_tx_count++] = slot;
                        if (CHTTP_UNLIKELY(conn->pending_tx && !conn->pending_tx->empty())) {
                            flush_pending(conn);
                        }
                        if (conn->state == ConnState::Closing && can_close_now(conn)) {
                            close_conn(conn);
                        }
                    }
                } else if (res == -EAGAIN) {
                    const char* ptr = reinterpret_cast<const char*>(
                        u.tx_slices + static_cast<std::size_t>(slot) * UringState::kTxSliceSize + op.off);
                    if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string(ptr, op.len);
                    else conn->pending_tx->insert(conn->tx_offset, ptr, op.len);
                    op.conn = nullptr;
                    u.free_tx[u.free_tx_count++] = slot;
                    if (CHTTP_UNLIKELY(!conn->pending_tx)) { conn->state = ConnState::Closing; close_conn(conn); }
                    else conn_want_write(conn);
                } else {
                    op.conn = nullptr;
                    u.free_tx[u.free_tx_count++] = slot;
                    conn->state = ConnState::Closing;
                    close_conn(conn);
                }
            } else if ((ud_val & 7u) == 1u) {
                Connection* conn = reinterpret_cast<Connection*>(ud_val & ~static_cast<std::uintptr_t>(7));
                --conn->uring_ops;
                conn->uring_poll_pending = false;
                if (conn->uring_deferred) maybe_release_deferred(w, conn);
                else {
                    flush_pending(conn);
                    if (conn->state == ConnState::Closing && can_close_now(conn)) close_conn(conn);
                }
            } else {
                Connection* conn = static_cast<Connection*>(ud);
                const unsigned cqe_flags = cqe->flags;
#if defined(IORING_RECV_MULTISHOT) && defined(IOSQE_BUFFER_SELECT)
                if (u.multishot_recv) {
                    const bool has_more = (cqe_flags & IORING_CQE_F_MORE) != 0;
                    if (!has_more) {
                        conn->uring_recv_active = false;
                        --conn->uring_ops;
                    }
                    const bool has_buf = (cqe_flags & IORING_CQE_F_BUFFER) != 0;
                    const int bid = has_buf ? static_cast<int>(cqe_flags >> IORING_CQE_BUFFER_SHIFT) : -1;
                    auto return_buf = [&u, bid]() noexcept {
                        if (bid >= 0 && bid < UringState::kSliceCount) {
                            ::io_uring_buf_ring_add(u.buf_ring,
                                                    u.slices + static_cast<std::size_t>(bid) * UringState::kSliceSize,
                                                    UringState::kSliceSize,
                                                    static_cast<unsigned short>(bid),
                                                    ::io_uring_buf_ring_mask(UringState::kSliceCount), 0);
                            ::io_uring_buf_ring_advance(u.buf_ring, 1);
                        }
                    };
                    ++data_cqes;
                    if (conn->uring_deferred) {
                        return_buf();
                        if (!has_more) maybe_release_deferred(w, conn);
                    } else if (res > 0 && has_buf) {
                        w->bytes_in_plain += static_cast<std::uint64_t>(res);
                        conn->last_active_ms = w->now_ms;
                        std::uint8_t* data = u.slices + static_cast<std::size_t>(bid) * UringState::kSliceSize;
                        bool closing = false;
                        if (CHTTP_UNLIKELY(conn->read_paused)) {
                            if (conn->tls != nullptr) {
                                if (conn->tls->feed_encrypted(data, static_cast<std::size_t>(res)) !=
                                    static_cast<std::size_t>(res)) {
                                    closing = true;
                                }
                            } else {
                                if (!conn->partial_rx) conn->partial_rx = w->acquire_partial_buf();
                                if (!conn->partial_rx ||
                                    over_budget(w->partial_bytes, static_cast<std::size_t>(res), cfg_.max_total_partial_bytes)) {
                                    closing = true;
                                } else {
                                    conn->partial_rx->append(reinterpret_cast<const char*>(data), static_cast<std::size_t>(res));
                                    w->partial_bytes += static_cast<std::size_t>(res);
                                }
                            }
                        } else if (conn->tls != nullptr) {
                            closing = feed_tls(conn, data, static_cast<std::size_t>(res));
                        } else {
                            process_read_data(conn, data, static_cast<std::size_t>(res));
                        }
                        return_buf();
                        if (closing || conn->state == ConnState::Closing) {
                            conn->state = ConnState::Closing;
                            if (can_close_now(conn)) close_conn(conn);
                            else if (!conn->uring_send_pending) conn_want_write(conn);
                        } else if (!has_more && !conn->read_paused) {
                            uring_submit_recv(w, conn);
                        }
                    } else if (res == -ENOBUFS && conn->state != ConnState::Closing) {
                        return_buf();
                        enqueue_wait_recv(conn);
                    } else if (res == 0 || res == -ECONNRESET) {
                        return_buf();
                        conn->state = ConnState::Closing;
                        if (can_close_now(conn)) close_conn(conn);
                        else if (!conn->uring_send_pending) conn_want_write(conn);
                    } else {
                        return_buf();
                        if ((res == -EAGAIN) && conn->state != ConnState::Closing) {
                            if (!has_more) enqueue_wait_recv(conn);
                        } else {
                            conn->state = ConnState::Closing;
                            if (can_close_now(conn)) close_conn(conn);
                            else if (!conn->uring_send_pending) conn_want_write(conn);
                        }
                    }
                    if (++completed == 128) break;
                    continue;
                }
#endif
                (void)cqe_flags;
                --conn->uring_ops;
                ++data_cqes;
                if (conn->uring_deferred) {
                    recycle_slice(conn);
                    maybe_release_deferred(w, conn);
                } else if (res > 0) {
                    w->bytes_in_plain += static_cast<std::uint64_t>(res);
                    conn->last_active_ms = w->now_ms;
                    std::uint8_t* data = u.slices +
                        static_cast<std::size_t>(conn->uring_slice) * UringState::kSliceSize;
                    bool closing = false;
                    if (CHTTP_UNLIKELY(conn->read_paused)) {
                        // Recv was already in flight when backpressure engaged: stash bytes without processing.
                        if (conn->tls != nullptr) {
                            if (conn->tls->feed_encrypted(data, static_cast<std::size_t>(res)) !=
                                static_cast<std::size_t>(res)) {
                                closing = true;
                            }
                        } else {
                            if (!conn->partial_rx) conn->partial_rx = w->acquire_partial_buf();
                            if (!conn->partial_rx ||
                                over_budget(w->partial_bytes, static_cast<std::size_t>(res), cfg_.max_total_partial_bytes)) {
                                closing = true;
                            } else {
                                conn->partial_rx->append(reinterpret_cast<const char*>(data), static_cast<std::size_t>(res));
                                w->partial_bytes += static_cast<std::size_t>(res);
                            }
                        }
                    } else if (conn->tls != nullptr) {
                        closing = feed_tls(conn, data, static_cast<std::size_t>(res));
                    } else {
                        process_read_data(conn, data, static_cast<std::size_t>(res));
                    }
                    recycle_slice(conn);
                    if (closing || conn->state == ConnState::Closing) {
                        conn->state = ConnState::Closing;
                        if (can_close_now(conn)) close_conn(conn);
                        else if (!conn->uring_send_pending) conn_want_write(conn);
                    } else if (conn->read_paused) {
                        // Do not re-arm recv until maybe_resume_read() drains pending_tx.
                    } else if (u.wait_head < u.wait_recv.size()) {
                        // Fair FIFO: do not starve queued connections behind active ones.
                        enqueue_wait_recv(conn);
                    } else {
                        uring_submit_recv(w, conn);
                    }
                } else if (res == 0 || res == -ECONNRESET) {
                    recycle_slice(conn);
                    conn->state = ConnState::Closing;
                    if (can_close_now(conn)) close_conn(conn);
                    else if (!conn->uring_send_pending) conn_want_write(conn);
                } else {
                    recycle_slice(conn);
                    if (res == -EAGAIN && conn->state != ConnState::Closing) {
                        enqueue_wait_recv(conn);
                    } else {
                        conn->state = ConnState::Closing;
                        if (can_close_now(conn)) close_conn(conn);
                        else if (!conn->uring_send_pending) conn_want_write(conn);
                    }
                }
            }
            if (++completed == 128) break;
        }
        ::io_uring_cq_advance(&ring, completed);

        had_events = data_cqes > 0;
        refresh_time(w);
        w->total_requests.store(w->reqs_plain, std::memory_order_relaxed);
        w->total_bytes_in.store(w->bytes_in_plain, std::memory_order_relaxed);
        w->total_bytes_out.store(w->bytes_out_plain, std::memory_order_relaxed);
        w->ws_messages_in.store(w->ws_in_plain, std::memory_order_relaxed);
        w->ws_messages_out.store(w->ws_out_plain, std::memory_order_relaxed);
    }

    for (std::size_t i = u.pending_accept_head; i < u.pending_accept_fds.size(); ++i) {
        ::close(u.pending_accept_fds[i]);
    }
    u.pending_accept_fds.clear();
    u.pending_accept_head = 0;
    // Graceful drain (ring is about to be torn down, so deferred slots can
    // be released physically now): close every live connection's fd so
    // clients see FIN instead of a leaked socket in a freed slab.
    while (w->conn_head != nullptr) {
        Connection* conn = w->conn_head;
        if (conn->idle_timer) w->loop.timers().cancel(conn->idle_timer);
        if (conn->ws_ping_timer) w->loop.timers().cancel(conn->ws_ping_timer);
        w->ws_hub.unsubscribe_all(conn);
        reset_http_inc(conn);
        unlink_conn(conn);
        if (conn->sock.valid()) {
            if (conn->tls) {
                conn->tls->shutdown();
                drain_tls_tx(conn);
            }
            conn->sock.shutdown(2);
            conn->sock.close();
        }
        w->conn_pool.release(conn);
        w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
    }
#if defined(IORING_RECV_MULTISHOT) && defined(IOSQE_BUFFER_SELECT)
    if (u.buf_ring) {
        ::io_uring_free_buf_ring(&ring, u.buf_ring, UringState::kSliceCount, UringState::kBgid);
        u.buf_ring = nullptr;
    }
#endif
    ::io_uring_queue_exit(&ring);
    u.initialized = false;
    w->uring_mode = false;
    w->deferred.clear();
    w->uring.reset();
}

#endif // defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)

} // namespace chttp
