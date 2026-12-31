#include "chttp/chttp.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace chttp;

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #expr); \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

static void test_security() {
#if defined(CHTTP_ENABLE_SECURITY) && CHTTP_ENABLE_SECURITY
    // SipHash-2-4 official reference vector (key 00..0f, msg "")
    const std::uint64_t k0 = UINT64_C(0x0706050403020100);
    const std::uint64_t k1 = UINT64_C(0x0f0e0d0c0b0a0908);
    CHECK(security::siphash_2_4("", k0, k1) == UINT64_C(0x726fdb47dd0e0e31));
    CHECK(security::siphash_2_4("hello") != security::siphash_2_4("hellp"));

    // Token bucket limiter
    security::TokenBucketLimiter limiter(1000.0, 2);
    const std::int64_t t0 = security::TokenBucketLimiter::steady_now_ns();
    CHECK(limiter.allow_at(t0, 1));
    CHECK(limiter.allow_at(t0, 1));
    CHECK(!limiter.allow_at(t0, 1));
    CHECK(limiter.retry_after_ns(t0, 1) > 0);
    CHECK(limiter.allow_at(t0 + 2'000'000LL, 1));

    // Per-IP connection limiter (bounded + release)
    security::IpConnLimiter ip(2, 32);
    CHECK(ip.try_acquire("127.0.0.1"));
    CHECK(ip.try_acquire("127.0.0.1"));
    CHECK(!ip.try_acquire("127.0.0.1"));
    CHECK(ip.current("127.0.0.1") == 2);
    ip.release("127.0.0.1");
    CHECK(ip.current("127.0.0.1") == 1);
    ip.release("127.0.0.1");
    CHECK(ip.tracked_ips() == 0);
#endif
}

static void test_ws_pubsub() {
#if defined(CHTTP_ENABLE_WS_PUBSUB) && CHTTP_ENABLE_WS_PUBSUB
    ws::TopicTree tree;
    CHECK(tree.subscribe(1, "chat/room1"));
    CHECK(tree.subscribe(1, "chat/+"));
    CHECK(tree.subscribe(2, "chat/#"));
    CHECK(!tree.subscribe(3, "chat/#/bad"));
    CHECK(!tree.subscribe(3, "chat/foo+"));

    std::vector<ws::TopicTree::SubscriberId> got;
    const std::size_t n = tree.publish("chat/room1", "hi", [&](auto id, std::string_view p) {
        CHECK(p == "hi");
        got.push_back(id);
    });
    // Subscriber 1 matches both exact and '+' but must be notified once.
    CHECK(n == 2 && got.size() == 2);

    tree.unsubscribe_all(1);
    CHECK(tree.subscriber_count() == 1);
    tree.unsubscribe_all(2);
    CHECK(tree.topic_count() == 0);
#endif

    // WebSocket close code & negotiation helpers
    std::uint8_t close_buf[128]{};
    const std::size_t clen = ws::build_close_payload(ws::CloseCode::Normal, "bye", close_buf, sizeof(close_buf));
    CHECK(clen == 5);
    std::uint16_t code = 0;
    std::string_view reason;
    CHECK(ws::parse_close_payload({reinterpret_cast<const char*>(close_buf), clen}, code, reason));
    CHECK(code == 1000 && reason == "bye");
    CHECK(ws::build_close_payload(ws::CloseCode::AbnormalClosure, "", close_buf, sizeof(close_buf)) == 0);

    const std::array<std::string_view, 2> origins = {"https://example.com", "https://app.example.com"};
    CHECK(ws::check_ws_origin("https://EXAMPLE.com", origins));
    CHECK(!ws::check_ws_origin("https://evil.com", origins));

    const std::array<std::string_view, 2> protos = {"chat", "superchat"};
    CHECK(ws::select_ws_subprotocol("graphql, superchat, chat", protos) == "superchat");
    CHECK(ws::select_ws_subprotocol("unknown", protos).empty());

#if defined(CHTTP_ENABLE_COMPRESSION) && CHTTP_ENABLE_COMPRESSION
    const std::string ws_in(1024, 'Z');
    std::string ws_comp, ws_out;
    CHECK(ws::deflate_ws_message(ws_in, ws_comp, 1));
    CHECK(ws_comp.size() < ws_in.size());
    CHECK(ws::inflate_ws_message(ws_comp, ws_out, 4096));
    CHECK(ws_out == ws_in);
    CHECK(!ws::inflate_ws_message(ws_comp, ws_out, 64));
#endif
}

