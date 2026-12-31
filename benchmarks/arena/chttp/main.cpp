#include "chttp/chttp.hpp"

#include <csignal>
#include <cstdlib>
#include <thread>
#if defined(__GLIBC__)
  #include <malloc.h>
#endif

using namespace chttp;

namespace {
HttpServer* g_server = nullptr;
void on_stop_signal(int) noexcept {
    if (g_server) g_server->request_stop();
}
} // namespace

int main() {
#if defined(__GLIBC__)
    // Single malloc arena avoids per-thread arena RSS overhead on Linux glibc.
    ::mallopt(M_ARENA_MAX, 1);
#endif

    ServerConfig cfg;
    cfg.host = std::getenv("BIND_ALL") ? "0.0.0.0" : "127.0.0.1";
    cfg.port = 8080;
    cfg.threads = std::thread::hardware_concurrency();
    if (cfg.threads == 0) cfg.threads = 1;
    cfg.backlog = 4096;
    cfg.max_conns = 512;       // 2048 total across 4 workers (8x CONNS=256)
    cfg.recv_buf_size = 65536; // 64 KB shared per worker (+5.4% pipelining, 0 extra RSS)
    cfg.send_buf_size = 65536; // 64 KB shared cork buffer per worker
    cfg.pin_threads = false;   // Allow Linux scheduler to avoid wrk cores on shared 4-core host
    // Opt in to the Server and Date headers required by TechEmpower.
    cfg.send_date_header = std::getenv("HTTP_HEADERS") != nullptr;

    if (std::getenv("BIND_ALL")) cfg.max_conns = 16384;
    if (const char* p = std::getenv("PORT")) {
        cfg.port = static_cast<std::uint16_t>(std::atoi(p));
    }
    if (const char* t = std::getenv("THREADS")) {
        int tv = std::atoi(t);
        if (tv > 0) cfg.threads = static_cast<std::size_t>(tv);
    }
    if (const char* u = std::getenv("USE_IO_URING")) {
        cfg.use_io_uring = (std::atoi(u) != 0);
    }
    if (const char* sq = std::getenv("URING_SQPOLL")) {
        cfg.uring_sqpoll = (std::atoi(sq) != 0);
    }
    if (const char* rb = std::getenv("RECV_BUF")) {
        int rv = std::atoi(rb);
        if (rv >= 4096) cfg.recv_buf_size = static_cast<std::size_t>(rv);
    }
    if (const char* sb = std::getenv("SEND_BUF")) {
        int sv = std::atoi(sb);
        if (sv >= 4096) cfg.send_buf_size = static_cast<std::size_t>(sv);
    }
    if (const char* sp = std::getenv("SPIN_ITERS")) {
        int sv = std::atoi(sp);
        if (sv >= 0) cfg.epoll_spin_iters = sv;
    }
    if (const char* pt = std::getenv("PIN_THREADS")) {
        cfg.pin_threads = (std::atoi(pt) != 0);
    }

    // Older versions use the middleware fallback for identical wire headers.
    const bool native_header = [](auto& options) {
        if constexpr (requires { options.send_server_header; }) {
            options.send_server_header = options.send_date_header;
            return true;
        }
        return false;
    }(cfg);
    HttpServer server(cfg);
    if (std::getenv("API_WORKLOAD")) {
        server.router().get("/large", [](const HttpRequest&, Response& res) {
            res.json_write([](void*, char* dst, std::size_t cap, std::size_t& len) noexcept {
                static const std::string payload(100000, 'a');
                json::JsonWriter writer(dst, cap);
                writer.begin_object();
                writer.key_raw("data");
                writer.val_string_raw(payload);
                writer.end_object();
                len = writer.overflow() ? cap + 1 : writer.size();
            });
        });
        server.router().post("/api/:id", [](const HttpRequest& req, Response& res) {
            auto doc = json::Parser::thread_local_instance().parse(req.body);
            std::uint64_t id = 0;
            if (doc["id"].get(id) != simdjson::SUCCESS || id != 123 || req.param("id") != "123") {
                res.text("invalid payload", 400);
                return;
            }
            res.json(req.body);
        });
    }

    if (cfg.send_date_header && !native_header) {
        server.router().use([](const HttpRequest&, Response& res) {
            res.extra_headers.push_back({"Server", "Chttp"});
            return true;
        });
    }
    // Optional route distribution with equal-length keys, common prefix
    // and common suffix. Keep the normal arena configuration unchanged.
    if (std::getenv("ROUTE_SET")) {
        for (int i = 1000; i < 1512; ++i) {
            auto id = std::to_string(i);
            server.router().get(std::getenv("SHORT_ROUTES") ? "/r/" + id : "/api/v1/" + id + "/summary",
                [id](const HttpRequest&, Response& res) { res.text(id); });
        }
    }
    server.router().get("/plaintext", [](const HttpRequest&, Response& res) {
        res.text("Hello, World!");
    });

    server.router().get("/json", [](const HttpRequest&, Response& res) {
        res.json_write([](void*, char* dst, std::size_t cap, std::size_t& out_len) noexcept {
            json::JsonWriter w(dst, cap);
            w.begin_object();
            struct Message { std::string_view message; };
            const Message payload{"Hello, World!"};
            w.kv("message", payload.message);
            w.end_object();
            out_len = w.overflow() ? cap + 1 : w.size();
        });
    });

    // Run worker 0 directly on the main thread (4 threads total instead of 5):
    // drops an entire pthread stack/TCB/arena and removes 50ms sleep wakeups.
    // request_stop() is lock-free / async-signal-safe and drains gracefully
    // so PGO profile data flushes cleanly on SIGTERM.
    g_server = &server;
    std::signal(SIGINT, on_stop_signal);
    std::signal(SIGTERM, on_stop_signal);
    const bool ok = server.run();
    g_server = nullptr;
    return ok ? 0 : 1;
}
