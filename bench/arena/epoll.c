// The floor on epoll: each socket registered once, edge-triggered, for reads and writes; recv, answer,
// send at once, and epoll_wait only for what would block. A recv shorter than its room drained the
// socket, so it isn't tried again (epoll(7)): two syscalls a request, and a share of epoll_wait.
#define _GNU_SOURCE
#include "app.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

struct conn {
    struct bytes b;
    int fd;
    uint8_t buf[2][CAP];
};

// Serves c until its socket would block, or, with the end of its stream already announced, until it
// reads that. 0, or -1 when it is over.
static int step(enum app app, struct conn *c, int hup) {
    struct bytes *b = &c->b;
    for (int drained = 0;;) {
        while (b->off < b->len) {
            ssize_t n = send(c->fd, b->src + b->off, b->len - b->off, MSG_NOSIGNAL);
            if (n < 0) return errno == EAGAIN ? 0 : -1;
            b->off += (size_t)n;
        }
        if (drained) return 0;
        size_t room = CAP - b->have;
        ssize_t n = recv(c->fd, b->in + b->have, room, 0);
        if (n <= 0) return n < 0 && errno == EAGAIN ? 0 : -1;
        b->have += (size_t)n;
        if (app_answer(app, b)) return -1;
        drained = (size_t)n < room && !hup;
    }
}

static void serve(int port, enum app app, const char *flags) {
    (void)flags;
    int listener = app_listen(port, 1), ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = {.events = EPOLLIN}, got[512];
    epoll_ctl(ep, EPOLL_CTL_ADD, listener, &ev);
    for (;;) {
        int n = epoll_wait(ep, got, 512, -1);
        for (int i = 0; i < n; i++) {
            struct conn *c = got[i].data.ptr;
            if (!c) {
                for (int fd; (fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0;) {
                    c = malloc(sizeof *c);
                    c->fd = fd;
                    c->b = (struct bytes){.in = c->buf[0], .out = c->buf[1]};
                    ev = (struct epoll_event){.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, .data.ptr = c};
                    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
                }
                continue;
            }
            if (step(app, c, got[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR))) close(c->fd), free(c);
        }
    }
}

int main(int argc, char **argv) {
    app_main(argc, argv, serve);
}
