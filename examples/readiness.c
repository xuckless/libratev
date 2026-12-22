// Echo server as a readiness loop, as a poll(2), epoll or mio loop: the driver only says when a
// socket is ready (POLL), and the program makes its own non-blocking accept, recv and send. A library
// that does its own I/O (OpenSSL, libpq, libcurl) runs on the driver in the same way.
#define _DEFAULT_SOURCE // MSG_DONTWAIT
#include "echo.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>

enum phase { FREE, WAITING, SENDING, PAUSED };

struct conn {
    enum phase phase;
    int32_t fd;
    ssize_t len, sent; // SENDING, PAUSED: the bytes received, and how many have gone back
    uint8_t buf[BUF];
};

// conns[0] is the listener; each one's user is its index + 1.
static struct conn conns[MAX_CONNS + 1];
static int64_t d;
static int closed;

// What each phase waits by: the op, and its data.
static const int64_t PAUSE[2] = {0, 1000000}; // seconds, nanoseconds
static const struct {
    struct ratev_op op;
    const void *data;
    size_t len;
} WAITS[] = {
    [WAITING] = {{.opcode = RATEV_POLL, .len = RATEV_POLL_READ}, NULL, 0},
    [SENDING] = {{.opcode = RATEV_POLL, .len = RATEV_POLL_WRITE}, NULL, 0},
    [PAUSED] = {{.opcode = RATEV_TIMEOUT}, PAUSE, sizeof PAUSE},
};

static void wait_as(struct conn *c, enum phase next) {
    struct ratev_op op = WAITS[next].op;
    op.user = (uint64_t)(c - conns) + 1;
    op.fd = c->fd;
    must(ratev_driver_push(d, &op, WAITS[next].data, WAITS[next].len), "push");
    c->phase = next;
}

static void finish(struct conn *c) {
    ratev_close(c->fd);
    c->phase = FREE;
    closed++;
}

// Sends what c's socket takes of its bytes; then waits as `full` for room for the rest, or to read.
static void send_rest(struct conn *c, enum phase full) {
    ssize_t s = c->sent < c->len ? send(c->fd, c->buf + c->sent, (size_t)(c->len - c->sent), MSG_DONTWAIT) : 0;
    if (s < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        finish(c);
        return;
    }
    c->sent += s > 0 ? s : 0;
    wait_as(c, c->sent < c->len ? full : WAITING);
}

// The listener accepts everyone waiting; a connection reads once, or goes on sending.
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
            wait_as(n, WAITING);
        }
        wait_as(c, WAITING);
    } else if (c->phase == PAUSED) {
        must(ratev_driver_take(d, (uint64_t)(c - conns) + 1, NULL, 0), "take"); // the TIMEOUT's data
        send_rest(c, SENDING);
    } else if (result < 0) {
        finish(c);
    } else if (c->phase == SENDING) {
        // Some kernels end the POLL without room once the peer ended its sending, and the next one too, at
        // once: a pause first, or this would spin (CONTRACT.md §8, POLL).
        send_rest(c, result & RATEV_POLL_WRITE ? SENDING : PAUSED);
    } else {
        ssize_t n = recv(c->fd, c->buf, sizeof c->buf, MSG_DONTWAIT);
        if (n > 0) {
            c->len = n;
            c->sent = 0;
            send_rest(c, SENDING);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            wait_as(c, WAITING);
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
    wait_as(&conns[0], WAITING);
    while (!limit || closed < limit) {
        struct ratev_done done[MAX_CONNS + 1];
        int n = next_done(d, done, MAX_CONNS + 1);
        for (int i = 0; i < n; i++) step(&conns[done[i].user - 1], done[i].result);
    }
    return ratev_driver_close(d) == 0 ? 0 : 1;
}
