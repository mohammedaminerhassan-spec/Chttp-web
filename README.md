![ChttpWeb](docs/assets/chttpweb.svg)

# Chttp-web

Ultra-high-performance, ultra-low-RAM C++20 networking framework: thread-per-core
epoll reactor, zero-copy HTTP/1.1 + HTTP/2, WebSockets, TLS, and JSON — designed
for sub-microsecond hot paths and predictable, lazily-touched memory.

## WebSocket and JSON output

Use `WsClient::send_text_fragmented(text, chunk_bytes)` or
`send_binary_fragmented(bytes, chunk_bytes)` for one message split into
masked frames. These calls are synchronous. Set `ServerConfig::max_ws_message_size`
to bound incoming data across fragments. Zero inherits `max_body_size`.
Control frames have their own limit.

For repeatable JSON output, pass a stateless encoder to the response writer.
The server can retry with a larger buffer on overflow.

```cpp
static void health(chttp::json::JsonWriter& w) noexcept {
    w.begin_object();
    w.kv("ready", true);
    w.end_object();
}
// In a route handler with Response& res
// res.json_write(chttp::json::write_response<health>);
```

## Quickstart

```cpp
#include "chttp/chttp.hpp"
#include <csignal>
#include <thread>
#include <chrono>

using namespace chttp;

static volatile std::sig_atomic_t g_stop = 0;
static void on_signal(int) noexcept { g_stop = 1; }

int main() {
    ServerConfig cfg;
    cfg.host    = "127.0.0.1";
    cfg.port    = 8080;
    cfg.threads = std::thread::hardware_concurrency(); // thread-per-core

    HttpServer server(cfg);

    // Pre-dispatch middleware: add a header to every response, or
    // short-circuit by returning false.
    server.router().use([](const HttpRequest&, Response& res) {
        res.extra_headers.push_back(Header{"X-Powered-By", "Chttp"});
        return true;
    });

    server.router().get("/hello", [](const HttpRequest& req, Response& res) {
        // req.query is the raw query string without '?', e.g. "name=world".
        res.text(req.query.empty() ? "Hello, World!"
                                   : "Hello, " + std::string(req.query.substr(req.query.rfind('=') + 1)));
    });
    server.router().get("/users/:id", [](const HttpRequest& req, Response& res) {
        res.text("user " + std::string(req.param("id")));
    });
    server.router().post("/echo", [](const HttpRequest& req, Response& res) {
        res.json(req.body);
    });

    // Static files (GET/HEAD, MIME by extension, traversal-safe), cap 16 MB.
    server.router().serve_static("/static", "./public");

    // WebSocket echo (fragmented messages are reassembled automatically).
    server.on_websocket("/ws", [](ws::Opcode op, std::string_view payload,
                                  std::string& reply, ws::Opcode& reply_op) {
        (void)op;
        reply_op = ws::Opcode::Text;
        reply = "echo:" + std::string(payload);
    });

    // Graceful shutdown on SIGINT/SIGTERM:
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    if (!server.bind() || !server.start_async()) return 1;
    while (g_stop == 0) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server.stop();

    // Or simply: return server.run() ? 0 : 1;  // blocking, no signal handling
}
```

Client side (keep-alive HTTP/1.1 + HTTPS, connection reuse):

```cpp
HttpClient client(5000);
auto r = client.get("http://127.0.0.1:8080/hello?name=world");
if (r.ok) std::printf("%d %s\n", r.status_code, r.body.c_str());
auto p = client.post("http://127.0.0.1:8080/echo", "{\"a\":1}", "application/json");
```

### Streaming and asynchronous GET

`HttpClient::stream_get(url, sink)` follows the same redirect setting as `get`.
A sink receives borrowed views of 2xx response data and returns false to abort.
Only publish output after checking both `ok` and the final status code. A
truncated transfer can deliver a prefix before reporting failure. Set the
fourth constructor parameter to the desired wire limit in bytes (default
64 MiB, includes chunk framing). HTTP/1 streaming reads at most 16 KiB per
callback and caps incomplete chunk metadata at 64 KiB.

For concurrent HTTP/1.1 or HTTPS requests, attach one client to a caller-owned
Linux event loop. The following example counts bytes without storing the body.

