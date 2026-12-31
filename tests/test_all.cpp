#include "chttp/chttp.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>
#include <limits>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using namespace chttp;

static void test_arena_and_pool() {
    Arena arena(1024);
    void* p1 = arena.alloc(64, 16);
    void* p2 = arena.alloc(128, 64);
    CHECK(p1 != nullptr && p2 != nullptr);
    CHECK((reinterpret_cast<std::uintptr_t>(p2) & 63u) == 0);
    CHECK(!arena.has_overflow());
    CHECK(arena.alloc(8, 3) == nullptr);
    CHECK(align_up(9, 3) == 0);
    CHECK(align_up((std::numeric_limits<std::size_t>::max)() - 3, 8) == 0);
    CHECK(aligned_alloc_bytes(32, 3) == nullptr);

    SlabPool small_slab(32, 4, 64);
    CHECK(small_slab.capacity() == 4);
    void* slab_block = small_slab.alloc();
    CHECK(slab_block != nullptr && small_slab.active() == 1);
    small_slab.free(slab_block);
    CHECK(small_slab.active() == 0);
    CHECK(small_slab.alloc() == slab_block);
    void* second = small_slab.alloc();
    void* third = small_slab.alloc();
    void* fourth = small_slab.alloc();
    CHECK(second && third && fourth && small_slab.active() == 4);
    CHECK(small_slab.alloc() == nullptr);
    small_slab.free(third);
    CHECK(small_slab.alloc() == third);
    SlabPool invalid_slab(32, 4, 3);
    CHECK(invalid_slab.capacity() == 0 && invalid_slab.alloc() == nullptr);
    SlabPool overflow_slab((std::numeric_limits<std::size_t>::max)() / 2, 3, 64);
    CHECK(overflow_slab.capacity() == 0 && overflow_slab.alloc() == nullptr);

    {
        ArenaScope scope(arena);
        char* tmp = arena.alloc_chars(200);
        CHECK(tmp != nullptr);
        CHECK(arena.used() > 192);
    }
    arena.reset();
    CHECK(arena.used() == 0);

    // Overflow test
    void* big = arena.alloc(4096, 64);
    CHECK(big != nullptr);
    CHECK(arena.has_overflow());
    arena.reset();
    CHECK(!arena.has_overflow());
    CHECK(arena.used() == 0);

    // ObjectPool test
    struct Item { int x; int y; };
    ObjectPool<Item> pool(8);
    CHECK(pool.capacity() == 8);
    CHECK(pool.available() == 8);
    Item* a = pool.acquire(Item{10, 20});
    Item* b = pool.acquire(Item{30, 40});
    CHECK(a && b && a->x == 10 && b->y == 40);
    CHECK(pool.active() == 2);
    CHECK(pool.owns(a) && pool.index_of(a) == 0);
    CHECK(pool.at_index(8) == nullptr);
    CHECK(!pool.owns(nullptr) && !pool.owns(reinterpret_cast<void*>(1)));
    Item foreign{};
    pool.release(&foreign);
    CHECK(pool.active() == 2);
    pool.release(a);
    pool.release(b);
    CHECK(pool.active() == 0);
    CHECK(pool.available() == 8);
}

static void test_ring_and_spsc() {
    RingBuffer rb(128);
    CHECK(rb.capacity() == 128);
    std::string_view msg = "Hello, Chttp Zero-Copy RingBuffer!";
    CHECK(rb.write(msg) == msg.size());
    CHECK(rb.readable() == msg.size());
    const std::size_t before_invalid_commit = rb.readable();
    rb.commit_write(rb.writable() + 1);
    CHECK(rb.readable() == before_invalid_commit);
    CHECK(rb.write(nullptr, 1) == 0);
    CHECK(rb.read(nullptr, 1) == 0);
    rb.consume(rb.readable() + 1);
    CHECK(rb.readable() == before_invalid_commit);

    RingBuffer invalid_ring((std::numeric_limits<std::size_t>::max)());
    CHECK(invalid_ring.capacity() == 0);
    CHECK(invalid_ring.writable() == 0);
    CHECK(invalid_ring.write("x", 1) == 0);

    char out[64]{};
    CHECK(rb.read(out, 10) == 10);
    CHECK(std::string_view(out, 10) == "Hello, Cht");

    // Wrap around test (24 bytes left + 100 bytes = 124 <= 128 capacity)
    std::string pad(100, 'X');
    CHECK(rb.write(pad) == pad.size());
    rb.linearize();
    CHECK(rb.readable() == (msg.size() - 10) + pad.size());

    SpscQueue<int, 16> q;
    for (int i = 0; i < 15; ++i) CHECK(q.push(i));
    CHECK(!q.push(999)); // full
    for (int i = 0; i < 15; ++i) {
        int v = -1;
        CHECK(q.pop(v) && v == i);
    }
    CHECK(q.empty());

    struct alignas(64) OverAlignedValue { std::uint64_t value = 0; };
    SmallVector<OverAlignedValue, 1> over_aligned;
    over_aligned.emplace_back().value = 11;
    over_aligned.emplace_back().value = 22; // forces heap growth
    CHECK(reinterpret_cast<std::uintptr_t>(over_aligned.data()) % alignof(OverAlignedValue) == 0);
    CHECK(over_aligned[0].value == 11 && over_aligned[1].value == 22);

    SmallVector<std::string, 1> strings;
    strings.emplace_back("first");
    strings.push_back(strings[0]); // inline -> heap
    strings.emplace_back(strings[1]); // heap -> heap
    CHECK(strings[0] == "first" && strings[1] == "first" && strings[2] == "first");

    SmallVector<char, 1> chars;
    chars.push_back('a');
    chars.push_back('b');
    CHECK(chars.size() == 2 && chars[0] == 'a' && chars[1] == 'b');
}

static void test_http1_parser_and_builder() {
    char no_content[256];
    Http1Builder builder_no_content(no_content, sizeof(no_content));
    for (const auto code : {100, 204, 304}) {
        auto wire = builder_no_content.build_response(code, "text/plain", "example", true);
        CHECK(wire.ends_with("\r\n\r\n"));
        CHECK(wire.find("Content-Length:") == std::string_view::npos);
        CHECK(wire.find("example") == std::string_view::npos);
    }

    constexpr std::string_view raw_req =
        "POST /api/users?role=admin HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 15\r\n"
        "Connection: keep-alive\r\n"
        "\r\n"
        "{\"name\":\"test\"}";

    HttpRequest req;
    std::size_t consumed = 0;
    consumed = 1;
    CHECK(Http1Parser::parse_request(std::string_view{}, req, consumed) == ParseResult::Incomplete);
    CHECK(consumed == 0);
    CHECK(Http1Parser::parse_request(raw_req, req, consumed) == ParseResult::Complete);
    CHECK(consumed == raw_req.size());
    CHECK(req.method == HttpMethod::POST);
    CHECK(req.path == "/api/users");
    CHECK(req.query == "role=admin");
    CHECK(req.keep_alive);
    CHECK(req.content_length == 15);
    CHECK(req.body == "{\"name\":\"test\"}");
    CHECK(req.get_header("content-type") == "application/json");

    // Builder + response parse round-trip
    char wire[1024];
    Http1Builder builder(wire, sizeof(wire));
    auto resp_wire = builder.build_response(200, "application/json", "{\"ok\":true}", true);
    CHECK(!resp_wire.empty());

    HttpResponseView rv;
    std::size_t rcons = 0;
    rcons = 1;
    CHECK(Http1Parser::parse_response(std::string_view{}, rv, rcons) == ParseResult::Incomplete);
    CHECK(rcons == 0);
    CHECK(Http1Parser::parse_response(resp_wire, rv, rcons) == ParseResult::Complete);
    CHECK(rv.status_code == 200);
    CHECK(rv.body == "{\"ok\":true}");
    CHECK(rv.keep_alive);

    // send_date=false: no Date header on the wire, still parses cleanly.
    auto resp_wire2 = builder.build_response(200, "application/json", "{\"ok\":true}", true, nullptr, 0, std::nullopt, false);
    CHECK(!resp_wire2.empty());
    CHECK(resp_wire2.find("Date:") == std::string_view::npos);
    HttpResponseView rv2;
    std::size_t rcons2 = 0;
    CHECK(Http1Parser::parse_response(resp_wire2, rv2, rcons2) == ParseResult::Complete);
    CHECK(rv2.status_code == 200 && rv2.body == "{\"ok\":true}");

    // Invalid buffers/header arrays fail safely without pointer arithmetic.
    Http1Builder null_builder(nullptr, 0);
    CHECK(null_builder.build_response(200, "text/plain", "x").empty());
    null_builder.reset();
    CHECK(!null_builder.overflow());
    CHECK(builder.build_response(200, "text/plain", "x", true, nullptr, 1).empty());
    CHECK(builder.build_response(1000, "text/plain", "x").empty());

    // Bare LF or NUL inside a header value must be rejected (smuggling guard).
    {
        const std::string bad_lf = "GET / HTTP/1.1\r\nHost: x\r\nX-T: a\nb\r\n\r\n";
        HttpRequest breq;
        std::size_t bc = 0;
        CHECK(Http1Parser::parse_request(bad_lf, breq, bc) == ParseResult::Error);
        const std::string bad_ctl = "GET / HTTP/1.1\r\nHost: x\r\nX-T: a\vb\r\n\r\n";
        CHECK(Http1Parser::parse_request(bad_ctl, breq, bc) == ParseResult::Error);
        const std::string bad_name = "GET / HTTP/1.1\r\nHost: x\r\nBad/Name: value\r\n\r\n";
        CHECK(Http1Parser::parse_request(bad_name, breq, bc) == ParseResult::Error);
        const std::string duplicate_host =
            "GET / HTTP/1.1\r\nHost: one\r\nHost: two\r\n\r\n";
        CHECK(Http1Parser::parse_request(duplicate_host, breq, bc) == ParseResult::Error);
        std::string bad_nul = "GET / HTTP/1.1\r\nHost: x\r\nX-T: a";
        bad_nul.push_back('\0');
        bad_nul += "b\r\n\r\n";
        HttpRequest breq2;
        std::size_t bc2 = 0;
        CHECK(Http1Parser::parse_request(bad_nul, breq2, bc2) == ParseResult::Error);
        // Same guard on the response parser path.
        const std::string bad_resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nX-T: a\nb\r\n\r\nok";
        HttpResponseView brv;
        std::size_t brc = 0;
        CHECK(Http1Parser::parse_response(bad_resp, brv, brc) == ParseResult::Error);
    }

    // Chunked decoder and validated trailer fields.
    constexpr std::string_view chunked = "5\r\nHello\r\n6\r\n World\r\n0\r\n\r\n";
    char dec[64]{};
    std::size_t dlen = 0, dcons = 0;
    CHECK(Http1Parser::decode_chunked(chunked, dec, sizeof(dec), dlen, dcons) == ParseResult::Complete);
    CHECK(std::string_view(dec, dlen) == "Hello World");
    CHECK(dcons == chunked.size());
    for (std::size_t step = 1; step <= chunked.size(); ++step) {
        Http1Parser::ChunkCursor cursor;
        std::string wire;
        for (std::size_t i = 0; i < chunked.size(); i += step) {
            wire.append(chunked.substr(i, step));
            const auto result = Http1Parser::decode_chunked_inplace(wire.data(), wire.size(), 11, cursor);
            CHECK(result == (wire.size() == chunked.size() ? ParseResult::Complete : ParseResult::Incomplete));
        }
        CHECK(cursor.wire == chunked.size() && wire.substr(0, cursor.decoded) == "Hello World");
    }
    std::string pipeline = std::string(chunked) + "GET /";
    Http1Parser::ChunkCursor cursor;
    CHECK(Http1Parser::decode_chunked_inplace(pipeline.data(), pipeline.size(), 11, cursor) == ParseResult::Complete);
    CHECK(pipeline.substr(cursor.wire) == "GET /");
    CHECK(Http1Parser::decode_chunked("1\rx", dec, sizeof(dec), dlen, dcons) == ParseResult::Error);
    constexpr std::string_view valid_trailer = "0\r\nX-Checksum: ok\r\n\r\n";
    CHECK(Http1Parser::decode_chunked(valid_trailer, dec, sizeof(dec), dlen, dcons) == ParseResult::Complete);
    constexpr std::string_view invalid_trailer = "0\r\nNot-A-Header\r\n\r\n";
    CHECK(Http1Parser::decode_chunked(invalid_trailer, dec, sizeof(dec), dlen, dcons) == ParseResult::Error);

    // Control bytes in the request-target are rejected in both SIMD and scalar paths.
    {
        const std::string bad_target = "GET /bad\npath HTTP/1.1\r\nHost: localhost\r\n\r\n";
        HttpRequest bad;
        std::size_t used = 0;
        CHECK(Http1Parser::parse_request(bad_target, bad, used) == ParseResult::Error);
        std::string bad_nul_target = "GET /bad";
        bad_nul_target.push_back('\0');
        bad_nul_target += "path HTTP/1.1\r\nHost: localhost\r\n\r\n";
        CHECK(Http1Parser::parse_request(bad_nul_target, bad, used) == ParseResult::Error);
    }

    // Short request lines fit the AVX2 32B fast path: '?' must still split.
    {
        constexpr std::string_view raw = "GET /p?x=1 HTTP/1.1\r\nHost: a\r\n\r\n";
        HttpRequest qreq;
        std::size_t qc = 0;
        CHECK(Http1Parser::parse_request(raw, qreq, qc) == ParseResult::Complete);
        CHECK(qreq.path == "/p");
        CHECK(qreq.query == "x=1");
    }

    // Incremental parser: drip-feed 7-byte chunks over an accumulating buffer.
    {
        Http1Parser::IncrementalState st;
        HttpRequest ireq;
        std::size_t ic = 0;
        ic = 1;
        CHECK(Http1Parser::parse_request_incremental(std::string_view{}, ireq, ic, st) == ParseResult::Incomplete);
        CHECK(ic == 0);
        constexpr std::string_view full = "POST /inc?q=2 HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\n\r\nhello";
        ParseResult res = ParseResult::Incomplete;
        std::string acc;
        for (std::size_t i = 0; i < full.size() && res == ParseResult::Incomplete;) {
            const std::size_t n = std::min<std::size_t>(7, full.size() - i);
            acc.append(full.data() + i, n);
            i += n;
            res = Http1Parser::parse_request_incremental(acc, ireq, ic, st);
        }
        CHECK(res == ParseResult::Complete);
        CHECK(ic == full.size());
        CHECK(ireq.method == HttpMethod::POST && ireq.path == "/inc" && ireq.query == "q=2");
        CHECK(ireq.body == "hello");
        CHECK(ireq.get_header("Host") == "h");
    }
}

