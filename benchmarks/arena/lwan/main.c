#include "lwan.h"

#include <stdio.h>
#include <stdlib.h>

static enum lwan_http_status plaintext(struct lwan_request* req __attribute__((unused)),
                                       struct lwan_response* resp,
                                       void* data __attribute__((unused))) {
    resp->mime_type = "text/plain; charset=utf-8";
    lwan_strbuf_set_static(resp->buffer, "Hello, World!", 13);
    return HTTP_OK;
}

static enum lwan_http_status json_endpoint(struct lwan_request* req __attribute__((unused)),
                                           struct lwan_response* resp,
                                           void* data __attribute__((unused))) {
    resp->mime_type = "application/json";
    lwan_strbuf_set_static(resp->buffer, "{\"message\":\"Hello, World!\"}", 27);
    return HTTP_OK;
}

int main(void) {
    const struct lwan_url_map default_map[] = {
        {.prefix = "/plaintext", .handler = plaintext},
        {.prefix = "/json", .handler = json_endpoint},
        {.prefix = NULL},
    };
    const char* port = getenv("PORT");
    if (!port || !*port) port = "8080";
    int threads = 1;
    const char* t = getenv("THREADS");
    if (t && atoi(t) > 0) threads = atoi(t);

    char listener[64];
    snprintf(listener, sizeof(listener), "127.0.0.1:%s", port);

    struct lwan_config cfg = *lwan_get_default_config();
    cfg.listener = listener;
    cfg.n_threads = (unsigned short)threads;
    cfg.quiet = true;

    struct lwan l;
    lwan_init_with_config(&l, &cfg);
    lwan_set_url_map(&l, default_map);
    lwan_main_loop(&l);
    lwan_shutdown(&l);
    return 0;
}
