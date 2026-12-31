#include "chttp/http/async_client.hpp"

#include <cstdio>
#include <sys/resource.h>

// Run each mode in a fresh process so Linux ru_maxrss is comparable.
int main(int argc, char** argv) {
    if (argc != 3) return 1;
    const std::string_view mode = argv[1];
    constexpr std::size_t size = 32u << 20;
    std::size_t bytes = 0;
    std::size_t calls = 0;
    auto consume = [&](std::string_view part) {
        if (part.find_first_not_of('x') != part.npos) return false;
        bytes += part.size();
        ++calls;
        return true;
    };
    const auto start = chttp::steady_now_ns();
    chttp::ClientResponse response;
    if (mode == "async") {
        chttp::EventLoop loop(16);
        chttp::AsyncHttpClient client(loop);
        auto id = client.get(argv[2], [&](auto, chttp::ClientResponse result) {
            response = std::move(result);
        }, consume);
        if (!id) return 2;
        while (client.active()) if (loop.poll_once(10) < 0) return 3;
    } else {
        chttp::HttpClient client(30000);
        if (mode == "buffered") {
            response = client.get(argv[2]);
            if (!consume(response.body)) return 4;
        } else if (mode == "stream") {
            response = client.stream_get(argv[2], consume);
        } else return 5;
    }
    if (!response.ok || response.status_code != 200 || bytes != size) return 6;
    if (mode != "buffered" && (!response.body.empty() || calls < 2)) return 7;
    const auto elapsed = chttp::steady_now_ns() - start;
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) return 8;
    std::printf("| %s | %zu | %zu | %ld | %.2f |\n",
                argv[1], bytes, calls, usage.ru_maxrss, elapsed / 1e6);
}