static void test_http1_validation_boundaries() {
    for (auto version : {"HTTP/1.0", "HTTP/1.1"}) {
        const std::string fields = "Connection: Upgrade, CLOSE\r\nConnection: keep-alive\r\n";
        const std::string wire = std::string("GET / ") + version + "\r\nHost: x\r\n" + fields + "\r\n";
        HttpRequest request;
        std::size_t consumed = 0;
        CHECK(Http1Parser::parse_request(wire, request, consumed) == ParseResult::Complete);
        CHECK(!request.keep_alive);
        Http1Parser::IncrementalState state;
        const auto split = wire.find("Connection: keep-alive");
        CHECK(Http1Parser::parse_request_incremental(std::string_view(wire).substr(0, split),
            request, consumed, state) == ParseResult::Incomplete);
        CHECK(Http1Parser::parse_request_incremental(wire, request, consumed, state) == ParseResult::Complete);
        CHECK(!request.keep_alive);
        HttpResponseView response;
        const auto reply = std::string(version) + " 200 OK\r\nContent-Length: 0\r\n" + fields + "\r\n";
        CHECK(Http1Parser::parse_response(reply, response, consumed) == ParseResult::Complete);
        CHECK(!response.keep_alive);
    }
    const std::string huge = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: " +
        std::to_string((std::numeric_limits<std::size_t>::max)()) + "\r\n\r\n";
    Http1Parser::IncrementalState st;
    HttpRequest req;
    std::size_t used = 0;
    CHECK(Http1Parser::parse_request(huge, req, used) == ParseResult::Incomplete && used == 0);
    CHECK(Http1Parser::parse_request_incremental(huge, req, used, st) ==
          ParseResult::Incomplete && used == 0);

    for (std::size_t n = 1; n <= 80; ++n) {
        const auto path = "/" + std::string(n, 'a');
        const auto wire = "GET " + path + "?q=1 HTTP/1.1\r\nHost: x\r\n\r\n";
        for (auto split : {wire.size() - 1, wire.size()}) {
            const auto bytes = std::string_view(wire).substr(0, split);
            HttpRequest inc;
            Http1Parser::IncrementalState state;
            std::size_t other = 0;
            const auto r = Http1Parser::parse_request(bytes, req, used);
            CHECK(r == Http1Parser::parse_request_incremental(bytes, inc, other, state));
            CHECK(used == other);
            if (split == wire.size()) {
                CHECK(r == ParseResult::Complete && req.path == path && req.query == "q=1");
                CHECK(req.path == inc.path && req.target == inc.target);
            } else CHECK(r == ParseResult::Incomplete);
        }
    }
    for (auto status : {"HTTP/1.1 -12 Invalid\r\n\r\n", "HTTP/1.1 2000 OK\r\n\r\n",
                        "HTTP/1.1 099 Invalid\r\n\r\n", "HTTP/1.1 600 Invalid\r\n\r\n"}) {
        HttpResponseView resp;
        CHECK(Http1Parser::parse_response(status, resp, used) == ParseResult::Error);
    }

    // Exercise scalar, SSE2 and AVX2 positions, including bytes after a CRLF.
    for (int n : {0, 10, 11, 12, 26, 27, 28, 60}) {
        for (int byte : {0, 1, 9, 10, 11, 12, 14, 31, 32, 127, 128, 255}) {
            const auto expected = (byte == 9 || (byte >= 32 && byte != 127))
                                    ? ParseResult::Complete : ParseResult::Error;
            const std::string line = "X-A: " + std::string(n, 'a') + static_cast<char>(byte) + "b\r\n";
            const std::string wire = "GET / HTTP/1.1\r\nHost: x\r\n" + line + "\r\n";
            CHECK(Http1Parser::parse_request(wire, req, used) == expected);
            Http1Parser::IncrementalState state;
            CHECK(Http1Parser::parse_request_incremental(wire, req, used, state) == expected);
            const auto host = "GET / HTTP/1.1\r\nHost: " + line.substr(5) + "\r\n";
            CHECK(Http1Parser::parse_request(host, req, used) == expected);
            Http1Parser::IncrementalState host_state;
            CHECK(Http1Parser::parse_request_incremental(host, req, used, host_state) == expected);
            HttpResponseView resp;
            CHECK(Http1Parser::parse_response("HTTP/1.1 200 OK\r\n" + line + "\r\n", resp, used) == expected);
        }
    }
    constexpr std::string_view punct = "GET / HTTP/1.1\r\nHost: x\r\n!#$%&'*+-.^_`|~: ok\r\n\r\n";
    CHECK(Http1Parser::parse_request(punct, req, used) == ParseResult::Complete);
}

static void test_http2_and_hpack() {
    std::uint8_t buf[512];
    h2::Settings settings;
    settings.max_concurrent_streams = 256;
    std::size_t sn = h2::write_settings_frame(buf, sizeof(buf), settings, false);
    CHECK(sn == 45);

    h2::FrameHeader hdr;
    CHECK(h2::parse_frame_header(buf, sn, hdr));
    CHECK(hdr.type == h2::FrameType::Settings);
    CHECK(hdr.length == 36);
    CHECK(hdr.stream_id == 0);

    // Frame writers reject lengths that cannot fit in the 24-bit wire field,
    // invalid stream IDs, null payloads, and zero WINDOW_UPDATE increments.
    const auto* one_byte = reinterpret_cast<const std::uint8_t*>("x");
    CHECK(h2::write_data_frame(buf, sizeof(buf), 1, one_byte, 1, true) == 10);
    CHECK(h2::write_data_frame(buf, sizeof(buf), 1, nullptr, 1, true) == 0);
    CHECK(h2::write_data_frame(buf, sizeof(buf), 1, one_byte, 0x1000000u, true) == 0);
    CHECK(h2::write_data_frame(buf, sizeof(buf), 0, one_byte, 1, true) == 0);
    CHECK(h2::write_headers_frame(buf, sizeof(buf), 0, one_byte, 1, true, true) == 0);
    CHECK(h2::write_headers_frame(buf, sizeof(buf), 1, nullptr, 1, true, true) == 0);
    CHECK(h2::write_window_update(buf, sizeof(buf), 0, 0) == 0);
    CHECK(h2::write_window_update(buf, sizeof(buf), 0, 0x80000000u) == 0);
    CHECK(h2::write_window_update(buf, sizeof(buf), 0, 1) == 13);

    Header hdrs[] = {
        {":status", "200"},
        {"content-type", "application/json"},
        {"x-framework", "chttp"}
    };
    h2::HpackCodec enc, dec;
    std::uint8_t hpack_buf[256];
    std::size_t hlen = enc.encode(hdrs, 3, hpack_buf, sizeof(hpack_buf));
    CHECK(hlen > 0);

    HeaderList decoded;
    std::string scratch;
    CHECK(dec.decode(hpack_buf, hlen, decoded, scratch));
    CHECK(decoded.size() == 3);
    CHECK(decoded[0].name == ":status" && decoded[0].value == "200");
    CHECK(decoded[1].name == "content-type" && decoded[1].value == "application/json");
    CHECK(decoded[2].name == "x-framework" && decoded[2].value == "chttp");

    // Expanded indexed fields count toward the 32-byte-per-field HPACK limit.
    h2::HpackCodec limited_decoder;
    limited_decoder.set_max_header_list_size(40);
    const std::uint8_t indexed_method_get[] = {0x82}; // :method: GET => 42 bytes
    HeaderList limited_headers;
    std::string limited_scratch;
    CHECK(!limited_decoder.decode(indexed_method_get, sizeof(indexed_method_get),
                                  limited_headers, limited_scratch));

    // RFC 7541 Appendix C.4.1 Huffman-encoded ":authority: www.example.com"
    const std::uint8_t huff_block[] = {
        0x41, // Literal with incremental indexing, static name idx 1 (:authority)
        0x8c, // Huffman flag (0x80) | length 12
        0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff
    };
    HeaderList hdec;
    std::string hscratch;
    CHECK(dec.decode(huff_block, sizeof(huff_block), hdec, hscratch));
    CHECK(hdec.size() == 1);
    CHECK(hdec[0].name == ":authority" && hdec[0].value == "www.example.com");
}

static void test_h2_limits_and_receive_windows() {
    // SETTINGS_INITIAL_WINDOW_SIZE changes stream windows, not the fixed
    // 65,535-byte connection-level receive window.
    {
        h2::Settings local;
        local.initial_window_size = 1024;
        h2::Session srv(h2::Session::Role::Server, local);
        h2::Session cli(h2::Session::Role::Client);
        cli.start();
        srv.start();
        CHECK(srv.feed(cli.out_data(), cli.out_size()));
        cli.consume_out(cli.out_size());

        h2::HpackCodec enc;
        Header hdrs[] = {{":method", "POST"}, {":path", "/flow"}, {":scheme", "https"}, {":authority", "x"}};
        std::uint8_t block[256];
        const std::size_t blen = enc.encode(hdrs, 4, block, sizeof(block));
        CHECK(blen > 0);
        std::uint8_t hbuf[512];
        const std::size_t hn = h2::write_headers_frame(hbuf, sizeof(hbuf), 1, block, blen, true, false);
        CHECK(hn > 0 && srv.feed(hbuf, hn));
        CHECK(srv.active_streams() == 1);

        const std::string body(1025, 'b');
        std::vector<std::uint8_t> dbuf(9 + body.size());
        const std::size_t dn = h2::write_data_frame(
            dbuf.data(), dbuf.size(), 1,
            reinterpret_cast<const std::uint8_t*>(body.data()), body.size(), false);
        CHECK(dn == dbuf.size() && srv.feed(dbuf.data(), dn));
        CHECK(srv.active_streams() == 0);
    }

    // An unterminated HEADERS block cannot accumulate compressed HPACK bytes
    // beyond the configured limit plus bounded compression slack.
    {
        h2::Settings local;
        local.max_header_list_size = 16;
        h2::Session srv(h2::Session::Role::Server, local);
        h2::Session cli(h2::Session::Role::Client);
        cli.start();
        srv.start();
        CHECK(srv.feed(cli.out_data(), cli.out_size()));
        cli.consume_out(cli.out_size());

        constexpr std::size_t kOversizedBlock = 16 + 4096 + 1;
        std::vector<std::uint8_t> wire(9 + kOversizedBlock, 0);
        h2::write_frame_header(wire.data(), {
            static_cast<std::uint32_t>(kOversizedBlock), h2::FrameType::Headers, 0, 1
        });
        CHECK(!srv.feed(wire.data(), wire.size()));
        CHECK(srv.closed());
    }
}

static void test_h2_upload_and_trailers() {
    using namespace h2;
    auto transfer = [](Session& from, Session& to) {
        if (!from.out_size()) return;
        CHECK(to.feed(from.out_data(), from.out_size()));
        from.consume_out(from.out_size());
    };
    {
        Settings settings;
        settings.enable_push = 1;
        std::uint8_t frame[64];
        auto n = write_settings_frame(frame, sizeof(frame), settings, false);
        Session client(Session::Role::Client);
        CHECK(n != 0 && !client.feed(frame, n) && client.closed());
        Session server(Session::Role::Server, settings);
        server.start();
        CHECK(server.closed() && server.out_size() == 0);
    }
    {
        Settings settings;
        settings.max_concurrent_streams = 1;
        settings.initial_window_size = 0;
        Session client(Session::Role::Client);
        Session server(Session::Role::Server, settings);
        client.start();
        server.start();
        transfer(client, server);
        transfer(server, client);
        transfer(client, server);
        CHECK(!client.closed() && client.peer_settings().initial_window_size == 0);
        CHECK(client.send_request(HttpMethod::POST, "x", "/", "https", "12345") == 1);
        CHECK(client.send_request(HttpMethod::GET, "x", "/") == 0);
        FrameHeader header;
        CHECK(parse_frame_header(client.out_data(), client.out_size(), header));
        CHECK(header.type == FrameType::Headers && client.out_size() == 9 + header.length);
        client.consume_out(client.out_size());
        std::uint8_t wire[64];
        settings.initial_window_size = 2;
        auto n = write_settings_frame(wire, sizeof(wire), settings, false);
        CHECK(client.feed(wire, n));
        CHECK(client.out_size() == 9 + 9 + 2); // SETTINGS ACK and two allowed bytes
        if (client.out_size() == 20) {
            CHECK(parse_frame_header(client.out_data() + 9, 11, header));
            CHECK(header.type == FrameType::Data && header.length == 2 && !(header.flags & kFlagEndStream));
            CHECK(std::memcmp(client.out_data() + 18, "12", 2) == 0);
        }
        client.consume_out(client.out_size());
        n = write_window_update(wire, sizeof(wire), 1, 3);
        CHECK(client.feed(wire, n));
        CHECK(client.out_size() == 12 && client.active_streams() == 1);
        if (client.out_size() == 12) {
            CHECK(parse_frame_header(client.out_data(), 12, header) && (header.flags & kFlagEndStream));
            CHECK(std::memcmp(client.out_data() + 9, "345", 3) == 0);
        }
        n = write_rst_stream(wire, sizeof(wire), 1, ErrorCode::Cancel);
        CHECK(client.feed(wire, n) && client.active_streams() == 0);
        CHECK(client.send_request(HttpMethod::GET, "x", "/") == 3);
    }
    {
        // A large upload crosses the connection window even when the stream
        // window alone would permit the full request.
        Settings local;
        local.initial_window_size = 100000;
        Session client(Session::Role::Client);
        Session server(Session::Role::Server, local);
        client.start();
        server.start();
        transfer(client, server);
        transfer(server, client);
        transfer(client, server);
        const std::string body(70000, 'x');
        int delivered = 0;
        server.set_request_handler([&](std::uint32_t, const HttpRequest& req, Response& res) {
            CHECK(req.body == body);
            ++delivered;
            res.text("ok");
        });
        CHECK(client.send_request(HttpMethod::POST, "x", "/upload", "https", body) == 1);
        transfer(client, server);
        CHECK(delivered == 0);
        transfer(server, client);
        transfer(client, server);
        CHECK(delivered == 1);
        transfer(server, client);
        CHECK(client.active_streams() == 0 && server.active_streams() == 0);
    }
    {
        Session client(Session::Role::Client);
        Session server(Session::Role::Server);
        client.start();
        transfer(client, server);
        const std::string value(512, 't');
        int requests = 0;
        server.set_request_handler([&](std::uint32_t, const HttpRequest& req, Response& res) {
            CHECK(req.target == "/orders?id=42" && req.path == "/orders" && req.query == "id=42");
            CHECK(req.get_header("x-initial") == "one");
            CHECK(req.get_header("x-trailer") == value);
            ++requests;
            res.text("ok");
        });
        HpackCodec enc;
        auto send = [&](const Header* fields, std::size_t count, bool last) {
            std::uint8_t block[1024], wire[1100];
            auto len = enc.encode(fields, count, block, sizeof(block));
            auto n = write_headers_frame(wire, sizeof(wire), 1, block, len, true, last);
            CHECK(len && n && server.feed(wire, n));
        };
        const Header initial[] = {{":method","POST"}, {":scheme","https"}, {":authority","x"},
                                  {":path","/orders?id=42"}, {"x-initial","one"}};
        const Header trailers[] = {{"x-trailer",value}};
        send(initial, 5, false);
        send(trailers, 1, true);
        CHECK(requests == 1);
    }
}

