#include "json.hpp"
#include "App.h"

#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

int main() {
    std::uint16_t port = 8080;
    std::size_t threads = std::thread::hardware_concurrency();
    if (threads == 0) threads = 1;

    if (const char* p = std::getenv("PORT")) port = static_cast<std::uint16_t>(std::atoi(p));
    if (const char* t = std::getenv("THREADS")) {
        int tv = std::atoi(t);
        if (tv > 0) threads = static_cast<std::size_t>(tv);
    }

    auto run_worker = [port]() {
        uWS::App()
            .get("/plaintext", [](auto* res, auto*) {
                res->writeHeader("Content-Type", "text/plain; charset=utf-8")->end("Hello, World!");
            })
            .get("/json", [](auto* res, auto*) {
                res->writeHeader("Content-Type", "application/json")->end(encode_message());
            })
            .listen("127.0.0.1", static_cast<int>(port), [](auto*) {})
            .run();
    };

    std::vector<std::thread> workers;
    workers.reserve(threads > 1 ? threads - 1 : 0);
    for (std::size_t i = 1; i < threads; ++i) {
        workers.emplace_back(run_worker);
    }
    run_worker();
    for (auto& th : workers) {
        if (th.joinable()) th.join();
    }
    return 0;
}
