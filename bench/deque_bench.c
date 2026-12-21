// ratev_deque against a mutex-guarded ring with the same semantics (pop LIFO at the bottom,
// steal FIFO at the top, fixed capacity): one owner pushes a batch of BATCH ids, then pops
// until empty, while 0 to 7 thieves steal in a loop. Each run lasts SECONDS; it prints the
// owner's pushes and pops and the thieves' successful steals, in millions per second. For
// docs/DEQUE.md.
//
//   make && cc -O2 -I. -pthread -o deque_bench bench/deque_bench.c build/libratev.a
//   ./deque_bench [seconds per run, default 1]
#include "ratev_deque.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CAP 256
#define BATCH 32
#define MAX_THIEVES 7

// The mutex ring: what a runtime has before a lock-free deque.
struct ring {
    pthread_mutex_t lock;
    uint64_t slots[CAP];
    uint64_t top, bottom; // ids at [top, bottom), each in slot index % CAP
};

static int ring_push(void *p, uint64_t id) {
    struct ring *r = p;
    pthread_mutex_lock(&r->lock);
    int full = r->bottom - r->top == CAP;
    if (!full) r->slots[r->bottom++ % CAP] = id;
    pthread_mutex_unlock(&r->lock);
    return full ? -RATEV_DEQUE_EAGAIN : 0;
}

static int ring_take(struct ring *r, uint64_t *id, int lifo) {
    pthread_mutex_lock(&r->lock);
    int empty = r->top == r->bottom;
    if (!empty) *id = lifo ? r->slots[--r->bottom % CAP] : r->slots[r->top++ % CAP];
    pthread_mutex_unlock(&r->lock);
    return empty ? -RATEV_DEQUE_EAGAIN : 0;
}

static int ring_pop(void *p, uint64_t *id) { return ring_take(p, id, 1); }
static int ring_steal(void *p, uint64_t *id) { return ring_take(p, id, 0); }

static int deque_push(void *p, uint64_t id) { return ratev_deque_push(p, id); }
static int deque_pop(void *p, uint64_t *id) { return ratev_deque_pop(p, id); }
static int deque_steal(void *p, uint64_t *id) { return ratev_deque_steal(p, id); }

// Each queue under test is a row: its operations on its own memory.
static struct ratev_deque deque;
static uint64_t deque_slots[CAP];
static struct ring ring = {.lock = PTHREAD_MUTEX_INITIALIZER};
static const struct impl {
    const char *name;
    void *queue;
    int (*push)(void *, uint64_t);
    int (*pop)(void *, uint64_t *);
    int (*steal)(void *, uint64_t *);
} IMPLS[] = {
    {"ratev_deque", &deque, deque_push, deque_pop, deque_steal},
    {"mutex ring", &ring, ring_push, ring_pop, ring_steal},
};

static const struct impl *running;
static int stop;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *thief(void *arg) {
    long *stolen = arg;
    uint64_t id;
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED))
        if (running->steal(running->queue, &id) == 0) ++*stolen;
    return NULL;
}

int main(int argc, char **argv) {
    double seconds = argc > 1 ? atof(argv[1]) : 1;
    ratev_deque_init(&deque, deque_slots, CAP);
    printf("%-12s %7s %14s %14s\n", "queue", "thieves", "owner Mops/s", "steals Mops/s");
    for (int thieves = 0; thieves <= MAX_THIEVES; thieves++)
        for (size_t i = 0; i < sizeof IMPLS / sizeof IMPLS[0]; i++) {
            running = &IMPLS[i];
            stop = 0;
            long stolen[MAX_THIEVES] = {0}, owner = 0;
            pthread_t t[MAX_THIEVES];
            for (int k = 0; k < thieves; k++) pthread_create(&t[k], NULL, thief, &stolen[k]);
            uint64_t next = 0, id;
            double start = now(), end = start + seconds;
            while (now() < end)
                for (int round = 0; round < 64; round++) {
                    for (int k = 0; k < BATCH && running->push(running->queue, next++) == 0; k++) owner++;
                    while (running->pop(running->queue, &id) == 0) owner++;
                }
            double took = now() - start;
            __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
            long steals = 0;
            for (int k = 0; k < thieves; k++) {
                pthread_join(t[k], NULL);
                steals += stolen[k];
            }
            printf("%-12s %7d %14.1f %14.1f\n", running->name, thieves, owner / took / 1e6, steals / took / 1e6);
        }
    return 0;
}
