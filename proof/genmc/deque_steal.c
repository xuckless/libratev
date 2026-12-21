// Two thieves, two steals each, against an owner that pushes three ids and pops twice: steals
// race each other on top, and the owner's pops race them for the last id.
#define CAP 4
#define IDS 3
#define THREADS 3
#include "deque.h"

static void *thief(void *arg) {
    int who = (int)(intptr_t)arg;
    steal(who);
    steal(who);
    return NULL;
}

int main(void) {
    start();
    pthread_t t[2];
    for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, thief, (void *)(intptr_t)(i + 1));
    push(1);
    push(2);
    pop();
    push(3);
    pop();
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    tally();
    return 0;
}
