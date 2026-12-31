#pragma once

#include "chttp/core/arena.hpp"
#include "chttp/core/config.hpp"
#include "chttp/core/date_cache.hpp"
#include "chttp/core/event_loop.hpp"
#include "chttp/core/pool.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/http/http1_builder.hpp"
#include "chttp/http/http1_parser.hpp"
#include "chttp/http/http2_session.hpp"
#include "chttp/http/router.hpp"
#include "chttp/tls/tls_context.hpp"
#include "chttp/ws/websocket.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
  #include <liburing.h>
#endif

namespace chttp {

struct ServerConfig {
    std::string   host            = "127.0.0.1";
    std::uint16_t port            = 8080;
    std::size_t   threads         = 1;            // Thread-per-core worker count
    std::size_t   max_conns       = 16384;        // Fixed slab pool ceiling per worker
    std::size_t   recv_buf_size   = 65536;        // Shared per-worker recv buffer (64 KB)
    std::size_t   send_buf_size   = 65536;        // Shared per-worker cork/send buffer (64 KB)
    std::size_t   arena_size      = kDefaultArenaSize; // Retained for source compatibility, chunks decode in place
    std::uint64_t idle_timeout_ms = 30000;
    std::size_t   max_body_size   = 1024 * 1024;  // 1 MB DoS guard
    std::size_t   max_header_size = 16 * 1024;    // 16 KB Slowloris guard
    std::size_t   max_pending_tx  = 4 * 1024 * 1024; // 4 MB read-pause threshold, not a hard memory cap
    int           backlog         = 4096;
    bool          validate_ws_utf8 = true;
    std::size_t   max_ws_message_size = 0; // zero inherits max_body_size
    std::uint64_t ws_ping_interval_ms = 20000;       // Server WS ping keepalive (0 = off); no pong by next ping -> close
    bool          pin_threads      = false;          // Opt-in CPU pinning (best on isolated/dedicated hosts)
    bool          send_date_header = true;           // RFC 9110 Date header; disable for minimal wire (37 B/resp)
    int           epoll_spin_iters = 32;             // Maximum adaptive epoll probes (0 = block immediately)
    bool          use_io_uring     = false;          // Linux/liburing: batched-recv io_uring backend (opt-in; epoll default)
    bool          uring_sqpoll     = false;          // Linux/liburing: opt-in IORING_SETUP_SQPOLL (falls back if denied)
    int           busy_poll_us     = 0;              // Linux SO_BUSY_POLL budget per accepted conn (0 = off; epoll path only, needs CAP_NET_ADMIN)
    std::uint64_t header_timeout_ms = 10000;         // Slowloris guard: headers must complete within this (0 = off)
    std::uint64_t request_timeout_ms = 60000;        // Absolute deadline from first partial byte to complete request (0 = off)
    std::size_t max_total_partial_bytes = 64 * 1024 * 1024; // Per-worker cap on logical bytes in active partial buffers, not capacity
    int           sock_recv_buf    = 0;              // SO_RCVBUF on accepted sockets (0 = kernel default)
    int           sock_send_buf    = 0;              // SO_SNDBUF on accepted sockets (0 = kernel default)
    bool          send_server_header = false; // Default Server field for HTTP/1 handlers without extras
    std::size_t max_queued_bytes = 20u << 20; // hard limit per connection, separate from pause threshold
};

struct ServerStats {
    std::uint64_t total_requests   = 0;
    std::uint64_t total_bytes_in   = 0;
    std::uint64_t total_bytes_out  = 0;
    std::uint64_t active_conns     = 0;
    std::uint64_t pool_bytes       = 0;
    std::uint64_t ws_messages_in   = 0;
    std::uint64_t ws_messages_out  = 0;
    std::size_t   conn_struct_size = 0;
};

using WsMessageHandler = std::function<void(ws::Opcode opcode, std::string_view payload,
                                            std::string& reply_out, ws::Opcode& reply_opcode)>;

// ============================================================================
// Ultra-Low-RAM Thread-Per-Core HttpServer (uWebSockets-style Architecture)
// ----------------------------------------------------------------------------
// - SHARED per-worker recv buffer + send cork buffer
// - ON-DEMAND pending send buffer (allocated ONLY on EAGAIN/WouldBlock).
// - Idle WebSocket connection footprint drops from ~40 KB -> ~128 bytes!
// - Zero std::atomic on the request hot path (plain per-worker counters).
// - Fixed ObjectPool<Connection> guarantees predictable constant memory.
// ============================================================================
class HttpServer {
public:
    explicit HttpServer(ServerConfig cfg = {}) noexcept;
    ~HttpServer() noexcept;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    Router& router() noexcept { return router_; }
    void set_websocket_guard(std::function<bool(const HttpRequest&)> guard) { ws_guard_ = std::move(guard); }
    void on_websocket(std::string_view path, WsMessageHandler handler);

