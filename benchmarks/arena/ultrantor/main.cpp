#include <drogon/drogon.h>
#include <cstdlib>

using namespace drogon;

int main() {
    std::uint16_t port = 8080;
    std::size_t threads = 4;
    if (const char* p = std::getenv("PORT")) port = static_cast<std::uint16_t>(std::atoi(p));
    if (const char* t = std::getenv("THREADS")) {
        int tv = std::atoi(t);
        if (tv > 0) threads = static_cast<std::size_t>(tv);
    }

    app().registerHandler(
        "/plaintext",
        [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
            auto resp = HttpResponse::newHttpResponse();
            resp->setContentTypeCode(CT_TEXT_PLAIN);
            resp->setBody("Hello, World!");
            cb(resp);
        },
        {Get});

    app().registerHandler(
        "/json",
        [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
            auto resp = HttpResponse::newHttpResponse();
            resp->setContentTypeCode(CT_APPLICATION_JSON);
            resp->setBody(R"({"message":"Hello, World!"})");
            cb(resp);
        },
        {Get});

    app().enableReusePort(true);
    app().addListener("127.0.0.1", port).setThreadNum(threads).run();
    return 0;
}
