#include "chttp/http/async_client.hpp"
#include "response_reader.hpp"

#include <cerrno>
#include <cstring>
#include <mutex>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>

namespace chttp {

struct AsyncHttpClient::Impl {
    struct Address {
        Id id;
        sockaddr_storage addr{};
        socklen_t len = 0;
    };

    // Resolver callbacks can arrive after cancellation or destruction. They
    // only touch this mailbox, never a request, a loop or an Impl pointer.
    struct Mailbox {
        int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        std::mutex mutex;
        std::vector<Address> ready;
        ~Mailbox() { if (fd >= 0) ::close(fd); }
    };
    struct Lookup {
        std::weak_ptr<Mailbox> mailbox;
        Id id;
    };
    struct Channel {
        TcpSocket socket;
        std::unique_ptr<TlsSession> tls;
        std::string origin;
    };
    struct Request {
        Impl& owner;
        Id id;
        ParsedUrl url;
        Completion done;
        BodySink sink;
        detail::ResponseReader reader;
        Channel channel;
        TimerWheel::TimerNode* timer = nullptr;
        std::uint64_t handle = 0;
        std::string wire;
        std::size_t sent = 0;
        std::string encrypted;
        std::size_t flushed = 0;
        bool connecting = false;
        bool reused = false;
        bool retry_get = false;
        bool in_sink = false;
        bool cancelled = false;

        Request(Impl& client, Id key, ParsedUrl target, Completion cb, BodySink writer)
            : owner(client), id(key), url(std::move(target)), done(std::move(cb)),
              sink(std::move(writer)), reader(client.limit) {}
    };

    EventLoop& loop;
    const std::size_t capacity;
    const std::size_t limit;
    TlsContext tls;
    std::shared_ptr<Mailbox> mailbox = std::make_shared<Mailbox>();
    std::uint64_t mailbox_handle;
    std::unordered_map<Id, std::unique_ptr<Request>> requests;
    std::vector<Channel> idle;
    // Cancelled lookups still occupy resolver capacity until their reply
    // is drained. This also bounds cache-hit replies queued before a poll.
    std::size_t outstanding_dns = 0;
    Id sequence = 0;
    bool closing = false;

    Impl(EventLoop& owner, std::size_t max_active, std::size_t max_bytes)
        : loop(owner), capacity(max_active), limit(max_bytes),
          mailbox_handle(loop.add(mailbox->fd, kEvRead, on_dns, this)) {}

    ~Impl() {
        closing = true;
        if (mailbox_handle) loop.remove_handle(mailbox_handle);
        mailbox.reset();
        while (!requests.empty()) finish(*requests.begin()->second, Error::cancelled);
    }

    void finish(Request& req, Error error) {
        if (req.handle) loop.remove_handle(req.handle);
        if (req.timer) loop.timers().cancel(req.timer);
        if (error == Error::none && req.reader.reusable && req.encrypted.empty() &&
            idle.size() < std::min<std::size_t>(capacity, 16))
            idle.push_back(std::move(req.channel));
        auto cb = std::move(req.done);
        auto response = std::move(req.reader.response);
        if (error != Error::none) response.ok = false;
        const Id id = req.id;
        requests.erase(id);
        cb(error, std::move(response));
    }

    static void expire(void* user) noexcept {
        auto& req = *static_cast<Request*>(user);
        req.timer = nullptr;
        req.owner.finish(req, Error::timeout);
    }

    static void resolved(void* user, bool ok, const void* addr, std::uint32_t len) noexcept {
        std::unique_ptr<Lookup> lookup(static_cast<Lookup*>(user));
        auto box = lookup->mailbox.lock();
        if (!box) return;
        Address result{lookup->id};
        if (ok && len <= sizeof(result.addr)) {
            std::memcpy(&result.addr, addr, len);
            result.len = len;
        }
        std::lock_guard guard(box->mutex);
        box->ready.push_back(result);
        if (box->ready.size() == 1) {
            std::uint64_t signal = 1;
            while (::write(box->fd, &signal, sizeof(signal)) < 0 && errno == EINTR) {}
        }
    }

