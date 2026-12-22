// make scope: every sequence of driver calls in a tiny scope, over the real common.c, checking after
// each call that every malloc block has exactly one owner (docs/DRIVER_PROOFS.md, "Ownership: every
// sequence in a small scope"). Not a proof: it shows nothing past the scope each row of SCOPES gives.
//
// Breadth first. A state is a sequence of calls run from scratch, on real malloc blocks; two whose
// drivers differ only in what no call can tell apart (block addresses, serials, dead fields, which
// scrub() overwrites so a read of one would show) are one state, kept once (key()). A search whose
// frontier empties has seen every state of its scope, so every sequence of any length. Each call
// runs again with each of its allocations failing in turn, and the backend's room refused.
//
//     scope NAME [DEPTH]    one row of SCOPES; DEPTH bounds it

#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { KEY_BYTES = 64 };
#include "explore.h" // the search, and what it asks of this file

// Smaller tables, so growth, a full table and a full pool are all within a few calls. `struct shared`
// keeps the array its header declared; common.c's code uses the first of it.
#undef SPARES
#undef SPARE_BYTES
#undef FIRST_CAP
#undef RATEV_MAX_HELD
#define SPARES 2
#define SPARE_BYTES 384u
#define FIRST_CAP 1
#define RATEV_MAX_HELD 4u

// ---- What malloc gave: each block, and whether it is live. ------------------------------

enum { BLOCKS = 512, OUT_OF_RANGE = 1 << 20 };
static struct block {
    uint8_t *at;
    size_t size;
    int owners;
    int leaked; // close left it allocated, as it must: the OS's or a caller's
} blocks[BLOCKS]; // the live ones
static int live;

// The call's fault points, an allocation or a backend's refusal each, and which of them fails: 0 is none.
static int fail_at;
static int fails(void) {
    return ++points == fail_at;
}

static void describe(void);

#define CHECK(cond, ...)                                                                          \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            printf("scope: line %d: ", __LINE__);                                                 \
            printf(__VA_ARGS__);                                                                  \
            printf(" (%s)\n", #cond);                                                             \
            describe();                                                                           \
            exit(1);                                                                              \
        }                                                                                         \
    } while (0)

static struct block *block_at(const void *at) {
    for (int i = 0; i < live; i++)
        if (blocks[i].at == at) return &blocks[i];
    return NULL;
}
// New memory is garbage, freed memory too, and a grown block always moves. Of the driver's struct
// only the start, its fields: past them is `spare`, 43 KB of it unused.
#define FILL(size) ((size) < 1024 ? (size) : 1024)
static void *scope_malloc(size_t size) {
    if (fails()) return NULL;
    CHECK(live < BLOCKS, "too many live blocks");
    uint8_t *at = malloc(size);
    if (!at) abort();
    memset(at, 0xA5, FILL(size));
    blocks[live++] = (struct block){.at = at, .size = size};
    return at;
}
static void scope_free(void *at) {
    if (!at) return;
    struct block *b = block_at(at);
    CHECK(b, "free of a block not live: freed twice, or never malloc's");
    CHECK(!b->leaked, "close frees bytes the OS or a caller still has");
    memset(at, 0x5A, FILL(b->size));
    *b = blocks[--live];
    free(at);
}
static void *scope_realloc(void *at, size_t size) {
    struct block *old = at ? block_at(at) : NULL;
    CHECK(!at || old, "realloc of a block not live");
    size_t had = old ? old->size : 0;
    void *grown = scope_malloc(size);
    if (!grown) return NULL;
    if (at) memcpy(grown, at, had < size ? had : size);
    scope_free(at);
    return grown;
}

#define malloc scope_malloc
#define realloc scope_realloc
#define free scope_free
#define RATEV_TEST_HOOKS
#include "common.c"
#undef malloc
#undef realloc
#undef free

// ---- The scope. ------------------------------------------------------------------------

// The ops with data: all ways a held slot gets its bytes, and pool classes 0, 1 and 3 (a head).
static const struct row {
    const char *name;
    uint32_t opcode, len, class;
} ROWS[] = {
    {"SEND", RATEV_SEND, 64, 0},
    {"RECV", RATEV_RECV, 65, 1},
    {"SEND_ZC", RATEV_SEND_ZC, 64, 0},
    {"RECVFROM", RATEV_RECVFROM, 1, 3},
    {"TIMEOUT", RATEV_TIMEOUT, 16, 0}, // drain's own; the scopes push none
    {"SENDV", RATEV_SENDV, PIECES_SIZE(2), 2}, // of two pieces, always
    {"SENDMSG_ZC", RATEV_SENDMSG_ZC, PIECES_SIZE(2), 4},
};
enum { SEND = 1, RECV = 2, ZC = 4, FROM = 8, VEC = 32, VEC_ZC = 64, TIMER = 4, GATHER = 5 }; // GATHER: and on
enum { PIECE = 32 }; // a SENDV's second piece begins after as many bytes
static const size_t SIZES[] = {64, 128}; // ratev_buf_alloc's: classes 0 and 1

enum { DRIVERS_MAX = 2, SLOTS = RATEV_MAX_HELD, RETURNS_MAX = 3 };
static const struct scope {
    const char *name;
    int drivers, users; // users 1 ..= users, each with its own held slot
    unsigned rows;      // which of ROWS are pushed
    int lent;           // at most this many buffers lent at once
    int returns;        // at most this many given back off the owner's thread and not yet freed
} SCOPES[] = {
    {"ops", 1, 2, SEND | RECV | ZC | FROM, 1, 1},
    {"lent", 1, 2, SEND | RECV | ZC, 2, 1},
    {"returns", 1, 1, SEND | RECV | ZC, 2, 3},
    {"table", 1, 1, RECV | ZC, 4, 0},
    {"drivers", 2, 1, RECV, 1, 1},
    {"pieces", 1, 2, SEND | VEC, 2, 1},
    {"pieces_zc", 1, 2, SEND | VEC_ZC, 2, 1},
    // Too slow for each push: make scope SCOPES='lent-wide table-wide drivers-wide'.
    {"lent-wide", 1, 2, SEND | RECV | ZC, 2, 2},
    {"table-wide", 1, 1, RECV | ZC, 4, 1},
    {"drivers-wide", 2, 1, RECV | ZC, 1, 0},
};
static const struct scope *scope;

