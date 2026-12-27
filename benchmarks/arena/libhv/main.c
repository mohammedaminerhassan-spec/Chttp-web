#include "hv/HttpServer.h"
#include <cstdlib>

int main() {
    int port = 8080;
    int threads = 4;
    if (const char* p = std::getenv("PORT")) port = std::atoi(p);
    if (const char* t = std::getenv("THREADS")) {
        const int tv = std::atoi(t);
        if (tv > 0) threads = tv;
    }

    hv::HttpService router;
    router.GET("/plaintext", [](HttpRequest*, HttpResponse* resp) {
        resp->content_type = TEXT_PLAIN;
        return resp->String("Hello, World!");
    });
    router.GET("/json", [](HttpRequest*, HttpResponse* resp) {
        resp->content_type = APPLICATION_JSON;
        return resp->String("{\"message\":\"Hello, World!\"}");
    });

    hv::HttpServer server;
    server.setHost("127.0.0.1");
    server.setPort(port);
    server.setThreadNum(threads);
    server.registerHttpService(&router);
    server.run();
    return 0;
}