static void test_h2_continuation_and_flow() {
    // HEADERS without END_HEADERS + CONTINUATION must reassemble.
    {
        h2::Session srv(h2::Session::Role::Server);
        h2::Session cli(h2::Session::Role::Client);
        bool received = false;
        std::string path;
        srv.set_request_handler([&](std::uint32_t, const HttpRequest& req, Response& res) {
            received = true;
            path = std::string(req.path);
            res.json("{\"ok\":true}");
        });
        cli.start();
        srv.start();
        CHECK(srv.feed(cli.out_data(), cli.out_size()));
        cli.consume_out(cli.out_size());

        h2::HpackCodec enc;
        Header hdrs[] = {{":method", "GET"}, {":path", "/cont-test"}, {":scheme", "https"}, {":authority", "localhost"}};
        std::uint8_t block[256];
        const std::size_t blen = enc.encode(hdrs, 4, block, sizeof(block));
        CHECK(blen >= 2);
        std::vector<std::uint8_t> wire;
        auto append_frame = [&](h2::FrameType type, std::uint8_t flags, const std::uint8_t* payload, std::size_t plen) {
            std::uint8_t fh[9];
            h2::write_frame_header(fh, {static_cast<std::uint32_t>(plen), type, flags, 1});
            wire.insert(wire.end(), fh, fh + 9);
            wire.insert(wire.end(), payload, payload + plen);
        };
        append_frame(h2::FrameType::Headers, 0x1 /*END_STREAM*/, block, blen / 2);
        append_frame(h2::FrameType::Continuation, h2::kFlagEndHeaders, block + blen / 2, blen - blen / 2);
        CHECK(srv.feed(wire.data(), wire.size()));
        CHECK(received && path == "/cont-test");
    }

    // Response larger than the initial flow window is queued per-stream
    // and flushed completely on WINDOW_UPDATE.
    {
        h2::Session srv(h2::Session::Role::Server);
        h2::Session cli(h2::Session::Role::Client);
        bool got_big = false;
        std::size_t req_body = 0;
        srv.set_request_handler([&](std::uint32_t, const HttpRequest& req, Response& res) {
            got_big = true;
            req_body = req.body.size();
            res.text(req.body);
        });
        cli.start();
        srv.start();
        CHECK(srv.feed(cli.out_data(), cli.out_size()));
        cli.consume_out(cli.out_size());

        h2::HpackCodec enc;
        Header hdrs[] = {{":method", "POST"}, {":path", "/big"}, {":scheme", "https"}, {":authority", "x"}};
        std::uint8_t block[256];
        const std::size_t blen = enc.encode(hdrs, 4, block, sizeof(block));
        CHECK(blen > 0);
        std::uint8_t fhbuf[512];
        std::size_t fn = h2::write_headers_frame(fhbuf, sizeof(fhbuf), 1, block, blen, true, false);
        CHECK(fn > 0);
        CHECK(srv.feed(fhbuf, fn));

        const std::string big(70000, 'a');
        std::size_t off = 0;
        while (off < big.size()) {
            const std::size_t chunk = std::min<std::size_t>(10000, big.size() - off);
            const bool last = (off + chunk == big.size());
            std::uint8_t dbuf[10016];
            const std::size_t dn = h2::write_data_frame(
                dbuf, sizeof(dbuf), 1,
                reinterpret_cast<const std::uint8_t*>(big.data() + off), chunk, last);
            CHECK(dn > 0);
            CHECK(srv.feed(dbuf, dn));
            off += chunk;
            // (No manual WINDOW_UPDATEs: the server's coalesced refill
            // restores its receive windows, keeping its SEND window at the
            // 65535 initial value so the 70000-byte response must queue.)
            (void)last;
        }
        CHECK(got_big && req_body == 70000);
        CHECK(srv.active_streams() == 1); // remainder queued on flow control

        for (int iter = 0; iter < 30 && srv.active_streams() > 0; ++iter) {
            if (cli.out_size() > 0) {
                CHECK(srv.feed(cli.out_data(), cli.out_size()));
                cli.consume_out(cli.out_size());
            }
            if (srv.out_size() > 0) {
                CHECK(cli.feed(srv.out_data(), srv.out_size()));
                srv.consume_out(srv.out_size());
            }
        }
        CHECK(srv.active_streams() == 0);
    }
}

static void test_absolute_deadlines() {
    ServerConfig cfg;
    cfg.port = 0;
    cfg.max_conns = 8;
    cfg.idle_timeout_ms = 0;
    cfg.header_timeout_ms = 90;
    cfg.request_timeout_ms = 180;
    HttpServer server(cfg);
    CHECK(server.start_async());
    for (std::string_view prefix : {"GET / HTTP/1.1\r\nHo",
            "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\na",
            "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3\r\na"}) {
        auto sock = TcpSocket::connect_tcp("127.0.0.1", server.bound_port(), 2000, false);
        sock.set_recv_timeout_ms(2000);
        std::size_t n = 0;
        CHECK(sock.send_all_blocking(reinterpret_cast<const std::uint8_t*>(prefix.data()), prefix.size(), n));
        std::uint8_t buf[512];
        CHECK(sock.recv_some(buf, sizeof(buf), n) == IoResult::Ok);
        CHECK(std::string_view(reinterpret_cast<char*>(buf), n).starts_with("HTTP/1.1 408"));
    }
    server.stop();
    CHECK(server.start_async());
    server.stop();
    ServerConfig guard_cfg;
    guard_cfg.port = 0;
    guard_cfg.max_conns = 8;
    HttpServer guarded(guard_cfg);
    guarded.on_websocket("/ws", [](auto, auto, auto&, auto&) {});
    guarded.set_websocket_guard([](const HttpRequest&) { return false; });
    CHECK(guarded.start_async());
    ws::WsClient denied(2000);
    CHECK(!denied.connect("127.0.0.1", guarded.bound_port(), "/ws"));
    guarded.stop();
}

static void test_split_request() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 64;
    HttpServer server(cfg);
    server.router().get("/target", [](const HttpRequest&, Response& res) { res.text("ok-target"); });
    server.router().post("/chunks", [](const HttpRequest& req, Response& res) { res.text(req.body); });
    int hits = 0;
    server.router().get("/count", [&](const HttpRequest& req, Response& res) {
        res.text(std::to_string(++hits) + std::string(req.get_header("Host")) + "-" +
                 std::string(req.query) + std::string(req.get_header("X-Value")));
    });
    CHECK(server.bind());
    CHECK(server.start_async());
    const std::uint16_t port = server.bound_port();

    TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false);
    CHECK(raw.valid());
    auto send_str = [&](std::string_view s) {
        std::size_t sent = 0;
        return raw.send_some(reinterpret_cast<const std::uint8_t*>(s.data()), s.size(), sent) == IoResult::Ok;
    };
    auto read_until = [&](const char* needle) {
        std::string got;
        std::uint8_t buf[1024];
        for (int i = 0; i < 50; ++i) {
            std::size_t nr = 0;
            if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) break;
            got.append(reinterpret_cast<const char*>(buf), nr);
            if (got.find(needle) != std::string::npos) return true;
        }
        return false;
    };

    // Headers arrive split across two TCP segments: no response until complete.
    CHECK(send_str("GET /target HTTP/1.1\r\nHo"));
    raw.set_recv_timeout_ms(200);
    {
        std::uint8_t buf[64];
        std::size_t nr = 0;
        CHECK(raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok);
    }
    raw.set_recv_timeout_ms(3000);
    CHECK(send_str("st: x\r\n\r\n"));
    CHECK(read_until("ok-target"));

    // Same keep-alive connection: short request line with query string.
    CHECK(send_str("GET /target?a=1 HTTP/1.1\r\nHost: x\r\n\r\n"));
    CHECK(read_until("ok-target"));
    CHECK(send_str("POST /chunks HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nHello\r\n6\r\n Wo"));
    raw.set_recv_timeout_ms(100);
    {
        std::uint8_t buf[64];
        std::size_t got = 0;
        CHECK(raw.recv_some(buf, sizeof(buf), got) == IoResult::WouldBlock);
    }
    raw.set_recv_timeout_ms(3000);
    CHECK(send_str("rld\r\n0\r\n\r\n"));
    CHECK(read_until("Hello World"));
    CHECK(send_str("POST /chunks HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
                   "Expect: 100-continue\r\n\r\n"));
    CHECK(read_until("100 Continue\r\n\r\n"));
    CHECK(send_str("2\r\nhi\r\n3\r\nabc\r\n0\r\n\r\n"));
    CHECK(read_until("hiabc"));
    for (auto expected : {"1x-", "2x-"}) {
        CHECK(send_str("GET /count HTTP/1.1\r\nHost: x\r\n\r\n"));
        CHECK(read_until(expected));
    }
    CHECK(send_str("GET /count HTTP/1.1\r\nHost: y\r\n\r\n"));
    CHECK(read_until("3y-"));
    CHECK(send_str("GET /count?q HTTP/1.1\r\nHost: y\r\n\r\n"));
    CHECK(read_until("4y-q"));
    // Identical requests must still invoke the handler. A single changed
    // header byte must invalidate the cached request and expose the new value.
    for (auto expected : {"5y-qa", "6y-qa"}) {
        CHECK(send_str("GET /count?q HTTP/1.1\r\nHost: y\r\nX-Value: a\r\n\r\n"));
        CHECK(read_until(expected));
    }
    CHECK(send_str("GET /count?q HTTP/1.1\r\nHost: y\r\nX-Value: b\r\n\r\n"));
    CHECK(read_until("7y-qb"));
    // A write-half-close still permits the response, then EOF.
    CHECK(send_str("GET /target HTTP/1.1\r\nHost: x\r\n\r\n"));
    CHECK(raw.shutdown(1));
    CHECK(read_until("ok-target"));
    std::uint8_t eof_buf[64];
    std::size_t eof_bytes = 0;
    CHECK(raw.recv_some(eof_buf, sizeof(eof_buf), eof_bytes) == IoResult::Eof);
    server.request_stop();
    server.stop();
    CHECK(hits == 7);
}

static void test_simd_dispatch() {
    // Exercise the same unaligned ranges on hosts with and without AVX-512.
    std::uint8_t storage[600]{};
    auto* bytes = storage + 1;
    auto* chars = reinterpret_cast<const char*>(bytes);
    const std::uint8_t key[] = {0x13, 0x47, 0xa2, 0xfe};
    for (std::size_t n : {255u, 256u, 257u, 319u, 320u, 513u}) {
        std::memset(storage, 0, sizeof(storage));
        bytes[n - 1] = 'x';
        bytes[n] = 'y';
        CHECK(simd::find_byte(chars, n, 'x') == chars + n - 1);
        CHECK(simd::find_byte(chars, n, 'y') == nullptr);
        CHECK(simd::has_either_byte(chars, n, 'y', 'x'));
        CHECK(!simd::has_either_byte(chars, n, 'y', 'z'));
        simd::ws_xor_mask(bytes, n, key);
        for (std::size_t i = 0; i < n; ++i) {
            CHECK(bytes[i] == (key[i & 3] ^ (i + 1 == n ? 'x' : 0)));
        }
        CHECK(storage[0] == 0 && bytes[n] == 'y');
    }
}