// ---- The model: what the contract says each driver holds. -------------------------------

// An op's bytes, from the OS's side. A SEND_ZC's completion (MORE) and its notification come in
// either order, and it ends with both; one that failed at once has no notification.
enum op_state { NONE, RUNNING, NOTIFY_LEFT, RESULT_LEFT, DONE, OP_STATES };
enum event { SENT, FAILED, MORE, NOTIFICATION, HAPPENINGS };
static const char *const EVENT_NAMES[HAPPENINGS] = {"ok", "error", "ok, notification to come", "notification"};
static const enum op_state NEXT[OP_STATES][HAPPENINGS] = {
    [RUNNING] = {DONE, DONE, NOTIFY_LEFT, RESULT_LEFT}, // MORE and NOTIFICATION: a SEND_ZC's only
    [NOTIFY_LEFT] = {[NOTIFICATION] = DONE},
    [RESULT_LEFT] = {[MORE] = DONE},
};
static struct model {
    int64_t handle; // -1: closed
    struct op {
        enum op_state state;
        int row, lent; // the lent entry its bytes are, or -1
        uint8_t *bytes;
        int32_t result;
        int pieces[2]; // a SENDV's lent entries
    } ops[SLOTS]; // by user
    struct lease {
        enum lent_phase phase;
        uint64_t id;
        uint8_t *bytes;
        size_t size;
    } lent[SLOTS]; // by entry
    uint64_t returned[RETURNS_MAX];
    int returns;
} models[DRIVERS_MAX];
static uint64_t dead[DRIVERS_MAX][SLOTS]; // the last id of each handle slot's entry that no buffer has any more
static uint64_t issued[BLOCKS];           // every id given out
static int nissued;
static uint64_t dropped; // give-backs that named no buffer to free

#define SLOT(m) ((uint32_t)(m)->handle)
#define DRIVER(m) (table[SLOT(m)].driver)

static int lent_out(const struct model *m) {
    int n = 0;
    for (int i = 0; i < SLOTS; i++) n += m->lent[i].phase != UNLENT;
    return n;
}

// How many pieces of ops not taken name lent entry i.
static uint32_t sends_of(const struct model *m, int i) {
    uint32_t n = 0;
    for (int u = 0; u < SLOTS; u++)
        for (int k = 0; k < 2; k++) n += m->ops[u].state != NONE && m->ops[u].row >= GATHER && m->ops[u].pieces[k] == i;
    return n;
}

// ratev_buf_free by the contract: what it returns, and what it changes.
static int model_free(struct model *m, uint64_t id) {
    int i = 0;
    while (i < SLOTS && !(m->lent[i].phase != UNLENT && m->lent[i].id == id)) i++;
    if (i == SLOTS) return -RATEV_ENOENT;
    if (m->lent[i].phase == SENDING) return -RATEV_EBUSY;
    struct op *op = NULL;
    for (int u = 0; u < SLOTS; u++)
        if (m->ops[u].state != NONE && m->ops[u].lent == i) op = &m->ops[u];
    if (op && op->state != DONE) return -RATEV_EBUSY;
    if (op) op->state = NONE;
    m->lent[i].phase = UNLENT;
    dead[SLOT(m)][i] = id;
    return 0;
}
// Every owner call first frees what other threads gave back, the last first.
static void model_owner(struct model *m) {
    while (m->returns) dropped += model_free(m, m->returned[--m->returns]) != 0;
}
// A new id, for `bytes`: never one given out before.
static void model_lend(struct model *m, uint64_t id, uint8_t *bytes, size_t size) {
    for (int i = 0; i < nissued; i++) CHECK(issued[i] != id, "id %llx given out twice", (unsigned long long)id);
    CHECK(nissued < BLOCKS, "too many ids");
    issued[nissued++] = id;
    struct lease *l = &m->lent[id % SLOTS];
    CHECK(l->phase == UNLENT, "entry of a lent buffer lent again");
    *l = (struct lease){LENT, id, bytes, size};
    memset(bytes, 0xC3, size);
}
// A taken op's slot is free, and its lent buffer the caller's.
static void model_taken(struct model *m, struct op *op) {
    if (op->lent >= 0) m->lent[op->lent].phase = LENT;
    op->state = NONE;
    for (int i = 0; i < SLOTS; i++)
        if (m->lent[i].phase == SENDING && !sends_of(m, i)) m->lent[i].phase = LENT;
}

// ---- The backend: the OS as a list of ops, which complete as the search says. ------------

struct ratev_driver {
    struct shared shared; // first, as in every backend
    int cancelled;        // drain's cancels
};
const int ZC_COPIES = 0;

static struct model *model_of(struct shared *d) {
    for (int i = 0; i < scope->drivers; i++)
        if (models[i].handle >= 0 && DRIVER(&models[i]) == d) return &models[i];
    CHECK(0, "no such driver");
    return NULL;
}

struct shared *backend_open(uint32_t entries, int *err) {
    (void)entries;
    struct ratev_driver *d = scope_malloc(sizeof *d);
    *err = -RATEV_ENOMEM;
    if (!d) return NULL;
    memset(d, 0, offsetof(struct shared, spare));
    memset(d->shared.spares, 0, sizeof *d - offsetof(struct shared, spares));
    // Its second fault point: fds past the bitmap, so open destroys it.
    int fd = fails() ? OUT_OF_RANGE : 10;
    d->shared.fds[0] = d->shared.fds[1] = fd;
    return &d->shared;
}
void backend_close(struct shared *d) {
    scope_free(d);
}
int backend_notify(struct shared *d) {
    (void)d;
    return 0;
}
int backend_room(struct shared *d, const struct ratev_op *op) {
    (void)d, (void)op;
    return fails() ? -RATEV_EBUSY : 0;
}
// The OS gets the op: from here its bytes are the OS's.
void backend_queue(struct shared *d, const struct ratev_op *op, struct held *held) {
    if (!held) {
        CHECK(op->opcode == RATEV_CANCEL || op->opcode == RATEV_POLL, "an op with data queued without a held slot");
        if (op->opcode == RATEV_CANCEL) ((struct ratev_driver *)d)->cancelled = 1;
        return;
    }
    int row = 0;
    while (ROWS[row].opcode != op->opcode) row++;
    struct op *mine = &model_of(d)->ops[(uint32_t)op->user];
    CHECK(mine->state == NONE, "queued under a user the OS or the driver has");
    *mine = (struct op){RUNNING, row, (int)held->lent - 1, held->bytes, 0, {0}};
}

