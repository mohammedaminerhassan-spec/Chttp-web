#include "chttp/http/http3_client.hpp"

#include <nghttp3/nghttp3.h>
#include <openssl/quic.h>
#include <openssl/x509v3.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <poll.h>
#include <sys/socket.h>

namespace chttp {
namespace {
using Stream = std::unique_ptr<SSL, decltype(&SSL_free)>;
using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using Codec = std::unique_ptr<nghttp3_conn, decltype(&nghttp3_conn_del)>;

struct Transfer {
    const BodySink& sink;
    std::size_t remaining;
    std::uint64_t deadline;
    ClientResponse response{};
    std::size_t header_budget = 65536;
    bool done = false;
    int fd = -1;
    Stream connection{nullptr, SSL_free};
    Codec codec{nullptr, nghttp3_conn_del};
    std::vector<Stream> streams;

    Transfer(const BodySink& callback, std::size_t limit, std::uint64_t until)
        : sink(callback), remaining(limit), deadline(until) {}

    static int header(nghttp3_conn*, std::int64_t, std::int32_t, nghttp3_rcbuf* name,
                      nghttp3_rcbuf* value, std::uint8_t, void* user, void*) {
        auto& self = *static_cast<Transfer*>(user);
        auto view = [](nghttp3_rcbuf* field) {
            auto v = nghttp3_rcbuf_get_buf(field);
            return std::string_view(reinterpret_cast<const char*>(v.base), v.len);
        };
        auto key = view(name);
        auto val = view(value);
        if (key.size() + val.size() + 4 > self.header_budget) return NGHTTP3_ERR_CALLBACK_FAILURE;
        self.header_budget -= key.size() + val.size() + 4;
        auto& resp = self.response;
        if (key == ":status") {
            auto end = val.data() + val.size();
            auto result = std::from_chars(val.data(), end, resp.status_code);
            if (result.ec != std::errc{} || result.ptr != end) return NGHTTP3_ERR_CALLBACK_FAILURE;
            resp.raw_headers = "HTTP/3 " + std::string(val) + "\r\n";
            resp.location.clear();
            resp.content_type.clear();
        } else {
            if (key == "content-type") resp.content_type = val;
            if (key == "location") resp.location = val;
            resp.raw_headers.append(key).append(": ").append(val).append("\r\n");
        }
        return 0;
    }

    static int receive(nghttp3_conn*, std::int64_t, const std::uint8_t* data, std::size_t n,
                       void* user, void*) {
        auto& self = *static_cast<Transfer*>(user);
        if (n > self.remaining) return NGHTTP3_ERR_CALLBACK_FAILURE;
        self.remaining -= n;
        std::string_view bytes(reinterpret_cast<const char*>(data), n);
        if (!self.sink) self.response.body.append(bytes);
        else if (self.response.status_code >= 200 && self.response.status_code < 300 &&
                 !self.sink(bytes)) return NGHTTP3_ERR_CALLBACK_FAILURE;
        return 0;
    }

    static int end(nghttp3_conn*, std::int64_t id, void* user, void*) {
        if (id == 0) static_cast<Transfer*>(user)->done = true;
        return 0;
    }

    bool wait() {
        SSL* ssl = connection.get();
        const auto now = steady_now_ms();
        if (now >= deadline) return false;
        timeval tv{};
        int infinite = 0;
        if (!SSL_get_event_timeout(ssl, &tv, &infinite)) return false;
        auto delay = std::min<std::uint64_t>(deadline - now, 1000);
        if (!infinite) delay = std::min<std::uint64_t>(delay, tv.tv_sec * 1000 + (tv.tv_usec + 999) / 1000);
        pollfd event{fd, POLLIN, 0};
        if (SSL_net_write_desired(ssl)) event.events |= POLLOUT;
        if (::poll(&event, 1, static_cast<int>(delay)) < 0 && errno != EINTR) return false;
        return SSL_handle_events(ssl) == 1;
    }