static void test_websocket() {
    // Official RFC 6455 test vector!
    std::string accept = ws::compute_accept_key("dGhlIHNhbXBsZSBub25jZQ==");
    CHECK(accept == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    std::uint8_t wire[512];
    const std::uint8_t mask[4] = {0x37, 0xFA, 0x21, 0x3D};
    std::string msg = "Ultra-fast Chttp WebSocket SIMD masking payload 0123456789ABCDEF!";
    std::size_t enc_len = ws::encode_text(wire, sizeof(wire), msg, true, mask);
    CHECK(enc_len > msg.size());

    // Reject invalid WebSocket output without overflowing size arithmetic or
    // emitting protocol-invalid control/reserved frames.
    CHECK(ws::encode_frame(nullptr, sizeof(wire), ws::Opcode::Text, msg.data(), msg.size()) == 0);
    CHECK(ws::encode_frame(wire, sizeof(wire), ws::Opcode::Text, nullptr, 1) == 0);
    CHECK(ws::encode_frame(wire, sizeof(wire), ws::Opcode::Ping, msg.data(), 126) == 0);
    CHECK(ws::encode_frame(wire, sizeof(wire), ws::Opcode::Ping, msg.data(), 1, false) == 0);
    CHECK(ws::encode_frame(wire, sizeof(wire), static_cast<ws::Opcode>(0x3), msg.data(), msg.size()) == 0);
    CHECK(ws::encode_frame(wire, sizeof(wire), ws::Opcode::Text, msg.data(), msg.size(), true, true) == 0);

    ws::Frame frame;
    std::size_t cons = 0;
    CHECK(ws::decode_frame(wire, enc_len, frame, cons, true) == ws::DecodeStatus::Complete);
    CHECK(cons == enc_len);
    CHECK(frame.fin);
    CHECK(frame.opcode == ws::Opcode::Text);
    CHECK(frame.as_text() == msg);
}

static void test_router() {
    Router r;
    int hit = 0;
    r.get("/ping", [&](const HttpRequest&, Response&) { hit = 1; });
    r.get("/users/:id/posts/:pid", [&](const HttpRequest&, Response&) { hit = 2; });
    r.get("/static/*", [&](const HttpRequest&, Response&) { hit = 3; });

    RouteParamList params;
    HttpRequest dummy;
    Response resp;

    const auto* h1 = r.match(HttpMethod::GET, "/ping", params);
    CHECK(h1 != nullptr);
    (*h1)(dummy, resp);
    CHECK(hit == 1);

    const auto* h2 = r.match(HttpMethod::GET, "/users/42/posts/99", params);
    CHECK(h2 != nullptr);
    CHECK(params.size() == 2);
    CHECK(params[0].key == "id" && params[0].value == "42");
    CHECK(params[1].key == "pid" && params[1].value == "99");
    (*h2)(dummy, resp);
    CHECK(hit == 2);

    const auto* h3 = r.match(HttpMethod::GET, "/static/css/app.css", params);
    CHECK(h3 != nullptr);
    CHECK(params.size() == 1 && params[0].value == "css/app.css");
    (*h3)(dummy, resp);
    CHECK(hit == 3);

    // Register in reverse priority order and require clean parameter rollback.
    r.get("/choice/*", [&](const HttpRequest&, Response&) { hit = 10; });
    r.get("/choice/:first/b", [&](const HttpRequest&, Response&) { hit = 11; });
    r.get("/choice/:second/b", [&](const HttpRequest&, Response&) { hit = 12; });
    r.get("/choice/a/:id", [&](const HttpRequest&, Response&) { hit = 13; });
    auto check_choice = [&](std::string_view path, int expected, std::string_view key) {
        const auto* handler = r.match(HttpMethod::GET, path, params);
        CHECK(handler != nullptr);
        (*handler)(dummy, resp);
        CHECK(hit == expected && params.size() == 1 && params[0].key == key);
    };
    check_choice("/choice/a/b", 13, "id");
    check_choice("/choice/x/b", 11, "first");
    check_choice("/choice/x/y", 10, "*");

    // Stateless lambda -> raw fast path; capturing lambda -> std::function.
    r.get("/raw", [](const HttpRequest&, Response& res) { res.text("raw-ok"); });
    const auto* eraw = r.match_entry(HttpMethod::GET, "/raw", params);
    CHECK(eraw != nullptr && eraw->raw != nullptr && static_cast<bool>(eraw->fn));
    const auto* ecap = r.match_entry(HttpMethod::GET, "/ping", params);
    CHECK(ecap != nullptr && ecap->raw == nullptr && static_cast<bool>(ecap->fn));
    Response rresp;
    r.dispatch(eraw, dummy, rresp);
    CHECK(rresp.body() == "raw-ok");

    // Middleware: header injection + short-circuit without running handler.
    Router rm;
    rm.use([](const HttpRequest& req, Response& mresp) {
        mresp.extra_headers.push_back(Header{"X-Mw", "1"});
        if (req.path == "/blocked") { mresp.text("Blocked", 401); return false; }
        return true;
    });
    int open_hits = 0;
    rm.get("/open", [&](const HttpRequest&, Response&) { ++open_hits; });
    rm.get("/blocked", [&](const HttpRequest&, Response&) { ++open_hits; });
    Response mresp;
    rm.dispatch(rm.match_entry(HttpMethod::GET, "/open", params), dummy, mresp);
    CHECK(open_hits == 1 && mresp.extra_headers.size() == 1);
    HttpRequest breq;
    breq.path = "/blocked";
    Response bresp;
    rm.dispatch(rm.match_entry(HttpMethod::GET, "/blocked", params), breq, bresp);
    CHECK(open_hits == 1 && bresp.status_code == 401);

    // Owning-string overloads: temporaries must be MOVED, not viewed
    // (regression: res.text(std::string(...)) used to dangle — ASan trap).
    {
        Response ro;
        ro.text(std::string(100, 'a'));
        CHECK(ro.body().size() == 100 && ro.body().front() == 'a' && ro.body().back() == 'a');
        Response rj;
        rj.json(std::string(50, 'b'));
        CHECK(rj.body().size() == 50 && rj.content_type == "application/json");
        Response rh;
        rh.html(std::string(40, 'c'));
        CHECK(rh.body().size() == 40 && rh.content_type.find("text/html") != std::string_view::npos);
        // string_view overloads still work for literals and live views.
        Response rl;
        rl.text("literal");
        CHECK(rl.body() == "literal");
    }

    // Flat table growth: 200 static routes all resolve, misses stay null.
    {
        Router rm2;
        for (int i = 0; i < 200; ++i) {
            rm2.get("/route-number-" + std::to_string(i),
                    [](const HttpRequest&, Response& res) { res.text("ok"); });
        }
        RouteParamList p2;
        for (int i = 0; i < 200; i += 37) {
            const std::string path = "/route-number-" + std::to_string(i);
            CHECK(rm2.match_entry(HttpMethod::GET, path, p2) != nullptr);
        }
        CHECK(rm2.match_entry(HttpMethod::GET, "/route-number-999", p2) == nullptr);
    }
}

static void test_json() {
    auto exact = [](std::string_view expected, auto emit) {
        char buf[64];
        for (auto cap : {expected.size(), expected.size() - 1}) {
            buf[cap] = '#';
            json::JsonWriter writer(buf, cap);
            emit(writer);
            CHECK(buf[cap] == '#');
            CHECK(writer.overflow() == (cap < expected.size()));
            if (!writer.overflow()) CHECK(writer.view() == expected);
        }
    };
    exact(R"({"key":"plain","q\"":"a\\b\n","zero":"a\u0000b"})", [](auto& w) {
        w.begin_object();
        w.kv("key", "plain");
        w.kv("q\"", "a\\b\n");
        w.kv("zero", std::string_view("a\0b", 3));
        w.end_object();
    });
    exact(R"("a\nabcdefghijklmnopqrstuvwxy\t\u0000zz")", [](auto& w) {
        constexpr char mixed[] = "a\nabcdefghijklmnopqrstuvwxy\t\0zz";
        w.val_string(std::string_view(mixed, sizeof(mixed) - 1));
    });
    exact("7", [](auto& w) { w.val_int(7); });
    exact("0", [](auto& w) { w.val_uint(0); });
    exact("-100", [](auto& w) { w.val_int(-100); });
    exact("123", [](auto& w) { w.val_uint(123); });
    exact("1.5", [](auto& w) { w.val_double(1.5); });
    exact(R"({"k":"v"})", [](auto& w) {
        w.begin_object(); w.key_raw("k"); w.val_string_raw("v"); w.end_object();
    });
    exact(R"("")", [](auto& w) { w.val_string(""); });

    for (std::size_t len = 1; len <= 49; ++len) {
        for (std::size_t pos = 0; pos < len; ++pos) {
            for (char c : {'"', '\\', '\n', 'a'}) {
                std::string input(len, 'x');
                input[pos] = c;
                std::string expected = "\"" + input + "\"";
                if (c != 'a') expected.replace(1 + pos, 1, c == '\n' ? "\\n" : std::string("\\") + c);
                exact(expected, [&](auto& w) { w.val_string(input); });
            }
        }
    }
    std::size_t calls = 0;
    Response encoded;
    encoded.json_write(json::write_response<+[](json::JsonWriter& w) noexcept {
        w.begin_object();
        w.kv("line", "a\nb");
        w.end_object();
    }>);
    char tiny[2];
    encoded.materialize_writer(tiny, sizeof(tiny));
    CHECK(encoded.body() == R"({"line":"a\nb"})");

    Response retry_resp;
    retry_resp.json_write([](void* ctx, char* dst, std::size_t cap, std::size_t& out) noexcept {
        ++*static_cast<std::size_t*>(ctx);
        out = 2;
        if (cap >= out) {
            dst[0] = '{';
            dst[1] = '}';
        }
    }, &calls);
    char scratch[1];
    retry_resp.materialize_writer(scratch, sizeof(scratch));
    CHECK(calls == 2 && retry_resp.body() == "{}" && !retry_resp.body_writer);

    // A capacity+1 report from a full send buffer should grow from the
    // attempted capacity, even though the writer does not know the final size.
    calls = 0;
    std::string cork(65536, ' ');
    retry_resp.json_write([](void* ctx, char* dst, std::size_t cap, std::size_t& out) noexcept {
        ++*static_cast<std::size_t*>(ctx);
        out = cap < 100000 ? cap + 1 : 100000;
        if (out <= cap) std::memset(dst, '7', out);
    }, &calls);
    retry_resp.materialize_writer(cork.data(), cork.size());
    CHECK(calls == 2 && retry_resp.body() == std::string(100000, '7'));
    
    Response resp;
    resp.json_write([](void*, char*, std::size_t cap, std::size_t& out) noexcept {
        out = cap + 1;
    });
    resp.materialize_writer();
    CHECK(resp.status_code == 500 && !resp.body().empty() && !resp.body_writer);

    char jbuf[512];
    json::JsonWriter w(jbuf, sizeof(jbuf));
    w.begin_object();
    w.kv("framework", "Chttp");
    w.kv("version", 1);
    w.kv("fast", true);
    w.key("quote");
    w.val_string("hello \"world\"");
    w.end_object();
    CHECK(!w.overflow());

    std::string_view jsv = w.view();
    auto& parser = json::Parser::thread_local_instance();
    auto doc = parser.parse(jsv);
    CHECK(doc.error() == simdjson::SUCCESS);

    std::string_view fw;
    std::int64_t ver = 0;
    bool fast = false;
    std::string_view quote;
    CHECK(doc["framework"].get(fw) == simdjson::SUCCESS && fw == "Chttp");
    CHECK(doc["version"].get(ver) == simdjson::SUCCESS && ver == 1);
    CHECK(doc["fast"].get(fast) == simdjson::SUCCESS && fast);
    CHECK(doc["quote"].get(quote) == simdjson::SUCCESS && quote == "hello \"world\"");

    // yyjson zero-malloc pool parse & write round-trip
    alignas(16) char pool_buf[2048];
    auto ydoc = json::YyJsonDoc::parse_with_pool(jsv, pool_buf, sizeof(pool_buf));
    CHECK(ydoc);
    CHECK(ydoc.get_str("framework") == "Chttp");
    CHECK(ydoc.get_int("version") == 1);
    CHECK(ydoc.get_bool("fast") == true);
    CHECK(ydoc.get_str("quote") == "hello \"world\"");

    alignas(16) char wpool[2048];
    alignas(16) char opool[2048];
    json::YyJsonMutDoc mdoc(wpool, sizeof(wpool));
    auto* root = mdoc.create_obj();
    char engine[] = "yyjson";
    CHECK(mdoc.add_str_copy(root, "engine", engine));
    engine[0] = 'x';
    mdoc.add_int(root, "rps", 1500000);
    mdoc.add_bool(root, "fast", true);
    std::size_t out_len = 0;
    char* out_json = mdoc.write_with_pool(out_len, opool, sizeof(opool));
    CHECK(out_json != nullptr && out_len > 0);
    CHECK(std::string_view(out_json, out_len) == "{\"engine\":\"yyjson\",\"rps\":1500000,\"fast\":true}");
}

static void test_timer_wheel() {
    TimerWheel tw(10, 64);
    int fired = 0;
    auto* t1 = tw.schedule(30, [](void* ud) noexcept { ++(*static_cast<int*>(ud)); }, &fired, 1000);
    auto* t2 = tw.schedule(50, [](void* ud) noexcept { ++(*static_cast<int*>(ud)); }, &fired, 1000);
    CHECK(t1 && t2 && tw.active_timers() == 2);
    tw.cancel(t2);
    CHECK(tw.active_timers() == 1);
    tw.tick(1040);
    CHECK(fired == 1);
    CHECK(tw.active_timers() == 0);

    // Zero tick configuration is normalized safely; time zero is a valid
    // starting timestamp and must not be used as an uninitialized sentinel.
    TimerWheel zero_tick(0, 8);
    int zero_fired = 0;
    CHECK(zero_tick.schedule(1, [](void* ud) noexcept {
        ++(*static_cast<int*>(ud));
    }, &zero_fired, 0) != nullptr);
    CHECK(zero_tick.tick(1) == 1);
    CHECK(zero_fired == 1);
}