    bool resolve(Request& req) {
        if (outstanding_dns >= capacity) return false;
        auto* lookup = new Lookup{mailbox, req.id};
        ++outstanding_dns;
        if (dns_resolve_async(req.url.host, req.url.port, resolved, lookup)) return true;
        --outstanding_dns;
        delete lookup;
        return false;
    }

    static void on_dns(int fd, std::uint32_t, void* user) noexcept {
        auto& client = *static_cast<Impl*>(user);
        std::uint64_t signal;
        while (::read(fd, &signal, sizeof(signal)) < 0 && errno == EINTR) {}
        std::vector<Address> ready;
        {
            std::lock_guard guard(client.mailbox->mutex);
            ready.swap(client.mailbox->ready);
        }
        client.outstanding_dns -= ready.size();
        for (auto& result : ready) {
            auto it = client.requests.find(result.id);
            if (it == client.requests.end()) continue;
            auto& req = *it->second;
            if (!result.len) client.finish(req, Error::dns);
            else if (!client.connect(req, result)) client.finish(req, Error::connect);
        }
    }

    bool watch(Request& req) {
        req.handle = loop.add(req.channel.socket.native_handle(), kEvRead | kEvWrite | kEvReadClosed,
                              on_io, &req);
        return req.handle != 0;
    }

    bool connect(Request& req, Address& address) {
        int fd = ::socket(address.addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) return false;
        req.channel.socket = TcpSocket(fd);
        req.channel.socket.set_nodelay();
        if (::connect(fd, reinterpret_cast<sockaddr*>(&address.addr), address.len) < 0 &&
            errno != EINPROGRESS) return false;
        req.connecting = true;
        return watch(req);
    }

    Id submit(HttpMethod method, std::string_view url, std::string_view body,
              std::string_view type, Completion done, BodySink sink, std::uint32_t timeout) {
        if (closing || !mailbox_handle || requests.size() >= capacity || !done ||
            !timeout || url.size() > 65536) return 0;
        switch (method) {
            case HttpMethod::GET:
            case HttpMethod::HEAD:
                if (!body.empty()) return 0;
                break;
            case HttpMethod::POST:
            case HttpMethod::PUT:
            case HttpMethod::PATCH:
            case HttpMethod::DELETE_:
            case HttpMethod::OPTIONS:
                break;
            default: return 0;
        }
        if (body.size() > limit || type.size() > 8192 ||
            !Http1Parser::valid_response_field({"Content-Type", type})) return 0;
        auto target = HttpClient::parse_url(url);
        if (!target.valid || !target.port) return 0;
        if (target.tls && !tls.valid() && !tls.init_client(true, false)) return 0;
        const auto id = ++sequence;
        auto job = std::make_unique<Request>(*this, id, std::move(target), std::move(done), std::move(sink));
        auto& req = *job;
        if (req.sink) {
            req.sink = [current = &req, consume = std::move(req.sink)](std::string_view bytes) {
                return consume(bytes) && !current->cancelled;
            };
        }
        std::string host = req.url.host;
        if (host.find(':') != host.npos) host = "[" + host + "]";
        if (req.url.port != (req.url.tls ? 443 : 80)) host += ":" + std::to_string(req.url.port);
        req.channel.origin = (req.url.tls ? "https://" : "http://") + host;
        req.retry_get = method == HttpMethod::GET;
        req.reader.head_only = method == HttpMethod::HEAD;
        const auto overhead = host.size() + req.url.path.size() + type.size() + 160;
        if (body.size() > req.wire.max_size() - overhead) return 0;
        req.wire.resize(overhead + body.size());
        Http1Builder builder(req.wire.data(), req.wire.size());
        auto bytes = builder.build_request(method, req.url.path, host, body, type);
        if (bytes.empty()) return 0;
        req.wire.resize(bytes.size());
        req.timer = loop.timers().schedule(timeout, expire, &req, steady_now_ms());
        if (!req.timer) return 0;
        for (auto& channel : idle) {
            if (channel.origin != req.channel.origin) continue;
            req.channel = std::move(channel);
            if (&channel != &idle.back()) channel = std::move(idle.back());
            idle.pop_back();
            req.reused = true;
            break;
        }
        if (!(req.reused ? watch(req) : resolve(req))) {
            loop.timers().cancel(req.timer);
            return 0;
        }
        requests.emplace(id, std::move(job));
        return id;
    }

