#include "chttp/http/http2_session.hpp"
#include "chttp/http/http1_parser.hpp"

#include <charconv>
#include <cstring>
#include <limits>
#include <algorithm>

namespace chttp::h2 {

namespace {

[[nodiscard]] std::size_t max_compressed_header_block(const Settings& settings) noexcept {
    constexpr std::size_t kCompressionSlack = 4096;
    const std::size_t base = settings.max_header_list_size;
    return base > (std::numeric_limits<std::size_t>::max)() - kCompressionSlack
               ? (std::numeric_limits<std::size_t>::max)()
               : base + kCompressionSlack;
}

} // namespace

Session::Session(Role role, Settings local, std::size_t max_body_size) noexcept
    : role_(role)
    , local_settings_(local)
    , hpack_enc_(local.header_table_size)
    , hpack_dec_(local.header_table_size)
    , max_body_size_(max_body_size) {
    hpack_dec_.set_max_header_list_size(local.max_header_list_size);
    // The connection-level receive window always starts at 65,535 bytes.
    // SETTINGS_INITIAL_WINDOW_SIZE changes stream windows only.
    conn_recv_window_ = 65535;
    if (local.initial_window_size > 0x7FFFFFFFu ||
        local.max_frame_size < 16384u || local.max_frame_size > 0xFFFFFFu ||
        local.enable_push > 1u || (role == Role::Server && local.enable_push != 0)) {
        closed_ = true;
        return;
    }
    if (role_ == Role::Server) {
        next_stream_id_ = 2;
    } else {
        next_stream_id_ = 1;
        preface_received_ = true;
    }
}

Session::~Session() {
    for (auto& s : streams_.slots) {
        if (s.id != StreamMap::kEmpty && s.id != StreamMap::kTombstone) delete s.sb;
    }
    for (auto* sb : stream_pool_) delete sb;
}

Session::StreamBuffer* Session::acquire_stream() noexcept {
    StreamBuffer* sb = nullptr;
    if (!stream_pool_.empty()) {
        sb = stream_pool_.back();
        stream_pool_.pop_back();
    } else {
        sb = new (std::nothrow) StreamBuffer();
        if (!sb) return nullptr;
    }
    sb->meta = Stream{};
    sb->meta.recv_window = static_cast<std::int32_t>(local_settings_.initial_window_size);
    sb->req.reset();
    sb->scratch.clear();
    sb->body.clear();
    sb->hpack_frag.clear();
    sb->hdr_store.clear();
    sb->pending_body.clear();
    sb->pending_off = 0;
    sb->has_pending = false;
    sb->headers_done = false;
    sb->req_started = false;
    return sb;
}

void Session::release_stream(StreamBuffer* sb) noexcept {
    if (!sb) return;
    if (sb->has_pending) --pending_streams_;
    buffered_bytes_ -= sb->body.size() + sb->pending_body.size();
    // acquire_stream resets all fields before reuse.
    // Retain a small pool (capacities stay warm); free beyond that so a
    // burst of huge streams cannot pin memory for the session's lifetime.
    constexpr std::size_t kMaxRetainedBody = 64 * 1024;
    if (stream_pool_.size() < 16 && sb->body.capacity() <= kMaxRetainedBody &&
        sb->pending_body.capacity() <= kMaxRetainedBody &&
        sb->scratch.capacity() <= kMaxRetainedBody && sb->hdr_store.capacity() <= kMaxRetainedBody &&
        sb->hpack_frag.capacity() <= kMaxRetainedBody) {
        stream_pool_.push_back(sb);
    } else {
        delete sb;
    }
}

void Session::erase_stream(std::uint32_t stream_id) noexcept {
    StreamBuffer* sb = streams_.erase(stream_id);
    if (sb) release_stream(sb);
}

void Session::append_out(const std::uint8_t* data, std::size_t len) noexcept {
    if (len == 0) return;
    out_buf_.insert(out_buf_.end(), data, data + len);
}

void Session::consume_out(std::size_t n) noexcept {
    if (n >= out_buf_.size() - out_off_) {
        out_buf_.clear();
        out_off_ = 0;
    } else if (n > 0) {
        out_off_ += n;
        if (out_off_ > 4096 && out_off_ * 2 >= out_buf_.size()) {
            out_buf_.erase(out_buf_.begin(), out_buf_.begin() + static_cast<std::ptrdiff_t>(out_off_));
            out_off_ = 0;
        }
    }
}

void Session::start() noexcept {
    if (closed_) return;
    if (role_ == Role::Client) {
        append_out(reinterpret_cast<const std::uint8_t*>(kClientPreface.data()), kClientPreface.size());
    }
    std::uint8_t frame[64];
    const std::size_t n = write_settings_frame(frame, sizeof(frame), local_settings_, false);
    if (n > 0) append_out(frame, n);
}

bool Session::feed(const std::uint8_t* data, std::size_t len) noexcept {
    if (closed_) return false;
    if (len > 0 && !data) return false;

    // Zero-copy fast path: when no partial frame is buffered and the client
    // preface has already been validated, parse complete frames directly out
    // of the caller's recv buffer and only retain any incomplete trailing bytes.
    if (in_buf_.empty() && preface_received_) {
        std::size_t pos = 0;
        while (len - pos >= 9 && !closed_) {
            FrameHeader hdr;
            if (!parse_frame_header(data + pos, len - pos, hdr)) {
                break;
            }
            if (hdr.length > local_settings_.max_frame_size) {
                send_goaway(ErrorCode::FrameSizeError);
                closed_ = true;
                return false;
            }
            if (len - pos < 9 + hdr.length) {
                break;
            }
            handle_frame(hdr, data + pos + 9);
            pos += 9 + hdr.length;
        }
        if (!closed_ && pos < len) {
            const std::size_t rem = len - pos;
            if (rem > kBufferedLimit - buffered_bytes_) {
                send_goaway(ErrorCode::EnhanceYourCalm);
                closed_ = true;
                return false;
            }
            in_buf_.insert(in_buf_.end(), data + pos, data + len);
        }
        return !closed_;
    }

    if (len > 0) {
        if (len > kBufferedLimit - buffered_bytes_ ||
            in_buf_.size() - in_off_ > kBufferedLimit - len) {
            send_goaway(ErrorCode::EnhanceYourCalm);
            closed_ = true;
            return false;
        }
        in_buf_.insert(in_buf_.end(), data, data + len);
    }

    std::size_t pos = in_off_;

    // Server must validate RFC 9113 client connection preface first
    if (!preface_received_) {
        if (in_buf_.size() - pos < kClientPreface.size()) return true;
        if (std::memcmp(in_buf_.data() + pos, kClientPreface.data(), kClientPreface.size()) != 0) {
            send_goaway(ErrorCode::ProtocolError);
            closed_ = true;
            return false;
        }
        preface_received_ = true;
        pos += kClientPreface.size();
    }

    while (in_buf_.size() - pos >= 9 && !closed_) {
        FrameHeader hdr;
        if (!parse_frame_header(in_buf_.data() + pos, in_buf_.size() - pos, hdr)) {
            break;
        }
        if (hdr.length > local_settings_.max_frame_size) {
            send_goaway(ErrorCode::FrameSizeError);
            closed_ = true;
            return false;
        }
        if (in_buf_.size() - pos < 9 + hdr.length) {
            break; // wait for complete frame payload
        }
        handle_frame(hdr, in_buf_.data() + pos + 9);
        pos += 9 + hdr.length;
    }

    in_off_ = pos;
    if (in_off_ >= in_buf_.size()) {
        in_buf_.clear();
        in_off_ = 0;
    } else if (in_off_ > 4096 && in_off_ * 2 >= in_buf_.size()) {
        in_buf_.erase(in_buf_.begin(), in_buf_.begin() + static_cast<std::ptrdiff_t>(in_off_));
        in_off_ = 0;
    }
    return !closed_;
}

void Session::handle_frame(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    // RFC 9113 §6.10: while awaiting CONTINUATION on a stream, no other frame may intervene.
    if (expect_continuation_sid_ != 0 &&
        (hdr.type != FrameType::Continuation || hdr.stream_id != expect_continuation_sid_)) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }
    switch (hdr.type) {
        case FrameType::Settings:     handle_settings(hdr, payload); break;
        case FrameType::Headers:      handle_headers(hdr, payload); break;
        case FrameType::Data:         handle_data(hdr, payload); break;
        case FrameType::Ping:         handle_ping(hdr, payload); break;
        case FrameType::WindowUpdate: handle_window_update(hdr, payload); break;
        case FrameType::RstStream:    handle_rst_stream(hdr, payload); break;
        case FrameType::GoAway:       closed_ = true; break;
        case FrameType::Continuation: {
            if (expect_continuation_sid_ == 0) {
                send_goaway(ErrorCode::ProtocolError);
                closed_ = true;
                return;
            }
            auto* sb = streams_.find(hdr.stream_id);
            if (!sb) {
                send_goaway(ErrorCode::ProtocolError);
                closed_ = true;
                return;
            }
            const std::size_t block_limit = max_compressed_header_block(local_settings_);
            if (sb->hpack_frag.size() > block_limit ||
                hdr.length > block_limit - sb->hpack_frag.size()) {
                send_goaway(ErrorCode::EnhanceYourCalm);
                closed_ = true;
                return;
            }
            sb->hpack_frag.append(reinterpret_cast<const char*>(payload), hdr.length);
            if (hdr.flags & kFlagEndHeaders) {
                expect_continuation_sid_ = 0;
                sb->headers_done = true;
                // END_STREAM was recorded on the initial HEADERS frame
                // (CONTINUATION frames don't carry it).
                finish_headers(hdr.stream_id, sb, sb->meta.end_headers);
            }
            break;
        }
        default: break; // ignore unknown extension frames per RFC 9113
    }
}

