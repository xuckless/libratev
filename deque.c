// ratev_deque (ratev_deque.h, docs/DEQUE.md): Chase and Lev's work-stealing deque, in the C11
// form of Lê, Pop, Cohen and Zappa Nardelli, "Correct and Efficient Work-Stealing for Weak
// Memory Models" (PPoPP 2013), figure 1, with a fixed array: a full push fails instead of
// growing. Each atomic and fence is the paper's, with its order, but one: push publishes an id
// with a release store of bottom, not a release fence and a relaxed store, and pop's own store
// of bottom is release too. That is the same synchronisation, and TSan sees it: it doesn't model
// fences, so the paper's push would show every runtime's task data as raced under TSan. GenMC
// checks the orders (proof/genmc/deque_*.c), WP the sequential contracts below
// (docs/DRIVER_PROOFS.md).
//
// top and bottom only grow (pop's bottom - 1 is undone or taken back by the next push), so the
// ids held are those pushed at indexes [top, bottom), each in slot index & mask. The owner
// writes bottom; top moves only by CAS, which is what settles a steal against another steal,
// or against the owner's pop of the last id.

#include "ratev_deque.h"

#ifdef __FRAMAC__
#include "proof/proof.h"
// Trusted, for WP only (docs/DRIVER_PROOFS.md, "What is assumed"): to the one thread WP reasons
// about, a fence orders nothing, and a CAS compares and writes, or reads into *e. The orders are
// GenMC's to check. Here, not in proof.h: common.c's CAS keeps Frama-C's own builtin, as Eva
// analyses it.
#define __atomic_thread_fence(order) ((void)0)
#define __atomic_compare_exchange_n(p, e, d, weak, success, failure) \
    ({ int ok_ = *(p) == *(e); if (ok_) *(p) = (d); else *(e) = *(p); ok_; })
#endif

/*@ axiomatic Mask {
      // Trusted (docs/DRIVER_PROOFS.md, "What is assumed"): AND keeps no bit m lacks. True bit
      // by bit; WP's bit theory has no law bounding x & m by m, and Alt-Ergo can't derive one.
      axiom land_mask: \forall integer x, m; 0 <= x && 0 <= m ==> 0 <= (x & m) <= m;
    }
*/

/*@ predicate good_cap(integer cap) =
        1 <= cap <= RATEV_DEQUE_MAX_CAP && ((cap & (cap - 1)) == 0);
    // An initialised deque, as one thread sees it (WP has no threads: proof/proof.h). At most
    // a capacity of ids, in valid slots.
    predicate deque_ok(struct ratev_deque *q) =
        \valid(q) && q->mask < RATEV_DEQUE_MAX_CAP && \valid(q->slots + (0 .. q->mask)) &&
        \separated(q, q->slots + (0 .. q->mask)) && 0 <= q->top <= q->bottom <= q->top + q->mask + 1;
*/

/*@ behavior bad:
        assumes q == \null || slots == \null || !good_cap(cap);
        assigns \nothing;
        ensures \result == -RATEV_DEQUE_EINVAL;
    behavior good:
        assumes q != \null && slots != \null && good_cap(cap);
        requires \valid(q) && \valid(slots + (0 .. cap - 1)) && \separated(q, slots + (0 .. cap - 1));
        assigns q->top, q->bottom, q->slots, q->mask;
        ensures \result == 0 && deque_ok(q) && q->slots == slots && q->mask == cap - 1 && q->top == q->bottom;
    complete behaviors;
    disjoint behaviors;
*/
int ratev_deque_init(struct ratev_deque *q, uint64_t *slots, uint32_t cap) {
    if (!q || !slots || !cap || cap > RATEV_DEQUE_MAX_CAP || (cap & (cap - 1))) return -RATEV_DEQUE_EINVAL;
    q->top = 0;
    q->bottom = 0;
    q->slots = slots;
    q->mask = cap - 1;
    return 0;
}

/*@ requires q == \null || deque_ok(q);
    behavior null:
        assumes q == \null;
        assigns \nothing;
        ensures \result == -RATEV_DEQUE_EINVAL;
    behavior full:
        assumes q != \null && q->bottom - q->top == q->mask + 1;
        assigns \nothing;
        ensures \result == -RATEV_DEQUE_EAGAIN && deque_ok(q) && q->bottom == \old(q->bottom);
    behavior room:
        assumes q != \null && q->bottom - q->top <= q->mask;
        // 2^63 pushes don't happen (docs/DRIVER_PROOFS.md, "What is assumed").
        requires q->bottom < INT64_MAX;
        assigns q->slots[q->bottom & q->mask], q->bottom;
        ensures \result == 0 && deque_ok(q) && q->bottom == \old(q->bottom) + 1;
        ensures q->slots[\old(q->bottom) & q->mask] == id;
    complete behaviors;
    disjoint behaviors;
*/
int ratev_deque_push(struct ratev_deque *q, uint64_t id) {
    if (!q) return -RATEV_DEQUE_EINVAL;
    int64_t b = __atomic_load_n(&q->bottom, __ATOMIC_RELAXED);
    int64_t t = __atomic_load_n(&q->top, __ATOMIC_ACQUIRE);
    // A stale top only makes it look fuller than it is.
    if ((uint64_t)(b - t) > q->mask) return -RATEV_DEQUE_EAGAIN;
    __atomic_store_n(&q->slots[(uint64_t)b & q->mask], id, __ATOMIC_RELAXED);
    __atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELEASE);
    return 0;
}