// The OS lets op `user` go one step, and reap records it as uring.c's does.
static void complete(struct model *m, uint64_t user, enum event event) {
    struct op *op = &m->ops[user];
    const struct row *row = &ROWS[op->row];
    struct held *held = held_of(DRIVER(m), user);
    CHECK(held && held->bytes == op->bytes, "the OS's op lost its held slot");
    op->state = NEXT[op->state][event];
    if (event == NOTIFICATION) {
        if (--held->notifs == 0 && held->phase == NOTIFYING) held->phase = FREED;
        return;
    }
    if (event == MORE) held->notifs++;
    op->result = event == FAILED ? -RATEV_ECANCELED : (int32_t)row->len;
    // An output's bytes; an input's are as push left them: nothing else wrote there.
    if (held->output && event != FAILED) memset(held->bytes + held->msg, (int)user, row->len);
    if (row->opcode == RATEV_SEND || row->opcode == RATEV_SEND_ZC)
        for (uint32_t i = 0; i < row->len; i++) CHECK(held->bytes[i] == (uint8_t)user, "the OS reads other bytes than the op's");
    const struct pieces *p = (const struct pieces *)(held->bytes + held->msg);
    for (uint32_t k = 0; GATHERS(row->opcode) && k < 2; k++) {
        const struct lease *l = &m->lent[op->pieces[k]];
        CHECK(p->count == 2 && l->phase == SENDING && p->slices[k].len == PIECE && p->slices[k].bytes == l->bytes + k * PIECE, "the OS reads other bytes than piece %u's", k);
    }
    reaped(DRIVER(m), user, op->result, 0);
    if (held->notifs > 0) held->phase = NOTIFYING;
}

// What the OS does at each of drain's waits: end every op, end one, or none before the deadline.
enum pace { ALL, ONE, STUCK, PACES };
static const char *const PACE_NAMES[PACES] = {"all ops end at the first wait", "one op ends a wait", "no op ends in time"};
static enum pace pace;

// What the OS does at the next ratev_driver_poll: one step of one op, or, user 0, nothing: drain's waits.
static struct { uint64_t user; enum event event; } coming;

int backend_wait(struct shared *d, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    (void)min_usec, (void)max_ns;
    // A poll's is interrupted, always: what is ready it must give all the same.
    if (coming.user) return -RATEV_EINTR;
    if (!min_complete) return 0;
    struct model *m = model_of(d);
    int ended = 0;
    for (int timer = 0; timer < 2; timer++) { // the ops, then drain's timer: due when STUCK, or once it is alone
        for (uint64_t u = 1; u < SLOTS; u++) {
            struct op *op = &m->ops[u];
            if (op->state == NONE || op->state == DONE || (op->row == TIMER) != timer) continue;
            if (timer ? pace != STUCK && ended : pace == STUCK || (pace == ONE && ended)) continue;
            ended++;
            enum event event = op->state == NOTIFY_LEFT ? NOTIFICATION
                             : op->state == RESULT_LEFT || (ZERO_COPY(ROWS[op->row].opcode) && pace == ALL) ? MORE
                                                                                                             : FAILED;
            complete(m, u, event);
        }
    }
    CHECK(ended, "drain waits for ever");
    return 0;
}
// What drain waited for, `complete` reaped already.
int backend_reap(struct shared *d, struct ratev_done *out, size_t cap) {
    if (!coming.user) return 0;
    struct model *m = model_of(d);
    complete(m, coming.user, coming.event);
    if (coming.event == NOTIFICATION) return 0; // the driver's own, which no caller sees
    CHECK(cap == 1, "poll reaps with other room than its caller's");
    *out = (struct ratev_done){coming.user, m->ops[coming.user].result, 0};
    return 1;
}

// ---- What must hold after every call. ---------------------------------------------------

static void own(const void *at, size_t size, const char *owner) {
    struct block *b = block_at(at);
    CHECK(b, "%s owns a block not live", owner);
    CHECK(b->size == size, "%s owns a block of %zu bytes, not %zu", owner, b->size, size);
    CHECK(!b->owners++, "%s owns a block that has an owner", owner);
}
#define CLASS_SIZE(k) ((size_t)1 << (MIN_SHIFT + (k)))

