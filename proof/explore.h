// The search of an exhaustive small-scope check: breadth first over every sequence of calls, a state
// being the calls that reach it, run from scratch, and kept once by its key. proof/scope.c is a user.
// Its user defines KEY_BYTES before including this, fills acts[], and defines the functions below.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// What names a state. Two states with one key must be alike to every call, or the search is unsound.
struct key {
    uint8_t at[KEY_BYTES];
};
// One call; `call` is the user's enum, the rest what the user makes of it.
struct act {
    uint8_t call, driver, a, b, c;
};
static struct act acts[512]; // every call of the scope
static int nacts;
static int points;    // the fault points the last run() met
static int replaying; // run() is on a prefix seen before: it may skip its checks

static void reset(void);                       // back to the start
static int enabled(struct act act);            // whether the scope has this call in this state
static void run(struct act act, int fail);     // makes it, its fault point `fail` failing; 0: none
static struct key key(void);                   // of the state it is in
static void arrived_at(const struct key *now); // a new state: check it, and leave it as it is

static struct state {
    struct key key;
    uint32_t parent;
    uint16_t act;
    uint8_t fail, depth;
} *states;
static uint32_t nstates, room, *seen, buckets; // seen: state + 1, by its key's hash

// The calls from the start to state `s`, then those run() was given since.
static struct step {
    uint16_t act;
    uint8_t fail;
} path[256];
static int npath;

static void step(uint16_t act, uint8_t fail) {
    path[npath++] = (struct step){act, fail};
    run(acts[act], fail);
}
// From scratch to state `s`, by its calls.
static void replay(uint32_t s) {
    reset();
    npath = 0;
    struct step back[256];
    int n = 0;
    for (; s; s = states[s].parent) back[n++] = (struct step){states[s].act, states[s].fail};
    replaying = 1;
    while (n) n--, step(back[n].act, back[n].fail);
    replaying = 0;
}

static uint32_t *bucket(const struct key *key) {
    uint64_t hash = 0, word;
    for (size_t i = 0; i < KEY_BYTES; i += sizeof word) {
        memcpy(&word, key->at + i, sizeof word);
        hash = (hash ^ word) * UINT64_C(0x9E3779B97F4A7C15);
        hash ^= hash >> 32;
    }
    uint32_t at = (uint32_t)hash & (buckets - 1);
    while (seen[at] && memcmp(&states[seen[at] - 1].key, key, sizeof *key)) at = (at + 1) & (buckets - 1);
    return &seen[at];
}
// Adds the state the driver is in, `act` after `parent`, unless it was seen.
static int add(struct key now, uint32_t parent, uint16_t act, uint8_t fail, uint8_t depth) {
    if (*bucket(&now)) return 0;
    if (nstates == room) {
        room = room ? 2 * room : 1u << 16;
        buckets = 4 * room;
        states = realloc(states, room * sizeof *states);
        free(seen);
        seen = calloc(buckets, sizeof *seen);
        if (!states || !seen) abort();
        for (uint32_t i = 0; i < nstates; i++) *bucket(&states[i].key) = i + 1;
    }
    states[nstates] = (struct state){now, parent, act, fail, depth};
    *bucket(&now) = ++nstates;
    return 1;
}

struct found {
    uint64_t calls, faults;
    uint32_t by_call[256], states;
    int depth, closed; // the last state's; whether no sequence of any length has another state
};
// Every sequence of up to `depth` calls; 0: until there is no new state.
static struct found search(int depth) {
    struct found found = {0};
    nstates = room = 0;
    free(seen);
    seen = calloc(buckets = 1, sizeof *seen);
    replay(0);
    struct key now = key();
    arrived_at(&now);
    add(now, 0, 0, 0, 0);
    uint32_t s = 0;
    for (; s < nstates && (!depth || states[s].depth < depth); s++) {
        replay(s);
        for (int a = 0; a < nacts; a++) {
            // Each call as it is, then with its first fault point failing, its second, ...
            for (int fail = 0, last = 0; fail <= last; fail++) {
                if (!enabled(acts[a])) break;
                step((uint16_t)a, (uint8_t)fail);
                if (!fail) last = points;
                found.calls++;
                found.faults += fail != 0;
                found.by_call[acts[a].call]++;
                now = key();
                if (add(now, s, (uint16_t)a, (uint8_t)fail, states[s].depth + 1)) arrived_at(&now);
                // A call that changed nothing leaves state s: no need to go back.
                if (memcmp(&now, &states[s].key, sizeof now)) replay(s);
                else npath--;
            }
        }
    }
    found.states = nstates;
    found.depth = states[nstates - 1].depth;
    found.closed = s == nstates;
    return found;
}
