// The deque's classic race: the owner pops the one id while a thief steals it. Exactly one of
// them gets it (deque.h's tally), never both and never neither.
#define CAP 2
#define IDS 1
#define THREADS 2
#include "deque.h"

static void *thief(void *arg) {
    (void)arg;
    steal(1);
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