    // Configure PEM file paths before starting any workers. A failed
    // replacement preserves the previous TLS context.
    bool enable_tls(std::string_view cert_pem_path, std::string_view key_pem_path) noexcept;

    // Bind listening socket (useful when cfg.port == 0 for ephemeral tests)
    bool bind() noexcept;
    [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_; }

    // Blocking run on current thread (or spawns N workers if cfg.threads > 1)
    bool run() noexcept;
    bool start_async() noexcept;
    void stop() noexcept;
    // Async-signal-safe stop trigger for run() (safe to call from SIGINT/SIGTERM).
    void request_stop() noexcept {
        stop_requested_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    }

    [[nodiscard]] ServerStats stats() const noexcept;

private:
    enum class ConnState : std::uint8_t {
        TlsHandshake = 0,
        TlsDrain,
        Http,
        Http2,
        WebSocket,
        Closing
    };

    struct Worker;
    struct ServerTls : TlsSession {
        using TlsSession::TlsSession;
        // Preserve the exact length of a blocked SSL_write even if later
        // pipelined replies are appended before the next input record.
        std::string pending_plain;
        std::size_t retry_len = 0;
    };

    struct Connection {
        // Keep fields accessed by a complete HTTP/1 keep-alive read adjacent.
        Worker*                worker         = nullptr;
        std::string*           pending_tx     = nullptr; // Allocated ONLY on backpressure!
        std::string*           partial_rx     = nullptr; // Allocated ONLY on split frame/req!
        ServerTls*             tls            = nullptr; // Allocated ONLY when TLS is enabled!
        Http1Parser::IncrementalState* inc     = nullptr; // pooled for split requests
        std::uint64_t          last_active_ms = 0;
        std::size_t            total_len_cached = 0; // fixed-size request awaiting body
        TcpSocket              sock;
        ConnState              state          = ConnState::Http;
        bool                   read_paused    = false;
        bool                   expect_continue_sent = false;
        bool                   in_conn_list   = false;

        TimerWheel::TimerNode* request_timer = nullptr;
        TimerWheel::TimerNode* idle_timer     = nullptr;
        Http1Parser::ChunkCursor chunks;
        std::size_t            tx_offset      = 0;
        std::uint64_t          loop_handle    = 0; // EventLoop registration handle (generation-checked)
        std::uint64_t          request_start_ms = 0; // first partial byte of current request (deadlines)
        Connection*            list_prev      = nullptr; // intrusive active-conn list (graceful drain)
        Connection*            list_next      = nullptr;
        h2::Session*           h2             = nullptr;
        std::string*           ws_frag        = nullptr;
        TimerWheel::TimerNode* ws_ping_timer  = nullptr;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
        std::int32_t           uring_slice    = -1; // receive slab index
        std::uint32_t          uring_ops      = 0;  // outstanding operations referencing this connection
#endif
        ws::Opcode             ws_frag_opcode = ws::Opcode::Text;
        bool                   ws_awaiting_pong = false;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
        bool                   uring_poll_pending = false;
        bool                   uring_send_pending = false; // an IORING_OP_SEND SQE is in flight for this conn
        bool                   uring_recv_active  = false; // a multishot recv SQE is armed for this conn
        bool                   uring_deferred     = false; // closed, slot released when uring_ops hits 0
        bool                   uring_in_wait      = false; // present in UringState::wait_recv queue
#endif