```cpp
std::size_t bytes = 0;
chttp::EventLoop loop(256);
chttp::AsyncHttpClient downloads(loop, 128, 512u << 20);
auto id = downloads.get("http://127.0.0.1:8080/hello",
    [&](chttp::AsyncHttpClient::Error error, chttp::ClientResponse response) {
        if (error == chttp::AsyncHttpClient::Error::none && response.status_code == 200)
            std::printf("Received %zu bytes\n", bytes);
    },
    [&](std::string_view part) {
        bytes += part.size();
        return true;
    }, 30000);
if (!id) return 1;
while (downloads.active()) {
    if (loop.poll_once(10) < 0) return 1;
}
```

Use `post_json(url, body, done)` for JSON or
`request(method, url, body, content_type, done, sink, timeout_ms)` for GET,
HEAD, POST, PUT, PATCH, DELETE or OPTIONS. GET and HEAD require an empty body.
The client copies the body at submission. The wire limit also caps each upload
body independently. Only GET may retry after a stale pooled connection.
A transport failure on a write does not tell you whether the peer applied it.

Submit and call `cancel(id)` on the loop thread. An accepted request gets one
completion, including cancellation, timeout and shutdown. A rejected submission
returns zero. The default active limit is 256 with up to 16 idle sockets per
client. DNS runs on the shared resolver pool. The timeout covers DNS and I/O
at the loop's timer resolution. Keep callbacks short and nonthrowing, and keep
their captures alive through completion. Never destroy the client or recurse
into polling inside callbacks. Without a sink the client buffers the body.
Redirects are returned for the caller to handle.

### Optional HTTP/3 client

Enable `CHTTP_ENABLE_HTTP3=ON` with TLS, OpenSSL 3.5+ with QUIC, pkg-config
and libnghttp3 1.6+. Use `chttp::Http3Client{}.get(https_url, sink)` for an
explicit HTTP/3 GET with system certificate verification. This synchronous
API opens one QUIC connection per call. Run it outside the reactor. Its
default payload limit is 64 MiB. The 30-second deadline cannot interrupt
system DNS resolution or a running callback. The HTTP/3 option is client-only.

### Server TLS

For TLS 1.2 or 1.3 with ALPN, pass the certificate chain and private key
as PEM **file paths** before binding. Stop startup if setup fails.

```cpp
if (!server.enable_tls("certs/fullchain.pem", "certs/privkey.pem")) return 1;
```

Register routes and middleware before starting workers. The workers share
the router during request handling.

## Building a protocol on the network layer

Use C++20 and Linux. The standalone target builds TCP, UDP, DNS, timers,
memory primitives and the epoll reactor without compiling HTTP, TLS or JSON.

```sh
cmake -S . -B build-net -DCHTTP_NETWORK_ONLY=ON
cmake --build build-net --parallel
ctest --test-dir build-net --output-on-failure
```

In a parent CMake project, add this repository with `add_subdirectory`,
link your target to `chttp::net` and include `<chttp/net.hpp>`. Applications
using the full `chttp` target already have these APIs. Rebuild consumers
after upgrading because the layout of EventLoop has changed.

```cpp
#include <chttp/net.hpp>
#include <thread>

int main() {
    chttp::EventLoop loop;
    std::thread worker([&] { loop.run(); });
    bool queued = loop.post([](void* context) noexcept {
        auto& owner = *static_cast<chttp::EventLoop*>(context);
        // Register sockets or schedule timers here on the owning thread.
        owner.stop();
    }, &loop);
    if (!queued) {
        while (!loop.is_running()) std::this_thread::yield();
        loop.stop();
    }
    worker.join();
    return queued ? 0 : 1;
}
```

- One thread owns polling, socket registration and timer operations.
  Other threads can call `post` and `stop`. Keep the loop and callback
  context alive through dispatch. Join all producers before destruction.
- `post` queues a function pointer and context. It returns false for a null
  callback, unavailable wakeup or a full queue (4096 pending callbacks).
  An eventfd wakes the owner once per batch. Callbacks run in FIFO order
  outside the queue lock. A callback can enqueue more work for another poll.
  To drain accepted work, stop producers and enqueue a final stop callback.
- Watch nonblocking descriptors with `add`. Keep the returned handle for
  `modify_handle` and `remove_handle`. Drain edge-triggered reads until
  `WouldBlock`. Remove the registration before closing the descriptor.
- `TcpSocket::sendv_some` and `recvv_some` take a span of Linux iovec
  descriptors. A successful call can transfer only part of the data.
  Advance by the returned byte count and retain unsent data for the next
  writable event.

HTTP/1 now compacts complete chunks in the receive buffer. The legacy
`ServerConfig::arena_size` field remains for source compatibility and has
no effect on this path. A direct JSON writer can be called again if it
outgrows its first buffer. Keep it idempotent and keep its context alive
until serialization completes. The fallback stops at 64 MiB and reports
HTTP 500 if the body still does not fit.