static void test_server_and_client_loopback() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0; // ephemeral port
    cfg.max_conns = 64;

    HttpServer server(cfg);
    server.router().get("/health", [](const HttpRequest&, Response& res) {
        res.json("{\"status\":\"ok\"}");
    });
    server.router().post("/echo", [](const HttpRequest& req, Response& res) {
        res.json(req.body);
    });
    server.router().get("/vary", [](const HttpRequest& req, Response& res) {
        res.text(req.query);
        if (req.query != "c") res.extra_headers.push_back({"X-Key", req.query});
    });
    server.router().get("/bad-header", [](const HttpRequest&, Response& res) {
        res.text("unsafe");
        res.extra_headers.push_back({"X-Key", "v\r\nX-Injected: 1"});
    });
    server.router().get("/field", [](const HttpRequest& req, Response& res) {
        res.text("ok");
        // Both legal names have the same length as the malformed one.
        if (req.query == "first") res.extra_headers.push_back({"X-A", "1"});
        else if (req.query == "next") res.extra_headers.push_back({"X-B", "1"});
        else res.extra_headers.push_back({"X B", "1"});
    });

    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());

    HttpClient client(3000);
    std::string base = "http://127.0.0.1:" + std::to_string(port);

    auto r1 = client.get(base + "/health");
    CHECK(r1.ok && r1.status_code == 200 && r1.body == "{\"status\":\"ok\"}");

    // Reuse keep-alive connection
    auto r2 = client.post(base + "/echo", "{\"msg\":\"salam\"}");
    CHECK(r2.ok && r2.status_code == 200 && r2.body == "{\"msg\":\"salam\"}");

    auto r3 = client.get(base + "/missing");
    CHECK(r3.ok && r3.status_code == 404);

    auto st = server.stats();
    for (int i = 0; i < 100 && st.total_requests < 3; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        st = server.stats();
    }
    CHECK(st.total_requests == 3);
    // Same body length, different header values and a transition to no header.
    for (auto value : {"a", "a", "b", "c", "c", "a"}) {
        auto reply = client.get(base + "/vary?" + value);
        CHECK(reply.ok && reply.body == value);
        CHECK(reply.raw_headers.find("Date: ") != std::string::npos);
        const auto header = reply.raw_headers.find("X-Key: ");
        if (std::string_view(value) == "c") {
            CHECK(header == std::string::npos);
        } else {
            CHECK(header != std::string::npos);
            CHECK(reply.raw_headers.find(std::string("X-Key: ") + value + "\r\n") != std::string::npos);
        }
    }
    for (const auto path : {"/field?first", "/field?first", "/field?next"}) {
        const auto reply = client.get(base + path);
        const auto field = std::string_view(path) == "/field?next" ? "X-B: 1\r\n" : "X-A: 1\r\n";
        CHECK(reply.ok && reply.body == "ok" && reply.raw_headers.find(field) != std::string::npos);
    }
    CHECK(client.get(base + "/field?bad").status_code == 500);
    const auto invalid = client.get(base + "/bad-header");
    CHECK(invalid.status_code == 500 && invalid.raw_headers.find("X-Injected") == std::string::npos);
    CHECK(invalid.raw_headers.find("Connection: close") != std::string::npos);
    CHECK(!Http1Parser::valid_response_field({"Content-Length", "1"}));
    CHECK(!Http1Parser::valid_response_field({"tRansfer-Encoding", "chunked"}));
    CHECK(!Http1Parser::valid_response_field({"Bad Name", "v"}));
    std::printf("  Idle Connection struct : %zu bytes (was ~40 KB!)\n", st.conn_struct_size);
    server.stop();
}

static void test_http_client_framing() {
    const auto query = HttpClient::parse_url("http://example.org?next=/a/b#client");
    CHECK(query.valid && query.host == "example.org" && query.path == "/?next=/a/b");
    const auto ipv6 = HttpClient::parse_url("https://[::1]:8443/path#section");
    CHECK(ipv6.valid && ipv6.host == "::1" && ipv6.port == 8443 && ipv6.path == "/path");
    CHECK(!HttpClient::parse_url("http://[::1").valid);
    CHECK(!HttpClient::parse_url("http://host:0").valid);
    CHECK(!HttpClient::parse_url("http://user@host/").valid);
    HttpClient client(2000);
    CHECK(!client.request(HttpMethod::GET, "127.0.0.1", 80, "/", {}, {}, true, false, nullptr, 1).ok);

    // A single TCP read can contain multiple interim replies plus the final
    // response. A 304's Content-Length is metadata, not bytes to subtract.
    auto listener = TcpSocket::listen_tcp("127.0.0.1", 0);
    CHECK(listener.valid());
    if (!listener.valid()) return;
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    CHECK(::getsockname(listener.native_handle(), reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const auto port = ntohs(addr.sin_port);
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/index#fragment";
    bool served = false;
    std::thread peer([&] {
        TcpSocket socket;
        for (int i = 0; i < 2000 && !socket.valid(); ++i) {
            socket = listener.accept_one();
            if (!socket.valid()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!socket.valid() || !socket.set_nonblocking(false)) return;
        socket.set_recv_timeout_ms(2000);
        socket.set_send_timeout_ms(2000);
        const std::string large = "HTTP/1.1 200 OK\r\nContent-Length: 262144\r\n\r\n" +
                                  std::string(262144, 'x');
        const std::string_view responses[] = {
                 "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\n\r\n"
                 "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
                 "HTTP/1.1 304 Not Modified\r\nContent-Length: 123456\r\n\r\n",
                 large,
                 "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n",
                 "HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\nshort"
        };
        for (auto reply : responses) {
            std::string request;
            std::uint8_t buf[512];
            while (request.find("\r\n\r\n") == std::string::npos) {
                std::size_t n = 0;
                if (socket.recv_some(buf, sizeof(buf), n) != IoResult::Ok) return;
                request.append(reinterpret_cast<const char*>(buf), n);
            }
            if (!request.starts_with("GET /index HTTP/1.1\r\n")) return;
            std::size_t sent = 0;
            if (!socket.send_all_blocking(reinterpret_cast<const std::uint8_t*>(reply.data()),
                                           reply.size(), sent)) return;
        }
        served = true;
    });
    const auto first = client.get(url);
    CHECK(first.ok && first.status_code == 200 && first.body == "ok");
    const auto second = client.get(url);
    CHECK(second.ok && second.status_code == 304 && second.body.empty());
    CHECK(second.raw_headers == "HTTP/1.1 304 Not Modified\r\nContent-Length: 123456\r\n\r\n");
    const auto third = client.get(url);
    CHECK(third.ok && third.body == std::string(262144, 'x'));
    const auto fourth = client.get(url);
    CHECK(fourth.ok && fourth.body == "ok");
    const auto truncated = client.get(url);
    CHECK(!truncated.ok && truncated.body.empty());
    peer.join();
    CHECK(served);
}

static void test_http_client_features() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 64;

    HttpServer server(cfg);
    server.router().get("/target", [](const HttpRequest&, Response& res) { res.text("target-ok"); });
    server.router().get("/head-target", [](const HttpRequest&, Response& res) { res.text("hello-head"); });
    server.router().add(HttpMethod::HEAD, "/head-target", [](const HttpRequest&, Response& res) { res.text("hello-head"); });
    server.router().get("/redir302", [](const HttpRequest&, Response& res) {
        res.text("", 302);
        res.extra_headers.push_back(Header{"Location", "/target"});
    });
    server.router().post("/redir307", [](const HttpRequest&, Response& res) {
        res.text("", 307);
        res.extra_headers.push_back(Header{"Location", "/echo307"});
    });
    server.router().post("/echo307", [](const HttpRequest& req, Response& res) { res.text(req.body); });
    server.router().get("/hdr", [](const HttpRequest& req, Response& res) {
        if (req.get_header("X-Test") == "v1") res.text("hdr-ok");
        else res.text("hdr-missing", 400);
    });
    server.router().get("/j", [](const HttpRequest&, Response& res) { res.json("{}"); });
    server.router().get("/t", [](const HttpRequest&, Response& res) { res.text("ok"); });
    server.router().get("/s", [](const HttpRequest&, Response& res) {
        res.text("slice");
        res.content_type = res.content_type.substr(0, 10);
    });
    server.router().get("/custom", [](const HttpRequest&, Response& res) {
        res.json_write([](void*, char* dst, std::size_t cap, std::size_t& len) noexcept {
            len = 2;
            if (cap >= len) std::memcpy(dst, "{}", len);
        });
        res.content_type = "application/problem+json";
    });
    server.router().get("/write", [](const HttpRequest& req, Response& res) {
        res.json_write([](void* ctx, char* dst, std::size_t cap, std::size_t& n) noexcept {
            const auto value = static_cast<const HttpRequest*>(ctx)->query;
            n = value.size();
            if (cap >= n && n) std::memcpy(dst, value.data(), n);
        }, const_cast<HttpRequest*>(&req));
        if (req.query.starts_with('a')) res.extra_headers.push_back({"X-Key", "a"});
    });
    server.router().get("/bigjson", [](const HttpRequest&, Response& res) {
        // 100 KB body via json_write: exceeds the cork buffer, must fall back
        // to materialized owned storage + generic builder (never 500/empty).
        res.json_write([](void*, char* dst, std::size_t cap, std::size_t& out_len) noexcept {
            static const std::string big(100000, 'a');
            json::JsonWriter w(dst, cap);
            w.begin_object();
            w.key_raw("data");
            w.val_string_raw(big);
            w.end_object();
            out_len = w.overflow() ? cap + 1 : w.size();
        });
    });
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());
    const std::string urlbase = "http://127.0.0.1:" + std::to_string(port);

    // Redirects off: raw 302 + Location surfaced.
    {
        HttpClient plain(3000);
        auto r = plain.get(urlbase + "/redir302");
        CHECK(r.ok && r.status_code == 302 && r.location == "/target");
    }
    // Redirects on: GET follows to /target; POST 307 preserves method+body.
    {
        HttpClient follow(3000, true, true);
        auto r = follow.get(urlbase + "/redir302");
        CHECK(r.ok && r.status_code == 200 && r.body == "target-ok");
        auto p = follow.post(urlbase + "/redir307", "keep-me", "text/plain");
        CHECK(p.ok && p.status_code == 200 && p.body == "keep-me");
    }
    // Custom request headers via request() extras.
    {
        HttpClient client(3000);
        Header hdr{"X-Test", "v1"};
        auto r = client.request(HttpMethod::GET, "127.0.0.1", port, "/hdr", {}, {}, true, false, &hdr, 1);
        CHECK(r.ok && r.status_code == 200 && r.body == "hdr-ok");
        auto r2 = client.get(urlbase + "/hdr");
        CHECK(r2.ok && r2.status_code == 400);
    }
    {
        HttpClient client(3000);
        for (int i = 0; i < 3; ++i) {
            auto j = client.get(urlbase + "/j");
            auto t = client.get(urlbase + "/t");
            auto s = client.get(urlbase + "/s");
            CHECK(j.ok && j.body == "{}" && j.content_type == "application/json");
            CHECK(t.ok && t.body == "ok" && t.content_type == "text/plain; charset=utf-8");
            CHECK(s.ok && s.body == "slice" && s.content_type == "text/plain");
        }
    }
    // json_write overflow: 100 KB body must materialize and arrive intact.
    {
        HttpClient client(5000);
        for (auto len : {9, 10, 99, 100, 1000, 10, 1, 0, 8}) {
            for (auto fill : {'a', 'b', 'c'}) {
                const std::string value(len, fill);
                const auto reply = client.get(urlbase + "/write?" + value);
                CHECK(reply.ok && reply.body == value);
                CHECK((reply.raw_headers.find("X-Key: a") != std::string::npos) == value.starts_with('a'));
            }
        }
        HttpClient limited(5000, true, false, 1);
        CHECK(!limited.get(urlbase + "/custom").ok);
        auto custom = client.get(urlbase + "/custom");
        CHECK(custom.ok && custom.body == "{}");
        auto head = client.head(urlbase + "/custom");
        CHECK(head.ok && head.body.empty() && head.raw_headers.find("Content-Length: 2") != std::string::npos);
        auto r = client.get(urlbase + "/bigjson");
        CHECK(r.ok && r.status_code == 200 && r.body.size() == 100011u);
        CHECK(r.body.starts_with("{\"data\":\"aaaaaaaa"));
        CHECK(r.body.ends_with("aa\"}"));
    }
    // HEAD on a GET-only route: falls back to the GET handler, body suppressed.
    {
        HttpClient client(3000);
        auto h = client.head(urlbase + "/target");
        CHECK(h.ok && h.status_code == 200 && h.body.empty());
        CHECK(h.raw_headers.find("Content-Length: 9") != std::string::npos);
    }
    {
        HttpRequest req;
        std::size_t used = 0;
        const std::string headers = "POST /echo307?q HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\n";
        CHECK(Http1Parser::parse_request_progress(headers + "ab", req, used) == ParseResult::Incomplete);
        CHECK(used == headers.size());
        CHECK(Http1Parser::parse_request(headers + "ab", req, used) == ParseResult::Incomplete);
        CHECK(used == 0);
        CHECK(Http1Parser::parse_request_progress("POST / HTTP/1.1\r\nHost: x", req, used) == ParseResult::Incomplete);
        CHECK(used == 0);
    }
    // Expect: 100-continue — interim response arrives before the body is sent.
    {
        TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false);
        CHECK(raw.valid());
        raw.set_recv_timeout_ms(3000);
        const std::string hdr =
            "POST /echo307 HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n";
        std::size_t sent = 0;
        CHECK(raw.send_some(reinterpret_cast<const std::uint8_t*>(hdr.data()), hdr.size(), sent) == IoResult::Ok);
        std::string got;
        std::uint8_t buf[1024];
        bool saw100 = false;
        for (int i = 0; i < 20 && !saw100; ++i) {
            std::size_t nr = 0;
            if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) break;
            got.append(reinterpret_cast<const char*>(buf), nr);
            if (got.find("100 Continue") != std::string::npos) saw100 = true;
        }
        CHECK(saw100);
        const std::string body = "hello";
        sent = 0;
        CHECK(raw.send_some(reinterpret_cast<const std::uint8_t*>(body.data()), body.size(), sent) == IoResult::Ok);
        bool saw200 = false;
        for (int i = 0; i < 20 && !saw200; ++i) {
            std::size_t nr = 0;
            if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) break;
            got.append(reinterpret_cast<const char*>(buf), nr);
            if (got.find("200") != std::string::npos && got.find("hello") != std::string::npos) saw200 = true;
        }
        CHECK(saw200);
    }
    // HEAD: empty body, Content-Length carried, and the pooled connection
    // stays in sync for the next request (no desync from suppressed body).
    {
        HttpClient client(3000);
        auto h = client.head(urlbase + "/head-target");
        CHECK(h.ok && h.status_code == 200 && h.body.empty());
        CHECK(h.raw_headers.find("Content-Length: 10") != std::string::npos);
        auto g = client.get(urlbase + "/target");
        CHECK(g.ok && g.status_code == 200 && g.body == "target-ok");
    }
    // Shared client across threads: connection pool must be race-free.
    {
        HttpClient shared(5000);
        std::atomic<int> oks{0};
        std::vector<std::thread> pool;
        for (int t = 0; t < 4; ++t) {
            pool.emplace_back([&] {
                for (int i = 0; i < 20; ++i) {
                    auto r = shared.get(urlbase + "/target");
                    if (r.ok && r.status_code == 200 && r.body == "target-ok") ++oks;
                }
            });
        }
        for (auto& th : pool) th.join();
        CHECK(oks.load() == 80);
        CHECK(shared.pooled_connections() >= 1);
    }
    server.stop();

    // Stale pooled connection: server closes idle conns after 80 ms; the
    // next GET must transparently retry on a fresh connection.
    {
        ServerConfig cfg2;
        cfg2.host = "127.0.0.1";
        cfg2.port = 0;
        cfg2.max_conns = 32;
        cfg2.idle_timeout_ms = 80;
        HttpServer server2(cfg2);
        server2.router().get("/alive", [](const HttpRequest&, Response& res) { res.text("alive"); });
        CHECK(server2.bind());
        const std::uint16_t port2 = server2.bound_port();
        CHECK(server2.start_async());
        HttpClient client(3000);
        const std::string base2 = "http://127.0.0.1:" + std::to_string(port2);
        auto a = client.get(base2 + "/alive");
        CHECK(a.ok && a.body == "alive");
        CHECK(client.pooled_connections() == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        auto b = client.get(base2 + "/alive");
        CHECK(b.ok && b.status_code == 200 && b.body == "alive");
        server2.stop();
    }
}

