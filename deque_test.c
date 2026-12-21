// The deque's tests (docs/DEQUE.md): one named row per requirement and edge case, then a stress
// run of one owner and several thieves, every id taken exactly once, under TSan in make test.
//
//   make test        (build/deque_test; it needs only deque.c)
#include "ratev.h"
#include "ratev_deque.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

// The same numbers as the driver's, so a binding maps both alike.
_Static_assert((int)RATEV_DEQUE_EAGAIN == (int)RATEV_EAGAIN && (int)RATEV_DEQUE_EBUSY == (int)RATEV_EBUSY &&
                   (int)RATEV_DEQUE_EINVAL == (int)RATEV_EINVAL,
               "the deque's errors are ratev.h's");

#define EAGAIN_ (-RATEV_DEQUE_EAGAIN)
#define EINVAL_ (-RATEV_DEQUE_EINVAL)

static int failed;

static void check(const char *name, long long got, long long want) {
    if (got == want) return;
    printf("FAIL %s: got %lld, want %lld\n", name, got, want);
    failed = 1;
}

// Init's capacity rule: a power of two from 1 to RATEV_DEQUE_MAX_CAP.
static void init_rows(void) {
    static const struct {
        const char *name;
        uint32_t cap;
        int want;
    } rows[] = {
        {"cap 0", 0, EINVAL_},
        {"cap 1", 1, 0},
        {"cap 2", 2, 0},
        {"cap 3, not a power of two", 3, EINVAL_},
        {"cap 6", 6, EINVAL_},
        {"cap 1024", 1024, 0},
        {"cap max", RATEV_DEQUE_MAX_CAP, 0},
        {"cap max + 1", RATEV_DEQUE_MAX_CAP + 1, EINVAL_},
        {"cap twice max", RATEV_DEQUE_MAX_CAP * 2, EINVAL_},
        {"cap 2^31", 1u << 31, EINVAL_},
        {"cap all ones", UINT32_MAX, EINVAL_},
    };
    static struct ratev_deque q;
    uint64_t *slots = malloc((size_t)RATEV_DEQUE_MAX_CAP * sizeof *slots);
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        check(rows[i].name, ratev_deque_init(&q, slots, rows[i].cap), rows[i].want);
        if (!rows[i].want) check(rows[i].name, ratev_deque_len(&q), 0);
    }
    free(slots);
}

// Every NULL is refused, and a refused call leaves the deque as it was.
static void null_rows(void) {
    static struct ratev_deque q;
    uint64_t slots[4], id = 7;
    ratev_deque_init(&q, slots, 4);
    ratev_deque_push(&q, 5);
    const struct {
        const char *name;
        long long got, want;
    } rows[] = {
        {"init NULL q", ratev_deque_init(NULL, slots, 4), EINVAL_},
        {"init NULL slots", ratev_deque_init(&q, NULL, 4), EINVAL_},
        {"push NULL q", ratev_deque_push(NULL, 1), EINVAL_},
        {"pop NULL q", ratev_deque_pop(NULL, &id), EINVAL_},
        {"pop NULL id", ratev_deque_pop(&q, NULL), EINVAL_},
        {"steal NULL q", ratev_deque_steal(NULL, &id), EINVAL_},
        {"steal NULL id", ratev_deque_steal(&q, NULL), EINVAL_},
        {"len NULL q", ratev_deque_len(NULL), 0},
    };
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) check(rows[i].name, rows[i].got, rows[i].want);
    // After all of them: an initializer's calls run in no set order.
    check("id untouched by refusals", (long long)id, 7);
    check("deque untouched by refusals", ratev_deque_len(&q), 1);
    check("its id still there", ratev_deque_pop(&q, &id) * 100 + (long long)id, 5);
}

