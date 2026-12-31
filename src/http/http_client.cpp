#include "chttp/http/http_client.hpp"
#include "response_reader.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>

namespace chttp {
namespace {

bool invalid_target(std::string_view s) noexcept {
    for (unsigned char c : s) {
        if (c <= 0x20 || c == 0x7f) return true;
    }
    return false;
}

} // namespace

ParsedUrl HttpClient::parse_url(std::string_view url) noexcept {
    ParsedUrl out;
    if (url.starts_with("http://")) {
        out.tls = false;
        out.port = 80;
        url.remove_prefix(7);
    } else if (url.starts_with("https://")) {
        out.tls = true;
        out.port = 443;
        url.remove_prefix(8);
    } else {
        return out;
    }

    // A slash inside the query is part of the request target. Fragments never
    // go on the wire, including for a URL with no explicit path.
    url = url.substr(0, url.find('#'));
    const auto split = url.find_first_of("/?");
    const auto authority = url.substr(0, split);
    if (invalid_target(url) || authority.empty() || authority.find('@') != std::string_view::npos) return {};
    if (split != std::string_view::npos) {
        if (url[split] == '?') out.path.append(url.substr(split));
        else out.path.assign(url.substr(split));
    }

    if (authority.front() == '[') {
        // IPv6 literal host: [::1] or [::1]:8080
        const std::size_t rb = authority.find(']');
        if (rb == std::string_view::npos || authority.substr(1, rb - 1).find(':') == std::string_view::npos) return {};
        out.host = std::string(authority.substr(1, rb - 1));
        if (rb + 1 < authority.size()) {
            if (authority[rb + 1] != ':') return {};
            std::string_view psv = authority.substr(rb + 2);
            std::uint16_t p = 0;
            const auto [ptr, ec] = std::from_chars(psv.data(), psv.data() + psv.size(), p);
            if (ec != std::errc{} || ptr != psv.data() + psv.size()) return {};
            out.port = p;
        }
    } else {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            if (authority.find(':') != colon) return {};
            out.host = std::string(authority.substr(0, colon));
            std::string_view psv = authority.substr(colon + 1);
            std::uint16_t p = 0;
            const auto [ptr, ec] = std::from_chars(psv.data(), psv.data() + psv.size(), p);
            if (ec != std::errc{} || ptr != psv.data() + psv.size()) return {};
            out.port = p;
        } else {
            out.host = std::string(authority);
        }
    }

    out.valid = !out.host.empty() && out.port != 0;
    return out;
}

std::size_t HttpClient::thread_shard_index() noexcept {
    static std::atomic<std::size_t> next_idx{0};
    thread_local const std::size_t idx =
        next_idx.fetch_add(1, std::memory_order_relaxed) & (kPoolShards - 1);
    return idx;
}

void HttpClient::disconnect() noexcept {
    for (auto& sh : shards_) {
        std::vector<std::unique_ptr<Conn>> idle;
        {
            std::lock_guard<std::mutex> lk(sh.mu);
            idle = std::move(sh.idle);
            sh.idle.clear();
        }
        for (auto& c : idle) {
            if (c) close_conn(*c);
        }
    }
}

bool HttpClient::flush_tls_out(Conn& c) noexcept {
    if (!c.tls) return true;
    alignas(64) thread_local std::uint8_t buf[16384];
    for (;;) {
        const std::size_t n = c.tls->drain_encrypted(buf, sizeof(buf));
        if (n == 0) break;
        std::size_t off = 0;
        while (off < n) {
            std::size_t s = 0;
            if (c.sock.send_some(buf + off, n - off, s) != IoResult::Ok) return false;
            off += s;
        }
    }
    return true;
}

