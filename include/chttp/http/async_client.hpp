#pragma once
#include <utility>
#include "chttp/core/event_loop.hpp"
#include "chttp/http/http_client.hpp"

namespace chttp {

// One client per loop. Submit, cancel, and destroy on its owner thread.
// The loop must outlive the client. Callbacks run inline on that loop and
// must not block, throw, poll recursively or destroy the client.
class AsyncHttpClient {
public:
    using Id = std::uint64_t;
    enum class Error { none, cancelled, timeout, dns, connect, tls, transport, response, sink };
    using Completion = std::function<void(Error, ClientResponse)>;

    explicit AsyncHttpClient(EventLoop& loop, std::size_t max_active = 256,
                             std::size_t max_wire_bytes = 64u << 20);
    ~AsyncHttpClient();
    AsyncHttpClient(const AsyncHttpClient&) = delete;
    AsyncHttpClient& operator=(const AsyncHttpClient&) = delete;

    // Zero means rejected, with no completion. Each accepted request completes
    // once, including shutdown. Redirects are returned to the caller.
    [[nodiscard]] Id get(std::string_view url, Completion done, BodySink sink = {},
                         std::uint32_t timeout_ms = 30000);
    // Body is copied before returning. Only GET may retry on stale keep-alive.
    [[nodiscard]] Id request(HttpMethod method, std::string_view url, std::string_view body,
                             std::string_view content_type, Completion done, BodySink sink = {},
                             std::uint32_t timeout_ms = 30000);
    [[nodiscard]] Id post_json(std::string_view url, std::string_view json, Completion done,
                               BodySink sink = {}, std::uint32_t timeout_ms = 30000) {
        return request(HttpMethod::POST, url, json, "application/json",
                       std::move(done), std::move(sink), timeout_ms);
    }
    [[nodiscard]] bool cancel(Id id);
    [[nodiscard]] std::size_t active() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chttp
