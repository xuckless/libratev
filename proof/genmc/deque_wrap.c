// Capacity 2 and four ids, so bottom passes the array twice while a thief steals: a push may
// find the deque full (it then fails, and the id is never taken), and a slot is reused right
// after a steal frees it, while that steal may still be reading it.
#define CAP 2
#define IDS 4
#define THREADS 2
#include "deque.h"

static void *thief(void *arg) {
    (void)arg;
    steal(1);
    steal(1);
    return NULL;
}

int main(void) {
    start();
    pthread_t t;
    pthread_create(&t, NULL, thief, NULL);
    push(1);
    push(2);
    push(3);
    pop();
    push(4);
    pthread_join(t, NULL);
    tally();
    return 0;
}