    bool open(SSL_CTX* ctx, const ParsedUrl& target) {
        BIO_ADDRINFO* raw = nullptr;
        if (!BIO_lookup_ex(target.host.c_str(), std::to_string(target.port).c_str(), BIO_LOOKUP_CLIENT,
                           AF_UNSPEC, SOCK_DGRAM, 0, &raw)) return false;
        std::unique_ptr<BIO_ADDRINFO, decltype(&BIO_ADDRINFO_free)> addresses(raw, BIO_ADDRINFO_free);
        for (auto* ai = static_cast<const BIO_ADDRINFO*>(raw); ai; ai = BIO_ADDRINFO_next(ai)) {
            fd = BIO_socket(BIO_ADDRINFO_family(ai), SOCK_DGRAM, 0, 0);
            if (fd < 0) continue;
            auto peer = BIO_ADDRINFO_address(ai);
            if (!BIO_connect(fd, peer, 0) || !BIO_socket_nbio(fd, 1)) {
                BIO_closesocket(fd);
                continue;
            }
            connection.reset(SSL_new(ctx));
            auto ssl = connection.get();
            auto* bio = ssl ? BIO_new_dgram(fd, BIO_CLOSE) : nullptr;
            if (!bio) {
                BIO_closesocket(fd);
                return false;
            }
            SSL_set_bio(ssl, bio, bio);
            const unsigned char alpn[] = {2, 'h', '3'};
            if (!SSL_set1_initial_peer_addr(ssl, peer) || !SSL_set_blocking_mode(ssl, 0) ||
                !SSL_set_default_stream_mode(ssl, SSL_DEFAULT_STREAM_MODE_NONE) ||
                !SSL_set_incoming_stream_policy(ssl, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0) ||
                SSL_set_alpn_protos(ssl, alpn, sizeof(alpn)) != 0) return false;
            if (!X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), target.host.c_str())) {
                if (!SSL_set_tlsext_host_name(ssl, target.host.c_str()) ||
                    !SSL_set1_host(ssl, target.host.c_str())) return false;
            }
            for (;;) {
                int rc = SSL_connect(ssl);
                if (rc == 1) break;
                int err = SSL_get_error(ssl, rc);
                if ((err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) || !wait()) return false;
            }
            const unsigned char* selected = nullptr;
            unsigned int n = 0;
            SSL_get0_alpn_selected(ssl, &selected, &n);
            return n == 2 && selected[0] == 'h' && selected[1] == '3' && SSL_get_verify_result(ssl) == X509_V_OK;
        }
        return false;
    }

    bool submit(const ParsedUrl& target) {
        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        settings.max_field_section_size = header_budget;
        nghttp3_callbacks callbacks{};
        callbacks.recv_header = header;
        callbacks.recv_data = receive;
        callbacks.end_stream = end;
        nghttp3_conn* raw = nullptr;
        if (nghttp3_conn_client_new(&raw, &callbacks, &settings, nullptr, this)) return false;
        codec.reset(raw);
        // Open control, QPACK encoder/decoder and the first request stream.
        for (int i = 0; i < 4; ++i) {
            streams.emplace_back(SSL_new_stream(connection.get(), i < 3 ? SSL_STREAM_FLAG_UNI : 0), SSL_free);
            if (!streams.back()) return false;
        }
        auto id = [&](int i) { return static_cast<std::int64_t>(SSL_get_stream_id(streams[i].get())); };
        if (nghttp3_conn_bind_control_stream(raw, id(0)) ||
            nghttp3_conn_bind_qpack_streams(raw, id(1), id(2)) || id(3) != 0) return false;
        std::string authority = target.host;
        if (authority.find(':') != authority.npos) authority = "[" + authority + "]";
        if (target.port != 443) authority += ":" + std::to_string(target.port);
        auto field = [](std::string_view key, std::string_view value) {
            return nghttp3_nv{reinterpret_cast<const std::uint8_t*>(key.data()),
                              reinterpret_cast<const std::uint8_t*>(value.data()),
                              key.size(), value.size(), NGHTTP3_NV_FLAG_NONE};
        };
        nghttp3_nv headers[] = {field(":method", "GET"), field(":scheme", "https"),
                                field(":authority", authority), field(":path", target.path)};
        return nghttp3_conn_submit_request(raw, id(3), headers, 4, nullptr, nullptr) == 0;
    }

