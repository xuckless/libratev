// Echo server as a readiness loop, as a poll(2), epoll or mio loop: the driver only says when a
// socket has something to read (READABLE), and the program makes its own non-blocking accept,
// recv and send. The driver has no WRITABLE, so bytes a send can't take at once go to it as a
// SEND, and the connection reads again once they are out.
#define _DEFAULT_SOURCE // MSG_DONTWAIT
#include "echo.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>

enum phase { FREE, WAITING, SENDING };

struct conn {
    enum phase phase;
    int32_t fd;
    int32_t len, sent; // SENDING: the bytes received, and how many have gone back
    uint8_t buf[BUF];
};

// conns[0] is the listener; each one's user is its index + 1.
static struct conn conns[MAX_CONNS + 1];
static int64_t d;
static int closed;

static void push(struct conn *c, enum phase next, uint32_t opcode, const uint8_t *data, size_t len) {
    struct ratev_op op = {.user = (uint64_t)(c - conns) + 1, .fd = c->fd, .opcode = opcode};
    must(ratev_driver_push(d, &op, data, len), "push");
    c->phase = next;
}

static void finish(struct conn *c) {
    ratev_close(c->fd);
    c->phase = FREE;
    closed++;
}

// Sends what is left of c's bytes now, the rest through the driver; then waits to read.
static void send_rest(struct conn *c) {
    ssize_t s = c->sent < c->len ? send(c->fd, c->buf + c->sent, (size_t)(c->len - c->sent), MSG_DONTWAIT) : 0;
    if (s < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        finish(c);
        return;
    }
    c->sent += s > 0 ? (int32_t)s : 0;
    if (c->sent < c->len) push(c, SENDING, RATEV_SEND, c->buf + c->sent, (size_t)(c->len - c->sent));
    else push(c, WAITING, RATEV_READABLE, NULL, 0);
}

// The listener's READABLE accepts everyone waiting; a connection's reads once, or goes on sending.
static void step(struct conn *c, int32_t result) {
    if (c == conns) {
        int32_t fd;
        while ((fd = accept(c->fd, NULL, NULL)) >= 0) {
            struct conn *n = conns + 1;
            while (n <= conns + MAX_CONNS && n->phase != FREE) n++;
            if (n > conns + MAX_CONNS) {
                ratev_close(fd);
                continue;
            }
            n->fd = fd;
            push(n, WAITING, RATEV_READABLE, NULL, 0);
        }
        push(c, WAITING, RATEV_READABLE, NULL, 0);
    } else if (result < 0) {
        finish(c);
    } else if (c->phase == SENDING) {
        c->sent += result;
        send_rest(c);
    } else {
        ssize_t n = recv(c->fd, c->buf, sizeof c->buf, MSG_DONTWAIT);
        if (n > 0) {
            c->len = (int32_t)n;
            c->sent = 0;
            send_rest(c);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            push(c, WAITING, RATEV_READABLE, NULL, 0);
        } else {
            finish(c);
        }
    }
}

int main(int argc, char **argv) {
    int limit;
    signal(SIGPIPE, SIG_IGN); // a peer gone mid-send is an error, not a signal
    conns[0].fd = listen_args(argc, argv, &limit);
    fcntl(conns[0].fd, F_SETFL, fcntl(conns[0].fd, F_GETFL) | O_NONBLOCK);
    d = must(ratev_driver_open(ENTRIES), "open");
    push(&conns[0], WAITING, RATEV_READABLE, NULL, 0);
    while (!limit || closed < limit) {
        wait_one(d);
        struct ratev_done done[MAX_CONNS + 1];
        int n = (int)must(ratev_driver_reap(d, done, MAX_CONNS + 1), "reap");
        for (int i = 0; i < n; i++) {
            ratev_driver_take(d, done[i].user, NULL, 0); // frees a SEND's copy
            step(&conns[done[i].user - 1], done[i].result);
        }
    }
    return ratev_driver_close(d) == 0 ? 0 : 1;
}