static void test_accept_after_pool_free() {
    // Regression: with max_conns=1 and EPOLLET, a connection queued in the
    // listen backlog while the pool was full must be served after a slot
    // frees, without needing a brand-new connection to re-trigger accept.
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.threads = 1;
    cfg.max_conns = 1;
    HttpServer server(cfg);
    server.router().get("/target", [](const HttpRequest&, Response& res) { res.text("ok-target"); });
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());

    auto send_req = [](TcpSocket& s) {
        const std::string r = "GET /target HTTP/1.1\r\nHost: x\r\n\r\n";
        std::size_t sent = 0;
        return s.send_some(reinterpret_cast<const std::uint8_t*>(r.data()), r.size(), sent) == IoResult::Ok;
    };
    auto read_until = [](TcpSocket& s, const char* needle) {
        std::string got;
        std::uint8_t buf[1024];
        for (int i = 0; i < 50; ++i) {
            std::size_t nr = 0;
            if (s.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) return false;
            got.append(reinterpret_cast<const char*>(buf), nr);
            if (got.find(needle) != std::string::npos) return true;
        }
        return false;
    };

    TcpSocket a = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false);
    CHECK(a.valid());
    a.set_recv_timeout_ms(3000);
    CHECK(send_req(a));
    CHECK(read_until(a, "ok-target")); // A occupies the only slot (keep-alive open)

    TcpSocket b = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false);
    CHECK(b.valid());
    CHECK(send_req(b));
    b.set_recv_timeout_ms(200);
    CHECK(!read_until(b, "ok-target")); // queued in backlog: no response yet

    a.close(); // frees the only slot; B must now be accepted and served
    b.set_recv_timeout_ms(3000);
    CHECK(read_until(b, "ok-target"));

    server.stop();
}

static void test_read_backpressure() {
    // Regression: 20 pipelined requests x 100 KB responses with a tiny
    // max_pending_tx must ALL arrive (old code closed the conn once queued
    // output exceeded the cap, delivering only ~8 of 10 MB). The server must
    // pause reading/processing under backpressure and resume on drain.
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.threads = 1;
    cfg.max_conns = 64;
    cfg.max_pending_tx = 256 * 1024;
    cfg.sock_send_buf = 8192; // force partial writes even on loopback
    std::atomic<unsigned> handled{0};
    HttpServer server(cfg);
    server.router().get("/big", [&](const HttpRequest&, Response& res) {
        ++handled;
        static const std::string big = [] {
            std::string bytes(100000, 'a');
            for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i % 251);
            return bytes;
        }();
        res.text(big);
    });
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());

    TcpSocket c = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false);
    CHECK(c.valid());
    c.set_recv_timeout_ms(8000);
    std::string reqs;
    for (int i = 0; i < 20; ++i) reqs += "GET /big HTTP/1.1\r\nHost: x\r\n\r\n";
    std::size_t sent = 0;
    CHECK(c.send_some(reinterpret_cast<const std::uint8_t*>(reqs.data()), reqs.size(), sent) == IoResult::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // let server fill buffers + pause

    std::string wire;
    std::uint8_t buf[16384];
    bool eof = false;
    while (wire.size() < 2000000u) {
        std::size_t nr = 0;
        const IoResult rr = c.recv_some(buf, sizeof(buf), nr);
        if (rr == IoResult::Eof) { eof = true; break; }
        CHECK(rr == IoResult::Ok);
        if (rr != IoResult::Ok) break;
        wire.append(reinterpret_cast<const char*>(buf), nr);
    }
    CHECK(!eof);
    std::size_t pos = 0;
    for (int i = 0; i < 20; ++i) {
        auto end = wire.find("\r\n\r\n", pos);
        CHECK(end != std::string::npos);
        if (end == std::string::npos) break;
        CHECK(wire.substr(pos, end - pos).starts_with("HTTP/1.1 200 OK"));
        pos = end + 4;
        while (wire.size() < pos + 100000) {
            std::size_t nr = 0;
            if (c.recv_some(buf, sizeof(buf), nr) != IoResult::Ok || !nr) break;
            wire.append(reinterpret_cast<const char*>(buf), nr);
        }
        CHECK(wire.size() >= pos + 100000);
        if (wire.size() < pos + 100000) break;
        for (std::size_t j = 0; j < 100000; ++j) {
            if (wire[pos + j] != static_cast<char>(j % 251)) { CHECK(false); break; }
        }
        pos += 100000;
    }
    CHECK(pos == wire.size());
    CHECK(handled == 20);
    // Half-close with a small send buffer; queued output must drain before EOF.
    const std::string half_req = "GET /big HTTP/1.1\r\nHost: x\r\n\r\n";
    sent = 0;
    CHECK(c.send_some(reinterpret_cast<const std::uint8_t*>(half_req.data()), half_req.size(), sent) == IoResult::Ok);
    CHECK(sent == half_req.size());
    CHECK(c.shutdown(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    wire.clear();
    eof = false;
    while (wire.size() < 200000u) {
        std::size_t nr = 0;
        const IoResult rr = c.recv_some(buf, sizeof(buf), nr);
        if (rr == IoResult::Eof) { eof = true; break; }
        if (rr != IoResult::Ok) break;
        wire.append(reinterpret_cast<const char*>(buf), nr);
    }
    CHECK(eof);
    CHECK(wire.starts_with("HTTP/1.1 200 OK"));
    const auto half_end = wire.find("\r\n\r\n");
    CHECK(half_end != std::string::npos);
    if (half_end != std::string::npos) CHECK(wire.size() == half_end + 4 + 100000);
    server.stop();
    CHECK(handled == 21);
}

static void test_event_loop_rearm() {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) != 0) {
        CHECK(false);
        return;
    }
    TcpSocket reader(fds[0]), writer(fds[1]);
    EventLoop loop(2);
    std::string received;
    const auto handle = loop.add(reader.native_handle(), kEvRead,
        +[](chttp_socket_t fd, std::uint32_t, void* p) noexcept {
            char byte;
            if (::recv(fd, &byte, 1, 0) == 1) static_cast<std::string*>(p)->push_back(byte);
        }, &received);
    CHECK(handle != 0);
    CHECK(::send(writer.native_handle(), "ab", 2, 0) == 2);
    CHECK(loop.poll_once(100) == 1 && received == "a");
    // No new write is needed for an edge-triggered reader to make progress.
    CHECK(loop.rearm_handle(handle));
    CHECK(loop.poll_once(100) == 1 && received == "ab");
    CHECK(loop.remove_handle(handle));
    CHECK(!loop.rearm_handle(handle));
}

static void test_event_loop_failed_modify_state() {
    int fds[2] = {-1, -1};
    CHECK(::pipe(fds) == 0);
    if (fds[0] < 0 || fds[1] < 0) return;

    EventLoop loop(8);
    const std::uint64_t handle = loop.add(
        fds[0], kEvRead,
        +[](chttp_socket_t, std::uint32_t, void*) noexcept {}, nullptr);
    CHECK(handle != 0);
    if (handle != 0) {
        ::close(fds[0]); // force EPOLL_CTL_MOD to fail with EBADF
        CHECK(!loop.modify_handle(handle, kEvWrite));
        // The failed modify must not update the cached state and report a
        // false success on an identical retry.
        CHECK(!loop.modify_handle(handle, kEvWrite));
        CHECK(loop.remove_handle(handle));
    } else {
        ::close(fds[0]);
    }
    ::close(fds[1]);
}

static void test_udp_empty_datagrams() {
    UdpSocket server;
    UdpSocket client;
    CHECK(server.bind("127.0.0.1", 0, false));
    CHECK(client.bind("127.0.0.1", 0, false));
    if (!server.valid() || !client.valid()) return;

    auto endpoint_for = [](UdpSocket& socket, UdpEndpoint& out) {
        sockaddr_storage ss{};
        socklen_t len = sizeof(ss);
        if (::getsockname(socket.native_handle(), reinterpret_cast<sockaddr*>(&ss), &len) != 0 ||
            len > sizeof(out.storage)) return false;
        std::memcpy(out.storage, &ss, len);
        out.len = len;
        return true;
    };

    UdpEndpoint server_ep, client_ep;
    CHECK(endpoint_for(server, server_ep));
    CHECK(endpoint_for(client, client_ep));
    if (!server_ep.valid() || !client_ep.valid()) return;

    std::uint8_t byte = 0;
    std::size_t amount = 99;
    CHECK(client.send_to(server_ep, nullptr, 0, amount) == IoResult::Ok && amount == 0);
    UdpEndpoint from;
    amount = 99;
    CHECK(server.recv_from(from, &byte, 1, amount) == IoResult::Ok &&
          amount == 0 && from.valid());

    CHECK(server.send_to(from, nullptr, 0, amount) == IoResult::Ok && amount == 0);
    UdpEndpoint reply_from;
    amount = 99;
    CHECK(client.recv_from(reply_from, &byte, 1, amount) == IoResult::Ok && amount == 0);

    CHECK(server.connect_to(client_ep));
    amount = 99;
    CHECK(server.send(nullptr, 0, amount) == IoResult::Ok && amount == 0);
    amount = 99;
    CHECK(client.recv(&byte, 1, amount) == IoResult::Ok && amount == 0);
}

static void test_http_header_size_one_read() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 8;
    cfg.max_header_size = 64;

    HttpServer server(cfg);
    int hits = 0, middleware = 0;
    server.router().use([&](const HttpRequest&, Response&) { ++middleware; return true; });
    server.router().get("/:id", [&](const HttpRequest& req, Response& res) {
        res.text(std::to_string(++hits) + std::string(req.param("id")) + std::string(req.get_header("Host")));
    });
    CHECK(server.bind());
    if (!server.bound_port()) return;
    CHECK(server.start_async());

    auto exchange = [&](const std::string& request) {
        TcpSocket client = TcpSocket::connect_tcp("127.0.0.1", server.bound_port(), 3000, false);
        CHECK(client.valid());
        if (!client.valid()) return std::string{};
        client.set_recv_timeout_ms(3000);
        std::size_t sent_total = 0;
        while (sent_total < request.size()) {
            std::size_t sent = 0;
            const IoResult wr = client.send_some(
                reinterpret_cast<const std::uint8_t*>(request.data() + sent_total),
                request.size() - sent_total, sent);
            CHECK(wr == IoResult::Ok && sent > 0);
            if (wr != IoResult::Ok || sent == 0) break;
            sent_total += sent;
        }
        std::string response;
        std::uint8_t buf[512];
        for (int i = 0; i < 10; ++i) {
            std::size_t got = 0;
            const IoResult rr = client.recv_some(buf, sizeof(buf), got);
            if (rr != IoResult::Ok || got == 0) break;
            response.append(reinterpret_cast<const char*>(buf), got);
        }
        return response;
    };
    auto expect_431 = [&](const std::string& request) {
        CHECK(exchange(request).starts_with("HTTP/1.1 431"));
    };

    // Fully buffered request: the Complete parser path must enforce the cap.
    expect_431("GET / HTTP/1.1\r\nHost: x\r\nX-Pad: " + std::string(100, 'a') + "\r\n\r\n");
    // Headers complete but the body is deliberately absent: reject now rather
    // than accepting max_body + max_header_size bytes of oversized headers.
    expect_431("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\nX-Pad: " +
               std::string(100, 'a') + "\r\n\r\n");
    const std::string get = "GET /a HTTP/1.1\r\nHost: x\r\n\r\n";
    auto wire = exchange(get + get + "GET /a HTTP/1.1\r\nHost: y\r\n\r\n" +
                         "GET /b HTTP/1.1\r\nHost: y\r\n\r\n" +
                         "GET / HTTP/1.1\r\nHost: x\r\nX-Pad: " + std::string(100, 'a') + "\r\n\r\n");
    server.stop();
    CHECK(hits == 4 && middleware == 4);
    std::string_view rest = wire;
    for (auto expected : {"1ax", "2ax", "3ay", "4by", "Request Header Fields Too Large"}) {
        HttpResponseView response;
        std::size_t used = 0;
        CHECK(Http1Parser::parse_response(rest, response, used) == ParseResult::Complete);
        CHECK(response.body == expected);
        rest.remove_prefix(used);
    }
    CHECK(rest.empty());
}

