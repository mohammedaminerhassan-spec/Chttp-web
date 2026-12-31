#include "chttp/http/http3_server.hpp"

#include <nghttp3/nghttp3.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unordered_map>
#include <vector>

namespace chttp {
namespace {

using SslCtxPtr  = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using SslPtr     = std::unique_ptr<SSL, decltype(&SSL_free)>;
using NgHttp3Ptr = std::unique_ptr<nghttp3_conn, decltype(&nghttp3_conn_del)>;

int select_h3_alpn(SSL*, const unsigned char** out, unsigned char* outlen,
                   const unsigned char* in, unsigned int inlen, void*) noexcept {
    static constexpr unsigned char kH3[] = {2, 'h', '3'};
    if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen,
                              kH3, sizeof(kH3), in, inlen) == OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_NOACK;
}

struct H3StreamData {
    std::string method;
    std::string path;
    std::string body;
    std::size_t header_bytes = 0;
    std::string resp_status;
    std::string resp_content_type;
    std::string resp_body;
    std::size_t resp_offset = 0;
    std::vector<Header> req_headers;
};

struct H3ConnState {
    const Http3ServerConfig& cfg;
    const Router& router;
    SslPtr conn;
    NgHttp3Ptr codec{nullptr, nghttp3_conn_del};
    std::unordered_map<std::int64_t, SslPtr> streams;
    std::unordered_map<std::int64_t, H3StreamData> reqs;
    std::vector<std::int64_t> scratch_ids;
    bool closed = false;

    static std::string_view fast_status_str(int code, std::string& fallback) noexcept {
        switch (code) {
            case 200: return "200";
            case 201: return "201";
            case 204: return "204";
            case 301: return "301";
            case 302: return "302";
            case 304: return "304";
            case 400: return "400";
            case 401: return "401";
            case 403: return "403";
            case 404: return "404";
            case 413: return "413";
            case 429: return "429";
            case 500: return "500";
            default:
                fallback = std::to_string(code);
                return fallback;
        }
    }

    H3ConnState(const Http3ServerConfig& c, const Router& r, SslPtr ssl)
        : cfg(c), router(r), conn(std::move(ssl)) {}

    static int on_begin_headers(nghttp3_conn*, std::int64_t id, void* user, void*) {
        auto& self = *static_cast<H3ConnState*>(user);
        if (self.reqs.size() >= 128) return NGHTTP3_ERR_CALLBACK_FAILURE;
        self.reqs.emplace(id, H3StreamData{});
        return 0;
    }