// One thread's scripts: each step an op, its id (push) and what it must give: its result,
// the id taken (pop, steal) and len after it.
enum op { END, PUSH, POP, STEAL };
struct step {
    enum op op;
    uint64_t id; // push: the id; pop and steal: the id wanted when the result is 0
    int result;
    uint32_t len;
};
#define MAX_STEPS 24
static const struct {
    const char *name;
    uint32_t cap;
    struct step steps[MAX_STEPS];
} scripts[] = {
    {"push then pop gives it back", 4, {{PUSH, 9, 0, 1}, {POP, 9, 0, 0}, {POP, 0, EAGAIN_, 0}}},
    {"push then steal gives it back", 4, {{PUSH, 9, 0, 1}, {STEAL, 9, 0, 0}, {STEAL, 0, EAGAIN_, 0}}},
    {"pop is LIFO", 4, {{PUSH, 1, 0, 1}, {PUSH, 2, 0, 2}, {PUSH, 3, 0, 3}, {POP, 3, 0, 2}, {POP, 2, 0, 1}, {POP, 1, 0, 0}}},
    {"steal is FIFO", 4, {{PUSH, 1, 0, 1}, {PUSH, 2, 0, 2}, {PUSH, 3, 0, 3}, {STEAL, 1, 0, 2}, {STEAL, 2, 0, 1}, {STEAL, 3, 0, 0}}},
    {"pop and steal meet in the middle", 4,
     {{PUSH, 1, 0, 1}, {PUSH, 2, 0, 2}, {PUSH, 3, 0, 3}, {STEAL, 1, 0, 2}, {POP, 3, 0, 1}, {STEAL, 2, 0, 0}, {POP, 0, EAGAIN_, 0}}},
    {"empty pop and steal on a new deque", 2, {{POP, 0, EAGAIN_, 0}, {STEAL, 0, EAGAIN_, 0}, {PUSH, 4, 0, 1}, {POP, 4, 0, 0}}},
    {"full push refused, nothing lost", 2,
     {{PUSH, 1, 0, 1}, {PUSH, 2, 0, 2}, {PUSH, 3, EAGAIN_, 2}, {POP, 2, 0, 1}, {POP, 1, 0, 0}}},
    {"room again after a steal", 2,
     {{PUSH, 1, 0, 1}, {PUSH, 2, 0, 2}, {STEAL, 1, 0, 1}, {PUSH, 3, 0, 2}, {PUSH, 4, EAGAIN_, 2}, {STEAL, 2, 0, 1}, {STEAL, 3, 0, 0}}},
    {"capacity 1", 1,
     {{PUSH, 1, 0, 1}, {PUSH, 2, EAGAIN_, 1}, {STEAL, 1, 0, 0}, {PUSH, 3, 0, 1}, {POP, 3, 0, 0}, {PUSH, 4, 0, 1}, {POP, 4, 0, 0}}},
    {"wraps around capacity 2", 2,
     {{PUSH, 1, 0, 1}, {PUSH, 2, 0, 2}, {STEAL, 1, 0, 1}, {PUSH, 3, 0, 2}, {STEAL, 2, 0, 1}, {PUSH, 4, 0, 2}, {STEAL, 3, 0, 1},
      {PUSH, 5, 0, 2}, {POP, 5, 0, 1}, {PUSH, 6, 0, 2}, {STEAL, 4, 0, 1}, {STEAL, 6, 0, 0}, {STEAL, 0, EAGAIN_, 0}}},
    {"pop of the last id after steals", 4,
     {{PUSH, 1, 0, 1}, {PUSH, 2, 0, 2}, {STEAL, 1, 0, 1}, {POP, 2, 0, 0}, {POP, 0, EAGAIN_, 0}, {PUSH, 3, 0, 1}, {STEAL, 3, 0, 0}}},
    {"ids are any 64 bits", 4, {{PUSH, 0, 0, 1}, {PUSH, UINT64_MAX, 0, 2}, {STEAL, 0, 0, 1}, {POP, UINT64_MAX, 0, 0}}},
    {"an id pushed twice is two entries", 4, {{PUSH, 8, 0, 1}, {PUSH, 8, 0, 2}, {POP, 8, 0, 1}, {STEAL, 8, 0, 0}}},
};