        Connection() noexcept = default;
        ~Connection() noexcept {
            delete h2;
            delete tls;
            delete pending_tx;
            delete partial_rx;
            delete ws_frag;
        }
    };

    // Uninitialized aligned buffer: pages stay untouched (0 RSS) until the
    // first recv/send — std::vector<T>(n) would memset every page at startup.
    // Optional trailing `slack` bytes stay writable past size() (e.g. SIMDJSON_PADDING).
    template <typename T>
    struct RawBuf {
        T*          data_ = nullptr;
        std::size_t size_ = 0;
        RawBuf() noexcept = default;
        explicit RawBuf(std::size_t n, std::size_t slack = 0) noexcept
            : data_(static_cast<T*>(n <= SIZE_MAX / sizeof(T) && slack <= SIZE_MAX / sizeof(T) - n
                ? aligned_alloc_bytes((n + slack) * sizeof(T), kCacheLineSize) : nullptr)), size_(data_ ? n : 0) {}
        ~RawBuf() noexcept { aligned_free_bytes(data_); }
        RawBuf(const RawBuf&) = delete;
        RawBuf& operator=(const RawBuf&) = delete;
        RawBuf(RawBuf&& o) noexcept : data_(o.data_), size_(o.size_) { o.data_ = nullptr; o.size_ = 0; }
        RawBuf& operator=(RawBuf&& o) noexcept {
            if (this != &o) { aligned_free_bytes(data_); data_ = o.data_; size_ = o.size_; o.data_ = nullptr; o.size_ = 0; }
            return *this;
        }
        [[nodiscard]] T* data() noexcept { return data_; }
        [[nodiscard]] const T* data() const noexcept { return data_; }
        [[nodiscard]] std::size_t size() const noexcept { return size_; }
    };

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    // Per-worker io_uring state (Linux only). Recv buffers are slices of one
    // lazily-touched slab: untouched slices cost 0 RSS, so peak memory grows
    // only with actually-outstanding receives (max 1024 x 4 KB per worker).
    struct UringState {
        struct TxOp {
            Connection* conn = nullptr;
            std::size_t off  = 0;
            std::size_t len  = 0;
        };

        io_uring              ring{};
        bool                  initialized     = false;
        bool                  accept_pending  = false;
        bool                  timeout_pending = false;
        static constexpr int  kSliceSize      = 4096;
        static constexpr int  kSliceCount     = 512;
        static constexpr int  kTxSliceSize    = 4096;
        static constexpr int  kTxSliceCount   = 256;
        static constexpr std::uint16_t kBgid  = 1;
        struct io_uring_buf_ring* buf_ring    = nullptr;
        bool                  multishot_recv  = false;
        std::uint8_t*         slices          = nullptr; // lazily-touched recv slab
        std::uint8_t*         tx_slices       = nullptr; // lazily-touched send slab
        int                   free_slices[kSliceCount]{};
        int                   free_count      = 0;
        int                   free_tx[kTxSliceCount]{};
        int                   free_tx_count   = 0;
        TxOp                  tx_ops[kTxSliceCount]{};
        struct __kernel_timespec timeout_ts{0, 50 * 1000 * 1000}; // 50 ms tick wakeup
        std::vector<Connection*> wait_recv; // FIFO queue of conns waiting for a free slice
        std::size_t              wait_head = 0;
        std::vector<int>         pending_accept_fds; // accepted fds parked while conn pool was full (FIFO)
        std::size_t              pending_accept_head = 0;

