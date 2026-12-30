#pragma once

#include "chttp/core/config.hpp"
#include "chttp/http/http2_codec.hpp"
#include "chttp/http/router.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chttp::h2 {

// ============================================================================
// Lightweight HTTP/2 Connection Session (Server & Client Framing Engine)
// ----------------------------------------------------------------------------
// - Handles RFC 9113 preface, SETTINGS/ACK, PING/ACK, WINDOW_UPDATE,
//   RST_STREAM, GOAWAY, HEADERS (+CONTINUATION reassembly), DATA.
// - Correct flow control both directions: receive windows enforced,
//   send-side overflow queued per stream and flushed on WINDOW_UPDATE.
// - Stream buffers come from a per-session pool (capacities retained,
//   no malloc/free per stream after warmup).
// - Transport-agnostic: feed raw decrypted bytes in, drain encoded bytes out
//   (works cleanly over plain TCP h2c AND OpenSSL TLS 1.3 ALPN "h2").
// ============================================================================
class Session {
public:
    enum class Role : std::uint8_t {
        Server = 0,
        Client = 1
    };

    using RequestHandler = std::function<void(std::uint32_t stream_id, const HttpRequest& req, Response& res)>;

    explicit Session(Role role = Role::Server, Settings local = {},
                     std::size_t max_body_size = 1024 * 1024) noexcept;
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    // Emit initial preface (client) + SETTINGS frame into output buffer
    void start() noexcept;

    // Feed incoming bytes from TCP/TLS socket; processes complete frames
    bool feed(const std::uint8_t* data, std::size_t len) noexcept;

    // Access outbound encoded bytes to write to TCP/TLS socket
    [[nodiscard]] const std::uint8_t* out_data() const noexcept { return out_buf_.data() + out_off_; }
    [[nodiscard]] std::size_t out_size() const noexcept { return out_buf_.size() - out_off_; }
    void consume_out(std::size_t n) noexcept;

    // Set server request callback (invoked when a stream completes END_STREAM)
    void set_request_handler(RequestHandler handler) { on_request_ = std::move(handler); }

    // Server helper: send HTTP/2 response on a stream. Extra headers are
    // encoded after the pseudo/standard headers. `head_only` sends headers
    // (Content-Length = cl_override or body size) with END_STREAM and no DATA.
    // Returns false when the body (or its remainder) was queued due to flow
    // control — the stream stays alive and flushes on WINDOW_UPDATE.
    bool send_response(std::uint32_t stream_id, int status_code,
                       std::string_view content_type, std::string_view body,
                       const Header* extra = nullptr, std::size_t extra_count = 0,
                       std::optional<std::size_t> content_length_override = std::nullopt,
                       bool head_only = false) noexcept;

    // Client helper: send HTTP/2 request on a new odd stream ID
    std::uint32_t send_request(HttpMethod method, std::string_view authority,
                               std::string_view path, std::string_view scheme = "https",
                               std::string_view body = {}, std::string_view content_type = {}) noexcept;

    // Send graceful GOAWAY
    void send_goaway(ErrorCode code = ErrorCode::NoError) noexcept;

    [[nodiscard]] bool closed() const noexcept { return closed_; }
    [[nodiscard]] std::size_t active_streams() const noexcept { return streams_.size(); }
    [[nodiscard]] const Settings& peer_settings() const noexcept { return peer_settings_; }
    [[nodiscard]] std::uint32_t last_stream_id() const noexcept { return last_stream_id_; }

private:
    struct StreamBuffer {
        Stream      meta;
        HttpRequest req;
        std::string scratch;
        std::string body;
        std::string hpack_frag;    // HEADERS + CONTINUATION accumulation
        std::string hdr_store;     // separate HPACK storage for trailing fields
        std::string pending_body;  // flow-control queued remainder
        std::size_t pending_off = 0;
        bool        has_pending = false;
        bool        headers_done = false;
        bool        req_started = false;
    };

    void handle_frame(const FrameHeader& hdr, const std::uint8_t* payload) noexcept;
    void handle_settings(const FrameHeader& hdr, const std::uint8_t* payload) noexcept;
    void handle_headers(const FrameHeader& hdr, const std::uint8_t* payload) noexcept;
    void handle_data(const FrameHeader& hdr, const std::uint8_t* payload) noexcept;
    void handle_ping(const FrameHeader& hdr, const std::uint8_t* payload) noexcept;
    void handle_window_update(const FrameHeader& hdr, const std::uint8_t* payload) noexcept;
    void handle_rst_stream(const FrameHeader& hdr, const std::uint8_t* payload) noexcept;
    void append_out(const std::uint8_t* data, std::size_t len) noexcept;

    // Decode the accumulated HPACK block, fill req, and dispatch on END_STREAM.
    void finish_headers(std::uint32_t stream_id, StreamBuffer* sb, bool end_stream) noexcept;
    // Run the request handler and send the response; erases the stream
    // unless its body was flow-control queued.
    void dispatch_request(std::uint32_t stream_id, StreamBuffer* sb) noexcept;
    // Encode a HEADERS block, fragmenting into HEADERS+CONTINUATION when it
    // exceeds the peer's max frame size.
    void append_headers_block(std::uint32_t stream_id, const std::uint8_t* block,
                              std::size_t len, bool end_stream) noexcept;
    std::size_t emit_data(std::uint32_t id, std::int32_t& window, std::string_view body) noexcept;
    bool send_body(std::uint32_t id, StreamBuffer* sb, std::string_view body) noexcept;
    void flush_pending() noexcept;
    // Send queued DATA for a stream; returns true when fully sent (END_STREAM emitted).
    bool flush_pending_stream(std::uint32_t stream_id, StreamBuffer* sb) noexcept;

