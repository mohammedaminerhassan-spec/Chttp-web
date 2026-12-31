#include "chttp/ws/ws_client.hpp"
#include "chttp/http/http1_parser.hpp"

#include <cstring>
#include <sys/random.h>
#include <cerrno>
#include <limits>

namespace chttp::ws {

namespace {

std::string make_random_ws_key() noexcept {
    static constexpr char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::uint8_t raw[16]{};
    if (::getrandom(raw, sizeof(raw), 0) != sizeof(raw)) return {};
    std::string out;
    out.reserve(24);
    for (std::size_t i = 0; i < 16; i += 3) {
        const std::uint32_t a = raw[i];
        const std::uint32_t b = (i + 1 < 16) ? raw[i + 1] : 0;
        const std::uint32_t c = (i + 2 < 16) ? raw[i + 2] : 0;
        const std::uint32_t n = (a << 16) | (b << 8) | c;
        out.push_back(kB64[(n >> 18) & 0x3F]);
        out.push_back(kB64[(n >> 12) & 0x3F]);
        out.push_back((i + 1 < 16) ? kB64[(n >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < 16) ? kB64[n & 0x3F] : '=');
    }
    return out;
}

} // namespace

bool WsClient::flush_tls_out() noexcept {
    if (!tls_) return true;
    alignas(64) thread_local std::uint8_t buf[16384];
    for (;;) {
        const std::size_t n = tls_->drain_encrypted(buf, sizeof(buf));
        if (n == 0) break;
        std::size_t off = 0;
        while (off < n) {
            std::size_t s = 0;
            if (sock_.send_some(buf + off, n - off, s) != IoResult::Ok) return false;
            off += s;
        }
    }
    return true;
}

bool WsClient::send_all(const std::uint8_t* data, std::size_t len) noexcept {
    if (use_tls_ && tls_) {
        std::size_t off = 0;
        while (off < len) {
            std::size_t nw = 0;
            const TlsStatus st = tls_->write(data + off, len - off, nw);
            if (!flush_tls_out()) return false;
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
    std::size_t sent = 0;
    while (sent < len) {
        std::size_t n = 0;
        IoResult r = sock_.send_some(data + sent, len - sent, n);
        if (r != IoResult::Ok) return false;
        sent += n;
    }
    return true;
}

IoResult WsClient::ws_recv(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!(use_tls_ && tls_)) return sock_.recv_some(dst, cap, out_read);
    alignas(64) thread_local std::uint8_t enc[16384];
    for (;;) {
        const TlsStatus st = tls_->read(dst, cap, out_read);
        if (st == TlsStatus::Ok) return IoResult::Ok;
        if (st == TlsStatus::Closed) return IoResult::Eof;
        if (st == TlsStatus::WantRead) {
            std::size_t nr = 0;
            const IoResult r = sock_.recv_some(enc, sizeof(enc), nr);
            if (r != IoResult::Ok) return r;
            if (tls_->feed_encrypted(enc, nr) != nr) return IoResult::Error;
            continue;
        }
        if (st == TlsStatus::WantWrite) {
            if (!flush_tls_out()) return IoResult::Error;
            continue;
        }
        return IoResult::Error;
    }
}

bool WsClient::connect(std::string_view host, std::uint16_t port, std::string_view path, bool use_tls) noexcept {
    close();
    net_init();
    sock_ = TcpSocket::connect_tcp(host, port, timeout_ms_, false);
    if (!sock_.valid()) return false;
    sock_.set_recv_timeout_ms(timeout_ms_);
    sock_.set_send_timeout_ms(timeout_ms_);

    use_tls_ = use_tls;
    if (use_tls_) {
        if (!tls_ready_) {
            if (!tls_ctx_.init_client(true, false)) {
                close();
                return false;
            }
            tls_ready_ = true;
        }
        tls_ = std::make_unique<TlsSession>(tls_ctx_, host);
        if (!tls_ || !tls_->valid()) {
            close();
            return false;
        }
        alignas(64) thread_local std::uint8_t hs_tmp[16384];
        for (;;) {
            const TlsStatus st = tls_->do_handshake();
            if (!flush_tls_out()) {
                close();
                return false;
            }
            if (st == TlsStatus::Ok) break;
            if (st == TlsStatus::WantRead) {
                std::size_t nr = 0;
                if (sock_.recv_some(hs_tmp, sizeof(hs_tmp), nr) != IoResult::Ok ||
                    tls_->feed_encrypted(hs_tmp, nr) != nr) {
                    close();
                    return false;
                }
            } else if (st == TlsStatus::WantWrite) {
                continue;
            } else {
                close();
                return false;
            }
        }
    }

    const std::string client_key = make_random_ws_key();
    const std::string expected_accept = compute_accept_key(client_key);
    if (client_key.empty()) return false;

    std::string req;
    req.reserve(256);
    req.append("GET ").append(path.empty() ? std::string_view("/") : path).append(" HTTP/1.1\r\n");
    req.append("Host: ");
    if (host.find(':') != std::string_view::npos && !host.starts_with('['))
        req.append("[").append(host).append("]");
    else req.append(host);
    if (port != 80) {
        req.push_back(':');
        req.append(std::to_string(port));
    }
    req.append("\r\nUpgrade: websocket\r\n"
               "Connection: Upgrade\r\n"
               "Sec-WebSocket-Key: ").append(client_key).append("\r\n"
               "Sec-WebSocket-Version: 13\r\n\r\n");

    if (!send_all(reinterpret_cast<const std::uint8_t*>(req.data()), req.size())) {
        close();
        return false;
    }

    recv_buf_.clear();
    recv_off_ = 0;
    std::uint8_t tmp[4096];
    for (;;) {
        std::size_t nread = 0;
        IoResult r = ws_recv(tmp, sizeof(tmp), nread);
        if (r != IoResult::Ok) {
            close();
            return false;
        }
        recv_buf_.insert(recv_buf_.end(), tmp, tmp + nread);

        HttpResponseView resp;
        std::size_t consumed = 0;
        std::string_view sv(reinterpret_cast<const char*>(recv_buf_.data()), recv_buf_.size());
        ParseResult pr = Http1Parser::parse_response(sv, resp, consumed);
        if (pr == ParseResult::Incomplete) continue;
        if (pr != ParseResult::Complete || resp.status_code != 101) {
            close();
            return false;
        }
        if (resp.get_header("Sec-WebSocket-Accept") != expected_accept ||
            !simd::eq_icase_lower_lit(resp.get_header("Upgrade"), "websocket")) {
            close();
            return false;
        }
        const std::string_view chdr = resp.get_header("Connection");
        bool has_upgrade = false;
        std::string_view cv = chdr;
        while (!cv.empty()) {
            const std::size_t comma = cv.find(',');
            std::string_view part = (comma == std::string_view::npos) ? cv : cv.substr(0, comma);
            while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
            while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
            if (simd::eq_icase_lower_lit(part, "upgrade")) { has_upgrade = true; break; }
            if (comma == std::string_view::npos) break;
            cv.remove_prefix(comma + 1);
        }
        if (!has_upgrade) {
            close();
            return false;
        }
        // Preserve any trailing WebSocket bytes sent immediately after 101
        recv_off_ = consumed;
        if (recv_off_ >= recv_buf_.size()) {
            recv_buf_.clear();
            recv_off_ = 0;
        }
        open_ = true;
        return true;
    }
}

bool WsClient::send_raw_frame(Opcode op, const void* data, std::size_t len, bool fin) noexcept {
    if (!open_) return false;
    std::uint8_t key[4];
    if (::getrandom(key, sizeof(key), 0) != sizeof(key)) return false;

    if (len > (std::numeric_limits<std::size_t>::max)() - 16 ||
        (len > 0 && data == nullptr)) return false;
    const std::size_t need = len + 16;
    if (send_buf_.size() < need) send_buf_.resize(need);
    const std::size_t flen = encode_frame(send_buf_.data(), send_buf_.size(), op, data, len, fin, true, key);
    if (flen == 0) return false;
    return send_all(send_buf_.data(), flen);
}

bool WsClient::send_fragments(Opcode op, std::string_view bytes, std::size_t chunk) noexcept {
    if (!open_ || !chunk) return false;
    do {
        const bool last = bytes.size() <= chunk;
        if (!send_raw_frame(op, bytes.data(), last ? bytes.size() : chunk, last)) {
            // Never append a new message after a partial frame write.
            open_ = false;
            close();
            return false;
        }
        if (last) return true;
        bytes.remove_prefix(chunk);
        op = Opcode::Continuation;
    } while (true);
}

bool WsClient::send_text_fragmented(std::string_view text, std::size_t chunk) noexcept {
    return open_ && chunk && validate_utf8(text) && send_fragments(Opcode::Text, text, chunk);
}

bool WsClient::send_binary_fragmented(std::string_view bytes, std::size_t chunk) noexcept {
    return send_fragments(Opcode::Binary, bytes, chunk);
}

bool WsClient::send_text(std::string_view text) noexcept {
    return send_raw_frame(Opcode::Text, text.data(), text.size());
}

bool WsClient::send_binary(const void* data, std::size_t len) noexcept {
    return send_raw_frame(Opcode::Binary, data, len);
}

bool WsClient::send_ping(std::string_view payload) noexcept {
    if (payload.size() > 125) return false; // control frames max 125 B (don't truncate silently)
    return send_raw_frame(Opcode::Ping, payload.data(), payload.size());
}

bool WsClient::recv_message(Opcode& out_opcode, std::string& out_payload) noexcept {
    if (!open_) return false;
    std::uint8_t tmp[8192];
    // Fragmented-message reassembly state (RFC 6455 §5.4): this call loops
    // until one complete message is assembled, so locals suffice.
    std::string frag;
    Opcode frag_opcode = Opcode::Text;
    bool in_frag = false;
    constexpr std::size_t kMaxMessageSize = 16 * 1024 * 1024;

    for (;;) {
        if (recv_off_ < recv_buf_.size()) {
            Frame f;
            std::size_t consumed = 0;
            DecodeStatus st = decode_frame(recv_buf_.data() + recv_off_, recv_buf_.size() - recv_off_, f, consumed, true, kMaxMessageSize - frag.size());
            if (st == DecodeStatus::Error) {
                close();
                return false;
            }
            if (st == DecodeStatus::Complete) {
                // RFC 6455 requires server-to-client frames to be unmasked.
                if (f.masked) {
                    close();
                    return false;
                }
                recv_off_ += consumed;
                // f.payload borrows recv_buf_. Only compact when the next
                // read is needed, after this frame has been consumed.
                if (f.payload_len > kMaxMessageSize) {
                    close();
                    return false;
                }
                if (f.opcode == Opcode::Close) {
                    close();
                    return false;
                }
                if (f.opcode == Opcode::Ping) {
                    send_raw_frame(Opcode::Pong, f.payload, f.payload_len < 125 ? f.payload_len : 125);
                    continue;
                }
                if (f.opcode == Opcode::Pong) {
                    continue;
                }
                if (f.opcode == Opcode::Continuation) {
                    if (!in_frag || frag.size() > kMaxMessageSize ||
                        f.payload_len > kMaxMessageSize - frag.size()) {
                        close();
                        return false;
                    }
                    frag.append(reinterpret_cast<const char*>(f.payload), f.payload_len);
                    if (!f.fin) continue;
                    if (frag_opcode == Opcode::Text && !validate_utf8(frag)) {
                        close();
                        return false;
                    }
                    out_opcode = frag_opcode;
                    out_payload = std::move(frag);
                    return true;
                }
                if (in_frag) { // new data frame inside a fragmented message
                    close();
                    return false;
                }
                if (!f.fin) {
                    if (f.payload_len > kMaxMessageSize) {
                        close();
                        return false;
                    }
                    in_frag = true;
                    frag_opcode = f.opcode;
                    frag.assign(reinterpret_cast<const char*>(f.payload), f.payload_len);
                    continue;
                }
                if (f.opcode == Opcode::Text && !validate_utf8(f.as_text())) {
                    close();
                    return false;
                }
                out_opcode = f.opcode;
                out_payload.assign(reinterpret_cast<const char*>(f.payload), f.payload_len);
                return true;
            }
        }

        if (recv_buf_.size() - recv_off_ > kMaxMessageSize + 14) {
            close();
            return false;
        }
        if (recv_off_ == recv_buf_.size()) {
            recv_buf_.clear();
            recv_off_ = 0;
        } else if (recv_off_ > 4096 && recv_off_ * 2 >= recv_buf_.size()) {
            recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(recv_off_));
            recv_off_ = 0;
        }

        std::size_t nread = 0;
        IoResult r = ws_recv(tmp, sizeof(tmp), nread);
        if (r != IoResult::Ok) {
            close();
            return false;
        }
        recv_buf_.insert(recv_buf_.end(), tmp, tmp + nread);
    }
}

void WsClient::close() noexcept {
    if (open_) {
        send_raw_frame(Opcode::Close, nullptr, 0);
        open_ = false;
    }
    if (tls_) {
        tls_->shutdown();
        flush_tls_out();
        tls_.reset();
    }
    use_tls_ = false;
    sock_.close();
    recv_buf_.clear();
    if (recv_buf_.capacity() > 65536) recv_buf_.shrink_to_fit();
    send_buf_.clear();
    if (send_buf_.capacity() > 65536) send_buf_.shrink_to_fit();
    recv_off_ = 0;
}

} // namespace chttp::ws