    bool send() {
        while (steady_now_ms() < deadline) {
            nghttp3_vec vec[8];
            std::int64_t id = -1;
            int fin = 0;
            auto count = nghttp3_conn_writev_stream(codec.get(), &id, &fin, vec, 8);
            if (count < 0) return false;
            if (id < 0) return true;
            SSL* stream = nullptr;
            for (auto& candidate : streams) {
                if (SSL_get_stream_id(candidate.get()) == static_cast<std::uint64_t>(id))
                    stream = candidate.get();
            }
            if (!stream) return false;
            std::size_t written = 0;
            for (nghttp3_ssize i = 0; i < count; ++i) {
                std::size_t n = 0;
                if (!vec[i].len) continue;
                while (!SSL_write_ex(stream, vec[i].base, vec[i].len, &n)) {
                    int err = SSL_get_error(stream, 0);
                    if ((err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) || !wait()) return false;
                }
                written += n;
                if (n < vec[i].len) {
                    fin = 0;
                    break;
                }
            }
            if (fin && !SSL_stream_conclude(stream, 0)) return false;
            if (nghttp3_conn_add_write_offset(codec.get(), id, written)) return false;
        }
        return false;
    }

    bool run() {
        std::array<std::uint8_t, 16384> data;
        while (steady_now_ms() < deadline) {
            if (!send() || !SSL_handle_events(connection.get())) return false;
            while (SSL_get_accept_stream_queue_len(connection.get())) {
                Stream incoming(SSL_accept_stream(connection.get(), SSL_ACCEPT_STREAM_NO_BLOCK), SSL_free);
                if (!incoming || streams.size() >= 32 || (SSL_get_stream_id(incoming.get()) & 3) != 3)
                    return false;
                streams.push_back(std::move(incoming));
            }
            bool progress = false;
            for (std::size_t i = 3; i < streams.size(); ++i) {
                SSL* stream = streams[i].get();
                auto id = static_cast<std::int64_t>(SSL_get_stream_id(stream));
                std::size_t n = 0;
                int rc = SSL_read_ex(stream, data.data(), data.size(), &n);
                int err = rc ? SSL_ERROR_NONE : SSL_get_error(stream, rc);
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) continue;
                bool fin = err == SSL_ERROR_ZERO_RETURN;
                if (!rc && !fin) return false;
                if (nghttp3_conn_read_stream(codec.get(), id, data.data(), n, fin) < 0) return false;
                if (done) return response.status_code >= 200;
                if (fin) return false;
                progress = true;
            }
            if (!progress && !wait()) return false;
        }
        return false;
    }
};
} // namespace

ClientResponse Http3Client::get(std::string_view url, const BodySink& sink) const {
    if (url.size() > 65536 || !timeout_) return {};
    auto target = HttpClient::parse_url(url);
    if (!target.valid || !target.tls || !target.port) return {};
    Context ctx(SSL_CTX_new(OSSL_QUIC_client_method()), SSL_CTX_free);
    if (!ctx || !SSL_CTX_set_default_verify_paths(ctx.get())) return {};
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
    Transfer transfer{sink, limit_, steady_now_ms() + timeout_};
    if (!transfer.open(ctx.get(), target) || !transfer.submit(target) || !transfer.run()) return {};
    transfer.response.ok = true;
    transfer.response.raw_headers.append("\r\n");
    return std::move(transfer.response);
}
} // namespace chttp
