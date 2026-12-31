#include <seastar/core/abort_source.hh>
#include <seastar/core/app-template.hh>
#include <seastar/core/reactor.hh>
#include <seastar/core/sleep.hh>
#include <seastar/http/handlers.hh>
#include <seastar/http/httpd.hh>
#include <seastar/http/routes.hh>
#include <seastar/util/defer.hh>

#include <cstdlib>
#include <string>

namespace httpd = seastar::httpd;

class plaintext_handler final : public httpd::handler_base {
public:
    seastar::future<std::unique_ptr<seastar::http::reply>> handle(
        const seastar::sstring&,
        std::unique_ptr<seastar::http::request>,
        std::unique_ptr<seastar::http::reply> rep) override {
        rep->write_body("plain", "Hello, World!");
        rep->set_content_type("text/plain; charset=utf-8");
        return seastar::make_ready_future<std::unique_ptr<seastar::http::reply>>(std::move(rep));
    }
};

class json_handler final : public httpd::handler_base {
public:
    seastar::future<std::unique_ptr<seastar::http::reply>> handle(
        const seastar::sstring&,
        std::unique_ptr<seastar::http::request>,
        std::unique_ptr<seastar::http::reply> rep) override {
        rep->write_body("json", "{\"message\":\"Hello, World!\"}");
        rep->set_content_type("application/json");
        return seastar::make_ready_future<std::unique_ptr<seastar::http::reply>>(std::move(rep));
    }
};

int main(int argc, char** argv) {
    uint16_t port = 8080;
    if (const char* p = std::getenv("PORT")) {
        int pv = std::atoi(p);
        if (pv > 0 && pv < 65536) port = static_cast<uint16_t>(pv);
    }

    seastar::app_template app;
    return app.run(argc, argv, [port]() -> seastar::future<> {
        auto server = seastar::make_shared<httpd::http_server_control>();
        co_await server->start();
        auto stop_server = seastar::defer([server]() noexcept {
            (void)server->stop();
        });
        co_await server->set_routes([](httpd::routes& r) {
            r.add(httpd::operation_type::GET, httpd::url("/plaintext"), new plaintext_handler());
            r.add(httpd::operation_type::GET, httpd::url("/json"), new json_handler());
        });
        co_await server->listen(seastar::socket_address(seastar::ipv4_addr("127.0.0.1", port)));
        seastar::abort_source as;
        co_await seastar::sleep_abortable(std::chrono::hours(24 * 365), as);
    });
}
