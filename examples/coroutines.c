// Echo server on stackful coroutines (ucontext), as Go, Lua or Boost.Asio's spawn: each
// connection runs straight-line code on its own stack. `io` pushes one op and switches to the
// loop; the loop reaps and switches back into the coroutine that owns the completion.
#define _XOPEN_SOURCE 700 // ucontext
#include "echo.h"

#include <ucontext.h>

#ifdef __clang__
#pragma clang diagnostic ignored "-Wdeprecated-declarations" // macOS marks ucontext deprecated
#endif

#define STACK (256 * 1024)

struct co {
    ucontext_t ctx;
    int live;
    int32_t fd;
    int32_t result; // the last op's, for `io` to return
    uint8_t stack[STACK];
};

// cos[0] accepts; each one's user is its index + 1.
static struct co cos[MAX_CONNS + 1];
static ucontext_t loop;
static struct co *current, *fresh; // fresh: spawned, not yet run
static int64_t d;
static int closed;

static void run(struct co *c) {
    current = c;
    swapcontext(&loop, &c->ctx);
}

// One op of the current coroutine: suspends it until the op completes. A RECV's bytes go to `out`.
static int32_t io(uint32_t opcode, const uint8_t *data, size_t len, uint8_t *out) {
    struct co *c = current;
    uint64_t user = (uint64_t)(c - cos) + 1;
    struct ratev_op op = {.user = user, .fd = c->fd, .opcode = opcode, .len = len};
    must(ratev_driver_push(d, &op, data, data ? len : 0), "push");
    swapcontext(&c->ctx, &loop);
    ratev_driver_take(d, user, out, out ? len : 0);
    return c->result;
}

static void serve(void) {
    uint8_t buf[BUF];
    int32_t n;
    while ((n = io(RATEV_RECV, NULL, sizeof buf, buf)) > 0)
        for (int32_t sent = 0, r; sent < n; sent += r)
            if ((r = io(RATEV_SEND, buf + sent, (size_t)(n - sent), NULL)) < 0) goto out;
out:
    io(RATEV_CLOSE, NULL, 0, NULL);
    current->live = 0;
    closed++;
} // returns to `loop` through uc_link

static void accept_all(void) {
    for (;;) {
        int32_t fd = io(RATEV_ACCEPT, NULL, 0, NULL);
        if (fd == -RATEV_EAGAIN) io(RATEV_READABLE, NULL, 0, NULL);
        if (fd < 0) continue;
        struct co *c = cos + 1;
        while (c <= cos + MAX_CONNS && c->live) c++;
        if (c > cos + MAX_CONNS) {
            ratev_close(fd);
            continue;
        }
        getcontext(&c->ctx);
        c->ctx.uc_stack.ss_sp = c->stack;
        c->ctx.uc_stack.ss_size = sizeof c->stack;
        c->ctx.uc_link = &loop;
        makecontext(&c->ctx, serve, 0);
        c->fd = fd;
        c->live = 1;
        fresh = c; // the loop starts it once this coroutine is suspended
    }
}

int main(int argc, char **argv) {
    int limit;
    struct co *acceptor = &cos[0];
    acceptor->fd = listen_args(argc, argv, &limit);
    d = must(ratev_driver_open(ENTRIES), "open");
    getcontext(&acceptor->ctx);
    acceptor->ctx.uc_stack.ss_sp = acceptor->stack;
    acceptor->ctx.uc_stack.ss_size = sizeof acceptor->stack;
    makecontext(&acceptor->ctx, accept_all, 0);
    run(acceptor);
    while (!limit || closed < limit) {
        wait_one(d);
        struct ratev_done done[MAX_CONNS + 1];
        int n = (int)must(ratev_driver_reap(d, done, MAX_CONNS + 1), "reap");
        for (int i = 0; i < n; i++) {
            struct co *c = &cos[done[i].user - 1];
            c->result = done[i].result;
            run(c);
            if (fresh) {
                struct co *f = fresh;
                fresh = NULL;
                run(f);
            }
        }
    }
    return ratev_driver_close(d) == 0 ? 0 : 1;
}
