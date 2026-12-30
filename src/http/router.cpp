#include "chttp/http/router.hpp"

#include <filesystem>
#include <memory>
#include <system_error>
#include <unordered_map>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace chttp {

void Response::materialize_writer(char* scratch, std::size_t capacity) noexcept {
    if (!body_writer) return;
    constexpr std::size_t limit = 64u << 20;
    auto writer = body_writer;
    void* ctx = body_writer_ctx;
    body_writer = nullptr;
    body_writer_ctx = nullptr;
    std::size_t length = 0;
    if (scratch && capacity) {
        writer(ctx, scratch, capacity, length);
        if (length <= capacity) {
            body_view = {scratch, length};
            return;
        }
    }
    std::size_t cap = 8192;
    for (;;) {
        if (length > cap && length <= limit) cap = length;
        body_owned.resize(cap);
        length = 0;
        writer(ctx, body_owned.data(), cap, length);
        if (length <= cap) {
            body_owned.resize(length);
            body_view = body_owned;
            return;
        }
        if (cap == limit) {
            reset();
            text("Response too large", 500);
            return;
        }
        cap = cap > limit / 2 ? limit : cap * 2;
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
    bool                  root_ok       = false;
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
            cur->children.push_back(std::move(node));
            found = &cur->children.back();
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
    cfg->root_ok = !ec && fs::is_directory(cfg->root, ec);

    std::string pattern(url_prefix);
    if (pattern.empty() || pattern.back() != '/') pattern += '/';
    pattern += '*';

    RouteHandler handler = [cfg](const HttpRequest& req, Response& resp) {
        if (!cfg->root_ok) {
            resp.text("Not Found", 404);
            return;
        }
        const std::string_view rest = req.param("*");
        if (rest.empty() || rest.find('\0') != std::string_view::npos ||
            rest.find('\\') != std::string_view::npos) {
            resp.text("Not Found", 404);
            return;
        }

        // Per-worker mmap cache: first request for a file resolves +
        // validates the canonical path and mmaps it (page-cache shared,
        // zero-copy body view). Later requests cost one stat on the
        // original path (detects atomic replacements) and serve straight
        // from the mapping — no open/read syscalls, no string copies.
        struct CachedFile {
            std::string path;
            dev_t device{};
            ino_t inode{};
            int fd = -1;
            const void* map = nullptr;
            std::size_t len = 0;
            std::int64_t mtime_sec = 0;
            long mtime_nsec = 0;
            const char* mime = nullptr;
            CachedFile() noexcept = default;
            CachedFile(const CachedFile&) = delete;
            CachedFile& operator=(const CachedFile&) = delete;
            CachedFile(CachedFile&& o) noexcept
                : path(std::move(o.path)), device(o.device), inode(o.inode), fd(o.fd), map(o.map), len(o.len), mtime_sec(o.mtime_sec),
                  mtime_nsec(o.mtime_nsec), mime(o.mime) {
                o.fd = -1; o.map = nullptr; o.len = 0;
            }
            CachedFile& operator=(CachedFile&& o) noexcept {
                if (this != &o) {
                    if (map) ::munmap(const_cast<void*>(map), len);
                    if (fd >= 0) ::close(fd);
                    path = std::move(o.path); device = o.device; inode = o.inode;
                    fd = o.fd; map = o.map; len = o.len;
                    mtime_sec = o.mtime_sec; mtime_nsec = o.mtime_nsec; mime = o.mime;
                    o.fd = -1; o.map = nullptr; o.len = 0;
                }
                return *this;
            }
            ~CachedFile() noexcept {
                if (map) ::munmap(const_cast<void*>(map), len);
                if (fd >= 0) ::close(fd);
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
        thread_local std::unordered_map<std::uint64_t, FileCache> caches;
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

        if (auto it = cache.find(rest); it != cache.end()) {
            CachedFile& cf = it->second;
            struct stat st {};
            if (::stat(cf.path.c_str(), &st) == 0 && st.st_dev == cf.device &&
                st.st_ino == cf.inode && static_cast<std::size_t>(st.st_size) == cf.len &&
                static_cast<std::int64_t>(st.st_mtime) == cf.mtime_sec &&
                st.st_mtim.tv_nsec == cf.mtime_nsec) {
                respond(cf.mime, cf.map, cf.len);
                return;
            }
            cache.erase(it); // stale (mtime/size changed or fd died): remap below
        }

        std::error_code fec;
        const fs::path candidate = cfg->root / fs::path(std::string(rest));
        const fs::path canon = fs::canonical(candidate, fec);
        if (fec || !fs::is_regular_file(canon, fec)) {
            resp.text("Not Found", 404);
            return;
        }
        // Symlink/traversal escape check: canonical target must stay inside
        // the canonical root (relative() yields ".." components otherwise).
        const fs::path rel = fs::relative(canon, cfg->root, fec);
        if (fec || rel.empty() || *rel.begin() == "..") {
            resp.text("Not Found", 404);
            return;
        }
        const int fd = ::open(canon.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            resp.text("Not Found", 404);
            return;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            resp.text("Not Found", 404);
            return;
        }
        const std::size_t size = static_cast<std::size_t>(st.st_size);
        if (size > cfg->max_file_size) {
            ::close(fd);
            resp.text("Payload Too Large", 413);
            return;
        }
        const void* map = nullptr;
        if (size > 0) {
            void* m = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
            if (m == MAP_FAILED) {
                ::close(fd);
                resp.text("Internal Server Error", 500);
                return;
            }
            map = m;
        }
        if (cache.size() >= 1024) cache.erase(cache.begin());
        const char* mime = mime_for_extension(canon.extension().string());
        CachedFile cf;
        cf.path = candidate.native();
        cf.device = st.st_dev;
        cf.inode = st.st_ino;
        cf.fd = fd;
        cf.map = map;
        cf.len = size;
        cf.mtime_sec = static_cast<std::int64_t>(st.st_mtime);
        cf.mtime_nsec = static_cast<long>(st.st_mtim.tv_nsec);
        cf.mime = mime;
        auto inserted = cache.emplace(std::string(rest), std::move(cf));
        const CachedFile& stored = inserted.first->second;
        respond(stored.mime, stored.map, stored.len);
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

    // 1. Exact static child match (highest priority)
    for (const auto& ch : node.children) {
        if (!ch.is_param && !ch.is_wildcard && ch.segment == seg) {
            if (match_node(ch, next_rem, params, out)) return true;
        }
    }

    // 2. Parameter child match (:id)
    for (const auto& ch : node.children) {
        if (ch.is_param) {
            const std::size_t saved = params.size();
            if (!params.push_back(RouteParam{ch.segment, seg})) return false; // >kMaxRouteParams
            if (match_node(ch, next_rem, params, out)) return true;
            while (params.size() > saved) params.pop_back();
        }
    }

    // 3. Wildcard catch-all (*)
    for (const auto& ch : node.children) {
        if (ch.is_wildcard && ch.has_handler) {
            if (!params.push_back(RouteParam{"*", remaining})) return false;
            out = &ch.entry;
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