void Session::handle_settings(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.stream_id != 0) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }
    if (hdr.flags & kFlagAck) {
        if (hdr.length != 0) {
            send_goaway(ErrorCode::FrameSizeError);
            closed_ = true;
        }
        return;
    }
    if (hdr.length % 6 != 0) {
        send_goaway(ErrorCode::FrameSizeError);
        closed_ = true;
        return;
    }
    const auto old_window = peer_settings_.initial_window_size;
    for (std::uint32_t i = 0; i < hdr.length; i += 6) {
        const std::uint16_t id = (static_cast<std::uint16_t>(payload[i]) << 8) | payload[i + 1];
        const std::uint32_t val =
            (static_cast<std::uint32_t>(payload[i + 2]) << 24) |
            (static_cast<std::uint32_t>(payload[i + 3]) << 16) |
            (static_cast<std::uint32_t>(payload[i + 4]) << 8)  |
             static_cast<std::uint32_t>(payload[i + 5]);
        switch (id) {
            case 0x1:
                peer_settings_.header_table_size = val;
                // Keep per-session encoder memory bounded even if the peer
                // advertises an unusually large dynamic table allowance.
                hpack_enc_.set_max_table_bytes(std::min<std::uint32_t>(val, kH2HeaderTableSize));
                break;
            case 0x2:
                if (val > 1u || (role_ == Role::Client && val != 0)) {
                    send_goaway(ErrorCode::ProtocolError);
                    closed_ = true;
                    return;
                }
                peer_settings_.enable_push = val;
                break;
            case 0x3: peer_settings_.max_concurrent_streams = val; break;
            case 0x4: {
                if (val > 0x7FFFFFFFu) {
                    send_goaway(ErrorCode::FlowControlError);
                    closed_ = true;
                    return;
                }
                const std::int64_t delta = static_cast<std::int64_t>(val) -
                                           static_cast<std::int64_t>(peer_settings_.initial_window_size);
                peer_settings_.initial_window_size = val;
                // RFC 9113 §6.9.2: adjust send_window of all existing streams.
            auto& s = streams_.slots;
            for (std::size_t j = 0; j < s.size(); ++j) {
                if (s[j].id == StreamMap::kEmpty || s[j].id == StreamMap::kTombstone) continue;
                StreamBuffer* sb = s[j].sb;
                const std::int64_t next = static_cast<std::int64_t>(sb->meta.send_window) + delta;
                if (next > 0x7FFFFFFFLL ||
                    next < (std::numeric_limits<std::int32_t>::min)()) {
                    send_goaway(ErrorCode::FlowControlError);
                    closed_ = true;
                    return;
                }
                sb->meta.send_window = static_cast<std::int32_t>(next);
            }
                break;
            }
            case 0x5:
                if (val < 16384u || val > 16777215u) {
                    send_goaway(ErrorCode::ProtocolError);
                    closed_ = true;
                    return;
                }
                peer_settings_.max_frame_size = val;
                break;
            case 0x6: peer_settings_.max_header_list_size = val; break;
            default: break;
        }
    }
    std::uint8_t ack[9];
    const std::size_t n = write_settings_frame(ack, sizeof(ack), local_settings_, true);
    if (n > 0) append_out(ack, n);
    if (peer_settings_.initial_window_size > old_window) flush_pending();
}