// SHARED_OK, the free list whole, the pool's count, and the model's view, of one driver; and one owner counted
// for each block it holds.
static void audit_driver(struct model *m) {
    uint32_t slot = SLOT(m);
    struct shared *d = DRIVER(m);
    CHECK(d && table[slot].owner == 1 && table[slot].generation == (uint64_t)m->handle >> 32 && d->slot == slot, "the handle's slot");
    own(d, sizeof(struct ratev_driver), "the handle table");
    if (d->held) own(d->held, d->held_cap * sizeof *d->held, "the held table");
    if (d->lent) own(d->lent, d->lent_cap * sizeof *d->lent, "the lent table");
    CHECK(d->held_cap <= 2 * RATEV_MAX_HELD && d->lent_cap <= RATEV_MAX_HELD, "the tables' caps");
    for (size_t i = 0; i < SLOTS || i < d->held_cap; i++) {
        struct held *h = i < d->held_cap && d->held[i].bytes ? &d->held[i] : NULL;
        struct op *op = i < SLOTS ? &m->ops[i] : NULL;
        CHECK((h != NULL) == (op && op->state != NONE), "held slot %zu: held or not", i);
        if (!h) continue;
        static const enum hold PHASE[OP_STATES] = {[RUNNING] = IN_OS, [NOTIFY_LEFT] = NOTIFYING, [RESULT_LEFT] = IN_OS, [DONE] = FREED};
        const struct row *row = &ROWS[op->row];
        CHECK(h->user == i && h->opcode == row->opcode && h->len == row->len && h->msg == OPCODES[row->opcode].head, "held slot %zu", i);
        CHECK(h->phase == PHASE[op->state], "held slot %zu: phase %d while the OS says %d", i, h->phase, op->state);
        CHECK(h->bytes == op->bytes && (int)h->lent - 1 == op->lent, "held slot %zu: not the op's bytes", i);
        if (!h->lent) {
            own(h->bytes, CLASS_SIZE(h->class), "a held slot");
            continue;
        }
        CHECK(h->lent <= d->lent_cap, "held slot %zu: no such lent entry", i);
        struct lent *l = &d->lent[h->lent - 1];
        CHECK(l->phase == HELD && l->user == h->user && h->bytes >= l->bytes && h->bytes + h->len <= l->bytes + l->size, "held slot %zu and its lent entry", i);
    }
    size_t unlent = 0, listed = 0;
    for (size_t i = 0; i < SLOTS || i < d->lent_cap; i++) {
        struct lent *l = i < d->lent_cap && d->lent[i].phase != UNLENT ? &d->lent[i] : NULL;
        struct lease *lease = i < SLOTS ? &m->lent[i] : NULL;
        unlent += i < d->lent_cap && !l;
        CHECK((l ? l->phase : UNLENT) == (lease ? lease->phase : UNLENT), "lent entry %zu: its phase", i);
        if (!l) continue;
        own(l->bytes, CLASS_SIZE(l->class), "a lent entry");
        CHECK(l->bytes == lease->bytes && l->size == lease->size && LENT_ID(d, l->serial, i) == lease->id, "lent entry %zu: not the caller's", i);
        CHECK(l->size <= CLASS_SIZE(l->class) && l->serial >= 1 && l->serial <= d->lent_serial, "lent entry %zu", i);
        CHECK(l->phase != HELD || (l->user < d->held_cap && d->held[l->user].bytes && d->held[l->user].lent == i + 1), "lent entry %zu and its held slot", i);
        CHECK(l->phase != SENDING || l->sends == sends_of(m, (int)i), "lent entry %zu: %u pieces send it, not %u", i, l->sends, sends_of(m, (int)i));
    }
    for (uint32_t i = d->lent_free; i != LENT_NONE; i = d->lent[i].next) {
        CHECK(i < d->lent_cap && d->lent[i].phase == UNLENT && ++listed <= unlent, "the free list at entry %u", i);
    }
    CHECK(listed == unlent, "%zu free entries, %zu on the free list", unlent, listed);
    size_t kept = 0;
    for (unsigned k = 0; k < CLASSES; k++) {
        CHECK(d->spares[k] <= SPARES, "class %u's spares", k);
        for (uint32_t j = 0; j < d->spares[k]; j++) own(d->spare[k * SPARES + j], CLASS_SIZE(k), "the pool");
        kept += d->spares[k] * CLASS_SIZE(k);
    }
    CHECK(kept == d->spare_bytes && kept <= SPARE_BYTES, "the pool counts %zu bytes, holds %zu", d->spare_bytes, kept);
    int n = m->returns;
    for (struct returned *r = table[slot].returns; r; r = r->next) {
        CHECK(r != CLOSED && n-- > 0 && r->id == m->returned[n], "the return stack");
        own(r, sizeof *r, "the return stack");
    }
    CHECK(!n, "%d ids lost from the return stack", n);
}
static void audit(void) {
    for (int i = 0; i < live; i++) blocks[i].owners = 0;
    for (int i = 0; i < scope->drivers; i++)
        if (models[i].handle >= 0) audit_driver(&models[i]);
    for (int i = 0; i < live; i++) CHECK(blocks[i].owners == !blocks[i].leaked, "a block of %zu bytes with %d owners", blocks[i].size, blocks[i].owners);
    // What lets key() leave serials out: each slot's next is above all it gave.
    for (int i = 0; i < nissued; i++) {
        uint32_t slot = ID_SLOT(issued[i]);
        uint64_t last = table[slot].driver ? table[slot].driver->lent_serial : lent_serials[slot];
        CHECK(ID_SERIAL(issued[i]) <= last, "slot %u will give id %llx again", slot, (unsigned long long)issued[i]);
    }
    CHECK(ratev_test_dropped_returns == dropped, "%llu give-backs dropped, not %llu", (unsigned long long)ratev_test_dropped_returns, (unsigned long long)dropped);
}

// Garbage in what no call may read: a free slot, a free entry but its link, a spare's place above
// its stack, a free or spare block's bytes. So key() may leave them out.
static void scrub(void) {
    for (int k = 0; k < scope->drivers; k++) {
        struct shared *d = models[k].handle >= 0 ? DRIVER(&models[k]) : NULL;
        for (size_t i = 0; d && i < d->held_cap; i++) {
            if (d->held[i].bytes) continue;
            memset(&d->held[i], 0xA5, sizeof *d->held);
            d->held[i].bytes = NULL;
        }
        for (size_t i = 0; d && i < d->lent_cap; i++) {
            if (d->lent[i].phase != UNLENT) continue;
            uint32_t next = d->lent[i].next;
            memset(&d->lent[i], 0xA5, sizeof *d->lent);
            d->lent[i].next = next;
            d->lent[i].phase = UNLENT;
        }
        for (unsigned c = 0; d && c < CLASSES; c++)
            for (uint32_t j = d->spares[c]; j < SPARES; j++) d->spare[c * SPARES + j] = (uint8_t *)(uintptr_t)0xA5A5;
    }
}

// ---- The calls. ------------------------------------------------------------------------

// A lent id by its entry: the buffer lent there, or, at + SLOTS, the last id it had that is dead.
static uint64_t id_at(const struct model *m, int at) {
    return at >= SLOTS ? dead[SLOT(m)][at - SLOTS] : m->lent[at].phase != UNLENT ? m->lent[at].id : 0;
}
static int off_thread_return(uint64_t id) {
    thread_id = 2;
    int r = ratev_buf_return(id);
    thread_id = 1;
    return r;
}

