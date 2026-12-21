// What the deque harnesses share (docs/DRIVER_PROOFS.md, "The deque under GenMC"). Each
// includes the real deque.c. Ids are 1 to IDS; the owner writes each id's payload, a plain int,
// before pushing it, and whoever takes the id reads it, so a missing release or acquire shows
// as a race. Each thread logs what it took; once all are joined the owner pops what is left,
// and every id that was pushed must have been taken exactly once, and no other id at all.
// A harness defines CAP, IDS and THREADS (the owner is thread 0) before including this.

#ifndef RATEV_GENMC_DEQUE_H
#define RATEV_GENMC_DEQUE_H

#include <assert.h>
#include <pthread.h>

#include "deque.c"

static struct ratev_deque q;
static uint64_t slots[CAP];
static int payload[IDS + 1];
static int pushed[IDS + 1]; // the owner's until the tally
static uint64_t took[THREADS][IDS];
static int count[THREADS];

static void take(int who, uint64_t id) {
    assert(id >= 1 && id <= IDS && "an id never pushed");
    assert(payload[id] == (int)id);
    took[who][count[who]++] = id;
}

static void push(uint64_t id) {
    payload[id] = (int)id;
    int r = ratev_deque_push(&q, id);
    assert(r == 0 || r == -RATEV_DEQUE_EAGAIN);
    pushed[id] = r == 0;
}

static void pop(void) {
    uint64_t id;
    int r = ratev_deque_pop(&q, &id);
    assert(r == 0 || r == -RATEV_DEQUE_EAGAIN);
    if (r == 0) take(0, id);
}

static void steal(int who) {
    uint64_t id;
    int r = ratev_deque_steal(&q, &id);
    assert(r == 0 || r == -RATEV_DEQUE_EAGAIN || r == -RATEV_DEQUE_EBUSY);
    if (r == 0) take(who, id);
}

static void start(void) {
    assert(ratev_deque_init(&q, slots, CAP) == 0);
}

// After the thieves are joined: drain, then each id taken as often as it was pushed (once or
// never).
static void tally(void) {
    uint64_t id;
    while (ratev_deque_pop(&q, &id) == 0) take(0, id);
    assert(ratev_deque_steal(&q, &id) == -RATEV_DEQUE_EAGAIN && ratev_deque_len(&q) == 0);
    for (uint64_t i = 1; i <= IDS; i++) {
        int n = 0;
        for (int t = 0; t < THREADS; t++)
            for (int k = 0; k < count[t]; k++) n += took[t][k] == i;
        assert(n == pushed[i] && "an id lost or taken twice");
    }
}

#endif
