#include "chttp/http/http3_client.hpp"
#include "chttp/http/async_client.hpp"
#include <cstdio>
#include <openssl/err.h>

using namespace chttp;

int main() {
    constexpr auto url = "https://chttp.test:9443/data";
    Http3Client h3(5000, 1024 * 1024);
    std::size_t total = 0;
    auto response = h3.get(url, [&](std::string_view bytes) {
        total += bytes.size();
        return bytes.find_first_not_of('x') == bytes.npos;
    });
    if (!response.ok || response.status_code != 200 || total != 524288 || !response.body.empty()) {
        std::fprintf(stderr, "HTTP/3 transfer failed: status %d, received %zu\n", response.status_code, total);
        ERR_print_errors_fp(stderr);
        return 1;
    }
    auto small = h3.get("https://chttp.test:9443/ready");
    if (!small.ok || small.body != "ready") return 2;
    if (Http3Client(5000, 4).get(url).ok) return 3;
    if (h3.get(url, [](auto) { return false; }).ok) return 4;
    if (h3.get("https://127.0.0.1:9443/ready").ok) return 5;

    EventLoop loop(16);
    AsyncHttpClient client(loop);
    total = 0;
    bool success = false;
    if (!client.get(url, [&](AsyncHttpClient::Error err, ClientResponse reply) {
            success = err == AsyncHttpClient::Error::none && reply.ok && reply.status_code == 200;
        }, [&](std::string_view bytes) {
            total += bytes.size();
            return bytes.find_first_not_of('x') == bytes.npos;
        }, 5000)) return 6;
    while (client.active()) if (loop.poll_once(10) < 0) return 7;
    if (!success || total != 524288) return 8;
    std::puts("HTTP/3 and async HTTPS transfers verified");
}