static void script_rows(void) {
    for (size_t i = 0; i < sizeof scripts / sizeof scripts[0]; i++) {
        static struct ratev_deque q;
        uint64_t slots[4];
        char name[128];
        check(scripts[i].name, ratev_deque_init(&q, slots, scripts[i].cap), 0);
        for (int k = 0; k < MAX_STEPS && scripts[i].steps[k].op != END; k++) {
            const struct step *s = &scripts[i].steps[k];
            uint64_t id = 0xdead;
            int r = s->op == PUSH ? ratev_deque_push(&q, s->id)
                    : s->op == POP ? ratev_deque_pop(&q, &id)
                                   : ratev_deque_steal(&q, &id);
            snprintf(name, sizeof name, "%s, step %d", scripts[i].name, k + 1);
            check(name, r, s->result);
            if (s->op != PUSH) check(name, (long long)id, r ? 0xdead : (long long)s->id);
            check(name, ratev_deque_len(&q), s->len);
        }
    }
}

// The stress run: the owner pushes IDS ids, and pops one now and then, and pops one itself
// whenever the deque is full, as a runtime would run a task it can't queue; THIEVES steal
// until the owner is done and the deque is empty. Each taker reads the id's payload, which the
// owner wrote before pushing it (TSan checks that push publishes it), and counts the id.
#define THIEVES 7
#define IDS 200000
#define STRESS_CAP 64
static struct ratev_deque stress;
static uint64_t stress_slots[STRESS_CAP];
static uint64_t payload[IDS];
static uint32_t seen[IDS];
static int done;
static long lost_races;

static void taken(uint64_t id) {
    if (id >= IDS || payload[id] != id * 3 + 1) {
        printf("FAIL stress: took id %llu, never pushed\n", (unsigned long long)id);
        exit(1);
    }
    __atomic_add_fetch(&seen[id], 1, __ATOMIC_RELAXED);
}

static void *thief(void *arg) {
    (void)arg;
    long lost = 0;
    for (;;) {
        int finished = __atomic_load_n(&done, __ATOMIC_ACQUIRE);
        uint64_t id;
        int r = ratev_deque_steal(&stress, &id);
        if (r == 0) taken(id);
        else if (r == -RATEV_DEQUE_EBUSY) lost++;
        else if (finished) break;
    }
    __atomic_add_fetch(&lost_races, lost, __ATOMIC_RELAXED);
    return NULL;
}

static void stress_run(void) {
    pthread_t t[THIEVES];
    ratev_deque_init(&stress, stress_slots, STRESS_CAP);
    for (int i = 0; i < THIEVES; i++) pthread_create(&t[i], NULL, thief, NULL);
    uint64_t id;
    for (uint64_t i = 0; i < IDS; i++) {
        payload[i] = i * 3 + 1;
        while (ratev_deque_push(&stress, i) == -RATEV_DEQUE_EAGAIN)
            if (ratev_deque_pop(&stress, &id) == 0) taken(id);
        if (i % 7 == 0 && ratev_deque_pop(&stress, &id) == 0) taken(id);
    }
    while (ratev_deque_pop(&stress, &id) == 0) taken(id);
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < THIEVES; i++) pthread_join(t[i], NULL);
    long wrong = 0;
    for (uint64_t i = 0; i < IDS; i++) wrong += seen[i] != 1;
    check("stress: every id taken exactly once", wrong, 0);
    check("stress: empty at the end", ratev_deque_len(&stress), 0);
    printf("deque_test stress: %d ids, %d thieves, %ld steals lost a race\n", IDS, THIEVES, lost_races);
}

int main(void) {
    init_rows();
    null_rows();
    script_rows();
    stress_run();
    if (failed) return 1;
    puts("deque_test: all rows pass");
    return 0;
}
