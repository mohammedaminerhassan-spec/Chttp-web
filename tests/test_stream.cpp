#include "chttp/http/async_client.hpp"
#include "chttp/http/http_server.hpp"
#include "../src/http/response_reader.hpp"

#include <cstdlib>
#include <cstdio>
#include <netinet/in.h>

using namespace chttp;
using Error = AsyncHttpClient::Error;

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::abort(); } } while (false)

static void framing() {
    const std::string headers =
        "HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::string wire = headers + "4;tag=x\r\nabcd\r\n2\r\nef\r\n0\r\nX-Done: yes\r\n\r\n";
    for (std::size_t cut = 1; cut < wire.size(); ++cut) {
        detail::ResponseReader reader(1024);
        std::string received;
        BodySink sink = [&](auto data) { received.append(data); return true; };
        REQUIRE(reader.feed(std::string_view(wire).substr(0, cut), sink) == ParseResult::Incomplete);
        REQUIRE(reader.feed(std::string_view(wire).substr(cut), sink) == ParseResult::Complete);
        REQUIRE(received == "abcdef" && reader.response.body.empty() && reader.reusable);
    }
    detail::ResponseReader truncated(1000);
    REQUIRE(truncated.feed(headers + "5\r\nabc", {}) == ParseResult::Incomplete);
    REQUIRE(truncated.eof() == ParseResult::Error);
    detail::ResponseReader malformed(1000);
    REQUIRE(malformed.feed(headers + "0\r\nbad\r\n\r\n", {}) == ParseResult::Error);
    detail::ResponseReader limited(4);
    REQUIRE(limited.feed("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n", {}) == ParseResult::Error);
    detail::ResponseReader closing(128);
    REQUIRE(closing.feed("HTTP/1.0 200 OK\r\n\r\nbody", {}) == ParseResult::Incomplete);
    REQUIRE(closing.eof() == ParseResult::Complete);
    REQUIRE(!closing.reusable && closing.response.body == "body");
}

int main() {
    framing();
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    const std::string large(1024 * 1024, 'x');
    HttpServer server(cfg);
    server.router().post("/echo", [](const HttpRequest& q, Response& r) {
        if (q.get_header("Content-Type") == "application/json") r.json(q.body);
        else r.text(q.body);
    });
    server.router().get("/big", [&](const HttpRequest&, Response& r) { r.text(large); });
    server.router().get("/ok", [](const HttpRequest&, Response& r) { r.text("done"); });
    server.router().get("/redirect", [](const HttpRequest&, Response& r) {
        r.text("ignored", 302);
        r.extra_headers.push_back({"Location", "/ok"});
    });
    REQUIRE(server.bind() && server.start_async());
    auto base = "http://127.0.0.1:" + std::to_string(server.bound_port());
    HttpClient sync(5000, true, true);
    std::size_t total = 0;
    BodySink collect = [&](std::string_view part) {
        REQUIRE(part.size() <= 16384 && part.find_first_not_of('x') == part.npos);
        total += part.size();
        return true;
    };
    auto result = sync.stream_get(base + "/big", collect);
    REQUIRE(result.ok && result.body.empty() && total == large.size());
    REQUIRE(!sync.stream_get(base + "/big", [](auto) { return false; }).ok);
    std::string text;
    REQUIRE(sync.stream_get(base + "/redirect", [&](auto s) { text.append(s); return true; }).ok);
    REQUIRE(text == "done");

    // A listening socket that never accepts simulates a stalled origin.
    auto silent = TcpSocket::listen_tcp("127.0.0.1", 0);
    sockaddr_in address{};
    socklen_t len = sizeof(address);
    REQUIRE(::getsockname(silent.native_handle(), reinterpret_cast<sockaddr*>(&address), &len) == 0);
    auto stalled = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/";
    EventLoop loop(32);
    AsyncHttpClient async(loop, 3);
    int completed = 0;
    total = 0;
    REQUIRE(async.get(stalled, [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::timeout && !r.ok);
        ++completed;
    }, {}, 500));
    REQUIRE(async.get(base + "/big", [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::none && r.ok && r.body.empty() && total == large.size());
        ++completed;
    }, collect));
    REQUIRE(async.get(base + "/ok", [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::none && r.ok && r.body == "done");
        REQUIRE(completed < 2);
        ++completed;
    }));
    REQUIRE(!async.get(base, [](Error, ClientResponse) { std::abort(); }));
    auto drain = [&] {
        const auto end = steady_now_ms() + 5000;
        while (async.active() && steady_now_ms() < end) REQUIRE(loop.poll_once(10) >= 0);
        REQUIRE(!async.active());
    };
    drain();
    REQUIRE(completed == 3);
    auto cancelled = async.get(stalled, [&](Error e, ClientResponse) {
        REQUIRE(e == Error::cancelled);
        ++completed;
    });
    REQUIRE(cancelled && async.cancel(cancelled) && !async.cancel(cancelled));
    REQUIRE(async.get(base + "/big", [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::sink && !r.ok);
        ++completed;
    }, [](auto) { return false; }));
    drain();
    REQUIRE(completed == 5);
    std::size_t parts = 0;
    AsyncHttpClient::Id partial = 0;
    partial = async.get(base + "/big", [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::cancelled && !r.ok);
        ++completed;
    }, [&](std::string_view) {
        ++parts;
        REQUIRE(async.cancel(partial));
        return true;
    });
    REQUIRE(partial);
    drain();
    REQUIRE(completed == 6 && parts == 1);
    auto reject = [](Error, ClientResponse) { std::abort(); };
    REQUIRE(!async.request(HttpMethod::POST, base, "body", "text/plain\r\nX: 1", reject));
    REQUIRE(!async.request(HttpMethod::HEAD, base, "body", {}, reject));
    REQUIRE(async.post_json(base + "/echo", std::string(R"({"n":42})"), [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::none && r.ok && r.body == R"({"n":42})" && r.content_type == "application/json");
        ++completed;
    }));
    drain();
    REQUIRE(async.request(HttpMethod::HEAD, base + "/ok", {}, {}, [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::none && r.ok && r.body.empty());
        ++completed;
    }));
    drain();
    std::string block(300000, 'b');
    block[42] = '\0';
    REQUIRE(async.request(HttpMethod::POST, base + "/echo", block, "application/octet-stream",
                          [&](Error e, ClientResponse r) {
        REQUIRE(e == Error::none && r.ok && r.body == block);
        ++completed;
    }));
    drain();
    REQUIRE(completed == 9);
    server.stop();
}
