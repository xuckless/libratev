// What the four echo examples share: the listener, the "port N" line examples/smoke.c reads,
// and a check that ends the program on an error the driver gives. Each example serves
// connections on 127.0.0.1 and echoes what they send, in its own async discipline:
//
//   examples/NAME [PORT [CONNS]]    PORT 0 (the default) picks a free one; CONNS > 0 exits
//                                   once that many connections have closed
#ifndef ECHO_H
#define ECHO_H

#include "ratev.h"

#include <stdio.h>
#include <stdlib.h>

#define MAX_CONNS 64
#define BUF 4096
// Ops pushed per wait stay below this: every one answers a completion of the batch reaped, at
// most MAX_CONNS + 1 of them, so push never meets a full queue (-EBUSY).
#define ENTRIES 256

static inline int64_t must(int64_t r, const char *what) {
    if (r >= 0) return r;
    fprintf(stderr, "%s: error %lld\n", what, (long long)-r);
    exit(1);
}

// Listens as argv says, prints the port, and sets *conns (0: serve forever).
static inline int32_t listen_args(int argc, char **argv, int *conns) {
    int32_t fd = (int32_t)must(ratev_tcp_listen(0x7f000001, (uint16_t)(argc > 1 ? atoi(argv[1]) : 0), 128), "listen");
    *conns = argc > 2 ? atoi(argv[2]) : 0;
    printf("port %d\n", (int)must(ratev_local_port(fd), "local_port"));
    fflush(stdout);
    return fd;
}

// Submits what was pushed, waits for a completion and reaps: how many. -EINTR is harmless.
static inline int next_done(int64_t d, struct ratev_done *done, size_t cap) {
    int n = ratev_driver_poll(d, done, cap, 1, 0, -1);
    return n == -RATEV_EINTR ? 0 : (int)must(n, "poll");
}

#endif