enum call { OPEN, CLOSE, FORK, PUSH, PUSH_BUF, PUSH_BUF_AT, PUSH_PIECES, COMPLETE, TAKE, TAKE_MSG, TAKE_BUF, TAKE_BUF_MSG, ALLOC, FREE, RETURN, RETURN_OFF_THREAD, DRAIN, CALLS };
static const struct {
    const char *name, *a, *b, *c; // its arguments' names
} CALL_NAMES[CALLS] = {
    [OPEN] = {"open", 0, 0, 0},
    [CLOSE] = {"close", 0, 0, 0},
    [FORK] = {"fork, going on in the child", 0, 0, 0},
    [PUSH] = {"push", "user", "op", 0},
    [PUSH_BUF] = {"push_buf", "user", "op", "id"},
    [PUSH_BUF_AT] = {"push_buf_at 64", "user", "op", "id"},
    [PUSH_PIECES] = {"push SENDV", "user", "id", "id"},
    [COMPLETE] = {"the OS completes, and poll", "user", "with", 0},
    [TAKE] = {"take", "user", 0, 0},
    [TAKE_MSG] = {"take_msg", "user", 0, 0},
    [TAKE_BUF] = {"take_buf", "user", 0, 0},
    [TAKE_BUF_MSG] = {"take_buf_msg", "user", 0, 0},
    [ALLOC] = {"buf_alloc", "size", 0, 0},
    [FREE] = {"buf_free", "id", 0, 0},
    [RETURN] = {"buf_return", "id", 0, 0},
    [RETURN_OFF_THREAD] = {"buf_return off the owner's thread", "id", 0, 0},
    [DRAIN] = {"drain", "pace", 0, 0},
};

// The next call of every sequence: each call with each of its arguments.
static void list_acts(void) {
    int ids = 2 * SLOTS, rows = sizeof ROWS / sizeof *ROWS;
    const int ARGS[CALLS][3] = {
        [PUSH] = {scope->users, rows}, [PUSH_BUF] = {scope->users, rows, ids},
        [PUSH_BUF_AT] = {scope->users, rows, ids}, [PUSH_PIECES] = {scope->rows & (VEC | VEC_ZC) ? scope->users : 0, ids, ids}, [COMPLETE] = {SLOTS - 1, HAPPENINGS},
        [TAKE] = {SLOTS - 1}, [TAKE_MSG] = {SLOTS - 1}, [TAKE_BUF] = {SLOTS - 1}, [TAKE_BUF_MSG] = {SLOTS - 1},
        [ALLOC] = {sizeof SIZES / sizeof *SIZES}, [FREE] = {ids}, [RETURN] = {ids}, [RETURN_OFF_THREAD] = {ids}, [DRAIN] = {PACES},
    };
#define TO(n) ((n) ? (n) : 1)
    nacts = 0;
    for (int d = 0; d < scope->drivers; d++)
        for (int call = 0; call < CALLS; call++)
            for (int a = 0; a < TO(ARGS[call][0]); a++)
                for (int b = 0; b < TO(ARGS[call][1]); b++)
                    for (int c = 0; c < TO(ARGS[call][2]); c++) {
                        if (call >= PUSH && call <= PUSH_BUF_AT && !(scope->rows >> b & 1)) continue;
                        if ((call == PUSH && b >= GATHER) || (call == PUSH_PIECES && !(scope->rows & (VEC | VEC_ZC)))) continue;
                        acts[nacts++] = (struct act){(uint8_t)call, (uint8_t)d, (uint8_t)a, (uint8_t)b, (uint8_t)c};
                    }
}

// Whether the scope has this call in this state.
static int enabled(struct act act) {
    const struct model *m = &models[act.driver];
    if (act.call == OPEN) return m->handle < 0;
    if (act.call == FORK) return !act.driver && (models[0].handle >= 0 || models[1].handle >= 0); // the process's, not a driver's
    if (m->handle < 0) return 0;
    // A scope of as many buffers as the table takes asks for one more too, and is refused.
    int room = lent_out(m) < scope->lent || scope->lent == SLOTS;
    switch (act.call) {
    case PUSH_BUF: case PUSH_BUF_AT: return id_at(m, act.c) != 0;
    case PUSH_PIECES: return id_at(m, act.b) && id_at(m, act.c);
    case COMPLETE: {
        const struct op *op = &m->ops[act.a + 1];
        return NEXT[op->state][act.b] != NONE && (act.b < MORE || ZERO_COPY(ROWS[op->row].opcode));
    }
    case TAKE_BUF: case TAKE_BUF_MSG: return m->ops[act.a + 1].lent >= 0 || m->ops[act.a + 1].state != DONE || room;
    case ALLOC: return room;
    case FREE: case RETURN: return id_at(m, act.a) != 0;
    case RETURN_OFF_THREAD: return m->returns < scope->returns && id_at(m, act.a) != 0;
    default: return 1;
    }
}

