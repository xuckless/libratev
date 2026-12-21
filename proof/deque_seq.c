// The deque's contracts used together, as one thread would (docs/DRIVER_PROOFS.md, "The deque"):
// WP proves this from deque.c's contracts alone, so they are strong enough to give a pushed id
// back. Proof only: no build compiles it.
#include "../deque.c"

/*@ requires deque_ok(q) && q->top == q->bottom && q->bottom < INT64_MAX - 1;
    requires \valid(got) && \separated(got, q, q->slots + (0 .. q->mask));
    assigns q->top, q->bottom, q->slots[0 .. q->mask], *got;
    ensures deque_ok(q) && q->top == q->bottom;
*/
void round_trip(struct ratev_deque *q, uint64_t id, uint64_t *got) {
    int pushed = ratev_deque_push(q, id);
    uint32_t len = ratev_deque_len(q);
    //@ assert pushed: pushed == 0 && len == 1;
    int popped = ratev_deque_pop(q, got);
    //@ assert popped: popped == 0 && *got == id;
    int empty = ratev_deque_pop(q, got);
    //@ assert pop_empty: empty == -RATEV_DEQUE_EAGAIN;
    pushed = ratev_deque_push(q, id);
    int stolen = ratev_deque_steal(q, got);
    //@ assert stolen: pushed == 0 && stolen == 0 && *got == id;
    empty = ratev_deque_steal(q, got);
    len = ratev_deque_len(q);
    //@ assert steal_empty: empty == -RATEV_DEQUE_EAGAIN && len == 0;
}
