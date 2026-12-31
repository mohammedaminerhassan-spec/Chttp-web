#pragma once

// ============================================================================
// Extra Zero-Allocation JSON Helpers (on top of JsonWriter)
// ----------------------------------------------------------------------------
// - Stack-buffer encoder for hot small payloads (0 heap allocations)
// - Optional / array / raw-literal helpers with strict overflow tracking
// - Controlled via CHTTP_ENABLE_JSON_EXTRA in CMake
// ============================================================================

#include "chttp/json/json.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

namespace chttp::json {

// Encodes JSON into a caller-supplied fixed stack buffer.
// Returns std::string_view into `buf`, or empty view on overflow.
template<std::size_t N, typename Fn>
[[nodiscard]] inline std::string_view encode_stack(std::array<char, N>& buf, Fn&& fn) noexcept {
    JsonWriter w(buf.data(), buf.size());
    fn(w);
    if (CHTTP_UNLIKELY(w.overflow())) return {};
    return {buf.data(), w.size()};
}

// Writes a key/value pair only when `opt` holds a value.
template<typename T>
CHTTP_FORCE_INLINE void kv_optional(JsonWriter& w, std::string_view key,
                                    const std::optional<T>& opt) noexcept {
    if (opt.has_value()) {
        w.kv(key, *opt);
    }
}

// Writes a JSON array of strings without intermediate allocations.
CHTTP_FORCE_INLINE void write_string_array(JsonWriter& w,
                                           std::span<const std::string_view> items) noexcept {
    w.begin_array();
    for (std::string_view s : items) {
        w.val_string(s);
    }
    w.end_array();
}

// Writes a JSON array of int64 values without intermediate allocations.
CHTTP_FORCE_INLINE void write_int_array(JsonWriter& w,
                                        std::span<const std::int64_t> items) noexcept {
    w.begin_array();
    for (std::int64_t v : items) {
        w.val_int(v);
    }
    w.end_array();
}

// Fast constant-keyed null field helper.
CHTTP_FORCE_INLINE void kv_null(JsonWriter& w, std::string_view key) noexcept {
    w.key_raw(key);
    w.val_null();
}

// Fast error JSON envelope: {"error":"<msg>","code":<code>}
CHTTP_FORCE_INLINE void write_error(JsonWriter& w, std::string_view msg, int code) noexcept {
    w.begin_object();
    w.kv("error", msg);
    w.kv("code", static_cast<std::int64_t>(code));
    w.end_object();
}

} // namespace chttp::json
