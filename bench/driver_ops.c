// The driver's own cost per op: push, wait, reap and take of BATCH ops at a time, on one thread,
// for ops the kernel does little for (docs/IO_URING.md, "The driver's own cost per op").
//
//   make && cc -O2 -I. -o driver_ops bench/driver_ops.c build/libratev.a -lpthread
//   perf stat -e cpu_core/cycles/u,cpu_core/instructions/u taskset -c 2 ./driver_ops MODE BATCH OPS [poll] [timed]
//
// MODE is a row of MODES. `poll` reaps by ratev_driver_poll, not wait then reap; `timed` asks for
// ratev_driver_info first, which starts the clock of blocked time. It prints ns per op; perf's user cycles over OPS are the driver's and
// this loop's, which is the same before and after a change to the driver. What feeds or empties
// the socket is one plain call per batch, and churn's sockets are made outside the driver.
#include "ratev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SIZE
#define SIZE 64 // or -DSIZE=16384, with a batch that the socket holds
#endif
#define MOST 256

enum bytes { NONE, COPIED, LENT, PIECES };
static const struct mode {
    const char *name;
    uint32_t opcode;
    enum bytes bytes;
    enum { IDLE, FEED, EMPTY, CHURN } around; // the plain call around a batch
} MODES[] = {
    {"nop", RATEV_NOP, NONE, IDLE},
    {"recv", RATEV_RECV, COPIED, FEED},
    {"recv_lent", RATEV_RECV, LENT, FEED},
    {"send", RATEV_SEND, COPIED, EMPTY},
    {"send_lent", RATEV_SEND, LENT, EMPTY},
    {"sendv", RATEV_SENDV, PIECES, EMPTY}, // the same bytes in two pieces, of two buffers
    {"writable", RATEV_POLL, NONE, IDLE}, // a POLL that holds at once
    {"churn", RATEV_CLOSE, NONE, CHURN}, // a connected TCP pair made, then closed by two CLOSEs
};

static void must(int ok, const char *what) {
    if (ok) return;
    fprintf(stderr, "driver_ops: %s failed\n", what);
    exit(1);
}

int main(int argc, char **argv) {
    const struct mode *m = NULL;
    int polls = 0, timed = 0;
    for (int i = 4; i < argc; i++) polls |= !strcmp(argv[i], "poll"), timed |= !strcmp(argv[i], "timed");
    for (size_t i = 0; argc >= 4 && i < sizeof MODES / sizeof *MODES; i++) m = strcmp(argv[1], MODES[i].name) ? m : &MODES[i];
    unsigned batch = m ? (unsigned)atoi(argv[2]) : 0;
    if (!batch || batch > MOST || batch % 2) {
        fprintf(stderr, "usage: driver_ops nop|recv|recv_lent|send|send_lent|sendv|writable|churn BATCH(even, up to %d) OPS [poll] [timed]\n", MOST);
        return 2;
    }
    uint64_t ops = strtoull(argv[3], NULL, 10);
    int pair[2], fds[MOST];
    must(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair");
    struct ratev_addr at = {.family = RATEV_AF_INET, .bytes = {127, 0, 0, 1}};
    int listener = ratev_listen(&at, sizeof at, MOST);
    must(listener >= 0 && ratev_local_addr(listener, &at, sizeof at) == 0, "listen");
    int64_t d = ratev_driver_open(2 * MOST);
    must(d >= 0, "open");
    struct ratev_info info;
    must(!timed || ratev_driver_info(d, &info, sizeof info) > 0, "info");
    uint64_t ids[MOST];
    static uint8_t in[SIZE], all[SIZE * MOST];
    uint8_t *ptr;
    for (unsigned i = 0; i < batch; i++) must(ratev_buf_alloc(d, SIZE, &ids[i], &ptr) == 0, "alloc");
    struct ratev_done done[MOST];
    uint64_t start = ratev_clock_ns();
    for (uint64_t left = ops; left >= batch; left -= batch) {
        if (m->around == FEED) must(write(pair[1], all, SIZE * batch) == (ssize_t)(SIZE * batch), "feed");
        for (unsigned i = 0; m->around == CHURN && i < batch; i += 2) {
            fds[i] = ratev_socket(RATEV_AF_INET);
            must(ratev_connect_datagram(fds[i], &at, sizeof at) == 0, "connect"); // connect(2), on any socket
            must((fds[i + 1] = accept(listener, NULL, NULL)) >= 0, "accept");
        }
        for (unsigned i = 0; i < batch; i++) {
            struct ratev_op op = {.user = i + 1, .opcode = m->opcode, .fd = m->around == CHURN ? fds[i] : pair[0], .len = m->opcode == RATEV_POLL ? RATEV_POLL_WRITE : SIZE};
            int r;
            if (m->bytes == PIECES) {
                struct ratev_piece halves[2] = {{ids[i], 0, SIZE / 2}, {ids[(i + 1) % batch], SIZE / 2, SIZE / 2}};
                r = ratev_driver_push(d, &op, (const uint8_t *)halves, sizeof halves);
            } else {
                r = m->bytes == LENT ? ratev_driver_push_buf(d, &op, ids[i], SIZE) : ratev_driver_push(d, &op, in, SIZE);
            }
            must(r == 0, "push");
        }
        for (unsigned got = 0; got < batch;) {
            if (!polls) ratev_driver_wait(d, batch - got);
            int n = polls ? ratev_driver_poll(d, done, MOST, batch - got, 0, -1) : ratev_driver_reap(d, done, MOST);
            for (int i = 0; i < n; i++) {
                uint64_t id;
                size_t size;
                must(done[i].result >= 0, "op");
                if (m->bytes == COPIED || m->bytes == PIECES) ratev_driver_take(d, done[i].user, in, SIZE);
                if (m->bytes == LENT) ratev_driver_take_buf(d, done[i].user, &id, &ptr, &size);
            }
            got += (unsigned)n;
        }
        if (m->around == EMPTY) must(read(pair[1], all, SIZE * batch) == (ssize_t)(SIZE * batch), "empty");
    }
    printf("%s batch %u: %.1f ns per op\n", m->name, batch, (double)(ratev_clock_ns() - start) / (double)ops);
    return ratev_driver_close(d) != 0;
}