static void test_pipeline_response_changes() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.threads = 1;
    cfg.send_server_header = true;
    HttpServer server(cfg);
    server.router().get("/one", [](const HttpRequest& req, Response& res) {
        res.text(req.path == "/one" ? req.get_header("Host") : "bad");
    });
    server.router().get("/longer", [](const HttpRequest& req, Response& res) {
        res.text(req.get_header("Host") == "beta" ? req.target : "bad");
    });
    server.router().get("/vary", [](const HttpRequest&, Response& res) {
        static thread_local unsigned index = 0;
        ++index;
        if (index == 5) {
            res.text("changed", 201);
            res.extra_headers.push_back({"X-Changed", "yes"});
            return;
        }
        res.json_write([](void*, char* dst, std::size_t cap, std::size_t& out) noexcept {
            out = index == 3 ? 100 : index == 4 ? 9 : index >= 8 ? 128 : 23;
            if (out <= cap) std::memset(dst, '0' + index, out);
        });
    });
    CHECK(server.bind() && server.start_async());
    TcpSocket socket = TcpSocket::connect_tcp("127.0.0.1", server.bound_port(), 3000, false);
    CHECK(socket.valid());
    socket.set_recv_timeout_ms(3000);
    std::string request;
    for (int i = 0; i < 9; ++i) {
        request += "GET /vary HTTP/1.1\r\nHost: x\r\n\r\n";
        if (i == 5) request += "GET /missing HTTP/1.1\r\nHost: x\r\n\r\n";
    }
    std::size_t sent = 0;
    CHECK(socket.send_all_blocking(reinterpret_cast<const std::uint8_t*>(request.data()),
                                   request.size(), sent));
    std::string wire;
    for (int slot = 1; slot <= 10; ++slot) {
        const int i = slot > 7 ? slot - 1 : slot;
        HttpResponseView response;
        std::size_t used = 0;
        while (Http1Parser::parse_response(wire, response, used) == ParseResult::Incomplete) {
            std::uint8_t buf[512];
            std::size_t n = 0;
            if (socket.recv_some(buf, sizeof(buf), n) != IoResult::Ok || !n) break;
            wire.append(reinterpret_cast<const char*>(buf), n);
        }
        if (slot == 7) {
            CHECK(used > 0 && response.status_code == 404);
            wire.erase(0, used);
            continue;
        }
        CHECK(used > 0 && response.status_code == (i == 5 ? 201 : 200));
        CHECK(response.get_header("X-Changed") == (i == 5 ? "yes" : ""));
        CHECK(response.body == (i == 5 ? "changed" : std::string(i == 3 ? 100 : i == 4 ? 9 : i >= 8 ? 128 : 23, '0' + i)));
        wire.erase(0, used);
    }
    CHECK(wire.empty());
    request.clear();
    std::vector<std::string> expected;
    for (int i = 0; i < 24; ++i) {
        std::string target = i == 16 ? "/longer?a=1" : i % 2 ? "/one" : "/longer";
        std::string host = i == 11 ? "changed" : i % 2 ? "alpha" : "beta";
        request += "GET " + target + " HTTP/1.1\r\nHost: " + host + "\r\n\r\n";
        expected.push_back(i % 2 ? host : target);
    }
    sent = 0;
    CHECK(socket.send_all_blocking(reinterpret_cast<const std::uint8_t*>(request.data()),
                                   request.size(), sent));
    for (const auto& body : expected) {
        HttpResponseView response;
        std::size_t used = 0;
        while (Http1Parser::parse_response(wire, response, used) == ParseResult::Incomplete) {
            std::uint8_t buf[512];
            std::size_t n = 0;
            if (socket.recv_some(buf, sizeof(buf), n) != IoResult::Ok || !n) break;
            wire.append(reinterpret_cast<const char*>(buf), n);
        }
        CHECK(used > 0 && response.status_code == 200 && response.body == body);
        wire.erase(0, used);
    }
    CHECK(wire.empty());
    server.stop();
}

static void test_static_files_and_middleware() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec) / ("chttp_static_test_" + std::to_string(steady_now_ns()));
    CHECK(!ec);
    fs::remove_all(base, ec);
    fs::create_directories(base / "static" / "sub", ec);
    CHECK(!ec);
    { std::ofstream out(base / "static" / "hello.txt", std::ios::binary); out << "static-ok"; }
    { std::ofstream out(base / "static" / "sub" / "page.html", std::ios::binary); out << "<h1>hi</h1>"; }
    { std::ofstream out(base / "secret.txt", std::ios::binary); out << "TOP-SECRET"; }

    // Two independent static roots may contain the same relative path.
    // Their per-thread snapshot caches must never return the other root's file.
    fs::create_directories(base / "root-a", ec);
    fs::create_directories(base / "root-b", ec);
    { std::ofstream out(base / "root-a" / "shared.txt", std::ios::binary); out << "from-root-a"; }
    { std::ofstream out(base / "root-b" / "shared.txt", std::ios::binary); out << "from-root-b"; }
    Router cache_router;
    cache_router.serve_static("/a", (base / "root-a").string());
    cache_router.serve_static("/b", (base / "root-b").string());
    auto read_static = [&](std::string_view path) {
        HttpRequest request;
        request.method = HttpMethod::GET;
        request.path = path;
        RouteParamList params;
        const RouteEntry* entry = cache_router.match_entry(HttpMethod::GET, path, params);
        request.params = params;
        Response response;
        cache_router.dispatch(entry, request, response);
        return std::string(response.body());
    };
    if (fs::is_directory("/proc/self/fd")) {
        const auto target = fs::canonical(base / "root-a" / "shared.txt", ec);
        CHECK(!ec);
        auto count_fds = [&]() {
            std::size_t count = 0;
            std::error_code iter_ec;
            for (fs::directory_iterator it("/proc/self/fd", iter_ec), end;
                !iter_ec && it != end; it.increment(iter_ec)) {
                std::error_code link_ec;
                if (fs::read_symlink(it->path(), link_ec) == target && !link_ec) ++count;
            }
            CHECK(!iter_ec);
            return count;
        };
        const auto before = count_fds();
        CHECK(read_static("/a/shared.txt") == "from-root-a");
        CHECK(count_fds() == before);
    }
    CHECK(read_static("/a/shared.txt") == "from-root-a");
    CHECK(read_static("/b/shared.txt") == "from-root-b");
    { std::ofstream out(base / "replacement"); out << "replacement"; }
    fs::rename(base / "replacement", base / "root-a" / "shared.txt");
    CHECK(read_static("/a/shared.txt") == "replacement");
    { std::ofstream out(base / "root-a" / "shared.txt"); out << std::string(65537, 'a'); }
    CHECK(read_static("/a/shared.txt") == std::string(65537, 'a'));
    fs::resize_file(base / "root-a" / "shared.txt", 1);
    CHECK(read_static("/a/shared.txt") == "a");
    fs::remove(base / "root-a" / "shared.txt");
    CHECK(read_static("/a/shared.txt") == "Not Found");

    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 64;

    HttpServer server(cfg);
    server.router().use([](const HttpRequest& req, Response& resp) {
        resp.extra_headers.push_back(Header{"X-Mw", "1"});
        if (req.path == "/blocked") { resp.text("Blocked", 401); return false; }
        return true;
    });
    server.router().get("/blocked", [](const HttpRequest&, Response& res) { res.text("handler-ran"); });
    server.router().serve_static("/static", (base / "static").string());
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());

    HttpClient client(3000);
    const std::string urlbase = "http://127.0.0.1:" + std::to_string(port);

    auto r1 = client.get(urlbase + "/static/hello.txt");
    CHECK(r1.ok && r1.status_code == 200 && r1.body == "static-ok");
    CHECK(r1.raw_headers.find("X-Mw: 1") != std::string::npos);

    auto r2 = client.get(urlbase + "/static/sub/page.html");
    CHECK(r2.ok && r2.body == "<h1>hi</h1>" && r2.content_type.find("text/html") != std::string::npos);

    // Traversal must not escape the static root.
    auto r3 = client.get(urlbase + "/static/../secret.txt");
    CHECK(r3.ok && r3.status_code == 404 && r3.body.find("TOP-SECRET") == std::string::npos);

    // Middleware short-circuit: handler never runs.
    auto r4 = client.get(urlbase + "/blocked");
    CHECK(r4.ok && r4.status_code == 401 && r4.body == "Blocked");

    // HEAD via raw socket: Content-Length carries the size, no body bytes.
    {
        TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false); // blocking
        CHECK(raw.valid());
        const std::string hr = "HEAD /static/hello.txt HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        std::size_t sent = 0;
        CHECK(raw.send_some(reinterpret_cast<const std::uint8_t*>(hr.data()), hr.size(), sent) == IoResult::Ok);
        std::string wire;
        std::uint8_t buf[1024];
        for (;;) {
            std::size_t nr = 0;
            if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) break;
            wire.append(reinterpret_cast<const char*>(buf), nr);
        }
        CHECK(wire.find("Content-Length: 9") != std::string::npos);
        const auto he = wire.find("\r\n\r\n");
        CHECK(he != std::string::npos && he + 4 == wire.size());
    }

    server.stop();
    fs::remove_all(base, ec);
}

static void test_h2_response_metadata() {
    using namespace h2;
    Session server(Session::Role::Server, {}, 4);
    Session client(Session::Role::Client);
    client.start();
    int hits = 0;
    server.set_request_handler([&](std::uint32_t, const HttpRequest& req, Response& res) {
        ++hits;
        CHECK(req.content_length == req.body.size());
        if (req.method == HttpMethod::HEAD) res.content_length_override = 11;
        res.extra_headers.push_back({"X-Mw", "ok"});
    });
    auto exchange = [&](HttpMethod method, std::string_view body) {
        CHECK(client.send_request(method, "localhost", "/", "https", body) != 0);
        CHECK(server.feed(client.out_data(), client.out_size()));
        client.consume_out(client.out_size());
    };
    exchange(HttpMethod::HEAD, {});
    bool saw_headers = false;
    while (server.out_size()) {
        FrameHeader h;
        if (!parse_frame_header(server.out_data(), server.out_size(), h) ||
            server.out_size() < 9 + h.length) { CHECK(false); return; }
        if (h.type == FrameType::Headers) {
            saw_headers = true;
            HpackCodec decoder;
            HeaderList fields;
            std::string scratch;
            CHECK(decoder.decode(server.out_data() + 9, h.length, fields, scratch));
            HttpResponseView response;
            response.headers = fields;
            CHECK(response.get_header("content-length") == "11");
            CHECK(!fields.empty() && fields.back().name == "x-mw");
            CHECK(h.flags & kFlagEndStream);
        }
        server.consume_out(9 + h.length);
    }
    CHECK(saw_headers);
    exchange(HttpMethod::POST, "abcd");
    exchange(HttpMethod::POST, "abcde");
    CHECK(hits == 2);
    server.consume_out(server.out_size());
    std::string large(8500, 'z');
    server.set_request_handler([&](std::uint32_t, const HttpRequest&, Response& res) {
        res.extra_headers.push_back({"X-Big", large});
    });
    exchange(HttpMethod::GET, {});
    FrameHeader first;
    if (!parse_frame_header(server.out_data(), server.out_size(), first) ||
        first.type != FrameType::Headers || server.out_size() < first.length + 9) {
        CHECK(false);
        return;
    }
    HpackCodec decoder;
    HeaderList fields;
    std::string scratch;
    CHECK(decoder.decode(server.out_data() + 9, first.length, fields, scratch));
    CHECK(!fields.empty() && fields[0].name == ":status" && fields[0].value == "500");
}

static void test_h2_session() {
    h2::Session srv(h2::Session::Role::Server);
    h2::Session cli(h2::Session::Role::Client);

    bool req_received = false;
    std::string req_path;
    srv.set_request_handler([&](std::uint32_t, const HttpRequest& req, Response& res) {
        req_received = true;
        req_path = std::string(req.path);
        res.json_write([](void*, char* dst, std::size_t cap, std::size_t& n) noexcept {
            constexpr std::string_view json = R"({"h2":true})";
            n = json.size();
            if (cap >= n) std::memcpy(dst, json.data(), n);
        });
    });

    cli.start();
    srv.start();

    // Client -> Server preface + SETTINGS + GET /h2-test
    const std::uint32_t sid = cli.send_request(HttpMethod::GET, "localhost", "/h2-test", "https");
    CHECK(sid == 1);
    CHECK(srv.feed(cli.out_data(), cli.out_size()));
    cli.consume_out(cli.out_size());

    CHECK(req_received);
    CHECK(req_path == "/h2-test");
    CHECK(srv.out_size() > 0);
    const std::string_view wire(reinterpret_cast<const char*>(srv.out_data()), srv.out_size());
    CHECK(wire.find(R"({"h2":true})") != std::string_view::npos);
    // Feed server response back to client (validates framing)
    CHECK(cli.feed(srv.out_data(), srv.out_size()));
    srv.consume_out(srv.out_size());
}

