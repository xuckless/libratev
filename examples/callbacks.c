// Echo server with callbacks, as libuv or Node: each op is pushed with the function to call when
// it completes. The loop reaps, takes the op's bytes into its connection's buffer, and calls.
#include "echo.h"

typedef void (*callback)(int slot, int32_t result);

struct conn {
    int32_t fd;
    int live;
    int32_t len, sent;
    uint8_t buf[BUF];
};

// One op in flight per slot (slot 0 is the listener); its user is the slot + 1.
static struct conn conns[MAX_CONNS + 1];
static callback pending[MAX_CONNS + 1];
static int64_t d;
static int closed;

static void submit(int slot, uint32_t opcode, const uint8_t *data, size_t len, callback done) {
    struct ratev_op op = {.user = (uint64_t)slot + 1, .fd = conns[slot].fd, .opcode = opcode, .len = len};
    must(ratev_driver_push(d, &op, data, data ? len : 0), "push");
    pending[slot] = done;
}

static void on_received(int slot, int32_t result);

static void on_closed(int slot, int32_t result) {
    (void)result;
    conns[slot].live = 0;
    closed++;
}

static void on_sent(int slot, int32_t result) {
    struct conn *c = &conns[slot];
    if (result < 0) {
        submit(slot, RATEV_CLOSE, NULL, 0, on_closed);
        return;
    }
    c->sent += result;
    if (c->sent < c->len) submit(slot, RATEV_SEND, c->buf + c->sent, (size_t)(c->len - c->sent), on_sent);
    else submit(slot, RATEV_RECV, NULL, BUF, on_received);
}

static void on_received(int slot, int32_t result) {
    struct conn *c = &conns[slot];
    if (result <= 0) {
        submit(slot, RATEV_CLOSE, NULL, 0, on_closed);
        return;
    }
    c->len = result;
    c->sent = 0;
    submit(slot, RATEV_SEND, c->buf, (size_t)result, on_sent);
}

static void on_readable(int slot, int32_t result);

static void on_accepted(int slot, int32_t result) {
    if (result == -RATEV_EAGAIN) {
        submit(slot, RATEV_READABLE, NULL, 0, on_readable);
        return;
    }
    if (result >= 0) {
        int n = 1;
        while (n <= MAX_CONNS && conns[n].live) n++;
        if (n > MAX_CONNS) {
            ratev_close(result);
        } else {
            conns[n].fd = result;
            conns[n].live = 1;
            submit(n, RATEV_RECV, NULL, BUF, on_received);
        }
    }
    submit(slot, RATEV_ACCEPT, NULL, 0, on_accepted);
}

static void on_readable(int slot, int32_t result) {
    (void)result;
    submit(slot, RATEV_ACCEPT, NULL, 0, on_accepted);
}

int main(int argc, char **argv) {
    int limit;
    conns[0].fd = listen_args(argc, argv, &limit);
    conns[0].live = 1;
    d = must(ratev_driver_open(ENTRIES), "open");
    submit(0, RATEV_READABLE, NULL, 0, on_readable);
    while (!limit || closed < limit) {
        wait_one(d);
        struct ratev_done done[MAX_CONNS + 1];
        int n = (int)must(ratev_driver_reap(d, done, MAX_CONNS + 1), "reap");
        for (int i = 0; i < n; i++) {
            int slot = (int)done[i].user - 1;
            ratev_driver_take(d, done[i].user, conns[slot].buf, BUF);
            pending[slot](slot, done[i].result);
        }
    }
    return ratev_driver_close(d) == 0 ? 0 : 1;
}