bool HttpClient::open_conn(Conn& c, std::string_view host, std::uint16_t port, bool use_tls) noexcept {
    net_init();
    if (use_tls && !tls_ready_.load(std::memory_order_acquire)) {
        // One shared SSL_CTX for all pooled TLS sessions; guard its lazy
        // init against concurrent first use without touching the pool locks.
        std::lock_guard<std::mutex> lk(tls_mutex_);
        if (!tls_ready_.load(std::memory_order_relaxed)) {
            if (!tls_ctx_.valid() && !tls_ctx_.init_client(verify_tls_, false)) return false;
            tls_ready_.store(true, std::memory_order_release);
        }
    }
    c.sock = TcpSocket::connect_tcp(host, port, timeout_ms_, false);
    if (!c.sock.valid()) return false;
    c.sock.set_recv_timeout_ms(timeout_ms_);
    c.sock.set_send_timeout_ms(timeout_ms_);
    c.host    = std::string(host);
    c.port    = port;
    c.use_tls = use_tls;

    if (use_tls) {
        c.tls = std::make_unique<TlsSession>(tls_ctx_, host);
        if (!c.tls->valid()) {
            close_conn(c);
            return false;
        }
        alignas(64) thread_local std::uint8_t tmp[16384];
        for (;;) {
            TlsStatus st = c.tls->do_handshake();
            if (!flush_tls_out(c)) {
                close_conn(c);
                return false;
            }
            if (st == TlsStatus::Ok) break;
            if (st == TlsStatus::WantRead) {
                std::size_t nr = 0;
                if (c.sock.recv_some(tmp, sizeof(tmp), nr) != IoResult::Ok) {
                    close_conn(c);
                    return false;
                }
                if (c.tls->feed_encrypted(tmp, nr) != nr) {
                    close_conn(c);
                    return false;
                }
            } else if (st == TlsStatus::WantWrite) {
                continue;
            } else {
                close_conn(c);
                return false;
            }
        }
    }
    return true;
}

void HttpClient::close_conn(Conn& c) noexcept {
    if (c.tls) {
        c.tls->shutdown();
        flush_tls_out(c);
        c.tls.reset();
    }
    c.sock.close();
    c.use_tls = false;
    c.host.clear();
    c.port = 0;
    c.recv_buf.clear();
    if (c.recv_buf.capacity() > 65536) c.recv_buf.shrink_to_fit();
}