// Makes one call and holds its result, and what it must change, against the model. fail_at names
// the fault point that fails: then the call must refuse, and change nothing the model has.
static void run(struct act act, int fail) {
    struct model *m = &models[act.driver];
    uint64_t user = act.a + 1u;
    struct op *op = &m->ops[user % SLOTS];
    // Read first: the give-backs freed at the start of the call may end them.
    int lent_push = act.call == PUSH_BUF || act.call == PUSH_BUF_AT;
    uint64_t id = lent_push ? id_at(m, act.c) : act.call >= FREE && act.call <= RETURN_OFF_THREAD ? id_at(m, act.a) : 0;
    const uint64_t pushed_ids[2] = {act.call == PUSH_PIECES ? id_at(m, act.b) : 0, act.call == PUSH_PIECES ? id_at(m, act.c) : 0};
    points = 0;
    fail_at = fail;
    int want = 0, got = 0;
    if (act.call != OPEN && act.call != FORK && act.call != RETURN_OFF_THREAD) model_owner(m);
    switch (act.call) {
    case OPEN: {
        int64_t handle = ratev_driver_open(2);
        CHECK((handle < 0) == (fail != 0), "open gives %lld", (long long)handle);
        if (handle >= 0) *m = (struct model){.handle = handle};
        break;
    }
    case CLOSE: {
        // The bytes of an op the OS has, and a buffer the caller has, stay allocated.
        for (int i = 0; i < SLOTS; i++) {
            const struct op *has = &m->ops[i];
            if (has->state != NONE && has->state != DONE) block_at(has->lent >= 0 ? m->lent[has->lent].bytes : has->bytes)->leaked = 1;
            if (m->lent[i].phase == LENT || m->lent[i].phase == SENDING) block_at(m->lent[i].bytes)->leaked = 1;
            if (m->lent[i].phase != UNLENT) dead[SLOT(m)][i] = m->lent[i].id;
        }
        int64_t handle = m->handle;
        got = ratev_driver_close(handle);
        m->handle = -1;
        CHECK(ratev_driver_close(handle) == -RATEV_EBADF, "closed twice");
        break;
    }
    case FORK:
        // The child has none of the drivers, and their memory leaks: the OS may still write to it.
        for (int i = 0; i < live; i++) blocks[i].leaked = 1;
        for (int k = 0; k < scope->drivers; k++)
            for (int i = 0; i < SLOTS && models[k].handle >= 0; i++)
                if (models[k].lent[i].phase != UNLENT) dead[SLOT(&models[k])][i] = models[k].lent[i].id;
        lock_table();
        forked();
        for (int k = 0; k < scope->drivers; k++) {
            CHECK(models[k].handle < 0 || ratev_driver_close(models[k].handle) == -RATEV_EBADF, "a child closes its parent's driver");
            models[k].handle = -1;
        }
        break;
    case PUSH: case PUSH_BUF: case PUSH_BUF_AT: {
        const struct row *row = &ROWS[act.b];
        struct ratev_op pushed = {.user = user, .fd = 3, .opcode = row->opcode, .len = row->len};
        int input = row->opcode == RATEV_SEND || row->opcode == RATEV_SEND_ZC;
        uint8_t data[128];
        memset(data, (int)user, sizeof data);
        const struct lease *lease = NULL;
        for (int i = 0; i < SLOTS; i++)
            if (lent_push && m->lent[i].phase != UNLENT && m->lent[i].id == id) lease = &m->lent[i];
        size_t at = act.call == PUSH_BUF_AT ? 64 : 0;
        want = lent_push && (row->opcode == RATEV_RECVFROM || GATHERS(row->opcode)) ? -RATEV_EINVAL // no plain bytes
             : op->state != NONE                                   ? -RATEV_EEXIST
             : act.call == PUSH                                    ? 0
             : !lease                                              ? -RATEV_ENOENT
             : lease->phase != LENT                                ? -RATEV_EBUSY
             : at + row->len > lease->size                         ? -RATEV_EINVAL
                                                                   : 0;
        // A lent buffer is its caller's to write until push_buf.
        if (lease && lease->phase == LENT && input) memset(lease->bytes, (int)user, lease->size);
        got = act.call == PUSH     ? ratev_driver_push(m->handle, &pushed, input ? data : NULL, input ? row->len : 0)
            : act.call == PUSH_BUF ? ratev_driver_push_buf(m->handle, &pushed, id, row->len)
                                   : ratev_driver_push_buf_at(m->handle, &pushed, id, at, row->len);
        if (!got && lease) m->lent[id % SLOTS].phase = HELD;
        if (!got) CHECK(op->state == RUNNING && op->lent == (lease ? (int)(id % SLOTS) : -1) && (!lease || op->bytes == lease->bytes + at), "pushed, and the OS has no op of it");
        break;
    }
    case PUSH_PIECES: {
        // Both ids are read before the give-backs were freed.
        const uint64_t ids[2] = {pushed_ids[0], pushed_ids[1]};
        struct { struct ratev_piece of[2]; struct ratev_dgram meta; } data = {.of = {{ids[0], 0, PIECE}, {ids[1], PIECE, PIECE}}}, past = data;
        struct ratev_op pushed = {.user = user, .fd = 3, .opcode = scope->rows & VEC ? RATEV_SENDV : RATEV_SENDMSG_ZC};
        size_t tail = scope->rows & VEC ? 0 : sizeof(struct ratev_dgram); // to the connected peer, all zero
        want = op->state != NONE ? -RATEV_EEXIST : 0;
        for (int k = 0; k < 2 && !want; k++) {
            const struct lease *l = &m->lent[ids[k] % SLOTS];
            want = l->phase == UNLENT || l->id != ids[k] ? -RATEV_ENOENT : l->phase == HELD ? -RATEV_EBUSY : 0;
        }
        // Refused, and changing nothing: a piece past its buffer, and no whole number of pieces.
        past.of[1] = (struct ratev_piece){ids[1], m->lent[ids[1] % SLOTS].size - 1, 2};
        if (!want && !fail) CHECK(ratev_driver_push(m->handle, &pushed, (const uint8_t *)&past, sizeof past.of + tail) == -RATEV_EINVAL && ratev_driver_push(m->handle, &pushed, (const uint8_t *)&data, sizeof data.of + tail - 1) == -RATEV_EINVAL, "bad pieces");
        got = ratev_driver_push(m->handle, &pushed, (const uint8_t *)&data, sizeof data.of + tail);
        memset(&data, 0xEE, sizeof data); // the caller's again
        for (int k = 0; k < 2 && !got; k++) {
            op->pieces[k] = (int)(ids[k] % SLOTS);
            m->lent[ids[k] % SLOTS].phase = SENDING;
        }
        break;
    }
    case COMPLETE: {
        // A give-back freed at the start can't have ended it: the OS has it.
        struct ratev_done done = {0};
        coming.user = user, coming.event = act.b;
        want = act.b == NOTIFICATION ? -RATEV_EINTR : 1;
        got = ratev_driver_poll(m->handle, &done, 1, 1, 0, -1);
        coming.user = 0;
        CHECK(got < 1 || (done.user == user && done.result == op->result), "poll gives another completion than the op's");
        break;
    }
    case TAKE: case TAKE_MSG: {
        uint8_t out[128];
        struct ratev_msg msg;
        const struct row *row = &ROWS[op->row];
        int arrived = row->opcode == RATEV_RECV || row->opcode == RATEV_RECVFROM ? op->result : 0;
        want = op->state == NONE ? -RATEV_ENOENT : op->state != DONE ? -RATEV_EBUSY : arrived > 0 ? arrived : 0;
        got = act.call == TAKE ? ratev_driver_take(m->handle, user, out, sizeof out) : ratev_driver_take_msg(m->handle, user, out, sizeof out, &msg, sizeof msg);
        for (int i = 0; i < got; i++) CHECK(out[i] == (uint8_t)user, "take gives other bytes than the op's");
        if (got >= 0) model_taken(m, op);
        break;
    }
    case TAKE_BUF: case TAKE_BUF_MSG: {
        uint64_t lent;
        uint8_t *bytes;
        size_t size;
        struct ratev_msg msg;
        const struct row *row = &ROWS[op->row];
        want = op->state == NONE                      ? -RATEV_ENOENT
             : op->state != DONE                      ? -RATEV_EBUSY
             : row->opcode == RATEV_RECVFROM || op->row == TIMER || op->row >= GATHER ? -RATEV_EINVAL
             : row->opcode == RATEV_RECV && op->result > 0 ? op->result
                                                      : 0;
        if (want >= 0 && op->lent < 0 && lent_out(m) == SLOTS) want = -RATEV_ENOMEM;
        got = act.call == TAKE_BUF ? ratev_driver_take_buf(m->handle, user, &lent, &bytes, &size)
                                   : ratev_driver_take_buf_msg(m->handle, user, &lent, &bytes, &size, &msg, sizeof msg);
        if (got < 0) break;
        const struct lease *lease = op->lent >= 0 ? &m->lent[op->lent] : NULL;
        CHECK(!lease || (lease->id == lent && lease->bytes == bytes && lease->size == size), "take_buf gives another buffer than the op's");
        CHECK(lease || (bytes == op->bytes && size == row->len), "take_buf gives other bytes than the op's");
        model_taken(m, op);
        if (!lease) model_lend(m, lent, bytes, size);
        break;
    }
    case ALLOC: {
        uint64_t lent;
        uint8_t *bytes;
        want = lent_out(m) == SLOTS ? -RATEV_ENOMEM : 0;
        got = ratev_buf_alloc(m->handle, SIZES[act.a], &lent, &bytes);
        if (!got) model_lend(m, lent, bytes, SIZES[act.a]);
        break;
    }
    case FREE: case RETURN:
        want = model_free(m, id);
        got = act.call == FREE ? ratev_buf_free(m->handle, id) : ratev_buf_return(id);
        break;
    case RETURN_OFF_THREAD:
        got = off_thread_return(id);
        if (!got) m->returned[m->returns++] = id;
        break;
    case DRAIN: {
        pace = act.a;
        int ran = 0;
        for (int u = 1; u < SLOTS; u++) ran |= m->ops[u].state != NONE && m->ops[u].state != DONE;
        want = ran && pace == STUCK ? -RATEV_ETIME : 0;
        got = ratev_driver_drain(m->handle, pace == STUCK ? 0 : 1000);
        // It takes only what the OS let go of; and all of that, unless a push of its own failed.
        for (int u = 1; u < SLOTS; u++) {
            struct op *left = &m->ops[u];
            int holds = (size_t)u < DRIVER(m)->held_cap && DRIVER(m)->held[u].bytes;
            CHECK(holds ? left->state != NONE && (left->state != DONE || got == -RATEV_ENOMEM) : left->state == NONE || left->state == DONE, "drain leaves user %d", u);
            CHECK(!holds || got, "drain gives 0 with user %d held", u);
            if (!holds && left->state == DONE) model_taken(m, left);
        }
        break;
    }
    }
    int failed = fail && points >= fail;
    // drain pushes again where the queue was full.
    CHECK(act.call == DRAIN && failed ? got == want || got == -RATEV_ENOMEM : failed ? got == -RATEV_ENOMEM || got == -RATEV_EBUSY || act.call == OPEN : got == want,
          "it gives %d, not %d", got, want);
    fail_at = 0;
    scrub();
    if (!replaying) audit();
}

