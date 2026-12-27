#include "http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void on_request(http_s* h) {
    fio_str_info_s p = fiobj_obj2cstr(h->path);
    if (p.len == 10 && memcmp(p.data, "/plaintext", 10) == 0) {
        http_set_header2(h, (fio_str_info_s){.data = (char*)"content-type", .len = 12},
                         (fio_str_info_s){.data = (char*)"text/plain; charset=utf-8", .len = 25});
        http_send_body(h, "Hello, World!", 13);
        return;
    }
    if (p.len == 5 && memcmp(p.data, "/json", 5) == 0) {
        http_set_header2(h, (fio_str_info_s){.data = (char*)"content-type", .len = 12},
                         (fio_str_info_s){.data = (char*)"application/json", .len = 16});
        http_send_body(h, "{\"message\":\"Hello, World!\"}", 27);
        return;
    }
    http_send_error(h, 404);
}

int main(void) {
    const char* port = getenv("PORT");
    if (!port || !*port) port = "8080";
    int threads = 1;
    const char* t = getenv("THREADS");
    if (t && atoi(t) > 0) threads = atoi(t);

    if (http_listen(port, "127.0.0.1", .on_request = on_request, .log = 0) == -1) {
        fprintf(stderr, "facil.io failed to listen on port %s\n", port);
        return 1;
    }
    fio_start(.threads = (size_t)threads);
    return 0;
}
