// ratev_deque: a lock-free work-stealing deque of 64-bit ids, libratev's optional module
// (docs/DEQUE.md). Chase and Lev's deque in the C11 form of Lê, Pop, Cohen and Zappa Nardelli
// (PPoPP 2013), with a fixed capacity. It stores ids, never pointers: a runtime maps an id to
// its task. It needs nothing of the I/O driver, and the driver nothing of it.
//
// One owner: only one thread at a time may push and pop a deque (its owner); any thread may
// steal. That rule is the contract and can't be checked. Every function is otherwise safe at
// any arguments but pointers to memory that isn't what they say.

#ifndef RATEV_DEQUE_H
#define RATEV_DEQUE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The errors, negated, with ratev.h's numbers for the same names.
enum ratev_deque_error {
    RATEV_DEQUE_EAGAIN = 11, // push: full; pop and steal: empty
    RATEV_DEQUE_EBUSY = 16,  // steal: another thread took the id first; try again
    RATEV_DEQUE_EINVAL = 22, // a NULL pointer or a bad capacity
};

// A capacity is a power of two from 1 to RATEV_DEQUE_MAX_CAP.
#define RATEV_DEQUE_MAX_CAP (1u << 24)

// Its fields are the module's: use only the functions below. Declared here so a runtime can
// embed one in its worker's struct, or make one static, with no allocator. top and bottom
// each have a cache line, as thieves write one and the owner the other.
#ifdef __cplusplus
#define RATEV_DEQUE_LINE alignas(64)
#else
#define RATEV_DEQUE_LINE _Alignas(64)
#endif
struct ratev_deque {
    RATEV_DEQUE_LINE int64_t top;
    RATEV_DEQUE_LINE int64_t bottom;
    RATEV_DEQUE_LINE uint64_t *slots;
    uint32_t mask;
};

// Makes q an empty deque of cap ids, held in slots: cap uint64_t of the caller's, apart from
// q, that stay the deque's until no thread uses it. 0, or -EINVAL for a NULL q or slots or a
// bad capacity. There is no free: both are the caller's memory.
int ratev_deque_init(struct ratev_deque *q, uint64_t *slots, uint32_t cap);
// Owner only. Adds id at the bottom: 0, -EAGAIN when full (the runtime overflows to its own
// shared queue), -EINVAL for a NULL q.
int ratev_deque_push(struct ratev_deque *q, uint64_t id);
// Owner only. Takes the id pushed last (LIFO): 0, -EAGAIN when empty (or when a thief took the
// last id first), -EINVAL for a NULL q or id.
int ratev_deque_pop(struct ratev_deque *q, uint64_t *id);
// Any thread. Takes the id pushed first (FIFO): 0, -EAGAIN when empty, -EBUSY when another
// steal or the owner's pop took it first, -EINVAL for a NULL q or id.
int ratev_deque_steal(struct ratev_deque *q, uint64_t *id);
// Any thread. How many ids it holds, from 0 to its capacity; approximate while others push,
// pop or steal. 0 for a NULL q.
uint32_t ratev_deque_len(const struct ratev_deque *q);

#ifdef __cplusplus
}
#endif

#endif
