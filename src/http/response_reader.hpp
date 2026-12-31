#pragma once
#include "chttp/http/http_client.hpp"
#include <algorithm>

namespace chttp::detail {

// The same state machine accepts arbitrarily split reads from either transport.
// Only incomplete headers, chunk length lines and trailers survive a read.
class ResponseReader {
    enum class Phase { headers, fixed, eof, size, data, delimiter, trailers };
    Phase phase_ = Phase::headers;
    std::size_t remaining_ = 0;
    std::size_t header_budget_ = 65536;
    std::size_t wire_budget_;
    std::string pending_;
    bool keep_alive_ = false;
    bool deliver_ = false;

    bool emit(std::string_view bytes, const BodySink& sink) {
        if (bytes.empty() || !deliver_) return true;
        if (sink && !sink(bytes)) {
            stopped = true;
            return false;
        }
        if (!sink) response.body.append(bytes);
        return true;
    }

    ParseResult finish(std::string_view tail) {
        response.ok = true;
        reusable = keep_alive_ && tail.empty() && phase_ != Phase::eof;
        return ParseResult::Complete;
    }

public:
    ClientResponse response;
    bool reusable = false;
    bool head_only = false;
    bool stopped = false;
    bool started = false;

    explicit ResponseReader(std::size_t limit) : wire_budget_(limit) {}

    ParseResult eof() {
        return phase_ == Phase::eof ? finish({}) : ParseResult::Error;
    }

    ParseResult feed(std::string_view bytes, const BodySink& sink) {
        started = true;
        if (phase_ == Phase::headers) {
            const auto old = pending_.size();
            pending_.append(bytes);
            auto scan = old > 3 ? old - 3 : 0;
            for (;;) {
                auto end = pending_.find("\r\n\r\n", scan);
                if (end == std::string::npos)
                    return pending_.size() > header_budget_ ? ParseResult::Error : ParseResult::Incomplete;
                if (end + 4 > header_budget_) return ParseResult::Error;
                HttpResponseView view;
                std::size_t used = 0;
                if (Http1Parser::parse_response(pending_, view, used, true) != ParseResult::Complete ||
                    used != end + 4) return ParseResult::Error;
                header_budget_ -= used;
                if (view.status_code < 200 && view.status_code != 101) {
                    pending_.erase(0, used);
                    scan = 0;
                    continue;
                }
                response.status_code = view.status_code;
                response.content_type.assign(view.get_header("Content-Type"));
                response.location.assign(view.get_header("Location"));
                response.raw_headers.assign(pending_, 0, used);
                keep_alive_ = view.keep_alive && view.status_code != 101;
                deliver_ = !sink || (view.status_code >= 200 && view.status_code < 300);
                // The unread suffix always belongs to the current input block.
                bytes = bytes.substr(bytes.size() - (pending_.size() - used));
                if (head_only || view.status_code == 101 || view.status_code == 204 || view.status_code == 304)
                    return finish(bytes);
                if (view.chunked) phase_ = Phase::size;
                else if (!view.get_header("Content-Length").empty()) {
                    phase_ = Phase::fixed;
                    remaining_ = view.content_length;
                    if (remaining_ > wire_budget_) return ParseResult::Error;
                    if (!remaining_) return finish(bytes);
                } else phase_ = Phase::eof;
                pending_.clear();
                break;
            }
        }
        if (bytes.size() > wire_budget_) return ParseResult::Error;
        wire_budget_ -= bytes.size();
        while (!bytes.empty()) {
            if (phase_ == Phase::eof)
                return emit(bytes, sink) ? ParseResult::Incomplete : ParseResult::Error;
            if (phase_ == Phase::fixed || phase_ == Phase::data) {
                const auto n = std::min(bytes.size(), remaining_);
                if (!emit(bytes.substr(0, n), sink)) return ParseResult::Error;
                remaining_ -= n;
                bytes.remove_prefix(n);
                if (remaining_) return ParseResult::Incomplete;
                if (phase_ == Phase::fixed) return finish(bytes);
                phase_ = Phase::delimiter;
                continue;
            }

            const auto lf = bytes.find('\n');
            const auto n = lf == bytes.npos ? bytes.size() : lf + 1;
            if (n > 65536 - pending_.size()) return ParseResult::Error;
            pending_.append(bytes.substr(0, n));
            bytes.remove_prefix(n);
            if (lf == bytes.npos) return ParseResult::Incomplete;
            if (!pending_.ends_with("\r\n")) return ParseResult::Error;
            if (phase_ == Phase::trailers) {
                if (!pending_.ends_with("\r\n\r\n")) continue;
                Http1Parser::ChunkCursor cursor;
                if (Http1Parser::decode_chunked_inplace(pending_.data(), pending_.size(), 0, cursor)
                    != ParseResult::Complete || cursor.wire != pending_.size()) return ParseResult::Error;
                return finish(bytes);
            }
            if (phase_ == Phase::delimiter) {
                if (pending_ != "\r\n") return ParseResult::Error;
                phase_ = Phase::size;
            } else {
                auto line = std::string_view(pending_).substr(0, pending_.size() - 2);
                if (!Http1Parser::parse_chunk_size(line, remaining_)) return ParseResult::Error;
                if (!remaining_) {
                    pending_ = "0\r\n";
                    phase_ = Phase::trailers;
                    continue;
                }
                phase_ = Phase::data;
            }
            pending_.clear();
        }
        return ParseResult::Incomplete;
    }
};
} // namespace chttp::detail
