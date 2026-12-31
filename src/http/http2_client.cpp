#include "chttp/http/http2_client.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/http/http1_parser.hpp"
#include "chttp/http/http2_codec.hpp"
#include "chttp/tls/tls_context.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <poll.h>
#include <string>
#include <vector>

namespace chttp {

#if defined(CHTTP_ENABLE_TLS) && CHTTP_ENABLE_TLS

namespace {

bool wait_fd(chttp_socket_t fd, short events, std::uint64_t deadline_ms) noexcept {
    const std::uint64_t now = steady_now_ms();
    if (now >= deadline_ms) return false;
    const int wait_ms = static_cast<int>(std::min<std::uint64_t>(deadline_ms - now, 1000));
    pollfd pfd{fd, events, 0};
    return ::poll(&pfd, 1, wait_ms) > 0;
}

bool flush_tls(TcpSocket& sock, TlsSession& tls, std::uint64_t deadline_ms) noexcept {
    std::array<std::uint8_t, 16384> out{};
    for (;;) {
        const std::size_t avail = tls.drain_encrypted(out.data(), out.size());
        if (avail == 0) return true;
        std::size_t off = 0;
        while (off < avail) {
            std::size_t sent = 0;
            const IoResult r = sock.send_some(out.data() + off, avail - off, sent);
            if (r == IoResult::Ok) {
                off += sent;
            } else if (r == IoResult::WouldBlock) {
                if (!wait_fd(sock.native_handle(), POLLOUT, deadline_ms)) return false;
            } else {
                return false;
            }
        }
    }
}

bool send_h2_bytes(TcpSocket& sock, TlsSession& tls,
                   const std::uint8_t* data, std::size_t len,
                   std::uint64_t deadline_ms) noexcept {
    std::size_t off = 0;
    while (off < len && steady_now_ms() < deadline_ms) {
        std::size_t written = 0;
        const TlsStatus st = tls.write(data + off, len - off, written);
        if (!flush_tls(sock, tls, deadline_ms)) return false;
        if (st == TlsStatus::Ok) {
            off += written;
        } else if (st == TlsStatus::WantWrite) {
            if (!wait_fd(sock.native_handle(), POLLOUT, deadline_ms)) return false;
        } else if (st == TlsStatus::WantRead) {
            std::array<std::uint8_t, 4096> enc{};
            std::size_t n = 0;
            const IoResult r = sock.recv_some(enc.data(), enc.size(), n);
            if (r == IoResult::Ok) {
                if (tls.feed_encrypted(enc.data(), n) != n) return false;
            } else if (r == IoResult::WouldBlock) {
                if (!wait_fd(sock.native_handle(), POLLIN, deadline_ms)) return false;
            } else {
                return false;
            }
        } else {
            return false;
        }
    }
    return off == len;
}

std::string_view method_to_str(HttpMethod m) noexcept {
    switch (m) {
        case HttpMethod::GET:     return "GET";
        case HttpMethod::HEAD:    return "HEAD";
        case HttpMethod::POST:    return "POST";
        case HttpMethod::PUT:     return "PUT";
        case HttpMethod::PATCH:   return "PATCH";
        case HttpMethod::DELETE_: return "DELETE";
        case HttpMethod::OPTIONS: return "OPTIONS";
        default:                  return {};
    }
}

} // namespace

ClientResponse Http2Client::request(HttpMethod method,
                                    std::string_view url,
                                    std::string_view body,
                                    std::string_view content_type,
                                    const Header* extra,
                                    std::size_t extra_count) const noexcept {
    const std::string_view mstr = method_to_str(method);
    if (mstr.empty() || url.empty() || timeout_ms_ == 0) return {};
    if (extra_count > 0 && !extra) return {};
    if (!content_type.empty() && !Http1Parser::valid_response_field({"Content-Type", content_type})) {
        return {};
    }
    for (std::size_t i = 0; i < extra_count; ++i) {
        if (!Http1Parser::valid_response_field(extra[i])) return {};
    }

    const ParsedUrl parsed = HttpClient::parse_url(url);
    if (!parsed.valid || !parsed.tls || parsed.port == 0) return {};

    const std::uint64_t deadline = steady_now_ms() + timeout_ms_;
    TcpSocket sock = TcpSocket::connect_tcp(parsed.host, parsed.port, timeout_ms_, true);
    if (!sock.valid()) return {};
    sock.set_nodelay(true);

    TlsContext ctx;
    if (!ctx.init_client(true, true)) return {};

    TlsSession tls(ctx, parsed.host);
    if (!tls.valid()) return {};

    // Perform TLS handshake with ALPN "h2" verification.
    while (!tls.handshake_done()) {
        if (steady_now_ms() >= deadline) return {};
        const TlsStatus st = tls.do_handshake();
        if (!flush_tls(sock, tls, deadline)) return {};
        if (st == TlsStatus::Ok) break;
        if (st == TlsStatus::WantRead) {
            std::array<std::uint8_t, 4096> enc{};
            std::size_t n = 0;
            const IoResult r = sock.recv_some(enc.data(), enc.size(), n);
            if (r == IoResult::Ok) {
                if (tls.feed_encrypted(enc.data(), n) != n) return {};
            } else if (r == IoResult::WouldBlock) {
                if (!wait_fd(sock.native_handle(), POLLIN, deadline)) return {};
            } else {
                return {};
            }
        } else if (st == TlsStatus::WantWrite) {
            if (!wait_fd(sock.native_handle(), POLLOUT, deadline)) return {};
        } else {
            return {};
        }
    }

    if (tls.negotiated_alpn() != "h2") return {};

    // Send HTTP/2 preface + client SETTINGS.
    h2::Settings local_settings{};
    local_settings.enable_push = 0;
    local_settings.max_concurrent_streams = 16;
    local_settings.initial_window_size = 65535;
    std::array<std::uint8_t, 128> frame_buf{};
    std::size_t off = 0;
    std::memcpy(frame_buf.data(), h2::kClientPreface.data(), h2::kClientPreface.size());
    off += h2::kClientPreface.size();
    off += h2::write_settings_frame(frame_buf.data() + off, frame_buf.size() - off, local_settings, false);
    if (!send_h2_bytes(sock, tls, frame_buf.data(), off, deadline)) return {};

    // Build request headers (stream 1) on the stack (zero heap allocation).
    char authority_buf[280];
    std::string_view authority = parsed.host;
    if (parsed.host.find(':') != std::string_view::npos || parsed.port != 443) {
        const std::string tmp = (parsed.host.find(':') != std::string_view::npos
                                     ? "[" + parsed.host + "]"
                                     : parsed.host) +
                                (parsed.port != 443 ? ":" + std::to_string(parsed.port) : std::string{});
        if (tmp.size() > sizeof(authority_buf)) return {};
        std::memcpy(authority_buf, tmp.data(), tmp.size());
        authority = {authority_buf, tmp.size()};
    }

    Header headers[kMaxHeaders];
    std::size_t header_count = 0;
    headers[header_count++] = {":method", mstr};
    headers[header_count++] = {":scheme", "https"};
    headers[header_count++] = {":authority", authority};
    headers[header_count++] = {":path", parsed.path};
    if (!content_type.empty() && header_count < kMaxHeaders) {
        headers[header_count++] = {"content-type", content_type};
    }
    for (std::size_t i = 0; i < extra_count; ++i) {
        if (header_count >= kMaxHeaders) return {};
        headers[header_count++] = extra[i];
    }

    h2::HpackCodec encoder;
    h2::HpackCodec decoder;
    std::array<std::uint8_t, 16384> hpack_buf{};
    const std::size_t hpack_len = encoder.encode(headers, header_count, hpack_buf.data(), hpack_buf.size());
    if (hpack_len == 0) return {};

    const bool end_with_headers = body.empty();
    std::array<std::uint8_t, 16384 + 16> req_stack{};
    const std::size_t hlen = h2::write_headers_frame(
        req_stack.data(), req_stack.size(), 1, hpack_buf.data(), hpack_len, true, end_with_headers);
    if (hlen == 0 || !send_h2_bytes(sock, tls, req_stack.data(), hlen, deadline)) return {};

    if (!body.empty()) {
        std::size_t bpos = 0;
        constexpr std::size_t kChunk = 16384;
        std::array<std::uint8_t, kChunk + 16> data_stack{};
        while (bpos < body.size()) {
            const std::size_t n = std::min(kChunk, body.size() - bpos);
            const bool fin = (bpos + n == body.size());
            const std::size_t dlen = h2::write_data_frame(
                data_stack.data(), data_stack.size(), 1,
                reinterpret_cast<const std::uint8_t*>(body.data() + bpos), n, fin);
            if (dlen == 0 || !send_h2_bytes(sock, tls, data_stack.data(), dlen, deadline)) return {};
            bpos += n;
        }
    }

    // Receive and parse HTTP/2 frames for stream 1.
    ClientResponse resp{};
    std::vector<std::uint8_t> rx;
    rx.reserve(32768);
    std::size_t rx_pos = 0;
    std::uint32_t unacked_bytes = 0;
    std::array<std::uint8_t, 16384> plain{};
    std::array<std::uint8_t, 16384> enc{};
    std::uint32_t peer_max_frame = kH2MaxFrameSize;
    std::string hpack_scratch;
    std::string header_block;
    bool collecting_headers = false;
    bool done = false;

    while (!done && steady_now_ms() < deadline) {
        std::size_t n = 0;
        const TlsStatus st = tls.read(plain.data(), plain.size(), n);
        if (st == TlsStatus::Ok && n > 0) {
            rx.insert(rx.end(), plain.data(), plain.data() + n);
        } else if (st == TlsStatus::WantRead) {
            std::size_t rn = 0;
            const IoResult r = sock.recv_some(enc.data(), enc.size(), rn);
            if (r == IoResult::Ok) {
                if (tls.feed_encrypted(enc.data(), rn) != rn) return {};
            } else if (r == IoResult::WouldBlock) {
                if (!wait_fd(sock.native_handle(), POLLIN, deadline)) return {};
            } else {
                return {};
            }
            continue;
        } else if (st == TlsStatus::WantWrite) {
            if (!flush_tls(sock, tls, deadline)) return {};
            continue;
        } else {
            return {};
        }

        while (rx.size() - rx_pos >= 9) {
            h2::FrameHeader fh{};
            if (!h2::parse_frame_header(rx.data() + rx_pos, 9, fh)) return {};
            if (fh.length > peer_max_frame || fh.length > 16384u * 4) return {};
            if (rx.size() - rx_pos < 9 + fh.length) break;

            const std::uint8_t* payload = rx.data() + rx_pos + 9;
            rx_pos += 9 + fh.length;

            switch (fh.type) {
                case h2::FrameType::Settings: {
                    if (!(fh.flags & h2::kFlagAck)) {
                        std::array<std::uint8_t, 9> ack{};
                        const std::size_t alen = h2::write_settings_frame(ack.data(), ack.size(), local_settings, true);
                        if (alen == 0 || !send_h2_bytes(sock, tls, ack.data(), alen, deadline)) return {};
                    }
                    break;
                }
                case h2::FrameType::Ping: {
                    if (!(fh.flags & h2::kFlagAck) && fh.length == 8) {
                        std::array<std::uint8_t, 17> pong{};
                        const std::size_t plen = h2::write_ping_frame(pong.data(), pong.size(), payload, true);
                        if (plen == 0 || !send_h2_bytes(sock, tls, pong.data(), plen, deadline)) return {};
                    }
                    break;
                }
                case h2::FrameType::GoAway:
                case h2::FrameType::RstStream: {
                    if (fh.stream_id == 0 || fh.stream_id == 1) return {};
                    break;
                }
                case h2::FrameType::Headers:
                case h2::FrameType::Continuation: {
                    if (fh.stream_id != 1) break;
                    const std::uint8_t* hptr = payload;
                    std::size_t hlen_rem = fh.length;
                    if (fh.type == h2::FrameType::Headers) {
                        std::size_t pad = 0;
                        if (fh.flags & h2::kFlagPadded) {
                            if (hlen_rem < 1) return {};
                            pad = hptr[0];
                            ++hptr;
                            --hlen_rem;
                        }
                        if (fh.flags & h2::kFlagPriority) {
                            if (hlen_rem < 5) return {};
                            hptr += 5;
                            hlen_rem -= 5;
                        }
                        if (pad > hlen_rem) return {};
                        hlen_rem -= pad;
                        collecting_headers = true;
                        header_block.clear();
                    } else if (!collecting_headers) {
                        return {};
                    }
                    if (header_block.size() + hlen_rem > 65536) return {};
                    header_block.append(reinterpret_cast<const char*>(hptr), hlen_rem);
                    if (fh.flags & h2::kFlagEndHeaders) {
                        collecting_headers = false;
                        HeaderList decoded;
                        hpack_scratch.clear();
                        if (!decoder.decode(reinterpret_cast<const std::uint8_t*>(header_block.data()),
                                            header_block.size(), decoded, hpack_scratch)) {
                            return {};
                        }
                        for (const auto& h : decoded) {
                            if (h.name == ":status") {
                                int code = 0;
                                const auto* end = h.value.data() + h.value.size();
                                const auto r = std::from_chars(h.value.data(), end, code);
                                if (r.ec != std::errc{} || r.ptr != end) return {};
                                resp.status_code = code;
                                resp.raw_headers = "HTTP/2 " + std::string(h.value) + "\r\n";
                            } else {
                                if (h.name == "content-type") resp.content_type = h.value;
                                if (h.name == "location") resp.location = h.value;
                                resp.raw_headers.append(h.name).append(": ").append(h.value).append("\r\n");
                            }
                        }
                    }
                    if (fh.flags & h2::kFlagEndStream) done = true;
                    break;
                }
                case h2::FrameType::Data: {
                    if (fh.stream_id != 1) break;
                    const std::uint8_t* dptr = payload;
                    std::size_t dlen_rem = fh.length;
                    if (fh.flags & h2::kFlagPadded) {
                        if (dlen_rem < 1) return {};
                        const std::size_t pad = dptr[0];
                        ++dptr;
                        --dlen_rem;
                        if (pad > dlen_rem) return {};
                        dlen_rem -= pad;
                    }
                    if (resp.body.size() + dlen_rem > max_body_bytes_) return {};
                    resp.body.append(reinterpret_cast<const char*>(dptr), dlen_rem);
                    if (dlen_rem > 0 && !(fh.flags & h2::kFlagEndStream)) {
                        unacked_bytes += static_cast<std::uint32_t>(dlen_rem);
                        // Batch WINDOW_UPDATE to cut syscalls & tail latency.
                        if (unacked_bytes >= 32768u) {
                            std::array<std::uint8_t, 26> wu{};
                            std::size_t wlen = h2::write_window_update(wu.data(), wu.size(), 0, unacked_bytes);
                            wlen += h2::write_window_update(wu.data() + wlen, wu.size() - wlen, 1, unacked_bytes);
                            if (!send_h2_bytes(sock, tls, wu.data(), wlen, deadline)) return {};
                            unacked_bytes = 0;
                        }
                    }
                    if (fh.flags & h2::kFlagEndStream) done = true;
                    break;
                }
                default:
                    break;
            }
        }
        if (rx_pos == rx.size()) {
            rx.clear();
            rx_pos = 0;
        } else if (rx_pos >= 4096) {
            rx.erase(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(rx_pos));
            rx_pos = 0;
        }
    }

    if (!done || resp.status_code < 100) return {};
    resp.ok = true;
    resp.raw_headers.append("\r\n");
    return resp;
}

#else

ClientResponse Http2Client::request(HttpMethod, std::string_view, std::string_view,
                                    std::string_view, const Header*, std::size_t) const noexcept {
    return {};
}

#endif // CHTTP_ENABLE_TLS

} // namespace chttp