void Session::handle_headers(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.stream_id == 0) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }

    const std::uint8_t* block = payload;
    std::size_t block_len = hdr.length;

    // Strip optional padding
    if (hdr.flags & kFlagPadded) {
        if (block_len < 1) return;
        const std::size_t pad = block[0];
        block += 1;
        block_len -= 1;
        if (pad > block_len) {
            std::uint8_t rst[13];
            if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::ProtocolError) == 13) {
                append_out(rst, 13);
            }
            return;
        }
        block_len -= pad;
    }
    // Strip optional priority (5 bytes)
    if (hdr.flags & kFlagPriority) {
        if (block_len < 5) return;
        block += 5;
        block_len -= 5;
    }

    StreamBuffer* sb = streams_.find(hdr.stream_id);
    bool inserted = false;
    if (!sb) {
        if (role_ == Role::Server && (!(hdr.stream_id & 1u) || hdr.stream_id <= last_stream_id_)) {
            send_goaway(ErrorCode::ProtocolError);
            closed_ = true;
            return;
        }
        if (streams_.size() >= local_settings_.max_concurrent_streams) {
            // Refuse only after advancing the connection's HPACK context.
            if (!(hdr.flags & kFlagEndHeaders)) {
                send_goaway(ErrorCode::EnhanceYourCalm);
                closed_ = true;
                return;
            }
            HeaderList discard;
            std::string storage;
            if (!hpack_dec_.decode(block, block_len, discard, storage)) {
                send_goaway(ErrorCode::CompressionError);
                closed_ = true;
                return;
            }
            last_stream_id_ = std::max(last_stream_id_, hdr.stream_id);
            std::uint8_t rst[13];
            if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::RefusedStream) == 13) {
                append_out(rst, 13);
            }
            return;
        }
        sb = acquire_stream();
        if (!sb) {
            send_goaway(ErrorCode::InternalError);
            closed_ = true;
            return;
        }
        streams_.emplace(hdr.stream_id, sb);
        inserted = true;
    } else {
        if (sb->meta.state == StreamState::HalfClosedRemote) {
            send_goaway(ErrorCode::ProtocolError);
            closed_ = true;
            return;
        }
    }

    sb->meta.id = hdr.stream_id;
    sb->meta.state = StreamState::Open;
    if (inserted) sb->meta.send_window = static_cast<std::int32_t>(peer_settings_.initial_window_size);
    if (hdr.stream_id > last_stream_id_) last_stream_id_ = hdr.stream_id;

    sb->hpack_frag.clear();
    if (block_len > max_compressed_header_block(local_settings_)) {
        send_goaway(ErrorCode::EnhanceYourCalm);
        closed_ = true;
        return;
    }
    sb->hpack_frag.append(reinterpret_cast<const char*>(block), block_len);
    sb->headers_done = (hdr.flags & kFlagEndHeaders) != 0;
    if (!sb->headers_done) {
        sb->meta.end_headers = (hdr.flags & kFlagEndStream) != 0; // stash until CONTINUATION completes
        expect_continuation_sid_ = hdr.stream_id;
        return; // wait for CONTINUATION fragments
    }
    finish_headers(hdr.stream_id, sb, (hdr.flags & kFlagEndStream) != 0);
}