        ~UringState() noexcept {
            if (initialized) {
#if defined(IORING_RECV_MULTISHOT) && defined(IOSQE_BUFFER_SELECT)
                if (buf_ring) {
                    ::io_uring_free_buf_ring(&ring, buf_ring, kSliceCount, kBgid);
                    buf_ring = nullptr;
                }
#endif
                ::io_uring_queue_exit(&ring);
                initialized = false;
            }
            if (slices) {
                aligned_free_bytes(slices);
                slices = nullptr;
            }
            if (tx_slices) {
                aligned_free_bytes(tx_slices);
                tx_slices = nullptr;
            }
        }
    };
#endif

    struct alignas(kCacheLineSize) Worker {
        HttpServer*                               server = nullptr;
        std::size_t                               id     = 0;
        TcpSocket                                 listen_sock; // Per-worker SO_REUSEPORT socket on Linux
        EventLoop                                 loop;
        ObjectPool<Connection, alignof(Connection)> conn_pool;
        RawBuf<std::uint8_t>                      recv_buf;
        RawBuf<char>                              send_buf;
        ws::BroadcastHub                          ws_hub;
        std::string                               ws_reply_scratch;
        // Reuse moderate allocations and release exceptional peaks.
        std::string                               tx_scratch;
        static constexpr std::size_t kScratchLimit = 256 * 1024;
#if defined(CHTTP_MAX_PERFORMANCE) && CHTTP_MAX_PERFORMANCE
        static constexpr unsigned kRouteBits = 9;
        static constexpr std::size_t kPartialCacheBytes = 1024 * 1024;
        static constexpr std::size_t kFreeLimit = 128;
#else
        static constexpr unsigned kRouteBits = 6;
        static constexpr std::size_t kPartialCacheBytes = kScratchLimit;
        static constexpr std::size_t kFreeLimit = 64;
#endif
        // Worker-owned TLS scratch (lazily allocated on first TLS event:
        // 0 B / 0 RSS for plain HTTP workers, avoids 16 KB stack arrays on TLS).
        RawBuf<std::uint8_t>                      tls_plain;
        RawBuf<std::uint8_t>                      tls_enc;
        // Pooled split-request buffers + incremental parser states:
        // capacities are retained across requests instead of malloc/free
        // churn per split request.
        std::vector<std::string*>                 free_partial_bufs;
        std::vector<Http1Parser::IncrementalState*> free_inc_states;
        std::size_t                               cached_partial_capacity = 0;
        std::size_t                               partial_bytes = 0; // logical bytes in checked-out partial buffers
        Connection*                               conn_head = nullptr; // active connections (graceful drain on stop)

        [[nodiscard]] std::string* acquire_partial_buf() noexcept {
            if (!free_partial_bufs.empty()) {
                std::string* p = free_partial_bufs.back();
                free_partial_bufs.pop_back();
                cached_partial_capacity -= p->capacity();
                return p;
            }
            return new (std::nothrow) std::string();
        }
        void release_partial_buf(std::string* p) noexcept {
            if (!p) return;
            partial_bytes -= p->size();
            p->clear();
            if (free_partial_bufs.size() >= kFreeLimit ||
                p->capacity() > kPartialCacheBytes - cached_partial_capacity) {
                delete p;
            } else {
                cached_partial_capacity += p->capacity();
                free_partial_bufs.push_back(p);
            }
        }
        [[nodiscard]] Http1Parser::IncrementalState* acquire_inc_state() noexcept {
            if (!free_inc_states.empty()) {
                auto* s = free_inc_states.back();
                free_inc_states.pop_back();
                return s;
            }
            return new (std::nothrow) Http1Parser::IncrementalState();
        }
        void release_inc_state(Http1Parser::IncrementalState* s) noexcept {
            if (!s) return;
            s->reset();
            if (free_inc_states.size() < kFreeLimit) {
                free_inc_states.push_back(s);
            } else {
                delete s;
            }
        }

        std::atomic<int>                         listen_ready{0};
        std::thread                               thread;
        std::uint64_t                             now_ms       = 0; // Cached clock, refreshed every 64 polls / on timeout
        bool                                      accept_deferred = false; // pool was full at last accept drain; retry when a slot frees
        std::uint64_t                             last_date_ms = 0;
        std::int64_t                              date_sec_cached = -1; // DateCache sec, refreshed ~1/s (template sync)
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
        std::unique_ptr<UringState> uring;
        bool                   uring_mode = false;
        std::vector<Connection*> deferred; // closed conns with SQEs in flight (slot freed at last CQE)
#endif