/*@ requires q == \null || deque_ok(q);
    behavior null:
        assumes q == \null || id == \null;
        assigns \nothing;
        ensures \result == -RATEV_DEQUE_EINVAL;
    behavior empty:
        assumes q != \null && id != \null && q->top == q->bottom;
        assigns q->bottom;
        // Each behavior says what it leaves, as a caller sees every behavior's assigns.
        ensures \result == -RATEV_DEQUE_EAGAIN && deque_ok(q) && q->bottom == \old(q->bottom) && q->top == \old(q->top);
    behavior last:
        assumes q != \null && id != \null && q->top + 1 == q->bottom;
        requires \valid(id) && \separated(id, q);
        assigns q->bottom, q->top, *id;
        ensures \result == 0 && deque_ok(q) && *id == \old(q->slots[(q->bottom - 1) & q->mask]);
        ensures q->top == q->bottom == \old(q->bottom);
    behavior more:
        assumes q != \null && id != \null && q->top + 1 < q->bottom;
        requires \valid(id) && \separated(id, q);
        assigns q->bottom, *id;
        ensures \result == 0 && deque_ok(q) && *id == \old(q->slots[(q->bottom - 1) & q->mask]);
        ensures q->bottom == \old(q->bottom) - 1 && q->top == \old(q->top);
    complete behaviors;
    disjoint behaviors;
*/
int ratev_deque_pop(struct ratev_deque *q, uint64_t *id) {
    if (!q || !id) return -RATEV_DEQUE_EINVAL;
    // Claim the bottom id before looking at top: the seq_cst fence makes a steal that missed
    // this store see its own top CAS lose, or take an id below. Release, as a thief that reads
    // it may take ids pushed before it; the paper's push fence covered that.
    int64_t b = __atomic_load_n(&q->bottom, __ATOMIC_RELAXED) - 1;
    __atomic_store_n(&q->bottom, b, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int64_t t = __atomic_load_n(&q->top, __ATOMIC_RELAXED);
    if (t > b) {
        __atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELAXED);
        return -RATEV_DEQUE_EAGAIN;
    }
    uint64_t x = __atomic_load_n(&q->slots[(uint64_t)b & q->mask], __ATOMIC_RELAXED);
    if (t == b) {
        // The last id: the owner races the thieves for it on top, as a steal does.
        int won = __atomic_compare_exchange_n(&q->top, &t, t + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
        __atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELAXED);
        if (!won) return -RATEV_DEQUE_EAGAIN;
    }
    *id = x;
    return 0;
}

/*@ requires q == \null || deque_ok(q);
    behavior null:
        assumes q == \null || id == \null;
        assigns \nothing;
        ensures \result == -RATEV_DEQUE_EINVAL;
    behavior empty:
        assumes q != \null && id != \null && q->top == q->bottom;
        assigns \nothing;
        ensures \result == -RATEV_DEQUE_EAGAIN && deque_ok(q) && q->top == \old(q->top);
    behavior some:
        assumes q != \null && id != \null && q->top < q->bottom;
        requires \valid(id) && \separated(id, q);
        assigns q->top, *id;
        ensures \result == 0 && deque_ok(q) && *id == \old(q->slots[q->top & q->mask]);
        ensures q->top == \old(q->top) + 1;
    complete behaviors;
    disjoint behaviors;
*/
int ratev_deque_steal(struct ratev_deque *q, uint64_t *id) {
    if (!q || !id) return -RATEV_DEQUE_EINVAL;
    int64_t t = __atomic_load_n(&q->top, __ATOMIC_ACQUIRE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int64_t b = __atomic_load_n(&q->bottom, __ATOMIC_ACQUIRE);
    if (t >= b) return -RATEV_DEQUE_EAGAIN;
    // Read before the CAS: once top moves past t, the owner may push over the slot.
    uint64_t x = __atomic_load_n(&q->slots[(uint64_t)t & q->mask], __ATOMIC_RELAXED);
    if (!__atomic_compare_exchange_n(&q->top, &t, t + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        return -RATEV_DEQUE_EBUSY;
    *id = x;
    return 0;
}

/*@ requires q == \null || deque_ok(q);
    assigns \nothing;
    ensures q == \null ==> \result == 0;
    ensures q != \null ==> \result == q->bottom - q->top;
*/
uint32_t ratev_deque_len(const struct ratev_deque *q) {
    if (!q) return 0;
    int64_t t = __atomic_load_n(&q->top, __ATOMIC_RELAXED);
    int64_t b = __atomic_load_n(&q->bottom, __ATOMIC_RELAXED);
    // Read apart, so under others' pushes and steals b - t may leave [0, capacity].
    int64_t n = b - t;
    return n < 0 ? 0 : (uint64_t)n > q->mask ? (uint32_t)(q->mask + 1) : (uint32_t)n;
}