    // The GET is idempotent. A stale pooled socket can only be retried
    // before receiving the first response byte, under the original timer.
    void transport_error(Request& req) {
        if (req.retry_get && req.reused && !req.reader.started) {
            loop.remove_handle(req.handle);
            req.handle = 0;
            req.reused = false;
            req.channel.socket.close();
            req.channel.tls.reset();
            req.encrypted.clear();
            req.sent = req.flushed = 0;
            if (resolve(req)) return;
        }
        finish(req, Error::transport);
    }

    static void on_io(int fd, std::uint32_t, void* user) noexcept {
        auto& req = *static_cast<Request*>(user);
        auto& client = req.owner;
        if (req.connecting) {
            int error = 0;
            socklen_t len = sizeof(error);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error)
                return client.finish(req, Error::connect);
            req.connecting = false;
            if (req.url.tls) {
                req.channel.tls = std::make_unique<TlsSession>(client.tls, req.url.host);
                if (!req.channel.tls->valid()) return client.finish(req, Error::tls);
            }
        }
        client.pump(req);
    }

    static IoResult write_pending(TcpSocket& socket, std::string_view bytes, std::size_t& offset) {
        while (offset < bytes.size()) {
            std::size_t n = 0;
            auto result = socket.send_some(reinterpret_cast<const std::uint8_t*>(bytes.data() + offset),
                                           bytes.size() - offset, n);
            if (result != IoResult::Ok) return result;
            if (!n) return IoResult::Error;
            offset += n;
        }
        return IoResult::Ok;
    }

    bool wait_for(Request& req, bool writing) {
        if (loop.modify_handle(req.handle, kEvRead | kEvReadClosed | (writing ? kEvWrite : 0u)))
            return true;
        finish(req, Error::transport);
        return false;
    }

    bool flush_tls(Request& req) {
        std::uint8_t buf[16384];
        for (;;) {
            if (req.encrypted.empty()) {
                auto n = req.channel.tls->drain_encrypted(buf, sizeof(buf));
                if (!n) return true;
                req.encrypted.assign(reinterpret_cast<char*>(buf), n);
                req.flushed = 0;
            }
            auto status = write_pending(req.channel.socket, req.encrypted, req.flushed);
            if (status != IoResult::Ok) {
                if (status == IoResult::WouldBlock) wait_for(req, true);
                else transport_error(req);
                return false;
            }
            req.encrypted.clear();
        }
    }