        // Plain single-writer counters on the hot path (register/L1 plain
        // increments, no atomic RMW); published once per batch. Keep stats readers
        // off the cache lines containing private counters and routes.
        std::uint64_t reqs_plain = 0;
        std::uint64_t bytes_in_plain = 0;
        std::uint64_t bytes_out_plain = 0;
        std::uint64_t ws_in_plain = 0;
        std::uint64_t ws_out_plain = 0;

        alignas(kCacheLineSize) std::atomic<std::uint64_t> total_requests{0};
        std::atomic<std::uint64_t> total_bytes_in{0};
        std::atomic<std::uint64_t> total_bytes_out{0};
        std::atomic<std::uint64_t> active_conns{0};
        std::atomic<std::uint64_t> ws_messages_in{0};
        std::atomic<std::uint64_t> ws_messages_out{0};

        // Per-worker static-route cache: path (<=16 B) masked to exact length.
        struct RouteSlot {
            std::uint64_t      lo    = 0;
            std::uint64_t      hi    = 0;
            const RouteEntry*  entry = nullptr;
            std::uint8_t       len   = 0;
            HttpMethod         method = HttpMethod::UNKNOWN;
            bool               valid  = false;
        };
        RouteSlot route_cache[1u << kRouteBits];
        alignas(kCacheLineSize) RouteSlot last_route; // L0 1-entry cache: skips hash math on repeated/pipelined routes
        // Reusable per-worker request/response scratch (avoids ~4.9 KB stack
        // construction/destruction on every recv() and keeps them hot in L1).
        // Exact key for req_scratch views into recv_buf at offset zero.
        // Reuse only after comparing every byte of the validated GET.
        char get_key[128];
        std::size_t get_size = 0;
        const RouteEntry* get_entry = nullptr;
        HttpRequest req_scratch;
        Response    resp_scratch;
        RawBuf<char> writer_scratch; // allocated only on a direct writer overflow

        // Cached 200-response header template (prefix up to Content-Length
        // digits + suffix after them), synced strictly to DateCache::current_sec().
        struct HeaderTemplate {
            alignas(32) char prefix[160]{};
            std::size_t      prefix_len = 0;
            char             suffix[32]{};
            std::size_t      suffix_len = 0;
            // Complete cached header (prefix + digits + "\r\n\r\n") for repeated
            // body lengths: turns each hot response into 1 AVX2 copy + 1 body copy.
            alignas(32) char full_hdr[160]{};
            std::size_t      full_len      = 0;
            std::size_t      full_body_len = static_cast<std::size_t>(-1);
            std::int64_t     date_sec      = -1;
            std::uint8_t     writer_digits = 2;  // cached digit count for zero-memmove json_write (2 covers 10..99 B)
            std::uint8_t     extra_name_len = 0;
            bool             server_hdr     = false;

            // Only keep-alive suffixes with one previously validated field
            // qualify. Check the boundary as well as the exact bytes.
            [[nodiscard]] bool matches_extra(const Header& field) const noexcept {
                return extra_name_len == field.name.size() &&
                       suffix_len == 8 + field.name.size() + field.value.size() &&
                       std::string_view(suffix + 2, field.name.size()) == field.name &&
                       std::string_view(suffix + 4 + field.name.size(), field.value.size()) == field.value;
            }
        };
        HeaderTemplate templates[2][2]; // content type, keep-alive

        Worker(HttpServer* srv, std::size_t worker_id, const ServerConfig& cfg) noexcept
            : server(srv)
            , id(worker_id)
            , loop(cfg.max_conns + 16)
            , conn_pool(cfg.max_conns)
            , recv_buf(cfg.recv_buf_size, 64) // +64 B slack for zero-copy simdjson parse_padded()
            , send_buf(cfg.send_buf_size) {
            loop.set_spin_iters(cfg.epoll_spin_iters);
        }