void Session::finish_headers(std::uint32_t stream_id, StreamBuffer* sb, bool end_stream) noexcept {
    const bool first_headers = !sb->req_started;

    // Keep the original header storage alive, including :path and its slices.
    // A trailer block terminates a stream, so its storage is used only once.
    if (!first_headers && !end_stream) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }
    auto& storage = first_headers ? sb->scratch : sb->hdr_store;
    HeaderList decoded;
    if (!hpack_dec_.decode(reinterpret_cast<const std::uint8_t*>(sb->hpack_frag.data()),
                           sb->hpack_frag.size(), decoded, storage)) {
        send_goaway(ErrorCode::CompressionError);
        closed_ = true;
        return;
    }
    sb->hpack_frag.clear();

    // Informational responses precede the final header block and do not
    // turn it into trailers. Their HPACK updates have already been applied.
    if (first_headers && role_ == Role::Client && !end_stream) {
        for (const auto& field : decoded) {
            if (field.name == ":status" && field.value.size() == 3 && field.value[0] == '1') return;
        }
    }
    if (first_headers) {
        sb->req.reset();
        sb->req_started = true;
    }

    if (role_ == Role::Server) {
        bool regular = false;
        unsigned seen = 0;
        bool valid = true;
        for (const auto& field : decoded) {
            const auto name = field.name;
            if (!name.starts_with(':')) {
                regular = true;
                if (name == "content-length" && !first_headers) valid = false;
                if (name == "connection" || name == "upgrade" || name == "keep-alive" ||
                    name == "proxy-connection" || name == "transfer-encoding" ||
                    (name == "te" && field.value != "trailers")) valid = false;
                continue;
            }
            const unsigned bit = name == ":method" ? 1 : name == ":scheme" ? 2 :
                                 name == ":path" ? 4 : name == ":authority" ? 8 : 0;
            if (!bit || regular || !first_headers || (seen & bit) || field.value.empty()) valid = false;
            seen |= bit;
        }
        if (first_headers) {
            bool connect = false;
            for (const auto& f : decoded) if (f.name == ":method") connect = f.value == "CONNECT";
            valid &= connect ? seen == 9 : (seen & 7) == 7;
        }
        if (!valid) {
            std::uint8_t rst[13];
            append_out(rst, write_rst_stream(rst, sizeof(rst), stream_id, ErrorCode::ProtocolError));
            erase_stream(stream_id);
            return;
        }
    }
    for (const auto& h : decoded) {
        if (!first_headers && h.name.starts_with(':')) {
            send_goaway(ErrorCode::ProtocolError);
            closed_ = true;
            return;
        }
        if (h.name == ":method") {
            if (first_headers) sb->req.method = parse_method(h.value);
        } else if (h.name == ":path") {
            if (first_headers) {
                sb->req.target = h.value;
                const std::size_t q = h.value.find('?');
                if (q != std::string_view::npos) {
                    sb->req.path = h.value.substr(0, q);
                    sb->req.query = h.value.substr(q + 1);
                } else {
                    sb->req.path = h.value;
                }
            }
        } else {
            if (!sb->req.headers.push_back(h)) {
                send_goaway(ErrorCode::EnhanceYourCalm);
                closed_ = true;
                return;
            }
        }
    }

    if (end_stream) {
        sb->meta.state = StreamState::HalfClosedRemote;
        if (role_ == Role::Server && on_request_) {
            dispatch_request(stream_id, sb);
            return; // dispatch erases unless pending
        }
        if (!sb->has_pending) erase_stream(stream_id);
    }
}