// Calls that must be refused in any state, or have nothing to do, and change nothing. Those of the owner only with no
// give-back waiting, which they would free.
static void refused(void) {
    for (int k = 0; k < scope->drivers; k++) {
        const struct model *m = &models[k];
        for (uint32_t slot = 0; slot < DRIVERS_MAX; slot++)
            for (int i = 0; i < SLOTS && !table[slot].owner; i++)
                CHECK(!dead[slot][i] || off_thread_return(dead[slot][i]) == -RATEV_EBADF, "a closed driver takes a give-back");
        if (m->handle < 0 || m->returns) continue;
        uint64_t id;
        uint8_t *bytes;
        size_t size;
        const uint64_t alias = UINT64_C(7) << 32 | 1; // user 1's slot, another user
        const struct ratev_op op = {.user = alias, .fd = 3, .opcode = RATEV_RECV, .len = 1};
        thread_id = 2;
        CHECK(ratev_driver_close(m->handle) == -RATEV_EBADF && ratev_driver_take(m->handle, 1, NULL, 0) == -RATEV_EBADF, "another thread's call");
        thread_id = 1;
        struct ratev_done done;
        struct ratev_info info;
        thread_id = 2;
        CHECK(ratev_driver_poll(m->handle, &done, 1, 0, 0, 0) == -RATEV_EBADF && ratev_driver_info(m->handle, &info, sizeof info) == -RATEV_EBADF, "another thread's poll or info");
        thread_id = 1;
        CHECK(ratev_driver_info(m->handle, &info, sizeof info - 1) == -RATEV_EINVAL && ratev_driver_info(m->handle, NULL, sizeof info) == -RATEV_EINVAL, "info with no room");
        CHECK(ratev_driver_poll(m->handle, NULL, 0, 0, 0, 0) == 0 && ratev_driver_info(m->handle, &info, sizeof info) == sizeof info, "poll or info, with nothing to give");
        // A POLL holds no data, whatever its user holds.
        const struct ratev_op poll = {.user = 1, .fd = 3, .opcode = RATEV_POLL, .len = RATEV_POLL_READ}, no_events = {.user = 1, .fd = 3, .opcode = RATEV_POLL};
        CHECK(ratev_driver_push(m->handle, &poll, NULL, 0) == 0 && ratev_driver_push(m->handle, &no_events, NULL, 0) == -RATEV_EINVAL, "push of a POLL");
        CHECK(ratev_driver_take(m->handle, alias, NULL, 0) == -RATEV_ENOENT, "take of another user");
        CHECK(ratev_driver_take_buf(m->handle, alias, &id, &bytes, &size) == -RATEV_ENOENT, "take_buf of another user");
        CHECK(m->ops[1].state == NONE || ratev_driver_push(m->handle, &op, NULL, 0) == -RATEV_EEXIST, "push over a held slot");
        CHECK(ratev_buf_free(m->handle, 0) == -RATEV_ENOENT && ratev_buf_free(m->handle, UINT64_MAX) == -RATEV_ENOENT, "free of no id");
        for (int other = 0; other < scope->drivers; other++)
            for (int i = 0; i < SLOTS && other != k && models[other].handle >= 0; i++)
                CHECK(models[other].lent[i].phase == UNLENT || ratev_buf_free(m->handle, models[other].lent[i].id) == -RATEV_ENOENT, "free of another driver's buffer");
    }
}

