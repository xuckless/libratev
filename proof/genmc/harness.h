// What the GenMC harnesses share (docs/DRIVER_PROOFS.md, "Concurrency"). Each is one C file that
// includes the driver's real sources, so what GenMC checks is the code that ships, not a copy.
//
// The allocator: malloc and free of up to 64 bytes go to a pool that gives the block freed
// last first, so a freed address comes back at once and an ABA would show; a free of a block
// that is not live fails. Larger blocks (the driver's own struct, its tables) are GenMC's
// malloc's, where GenMC itself catches use after free and double free. The pool's lock stands
// for malloc's own; a use after free in the pool shows as a race with the block's next owner.
// GenMC's libc has no calloc or realloc: see first_realloc, and each backend's open.

#ifndef RATEV_GENMC_HARNESS_H
#define RATEV_GENMC_HARNESS_H

#include <assert.h>
#include <genmc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// GenMC refuses a memset it can't turn into typed stores, as next_sqe's once its inliner is
// off: a byte loop instead.
static void *byte_set(void *to, int c, size_t n) {
    for (size_t i = 0; i < n; i++) ((uint8_t *)to)[i] = (uint8_t)c;
    return to;
}
#define memset byte_set
// And a constant-length copy into a pointer it can't type (check_addr's into *dgram): a byte
// loop, front to back or back to front, so it is memmove too.
static void *byte_copy(void *to, const void *from, size_t n) {
    uint8_t *t = to;
    const uint8_t *f = from;
    for (size_t i = 0; i < n; i++) {
        size_t k = t < f ? i : n - 1 - i;
        t[k] = f[k];
    }
    return to;
}
#define memcpy byte_copy
#define memmove byte_copy

#define BLOCKS 12
static struct block {
    _Alignas(16) uint8_t bytes[64];
    int live;
} blocks[BLOCKS];
static int unused[BLOCKS], unused_top = -1; // freed blocks, last on top; then never-used ones
static int fresh;
static pthread_mutex_t pool = PTHREAD_MUTEX_INITIALIZER;

static void *pool_malloc(size_t n) {
    if (n > sizeof blocks[0].bytes) return malloc(n);
    pthread_mutex_lock(&pool);
    int i = unused_top >= 0 ? unused[unused_top--] : fresh++;
    assert(i < BLOCKS && "the harness's pool is too small");
    blocks[i].live = 1;
    pthread_mutex_unlock(&pool);
    return blocks[i].bytes;
}

static void pool_free(void *p) {
    struct block *b = (struct block *)p;
    if (!p) return;
    if (b < blocks || b >= blocks + BLOCKS) {
        free(p);
        return;
    }
    pthread_mutex_lock(&pool);
    assert(b->live && "double free");
    b->live = 0;
    unused[++unused_top] = (int)(b - blocks);
    pthread_mutex_unlock(&pool);
}

// The driver grows its tables by realloc from NULL; a harness grows none past its first size,
// since GenMC refuses to read bytes copied one by one as wider fields.
static void *first_realloc(void *old, size_t n) {
    assert(!old && "a harness grew a table");
    return malloc(n);
}

// socket.c's work, which no harness reaches: GenMC can't make its calls.
#define CLOSE_COUNTS 4
#include "common.h"
#define UNREACHED { assert(!"not modelled"); __builtin_unreachable(); }
int to_sockaddr(const struct ratev_addr *r, void *a, int32_t *l) UNREACHED
void from_sockaddr(const void *a, int32_t l, struct ratev_addr *r) UNREACHED
int to_control(const struct ratev_dgram *g, size_t p, uint8_t *c, uint32_t *l) UNREACHED
void from_control(const uint8_t *c, uint32_t l, struct ratev_dgram *g) UNREACHED
int open_flags(uint64_t flags) UNREACHED
void close_rights(const struct mhead *m) UNREACHED
int error_of(int e) {
    return -e;
}
// posix.c's closes, which every open and close of a driver stops.
// A loop that yields waits for another thread: an execution where it would go round again is another's.
#define CLOSERS 2
#include <sched.h>
#define sched_yield() __VERIFIER_assume(0)
#include "closes.h"

// No harness forks, and GenMC has no pthread_atfork.
#define pthread_atfork(prepare, parent, child) ((void)(child), 0)

#define malloc pool_malloc
#define free pool_free
#define realloc first_realloc

#endif