void Session::dispatch_request(std::uint32_t stream_id, StreamBuffer* sb) noexcept {
    Response resp;
    bool has_length = false;
    for (const auto& field : sb->req.headers) {
        if (field.name != "content-length") continue;
        const auto value = field.value;
        std::size_t length = 0;
        const auto [p, ec] = std::from_chars(value.data(), value.data() + value.size(), length);
        if (has_length || ec != std::errc{} || p != value.data() + value.size() || length != sb->body.size()) {
            std::uint8_t rst[13];
            append_out(rst, write_rst_stream(rst, sizeof(rst), stream_id, ErrorCode::ProtocolError));
            erase_stream(stream_id);
            return;
        }
        has_length = true;
    }
    sb->req.body = sb->body;
    sb->req.content_length = sb->body.size();
    on_request_(stream_id, sb->req, resp);
    // send_response copies queued DATA before this frame returns.
    char small_body[512];
    if (resp.body_writer) resp.materialize_writer(small_body, sizeof(small_body));
    const bool head_only = sb->req.method == HttpMethod::HEAD;
    const std::string_view full = resp.body();
    const auto before = out_size();
    const bool sent = send_response(stream_id, resp.status_code, resp.content_type, full,
                                    resp.extra_headers.data(), resp.extra_headers.size(),
                                    (head_only || resp.status_code == 304)
                                        ? resp.content_length_override : std::nullopt, head_only);
    // Flow control may queue the body after HEADERS. Only replace a
    // response that failed before writing anything to this stream.
    if (!sent && before == out_size()) {
        (void)send_response(stream_id, 500, "text/plain", "Internal Server Error",
                            nullptr, 0, std::nullopt, head_only);
    }
    if (StreamBuffer* cur = streams_.find(stream_id); cur && !cur->has_pending) {
        erase_stream(stream_id);
    }
}