    static int on_recv_header(nghttp3_conn*, std::int64_t id, std::int32_t,
                              nghttp3_rcbuf* name, nghttp3_rcbuf* value,
                              std::uint8_t, void* user, void*) {
        auto& self = *static_cast<H3ConnState*>(user);
        auto it = self.reqs.find(id);
        if (it == self.reqs.end()) return 0;
        auto to_sv = [](nghttp3_rcbuf* b) {
            const auto v = nghttp3_rcbuf_get_buf(b);
            return std::string_view(reinterpret_cast<const char*>(v.base), v.len);
        };
        const std::string_view k = to_sv(name);
        const std::string_view v = to_sv(value);
        auto& st = it->second;
        if (k.size() + v.size() + 4 > self.cfg.max_header_size - std::min(self.cfg.max_header_size, st.header_bytes)) {
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        st.header_bytes += k.size() + v.size() + 4;
        if (k == ":method") st.method = v;
        else if (k == ":path") st.path = v;
        else if (st.req_headers.size() < kMaxHeaders) {
            st.req_headers.push_back({k, v});
        }
        return 0;
    }

    static int on_recv_data(nghttp3_conn*, std::int64_t id,
                            const std::uint8_t* data, std::size_t datalen,
                            void* user, void*) {
        auto& self = *static_cast<H3ConnState*>(user);
        auto it = self.reqs.find(id);
        if (it == self.reqs.end()) return 0;
        auto& st = it->second;
        if (datalen > self.cfg.max_body_size - std::min(self.cfg.max_body_size, st.body.size())) {
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        st.body.append(reinterpret_cast<const char*>(data), datalen);
        return 0;
    }

    static nghttp3_ssize read_body(nghttp3_conn*, std::int64_t, nghttp3_vec* vec,
                                   std::size_t veccnt, std::uint32_t* pflags,
                                   void*, void* stream_user) {
        auto& st = *static_cast<H3StreamData*>(stream_user);
        if (veccnt == 0) return 0;
        const std::size_t rem = st.resp_body.size() - st.resp_offset;
        if (rem == 0) {
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }
        vec[0].base = reinterpret_cast<std::uint8_t*>(st.resp_body.data() + st.resp_offset);
        vec[0].len = rem;
        st.resp_offset += rem;
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 1;
    }

    static int on_end_stream(nghttp3_conn* h3, std::int64_t id, void* user, void*) {
        auto& self = *static_cast<H3ConnState*>(user);
        auto it = self.reqs.find(id);
        if (it == self.reqs.end()) return 0;
        auto& st = it->second;

        HttpRequest req{};
        req.method = parse_method(st.method);
        req.target = st.path;
        const std::size_t q = st.path.find('?');
        req.path = (q == std::string::npos) ? std::string_view(st.path) : std::string_view(st.path).substr(0, q);
        if (q != std::string::npos) req.query = std::string_view(st.path).substr(q + 1);
        req.body = st.body;
        for (const auto& h : st.req_headers) {
            (void)req.headers.push_back(h);
        }

        Response resp{};
        if (const auto* entry = self.router.match_entry(req.method, req.path, req.params)) {
            self.router.dispatch(entry, req, resp);
        } else {
            resp.text("Not Found", 404);
        }

        const std::string_view status_sv = fast_status_str(resp.status_code, st.resp_status);
        st.resp_content_type = resp.content_type;
        st.resp_body = std::string(resp.body());
        st.resp_offset = 0;

        auto nv = [](std::string_view k, std::string_view v) {
            return nghttp3_nv{
                reinterpret_cast<const std::uint8_t*>(k.data()),
                reinterpret_cast<const std::uint8_t*>(v.data()),
                k.size(), v.size(), NGHTTP3_NV_FLAG_NONE
            };
        };
        const std::string len_str = std::to_string(st.resp_body.size());
        nghttp3_nv headers[] = {
            nv(":status", status_sv),
            nv("content-type", st.resp_content_type.empty() ? "text/plain" : st.resp_content_type),
            nv("content-length", len_str)
        };
        nghttp3_data_reader reader{read_body};
        if (nghttp3_conn_set_stream_user_data(h3, id, &st) != 0) return NGHTTP3_ERR_CALLBACK_FAILURE;
        return nghttp3_conn_submit_response(h3, id, headers, 3, &reader) == 0 ? 0 : NGHTTP3_ERR_CALLBACK_FAILURE;
    }

    static int on_stream_close(nghttp3_conn*, std::int64_t id, std::uint64_t, void* user, void*) {
        auto& self = *static_cast<H3ConnState*>(user);
        self.reqs.erase(id);
        self.streams.erase(id);
        return 0;
    }

    bool init_codec() noexcept {
        nghttp3_callbacks cbs{};
        cbs.begin_headers = on_begin_headers;
        cbs.recv_header = on_recv_header;
        cbs.recv_data = on_recv_data;
        cbs.end_stream = on_end_stream;
        cbs.stream_close = on_stream_close;

        nghttp3_settings settings{};
        nghttp3_settings_default(&settings);
        settings.max_field_section_size = cfg.max_header_size;

        nghttp3_conn* raw = nullptr;
        if (nghttp3_conn_server_new(&raw, &cbs, &settings, nullptr, this) != 0) return false;
        codec.reset(raw);
        return true;
    }

    void flush_out() noexcept {
        nghttp3_vec vec[8];
        for (;;) {
            std::int64_t id = -1;
            int fin = 0;
            const auto cnt = nghttp3_conn_writev_stream(codec.get(), &id, &fin, vec, 8);
            if (cnt <= 0 || id < 0) break;
            auto it = streams.find(id);
            if (it == streams.end()) break;
            SSL* s = it->second.get();
            std::size_t written = 0;
            for (nghttp3_ssize i = 0; i < cnt; ++i) {
                std::size_t n = 0;
                if (vec[i].len == 0) continue;
                if (!SSL_write_ex(s, vec[i].base, vec[i].len, &n)) break;
                written += n;
                if (n < vec[i].len) {
                    fin = 0;
                    break;
                }
            }
            if (written > 0) {
                (void)nghttp3_conn_add_write_offset(codec.get(), id, written);
            }
            if (fin) (void)SSL_stream_conclude(s, 0);
        }
    }

    void step() noexcept {
        if (closed) return;
        (void)SSL_handle_events(conn.get());
        if (SSL_get_shutdown(conn.get()) != 0) {
            closed = true;
            return;
        }
        while (SSL_get_accept_stream_queue_len(conn.get()) > 0) {
            SslPtr incoming(SSL_accept_stream(conn.get(), SSL_ACCEPT_STREAM_NO_BLOCK), SSL_free);
            if (!incoming) break;
            const auto id = static_cast<std::int64_t>(SSL_get_stream_id(incoming.get()));
            streams.emplace(id, std::move(incoming));
        }

        std::array<std::uint8_t, 16384> buf{};
        scratch_ids.clear();
        for (const auto& [id, _] : streams) scratch_ids.push_back(id);

        for (std::int64_t id : scratch_ids) {
            auto it = streams.find(id);
            if (it == streams.end()) continue;
            SSL* s = it->second.get();
            std::size_t n = 0;
            const int rc = SSL_read_ex(s, buf.data(), buf.size(), &n);
            const int err = rc ? SSL_ERROR_NONE : SSL_get_error(s, rc);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) continue;
            const bool fin = (err == SSL_ERROR_ZERO_RETURN);
            if (!rc && !fin) continue;
            if (n > 0 || fin) {
                (void)nghttp3_conn_read_stream(codec.get(), id, buf.data(), n, fin ? 1 : 0);
            }
        }
        flush_out();
    }
};

} // namespace

bool Http3Server::run() noexcept {
    if (cfg_.cert_pem_path.empty() || cfg_.key_pem_path.empty() || cfg_.port == 0) {
        return false;
    }

    SslCtxPtr ctx(SSL_CTX_new(OSSL_QUIC_server_method()), SSL_CTX_free);
    if (!ctx) return false;
    if (SSL_CTX_use_certificate_chain_file(ctx.get(), cfg_.cert_pem_path.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx.get(), cfg_.key_pem_path.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx.get()) != 1) {
        return false;
    }
    SSL_CTX_set_alpn_select_cb(ctx.get(), select_h3_alpn, nullptr);

    BIO_ADDRINFO* raw_ai = nullptr;
    if (!BIO_lookup_ex(cfg_.host.c_str(), std::to_string(cfg_.port).c_str(),
                       BIO_LOOKUP_SERVER, AF_UNSPEC, SOCK_DGRAM, 0, &raw_ai) || !raw_ai) {
        return false;
    }
    std::unique_ptr<BIO_ADDRINFO, decltype(&BIO_ADDRINFO_free)> ai(raw_ai, BIO_ADDRINFO_free);

    const int fd = BIO_socket(BIO_ADDRINFO_family(raw_ai), SOCK_DGRAM, 0, 0);
    if (fd < 0) return false;
    if (!BIO_listen(fd, BIO_ADDRINFO_address(raw_ai), 0) || !BIO_socket_nbio(fd, 1)) {
        BIO_closesocket(fd);
        return false;
    }

    SslPtr listener(SSL_new_listener(ctx.get(), 0), SSL_free);
    BIO* bio = listener ? BIO_new_dgram(fd, BIO_CLOSE) : nullptr;
    if (!bio) {
        BIO_closesocket(fd);
        return false;
    }
    SSL_set_bio(listener.get(), bio, bio);
    if (!SSL_listen(listener.get())) return false;

    std::vector<std::unique_ptr<H3ConnState>> conns;
    while (!stop_requested()) {
        // Compute tightest QUIC event timeout across active connections.
        int wait_ms = conns.empty() ? 20 : 10;
        for (const auto& c : conns) {
            timeval tv{};
            int is_inf = 0;
            if (SSL_get_event_timeout(c->conn.get(), &tv, &is_inf) && !is_inf) {
                const int ms = static_cast<int>(tv.tv_sec * 1000 + (tv.tv_usec + 999) / 1000);
                if (ms < wait_ms) wait_ms = ms > 0 ? ms : 0;
            }
        }
        pollfd pfd{fd, POLLIN, 0};
        (void)::poll(&pfd, 1, wait_ms);
        (void)SSL_handle_events(listener.get());

        while (conns.size() < cfg_.max_conns) {
            SslPtr accepted(SSL_accept_connection(listener.get(), SSL_ACCEPT_CONNECTION_NO_BLOCK), SSL_free);
            if (!accepted) break;
            auto st = std::make_unique<H3ConnState>(cfg_, router_, std::move(accepted));
            if (st->init_codec()) {
                conns.push_back(std::move(st));
            }
        }
        for (std::size_t i = 0; i < conns.size(); ) {
            conns[i]->step();
            if (conns[i]->closed) {
                // Swap-and-pop reap prevents memory leaks on closed QUIC connections.
                conns[i] = std::move(conns.back());
                conns.pop_back();
            } else {
                ++i;
            }
        }
    }
    return true;
}

} // namespace chttp