static void test_http_utils() {
#if defined(CHTTP_ENABLE_HTTP_UTILS) && CHTTP_ENABLE_HTTP_UTILS
    const std::string enc = http::url_encode("hello world/a?b=1&c=2");
    CHECK(enc == "hello%20world%2Fa%3Fb%3D1%26c%3D2");
    std::string dec;
    CHECK(http::url_decode("hello+world%21", dec));
    CHECK(dec == "hello world!");
    CHECK(!http::url_decode("bad%2", dec));
    CHECK(!http::url_decode("bad%ZZ", dec));

    // Cookie parsing + CRLF injection guard
    CHECK(http::get_cookie("a=1; sid=\"xyz\"; b=2", "sid") == "xyz");
    const std::string sc = http::build_set_cookie("sid", "abc123");
    CHECK(sc.find("sid=abc123") == 0);
    CHECK(sc.find("HttpOnly") != std::string::npos);
    CHECK(sc.find("Secure") != std::string::npos);
    CHECK(http::build_set_cookie("sid", "evil\r\nSet-Cookie: x=1").empty());

    // Multipart parsing
    const std::string_view ct = "multipart/form-data; boundary=BOUND";
    const std::string_view b = http::multipart_boundary(ct);
    CHECK(b == "BOUND");
    const std::string_view body =
        "--BOUND\r\n"
        "Content-Disposition: form-data; name=\"field1\"\r\n\r\n"
        "value1\r\n"
        "--BOUND\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"a.txt\"\r\n"
        "Content-Type: text/plain\r\n\r\n"
        "hello\r\n"
        "--BOUND--\r\n";
    int count = 0;
    const bool ok = http::parse_multipart(body, b, [&](const http::MultipartPart& p) {
        if (count == 0) { CHECK(p.name == "field1" && p.data == "value1"); }
        if (count == 1) { CHECK(p.name == "file" && p.filename == "a.txt" && p.data == "hello"); }
        ++count;
    });
    CHECK(ok && count == 2);
#endif
}

static void test_json_extra() {
#if defined(CHTTP_ENABLE_JSON_EXTRA) && CHTTP_ENABLE_JSON_EXTRA
    std::array<char, 256> buf{};
    std::optional<std::int64_t> none;
    std::optional<std::int64_t> some = 42;
    const std::string_view out = json::encode_stack(buf, [&](json::JsonWriter& w) {
        w.begin_object();
        json::kv_optional(w, "skip", none);
        json::kv_optional(w, "num", some);
        json::kv_null(w, "empty");
        w.end_object();
    });
    CHECK(out == "{\"num\":42,\"empty\":null}");

    std::array<char, 128> ebuf{};
    const std::string_view err = json::encode_stack(ebuf, [](json::JsonWriter& w) {
        json::write_error(w, "rate_limited", 429);
    });
    CHECK(err == "{\"error\":\"rate_limited\",\"code\":429}");
#endif
}

static void test_compression() {
#if defined(CHTTP_ENABLE_COMPRESSION) && CHTTP_ENABLE_COMPRESSION
    const std::string input(4096, 'A');
    std::string gz, plain;
    CHECK(http::gzip_compress(input, gz, 1));
    CHECK(gz.size() < input.size());
    CHECK(http::gzip_decompress(gz, plain, 8192));
    CHECK(plain == input);
    // Zip-bomb cap check
    CHECK(!http::gzip_decompress(gz, plain, 128));
#endif
}

int main() {
    test_security();
    test_ws_pubsub();
    test_http_utils();
    test_json_extra();
    test_compression();
    std::puts("All extension tests passed");
    return 0;
}