static void test_ws_live_and_broadcast() {
    CHECK(ws::validate_utf8("Hello, Chttp UTF-8!"));
    CHECK(!ws::validate_utf8("\xFF\xFE"));

    // BroadcastHub encode-once fan-out test
    ws::BroadcastHub hub;
    static int s_hits = 0;
    s_hits = 0;
    auto cb = [](void*, const std::uint8_t*, std::size_t) noexcept { ++s_hits; };
    int c1 = 1, c2 = 2;
    hub.subscribe("chat", &c1, cb);
    hub.subscribe("chat", &c2, cb);
    CHECK(hub.publish("chat", ws::Opcode::Text, "broadcast-msg") == 2);
    CHECK(s_hits == 2);
    hub.unsubscribe_all(&c1);
    CHECK(hub.subscriber_count("chat") == 1);

    // DateCache sanity
    auto d = DateCache::header_line();
    CHECK(d.size() == DateCache::kHeaderLen);
    CHECK(d.starts_with("Date: "));

    // Live WsClient <-> HttpServer loopback (io_uring on where available)
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 32;
    cfg.use_io_uring = true;

    HttpServer server(cfg);
    server.on_websocket("/ws", [](ws::Opcode op, std::string_view payload,
                                  std::string& reply, ws::Opcode& reply_op) {
        reply_op = op;
        reply = "echo:" + std::string(payload);
    });
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(server.start_async());

    ws::WsClient client(3000);
    CHECK(client.connect("127.0.0.1", port, "/ws"));
    {
        std::uint8_t declared[] = {0x82, 0xfe, 0x01, 0x00};
        ws::Frame decoded{};
        std::size_t used = 0;
        CHECK(ws::decode_frame(declared, 4, decoded, used, true, 255) == ws::DecodeStatus::Error);
        CHECK(ws::decode_frame(declared, 4, decoded, used, true, 256) == ws::DecodeStatus::Incomplete);
        std::uint8_t ping_wire[] = {0x89, 1, 'a'};
        CHECK(ws::decode_frame(ping_wire, 3, decoded, used, false, 0) == ws::DecodeStatus::Complete);
    }
    CHECK(client.send_text("salam"));
    ws::Opcode rop = ws::Opcode::Binary;
    std::string rmsg;
    CHECK(client.recv_message(rop, rmsg));
    CHECK(rop == ws::Opcode::Text && rmsg == "echo:salam");
    CHECK(!client.send_text_fragmented("ignored", 0));
    CHECK(!client.send_text_fragmented("\xff", 1));
    const std::string utf = "x\xe2\x82\xac";
    CHECK(client.send_text_fragmented(utf, 2));
    CHECK(client.recv_message(rop, rmsg) && rop == ws::Opcode::Text && rmsg == "echo:" + utf);
    const std::string binary("a\0b", 3);
    CHECK(client.send_binary_fragmented(binary, 1));
    CHECK(client.recv_message(rop, rmsg) && rop == ws::Opcode::Binary && rmsg == "echo:" + binary);
    const std::string large(5100, 'a');
    CHECK(client.send_text(large));
    CHECK(client.send_text("next"));
    CHECK(client.recv_message(rop, rmsg) && rmsg == "echo:" + large);
    CHECK(client.recv_message(rop, rmsg) && rmsg == "echo:next");
    client.close();

    // Fragmented message reassembly (RFC 6455 §5.4) via a raw socket client:
    // masked Text(FIN=0,"Hel") + Continuation(FIN=1,"lo") must reach the
    // handler as ONE "Hello" message -> reply "echo:Hello".
    {
        TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false); // blocking
        CHECK(raw.valid());
        const std::string hs =
            "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
        std::size_t sent = 0;
        CHECK(raw.send_some(reinterpret_cast<const std::uint8_t*>(hs.data()), hs.size(), sent) == IoResult::Ok);
        std::string resp;
        std::uint8_t rbuf[1024];
        while (resp.find("\r\n\r\n") == std::string::npos) {
            std::size_t nr = 0;
            CHECK(raw.recv_some(rbuf, sizeof(rbuf), nr) == IoResult::Ok);
            if (nr == 0) break;
            resp.append(reinterpret_cast<const char*>(rbuf), nr);
        }
        CHECK(resp.rfind("HTTP/1.1 101", 0) == 0);
        const std::uint8_t mask_key[4] = {0x12, 0x34, 0x56, 0x78};
        std::uint8_t fbuf[64];
        auto send_frag = [&](ws::Opcode op, bool fin, const char* payload) {
            const std::size_t n = ws::encode_frame(fbuf, sizeof(fbuf), op, payload, std::strlen(payload), fin, true, mask_key);
            CHECK(n > 0);
            std::size_t s2 = 0;
            CHECK(raw.send_some(fbuf, n, s2) == IoResult::Ok);
        };
        send_frag(ws::Opcode::Text, false, "Hel");
        send_frag(ws::Opcode::Continuation, true, "lo");
        std::string wire;
        ws::Frame rf;
        std::size_t cons = 0;
        ws::DecodeStatus dst = ws::DecodeStatus::Incomplete;
        while (dst != ws::DecodeStatus::Complete) {
            dst = ws::decode_frame(reinterpret_cast<std::uint8_t*>(wire.data()), wire.size(), rf, cons, false);
            if (dst == ws::DecodeStatus::Complete) break;
            std::size_t nr = 0;
            const IoResult rr = raw.recv_some(rbuf, sizeof(rbuf), nr);
            CHECK(rr == IoResult::Ok);
            if (rr != IoResult::Ok) break;
            wire.append(reinterpret_cast<const char*>(rbuf), nr);
        }
        CHECK(dst == ws::DecodeStatus::Complete);
        CHECK(rf.opcode == ws::Opcode::Text);
        CHECK(rf.as_text() == "echo:Hello");
    }
    server.stop();

    // Server ping keepalive (ws_ping_interval_ms=150): a peer that never
    // pongs is closed by the server; a ponging peer receives repeated pings.
    {
        ServerConfig pcfg;
        pcfg.host = "127.0.0.1";
        pcfg.port = 0;
        pcfg.max_conns = 32;
        pcfg.ws_ping_interval_ms = 150;
        pcfg.use_io_uring = true; // also cover ping-timeout close under io_uring
        HttpServer pserver(pcfg);
        pserver.on_websocket("/ws", [](ws::Opcode op, std::string_view payload,
                                       std::string& reply, ws::Opcode& reply_op) {
            reply_op = op;
            reply = std::string(payload);
        });
        CHECK(pserver.bind());
        const std::uint16_t pport = pserver.bound_port();
        CHECK(pport > 0);
        CHECK(pserver.start_async());

        auto raw_connect = [&]() -> TcpSocket {
            TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", pport, 3000, false);
            if (!raw.valid()) return raw;
            raw.set_recv_timeout_ms(3000);
            const std::string hs =
                "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
            std::size_t sent = 0;
            if (raw.send_some(reinterpret_cast<const std::uint8_t*>(hs.data()), hs.size(), sent) != IoResult::Ok) return TcpSocket{};
            std::string resp;
            std::uint8_t buf[1024];
            while (resp.find("\r\n\r\n") == std::string::npos) {
                std::size_t nr = 0;
                if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok || nr == 0) return TcpSocket{};
                resp.append(reinterpret_cast<const char*>(buf), nr);
            }
            if (resp.rfind("HTTP/1.1 101", 0) != 0) return TcpSocket{};
            return raw;
        };

        // (a) Never pong -> saw a Ping, then server closes (EOF).
        {
            TcpSocket raw = raw_connect();
            CHECK(raw.valid());
            std::string wire;
            std::uint8_t buf[1024];
            bool saw_ping = false, closed = false;
            for (int iter = 0; iter < 300 && !closed; ++iter) {
                ws::Frame f;
                std::size_t cons = 0;
                auto st = ws::decode_frame(reinterpret_cast<std::uint8_t*>(wire.data()), wire.size(), f, cons, false);
                if (st == ws::DecodeStatus::Complete) {
                    if (f.opcode == ws::Opcode::Ping) saw_ping = true;
                    wire.erase(0, cons);
                    continue;
                }
                std::size_t nr = 0;
                const IoResult rr = raw.recv_some(buf, sizeof(buf), nr);
                if (rr == IoResult::Eof) { closed = true; break; }
                if (rr != IoResult::Ok) break;
                wire.append(reinterpret_cast<const char*>(buf), nr);
            }
            CHECK(saw_ping);
            CHECK(closed);
        }
        // (b) Pong every ping -> at least 2 pings, connection stays open.
        {
            TcpSocket raw = raw_connect();
            CHECK(raw.valid());
            const std::uint8_t mkey[4] = {1, 2, 3, 4};
            std::string wire;
            std::uint8_t buf[1024], out[64];
            int pings = 0;
            for (int iter = 0; iter < 400 && pings < 2; ++iter) {
                ws::Frame f;
                std::size_t cons = 0;
                auto st = ws::decode_frame(reinterpret_cast<std::uint8_t*>(wire.data()), wire.size(), f, cons, false);
                if (st == ws::DecodeStatus::Complete) {
                    if (f.opcode == ws::Opcode::Ping) {
                        ++pings;
                        const std::size_t n = ws::encode_frame(out, sizeof(out), ws::Opcode::Pong,
                                                               f.payload, f.payload_len, true, true, mkey);
                        std::size_t s2 = 0;
                        raw.send_some(out, n, s2);
                    }
                    wire.erase(0, cons);
                    continue;
                }
                std::size_t nr = 0;
                if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) break;
                wire.append(reinterpret_cast<const char*>(buf), nr);
            }
            CHECK(pings >= 2);
        }
        pserver.stop();
    }
}

static void test_server_header_and_ws_cork() {
    std::printf("[test_server_header_and_ws_cork]\n");
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.threads = 1;
    cfg.send_server_header = true;
    cfg.send_date_header = true;

    HttpServer server(cfg);
    server.router().get("/pt", [](const HttpRequest&, Response& res) {
        res.text("Hello, World!");
    });
    server.router().get("/custom", [](const HttpRequest&, Response& res) {
        res.extra_headers.push_back({"X-Custom", "1"});
        res.text("ok");
    });
    server.on_websocket("/ws", [](ws::Opcode op, std::string_view payload,
                                  std::string& reply, ws::Opcode& reply_op) {
        reply_op = op;
        reply = "e:";
        reply.append(payload);
    });

    CHECK(server.bind() && server.start_async());
    const std::uint16_t port = server.bound_port();

    HttpClient client(3000);
    const std::string base = "http://127.0.0.1:" + std::to_string(port);
    auto r1 = client.get(base + "/pt");
    CHECK(r1.ok && r1.status_code == 200 && r1.body == "Hello, World!");
    CHECK(r1.raw_headers.find("\r\nServer: Chttp\r\n") != std::string::npos);

    auto r2 = client.get(base + "/custom");
    CHECK(r2.ok && r2.status_code == 200 && r2.body == "ok");
    CHECK(r2.raw_headers.find("\r\nX-Custom: 1\r\n") != std::string::npos);
    CHECK(r2.raw_headers.find("\r\nServer: ") == std::string::npos);

    // Batched WebSocket frames in one send() should all echo back in order.
    TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false);
    CHECK(raw.valid());
    static constexpr const char kHs[] =
        "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    std::size_t sent = 0;
    CHECK(raw.send_all_blocking(reinterpret_cast<const std::uint8_t*>(kHs), sizeof(kHs) - 1, sent));
    std::uint8_t rbuf[1024];
    std::string hresp;
    while (hresp.find("\r\n\r\n") == std::string::npos) {
        std::size_t nr = 0;
        CHECK(raw.recv_some(rbuf, sizeof(rbuf), nr) == IoResult::Ok);
        hresp.append(reinterpret_cast<const char*>(rbuf), nr);
    }
    CHECK(hresp.rfind("HTTP/1.1 101", 0) == 0);

    std::uint8_t batch[512];
    std::size_t bpos = 0;
    const std::uint8_t mkey[4] = {9, 8, 7, 6};
    for (int i = 0; i < 4; ++i) {
        std::string msg = "m" + std::to_string(i);
        bpos += ws::encode_text(batch + bpos, sizeof(batch) - bpos, msg, true, mkey);
    }
    CHECK(raw.send_all_blocking(batch, bpos, sent));

    std::string wire;
    int got = 0;
    for (int iter = 0; iter < 50 && got < 4; ++iter) {
        ws::Frame f;
        std::size_t cons = 0;
        auto st = ws::decode_frame(reinterpret_cast<std::uint8_t*>(wire.data()), wire.size(), f, cons, false);
        if (st == ws::DecodeStatus::Complete) {
            CHECK(f.as_text() == ("e:m" + std::to_string(got)));
            wire.erase(0, cons);
            ++got;
            continue;
        }
        std::size_t nr = 0;
        if (raw.recv_some(rbuf, sizeof(rbuf), nr) != IoResult::Ok) break;
        wire.append(reinterpret_cast<const char*>(rbuf), nr);
    }
    CHECK(got == 4);
    server.stop();
}

int main() {
    std::printf("Chttp Test Suite\n");
    std::printf("  SIMD JSON impl : %s\n", json::Parser::active_implementation().c_str());
    std::printf("  TLS (OpenSSL)  : %s\n", TlsContext::is_supported() ? "ENABLED" : "DISABLED");

    test_arena_and_pool();
    test_ring_and_spsc();
    test_event_loop_failed_modify_state();
    test_event_loop_rearm();
    test_udp_empty_datagrams();
    test_http_header_size_one_read();
    test_http1_parser_and_builder();
    test_http1_validation_boundaries();
    test_http2_and_hpack();
    test_h2_upload_and_trailers();
    test_h2_limits_and_receive_windows();
    test_h2_session();
    test_h2_response_metadata();
    test_h2_continuation_and_flow();
    test_absolute_deadlines();
    test_split_request();
    test_simd_dispatch();
    test_websocket();
    test_ws_live_and_broadcast();
    test_router();
    test_json();
    test_timer_wheel();
    test_server_and_client_loopback();
    test_http_client_framing();
    test_http_client_features();
    test_accept_after_pool_free();
    test_read_backpressure();
    test_pipeline_response_changes();
    test_static_files_and_middleware();
    test_server_header_and_ws_cork();

    if (g_failures == 0) {
        std::printf("ALL TESTS PASSED!\n");
        return 0;
    }
    std::fprintf(stderr, "%d TEST(S) FAILED!\n", g_failures);
    return 1;
}
