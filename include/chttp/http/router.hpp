#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/memory.hpp"
#include "chttp/http/http_types.hpp"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace chttp {

struct Response {
    inline static constexpr const char kCtTextPlain[] = "text/plain; charset=utf-8";
    inline static constexpr const char kCtAppJson[]   = "application/json";
    inline static constexpr const char kCtTextHtml[]  = "text/html; charset=utf-8";

    // Zero-copy direct-to-send_buf writer callback (used by json_write).
    // Set out_len to bytes written on success, or a value > cap on overflow.
    // Write at most cap bytes. The callback may be called again with another buffer;
    // it must be repeatable, and ctx must stay valid until serialization finishes.
    using BodyWriteFn = void (*)(void* ctx, char* dst, std::size_t cap, std::size_t& out_len) noexcept;

    int              status_code     = 200;
    std::uint8_t     ct_kind_        = 0; // 0=text/plain, 1=application/json, 255=other
    const char*      ct_ptr_         = kCtTextPlain;
    std::string_view content_type    = kCtTextPlain;
    std::string_view body_view{};
    std::string      body_owned{};
    BodyWriteFn      body_writer     = nullptr;
    void*            body_writer_ctx = nullptr;
    HeaderList       extra_headers;
    // Explicit Content-Length instead of body.size() (e.g. HEAD responses
    // from serve_static: header carries the file size, body stays empty).
    // For HEAD and 304 this metadata also applies to HTTP/2.
    std::optional<std::size_t> content_length_override;

    CHTTP_FORCE_INLINE void reset() noexcept {
        status_code = 200;
        content_type = kCtTextPlain;
        ct_ptr_ = kCtTextPlain;
        ct_kind_ = 0;
        body_view = {};
        if (CHTTP_UNLIKELY(!body_owned.empty())) body_owned.clear();
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        if (CHTTP_UNLIKELY(!extra_headers.empty())) extra_headers.clear();
        if (CHTTP_UNLIKELY(content_length_override.has_value())) content_length_override.reset();
    }

    // Borrowed text/json/html views must stay valid through serialization;
    // they must not alias this Response's body_owned.
    CHTTP_FORCE_INLINE void text(std::string_view s, int code = 200) noexcept {
        status_code = code;
        content_type = kCtTextPlain;
        ct_ptr_ = kCtTextPlain;
        ct_kind_ = 0;
        body_view = s;
        if (CHTTP_UNLIKELY(!body_owned.empty())) body_owned.clear();
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        if (CHTTP_UNLIKELY(content_length_override.has_value())) content_length_override.reset();
    }

    // Owning overload: an rvalue std::string is MOVED into body_owned instead
    // of being viewed (a view into a temporary would dangle after the call).
    template <typename S>
    requires std::is_same_v<S, std::string>
    CHTTP_FORCE_INLINE void text(S&& s, int code = 200) noexcept {
        status_code = code;
        content_type = kCtTextPlain;
        ct_ptr_ = kCtTextPlain;
        ct_kind_ = 0;
        body_owned = std::move(s);
        body_view = body_owned;
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        content_length_override.reset();
    }

    CHTTP_FORCE_INLINE void json(std::string_view s, int code = 200) noexcept {
        status_code = code;
        content_type = kCtAppJson;
        ct_ptr_ = kCtAppJson;
        ct_kind_ = 1;
        body_view = s;
        if (CHTTP_UNLIKELY(!body_owned.empty())) body_owned.clear();
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        if (CHTTP_UNLIKELY(content_length_override.has_value())) content_length_override.reset();
    }

    template <typename S>
    requires std::is_same_v<S, std::string>
    CHTTP_FORCE_INLINE void json(S&& s, int code = 200) noexcept {
        status_code = code;
        content_type = kCtAppJson;
        ct_ptr_ = kCtAppJson;
        ct_kind_ = 1;
        body_owned = std::move(s);
        body_view = body_owned;
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        content_length_override.reset();
    }

