// What a datagram costs its sender, through the driver: SENDMSG's copy in and the kernel's, against
// SENDMSG_ZC from a lent buffer (docs/CONTRACT.md §8). To a dummy device, which drops what it gets: over
// loopback the kernel copies either way. BATCH sends at a time, on one thread; it prints CPU ns.
//
//   make && cc -O2 -I. -o driver_dgram bench/driver_dgram.c build/libratev.a -lpthread
//   unshare -Urn sh -c 'ip link add d0 type dummy; ip link set d0 mtu 9000 up; ip addr add 10.9.0.1/24 dev d0
//     ip neigh add 10.9.0.2 lladdr 02:00:00:00:00:02 dev d0; ./driver_dgram zc 60000 1200 1000'
#define _POSIX_C_SOURCE 200809L // clock_gettime
#include "ratev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { BATCH = 32, MOST = 65536 };

static void must(int ok, const char *what) {
    if (ok) return;
    fprintf(stderr, "driver_dgram: %s failed\n", what);
    exit(1);
}

static double cpu_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc != 5) return fprintf(stderr, "usage: driver_dgram copy|zc BYTES SEGMENT(or 0) ROUNDS\n"), 2;
    int zc = !strcmp(argv[1], "zc");
    size_t bytes = (size_t)atoi(argv[2]);
    long rounds = atol(argv[4]);
    must(bytes > 0 && bytes <= MOST - 1, "BYTES");
    int64_t d = ratev_driver_open(2 * BATCH);
    struct ratev_addr any = {.family = RATEV_AF_INET};
    struct ratev_dgram meta = {.peer = {.family = RATEV_AF_INET, .port = 9, .bytes = {10, 9, 0, 2}}, .segment = (uint32_t)atoi(argv[3])};
    int fd = ratev_bind_datagram(&any, sizeof any);
    must(d >= 0 && fd >= 0 && ratev_set_option(fd, RATEV_OPT_SNDBUF, 8 << 20) == 0, "open");
    static struct { struct ratev_piece piece; struct ratev_dgram meta; } lent[BATCH];
    static uint8_t copied[BATCH][MOST + sizeof meta];
    for (int i = 0; i < BATCH; i++) {
        uint8_t *ptr;
        must(ratev_buf_alloc(d, bytes, &lent[i].piece.id, &ptr) == 0, "alloc");
        memset(ptr, i, bytes);
        memset(copied[i], i, bytes);
        lent[i].piece.len = bytes;
        lent[i].meta = meta;
        memcpy(copied[i] + bytes, &meta, sizeof meta);
    }
    double start = cpu_ns();
    for (long r = 0; r < rounds; r++) {
        for (uint32_t i = 0; i < BATCH; i++) {
            struct ratev_op op = {.user = i + 1, .opcode = zc ? RATEV_SENDMSG_ZC : RATEV_SENDMSG, .fd = fd};
            must(ratev_driver_push(d, &op, zc ? (const uint8_t *)&lent[i] : copied[i], (zc ? sizeof lent[i].piece : bytes) + sizeof meta) == 0, "push");
        }
        uint32_t busy[BATCH], n = 0;
        for (int left = BATCH; left > 0 || n;) {
            struct ratev_done done[BATCH];
            int got = ratev_driver_poll(d, done, BATCH, 1, 0, -1);
            for (int i = 0; i < got; i++, left--) {
                must(done[i].result == (int32_t)bytes, "send");
                busy[n++] = (uint32_t)done[i].user;
            }
            for (uint32_t i = n, all = n = 0; all < i; all++)
                if (ratev_driver_take(d, busy[all], NULL, 0) < 0) busy[n++] = busy[all]; // the kernel's still
        }
    }
    printf("%s %zu B, segment %u: %.0f ns a send\n", argv[1], bytes, meta.segment, (cpu_ns() - start) / (double)rounds / BATCH);
    return ratev_driver_close(d) != 0;
}
