#include "chttp/http/router.hpp"

#include <filesystem>
#include <memory>
#include <system_error>
#include <unordered_map>

#include <fcntl.h>
#include <cerrno>
#include <sys/syscall.h>
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

namespace chttp {

void Response::materialize_writer(char* scratch, std::size_t capacity) noexcept {
    if (!body_writer) return;
    std::size_t length = 0;
    if (scratch && capacity) {
        body_writer(body_writer_ctx, scratch, capacity, length);
        if (length <= capacity) {
            body_writer = nullptr;
            body_writer_ctx = nullptr;
            body_view = {scratch, length};
            return;
        }
    }
    retry_writer(scratch ? capacity : 0, length);
}

void Response::retry_writer(std::size_t attempted, std::size_t required) noexcept {
    if (!body_writer) return;
    constexpr std::size_t limit = 64u << 20;
    auto writer = body_writer;
    auto ctx = body_writer_ctx;
    body_writer = nullptr;
    body_writer_ctx = nullptr;
    std::size_t cap = 8192;
    for (;;) {
        if (attempted >= limit) {
            reset();
            text("Response too large", 500);
            return;
        }
        // A capacity+1 sentinel gives a lower bound, not an exact size.
        if (required > attempted + 1 && required <= limit) {
            cap = required;
        } else if (attempted) {
            cap = attempted > limit / 2 ? limit : attempted * 2;
        }
        if (cap < 8192) cap = 8192;
        std::size_t length = 0;
        body_owned.resize(cap);
        writer(ctx, body_owned.data(), cap, length);
        if (length <= cap) {
            body_owned.resize(length);
            body_view = body_owned;
            return;
        }
        attempted = cap;
        required = length;
    }
}


namespace {

std::atomic<std::uint64_t> g_next_router_id{1};
std::atomic<std::uint64_t> g_next_static_cache_id{1};

std::string_view next_segment(std::string_view& path) noexcept {
    while (!path.empty() && path.front() == '/') path.remove_prefix(1);
    if (path.empty()) return {};
    const std::size_t slash = path.find('/');
    if (slash == std::string_view::npos) {
        std::string_view seg = path;
        path = {};
        return seg;
    }
    std::string_view seg = path.substr(0, slash);
    path.remove_prefix(slash + 1);
    return seg;
}

struct StaticCfg {
    std::filesystem::path root;
    int                   dir_fd        = -1;
    ~StaticCfg() { if (dir_fd >= 0) ::close(dir_fd); }
    std::size_t           max_file_size = 0;
    std::uint64_t         cache_id      = 0;
};

const char* mime_for_extension(std::string_view ext) noexcept {
    // ext includes the leading dot; ASCII case-insensitive compare.
    auto eq = [ext](const char* lit) noexcept {
        std::size_t n = 0;
        while (lit[n] != '\0') ++n;
        if (ext.size() != n) return false;
        for (std::size_t i = 0; i < n; ++i) {
            char a = ext[i], b = lit[i];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
            if (a != b) return false;
        }
        return true;
    };
    if (eq(".html") || eq(".htm")) return "text/html; charset=utf-8";
    if (eq(".css"))  return "text/css; charset=utf-8";
    if (eq(".js") || eq(".mjs")) return "text/javascript; charset=utf-8";
    if (eq(".json")) return "application/json";
    if (eq(".txt") || eq(".md")) return "text/plain; charset=utf-8";
    if (eq(".xml")) return "application/xml";
    if (eq(".svg")) return "image/svg+xml";
    if (eq(".png")) return "image/png";
    if (eq(".jpg") || eq(".jpeg")) return "image/jpeg";
    if (eq(".gif")) return "image/gif";
    if (eq(".webp")) return "image/webp";
    if (eq(".avif")) return "image/avif";
    if (eq(".ico")) return "image/x-icon";
    if (eq(".pdf")) return "application/pdf";
    if (eq(".wasm")) return "application/wasm";
    if (eq(".csv")) return "text/csv; charset=utf-8";
    if (eq(".mp4")) return "video/mp4";
    if (eq(".mp3")) return "audio/mpeg";
    return "application/octet-stream";
}

} // namespace

Router::Router() noexcept : id_(g_next_router_id.fetch_add(1, std::memory_order_relaxed)) {}

void Router::add(HttpMethod method, std::string_view pattern, RouteHandler handler) {
    RouteEntry entry;
    entry.fn = std::move(handler);
    add_impl(method, pattern, std::move(entry));
}

void Router::add_impl(HttpMethod method, std::string_view pattern, RouteEntry entry) {
    const auto idx = static_cast<std::size_t>(method);
    if (method == HttpMethod::UNKNOWN || idx >= kMethodCount || pattern.empty()) return;

    auto& table = tables_[idx];

    // Fast path: static route with no ':' or '*'
    if (pattern.find(':') == std::string_view::npos && pattern.find('*') == std::string_view::npos) {
        table.static_routes.insert(std::string(pattern), std::move(entry));
        return;
    }

    // Dynamic route: insert into segment trie
    TrieNode* cur = &table.root;
    std::string_view rem = pattern;
    while (true) {
        std::string_view seg = next_segment(rem);
        if (seg.empty()) break;

        bool is_param = (seg.front() == ':');
        bool is_wild  = (seg.front() == '*');
        std::string key = is_param ? std::string(seg.substr(1)) : std::string(seg);

        TrieNode* found = nullptr;
        for (auto& ch : cur->children) {
            if (ch.is_param == is_param && ch.is_wildcard == is_wild && ch.segment == key) {
                found = &ch;
                break;
            }
        }
        if (!found) {
            TrieNode node;
            node.segment = std::move(key);
            node.is_param = is_param;
            node.is_wildcard = is_wild;
            // Order once during registration. Keep registration order within
            // a priority class so ambiguous parameter names still backtrack.
            auto pos = cur->children.begin();
            while (pos != cur->children.end()) {
                if (!is_wild && (pos->is_wildcard || (!is_param && pos->is_param))) break;
                ++pos;
            }
            found = &*cur->children.insert(pos, std::move(node));
        }
        cur = found;
        if (is_wild) break;
    }
    cur->entry = std::move(entry);
    cur->has_handler = true;
}

void Router::serve_static(std::string_view url_prefix, std::string_view root_dir,
                          std::size_t max_file_size) {
    namespace fs = std::filesystem;
    auto cfg = std::make_shared<StaticCfg>();
    cfg->max_file_size = max_file_size;
    cfg->cache_id = g_next_static_cache_id.fetch_add(1, std::memory_order_relaxed);
    std::error_code ec;
    cfg->root = fs::canonical(fs::path(std::string(root_dir)), ec);
    if (!ec) cfg->dir_fd = ::open(cfg->root.c_str(), O_DIRECTORY | O_CLOEXEC | O_RDONLY);

    std::string pattern(url_prefix);
    if (pattern.empty() || pattern.back() != '/') pattern += '/';
    pattern += '*';

    RouteHandler handler = [cfg](const HttpRequest& req, Response& resp) {
        if (cfg->dir_fd < 0) {
            resp.text("Not Found", 404);
            return;
        }
        const std::string_view rest = req.param("*");
        if (rest.empty() || rest.find('\0') != std::string_view::npos ||
            rest.find('\\') != std::string_view::npos) {
            resp.text("Not Found", 404);
            return;
        }

        // Cache small snapshots. A concurrent truncate must never invalidate
        // memory while the transport is reading it.
        struct CachedFile {
            dev_t device{};
            ino_t inode{};
            timespec modified{}, changed{};
            std::string bytes;
            const char* mime = nullptr;
            bool same(const struct stat& st) const noexcept {
                return device == st.st_dev && inode == st.st_ino &&
                       bytes.size() == static_cast<std::size_t>(st.st_size) &&
                       modified.tv_sec == st.st_mtim.tv_sec && modified.tv_nsec == st.st_mtim.tv_nsec &&
                       changed.tv_sec == st.st_ctim.tv_sec && changed.tv_nsec == st.st_ctim.tv_nsec;
            }
        };
        struct SvHash {
            using is_transparent = void;
            [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
                return static_cast<std::size_t>(fnv1a_64(sv));
            }
            [[nodiscard]] std::size_t operator()(const std::string& s) const noexcept {
                return static_cast<std::size_t>(fnv1a_64(s));
            }
        };
        using FileCache = std::unordered_map<std::string, CachedFile, SvHash, std::equal_to<>>;
        // Bound retention across mounts, including routers destroyed on this thread.
        thread_local std::unordered_map<std::uint64_t, FileCache> caches;
        if (caches.size() >= 4 && !caches.contains(cfg->cache_id)) caches.erase(caches.begin());
        FileCache& cache = caches[cfg->cache_id];

        auto respond = [&](const char* mime, const void* ptr, std::size_t len) {
            resp.status_code = 200;
            resp.content_type = mime;
            resp.ct_ptr_ = mime;
            resp.ct_kind_ = 255;
            resp.body_owned.clear();
            resp.body_writer = nullptr;
            resp.body_writer_ctx = nullptr;
            if (req.method == HttpMethod::HEAD) {
                resp.body_view = {};
                resp.content_length_override = len;
                return;
            }
            resp.content_length_override.reset();
            resp.body_view = len > 0 ? std::string_view(static_cast<const char*>(ptr), len)
                                     : std::string_view{};
        };

        if (rest.front() == '/') { resp.text("Not Found", 404); return; }
        const std::string name(rest);
        int fd = -1;
#if defined(SYS_openat2) && defined(RESOLVE_BENEATH)
        struct open_how how {};
        how.flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
        how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;
        fd = static_cast<int>(::syscall(SYS_openat2, cfg->dir_fd, name.c_str(), &how, sizeof(how)));
        if (fd < 0 && errno == ENOSYS)
#endif
        {
            // Older kernels: walk relative to the directory, refusing symlinks.
            int parent = cfg->dir_fd;
            std::size_t start = 0;
            for (;;) {
                const auto slash = name.find('/', start);
                const auto part = name.substr(start, slash - start);
                const bool last = slash == std::string::npos;
                const int next = part == ".." || part.empty() ? -1 :
                    ::openat(parent, part.c_str(), O_NOFOLLOW | O_CLOEXEC | O_RDONLY |
                             O_NONBLOCK | (last ? 0 : O_DIRECTORY));
                if (parent != cfg->dir_fd) ::close(parent);
                if (next < 0 || last) { fd = next; break; }
                parent = next;
                start = slash + 1;
            }
        }
        if (fd < 0) { resp.text("Not Found", 404); return; }
        struct CloseFd { int fd; ~CloseFd() { ::close(fd); } } close_fd{fd};
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            resp.text("Not Found", 404);
            return;
        }
        const auto size = static_cast<std::size_t>(st.st_size);
        if (size > cfg->max_file_size) { resp.text("Payload Too Large", 413); return; }
        if (auto it = cache.find(rest); it != cache.end()) {
            const auto& cf = it->second;
            if (cf.same(st)) {
                respond(cf.mime, cf.bytes.data(), size);
                return;
            }
            cache.erase(it);
        }
        const char* mime = mime_for_extension(fs::path(name).extension().string());
        if (req.method == HttpMethod::HEAD) { respond(mime, nullptr, size); return; }
        CachedFile cf{st.st_dev, st.st_ino, st.st_mtim, st.st_ctim, {}, mime};
        cf.bytes.resize(size);
        for (std::size_t off = 0; off < size;) {
            auto n = ::read(fd, cf.bytes.data() + off, size - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { resp.text("Service Unavailable", 503); return; }
            off += static_cast<std::size_t>(n);
        }
        if (::fstat(fd, &st) != 0 || !cf.same(st)) {
            resp.text("Service Unavailable", 503);
            return;
        }
        if (size > 32768 || name.size() > 1024) {
            respond(mime, cf.bytes.data(), size);
            resp.body_owned = std::move(cf.bytes);
            resp.body_view = resp.body_owned;
            return;
        }
        if (cache.size() >= 128) cache.erase(cache.begin());
        const auto& stored = cache.emplace(name, std::move(cf)).first->second;
        respond(mime, stored.bytes.data(), size);
    };

    add(HttpMethod::GET, pattern, handler);
    add(HttpMethod::HEAD, pattern, handler);
}

void Router::dispatch(const RouteEntry* entry, const HttpRequest& req, Response& resp) const noexcept {
    for (const auto& mw : middlewares_) {
        if (!mw(req, resp)) return;
    }
    if (entry != nullptr && entry->raw != nullptr) {
        entry->raw(req, resp);
        return;
    }
    if (entry != nullptr && entry->fn) {
        entry->fn(req, resp);
        return;
    }
    resp.text("Not Found", 404);
}

bool Router::match_node(const TrieNode& node, std::string_view remaining,
                        RouteParamList& params, const RouteEntry*& out) noexcept {
    while (!remaining.empty() && remaining.front() == '/') remaining.remove_prefix(1);
    if (remaining.empty()) {
        if (node.has_handler) {
            out = &node.entry;
            return true;
        }
        return false;
    }

    std::string_view next_rem = remaining;
    std::string_view seg = next_segment(next_rem);

    // add_impl orders literals before parameters and wildcards.
    for (const auto& ch : node.children) {
        if (ch.is_param) {
            const auto saved = params.size();
            if (!params.push_back(RouteParam{ch.segment, seg})) return false;
            if (match_node(ch, next_rem, params, out)) return true;
            while (params.size() > saved) params.pop_back();
        } else if (ch.is_wildcard) {
            if (!ch.has_handler) continue;
            if (!params.push_back(RouteParam{"*", remaining})) return false;
            out = &ch.entry;
            return true;
        } else if (ch.segment == seg && match_node(ch, next_rem, params, out)) {
            return true;
        }
    }
    return false;
}

const RouteEntry* Router::match_entry(HttpMethod method, std::string_view path,
                                      RouteParamList& out_params) const noexcept {
    out_params.clear();
    const auto idx = static_cast<std::size_t>(method);
    if (CHTTP_UNLIKELY(method == HttpMethod::UNKNOWN || idx >= kMethodCount)) return nullptr;

    auto lookup = [&](HttpMethod m) -> const RouteEntry* {
        const auto& table = tables_[static_cast<std::size_t>(m)];

        // Flat-table static lookup: one hash + contiguous probe, no TLS
        // cache indirection needed.
        if (CHTTP_LIKELY(!table.static_routes.empty())) {
            if (const RouteEntry* e = table.static_routes.find(path)) return e;
        }

        if (table.root.children.empty()) return nullptr;
        const RouteEntry* out = nullptr;
        return match_node(table.root, path, out_params, out) ? out : nullptr;
    };

    const RouteEntry* entry = lookup(method);
    // RFC 9110 §9.3.2: HEAD is identical to GET except no body is sent
    // (the server suppresses it). Fall back to the GET route when no
    // explicit HEAD handler exists.
    if (entry == nullptr && method == HttpMethod::HEAD) {
        out_params.clear();
        entry = lookup(HttpMethod::GET);
    }
    return entry;
}

const RouteHandler* Router::match(HttpMethod method, std::string_view path,
                                  RouteParamList& out_params) const noexcept {
    const RouteEntry* entry = match_entry(method, path, out_params);
    return entry != nullptr ? &entry->fn : nullptr;
}

} // namespace chttp