    // Stream JSON directly into the worker's cork/send buffer (zero intermediate copy!).
    CHTTP_FORCE_INLINE void json_write(BodyWriteFn fn, void* ctx = nullptr, int code = 200) noexcept {
        status_code = code;
        content_type = kCtAppJson;
        ct_ptr_ = kCtAppJson;
        ct_kind_ = 1;
        body_view = {};
        if (CHTTP_UNLIKELY(!body_owned.empty())) body_owned.clear();
        body_writer = fn;
        body_writer_ctx = ctx;
        if (CHTTP_UNLIKELY(content_length_override.has_value())) content_length_override.reset();
    }

    CHTTP_FORCE_INLINE void json_owned(std::string s, int code = 200) noexcept {
        status_code = code;
        content_type = kCtAppJson;
        ct_ptr_ = kCtAppJson;
        ct_kind_ = 1;
        body_owned = std::move(s);
        body_view = body_owned;
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        content_length_override.reset();
    }

    CHTTP_FORCE_INLINE void html(std::string_view s, int code = 200) noexcept {
        status_code = code;
        content_type = kCtTextHtml;
        ct_ptr_ = kCtTextHtml;
        ct_kind_ = 255;
        body_view = s;
        body_owned.clear();
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        content_length_override.reset();
    }

    template <typename S>
    requires std::is_same_v<S, std::string>
    CHTTP_FORCE_INLINE void html(S&& s, int code = 200) noexcept {
        status_code = code;
        content_type = kCtTextHtml;
        ct_ptr_ = kCtTextHtml;
        ct_kind_ = 255;
        body_owned = std::move(s);
        body_view = body_owned;
        body_writer = nullptr;
        body_writer_ctx = nullptr;
        content_length_override.reset();
    }

    // For transports that cannot write directly into the HTTP/1 output buffer.
    // A successful scratch view remains valid only while scratch is alive.
    void materialize_writer(char* scratch = nullptr, std::size_t capacity = 0) noexcept;
    // Resume after a failed direct write. Writers report either the required
    // size or capacity + 1 when they cannot predict the final size.
    void retry_writer(std::size_t attempted, std::size_t required) noexcept;

    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view body() const noexcept {
        return body_owned.empty() ? body_view : std::string_view(body_owned);
    }
};

using RouteHandler = std::function<void(const HttpRequest&, Response&)>;

// Stateless callables (captureless lambdas, free functions) also convert to a
// plain function pointer: dispatching through it skips std::function's
// type-erased invoker (one indirect call instead of two) on the hot path.
using RawRouteHandler = void (*)(const HttpRequest&, Response&);

struct RouteEntry {
    RouteHandler    fn;              // always populated (compat + capturing handlers)
    RawRouteHandler raw = nullptr;   // non-null when the handler is stateless
};

// Pre-dispatch middleware: return false to short-circuit (handler skipped,
// whatever response the middleware set is sent). Runs in registration order
// before the handler, including for 404s. Register before serving.
using Middleware = std::function<bool(const HttpRequest&, Response&)>;

// ============================================================================
// Ultra-Fast Hybrid Router (O(1) Static Fast-Path + Segment Trie)
// ----------------------------------------------------------------------------
// - Static routes (e.g. "/api/v1/health", "/json") hit an O(1) hash table
//   with zero allocations and ~15-30 ns lookup latency!
// - Dynamic routes (e.g. "/users/:id/posts/:pid" or "/static/*") match via
//   a compact segment trie directly into `RouteParamList` (stack array).
// ============================================================================
class Router {
public:
    Router() noexcept;

    void add(HttpMethod method, std::string_view pattern, RouteHandler handler);

    // Stateless handlers (captureless lambdas / function pointers) register
    // through this overload and dispatch via the raw function pointer.
    template <typename F>
    auto add(HttpMethod method, std::string_view pattern, F&& handler)
        -> std::enable_if_t<std::is_convertible_v<std::decay_t<F>, RawRouteHandler>> {
        std::decay_t<F> decayed = std::forward<F>(handler);
        RouteEntry entry;
        entry.raw = decayed;
        entry.fn = std::move(decayed);
        add_impl(method, pattern, std::move(entry));
    }