void Session::handle_data(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    StreamBuffer* sb = streams_.find(hdr.stream_id);
    if (!sb) return;
    if (sb->meta.state == StreamState::HalfClosedRemote) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }
    const std::uint8_t* data = payload;
    std::size_t dlen = hdr.length;
    if (hdr.flags & kFlagPadded) {
        if (dlen < 1) return;
        const std::size_t pad = data[0];
        data += 1;
        dlen -= 1;
        if (pad > dlen) {
            std::uint8_t rst[13];
            if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::ProtocolError) == 13) {
                append_out(rst, 13);
            }
            erase_stream(hdr.stream_id);
            return;
        }
        dlen -= pad;
    }

    // Receive flow control: the full frame (incl. padding) consumes window.
    if (static_cast<std::int64_t>(hdr.length) > conn_recv_window_) {
        send_goaway(ErrorCode::FlowControlError);
        closed_ = true;
        return;
    }
    if (static_cast<std::int64_t>(hdr.length) > sb->meta.recv_window) {
        std::uint8_t rst[13];
        if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::FlowControlError) == 13) {
            append_out(rst, 13);
        }
        erase_stream(hdr.stream_id);
        return;
    }
    conn_recv_window_ -= static_cast<std::int32_t>(hdr.length);
    sb->meta.recv_window -= static_cast<std::int32_t>(hdr.length);


    // Coalesced WINDOW_UPDATE: refill only once the window drops below half.
    auto refill = [this](std::int32_t& win, std::uint32_t sid, std::int64_t target) noexcept {
        std::int64_t threshold = target / 2;
        if (target > 0 && threshold == 0) threshold = 1;
        if (target > 0 && win >= 0 && static_cast<std::int64_t>(win) < threshold) {
            const std::int64_t inc = target - static_cast<std::int64_t>(win);
            if (inc > 0 && inc <= 0x7FFFFFFFLL) {
                std::uint8_t wu[13];
                if (write_window_update(wu, sizeof(wu), sid, static_cast<std::uint32_t>(inc)) == 13) {
                    append_out(wu, 13);
                }
                win = static_cast<std::int32_t>(target);
            }
        }
    };
    // Connection-level window is fixed at 65,535 initially, independently of
    // the SETTINGS_INITIAL_WINDOW_SIZE value applied to individual streams.
    refill(conn_recv_window_, 0, 65535);
    if (dlen > kBufferedLimit - buffered_bytes_ ||
        sb->body.size() > max_body_size_ || dlen > max_body_size_ - sb->body.size()) {
        std::uint8_t rst[13];
        if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::Cancel) == 13) {
            append_out(rst, 13);
        }
        erase_stream(hdr.stream_id);
        return;
    }
    buffered_bytes_ += dlen;
    sb->body.append(reinterpret_cast<const char*>(data), dlen);
    refill(sb->meta.recv_window, hdr.stream_id,
           static_cast<std::int64_t>(local_settings_.initial_window_size));

    if (hdr.flags & kFlagEndStream) {
        sb->meta.state = StreamState::HalfClosedRemote;
        if (role_ == Role::Server && on_request_) {
            dispatch_request(hdr.stream_id, sb);
            return;
        }
        if (!sb->has_pending) erase_stream(hdr.stream_id);
    }
}

void Session::handle_ping(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.stream_id != 0 || hdr.length != 8) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }
    if (hdr.flags & kFlagAck) return;
    std::uint8_t pong[17];
    if (write_ping_frame(pong, sizeof(pong), payload, true) == 17) {
        append_out(pong, 17);
    }
}

void Session::handle_window_update(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.length != 4) {
        send_goaway(ErrorCode::FrameSizeError);
        closed_ = true;
        return;
    }
    const std::uint32_t inc =
        ((static_cast<std::uint32_t>(payload[0]) << 24) |
         (static_cast<std::uint32_t>(payload[1]) << 16) |
         (static_cast<std::uint32_t>(payload[2]) << 8)  |
          static_cast<std::uint32_t>(payload[3])) & 0x7FFFFFFFu;
    if (inc == 0) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }
    if (hdr.stream_id == 0) {
        const std::int64_t next = static_cast<std::int64_t>(conn_send_window_) + inc;
        if (next > 0x7FFFFFFFLL) {
            send_goaway(ErrorCode::FlowControlError);
            closed_ = true;
            return;
        }
        conn_send_window_ = static_cast<std::int32_t>(next);
        flush_pending();
    } else {
        if (StreamBuffer* sb = streams_.find(hdr.stream_id)) {
            const std::int64_t next = static_cast<std::int64_t>(sb->meta.send_window) + inc;
            if (next > 0x7FFFFFFFLL) {
                std::uint8_t rst[13];
                if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::FlowControlError) == 13) {
                    append_out(rst, 13);
                }
                erase_stream(hdr.stream_id);
                return;
            }
            sb->meta.send_window = static_cast<std::int32_t>(next);
            if (sb->has_pending && flush_pending_stream(hdr.stream_id, sb) &&
                sb->meta.state == StreamState::HalfClosedRemote) {
                erase_stream(hdr.stream_id);
            }
        }
    }
}

void Session::handle_rst_stream(const FrameHeader& hdr, const std::uint8_t*) noexcept {
    erase_stream(hdr.stream_id);
}