// ---- The search. -----------------------------------------------------------------------

// Everything of the state a call can read, but addresses and serials, which none can tell apart:
// a lent id is its entry, and whether it is lent there or dead. What audit() holds equal to the
// model is read from the model.
static struct key key(void) {
    struct key key = {{0}};
    size_t n = 0;
#define PUT(v) (key.at[n++] = (uint8_t)(v))
    for (int k = 0; k < scope->drivers; k++) {
        const struct model *m = &models[k];
        PUT(m->handle < 0 ? 0xFF : SLOT(m));
        if (m->handle < 0) continue;
        const struct shared *d = DRIVER(m);
        PUT(d->held_cap);
        PUT(d->lent_cap);
        PUT(d->lent_free);
        for (int c = 0; c < 5; c++) PUT(d->spares[c]);
        for (int u = 1; u < SLOTS; u++) {
            const struct op *op = &m->ops[u];
            PUT(op->state == NONE ? 0 : op->state | op->row << 4);
            PUT(op->state == NONE || op->row < GATHER ? 0 : 1 | op->pieces[0] << 1 | op->pieces[1] << 4);
            PUT(op->state == NONE ? 0 : (op->lent + 1) | (op->result > 0) << 4 | (op->lent >= 0 && op->bytes != m->lent[op->lent].bytes) << 5);
        }
        for (uint32_t i = 0; i < d->lent_cap; i++) PUT(d->lent[i].phase == UNLENT ? d->lent[i].next & 0x7F : 0x80 | d->lent[i].size);
        PUT(m->returns);
        for (int i = 0; i < m->returns; i++) PUT(m->returned[i] % SLOTS | (m->lent[m->returned[i] % SLOTS].id == m->returned[i] && m->lent[m->returned[i] % SLOTS].phase != UNLENT) << 7);
    }
    for (int slot = 0; slot < DRIVERS_MAX; slot++) {
        int had = 0;
        for (int i = 0; i < SLOTS; i++) had |= (dead[slot][i] != 0) << i;
        PUT(had);
    }
#undef PUT
    CHECK(n <= KEY_BYTES, "the key is too small");
    return key;
}

static void describe(void) {
    printf("scope %s, after these calls:\n", scope->name);
    for (int i = 0; i < npath; i++) {
        struct act a = acts[path[i].act];
        printf("  %2d. driver %d: %s", i + 1, a.driver, CALL_NAMES[a.call].name);
        const char *const names[] = {CALL_NAMES[a.call].a, CALL_NAMES[a.call].b, CALL_NAMES[a.call].c};
        const int args[] = {a.a, a.b, a.c};
        for (int k = 0; k < 3 && names[k]; k++) {
            int v = args[k];
            printf(", %s ", names[k]);
            if (!strcmp(names[k], "op")) printf("%s", ROWS[v].name);
            else if (!strcmp(names[k], "with")) printf("%s", EVENT_NAMES[v]);
            else if (!strcmp(names[k], "pace")) printf("%s", PACE_NAMES[v]);
            else if (!strcmp(names[k], "size")) printf("%zu", SIZES[v]);
            else if (!strcmp(names[k], "user")) printf("%d", v + 1);
            else printf(v < SLOTS ? "of entry %d" : "dead, of entry %d", v % SLOTS);
        }
        if (path[i].fail) printf(" (its fault point %d fails)", path[i].fail);
        printf("\n");
    }
}

// The start: no driver, no block, every table zero.
static void reset(void) {
    while (live) {
        blocks[live - 1].leaked = 0;
        scope_free(blocks[live - 1].at);
    }
    memset(table, 0, DRIVERS_MAX * sizeof *table);
    memset(lent_serials, 0, DRIVERS_MAX * sizeof *lent_serials);
    memset(driver_fds, 0, sizeof *driver_fds);
    memset(dead, 0, sizeof dead);
    memset(models, 0, sizeof models);
    for (int i = 0; i < DRIVERS_MAX; i++) models[i].handle = -1;
    thread_id = 1;
    last_thread_id = 2;
    nissued = 0;
    dropped = ratev_test_dropped_returns = 0;
}

static void arrived_at(const struct key *now) {
    refused();
    audit();
    struct key after = key();
    CHECK(!memcmp(&after, now, sizeof after), "a refused call changed the driver");
}

int main(int argc, char **argv) {
    for (size_t i = 0; i < sizeof SCOPES / sizeof *SCOPES && argc > 1; i++) {
        if (strcmp(argv[1], SCOPES[i].name)) continue;
        scope = &SCOPES[i];
        list_acts();
        int depth = argc > 2 ? atoi(argv[2]) : 0;
        struct found found = search(depth);
        for (int c = 0; c < CALLS; c++) CHECK(found.by_call[c] || (c == RETURN_OFF_THREAD && !scope->returns) || (c == PUSH_PIECES && !(scope->rows & (VEC | VEC_ZC))), "%s was never called", CALL_NAMES[c].name);
        printf("scope %-12s %d driver(s), %d user(s), %d lent, %d returned: %u states, %llu calls (%llu with a fault), ", scope->name, scope->drivers, scope->users,
               scope->lent, scope->returns, found.states, (unsigned long long)found.calls, (unsigned long long)found.faults);
        if (found.closed) printf("every sequence of any length (longest shortest path %d)\n", found.depth);
        else printf("every sequence of up to %d calls\n", depth);
        return 0;
    }
    printf("scope: a name of SCOPES, please\n");
    return 2;
}