    [[nodiscard]] StreamBuffer* acquire_stream() noexcept;
    void release_stream(StreamBuffer* sb) noexcept;
    void erase_stream(std::uint32_t stream_id) noexcept;

    // Retained input and unsent DATA across all streams on this connection.
    static constexpr std::size_t kBufferedLimit = 64u << 20;
    std::size_t buffered_bytes_ = 0;
    Role                                       role_;
    Settings                                   local_settings_;
    Settings                                   peer_settings_;
    HpackCodec                                 hpack_enc_;
    HpackCodec                                 hpack_dec_;
    bool                                       preface_received_ = false;
    bool                                       closed_           = false;
    std::uint32_t                              next_stream_id_   = 1;
    std::uint32_t                              last_stream_id_   = 0;
    std::int32_t                               conn_send_window_ = 65535;
    std::int32_t                               conn_recv_window_ = 65535;
    std::size_t                                max_body_size_;
    std::size_t                                in_off_           = 0;
    std::size_t                                out_off_          = 0;
    std::uint32_t                              expect_continuation_sid_ = 0;
    std::vector<std::uint8_t>                  in_buf_;
    std::vector<std::uint8_t>                  out_buf_;
    std::vector<std::uint8_t>                  hpack_scratch_;
    // Flat open-addressing stream table: zero malloc/free per stream after
    // warmup (HTTP/2 stream IDs are 31-bit non-zero, so 0=empty and
    // 0x80000000u=tombstone never collide with valid IDs).
    struct StreamMap {
        static constexpr std::uint32_t kEmpty     = 0u;
        static constexpr std::uint32_t kTombstone = 0x80000000u;
        struct Slot {
            std::uint32_t id = kEmpty;
            StreamBuffer* sb = nullptr;
        };
        std::vector<Slot> slots;
        std::size_t       count = 0;
        std::size_t       used  = 0;

        [[nodiscard]] std::size_t size() const noexcept { return count; }
        [[nodiscard]] bool empty() const noexcept { return count == 0; }

        void rehash(std::size_t new_cap) noexcept {
            std::vector<Slot> next;
            next.resize(new_cap);
            const std::size_t mask = new_cap - 1;
            for (const auto& s : slots) {
                if (s.id == kEmpty || s.id == kTombstone) continue;
                std::size_t idx = (static_cast<std::size_t>(s.id) * 0x9e3779b1u) & mask;
                while (next[idx].id != kEmpty) idx = (idx + 1) & mask;
                next[idx] = s;
            }
            slots.swap(next);
            used = count;
        }

        [[nodiscard]] StreamBuffer* find(std::uint32_t id) const noexcept {
            if (count == 0 || slots.empty()) return nullptr;
            const std::size_t mask = slots.size() - 1;
            std::size_t idx = (static_cast<std::size_t>(id) * 0x9e3779b1u) & mask;
            for (;;) {
                const Slot& s = slots[idx];
                if (s.id == kEmpty) return nullptr;
                if (s.id == id) return s.sb;
                idx = (idx + 1) & mask;
            }
        }

        bool emplace(std::uint32_t id, StreamBuffer* sb) noexcept {
            if (slots.empty()) {
                rehash(16);
            } else if ((used + 1) * 10 >= slots.size() * 7) {
                const std::size_t next_cap = (count * 2 >= slots.size()) ? slots.size() * 2 : slots.size();
                rehash(next_cap);
            }
            const std::size_t mask = slots.size() - 1;
            std::size_t idx = (static_cast<std::size_t>(id) * 0x9e3779b1u) & mask;
            std::size_t first_tomb = slots.size();
            for (;;) {
                Slot& s = slots[idx];
                if (s.id == kEmpty) {
                    const std::size_t dst = (first_tomb < slots.size()) ? first_tomb : idx;
                    if (slots[dst].id == kEmpty) ++used;
                    slots[dst] = Slot{id, sb};
                    ++count;
                    return true;
                }
                if (s.id == id) {
                    s.sb = sb;
                    return false;
                }
                if (s.id == kTombstone && first_tomb == slots.size()) first_tomb = idx;
                idx = (idx + 1) & mask;
            }
        }

        StreamBuffer* erase(std::uint32_t id) noexcept {
            if (count == 0 || slots.empty()) return nullptr;
            const std::size_t mask = slots.size() - 1;
            std::size_t idx = (static_cast<std::size_t>(id) * 0x9e3779b1u) & mask;
            for (;;) {
                Slot& s = slots[idx];
                if (s.id == kEmpty) return nullptr;
                if (s.id == id) {
                    StreamBuffer* sb = s.sb;
                    s.id = kTombstone;
                    s.sb = nullptr;
                    --count;
                    return sb;
                }
                idx = (idx + 1) & mask;
            }
        }
    };
    StreamMap                                  streams_;
    std::size_t                                pending_streams_ = 0;
    std::size_t                                flush_cursor_ = 0;
    std::vector<StreamBuffer*>                 stream_pool_;
    RequestHandler                             on_request_;
};

} // namespace chttp::h2