void Session::append_headers_block(std::uint32_t stream_id, const std::uint8_t* block,
                                   std::size_t len, bool end_stream) noexcept {
    const std::size_t max_frame = peer_settings_.max_frame_size > 0
                                      ? peer_settings_.max_frame_size
                                      : kH2MaxFrameSize;
    std::size_t off = 0;
    bool first = true;
    do {
        std::size_t chunk = len - off;
        if (chunk > max_frame) chunk = max_frame;
        const bool is_last = (off + chunk >= len);
        std::uint8_t flags = 0;
        if (is_last) flags |= kFlagEndHeaders;
        if (first && end_stream) flags |= kFlagEndStream;
        std::uint8_t hdr9[9];
        write_frame_header(hdr9, {static_cast<std::uint32_t>(chunk),
                                  first ? FrameType::Headers : FrameType::Continuation,
                                  flags, stream_id});
        append_out(hdr9, 9);
        if (chunk > 0) append_out(block + off, chunk);
        first = false;
        off += chunk;
    } while (off < len);
}

void Session::flush_pending() noexcept {
    const std::size_t n = streams_.slots.size();
    if (!pending_streams_) return;
    const std::size_t start = flush_cursor_ % n;
    for (std::size_t step = 0; step < n && pending_streams_ && conn_send_window_ > 0; ++step) {
        const std::size_t idx = (start + step) % n;
        auto& s = streams_.slots[idx];
        if (s.id == StreamMap::kEmpty || s.id == StreamMap::kTombstone) continue;
        StreamBuffer* sb = s.sb;
        if (sb->has_pending && flush_pending_stream(s.id, sb) &&
            sb->meta.state == StreamState::HalfClosedRemote) {
            erase_stream(s.id);
        }
        flush_cursor_ = (idx + 1) % n;
    }
}

// Both directions charge DATA against the same connection and stream limits.
// Return the number of bytes consumed so only the blocked suffix needs a copy.
std::size_t Session::emit_data(std::uint32_t id, std::int32_t& window,
                               std::string_view body) noexcept {
    std::size_t off = 0;
    while (off < body.size() && conn_send_window_ > 0 && window > 0) {
        const auto n = std::min<std::size_t>({body.size() - off, peer_settings_.max_frame_size,
            static_cast<std::size_t>(conn_send_window_), static_cast<std::size_t>(window)});
        std::uint8_t hdr[9];
        write_frame_header(hdr, {static_cast<std::uint32_t>(n), FrameType::Data,
                                 off + n == body.size() ? kFlagEndStream : kFlagNone, id});
        append_out(hdr, sizeof(hdr));
        append_out(reinterpret_cast<const std::uint8_t*>(body.data() + off), n);
        conn_send_window_ -= static_cast<std::int32_t>(n);
        window -= static_cast<std::int32_t>(n);
        off += n;
    }
    return off;
}

bool Session::send_body(std::uint32_t id, StreamBuffer* sb, std::string_view body) noexcept {
    auto initial = static_cast<std::int32_t>(peer_settings_.initial_window_size);
    const auto sent = emit_data(id, sb ? sb->meta.send_window : initial, body);
    if (sent == body.size()) return true;
    if (sb) {
        if (body.size() - sent > kBufferedLimit - buffered_bytes_) {
            send_goaway(ErrorCode::EnhanceYourCalm);
            closed_ = true;
            return false;
        }
        buffered_bytes_ += body.size() - sent;
        sb->pending_body.assign(body.substr(sent));
        sb->pending_off = 0;
        if (!sb->has_pending) ++pending_streams_;
        sb->has_pending = true;
    }
    return false;
}

bool Session::flush_pending_stream(std::uint32_t id, StreamBuffer* sb) noexcept {
    const auto rest = std::string_view(sb->pending_body).substr(sb->pending_off);
    sb->pending_off += emit_data(id, sb->meta.send_window, rest);
    if (sb->pending_off < sb->pending_body.size()) return false;
    sb->has_pending = false;
    --pending_streams_;
    buffered_bytes_ -= sb->pending_body.size();
    sb->pending_body.clear();
    sb->pending_off = 0;
    return true;
}