    CHTTP_FORCE_INLINE void get(std::string_view pattern, RouteHandler h)    { add(HttpMethod::GET, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void post(std::string_view pattern, RouteHandler h)   { add(HttpMethod::POST, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void put(std::string_view pattern, RouteHandler h)    { add(HttpMethod::PUT, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void del(std::string_view pattern, RouteHandler h)    { add(HttpMethod::DELETE_, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void patch(std::string_view pattern, RouteHandler h)  { add(HttpMethod::PATCH, pattern, std::move(h)); }

    template <typename F>
    auto get(std::string_view pattern, F&& h)
        -> std::enable_if_t<std::is_convertible_v<std::decay_t<F>, RawRouteHandler>> {
        add(HttpMethod::GET, pattern, std::forward<F>(h));
    }
    template <typename F>
    auto post(std::string_view pattern, F&& h)
        -> std::enable_if_t<std::is_convertible_v<std::decay_t<F>, RawRouteHandler>> {
        add(HttpMethod::POST, pattern, std::forward<F>(h));
    }
    template <typename F>
    auto put(std::string_view pattern, F&& h)
        -> std::enable_if_t<std::is_convertible_v<std::decay_t<F>, RawRouteHandler>> {
        add(HttpMethod::PUT, pattern, std::forward<F>(h));
    }
    template <typename F>
    auto del(std::string_view pattern, F&& h)
        -> std::enable_if_t<std::is_convertible_v<std::decay_t<F>, RawRouteHandler>> {
        add(HttpMethod::DELETE_, pattern, std::forward<F>(h));
    }
    template <typename F>
    auto patch(std::string_view pattern, F&& h)
        -> std::enable_if_t<std::is_convertible_v<std::decay_t<F>, RawRouteHandler>> {
        add(HttpMethod::PATCH, pattern, std::forward<F>(h));
    }

    // Serve regular files below root_dir at url_prefix (GET + HEAD), with
    // MIME-by-extension, path-traversal/symlink escape protection, and a
    // per-file size cap. Files are read fully into memory (cap enforced):
    // intended for assets, not large downloads. Directory requests -> 404.
    void serve_static(std::string_view url_prefix, std::string_view root_dir,
                      std::size_t max_file_size = 16 * 1024 * 1024);

    // Append a pre-dispatch middleware (see Middleware above).
    void use(Middleware mw) { middlewares_.push_back(std::move(mw)); }
    [[nodiscard]] CHTTP_FORCE_INLINE bool has_middleware() const noexcept { return !middlewares_.empty(); }
    [[nodiscard]] std::size_t middleware_count() const noexcept { return middlewares_.size(); }

    // Run middleware chain, then the handler (or 404 when entry is null).
    void dispatch(const RouteEntry* entry, const HttpRequest& req, Response& resp) const noexcept;

    // Match route with zero heap allocation. Returns nullptr if not found.
    [[nodiscard]] const RouteEntry* match_entry(HttpMethod method, std::string_view path,
                                                RouteParamList& out_params) const noexcept;

    // Compat wrapper: the std::function view of match_entry (nullptr if none).
    [[nodiscard]] const RouteHandler* match(HttpMethod method, std::string_view path,
                                            RouteParamList& out_params) const noexcept;

private:
    static constexpr std::size_t kMethodCount = 10;

    struct TrieNode {
        std::string segment;
        bool        is_param    = false;
        bool        is_wildcard = false;
        bool        has_handler = false;
        RouteEntry  entry;
        std::vector<TrieNode> children;
    };

    // Flat open-addressing hash table for static routes: one contiguous
    // slot array (single cache region), linear probing, word-at-a-time
    // hash. Entries live in stable heap nodes so returned pointers stay
    // valid across table growth (same guarantee unordered_map gave).
    struct FlatRouteTable {
        struct Slot {
            std::uint64_t hash = 0;
            std::string key;
            std::unique_ptr<RouteEntry> entry;
            bool occupied = false;
        };
        std::vector<Slot> slots;
        std::size_t count = 0;
        std::size_t mask = 0;

        static std::uint64_t hash_of(std::string_view sv) noexcept {
            const std::uint8_t* p = reinterpret_cast<const std::uint8_t*>(sv.data());
            const std::size_t n = sv.size();
            auto rd64 = [](const std::uint8_t* q) noexcept {
                std::uint64_t v = 0;
                std::memcpy(&v, q, 8);
                return v;
            };
            std::uint64_t h = 0x9e3779b97f4a7c15ULL * (static_cast<std::uint64_t>(n) + 0x9e3779b97f4a7c15ULL);
            if (n >= 16) {
                h ^= rd64(p) * 0xbf58476d1ce4e5b9ULL;
                h ^= rd64(p + n - 8) * 0x94d049bb133111ebULL;
                std::size_t i = 8;
                while (i + 16 <= n - 8) {
                    h ^= rd64(p + i) * 0xbf58476d1ce4e5b9ULL;
                    h = (h << 27) | (h >> 37);
                    h ^= rd64(p + i + 8) * 0x94d049bb133111ebULL;
                    i += 16;
                }
                // Include the 1..15 bytes left between the processed prefix
                // and the final word. Overlap is safe even for a 17-byte key.
                if (i < n - 8) {
                    h ^= rd64(p + i) * 0x9e3779b97f4a7c15ULL;
                    if (i + 8 < n - 8) {
                        h = (h << 27) | (h >> 37);
                        h ^= rd64(p + n - 16) * 0x94d049bb133111ebULL;
                    }
                }
            } else if (n >= 8) {
                h ^= rd64(p) * 0xbf58476d1ce4e5b9ULL;
                h ^= rd64(p + n - 8) * 0x94d049bb133111ebULL;
            } else if (n > 0) {
                std::uint64_t v = 0;
                std::memcpy(&v, p, n);
                h ^= v * 0xbf58476d1ce4e5b9ULL;
            }
            h ^= h >> 29;
            h *= 0xbf58476d1ce4e5b9ULL;
            h ^= h >> 32;
            return h;
        }

        void grow() {
            std::vector<Slot> next(slots.empty() ? 16 : slots.size() * 2);
            const std::size_t nmask = next.size() - 1;
            for (auto& s : slots) {
                if (!s.occupied) continue;
                std::size_t idx = static_cast<std::size_t>(s.hash) & nmask;
                while (next[idx].occupied) idx = (idx + 1) & nmask;
                next[idx].hash = s.hash;
                next[idx].key = std::move(s.key);
                next[idx].entry = std::move(s.entry);
                next[idx].occupied = true;
            }
            slots = std::move(next);
            mask = nmask;
        }

        void insert(std::string key, RouteEntry entry) {
            if (slots.empty() || (count + 1) * 10 >= slots.size() * 7) grow();
            const std::uint64_t h = hash_of(key);
            std::size_t idx = static_cast<std::size_t>(h) & mask;
            while (slots[idx].occupied) {
                if (slots[idx].hash == h && slots[idx].key == key) {
                    *slots[idx].entry = std::move(entry);
                    return;
                }
                idx = (idx + 1) & mask;
            }
            slots[idx].hash = h;
            slots[idx].key = std::move(key);
            slots[idx].entry = std::make_unique<RouteEntry>(std::move(entry));
            slots[idx].occupied = true;
            ++count;
        }

        [[nodiscard]] const RouteEntry* find(std::string_view path) const noexcept {
            if (slots.empty()) return nullptr;
            const std::uint64_t h = hash_of(path);
            std::size_t idx = static_cast<std::size_t>(h) & mask;
            for (;;) {
                const Slot& s = slots[idx];
                if (!s.occupied) return nullptr;
                if (s.hash == h && std::string_view(s.key) == path) return s.entry.get();
                idx = (idx + 1) & mask;
            }
        }

        [[nodiscard]] bool empty() const noexcept { return count == 0; }
    };

    struct MethodTable {
        FlatRouteTable static_routes;
        TrieNode root;
    };

    [[maybe_unused]] std::uint64_t id_ = 0;
    MethodTable                tables_[kMethodCount];
    std::vector<Middleware>    middlewares_;

    void add_impl(HttpMethod method, std::string_view pattern, RouteEntry entry);

    static bool match_node(const TrieNode& node, std::string_view remaining,
                           RouteParamList& params, const RouteEntry*& out) noexcept;
};

} // namespace chttp
