// The deque's classic race: the owner pops the one id while a thief steals it. Exactly one of
// them gets it (deque.h's tally), never both and never neither. The thief's len, amid the owner's
// pop, may read bottom below top: that must count as 0, not as a full deque.
#define CAP 2
#define IDS 1
#define THREADS 2
#include "deque.h"

static void *thief(void *arg) {
    (void)arg;
    steal(1);
    assert(ratev_deque_len(&q) <= IDS);
    return NULL;
}

int main(void) {
    start();
    pthread_t t;
    pthread_create(&t, NULL, thief, NULL);
    push(1);
    pop();
    pthread_join(t, NULL);
    tally();
    return 0;
}
