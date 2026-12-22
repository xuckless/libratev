// Echo server as a readiness loop, as a poll(2), epoll or mio loop: the driver only says when a
// socket is ready (POLL), and the program makes its own non-blocking accept, recv and send. A library
// that does its own I/O (OpenSSL, libpq, libcurl) runs on the driver in the same way.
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
    ssize_t len, sent; // SENDING: the bytes received, and how many have gone back
    uint8_t buf[BUF];
};

// conns[0] is the listener; each one's user is its index + 1.
static struct conn conns[MAX_CONNS + 1];
static int64_t d;
static int closed;

// What each phase waits for.
static const uint32_t EVENTS[] = {[WAITING] = RATEV_POLL_READ, [SENDING] = RATEV_POLL_WRITE};

static void wait_as(struct conn *c, enum phase next) {
    struct ratev_op op = {.user = (uint64_t)(c - conns) + 1, .fd = c->fd, .opcode = RATEV_POLL, .len = EVENTS[next]};
    must(ratev_driver_push(d, &op, NULL, 0), "push");
    c->phase = next;
}

static void finish(struct conn *c) {
    ratev_close(c->fd);
    c->phase = FREE;
    closed++;
}

// Sends what c's socket takes of its bytes; then waits for room for the rest, or to read.
static void send_rest(struct conn *c) {
    ssize_t s = c->sent < c->len ? send(c->fd, c->buf + c->sent, (size_t)(c->len - c->sent), MSG_DONTWAIT) : 0;
    if (s < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        finish(c);
        return;
    }
    c->sent += s > 0 ? s : 0;
    wait_as(c, c->sent < c->len ? SENDING : WAITING);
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
    } else if (result < 0) {
        finish(c);
    } else if (c->phase == SENDING) {
        send_rest(c);
    } else {
        ssize_t n = recv(c->fd, c->buf, sizeof c->buf, MSG_DONTWAIT);
        if (n > 0) {
            c->len = n;
            c->sent = 0;
            send_rest(c);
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
