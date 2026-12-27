#include "hv/HttpServer.h"
#include <stdlib.h>
#include <string.h>

static int on_plaintext(HttpRequest* req, HttpResponse* resp) {
    (void)req;
    resp->content_type = TEXT_PLAIN;
    return resp->String("Hello, World!");
}

static int on_json(HttpRequest* req, HttpResponse* resp) {
    (void)req;
    resp->content_type = APPLICATION_JSON;
    return resp->String("{\"message\":\"Hello, World!\"}");
}

int main(void) {
    int port = 8080;
    int threads = 4;
    const char* p = getenv("PORT");
    const char* t = getenv("THREADS");
    if (p) port = atoi(p);
    if (t && atoi(t) > 0) threads = atoi(t);

    HttpService router;
    router.GET("/plaintext", on_plaintext);
    router.GET("/json", on_json);

    http_server_t server;
    memset(&server, 0, sizeof(server));
    strncpy(server.host, "127.0.0.1", sizeof(server.host) - 1);
    server.port = port;
    server.service = &router;
    server.worker_processes = 0;
    server.worker_threads = threads;
    return http_server_run(&server, 1);
}
