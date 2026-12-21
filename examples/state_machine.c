// Echo server, stackless: the listener and each connection are one phase value, moved by one
// transition function on their op's completion. No stacks and no callbacks: the loop reaps and
// hands each completion to `step`, which pushes the next op. A Rust future or a C# async
// method compiles to this shape.
#include "echo.h"

enum phase { FREE, LISTENING, ACCEPTING, RECEIVING, SENDING, CLOSING };

struct conn {
    enum phase phase;
    int32_t fd;
    int32_t len, sent; // SENDING: the bytes received, and how many have gone back
    uint8_t buf[BUF];
};

// conns[0] is the listener; each one's user is its index + 1, so at most one op is in flight per
// user, as an op with data needs.
static struct conn conns[MAX_CONNS + 1];
static int64_t d;
static int closed;

static void push(struct conn *c, enum phase next, uint32_t opcode, const uint8_t *data, size_t len) {
    struct ratev_op op = {.user = (uint64_t)(c - conns) + 1, .fd = c->fd, .opcode = opcode, .len = len};
    must(ratev_driver_push(d, &op, data, data ? len : 0), "push");
    c->phase = next;
}

static void step(struct conn *c, int32_t result) {
    switch (c->phase) {
    case LISTENING:
        push(c, ACCEPTING, RATEV_ACCEPT, NULL, 0);
        break;
    case ACCEPTING: // ACCEPT never waits: -EAGAIN when nobody is in the backlog
        if (result == -RATEV_EAGAIN) {
            push(c, LISTENING, RATEV_READABLE, NULL, 0);
            break;
        }
        if (result >= 0) {
            struct conn *n = conns + 1;
            while (n <= conns + MAX_CONNS && n->phase != FREE) n++;
            if (n > conns + MAX_CONNS) {
                ratev_close(result);
            } else {
                n->fd = result;
                push(n, RECEIVING, RATEV_RECV, NULL, sizeof n->buf);
            }
        }
        push(c, ACCEPTING, RATEV_ACCEPT, NULL, 0);
        break;
    case RECEIVING:
        if (result <= 0) {
            push(c, CLOSING, RATEV_CLOSE, NULL, 0);
            break;
        }
        c->len = result;
        c->sent = 0;
        push(c, SENDING, RATEV_SEND, c->buf, (size_t)c->len);
        break;
    case SENDING: // a send may take part of the bytes: the rest goes next
        if (result < 0) {
            push(c, CLOSING, RATEV_CLOSE, NULL, 0);
            break;
        }
        c->sent += result;
        if (c->sent < c->len) push(c, SENDING, RATEV_SEND, c->buf + c->sent, (size_t)(c->len - c->sent));
        else push(c, RECEIVING, RATEV_RECV, NULL, sizeof c->buf);
        break;
    case CLOSING:
        c->phase = FREE;
        closed++;
        break;
    case FREE:
        break;
    }
}

int main(int argc, char **argv) {
    int limit;
    conns[0].fd = listen_args(argc, argv, &limit);
    d = must(ratev_driver_open(ENTRIES), "open");
    push(&conns[0], LISTENING, RATEV_READABLE, NULL, 0);
    while (!limit || closed < limit) {
        wait_one(d);
        struct ratev_done done[MAX_CONNS + 1];
        int n = (int)must(ratev_driver_reap(d, done, MAX_CONNS + 1), "reap");
        for (int i = 0; i < n; i++) {
            struct conn *c = &conns[done[i].user - 1];
            // Every completion with data is taken: a RECV's bytes land in the buffer, a SEND's copy
            // is freed. Ops without data give a harmless -ENOENT.
            ratev_driver_take(d, done[i].user, c->buf, sizeof c->buf);
            step(c, done[i].result);
        }
    }
    return ratev_driver_close(d) == 0 ? 0 : 1;
}