## Features

- **Core Memory**: cache-line aligned `Arena` bump allocator, intrusive `ObjectPool`
  and `SlabPool` with lazy allocation of fresh slots, `FixedVector` /
  `SmallVector`, power-of-2 `RingBuffer`, wait-free `SpscQueue`, O(1) hashed
  `TimerWheel`, 1-second `DateCache`.
- **Event Loop**: Linux `epoll` (edge-triggered + generation-checked handle dispatch,
  spin-before-block after busy polls) as default, with an opt-in `io_uring`
  backend (`ServerConfig::use_io_uring`, batched receives across connections,
  fallback to epoll). Linux only, with per-worker `SO_REUSEPORT` sockets
  and optional CPU pinning.
- **Routing**: O(1) hash map for static routes (per-worker word-key cache on the
  hot path) + segment trie for `:param` / `*wildcard` routes. Captureless
  handlers dispatch through a raw function pointer (no `std::function` erasure);
  capturing handlers keep full `std::function` semantics.
- **Middleware**: `router().use(...)` pre-dispatch chain (header injection,
  auth short-circuit, logging) running before the handler, 404s included.
- **Static Files**: `router().serve_static(prefix, root)` — GET/HEAD, MIME by
  extension, canonical-path traversal/symlink protection, size cap.
- **HTTP/1.1**: zero-copy SIMD (AVX2/SSE2 with a scalar fallback) parser with smuggling/flood/
  overflow guards, single-pass request-line scan, and a zero-allocation builder
  with per-worker response templates. Body-size/header-size/idle-timeout DoS caps.
- **HTTP/2 & TLS**: OpenSSL TLS 1.2/1.3 Memory BIOs with ALPN (`h2`, `http/1.1`),
  RFC 9113 framing session, RFC 7541 HPACK codec with canonical Huffman decoding.
- **WebSocket**: RFC 6455 handshake (built-in SHA-1 + Base64), fragmented-message
  reassembly, server ping keepalive (`ws_ping_interval_ms`, closes peers that
  never pong), AVX2/SSE2 payload XOR masking, `simdjson::validate_utf8`,
  `BroadcastHub` (encode-once fan-out), and a matching `WsClient`.
- **HTTP Client**: keep-alive HTTP/1.1 + HTTPS client with TLS verification.
- **JSON**: `simdjson` On-Demand parser, zero-allocation `JsonWriter`
  (SIMD escape scan), and a `yyjson` RAII wrapper with fixed pool allocators.
- **Connection memory** uses shared per-worker buffers and allocates pending
  writes, partial reads, WebSocket fragments, TLS and HTTP/2 state as needed.
  Check `server.stats().conn_struct_size` for the inline size in your build.
  The figure excludes socket buffers and dynamically allocated storage.

## Build & Test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release   # GCC or Clang
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/chttp_bench
```

Options: `CHTTP_ENABLE_TLS` (OpenSSL, default ON), `CHTTP_BUILD_TESTS`,
`CHTTP_BUILD_BENCHMARKS`, `CHTTP_NATIVE_ARCH` (x86-64-v3 baseline +
`-mtune=native`; bare `-march=native` on other arches),
`CHTTP_ENABLE_LTO` (Release link-time optimization, default ON).

### Balanced and performance builds

The default `-DCHTTP_MAX_PERFORMANCE=OFF` keeps worker caches compact.
Use `-DCHTTP_MAX_PERFORMANCE=ON` for larger reuse pools, a larger short-route
cache and epoll prefetch. TLS is an independent choice. See the
[profile guide and measurements](docs/performance/PROFILES.md) for the
static musl toolchain, memory usage and CPU placement tests on GitHub Actions.

## Benchmark Arena (GitHub Actions)

The Linux workflow tests Chttp-web and attempts to build uWebSockets,
Cinatra, Actix-web, monoio, gnet and http.zig. It first tries a static musl
build of Chttp-web with Zig, then falls back to Clang with profile-guided
optimization when a profile is available. The arena uses plain HTTP with
epoll for Chttp-web.

The workflow runs `wrk` for plaintext, 16-request pipelines and JSON.
The summary reports idle RSS and the highest RSS sampled every 50 ms.
Shorter spikes can be missed. Check the raw artifact for failed requests
and compare runs on the same machine with the same concurrency.

## License

MIT License — see [LICENSE](LICENSE).