bool Session::send_response(std::uint32_t stream_id, int status_code,
                            std::string_view content_type, std::string_view body,
                            const Header* extra, std::size_t extra_count,
                            std::optional<std::size_t> content_length_override,
                            bool head_only) noexcept {
    if (closed_ || stream_id == 0 || stream_id > 0x7FFFFFFFu || (extra_count && !extra)) return false;
    const bool known_ct = content_type.data() == Response::kCtTextPlain ||
                          content_type.data() == Response::kCtAppJson ||
                          content_type.data() == Response::kCtTextHtml;
    if (status_code < 200 || status_code > 599 ||
        (!known_ct && !Http1Parser::valid_response_field({"content-type", content_type}))) return false;
    char status_str[12];
    std::string_view status_sv;
    if (CHTTP_LIKELY(status_code == 200)) {
        status_sv = "200";
    } else {
        const auto [sp, sec] = std::to_chars(status_str, status_str + sizeof(status_str), status_code);
        (void)sec;
        status_sv = {status_str, static_cast<std::size_t>(sp - status_str)};
    }
    const std::size_t clen = content_length_override.value_or(body.size());
    char len_str[24];
    const auto [lp, lec] = std::to_chars(len_str, len_str + sizeof(len_str), clen);
    (void)lec;

    if (hpack_scratch_.size() < 8192) hpack_scratch_.resize(8192);
    Header hdrs[3] = {
        {":status", status_sv},
        {"content-type", content_type},
        {"content-length", {len_str, static_cast<std::size_t>(lp - len_str)}}
    };
    const bool no_content = status_code == 204 || status_code == 304;
    const auto count = no_content && !(status_code == 304 && content_length_override) ? 2 : 3;
    std::size_t hlen = hpack_enc_.encode(hdrs, count, hpack_scratch_.data(), hpack_scratch_.size());
    if (hlen == 0) return false;
    std::string lower;
    for (std::size_t i = 0; i < extra_count; ++i) {
        Header field = extra[i];
        if (!Http1Parser::valid_response_field(field)) return false;
        if (std::any_of(field.name.begin(), field.name.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) {
            lower.assign(field.name);
            simd::to_lower_inplace(lower.data(), lower.size());
            field.name = lower;
        }
        if (field.name == "connection" || field.name == "keep-alive" ||
            field.name == "proxy-connection" || field.name == "upgrade" || field.name == "te") return false;
        const auto n = hpack_enc_.encode(&field, 1, hpack_scratch_.data() + hlen,
                                          hpack_scratch_.size() - hlen);
        if (!n) return false;
        hlen += n;
    }

    const bool no_body = no_content || body.empty() || head_only;
    append_headers_block(stream_id, hpack_scratch_.data(), hlen, no_body);
    if (no_body) return true;

    return send_body(stream_id, streams_.find(stream_id), body);
}

std::uint32_t Session::send_request(HttpMethod method, std::string_view authority,
                                    std::string_view path, std::string_view scheme,
                                    std::string_view body, std::string_view content_type) noexcept {
    if (closed_ || role_ != Role::Client || next_stream_id_ > 0x7FFFFFFFu ||
        streams_.size() >= peer_settings_.max_concurrent_streams) return 0;
    const std::uint32_t sid = next_stream_id_;
    char lenbuf[24];
    Header hdrs[6];
    std::size_t hcount = 0;
    hdrs[hcount++] = {":method", method_to_string(method)};
    hdrs[hcount++] = {":scheme", scheme};
    hdrs[hcount++] = {":authority", authority};
    hdrs[hcount++] = {":path", path.empty() ? std::string_view("/") : path};
    if (!content_type.empty()) hdrs[hcount++] = {"content-type", content_type};
    if (!body.empty()) {
        const auto [lp, ec] = std::to_chars(lenbuf, lenbuf + sizeof(lenbuf), body.size());
        if (ec != std::errc{}) return 0;
        hdrs[hcount++] = {"content-length", {lenbuf, static_cast<std::size_t>(lp - lenbuf)}};
    }

    if (hpack_scratch_.size() < 8192) hpack_scratch_.resize(8192);
    const std::size_t hlen = hpack_enc_.encode(hdrs, hcount, hpack_scratch_.data(), hpack_scratch_.size());
    if (hlen == 0) return 0;

    StreamBuffer* sb = acquire_stream();
    if (!sb) return 0;
    sb->meta.id = sid;
    sb->meta.state = StreamState::Open;
    sb->meta.send_window = static_cast<std::int32_t>(peer_settings_.initial_window_size);
    streams_.emplace(sid, sb);
    next_stream_id_ += 2;
    append_headers_block(sid, hpack_scratch_.data(), hlen, body.empty());
    if (!body.empty()) send_body(sid, sb, body);
    return sid;
}

void Session::send_goaway(ErrorCode code) noexcept {
    std::uint8_t buf[17];
    if (write_goaway(buf, sizeof(buf), last_stream_id_, code) == 17) {
        append_out(buf, 17);
    }
}

} // namespace chttp::h2