    void pump(Request& req) {
        auto& channel = req.channel;
        auto* ssl = channel.tls.get();
        std::uint8_t block[16384];
        std::size_t budget = 256 * 1024;
        while (budget) {
            std::size_t n = 0;
            if (ssl) {
                if (!flush_tls(req)) return;
                TlsStatus status;
                if (!ssl->handshake_done()) {
                    status = ssl->do_handshake();
                } else if (req.sent < req.wire.size()) {
                    auto* data = reinterpret_cast<const std::uint8_t*>(req.wire.data() + req.sent);
                    status = ssl->write(data, std::min<std::size_t>(16384, req.wire.size() - req.sent), n);
                    budget -= std::min(budget, n);
                    req.sent += n;
                    n = 0;
                } else {
                    status = ssl->read(block, std::min(sizeof(block), budget), n);
                }
                if (status == TlsStatus::Closed) return end_stream(req);
                if (status == TlsStatus::Error) return finish(req, Error::tls);
                if (status == TlsStatus::WantWrite) {
                    if (flush_tls(req) && wait_for(req, true) && !loop.rearm_handle(req.handle))
                        finish(req, Error::transport);
                    return;
                }
                if (status == TlsStatus::WantRead) {
                    if (!flush_tls(req)) return;
                    auto result = channel.socket.recv_some(block, sizeof(block), n);
                    if (result == IoResult::WouldBlock) {
                        wait_for(req, false);
                        return;
                    }
                    if (result != IoResult::Ok || ssl->feed_encrypted(block, n) != n)
                        return transport_error(req);
                    continue;
                }
                if (!n) continue;
            } else {
                // A large upload must yield to other sockets on this loop.
                const auto end = req.sent + std::min(budget, req.wire.size() - req.sent);
                const auto before = req.sent;
                auto result = write_pending(channel.socket, std::string_view(req.wire).substr(0, end), req.sent);
                budget -= req.sent - before;
                if (result == IoResult::WouldBlock) {
                    wait_for(req, true);
                    return;
                }
                if (result != IoResult::Ok) return transport_error(req);
                if (!budget) break;
                result = channel.socket.recv_some(block, std::min(sizeof(block), budget), n);
                if (result == IoResult::WouldBlock) {
                    wait_for(req, false);
                    return;
                }
                if (result == IoResult::Eof) return end_stream(req);
                if (result != IoResult::Ok) return transport_error(req);
            }
            req.in_sink = true;
            auto result = req.reader.feed({reinterpret_cast<const char*>(block), n}, req.sink);
            req.in_sink = false;
            if (req.cancelled) return finish(req, Error::cancelled);
            if (result == ParseResult::Complete) return finish(req, Error::none);
            if (result == ParseResult::Error)
                return finish(req, req.reader.stopped ? Error::sink : Error::response);
            budget -= n;
        }
        // Rechecking writable readiness also resumes buffered TLS plaintext
        // when the last read drained the kernel socket exactly at the quota.
        if (wait_for(req, true) && !loop.rearm_handle(req.handle)) finish(req, Error::transport);
    }

    void end_stream(Request& req) {
        if (!req.reader.started) return transport_error(req);
        const auto result = req.reader.eof();
        finish(req, result == ParseResult::Complete ? Error::none : Error::response);
    }
};

AsyncHttpClient::AsyncHttpClient(EventLoop& loop, std::size_t max_active, std::size_t max_wire_bytes)
    : impl_(std::make_unique<Impl>(loop, max_active, max_wire_bytes)) {}

AsyncHttpClient::~AsyncHttpClient() = default;

AsyncHttpClient::Id AsyncHttpClient::get(std::string_view url, Completion done, BodySink sink,
                                         std::uint32_t timeout_ms) {
    return request(HttpMethod::GET, url, {}, {}, std::move(done), std::move(sink), timeout_ms);
}

AsyncHttpClient::Id AsyncHttpClient::request(HttpMethod method, std::string_view url,
                                             std::string_view body, std::string_view type,
                                             Completion done, BodySink sink, std::uint32_t timeout_ms) {
    return impl_->submit(method, url, body, type, std::move(done), std::move(sink), timeout_ms);
}

bool AsyncHttpClient::cancel(Id id) {
    auto it = impl_->requests.find(id);
    if (it == impl_->requests.end() || it->second->cancelled) return false;
    auto& job = *it->second;
    if (job.in_sink) job.cancelled = true;
    else impl_->finish(job, Error::cancelled);
    return true;
}

std::size_t AsyncHttpClient::active() const noexcept { return impl_->requests.size(); }

} // namespace chttp
