#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

static const char kPlain[] =
    "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!";
static const char kJson[] =
    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n{\"message\":\"Hello, World!\"}";
static const char k404[] =
    "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";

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

static void* worker_main(void* arg) {
    (void)arg;
    int lfd = make_listener(g_port);
    if (lfd < 0) return NULL;
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) { close(lfd); return NULL; }

    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = lfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &ev);

    struct epoll_event evs[256];
    char rbuf[65536];
    char wbuf[65536];

    while (!g_stop) {
        int n = epoll_wait(ep, evs, 256, 50);
        for (int i = 0; i < n; ++i) {
            int fd = evs[i].data.fd;
            if (fd == lfd) {
                for (;;) {
                    int c = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (c < 0) break;
                    struct epoll_event cev;
                    cev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
                    cev.data.fd = c;
                    epoll_ctl(ep, EPOLL_CTL_ADD, c, &cev);
                }
                continue;
            }
            if (evs[i].events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                close(fd);
                continue;
            }
            for (;;) {
                ssize_t nr = recv(fd, rbuf, sizeof(rbuf) - 1, 0);
                if (nr <= 0) {
                    if (nr == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) close(fd);
                    break;
                }
                rbuf[nr] = '\0';
                size_t off = 0, wpos = 0;
                while (off < (size_t)nr) {
                    const char* end = strstr(rbuf + off, "\r\n\r\n");
                    if (!end) break;
                    const char* req = rbuf + off;
                    const char* resp = k404;
                    size_t rlen = sizeof(k404) - 1;
                    if (strncmp(req, "GET /plaintext ", 15) == 0) {
                        resp = kPlain;
                        rlen = sizeof(kPlain) - 1;
                    } else if (strncmp(req, "GET /json ", 10) == 0) {
                        resp = kJson;
                        rlen = sizeof(kJson) - 1;
                    }
                    if (wpos + rlen > sizeof(wbuf)) {
                        (void)send(fd, wbuf, wpos, MSG_NOSIGNAL);
                        wpos = 0;
                    }
                    memcpy(wbuf + wpos, resp, rlen);
                    wpos += rlen;
                    off = (size_t)(end - rbuf) + 4;
                }
                if (wpos > 0) (void)send(fd, wbuf, wpos, MSG_NOSIGNAL);
                if ((size_t)nr < sizeof(rbuf) - 1) break;
            }
        }
    }
    close(ep);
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
