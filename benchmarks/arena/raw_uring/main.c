#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <liburing.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char kPlain[] =
    "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!";
static const char kJson[] =
    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n{\"message\":\"Hello, World!\"}";
static const char k404[] =
    "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";

#define MAX_CONNS 1024
#define RBUF_SIZE 8192
#define WBUF_SIZE 8192

typedef struct {
    int fd;
    int active;
    char rbuf[RBUF_SIZE];
    char wbuf[WBUF_SIZE];
} conn_t;

static volatile sig_atomic_t g_stop = 0;
static int g_port = 8080;

static void on_sig(int) { g_stop = 1; }

static int make_listener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) { close(fd); return -1; }
    if (listen(fd, 4096) != 0) { close(fd); return -1; }
    return fd;
}

static void prep_accept(struct io_uring* ring, int lfd) {
    struct io_uring_sqe* sqe = io_uring_get_sqe(ring);
    if (!sqe) return;
    io_uring_prep_accept(sqe, lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    io_uring_sqe_set_data64(sqe, 1ULL);
}

static void prep_recv(struct io_uring* ring, conn_t* conns, int idx) {
    struct io_uring_sqe* sqe = io_uring_get_sqe(ring);
    if (!sqe) return;
    io_uring_prep_recv(sqe, conns[idx].fd, conns[idx].rbuf, RBUF_SIZE - 1, 0);
    io_uring_sqe_set_data64(sqe, ((uint64_t)(idx + 1) << 2) | 0ULL);
}

static void prep_send(struct io_uring* ring, conn_t* conns, int idx, size_t len) {
    struct io_uring_sqe* sqe = io_uring_get_sqe(ring);
    if (!sqe) return;
    io_uring_prep_send(sqe, conns[idx].fd, conns[idx].wbuf, len, MSG_NOSIGNAL);
    io_uring_sqe_set_data64(sqe, ((uint64_t)(idx + 1) << 2) | 2ULL);
}

static void* worker_main(void* arg) {
    (void)arg;
    int lfd = make_listener(g_port);
    if (lfd < 0) return NULL;

    struct io_uring ring;
    unsigned flags = 0;
#if defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
    flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
  #if defined(IORING_SETUP_COOP_TASKRUN)
    flags |= IORING_SETUP_COOP_TASKRUN;
  #endif
#endif
    if (io_uring_queue_init(1024, &ring, flags) != 0 &&
        io_uring_queue_init(1024, &ring, 0) != 0) {
        close(lfd);
        return NULL;
    }

    conn_t* conns = (conn_t*)calloc(MAX_CONNS, sizeof(conn_t));
    for (int i = 0; i < MAX_CONNS; ++i) conns[i].fd = -1;

    prep_accept(&ring, lfd);
    io_uring_submit(&ring);

    while (!g_stop) {
        struct io_uring_cqe* cqe = NULL;
        struct __kernel_timespec ts = {0, 50 * 1000 * 1000};
        if (io_uring_wait_cqe_timeout(&ring, &cqe, &ts) != 0) {
            io_uring_submit(&ring);
            continue;
        }
        unsigned head, count = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            uint64_t ud = io_uring_cqe_get_data64(cqe);
            int res = cqe->res;
            ++count;
            if (ud == 1ULL) {
                if (res >= 0) {
                    int slot = -1;
                    for (int i = 0; i < MAX_CONNS; ++i) {
                        if (!conns[i].active) { slot = i; break; }
                    }
                    if (slot >= 0) {
                        conns[slot].fd = res;
                        conns[slot].active = 1;
                        prep_recv(&ring, conns, slot);
                    } else {
                        close(res);
                    }
                }
                prep_accept(&ring, lfd);
            } else {
                int idx = (int)(ud >> 2) - 1;
                uint64_t kind = ud & 3ULL;
                if (idx < 0 || idx >= MAX_CONNS || !conns[idx].active) continue;
                if (kind == 0ULL) {
                    if (res <= 0) {
                        close(conns[idx].fd);
                        conns[idx].fd = -1;
                        conns[idx].active = 0;
                        continue;
                    }
                    conns[idx].rbuf[res] = '\0';
                    size_t off = 0, wpos = 0;
                    while (off < (size_t)res) {
                        const char* end = strstr(conns[idx].rbuf + off, "\r\n\r\n");
                        if (!end) break;
                        const char* req = conns[idx].rbuf + off;
                        const char* resp = k404;
                        size_t rlen = sizeof(k404) - 1;
                        if (strncmp(req, "GET /plaintext ", 15) == 0) {
                            resp = kPlain;
                            rlen = sizeof(kPlain) - 1;
                        } else if (strncmp(req, "GET /json ", 10) == 0) {
                            resp = kJson;
                            rlen = sizeof(kJson) - 1;
                        }
                        if (wpos + rlen <= WBUF_SIZE) {
                            memcpy(conns[idx].wbuf + wpos, resp, rlen);
                            wpos += rlen;
                        }
                        off = (size_t)(end - conns[idx].rbuf) + 4;
                    }
                    if (wpos > 0) {
                        prep_send(&ring, conns, idx, wpos);
                    } else {
                        prep_recv(&ring, conns, idx);
                    }
                } else {
                    if (res <= 0) {
                        close(conns[idx].fd);
                        conns[idx].fd = -1;
                        conns[idx].active = 0;
                        continue;
                    }
                    prep_recv(&ring, conns, idx);
                }
            }
        }
        io_uring_cq_advance(&ring, count);
        io_uring_submit(&ring);
    }

    for (int i = 0; i < MAX_CONNS; ++i) {
        if (conns[i].active && conns[i].fd >= 0) close(conns[i].fd);
    }
    free(conns);
    io_uring_queue_exit(&ring);
    close(lfd);
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    int threads = 4;
    const char* p = getenv("PORT");
    const char* t = getenv("THREADS");
    if (p) g_port = atoi(p);
    if (t && atoi(t) > 0) threads = atoi(t);

    pthread_t* th = (pthread_t*)calloc((size_t)threads, sizeof(pthread_t));
    for (int i = 1; i < threads; ++i) pthread_create(&th[i], NULL, worker_main, NULL);
    worker_main(NULL);
    for (int i = 1; i < threads; ++i) pthread_join(th[i], NULL);
    free(th);
    return 0;
}
