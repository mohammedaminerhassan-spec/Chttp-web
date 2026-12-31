#define H2O_USE_LIBUV 0
#include <h2o.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <json-c/json.h>

static h2o_globalconf_t config;
static int serve(h2o_handler_t *self, h2o_req_t *req) {
    int json = h2o_memis(req->path.base, req->path.len, H2O_STRLIT("/json"));
    if (!json && !h2o_memis(req->path.base, req->path.len, H2O_STRLIT("/plaintext"))) return -1;
    const char *type = json ? "application/json" : "text/plain";
    const char *payload = "Hello, World!";
    struct json_object *obj = NULL;
    if (json) {
        obj = json_object_new_object();
        json_object_object_add(obj, "message", json_object_new_string(payload));
        payload = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    }
    req->res.status = 200;
    req->res.reason = "OK";
    req->res.content_length = strlen(payload);
    h2o_add_header(&req->pool, &req->res.headers, H2O_TOKEN_CONTENT_TYPE, NULL, type, strlen(type));
    h2o_send_inline(req, payload, req->res.content_length);
    if (obj) json_object_put(obj);
    return 0;
}
static void accept_client(h2o_socket_t *listener, const char *err) {
    if (!err) {
        h2o_socket_t *c = h2o_evloop_socket_accept(listener);
        if (c) h2o_accept(listener->data, c);
    }
}
static void *worker(void *unused) {
    h2o_context_t ctx;
    h2o_context_init(&ctx, h2o_evloop_create(), &config);
    h2o_accept_ctx_t ac = {.ctx=&ctx, .hosts=config.hosts};
    struct sockaddr_in addr = {.sin_family=AF_INET, .sin_port=htons(atoi(getenv("PORT"))),
                               .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 4096)) abort();
    h2o_socket_t *listener = h2o_evloop_socket_create(ctx.loop, fd, H2O_SOCKET_FLAG_DONT_READ);
    listener->data = &ac;
    h2o_socket_read_start(listener, accept_client);
    while (h2o_evloop_run(ctx.loop, INT32_MAX) == 0) {}
    return NULL;
}
int main(void) {
    signal(SIGPIPE,SIG_IGN);
    h2o_config_init(&config);
    h2o_hostconf_t *host = h2o_config_register_host(&config, h2o_iovec_init(H2O_STRLIT("default")), 65535);
    h2o_pathconf_t *root = h2o_config_register_path(host, "/", 0);
    h2o_create_handler(root, sizeof(h2o_handler_t))->on_req = serve;
    pthread_t tid;
    if (pthread_create(&tid, NULL, worker, NULL)) return 1;
    worker(NULL);
}
