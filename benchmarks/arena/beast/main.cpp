#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

struct Session : std::enable_shared_from_this<Session> {
    tcp::socket socket;
    beast::flat_buffer buffer{8192};
    http::request<http::string_body> req;
    http::response<http::string_body> res;

    explicit Session(tcp::socket s) : socket(std::move(s)) {}

    void start() { do_read(); }

    void do_read() {
        req = {};
        auto self = shared_from_this();
        http::async_read(socket, buffer, req, [self](beast::error_code ec, std::size_t) {
            if (ec) return;
            self->res = {};
            self->res.version(self->req.version());
            self->res.keep_alive(self->req.keep_alive());
            if (self->req.target() == "/plaintext") {
                self->res.result(http::status::ok);
                self->res.set(http::field::content_type, "text/plain; charset=utf-8");
                self->res.body() = "Hello, World!";
            } else if (self->req.target() == "/json") {
                self->res.result(http::status::ok);
                self->res.set(http::field::content_type, "application/json");
                self->res.body() = R"({"message":"Hello, World!"})";
            } else {
                self->res.result(http::status::not_found);
            }
            self->res.prepare_payload();
            http::async_write(self->socket, self->res, [self](beast::error_code wec, std::size_t) {
                if (wec || !self->res.keep_alive()) return;
                self->do_read();
            });
        });
    }
};

struct Listener {
    net::io_context& ioc;
    tcp::acceptor acceptor;

    Listener(net::io_context& io, tcp::endpoint ep) : ioc(io), acceptor(io) {
        acceptor.open(ep.protocol());
        acceptor.set_option(net::socket_base::reuse_address(true));
        acceptor.bind(ep);
        acceptor.listen(4096);
        do_accept();
    }

    void do_accept() {
        acceptor.async_accept([this](beast::error_code ec, tcp::socket s) {
            if (!ec) {
                s.set_option(tcp::no_delay(true));
                std::make_shared<Session>(std::move(s))->start();
            }
            do_accept();
        });
    }
};

int main() {
    std::uint16_t port = 8080;
    std::size_t threads = std::thread::hardware_concurrency();
    if (threads == 0) threads = 1;
    if (const char* p = std::getenv("PORT")) port = static_cast<std::uint16_t>(std::atoi(p));
    if (const char* t = std::getenv("THREADS")) {
        int tv = std::atoi(t);
        if (tv > 0) threads = static_cast<std::size_t>(tv);
    }

    net::io_context ioc{static_cast<int>(threads)};
    Listener listener(ioc, {net::ip::make_address("127.0.0.1"), port});

    std::vector<std::thread> pool;
    pool.reserve(threads > 1 ? threads - 1 : 0);
    for (std::size_t i = 1; i < threads; ++i) {
        pool.emplace_back([&ioc] { ioc.run(); });
    }
    ioc.run();
    for (auto& th : pool) th.join();
    return 0;
}