bool HttpClient::send_bytes(Conn& c, const std::uint8_t* data, std::size_t len) noexcept {
    if (!c.use_tls) {
        std::size_t sent_total = 0;
        while (sent_total < len) {
            std::size_t n = 0;
            if (c.sock.send_some(data + sent_total, len - sent_total, n) != IoResult::Ok) return false;
            sent_total += n;
        }
        return true;
    }

    std::size_t off = 0;
    while (off < len) {
        std::size_t nw = 0;
        TlsStatus st = c.tls->write(data + off, len - off, nw);
        if (!flush_tls_out(c)) return false;
        if (st == TlsStatus::Ok) {
            off += nw;
        } else if (st == TlsStatus::WantWrite) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

IoResult HttpClient::recv_bytes(Conn& c, std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    auto receive = [&](std::uint8_t* data, std::size_t size, std::size_t& n) {
        if (c.read_deadline) {
            const auto now = steady_now_ms();
            if (now >= c.read_deadline) return IoResult::Error;
            const auto remaining = static_cast<std::uint32_t>(c.read_deadline - now);
            if (remaining != c.read_timeout && !c.sock.set_recv_timeout_ms(remaining))
                return IoResult::Error;
            c.read_timeout = remaining;
        }
        return c.sock.recv_some(data, size, n);
    };
    if (!c.use_tls) {
        return receive(dst, cap, out_read);
    }

    alignas(64) thread_local std::uint8_t enc_tmp[16384];
    for (;;) {
        TlsStatus st = c.tls->read(dst, cap, out_read);
        if (st == TlsStatus::Ok) return IoResult::Ok;
        if (st == TlsStatus::Closed) return IoResult::Eof;
        if (st == TlsStatus::WantRead) {
            std::size_t nr = 0;
            IoResult r = receive(enc_tmp, sizeof(enc_tmp), nr);
            if (r != IoResult::Ok) return r;
            if (c.tls->feed_encrypted(enc_tmp, nr) != nr) return IoResult::Error;
            continue;
        }
        if (st == TlsStatus::WantWrite) {
            if (!flush_tls_out(c)) return IoResult::Error;
            continue;
        }
        return IoResult::Error;
    }
}

std::unique_ptr<HttpClient::Conn> HttpClient::acquire_conn(std::string_view host, std::uint16_t port,
                                                           bool use_tls, bool& was_pooled) noexcept {
    was_pooled = false;
    auto take_from = [&](PoolShard& sh, bool blocking) -> std::unique_ptr<Conn> {
        std::unique_lock<std::mutex> lk(sh.mu, std::defer_lock);
        if (blocking) lk.lock();
        else if (!lk.try_lock()) return nullptr;
        for (std::size_t i = sh.idle.size(); i-- > 0;) {
            Conn& c = *sh.idle[i];
            if (c.use_tls == use_tls && c.port == port && c.host == host && c.sock.valid()) {
                std::unique_ptr<Conn> out = std::move(sh.idle[i]);
                sh.idle[i] = std::move(sh.idle.back());
                sh.idle.pop_back();
                was_pooled = true;
                return out;
            }
        }
        return nullptr;
    };

    const std::size_t home = thread_shard_index();
    if (auto c = take_from(shards_[home], true)) return c;
    // Non-blocking steal from peer shards so shared pools remain effective on 64 cores.
    for (std::size_t step = 1; step < kPoolShards; ++step) {
        if (auto c = take_from(shards_[(home + step) & (kPoolShards - 1)], false)) return c;
    }

    auto c = std::make_unique<Conn>();
    if (!open_conn(*c, host, port, use_tls)) return nullptr;
    return c;
}

void HttpClient::release_conn(std::unique_ptr<Conn> c) noexcept {
    if (!c) return;
    // Drop previous response bytes immediately; cap idle buffer capacity.
    c->recv_buf.clear();
    if (c->recv_buf.capacity() > 65536) c->recv_buf.shrink_to_fit();
    const std::size_t home = thread_shard_index();
    bool pooled = false;
    {
        std::lock_guard<std::mutex> lk(shards_[home].mu);
        if (shards_[home].idle.size() < kMaxIdlePerShard) {
            shards_[home].idle.push_back(std::move(c));
            pooled = true;
        }
    }
    if (!pooled) close_conn(*c);
}

HttpClient::Attempt HttpClient::try_request(Conn& c, HttpMethod method, std::string_view host, std::uint16_t port,
                                            std::string_view path, std::string_view body,
                                            std::string_view content_type, bool keep_alive, bool use_tls,
                                            const Header* extra, std::size_t extra_count,
                                            const BodySink* sink) noexcept {
    Attempt att;
    ClientResponse& resp = att.resp;

    char host_stack[280];
    std::string host_heap;
    std::string_view host_hdr;
    const bool need_port = (!use_tls && port != 80) || (use_tls && port != 443);
    if (host.find(':') != std::string_view::npos && !host.starts_with('[')) {
        host_heap.reserve(host.size() + 8);
        host_heap.push_back('[');
        host_heap.append(host);
        host_heap.push_back(']');
        if (need_port) {
            host_heap.push_back(':');
            host_heap.append(std::to_string(port));
        }
        host_hdr = host_heap;
    } else if (!need_port) {
        host_hdr = host;
    } else if (host.size() <= sizeof(host_stack) - 7) {
        std::memcpy(host_stack, host.data(), host.size());
        host_stack[host.size()] = ':';
        const auto [p, ec] = std::to_chars(host_stack + host.size() + 1, host_stack + sizeof(host_stack), port);
        (void)ec;
        host_hdr = std::string_view(host_stack, static_cast<std::size_t>(p - host_stack));
    } else {
        host_heap.assign(host);
        host_heap.push_back(':');
        host_heap.append(std::to_string(port));
        host_hdr = host_heap;
    }

    // Exact wire size (mirrors Http1Builder::build_request) — the old
    // +256+64/extra guess could under-size the builder and fail requests
    // with long header values.
    auto digits10 = [](std::size_t v) noexcept {
        std::size_t d = 1;
        while (v >= 10) { v /= 10; ++d; }
        return d;
    };
    std::size_t need = method_to_string(method).size() + 1 +
                       (path.empty() ? 1 : path.size()) + 17 + host_hdr.size() + 2;
    if (!content_type.empty()) need += 12 + 2 + content_type.size() + 2;
    if (!body.empty()) need += 16 + digits10(body.size()) + 2;
    need += keep_alive ? 24 : 19;
    for (std::size_t i = 0; i < extra_count; ++i) {
        need += extra[i].name.size() + 2 + extra[i].value.size() + 2;
    }
    need += 2 + body.size();
    char stack_buf[4096];
    std::string heap_buf;
    char* req_ptr = stack_buf;
    std::size_t req_cap = sizeof(stack_buf);
    if (need > sizeof(stack_buf)) {
        heap_buf.resize(need);
        req_ptr = heap_buf.data();
        req_cap = heap_buf.size();
    }

    Http1Builder builder(req_ptr, req_cap);
    std::string_view wire = builder.build_request(method, path, host_hdr, body, content_type, keep_alive,
                                                  extra, extra_count);
    if (wire.empty()) return att;

    if (!send_bytes(c, reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size())) return att;

    c.read_deadline = timeout_ms_ ? steady_now_ms() + timeout_ms_ : 0;
    if (sink) {
        detail::ResponseReader reader(max_response_bytes_);
        std::uint8_t block[16384];
        for (;;) {
            std::size_t n = 0;
            auto io = recv_bytes(c, block, sizeof(block), n);
            if (io != IoResult::Ok && io != IoResult::Eof) return att;
            if (n) att.got_any_bytes = true;
            const auto result = io == IoResult::Eof ? reader.eof() :
                reader.feed({reinterpret_cast<const char*>(block), n}, *sink);
            if (result == ParseResult::Incomplete) continue;
            att.resp = std::move(reader.response);
            att.reusable = keep_alive && reader.reusable && io != IoResult::Eof;
            return att;
        }
    }
    constexpr std::size_t max_headers = 64 * 1024;
    std::size_t header_budget = max_headers;
    c.recv_buf.clear();
    std::string decoded;
    std::uint8_t tmp[16384];
    bool headers_done = false;
    bool is_chunked = false;
    Http1Parser::ChunkCursor chunks;
    bool has_cl = false;
    bool resp_keep_alive = false;
    std::size_t header_end_len = 0;
    std::size_t content_length = 0;

    for (;;) {
        std::size_t nread = 0;
        IoResult r = recv_bytes(c, tmp, sizeof(tmp), nread);
        if (r == IoResult::Ok) {
            c.recv_buf.append(reinterpret_cast<const char*>(tmp), nread);
            att.got_any_bytes = true;
        } else if (r == IoResult::Eof) {
            // EOF-delimited body (HTTP/1.0 or Connection: close without Content-Length).
            if (headers_done && !is_chunked && !has_cl) {
                c.recv_buf.erase(0, header_end_len);
                resp.body = std::move(c.recv_buf);
                resp.ok = true;
                att.reusable = false;
            }
            break;
        } else {
            return att;
        }

        // Parse headers only once, even if the body spans many reads. Consume
        // coalesced informational responses before waiting on the socket again.
        while (!headers_done) {
            HttpResponseView view;
            std::size_t consumed = 0;
            const auto pr = Http1Parser::parse_response(c.recv_buf, view, consumed, true);
            if (pr == ParseResult::Incomplete) {
                if (c.recv_buf.size() > header_budget) return att;
                break;
            }
            if (consumed > header_budget) return att;
            header_budget -= consumed;
            if (pr == ParseResult::Error) return att;
            if (view.status_code < 200 && view.status_code != 101) {
                c.recv_buf.erase(0, consumed);
                if (c.recv_buf.empty()) break;
                continue;
            }

            resp.status_code = view.status_code;
            resp.content_type.assign(view.get_header("Content-Type"));
            resp.location.assign(view.get_header("Location"));
            resp_keep_alive = keep_alive && view.keep_alive && view.status_code != 101;
            is_chunked = view.chunked;
            content_length = view.content_length;
            has_cl = content_length > 0 || !view.get_header("Content-Length").empty();
            header_end_len = consumed;
            resp.raw_headers.assign(c.recv_buf, 0, consumed);
            headers_done = true;

            if (method == HttpMethod::HEAD || view.status_code == 101 ||
                view.status_code == 204 || view.status_code == 304) {
                att.reusable = resp_keep_alive && c.recv_buf.size() == consumed;
                resp.ok = true;
                return att;
            }
        }
        if (!headers_done) continue;
        if (c.recv_buf.size() - header_end_len > max_response_bytes_ ||
            (has_cl && content_length > max_response_bytes_)) return att;
        if (has_cl) {
            const auto received = c.recv_buf.size() - header_end_len;
            if (received >= content_length) {
                resp.body.assign(c.recv_buf, header_end_len, content_length);
            } else {
                // Keep large bodies out of the pooled connection buffer. Bound
                // the initial allocation even for an untrusted Content-Length.
                constexpr std::size_t kInitialReserveLimit = 256 * 1024;
                decoded.reserve(std::min(content_length, kInitialReserveLimit));
                decoded.append(c.recv_buf, header_end_len, received);
                while (decoded.size() < content_length) {
                    std::size_t n = 0;
                    const auto cap = std::min(sizeof(tmp), content_length - decoded.size());
                    if (recv_bytes(c, tmp, cap, n) != IoResult::Ok || n == 0) return att;
                    decoded.append(reinterpret_cast<const char*>(tmp), n);
                }
                resp.body = std::move(decoded);
            }
            resp.ok = true;
            att.reusable = resp_keep_alive && received <= content_length;
            return att;
        }
        // Without either framing field, the response ends at EOF.
        if (is_chunked) {
            const auto size = c.recv_buf.size() - header_end_len;
            char* data = c.recv_buf.data() + header_end_len;
            const auto cr = Http1Parser::decode_chunked_inplace(data, size, size, chunks);
            if (cr == ParseResult::Complete) {
                // Transfer large decoded buffers to the caller. For tiny
                // payloads keep the reusable receive capacity in the pool.
                if (chunks.decoded >= 65536 && chunks.decoded >= c.recv_buf.capacity() / 4) {
                    c.recv_buf.resize(header_end_len + chunks.decoded);
                    c.recv_buf.erase(0, header_end_len);
                    resp.body = std::move(c.recv_buf);
                } else {
                    resp.body.assign(data, chunks.decoded);
                }
                resp.ok = true;
                att.reusable = resp_keep_alive && chunks.wire == size;
                return att;
            }
            if (cr == ParseResult::Error) {
                resp.ok = false;
                return att;
            }
        }
    }
    return att;
}

ClientResponse HttpClient::request(HttpMethod method,
                                   std::string_view host,
                                   std::uint16_t port,
                                   std::string_view path,
                                   std::string_view body,
                                   std::string_view content_type,
                                   bool keep_alive,
                                   bool use_tls,
                                   const Header* extra,
                                   std::size_t extra_count) noexcept {
    return request_impl(method, host, port, path, body, content_type, keep_alive, use_tls,
                        extra, extra_count, nullptr);
}

ClientResponse HttpClient::stream_get(std::string_view url, const BodySink& sink) noexcept {
    auto u = parse_url(url);
    if (!u.valid || !sink) return {};
    return request_impl(HttpMethod::GET, u.host, u.port, u.path, {}, {}, true, u.tls, nullptr, 0, &sink);
}

ClientResponse HttpClient::request_impl(HttpMethod method, std::string_view host, std::uint16_t port,
                                        std::string_view path, std::string_view body, std::string_view content_type,
                                        bool keep_alive, bool use_tls, const Header* extra,
                                        std::size_t extra_count, const BodySink* sink) noexcept {
    if (host.empty() || !port || (extra_count && !extra) || method == HttpMethod::UNKNOWN) return {};
    if (!Http1Parser::valid_response_field({"Content-Type", content_type})) return {};
    for (std::size_t i = 0; i < extra_count; ++i) {
        if (!Http1Parser::valid_response_field(extra[i]) ||
            simd::eq_icase(extra[i].name, "host")) return {};
    }
    // Zero-copy fast path: only materialize owning strings if a redirect occurs.
    std::string owned_host, owned_path, owned_body, owned_ct;
    std::string_view cur_host = host;
    std::string_view cur_path = path;
    std::string_view cur_body = body;
    std::string_view cur_ct   = content_type;
    std::uint16_t cur_port = port;
    bool cur_tls = use_tls;
    HttpMethod cur_method = method;
    const Header* cur_extra = extra;
    std::size_t cur_extra_count = extra_count;

    bool stale_retried = false;
    int redirects = 0;
    for (;;) {
        if (invalid_target(cur_host) || invalid_target(cur_path)) return {};
        bool was_pooled = false;
        std::unique_ptr<Conn> conn = acquire_conn(cur_host, cur_port, cur_tls, was_pooled);
        if (!conn) return {};

        Attempt att = try_request(*conn, cur_method, cur_host, cur_port, cur_path, cur_body, cur_ct,
                                  keep_alive, cur_tls, cur_extra, cur_extra_count, sink);
        if (!att.resp.ok) {
            close_conn(*conn);
            const bool idempotent = cur_method == HttpMethod::GET || cur_method == HttpMethod::HEAD ||
                                    cur_method == HttpMethod::PUT || cur_method == HttpMethod::DELETE_ ||
                                    cur_method == HttpMethod::OPTIONS;
            if (was_pooled && !stale_retried && idempotent && !att.got_any_bytes) {
                stale_retried = true; // peer closed an idle pooled conn: retry fresh
                continue;
            }
            return att.resp;
        }

        if (att.reusable) {
            release_conn(std::move(conn));
        } else {
            close_conn(*conn);
        }

        ClientResponse resp = std::move(att.resp);
        if (!follow_redirects_.load(std::memory_order_relaxed)) return resp;
        const int code = resp.status_code;
        const bool is_redirect = code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
        if (!is_redirect || resp.location.empty() || redirects >= 5) return resp;

        std::string loc = resp.location;
        if (const std::size_t hash = loc.find('#'); hash != std::string::npos) loc.resize(hash);

        std::string next_host(cur_host);
        std::uint16_t next_port = cur_port;
        bool next_tls = cur_tls;
        std::string next_path;
        if (loc.starts_with("//")) loc.insert(0, cur_tls ? "https:" : "http:");
        if (loc.starts_with("http://") || loc.starts_with("https://")) {
            ParsedUrl u = parse_url(loc);
            if (!u.valid) return resp;
            next_host = std::move(u.host);
            next_port = u.port;
            next_tls  = u.tls;
            next_path = std::move(u.path);
        } else if (!loc.empty() && loc[0] == '/') {
            next_path = std::move(loc);
        } else if (loc.starts_with('?')) {
            next_path = cur_path.substr(0, cur_path.find('?'));
            if (next_path.empty()) next_path = "/";
            next_path += loc;
        } else if (!loc.empty()) {
            const std::size_t slash = cur_path.substr(0, cur_path.find('?')).rfind('/');
            next_path = (slash == std::string_view::npos ? std::string("/") : std::string(cur_path.substr(0, slash + 1))) + loc;
        } else {
            return resp;
        }

        // Materialize body/ct only when actually following a redirect.
        if (owned_body.empty() && !cur_body.empty()) owned_body.assign(cur_body);
        if (owned_ct.empty() && !cur_ct.empty()) owned_ct.assign(cur_ct);

        // Method rewriting (RFC 9110 §15.4): 303 always GET (except HEAD);
        // 301/302 turn POST into GET; 307/308 preserve method and body.
        if (code == 303 && cur_method != HttpMethod::HEAD) {
            cur_method = HttpMethod::GET;
            owned_body.clear();
            owned_ct.clear();
        } else if ((code == 301 || code == 302) && cur_method == HttpMethod::POST) {
            cur_method = HttpMethod::GET;
            owned_body.clear();
            owned_ct.clear();
        }
        // Drop custom headers on any change of origin.
        if (next_host != cur_host || next_port != cur_port || cur_tls != next_tls) {
            cur_extra = nullptr;
            cur_extra_count = 0;
        }
        owned_host = std::move(next_host);
        owned_path = std::move(next_path);
        cur_host = owned_host;
        cur_path = owned_path;
        cur_body = owned_body;
        cur_ct   = owned_ct;
        cur_port = next_port;
        cur_tls  = next_tls;
        ++redirects;
    }
}

ClientResponse HttpClient::get(std::string_view url) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::GET, u.host, u.port, u.path, {}, {}, true, u.tls);
}

ClientResponse HttpClient::post(std::string_view url, std::string_view body,
                                std::string_view content_type) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::POST, u.host, u.port, u.path, body, content_type, true, u.tls);
}

ClientResponse HttpClient::put(std::string_view url, std::string_view body,
                               std::string_view content_type) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::PUT, u.host, u.port, u.path, body, content_type, true, u.tls);
}

ClientResponse HttpClient::head(std::string_view url) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::HEAD, u.host, u.port, u.path, {}, {}, true, u.tls);
}

ClientResponse HttpClient::del(std::string_view url) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::DELETE_, u.host, u.port, u.path, {}, {}, true, u.tls);
}

} // namespace chttp