        ~Worker() noexcept {
            for (auto* p : free_partial_bufs) delete p;
            for (auto* s : free_inc_states) delete s;
        }
    };

    static void on_accept_ev(chttp_socket_t fd, std::uint32_t events, void* ud) noexcept;
    static void on_client_ev(chttp_socket_t fd, std::uint32_t events, void* ud) noexcept;
    static void on_request_timeout(void*) noexcept;
    void arm_request_timer(Connection*, bool headers_done) noexcept;
    void cancel_request_timer(Connection*) noexcept;
    static void on_idle_timeout(void* ud) noexcept;
    static void on_ws_ping_timeout(void* ud) noexcept;

    void spawn_worker(Worker* w, bool own_listen_sock) noexcept;
    void refresh_time(Worker* w) noexcept;
    void serve_worker(Worker* w) noexcept;
    void arm_idle_timer(Worker* w, Connection* conn) noexcept;
    Connection* setup_accepted(Worker* w, TcpSocket client, bool& pool_exhausted) noexcept;
    void process_read_data(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    bool resume_tls(Connection* conn) noexcept;
    bool feed_tls(Connection* conn, const std::uint8_t* data, std::size_t len) noexcept;
    void conn_want_write(Connection* conn) noexcept;
    [[nodiscard]] std::size_t queued_tx_bytes(const Connection* conn) const noexcept {
        return conn->pending_tx ? conn->pending_tx->size() - conn->tx_offset : 0;
    }
    void reclaim_sent_prefix(Connection* conn) noexcept;
    void set_read_interest(Connection* conn, bool want_read) noexcept;
    void maybe_resume_read(Connection* conn) noexcept;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    bool init_uring(Worker* w) noexcept;
    void uring_loop(Worker* w) noexcept;
    void uring_submit_recv(Worker* w, Connection* conn) noexcept;
    bool uring_submit_send(Worker* w, Connection* conn, const void* data, std::size_t len) noexcept;
    void uring_submit_poll(Worker* w, Connection* conn) noexcept;
    void maybe_release_deferred(Worker* w, Connection* conn) noexcept;
#endif
    void handle_accept(Worker* w) noexcept;
    void handle_client_io(Connection* conn, std::uint32_t events) noexcept;
    void save_incomplete(Connection* conn, std::string_view view, std::size_t offset,
                         std::size_t consumed) noexcept;
    static void retry_body(Worker* w, std::size_t body_cap, std::size_t blen) noexcept;
    void process_http(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    void process_h2(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    void process_ws(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    bool send_large(Connection* conn, std::string_view header, std::string_view body) noexcept;
    bool write_or_queue(Connection* conn, const void* data, std::size_t len) noexcept;
    bool write_raw_or_queue(Connection* conn, const void* data, std::size_t len) noexcept;
    bool drain_tls_tx(Connection* conn) noexcept;
    void flush_pending(Connection* conn) noexcept;
    void close_conn(Connection* conn) noexcept;
    // Return the split-request buffer to the worker pool + release
    // incremental parser state (both no-ops when absent).
    void release_partial_rx(Connection* conn) noexcept;
    void reset_http_inc(Connection* conn) noexcept;
    void unlink_conn(Connection* conn) noexcept;
    // Graceful drain at worker exit: flush/close every active connection.
    void drain_worker_conns(Worker* w) noexcept;

    ServerConfig                         cfg_;
    Router                               router_;
    std::function<bool(const HttpRequest&)> ws_guard_;
    WsMessageHandler                     ws_handler_;
    std::string                          ws_path_;
    TlsContext                           tls_ctx_;
    bool                                 tls_enabled_ = false;
    TcpSocket                            listen_sock_;
    std::uint16_t                        bound_port_  = 0;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::atomic<bool>                    running_{false};
    std::atomic<bool>                    stop_requested_{false};
};

} // namespace chttp
