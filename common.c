// The backend-independent half of the driver (common.h): handles, owner threads, the fd
// bitmap, held data, buffers, push's checks and take, the same on every backend.
//
// ratev.h's promises are what a binding may build on, even prove on (ratio's Rattle proofs take
// them as axioms). The checks that keep them true at any arguments are marked "axiom:".

#include "common.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

// Part of every push or take, and inlined there though a rarer path calls it too: left to itself, the
// compiler stops at the second caller, for 30 to 70 instructions an op.
#define HOT static inline __attribute__((always_inline))

const struct opcode OPCODES[RATEV_OPCODES] = {
    [RATEV_NOP] = {NO_DATA, 0, 0, 0, 0},
    [RATEV_READ] = {OUT_LEN, 0, 0, 0, 0},
    [RATEV_WRITE] = {IN_LEN, 0, 0, 0, 0},
    [RATEV_ACCEPT] = {NO_DATA, 0, 0, 0, 0},
    [RATEV_CONNECT] = {IN_PEER, 0, 0, 0, 0},
    [RATEV_RECV] = {OUT_LEN, 0, 0, 0, 0},
    [RATEV_SEND] = {IN_LEN, 0, 0, 0, 0},
    [RATEV_CLOSE] = {NO_DATA, 1, 0, 0, 0},
    [RATEV_TIMEOUT] = {IN_TIME, 0, 0, 0, 0},
    [RATEV_CANCEL] = {KEY, 0, 0, 0, 0},
    [RATEV_READABLE] = {NO_DATA, 0, 0, 0, 0},
    [RATEV_SENDTO] = {IN_MSG, 0, 0, 0, sizeof(struct head)},
    [RATEV_RECVFROM] = {OUT_MSG, 0, 0, sizeof(struct ratev_msg), sizeof(struct head)},
    [RATEV_SEND_ZC] = {IN_LEN, 0, 0, sizeof(struct ratev_msg), 0},
    [RATEV_RECV_DGRAM] = {OUT_LEN, 0, 0, sizeof(struct ratev_msg), 0},
    [RATEV_SENDMSG] = {IN_META, 0, 0, 0, sizeof(struct mhead)},
    [RATEV_RECVMSG] = {OUT_META, 0, 0, sizeof(struct ratev_dgram), sizeof(struct mhead)},
    [RATEV_OPENAT] = {IN_PATH, 0, 0, 0, 0},
    [RATEV_FSYNC] = {NO_DATA, 0, 0, 0, 0},
    [RATEV_STATX] = {OUT_STAT, 0, 0, 0, 0},
    [RATEV_FTRUNCATE] = {NO_DATA, 0, 0, 0, 0},
    [RATEV_SHUTDOWN] = {HOW, 0, 0, 0, 0},
    [RATEV_POLL] = {EVENTS, 0, 0, 0, 0},
    [RATEV_SENDV] = {IN_PIECES, 0, 1, 0, 0},
    [RATEV_SENDMSG_ZC] = {IN_PIECES_META, 0, 1, sizeof(struct ratev_msg), sizeof(struct mhead)},
};
_Static_assert(sizeof(struct ratev_stat) <= STAT_ROOM, "STATX's room holds a ratev_stat");

// What push checks of an op's data, by where it goes (enum data). A new kind is a row here and
// in each backend's switch; push's checkers read nothing else.
enum way { NOWHERE, INWARD, OUTWARD };
static const struct kind {
    enum way way;   // held data: none, input copied in, output the OS writes
    uint32_t tail;  // input bytes after the payload, not held as such: SENDTO's ratev_addr, SENDMSG's ratev_dgram
    uint32_t exact; // the one payload length an input may have, or 0: CONNECT's ratev_addr, TIMEOUT's two int64_t
    uint32_t room;  // an output's held length whatever op->len, or 0: STATX's
    int plain;      // plain bytes, which a lent buffer may carry (push_buf, take_buf)
} KINDS[KEY + 1] = {
    [NO_DATA] = {NOWHERE, 0, 0, 0, 0},
    [IN_LEN] = {INWARD, 0, 0, 0, 1},
    [IN_PEER] = {INWARD, 0, sizeof(struct ratev_addr), 0, 0},
    [IN_MSG] = {INWARD, sizeof(struct ratev_addr), 0, 0, 0},
    [OUT_MSG] = {OUTWARD, 0, 0, 0, 0},
    [IN_META] = {INWARD, sizeof(struct ratev_dgram), 0, 0, 0},
    [OUT_META] = {OUTWARD, 0, 0, 0, 0},
    [IN_PIECES] = {INWARD, 0, 0, 0, 0},
    [IN_PIECES_META] = {INWARD, sizeof(struct ratev_dgram), 0, 0, 0},
    [IN_TIME] = {INWARD, 0, 2 * sizeof(int64_t), 0, 0},
    [OUT_LEN] = {OUTWARD, 0, 0, 0, 1},
    [IN_PATH] = {INWARD, 0, 0, 0, 0},
    [OUT_STAT] = {OUTWARD, 0, 0, STAT_ROOM, 0},
    [HOW] = {NOWHERE, 0, 0, 0, 0},
    [EVENTS] = {NOWHERE, 0, 0, 0, 0},
    [KEY] = {NOWHERE, 0, 0, 0, 0},
};

_Static_assert((size_t)1 << (MIN_SHIFT + CLASSES - 1) == RATEV_MAX_DATA, "the last class fits the largest op");
// take_msg writes a RECVMSG's ratev_dgram as it writes a ratev_msg, in its first 128 bytes.
_Static_assert(offsetof(struct ratev_dgram, flags) == offsetof(struct ratev_msg, flags) && sizeof(struct ratev_dgram) == 256,
               "a ratev_dgram begins as a ratev_msg");

// The class whose buffers fit `len` bytes.
/*@ requires len <= RATEV_MAX_DATA;
    assigns \nothing;
    ensures \result < CLASSES && len <= (1 << (MIN_SHIFT + \result));
*/
static unsigned class_of(size_t len) {
    if (len <= (1u << MIN_SHIFT)) return 0;
    int zeros = __builtin_clzll(len - 1);
    //@ assert len - 1 < (1 << 26) && zeros >= 64 - 26;
    //@ assert 0 <= 64 - zeros - MIN_SHIFT < CLASSES && len <= (1 << (64 - zeros));
    return 64 - zeros - MIN_SHIFT;
}

// Handles: generation << 32 | slot. A slot's fields change only under `table_lock`,
// and `owner` is written last on open and first on close, so a thread that reads its
// own id there may use the driver without the lock: only it can close it.
// A lent buffer given back off its owner's thread (ratev_buf_return), until the owner frees it.
struct returned {
    struct returned *next;
    uint64_t id;
};
static struct {
    struct shared *driver;
    uint32_t generation;
    uint64_t owner; // the owner thread's id; 0: none
    // Lent buffers given back by other threads: a stack they push on and the owner empties at
    // once, so the lent table stays the owner's alone. CLOSED from close to the next open.
    struct returned *returns;
} table[DRIVERS];
// The stack of a closed driver: a node of its own, so no give-back's malloc is ever it.
static struct returned closed_stack;
#define CLOSED (&closed_stack)
#ifdef _WIN32
// An SRW lock: winpthreads' mutex makes a handle the first time it is contended, which
// would look like a new driver's fd to the tests.
static SRWLOCK table_lock = SRWLOCK_INIT;
void lock_table(void) {
    AcquireSRWLockExclusive(&table_lock);
}
void unlock_table(void) {
    ReleaseSRWLockExclusive(&table_lock);
}
#else
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
/*@ assigns table_lock; */
void lock_table(void) {
    pthread_mutex_lock(&table_lock);
}
/*@ assigns table_lock; */
void unlock_table(void) {
    pthread_mutex_unlock(&table_lock);
}
#endif

// The fds of every live driver, one bit per fd number, set and cleared under `table_lock`
// together with the fds' opening and closing, so a check under the lock is never stale.
// The Linux kernel's default fd ceiling (nr_open); open refuses a driver whose fds land above.
#define DRIVER_FDS (1u << 20)
static uint64_t driver_fds[DRIVER_FDS / 64];

// Fds a backend keeps for the whole process, refused like a live driver's for good.
static int kept_fds[2] = {-1, -1};

/*@ // fd is a live driver's, or one a backend keeps.
    predicate driver_owned(integer fd) =
        fd >= 0 && ((fd < DRIVER_FDS && (driver_fds[fd / 64] >> (fd % 64) & 1) != 0) || fd == kept_fds[0] || fd == kept_fds[1]);
*/
/*@ assigns \nothing;
    ensures \result != 0 <==> driver_owned(fd);
*/
int any_driver_fd(int fd) {
    return fd >= 0 && (((unsigned)fd < DRIVER_FDS && (__atomic_load_n(&driver_fds[fd / 64], __ATOMIC_RELAXED) >> (fd % 64) & 1)) ||
                       fd == __atomic_load_n(&kept_fds[0], __ATOMIC_RELAXED) || fd == __atomic_load_n(&kept_fds[1], __ATOMIC_RELAXED));
}

/*@ assigns kept_fds[0 .. 1];
    ensures kept_fds[0] == fd || kept_fds[1] == fd;
*/
void keep_driver_fd(int fd) {
    __atomic_store_n(&kept_fds[kept_fds[0] >= 0], fd, __ATOMIC_RELAXED);
}

// Under `table_lock`: sets or clears the bits of a driver's fds, as it opens or closes.
/*@ requires \valid_read(d) && 0 <= d->fds[0] < DRIVER_FDS && 0 <= d->fds[1] < DRIVER_FDS;
    assigns driver_fds[0 .. DRIVER_FDS / 64 - 1];
*/
static void mark_driver_fds(const struct shared *d, int on) {
    /*@ loop invariant 0 <= i <= 2;
        loop assigns i, driver_fds[0 .. DRIVER_FDS / 64 - 1];
        loop variant 2 - i; */
    for (int i = 0; i < 2; i++) {
        uint64_t bit = UINT64_C(1) << (d->fds[i] % 64);
        uint64_t bits = driver_fds[d->fds[i] / 64];
        __atomic_store_n(&driver_fds[d->fds[i] / 64], on ? bits | bit : bits & ~bit, __ATOMIC_RELAXED);
    }
}

// Thread ids: 1, 2, ... from a process-wide counter, each given once, so a thread that
// starts after another exits never inherits its drivers. 64 bits never wrap.
static uint64_t last_thread_id;
static _Thread_local uint64_t thread_id;

// Each handle slot's last lent serial, kept across its opens under `table_lock`, so ids of a
// closed driver miss its successor's buffers.
static uint64_t lent_serials[DRIVERS];

/*@ // The handle table, as every function of common.c keeps it: each live driver keeps
    // SHARED_OK, sits in its own slot under a generation in 1 ..= INT32_MAX, and shares no
    // memory with the process-wide tables (docs/DRIVER_PROOFS.md).
    // Assumed, not proved: a process never starts 2^64 - 1 threads, so self() never gives 0,
    // the id of no owner.
    predicate ids_left = last_thread_id < UINT64_MAX;
    // A driver's memory is none of the handle table's or its lock's, the globals whose
    // address C takes (the atomics, pthread_mutex_lock).
    predicate away(struct shared *d) =
        \separated(d, &table[0 .. DRIVERS - 1], &table_lock) &&
        \separated(d->held + (0 .. d->held_cap - 1), &table[0 .. DRIVERS - 1], &table_lock) &&
        \separated(d->lent + (0 .. d->lent_cap - 1), &table[0 .. DRIVERS - 1], &table_lock);
    // A slot: free, or a sound driver in it, whose fds are in the bitmap's range (open's check)
    // and whose tables are whole blocks (realloc's), as close frees them.
    predicate slot_ok(integer s) =
        table[s].generation <= INT32_MAX &&
        (table[s].owner != 0 ==> table[s].driver != \null) &&
        (table[s].driver != \null ==>
            SHARED_OK(table[s].driver) && away(table[s].driver) && table[s].driver->slot == s && table[s].generation >= 1 &&
            0 <= table[s].driver->fds[0] < DRIVER_FDS && 0 <= table[s].driver->fds[1] < DRIVER_FDS &&
            \offset(table[s].driver->held) == 0 && \offset(table[s].driver->lent) == 0);
    // Two live drivers share none of their struct and tables.
    predicate apart(struct shared *d, struct shared *e) =
        \separated(d, e) && \separated(d, e->held + (0 .. e->held_cap - 1)) && \separated(d, e->lent + (0 .. e->lent_cap - 1)) &&
        \separated(d->held + (0 .. d->held_cap - 1), e) && \separated(d->held + (0 .. d->held_cap - 1), e->held + (0 .. e->held_cap - 1)) &&
        \separated(d->held + (0 .. d->held_cap - 1), e->lent + (0 .. e->lent_cap - 1)) &&
        \separated(d->lent + (0 .. d->lent_cap - 1), e) && \separated(d->lent + (0 .. d->lent_cap - 1), e->held + (0 .. e->held_cap - 1)) &&
        \separated(d->lent + (0 .. d->lent_cap - 1), e->lent + (0 .. e->lent_cap - 1));
    predicate table_ok =
        (\forall integer s; 0 <= s < DRIVERS ==> slot_ok(s)) &&
        (\forall integer s, t; 0 <= s < DRIVERS && 0 <= t < DRIVERS && s != t &&
            table[s].driver != \null && table[t].driver != \null ==> apart(table[s].driver, table[t].driver));
    // Caller memory of `n` bytes at `p`: none of any live driver's struct or tables.
    // (d is the driver the call is on, named for the contracts' reading.)
    predicate caller(struct shared *d, uint8_t *p, integer n) =
        theirs(d, p, n) &&
        (\forall integer t; 0 <= t < DRIVERS && table[t].driver != \null ==> theirs(table[t].driver, p, n));

    // A return stack's nodes from its head: node i is returned_at(head, i), for i below
    // returned_len(head). Named, not defined: a stack is a finite list, and its nodes are what
    // returns_ok says of them.
    axiomatic Returned {
        logic integer returned_len(struct returned *head) reads \nothing;
        logic struct returned *returned_at(struct returned *head, integer i) reads \nothing;
    }
    // Node i of the stack from `head`: a whole malloc block, never CLOSED, apart from the handle
    // table and from driver d's struct and tables, which free_lent writes; its `next` the next
    // node, the last's NULL.
    predicate node_ok(struct returned *head, integer i, struct shared *d) =
        \let r = returned_at(head, i);
        \valid(r) && \offset(r) == 0 && r != CLOSED &&
        \separated(r, &table[0 .. DRIVERS - 1]) && \separated(r, d) && \separated(r, d->held + (0 .. d->held_cap - 1)) &&
        \separated(r, d->lent + (0 .. d->lent_cap - 1)) &&
        (i + 1 < returned_len(head) ? r->next == returned_at(head, i + 1) : r->next == \null);
    // The stack other threads gave d's lent buffers back on: empty, or a NULL-terminated list of
    // good nodes, fewer than size_t counts (each is a malloc block). Never CLOSED while d is the
    // slot's.
    predicate returns_ok(struct returned *head, struct shared *d) =
        head != CLOSED &&
        (head != \null ==> 1 <= returned_len(head) <= SIZE_MAX && returned_at(head, 0) == head &&
            \forall integer i; 0 <= i < returned_len(head) ==> node_ok(head, i, d));
*/

/*@ // A handle the table calls live: in range, its slot open under its generation.
    logic struct shared *drv(int64_t handle) = table[(uint32_t)handle].driver;
    predicate live(int64_t handle) =
        handle >= 0 && (uint32_t)handle < DRIVERS && drv(handle) != \null &&
        table[(uint32_t)handle].generation == handle / 0x100000000;
    // A live handle's return stack is a good list (returns_ok). Other threads build it
    // (ratev_buf_return), outside WP's sequential world, so each owner call takes it as given;
    // GenMC checks the pushes (returns.c).
    predicate returns_live(int64_t handle) = live(handle) ==> returns_ok(table[(uint32_t)handle].returns, drv(handle));
*/

// The calling thread's id, given on its first call.
/*@ requires ids_left;
    assigns thread_id, last_thread_id;
    ensures \result == thread_id && \result != 0;
*/
static uint64_t self(void) {
    if (!thread_id) thread_id = __atomic_add_fetch(&last_thread_id, 1, __ATOMIC_RELAXED);
    return thread_id;
}

// Trusted, not proved (docs/DRIVER_PROOFS.md): its work is free_returns', proved, which frees
// each id with free_lent; what is trusted is that this keeps table_ok, as it writes the slot's
// stack and d's tables alone, a frame over every other driver that Alt-Ergo can't follow in time.
// free_lent releases the held slot of a HELD buffer the OS let go of, and gives bytes back to
// the pool: a slot that still holds after is untouched.
/*@ requires table_ok && d != \null && d->slot < DRIVERS && table[d->slot].driver == d;
    requires returns_ok(table[d->slot].returns, d);
    assigns table[d->slot].returns, d->lent[0 .. d->lent_cap - 1], d->lent_free, d->held[0 .. d->held_cap - 1].bytes,
        d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
    ensures table_ok;
    // What its assigns leave, stated for its callers' provers.
    ensures SHARED_OK(d) && table[d->slot].driver == d && d->slot == \old(d->slot);
    ensures table[d->slot].generation == \old(table[d->slot].generation) && table[d->slot].owner == \old(table[d->slot].owner);
    ensures d->held == \old(d->held) && d->held_cap == \old(d->held_cap) && d->lent == \old(d->lent) && d->lent_cap == \old(d->lent_cap);
    ensures \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \old(d->held[i]);
    ensures table[d->slot].returns == then;
*/
static void take_returns(struct shared *d, struct returned *then);

/*@ requires table_ok && ids_left && returns_live(handle);
    assigns thread_id, last_thread_id, table[(uint32_t)handle].returns,
        table[(uint32_t)handle].driver->lent[0 .. RATEV_MAX_HELD - 1], table[(uint32_t)handle].driver->lent_free,
        table[(uint32_t)handle].driver->held[0 .. 2 * RATEV_MAX_HELD - 1].bytes,
        table[(uint32_t)handle].driver->spare[0 .. CLASSES * SPARES - 1],
        table[(uint32_t)handle].driver->spares[0 .. CLASSES - 1], table[(uint32_t)handle].driver->spare_bytes;
    ensures table_ok;
    ensures \result != \null ==> SHARED_OK(\result) && away(\result) && \result->slot == (uint32_t)handle;
    ensures live(handle) ==> SHARED_OK(drv(handle));
    // The returns it frees may free held slots; every other is as it was.
    ensures \result != \null ==> \old(live(handle)) && \result == \old(drv(handle)) &&
        \result->held == \old(drv(handle)->held) && \result->held_cap == \old(drv(handle)->held_cap) &&
        \result->lent == \old(drv(handle)->lent) && \result->lent_cap == \old(drv(handle)->lent_cap);
    ensures \result != \null ==> \forall integer i; 0 <= i < \result->held_cap && \result->held[i].bytes != \null ==>
        \result->held[i] == \old(drv(handle)->held[i]);
    ensures \result == \null || \result == table[(uint32_t)handle].driver;
    ensures \result != \null ==> handle >= 0 && (uint32_t)handle < DRIVERS && table[(uint32_t)handle].generation == handle / 0x100000000;
    ensures \result != \null ==> table[(uint32_t)handle].owner == thread_id;
    ensures \result != \null ==> table[(uint32_t)handle].returns == \null;
*/
struct shared *owned(int64_t handle) {
    if (handle < 0) return NULL;
    uint32_t slot = (uint32_t)handle, generation = (uint32_t)((uint64_t)handle / 0x100000000u);
    if (slot >= DRIVERS) return NULL;
    //@ assert slot_ok(slot);
    if (__atomic_load_n(&table[slot].owner, __ATOMIC_ACQUIRE) != self()) return NULL;
    if (table[slot].generation != generation) return NULL;
    struct shared *d = table[slot].driver;
    //@ assert d != \null && d->slot == slot;
    //@ assert away(d);
    //@ assert \separated(&table[slot], d) && \separated(&table[slot], d->held + (0 .. d->held_cap - 1));
    //@ assert returns_ok(table[slot].returns, d);
    take_returns(d, NULL);
    //@ assert table[slot].driver == d && table[slot].generation == generation && table[slot].owner == thread_id;
    return d;
}

// Whether `fd` is one the driver needs: an op or close on it would break wait or notify,
// or let notify write into whatever socket reuses the number.
/*@ requires \valid_read(d);
    assigns \nothing;
    ensures \result != 0 <==> fd == d->fds[0] || fd == d->fds[1];
*/
static int driver_fd(const struct shared *d, int fd) {
    return fd == d->fds[0] || fd == d->fds[1];
}

#ifdef __FRAMAC__
// libc as WP's Typed model can use it. The pool's malloc and free, which WP doesn't follow: a new
// block of `size` bytes is none of the driver's memory, and free takes a whole block of a class.
// And take's memcpy, whose libc contract is over char, a type the Typed model keeps apart from
// uint8_t.
/*@ requires \valid(dst + (0 .. n - 1)) && \valid_read(src + (0 .. n - 1)) && \separated(dst + (0 .. n - 1), src + (0 .. n - 1));
    assigns dst[0 .. n - 1];
    ensures \forall integer i; 0 <= i < n ==> dst[i] == \old(src[i]);
*/
void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n);
/*@ assigns \nothing;
    ensures \result == \null || (\offset(\result) == 0 && \block_length(\result) == size && buf_ok(d, \result, size));
*/
uint8_t *new_block(struct shared *d, size_t size);
/*@ requires \exists integer k; block(bytes, k);
    assigns \nothing;
*/
void free_block(uint8_t *bytes);
// And a driver's held and lent tables (held_slot's and lent_room's realloc).
/*@ requires \offset(held) == 0;
    assigns \nothing;
*/
void free_held(struct held *held);
/*@ requires \offset(lent) == 0;
    assigns \nothing;
*/
void free_lents(struct lent *lent);
// And a node of a return stack (ratev_buf_return's malloc).
/*@ requires \offset(r) == 0 && r != CLOSED;
    assigns \nothing;
*/
void free_node(struct returned *r);
#else
#define new_block(d, size) malloc(size)
#define free_block free
#define free_held free
#define free_lents free
#define free_node free
#define copy_bytes memcpy
#endif

#ifdef __FRAMAC__
// The backend's close: its fds and records, and the driver's struct, which common.c doesn't model.
/*@ requires \valid(d);
    assigns \nothing;
*/
void backend_close(struct shared *d);
// The backend's wake: a write to its own fd or port, which common.c doesn't model.
/*@ requires SHARED_OK(d);
    assigns \nothing;
    ensures \result <= 0;
*/
int backend_notify(struct shared *d);
// The backend's queue: its own records, which common.c doesn't model, and the op's `op` field
// and the OS's records in its head (uring's msghdr).
/*@ requires SHARED_OK(d) && \valid_read(op);
    assigns \nothing;
    ensures \result == 0 || \result == -RATEV_EBUSY || \result == -RATEV_ENOMEM;
*/
int backend_room(struct shared *d, const struct ratev_op *op);
/*@ requires SHARED_OK(d) && \valid_read(op);
    requires held != \null ==> \valid(held) && \valid(held->bytes + (0 .. held_size(*held) - 1));
    ensures SHARED_OK(d);
    behavior none:
        assumes held == \null;
        assigns \nothing;
    behavior some:
        assumes held != \null;
        assigns held->op, held->bytes[0 .. held_size(*held) - 1];
    complete behaviors;
    disjoint behaviors;
*/
void backend_queue(struct shared *d, const struct ratev_op *op, struct held *held);
// The last backend_wait's arguments and result, and backend_reap's room and result, and how many of
// each there were: what the wait family's contracts say of the calls it makes.
/*@ ghost
    uint32_t wait_min_complete, wait_min_usec;
    int64_t wait_max_ns;
    int wait_result, waits;
    size_t reap_cap;
    int reap_result, reaps;
*/
// The backend's wait and reap: its own records, the clock, the OS's writes into held bytes, and, by `reaped`, the
// slots it reaps. Left out, an assigns is Frama-C's default for a function without a body, what its pointers
// reach: the ghosts could then not change, against the ensures, and all after a call would prove.
#define HELD_BYTES(d) { (d)->held[i].bytes[j] | integer i, j; 0 <= i < (d)->held_cap && (d)->held[i].bytes != \null && 0 <= j < held_size((d)->held[i]) }
/*@ requires SHARED_OK(d);
    assigns d->idle_ns, d->held[0 .. d->held_cap - 1], HELD_BYTES(d), wait_min_complete, wait_min_usec, wait_max_ns, wait_result, waits;
    ensures SHARED_OK(d);
    ensures wait_min_complete == min_complete && wait_min_usec == min_usec && wait_max_ns == max_ns;
    ensures wait_result == \result && waits == \old(waits) + 1 && reaps == \old(reaps);
*/
int backend_wait(struct shared *d, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);
/*@ requires SHARED_OK(d);
    requires cap == 0 || \valid(out + (0 .. cap - 1));
    assigns d->held[0 .. d->held_cap - 1], HELD_BYTES(d), out[0 .. cap - 1], reap_cap, reap_result, reaps;
    ensures SHARED_OK(d);
    ensures 0 <= \result <= cap;
    ensures reap_cap == cap && reap_result == \result && reaps == \old(reaps) + 1;
    ensures waits == \old(waits) && wait_result == \old(wait_result) && wait_min_complete == \old(wait_min_complete) &&
        wait_min_usec == \old(wait_min_usec) && wait_max_ns == \old(wait_max_ns);
*/
int backend_reap(struct shared *d, struct ratev_done *out, size_t cap);
#endif

// Frees the spare buffers, the held data the OS let go of, and the tables, then the backend's
// part. Held buffers the OS may still use leak, though their list doesn't (CONTRACT.md §11).
// LENT buffers leak too: a binding may still hold their pointers.
/*@ requires SHARED_OK(d) && \offset(d->held) == 0 && \offset(d->lent) == 0;
    assigns \nothing;
*/
static void destroy(struct shared *d) {
    /*@ loop invariant 0 <= k <= CLASSES;
        loop assigns k;
        loop variant CLASSES - k; */
    for (unsigned k = 0; k < CLASSES; k++) {
        /*@ loop invariant 0 <= j <= d->spares[k];
            loop assigns j;
            loop variant d->spares[k] - j; */
        for (uint32_t j = 0; j < d->spares[k]; j++) {
            //@ assert spare_ok(d, k, k * SPARES + j);
            free_block(d->spare[k * SPARES + j]);
        }
    }
    // Reaped and not taken: no OS has the bytes, and no caller a pointer to them (a HELD lent
    // buffer's pointer must not be used), so they go, the lent ones' too: the entry's bytes,
    // which hold made the slot's.
    /*@ loop invariant 0 <= i <= d->held_cap;
        loop assigns i;
        loop variant d->held_cap - i; */
    for (size_t i = 0; i < d->held_cap; i++) {
        struct held *h = &d->held[i];
        if (h->bytes && h->phase == FREED) {
            //@ assert reaped: h->phase == FREED;
            //@ assert held_ok(d, i) && lent_linked(d, i);
            //@ assert h->lent != 0 ==> lent_ok(d, h->lent - 1);
            free_block(h->lent ? d->lent[h->lent - 1].bytes : h->bytes);
        }
    }
    free_lents(d->lent);
    free_held(d->held);
    backend_close(d);
}

#ifndef _WIN32
// In a forked child, under `table_lock`, taken before the fork so that the table is whole there.
// The child has none of its parent's drivers: their rings and queues are the parent's too, and an op
// of the child's would overwrite the parent's. Its copies of their fds are closed, and each handle is
// -EBADF, notify's as well; their memory leaks, as the OS may still write to it.
static void forked(void) {
    for (uint32_t slot = 0; slot < DRIVERS; slot++) {
        struct shared *d = table[slot].driver;
        if (!d) continue;
        mark_driver_fds(d, 0);
        // A kqueue, one fd given twice, isn't inherited: its number is another's by now, or none's.
        for (int i = 0; i < 2 && d->fds[0] != d->fds[1]; i++) close(d->fds[i]);
        // As close leaves it: the slot's next driver never lends an id that the parent has lent.
        lent_serials[slot] = d->lent_serial;
        table[slot].driver = NULL;
        __atomic_store_n(&table[slot].owner, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&table[slot].returns, CLOSED, __ATOMIC_RELEASE);
    }
    forget_closes();
    unlock_table();
}

// Under `table_lock`: sees to it, once, that a fork leaves the child with no driver.
static void watch_forks(void) {
    static int watching;
    if (!watching) watching = pthread_atfork(lock_table, unlock_table, forked) == 0;
}
#else
static void watch_forks(void) {}
#endif

// A driver whose fds no close under way names: one that lingers has freed its number already, and one of a
// number closed twice would close the driver's. So such a driver is opened again, with the numbers kept until then.
// And an open that fails is tried again, as one of the `closes` under way may have hit it halfway: each does once.
static struct shared *open_clear(uint32_t entries, int *err, uint32_t *closes) {
    struct shared *d = backend_open(entries, err);
    while (!d && *closes) --*closes, d = backend_open(entries, err);
    if (!d) return NULL;
    // Before destroy, which wants a sound driver: no free lent entry yet.
    d->lent_free = LENT_NONE;
    if (!is_closing(d->fds[0]) && !is_closing(d->fds[1])) return d;
    struct shared *clear = open_clear(entries, err, closes);
    destroy(d);
    return clear;
}

// Open and close make and drop the fds under `table_lock` with closes stopped, so ratev_close and a pushed
// CLOSE never see a driver's fd unmarked while it is the driver's.
int64_t ratev_driver_open(uint32_t entries) {
    int err = 0;
    lock_table();
    watch_forks();
    uint32_t closes = stop_closes();
    struct shared *d = open_clear(entries, &err, &closes);
    if (d && (d->fds[0] >= (int)DRIVER_FDS || d->fds[1] >= (int)DRIVER_FDS)) {
        destroy(d);
        d = NULL;
        err = -RATEV_EMFILE;
    }
    int64_t handle = d ? -RATEV_EMFILE : err;
    for (uint32_t slot = 0; d && slot < DRIVERS; slot++) {
        if (table[slot].driver) continue;
        mark_driver_fds(d, 1);
        d->slot = slot;
        d->lent_serial = lent_serials[slot];
        table[slot].driver = d;
        __atomic_store_n(&table[slot].returns, NULL, __ATOMIC_RELAXED);
        // 1 ..= INT32_MAX, so the handle stays non-negative.
        table[slot].generation = table[slot].generation % INT32_MAX + 1;
        __atomic_store_n(&table[slot].owner, self(), __ATOMIC_RELEASE);
        handle = (int64_t)((uint64_t)table[slot].generation << 32 | slot);
        break;
    }
    if (d && handle < 0) destroy(d);
    let_closes();
    unlock_table();
    return handle;
}

static __attribute__((cold, noinline)) void free_returns(struct shared *d, struct returned *then); // apart: every call looks for returns, few find any

// Close's drain: the owner goes first, so other threads give back no more, then the stack is
// drained and left CLOSED. Apart from shut for the proof: in a small context the prover sees that
// the slot's other fields stay.
/*@ requires SHARED_OK(d) && away(d) && table[d->slot].returns == \null;
    assigns table[d->slot].owner, table[d->slot].returns, d->lent[0 .. d->lent_cap - 1], d->lent_free,
        d->held[0 .. d->held_cap - 1].bytes, d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
    ensures SHARED_OK(d) && d->slot == \old(d->slot) && d->held == \old(d->held) && d->lent == \old(d->lent);
    ensures table[d->slot].returns == CLOSED;
    ensures table[d->slot].owner == 0;
    ensures table[d->slot].generation == \old(table[d->slot].generation);
*/
static void drain_closed(struct shared *d) {
    __atomic_store_n(&table[d->slot].owner, 0, __ATOMIC_RELEASE);
    // The store wrote the table alone.
    //@ assert d->slot == \at(d->slot, Pre) && d->held == \at(d->held, Pre) && d->lent == \at(d->lent, Pre);
    //@ assert d->held_cap == \at(d->held_cap, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    //@ assert d->lent_free == \at(d->lent_free, Pre) && d->lent_serial == \at(d->lent_serial, Pre);
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \at(d->lent[j], Pre);
    //@ assert \forall integer j; 0 <= j < CLASSES * SPARES ==> d->spare[j] == \at(d->spare[j], Pre);
    //@ assert \forall integer k; 0 <= k < CLASSES ==> d->spares[k] == \at(d->spares[k], Pre);
    //@ assert SHARED_OK(d) && away(d) && returns_ok(table[d->slot].returns, d);
    // What was given back up to now is freed; from now on a give-back sees CLOSED.
    free_returns(d, CLOSED);
}

// Close's work once the owner is known, under `table_lock`: the owner goes, the stack is drained
// and left CLOSED, the driver's fds leave the bitmap, d is freed, and the slot lets go of it.
// Apart from close for the proof: without the handle table's invariant in its goals they fit the
// prover.
/*@ requires SHARED_OK(d) && away(d) && table[d->slot].driver == d && table[d->slot].returns == \null;
    requires 0 <= d->fds[0] < DRIVER_FDS && 0 <= d->fds[1] < DRIVER_FDS && \offset(d->held) == 0 && \offset(d->lent) == 0;
    assigns table[d->slot], driver_fds[0 .. DRIVER_FDS / 64 - 1], lent_serials[d->slot],
        d->lent[0 .. d->lent_cap - 1], d->lent_free, d->held[0 .. d->held_cap - 1].bytes,
        d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
    ensures table[\old(d->slot)].owner == 0 && table[\old(d->slot)].driver == \null && table[\old(d->slot)].returns == CLOSED;
    ensures table[\old(d->slot)].generation == \old(table[d->slot].generation);
    ensures lent_serials[\old(d->slot)] == \old(d->lent_serial);
*/
static void shut(struct shared *d) {
    uint32_t slot = d->slot;
    lent_serials[slot] = d->lent_serial;
    drain_closed(d);
    mark_driver_fds(d, 0);
    destroy(d);
    table[slot].driver = NULL;
}

/*@ requires table_ok && ids_left && returns_live(handle);
    assigns thread_id, last_thread_id, table_lock, driver_fds[0 .. DRIVER_FDS / 64 - 1], lent_serials[(uint32_t)handle],
        table[(uint32_t)handle],
        table[(uint32_t)handle].driver->lent[0 .. RATEV_MAX_HELD - 1], table[(uint32_t)handle].driver->lent_free,
        table[(uint32_t)handle].driver->held[0 .. 2 * RATEV_MAX_HELD - 1].bytes,
        table[(uint32_t)handle].driver->spare[0 .. CLASSES * SPARES - 1],
        table[(uint32_t)handle].driver->spares[0 .. CLASSES - 1], table[(uint32_t)handle].driver->spare_bytes;
    ensures \result == 0 || \result == -RATEV_EBADF;
    ensures !\old(live(handle)) ==> \result == -RATEV_EBADF;
    ensures \result == 0 ==> slot_ok((uint32_t)handle);
    // Closed: the handle is dead, nothing gives back onto its stack any more, and the slot's next
    // driver lends on from this one's serial, so this one's ids miss its buffers.
    ensures \result == 0 ==> \old(live(handle)) && !live(handle) && table[(uint32_t)handle].owner == 0 &&
        table[(uint32_t)handle].returns == CLOSED && lent_serials[(uint32_t)handle] == \old(drv(handle)->lent_serial);
*/
int ratev_driver_close(int64_t handle) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    lock_table();
    //@ assert slot_ok((uint32_t)handle);
    stop_closes();
    await_closes(d->fds);
    shut(d);
    let_closes();
    unlock_table();
    return 0;
}


/*@ requires table_ok;
    assigns table_lock;
    ensures table_ok;
    ensures !live(handle) ==> \result == -RATEV_EBADF;
    ensures \result <= 0;
*/
int ratev_driver_notify(int64_t handle) {
    if (handle < 0) return -RATEV_EBADF;
    uint32_t slot = (uint32_t)handle, generation = (uint32_t)((uint64_t)handle / 0x100000000u);
    if (slot >= DRIVERS) return -RATEV_EBADF;
    lock_table();
    //@ assert slot_ok(slot);
    struct shared *d = table[slot].driver;
    int result = d && table[slot].generation == generation ? backend_notify(d) : -RATEV_EBADF;
    unlock_table();
    return result;
}

/*@ // One backend_wait with these arguments, whose result the caller sees; or -RATEV_EBADF, and none.
    predicate waited(integer result, integer before, integer min_complete, integer min_usec, integer max_ns) =
        (result == -RATEV_EBADF && waits == before) ||
        (waits == before + 1 && result == wait_result && wait_min_complete == min_complete && wait_min_usec == min_usec && wait_max_ns == max_ns);
*/
/*@ requires table_ok && ids_left && returns_live(handle);
    ensures !\old(live(handle)) ==> \result == -RATEV_EBADF && waits == \old(waits);
    ensures \let d = \old(drv(handle)); waits != \old(waits) ==> SHARED_OK(d);
    ensures waited(\result, \old(waits), min_complete, min_usec, max_ns);
*/
int ratev_driver_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct shared *d = owned(handle);
    return d ? backend_wait(d, min_complete, min_usec, max_ns) : -RATEV_EBADF;
}

/*@ requires table_ok && ids_left && returns_live(handle);
    ensures !\old(live(handle)) ==> \result == -RATEV_EBADF && waits == \old(waits);
    ensures waited(\result, \old(waits), min_complete, 0, -1);
*/
int ratev_driver_wait(int64_t handle, uint32_t min_complete) {
    return ratev_driver_wait_min(handle, min_complete, 0, -1);
}

/*@ requires table_ok && ids_left && returns_live(handle);
    requires cap == 0 || \valid(out + (0 .. cap - 1));
    ensures !\old(live(handle)) ==> \result == -RATEV_EBADF && reaps == \old(reaps);
    ensures \let d = \old(drv(handle)); reaps != \old(reaps) ==> SHARED_OK(d);
    ensures (\result == -RATEV_EBADF && reaps == \old(reaps)) || (reaps == \old(reaps) + 1 && \result == reap_result && reap_cap == cap);
    ensures \result <= cap;
*/
int ratev_driver_reap(int64_t handle, struct ratev_done *out, size_t cap) {
    struct shared *d = owned(handle);
    return d ? backend_reap(d, out, cap) : -RATEV_EBADF;
}

/*@ requires table_ok && ids_left && returns_live(handle);
    requires cap == 0 || \valid(out + (0 .. cap - 1));
    ensures !\old(live(handle)) ==> \result == -RATEV_EBADF && waits == \old(waits) && reaps == \old(reaps);
    ensures \let d = \old(drv(handle)); reaps != \old(reaps) ==> SHARED_OK(d);
    ensures \result <= cap;
    // One wait as asked, then one reap: what that reaped is the result, and never lost behind the
    // wait's error, which shows only with none.
    ensures (\result == -RATEV_EBADF && waits == \old(waits) && reaps == \old(reaps)) ||
        (waited(wait_result, \old(waits), min_complete, min_usec, max_ns) && waits == \old(waits) + 1 && reaps == \old(reaps) + 1 && reap_cap == cap &&
            \result == (reap_result > 0 ? reap_result : wait_result < 0 ? wait_result : 0));
*/
int ratev_driver_poll(int64_t handle, struct ratev_done *out, size_t cap, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    int waited = backend_wait(d, min_complete, min_usec, max_ns);
    // Also after an error: what is ready is reaped all the same, and frees the room an -EBUSY wants.
    int got = backend_reap(d, out, cap);
    return got || waited >= 0 ? got : waited;
}

/*@ requires SHARED_OK(d) && \valid(info) && \separated(info, d, d->held + (0 .. d->held_cap - 1), d->lent + (0 .. d->lent_cap - 1));
    assigns *info, d->timed, d->idle_ns;
    ensures SHARED_OK(d);
    ensures d->timed != 0;
    // The time blocked counts from the first call on, whatever stood there before.
    ensures d->idle_ns == (\old(d->timed) != 0 ? \old(d->idle_ns) : 0);
    ensures info->backend == d->backend && info->fallback == d->fallback && info->idle_ns == d->idle_ns;
*/
static void write_info(struct shared *d, struct ratev_info *info) {
    if (!d->timed) d->idle_ns = 0;
    d->timed = 1;
    *info = (struct ratev_info){d->backend, d->fallback, d->idle_ns};
    // Neither write reaches the tables: every slot and entry is as it was, so each stays well formed.
    //@ assert shape(d);
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \at(d->lent[j], Pre);
    //@ assert \forall integer j; 0 <= j < CLASSES * SPARES ==> d->spare[j] == \at(d->spare[j], Pre);
    //@ assert \forall integer j; 0 <= j < CLASSES ==> d->spares[j] == \at(d->spares[j], Pre);
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> held_ok(d, j);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> lent_ok(d, j);
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> lent_linked(d, j);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> held_linked(d, j);
    //@ assert free_head(d);
    //@ assert \forall integer k, j; 0 <= k < CLASSES && k * SPARES <= j < k * SPARES + d->spares[k] ==> spare_ok(d, k, j);
}

// The work is write_info's, apart for the proof: the handle table stays out of its goals.
/*@ requires table_ok && ids_left && returns_live(handle);
    requires info != \null && size >= sizeof(struct ratev_info) ==> \valid(info) && (live(handle) ==>
        \separated(info, drv(handle), drv(handle)->held + (0 .. drv(handle)->held_cap - 1), drv(handle)->lent + (0 .. drv(handle)->lent_cap - 1)));
    ensures \result == sizeof(struct ratev_info) || \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures !\old(live(handle)) ==> \result == -RATEV_EBADF;
    ensures \result == -RATEV_EINVAL ==> info == \null || size < sizeof(struct ratev_info);
    ensures \result > 0 ==> info != \null && size >= sizeof(struct ratev_info);
    ensures \let d = \old(drv(handle)); \result > 0 ==> SHARED_OK(d) && d->timed != 0;
    ensures \let d = \old(drv(handle)); \result > 0 ==> info->backend == d->backend && info->fallback == d->fallback && info->idle_ns == d->idle_ns;
*/
int ratev_driver_info(int64_t handle, struct ratev_info *info, size_t size) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    if (!info || size < sizeof *info) return -RATEV_EINVAL;
    write_info(d, info);
    return sizeof *info;
}

// The held slot for `user`, grown to fit, or NULL when memory is out. Apart from push for the
// proof: its contract is trusted (docs/DRIVER_PROOFS.md), as WP doesn't follow realloc.
/*@ requires SHARED_OK(d) && (uint32_t)user < RATEV_MAX_HELD;
    assigns d->held, d->held_cap;
    ensures SHARED_OK(d);
    ensures \result == \null || ((uint32_t)user < d->held_cap && \result == &d->held[(uint32_t)user]);
*/
HOT struct held *held_slot(struct shared *d, uint64_t user) {
    uint32_t index = (uint32_t)user;
    if (index >= d->held_cap) {
        size_t cap = d->held_cap ? d->held_cap : FIRST_CAP;
        while (cap <= index) cap *= 2;
        struct held *grown = realloc(d->held, cap * sizeof *grown);
        if (!grown) return NULL;
        memset(grown + d->held_cap, 0, (cap - d->held_cap) * sizeof *grown);
        d->held = grown;
        d->held_cap = cap;
    }
    return &d->held[index];
}


// A whole block of class k: a spare one, or a new one. NULL when memory is out.
/*@ requires SHARED_OK(d) && k < CLASSES;
    assigns d->spares[k], d->spare_bytes;
    ensures SHARED_OK(d);
    ensures \result == \null || (block(\result, k) && buf_ok(d, \result, 1 << (MIN_SHIFT + k)));
*/
static uint8_t *pooled(struct shared *d, unsigned k) {
    size_t size = (size_t)1 << (MIN_SHIFT + k);
    if (!d->spares[k]) return new_block(d, size);
    //@ assert spare_ok(d, k, k * SPARES + d->spares[k] - 1);
    d->spare_bytes -= size;
    uint8_t *bytes = d->spare[k * SPARES + --d->spares[k]];
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \at(d->lent[j], Pre);
    //@ assert free_head(d);
    return bytes;
}

// Gives back a block of class k: kept for reuse up to SPARES of the class and SPARE_BYTES in
// all, else freed.
/*@ requires SHARED_OK(d) && block(bytes, k) && buf_ok(d, bytes, 1 << (MIN_SHIFT + k));
    assigns d->spare[k * SPARES .. k * SPARES + SPARES - 1], d->spares[k], d->spare_bytes;
    ensures \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \old(d->lent[j]);
    ensures SHARED_OK(d);
*/
static void unpool(struct shared *d, uint8_t *bytes, unsigned k) {
    size_t size = (size_t)1 << (MIN_SHIFT + k);
    if (d->spares[k] == SPARES || d->spare_bytes + size > SPARE_BYTES) {
        free_block(bytes);
        return;
    }
    d->spare[k * SPARES + d->spares[k]++] = bytes;
    d->spare_bytes += size;
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \at(d->lent[j], Pre);
    //@ assert free_head(d);
    //@ assert spare_ok(d, k, k * SPARES + d->spares[k] - 1);
    /*@ assert \forall integer j; 0 <= j < CLASSES * SPARES && j != k * SPARES + d->spares[k] - 1 ==>
            d->spare[j] == \at(d->spare[j], Pre); */
    //@ assert \forall integer k_; 0 <= k_ < CLASSES && k_ != k ==> d->spares[k_] == \at(d->spares[k_], Pre);
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    //@ assert \forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + d->spares[k_] ==> spare_ok(d, k_, j_);
}

struct held *held_of(struct shared *d, uint64_t user) {
    uint32_t index = (uint32_t)user;
    return index < d->held_cap && d->held[index].bytes && d->held[index].user == user ? &d->held[index] : NULL;
}

// The id of entry `index` lent with `serial` (common.h).
// A lent id's fields, serial * 2^30 + slot * 2^20 + index, in arithmetic so WP reads them as the
// spec does; compilers emit the same shifts and masks.
#define ID_INDEX(id) ((id) % RATEV_MAX_HELD)
#define ID_SLOT(id) ((id) / RATEV_MAX_HELD % DRIVERS)
#define ID_SERIAL(id) ((id) / RATEV_MAX_HELD / DRIVERS)
#define LENT_ID(d, serial, index) (((uint64_t)(serial) * DRIVERS + (d)->slot) * RATEV_MAX_HELD + (index))

// The entry lent under `id` (LENT or HELD), or NULL for an id of no lent buffer of this driver.
/*@ // Id `id` names entry `id % 2^20` of driver d, lent under serial `id / 2^30`, on d's slot:
    // an id of another slot, an old serial or an unlent entry names nothing.
    predicate lends(struct shared *d, integer id) =
        id % RATEV_MAX_HELD < d->lent_cap && d->lent[id % RATEV_MAX_HELD].phase != UNLENT &&
        id / RATEV_MAX_HELD % DRIVERS == d->slot &&
        d->lent[id % RATEV_MAX_HELD].serial == id / RATEV_MAX_HELD / DRIVERS;
*/
/*@ requires SHARED_OK(d);
    assigns \nothing;
    ensures lends(d, id) ? \result == &d->lent[id % RATEV_MAX_HELD] : \result == \null;
*/
static struct lent *lent_of(struct shared *d, uint64_t id) {
    uint32_t index = (uint32_t)ID_INDEX(id);
    if (index >= d->lent_cap || ID_SLOT(id) != d->slot) return NULL;
    struct lent *l = &d->lent[index];
    return l->phase != UNLENT && l->serial == ID_SERIAL(id) ? l : NULL;
}

// A free lent entry, the table grown when none is left: 0, or -RATEV_ENOMEM when memory is out
// or the table is full. Trusted, not proved (docs/DRIVER_PROOFS.md), as WP doesn't follow
// realloc: a moved table is new memory, apart from all that was valid before.
/*@ requires SHARED_OK(d) && away(d);
    assigns d->lent, d->lent_cap, d->lent_free;
    ensures SHARED_OK(d) && away(d);
    ensures \result == 0 || \result == -RATEV_ENOMEM;
    ensures \result == 0 <==> d->lent_free != LENT_NONE;
    ensures d->lent_cap >= \old(d->lent_cap) && \forall integer i; 0 <= i < \old(d->lent_cap) ==> d->lent[i] == \old(d->lent[i]);
    ensures \forall uint64_t *p; \valid{Pre}(p) && \separated(p, \old(d->lent) + (0 .. \old(d->lent_cap) - 1)) ==>
        \separated(p, d->lent + (0 .. d->lent_cap - 1));
    ensures \forall uint8_t **p; \valid{Pre}(p) && \separated(p, \old(d->lent) + (0 .. \old(d->lent_cap) - 1)) ==>
        \separated(p, d->lent + (0 .. d->lent_cap - 1));
    ensures \forall uint8_t *p, integer n; \valid{Pre}(p + (0 .. n - 1)) && \separated(p + (0 .. n - 1), \old(d->lent) + (0 .. \old(d->lent_cap) - 1)) ==>
        \separated(p + (0 .. n - 1), d->lent + (0 .. d->lent_cap - 1));
*/
static int lent_room(struct shared *d) {
    if (d->lent_free != LENT_NONE) return 0;
    size_t cap = d->lent_cap ? 2 * d->lent_cap : FIRST_CAP;
    struct lent *grown = cap <= RATEV_MAX_HELD ? realloc(d->lent, cap * sizeof *grown) : NULL;
    if (!grown) return -RATEV_ENOMEM;
    for (size_t i = d->lent_cap; i < cap; i++) {
        grown[i] = (struct lent){.next = i + 1 < cap ? (uint32_t)i + 1 : LENT_NONE};
    }
    d->lent = grown;
    d->lent_free = (uint32_t)d->lent_cap;
    d->lent_cap = cap;
    return 0;
}

/*@ // The id of entry `index` lent under `serial` on handle slot `slot`: LENT_ID's value, whose
    // fields lends reads back by Euclid's division, once per field.
    logic integer lent_id(integer serial, integer slot, integer index) = (serial * DRIVERS + slot) * RATEV_MAX_HELD + index;
    lemma lent_id_index: \forall integer serial, slot, index; 1 <= serial <= LENT_SERIALS && 0 <= slot < DRIVERS && 0 <= index < RATEV_MAX_HELD ==>
        lent_id(serial, slot, index) <= UINT64_MAX && lent_id(serial, slot, index) % RATEV_MAX_HELD == index;
    lemma lent_id_high: \forall integer serial, slot, index; 1 <= serial <= LENT_SERIALS && 0 <= slot < DRIVERS && 0 <= index < RATEV_MAX_HELD ==>
        lent_id(serial, slot, index) / RATEV_MAX_HELD == serial * DRIVERS + slot;
    lemma euclid_slot: \forall integer q, r; q >= 0 && 0 <= r < DRIVERS ==> (q * DRIVERS + r) / DRIVERS == q && (q * DRIVERS + r) % DRIVERS == r;
*/
// Lends `bytes` of `size`, a block of class k, from the free list's head, which lent_room made
// sure of: UNLENT to LENT under the next serial. Its entry's index.
/*@ requires SHARED_OK(d) && d->lent_free != LENT_NONE;
    requires block(bytes, k) && buf_ok(d, bytes, 1 << (MIN_SHIFT + k)) && size <= 1 << (MIN_SHIFT + k) && size <= RATEV_MAX_DATA;
    assigns d->lent[d->lent_free], d->lent_free, d->lent_serial;
    ensures SHARED_OK(d);
    ensures \result == \old(d->lent_free) && \old(d->lent[d->lent_free].phase) == UNLENT;
    ensures d->lent_serial == \old(d->lent_serial) % LENT_SERIALS + 1;
    ensures \let l = d->lent[\result]; l.phase == LENT && l.bytes == bytes && l.size == size && l.serial == d->lent_serial;
    ensures lends(d, lent_id(d->lent_serial, d->slot, \result));
    ensures \forall integer j; 0 <= j < d->lent_cap && j != \result ==> d->lent[j] == \old(d->lent[j]);
    ensures d->held == \old(d->held) && d->held_cap == \old(d->held_cap) && d->lent == \old(d->lent) && d->lent_cap == \old(d->lent_cap);
    ensures \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \old(d->held[j]);
*/
static uint32_t lend(struct shared *d, uint8_t *bytes, size_t size, unsigned k) {
    uint32_t index = d->lent_free, next = d->lent[index].next;
    //@ assert lent_ok(d, index) && d->lent[index].phase == UNLENT;
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent != index + 1 && d->held[j].lent <= d->lent_cap; */
    d->lent_serial = d->lent_serial % LENT_SERIALS + 1;
    d->lent[index] = (struct lent){.bytes = bytes, .size = size, .serial = d->lent_serial, .class = k, .next = LENT_NONE, .phase = LENT};
    // The next entry is always UNLENT. Checked all the same: the proof rests on this check, as
    // no prover could keep an invariant over the whole list (docs/DRIVER_PROOFS.md).
    d->lent_free = next != LENT_NONE && d->lent[next].phase == UNLENT ? next : LENT_NONE;
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != index ==> d->lent[j] == \at(d->lent[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==>
            held_val(\at(d->held[j], Pre), j, d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> held_ok(d, j); */
    //@ assert lent_ok(d, index);
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != index ==>
            lent_val(\at(d->lent[j], Pre), d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> lent_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->lent[d->held[j].lent - 1] == \at(d->lent[d->held[j].lent - 1], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> lent_linked(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> held_linked(d, j); */
    /*@ assert \forall integer i_; 0 <= i_ < CLASSES * SPARES ==> d->spare[i_] == \at(d->spare[i_], Pre); */
    /*@ assert \forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + d->spares[k_] ==> spare_ok(d, k_, j_); */
    return index;
}

// Lent entry `index` from LENT or SENDING to `phase`, the other of them or the same, with `sends` pieces that send it.
/*@ requires SHARED_OK(d) && index < d->lent_cap;
    requires d->lent[index].phase == LENT || d->lent[index].phase == SENDING;
    requires phase == LENT || phase == SENDING;
    assigns d->lent[index].phase, d->lent[index].sends;
    ensures SHARED_OK(d);
    ensures d->lent[index].phase == phase && d->lent[index].sends == sends;
    ensures \forall integer j; 0 <= j < d->lent_cap && j != index ==> d->lent[j] == \old(d->lent[j]);
    ensures \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \old(d->held[j]);
*/
static void send_by(struct shared *d, uint32_t index, enum lent_phase phase, uint32_t sends) {
    //@ assert lent_ok(d, index);
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent != index + 1 && d->held[j].lent <= d->lent_cap; */
    d->lent[index].phase = phase;
    d->lent[index].sends = sends;
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != index ==> d->lent[j] == \at(d->lent[j], Pre); */
    //@ assert free_head(d);
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==>
            held_val(\at(d->held[j], Pre), j, d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> held_ok(d, j); */
    /*@ assert d->lent[index].serial == \at(d->lent[index].serial, Pre) && d->lent[index].size == \at(d->lent[index].size, Pre) &&
            d->lent[index].bytes == \at(d->lent[index].bytes, Pre) && d->lent[index].class == \at(d->lent[index].class, Pre); */
    //@ assert lent_ok(d, index);
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != index ==>
            lent_val(\at(d->lent[j], Pre), d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> lent_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->lent[d->held[j].lent - 1] == \at(d->lent[d->held[j].lent - 1], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> lent_linked(d, j); */
    /*@ assert \forall integer k; 0 <= k < d->lent_cap ==> held_linked(d, k); */
    /*@ assert \forall integer i_; 0 <= i_ < CLASSES * SPARES ==> d->spare[i_] == \at(d->spare[i_], Pre); */
    /*@ assert \forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + d->spares[k_] ==> spare_ok(d, k_, j_); */
}

// The entry of piece i of a held struct pieces. Apart for WP, which reads structs out of bytes in its Bytes model.
/*@ requires i < RATEV_MAX_PIECES && \valid_read(bytes + (0 .. PIECES_SIZE(0) - 1));
    assigns \nothing;
*/
static uint32_t entry_at(const uint8_t *bytes, uint32_t i) {
    return ((const struct pieces *)bytes)->entries[i];
}

// A SENDV's buffers, back to the caller: each once no SENDV sends it. `bytes`: a struct pieces of `count`.
// That each entry is SENDING is checked, though it always is: the proof rests on this check, as nothing in it
// says what held bytes name (`make scope` counts them).
/*@ requires SHARED_OK(d) && away(d) && count <= RATEV_MAX_PIECES && \valid_read(bytes + (0 .. PIECES_SIZE(0) - 1));
    assigns d->lent[0 .. d->lent_cap - 1].phase, d->lent[0 .. d->lent_cap - 1].sends;
    ensures SHARED_OK(d);
    // What its assigns leave, stated for take_held's prover.
    ensures d->held == \old(d->held) && d->held_cap == \old(d->held_cap) && d->lent == \old(d->lent) && d->lent_cap == \old(d->lent_cap) && d->slot == \old(d->slot);
    ensures table[d->slot].driver == \old(table[d->slot].driver) && table[d->slot].generation == \old(table[d->slot].generation);
    ensures \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \old(d->held[j]);
    ensures \forall integer j; 0 <= j < d->lent_cap && \old(d->lent[j].phase) != SENDING ==> d->lent[j] == \old(d->lent[j]);
*/
static __attribute__((noinline)) void give_back(struct shared *d, const uint8_t *bytes, uint32_t count) {
    /*@ loop invariant 0 <= i <= count;
        loop invariant SHARED_OK(d);
        loop invariant \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
        loop invariant \forall integer j; 0 <= j < d->lent_cap && \at(d->lent[j].phase, Pre) != SENDING ==> d->lent[j] == \at(d->lent[j], Pre);
        loop assigns i, d->lent[0 .. d->lent_cap - 1].phase, d->lent[0 .. d->lent_cap - 1].sends;
        loop variant count - i; */
    for (uint32_t i = 0; i < count; i++) {
        uint32_t index = entry_at(bytes, i);
        if (index >= d->lent_cap || d->lent[index].phase != SENDING) continue;
        uint32_t sends = d->lent[index].sends - 1;
        send_by(d, index, sends ? SENDING : LENT, sends);
    }
}

// Frees a held slot whose op the OS is done with: a lent buffer goes back to its caller
// (LENT); the driver's own bytes come back to the caller of release, in no table, for the pool
// or a new lent entry. NULL for a lent buffer.
/*@ requires SHARED_OK(d);
    requires (uint32_t)held->user < d->held_cap && held == &d->held[(uint32_t)held->user] && held->bytes != \null;
    assigns held->bytes, { d->lent[k].phase | integer k; held->lent != 0 && k == held->lent - 1 };
    ensures SHARED_OK(d);
    ensures held->bytes == \null;
    ensures \old(held->lent) != 0 ==> d->lent[\old(held->lent) - 1].phase == LENT && \result == \null;
    ensures \old(held->lent) == 0 ==> \result == \old(held->bytes) && block(\result, held->class) &&
        buf_ok(d, \result, 1 << (MIN_SHIFT + held->class)) && \old(held_size(*held)) <= \block_length(\result);
    ensures \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \old(d->held[i]);
    ensures \forall integer k; 0 <= k < d->lent_cap && k + 1 != \old(held->lent) ==> d->lent[k] == \old(d->lent[k]);
*/
HOT uint8_t *release(struct shared *d, struct held *held) {
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent <= d->lent_cap; */
    //@ assert held_ok(d, (uint32_t)held->user);
    //@ assert \separated(held, d) && \separated(held, d->lent + (0 .. d->lent_cap - 1));
    //@ assert held->lent != 0 ==> lent_ok(d, held->lent - 1);
    //@ assert held->lent != 0 ==> d->lent[held->lent - 1].phase == HELD && d->lent[held->lent - 1].user == held->user;
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent == held->lent && held->lent != 0 ==>
            j == (uint32_t)held->user; */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)held->user && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent != held->lent; */
    // The slot is freed first, so the pool takes the bytes back under the invariant.
    uint8_t *bytes = held->bytes;
    if (held->lent) d->lent[held->lent - 1].phase = LENT;
    held->bytes = NULL;
    /*@ assert \forall integer i_; 0 <= i_ < CLASSES * SPARES ==> d->spare[i_] == \at(d->spare[i_], Pre); */
    /*@ assert \forall integer k_; 0 <= k_ < CLASSES ==> d->spares[k_] == \at(d->spares[k_], Pre); */
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    /*@ assert \forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + d->spares[k_] ==> spare_ok(d, k_, j_); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)\at(held->user, Pre) ==> d->held[j] == \at(d->held[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != \at(held->lent, Pre) - 1 ==> d->lent[j] == \at(d->lent[j], Pre); */
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    //@ assert free_head(d);
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)\at(held->user, Pre) ==>
            held_val(\at(d->held[j], Pre), j, d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)\at(held->user, Pre) ==> held_ok(d, j); */
    //@ assert held_ok(d, (uint32_t)\at(held->user, Pre));
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> held_ok(d, j); */
    /*@ assert \at(held->lent, Pre) != 0 ==> d->lent[\at(held->lent, Pre) - 1].serial == \at(d->lent[\at(held->lent, Pre) - 1].serial, Pre) &&
            d->lent[\at(held->lent, Pre) - 1].size == \at(d->lent[\at(held->lent, Pre) - 1].size, Pre) &&
            d->lent[\at(held->lent, Pre) - 1].bytes == \at(d->lent[\at(held->lent, Pre) - 1].bytes, Pre); */
    /*@ assert \at(held->lent, Pre) != 0 ==>
            lent_val(d->lent[\at(held->lent, Pre) - 1], d, d->held, d->held_cap, d->lent, d->lent_cap); */
    //@ assert \at(held->lent, Pre) != 0 ==> lent_ok(d, \at(held->lent, Pre) - 1);
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != \at(held->lent, Pre) - 1 ==>
            lent_val(\at(d->lent[j], Pre), d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != \at(held->lent, Pre) - 1 ==> lent_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> lent_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)\at(held->user, Pre) && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            \at(d->held[j].bytes != \null && d->held[j].lent != 0, Pre) && d->held[j].lent == \at(d->held[j].lent, Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)\at(held->user, Pre) && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent != \at(held->lent, Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)\at(held->user, Pre) && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->lent[d->held[j].lent - 1] == \at(d->lent[d->held[j].lent - 1], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> lent_linked(d, j); */
    /*@ assert \forall integer k; 0 <= k < d->lent_cap && d->lent[k].phase == HELD ==>
            k != \at(held->lent, Pre) - 1 && d->lent[k] == \at(d->lent[k], Pre) &&
            (uint32_t)d->lent[k].user != (uint32_t)\at(held->user, Pre); */
    /*@ assert \forall integer k; 0 <= k < d->lent_cap ==> held_linked(d, k); */
    return held->lent ? NULL : bytes;
}

// The bytes an op's own OS call wrote: an output op's count, at most its buffer. The rest of
// a reused buffer holds an earlier op's.
/*@ logic integer arrived_of(struct held h) = h.output != 0 && h.result > 0 ? (h.result < h.len ? h.result : h.len) : 0;
*/
/*@ requires \valid_read(held);
    assigns \nothing;
    ensures \result <= held->len;
    ensures \result == arrived_of(*held);
*/
static size_t arrived(const struct held *held) {
    size_t n = held->output && held->result > 0 ? (size_t)held->result : 0;
    return n < held->len ? n : held->len;
}

// push's checks, one checker a rule, each 0 or the -RATEV_E* that refuses the op (CONTRACT.md,
// push), in the order push applies them. They read the op and the KINDS row of its opcode.

// axiom: no op touches the driver's own fds, and none closes any live driver's. An op that
// only reads another driver's fd steals a wake at worst, so the cheap own check does for
// those; closes take the full one. And no unknown opcode.
/*@ requires \valid_read(d) && \valid_read(op);
    assigns table_lock;
    ensures \result == 0 || \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures op->fd == d->fds[0] || op->fd == d->fds[1] ==> \result == -RATEV_EBADF;
    ensures \result == -RATEV_EINVAL <==> op->fd != d->fds[0] && op->fd != d->fds[1] && op->opcode >= RATEV_OPCODES;
    ensures \result == 0 ==> op->opcode < RATEV_OPCODES && op->fd != d->fds[0] && op->fd != d->fds[1];
    ensures \result == 0 && OPCODES[op->opcode].closes ==> !driver_owned(op->fd);
*/
static int check_opcode(const struct shared *d, const struct ratev_op *op) {
    if (driver_fd(d, op->fd)) return -RATEV_EBADF;
    if (op->opcode >= RATEV_OPCODES) return -RATEV_EINVAL;
    if (!OPCODES[op->opcode].closes) return 0;
    return any_driver_fd(op->fd) ? -RATEV_EBADF : 0;
}

/*@ predicate reserved(uint64_t user) = user == NOTIFY_USER || TAGGED(user) || (uint32_t)user == POLL_USER;
    // An op with data keys its held slot by its user's low 32 bits.
    predicate no_slot(uint64_t user) = user == 0 || (uint32_t)user >= RATEV_MAX_HELD;
*/
// axiom: the users the driver keeps for itself are no op's, and an op with data needs a user
// that keys a held slot (CONTRACT.md §7).
/*@ assigns \nothing;
    ensures \result == 0 || \result == -RATEV_EINVAL;
    ensures \result == -RATEV_EINVAL <==> reserved(user) || (way != NOWHERE && no_slot(user));
*/
static int check_user(uint64_t user, enum way way) {
    if (user == NOTIFY_USER || TAGGED(user) || (uint32_t)user == POLL_USER) return -RATEV_EINVAL;
    return way != NOWHERE && (user == 0 || (uint32_t)user >= RATEV_MAX_HELD) ? -RATEV_EINVAL : 0;
}

/*@ // The bytes op holds: a lent buffer's data_len; STATX's room; an output's op->len; an
    // input's payload, its data less the tail.
    logic integer op_len(struct ratev_op op, integer data_len, integer id) =
        \let k = KINDS[OPCODES[op.opcode].data];
        id != 0 ? data_len : k.room != 0 ? k.room : k.way == OUTWARD ? op.len : k.way == INWARD ? data_len - k.tail : 0;
    predicate len_ok(struct ratev_op op, uint8_t *data, integer data_len, integer id) =
        \let k = KINDS[OPCODES[op.opcode].data];
        (id == 0 || k.plain != 0) && data_len >= k.tail &&
        op_len(op, data_len, id) <= RATEV_MAX_DATA - OPCODES[op.opcode].head &&
        (k.exact == 0 || op_len(op, data_len, id) == k.exact) &&
        (id != 0 || k.way != INWARD || data_len == 0 || data != \null);
*/
// The op's held length, op_len, or -RATEV_EINVAL: a lent buffer for bytes it can't carry, data
// short of its tail, a payload past RATEV_MAX_DATA with its head or not of its exact length,
// input from NULL.
/*@ requires \valid_read(op) && op->opcode < RATEV_OPCODES;
    assigns \nothing;
    ensures \result == -RATEV_EINVAL || 0 <= \result <= RATEV_MAX_DATA - OPCODES[op->opcode].head;
    ensures \result >= 0 <==> len_ok(*op, data, data_len, id);
    ensures \result >= 0 ==> \result == op_len(*op, data_len, id);
*/
// Negated as int64_t: Frama-C types an enum constant as its enum's unsigned type, not int.
#define EINVAL64 (-(int64_t)RATEV_EINVAL)
HOT int64_t check_len(const struct ratev_op *op, const uint8_t *data, size_t data_len, uint64_t id) {
    uint32_t head = OPCODES[op->opcode].head;
    enum data kind = OPCODES[op->opcode].data;
    if ((id && !KINDS[kind].plain) || data_len < KINDS[kind].tail) return EINVAL64;
    size_t len = id ? data_len : KINDS[kind].room ? KINDS[kind].room : KINDS[kind].way == OUTWARD ? op->len : KINDS[kind].way == INWARD ? data_len - KINDS[kind].tail : 0;
    if (len > RATEV_MAX_DATA - head || (KINDS[kind].exact && len != KINDS[kind].exact)) return EINVAL64;
    return !id && KINDS[kind].way == INWARD && data_len && !data ? EINVAL64 : (int64_t)len;
}

/*@ predicate path_ok(uint8_t *path, integer len) =
        0 < len <= RATEV_FILE_PATH_MAX && path[len - 1] == 0 && (\forall integer i; 0 <= i < len - 1 ==> path[i] != 0);
*/
// axiom: OPENAT's path is the driver's own NUL-terminated bytes, so the OS reads no further:
// `len` bytes whose only NUL ends them, within RATEV_FILE_PATH_MAX.
/*@ requires len == 0 || \valid_read(path + (0 .. len - 1));
    assigns \nothing;
    ensures \result == 0 || \result == -RATEV_EINVAL;
    ensures \result == 0 <==> path_ok(path, len);
*/
static int check_path(const uint8_t *path, size_t len) {
    if (!len || len > RATEV_FILE_PATH_MAX) return -RATEV_EINVAL;
    size_t nul = 0;
    /*@ loop invariant 0 <= nul <= len && \forall integer i; 0 <= i < nul ==> path[i] != 0;
        loop assigns nul;
        loop variant len - nul; */
    while (nul < len && path[nul]) nul++;
    return nul == len - 1 ? 0 : -RATEV_EINVAL;
}

// 64 bits wide, so ~ keeps the high bits of a flag word in the check.
#define O_WRITES ((uint64_t)RATEV_O_WRITE | RATEV_O_APPEND)
#define O_MAKES ((uint64_t)RATEV_O_CREATE | RATEV_O_TRUNCATE | RATEV_O_EXCL)
/*@ predicate flags_ok(uint64_t flags) =
        (flags & (UINT64_MAX - (RATEV_O_READ | O_WRITES | O_MAKES))) == 0 && (flags & (RATEV_O_READ | O_WRITES)) != 0 &&
        ((flags & O_MAKES) == 0 || (flags & O_WRITES) != 0);
*/
// axiom: OPENAT's flags are known ones that read or write, making or cutting the file only
// with a write (ratev.h).
/*@ assigns \nothing;
    ensures \result == 0 || \result == -RATEV_EINVAL;
    ensures \result == 0 <==> flags_ok(flags);
*/
static int check_flags(uint64_t flags) {
    return !(flags & ~(RATEV_O_READ | O_WRITES | O_MAKES)) && (flags & (RATEV_O_READ | O_WRITES)) && (!(flags & O_MAKES) || (flags & O_WRITES))
               ? 0
               : -RATEV_EINVAL;
}

/*@ predicate addressed(enum data kind) = kind == IN_PEER || kind == IN_MSG || kind == IN_META;
*/
// An op's address as the OS's sockaddr in m's head, and SENDMSG's metadata as its control
// messages in m: the address and metadata are read out of `data` (after the payload, CONNECT's
// alone) into *dgram, and to_sockaddr and to_control check them. A SENDMSG to family NONE
// names no destination: addr_len 0. Ops without either get an empty head's lengths: a RECVFROM's
// sockaddr room, a RECVMSG's control room. WP checks it in its Bytes model: it reads structs out
// of bytes (docs/DRIVER_PROOFS.md).
/*@ requires kind <= KEY && \valid(m) && \valid(dgram) && \separated(m, dgram);
    requires kind == IN_PEER ==> \valid_read(data + (0 .. sizeof(struct ratev_addr) - 1));
    requires kind == IN_MSG ==> \valid_read(data + len + (0 .. sizeof(struct ratev_addr) - 1));
    requires kind == IN_META ==> \valid_read(data + len + (0 .. sizeof(struct ratev_dgram) - 1));
    requires addressed(kind) ==> \separated(data + (0 .. len + sizeof(struct ratev_dgram) - 1), m, dgram);
    assigns *m, *dgram;
    ensures \result == 0 || \result == -RATEV_EAFNOSUPPORT || \result == -RATEV_EINVAL || \result == -RATEV_EOPNOTSUPP;
    ensures \result == 0 ==> 0 <= m->head.addr_len <= 128 && m->control_len <= CONTROL;
    ensures \result == 0 && (kind == IN_PEER || kind == IN_MSG) ==> m->head.addr_len > 0;
    ensures addressed(kind) && (kind != IN_META || dgram->peer.family != RATEV_AF_NONE) &&
        (dgram->peer.family == RATEV_AF_NONE || dgram->peer.family > RATEV_AF_UNIX) ==> \result == -RATEV_EAFNOSUPPORT;
    ensures addressed(kind) && dgram->peer.family == RATEV_AF_UNIX && dgram->peer.len > UNIX_PATH ==> \result == -RATEV_EINVAL;
*/
HOT int check_addr(enum data kind, const uint8_t *data, size_t len, size_t payload, struct ratev_dgram *dgram, struct mhead *m) {
    m->head.addr_len = sizeof m->head.addr;
    m->control_len = CONTROL;
    if (kind == IN_PEER || kind == IN_MSG) memcpy(&dgram->peer, data + (kind == IN_MSG ? len : 0), sizeof dgram->peer);
    if (kind == IN_META) memcpy(dgram, data + len, sizeof *dgram);
    if (kind == IN_META && dgram->peer.family == RATEV_AF_NONE) m->head.addr_len = 0;
    int bad = 0;
    if (kind == IN_PEER || kind == IN_MSG || (kind == IN_META && m->head.addr_len)) bad = to_sockaddr(&dgram->peer, m->head.addr, &m->head.addr_len);
    if (!bad && kind == IN_META) bad = to_control(dgram, payload, m->control, &m->control_len);
    return bad;
}

// Writes op's held bytes: CONNECT's sockaddr alone; or the first `msg` bytes of the head, m's
// sockaddr (a RECVFROM's names no family until the OS writes one) and control messages (a
// RECVMSG's room for the OS's), then an input's payload unless it is in a lent buffer (data
// NULL). Apart from push for the proof: WP checks it in its Bytes model, as it writes structs
// into bytes (docs/DRIVER_PROOFS.md). memmove, as nothing tells the proof that the caller's data
// or push's m is no spare buffer of the driver's. m by pointer: by value it is 512 bytes copied
// for every op with data, which most need none of.
/*@ requires kind <= KEY && (msg == 0 || msg == sizeof(struct head) || msg == sizeof(struct mhead));
    requires \valid_read(m) && 0 <= m->head.addr_len <= 128 && m->control_len <= CONTROL;
    requires kind == IN_PEER ==> msg == 0 && 0 < len == m->head.addr_len;
    requires (msg != 0 ==> kind == IN_MSG || kind == OUT_MSG || kind == IN_META || kind == OUT_META);
    requires \valid(bytes + (0 .. msg + len - 1));
    requires data != \null && kind != IN_PEER ==> \valid_read(data + (0 .. len - 1));
    assigns bytes[0 .. msg + len - 1];
*/
HOT void fill(uint8_t *bytes, enum data kind, uint32_t msg, const struct mhead *m, const uint8_t *data, size_t len) {
    int input = kind == IN_MSG || kind == IN_META;
    int32_t addr_len = m->head.addr_len;
    uint32_t control_len = m->control_len;
    if (kind == IN_PEER) memmove(bytes, m->head.addr, len);
    if (msg) {
        struct head *h = (struct head *)bytes;
        if (input) memmove(h->addr, m->head.addr, (size_t)addr_len);
        else memset(h->addr, 0, 2);
        h->addr_len = addr_len;
    }
    if (msg == sizeof *m) {
        struct mhead *mh = (struct mhead *)bytes;
        mh->control_len = control_len;
        if (input) memmove(mh->control, m->control, control_len);
    }
    if (data && kind != IN_PEER && len) memmove(bytes + msg, data, len);
}

// Records op h.user's held bytes, h, in its free slot `held`, and its lent buffer, if any, as
// HELD: release undone, by the same steps. Apart from push for the proof, so push's own goals
// stay small.
/*@ requires SHARED_OK(d);
    requires (uint32_t)h.user < d->held_cap && held == &d->held[(uint32_t)h.user] && held->bytes == \null;
    requires h.bytes != \null && h.phase == IN_OS && h.opcode < RATEV_OPCODES && h.msg == OPCODES[h.opcode].head &&
        h.len <= RATEV_MAX_DATA && h.len + h.msg <= RATEV_MAX_DATA && h.lent <= d->lent_cap && gathers_len(h.opcode, h.len);
    requires h.lent == 0 ==> buf_ok(d, h.bytes, h.len + h.msg) && block(h.bytes, h.class) &&
        h.len + h.msg <= 1 << (MIN_SHIFT + h.class) && buf_ok(d, h.bytes, 1 << (MIN_SHIFT + h.class));
    requires h.lent != 0 ==> h.msg == 0 && buf_ok(d, h.bytes, h.len) && d->lent[h.lent - 1].phase == LENT;
    assigns *held, { d->lent[k].phase | integer k; h.lent != 0 && k == h.lent - 1 }, { d->lent[k].user | integer k; h.lent != 0 && k == h.lent - 1 };
    ensures SHARED_OK(d);
    ensures *held == h && holds(d, h.user);
*/
static void hold(struct shared *d, struct held *held, struct held h) {
    //@ assert h.lent != 0 ==> lent_ok(d, h.lent - 1);
    /*@ assert \forall integer k; 0 <= k < d->lent_cap && d->lent[k].phase == HELD ==>
            (uint32_t)d->lent[k].user != (uint32_t)h.user && k != h.lent - 1; */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent != h.lent && j != (uint32_t)h.user && d->held[j].lent <= d->lent_cap; */
    if (h.lent) {
        d->lent[h.lent - 1].phase = HELD;
        d->lent[h.lent - 1].user = h.user;
    }
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre); */
    *held = h;
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)h.user ==> d->held[j] == \at(d->held[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != h.lent - 1 ==> d->lent[j] == \at(d->lent[j], Pre); */
    //@ assert free_head(d);
    //@ assert held_ok(d, (uint32_t)h.user);
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)h.user ==>
            held_val(\at(d->held[j], Pre), j, d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> held_ok(d, j); */
    /*@ assert h.lent != 0 ==> d->lent[h.lent - 1].serial == \at(d->lent[h.lent - 1].serial, Pre) &&
            d->lent[h.lent - 1].size == \at(d->lent[h.lent - 1].size, Pre) && d->lent[h.lent - 1].bytes == \at(d->lent[h.lent - 1].bytes, Pre); */
    //@ assert h.lent != 0 ==> lent_ok(d, h.lent - 1);
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != h.lent - 1 ==>
            lent_val(\at(d->lent[j], Pre), d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> lent_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)h.user && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            \at(d->held[j].bytes != \null && d->held[j].lent != 0, Pre) && d->held[j].lent == \at(d->held[j].lent, Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)h.user && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent != h.lent && d->held[j].lent <= d->lent_cap; */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)h.user && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->lent[d->held[j].lent - 1] == \at(d->lent[d->held[j].lent - 1], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> lent_linked(d, j); */
    /*@ assert \forall integer k; 0 <= k < d->lent_cap ==> held_linked(d, k); */
    /*@ assert \forall integer i_; 0 <= i_ < CLASSES * SPARES ==> d->spare[i_] == \at(d->spare[i_], Pre); */
    /*@ assert \forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + d->spares[k_] ==> spare_ok(d, k_, j_); */
}

// 64 bits wide, as O_WRITES: what a POLL may ask for.
#define POLL_ASKS ((uint64_t)RATEV_POLL_READ | RATEV_POLL_WRITE | RATEV_POLL_PEER_HUP)
/*@ predicate opens_ok(struct ratev_op op, uint8_t *data, integer data_len) =
        OPCODES[op.opcode].data != IN_PATH || (path_ok(data, data_len) && flags_ok(op.len));
    // SHUTDOWN names the read half, the write half or both.
    predicate halves_ok(struct ratev_op op) = OPCODES[op.opcode].data != HOW || 1 <= op.len <= 3;
    // POLL asks for one event at least, and for none but READ, WRITE and PEER_HUP.
    predicate events_ok(struct ratev_op op) = OPCODES[op.opcode].data != EVENTS || (op.len != 0 && (op.len & (UINT64_MAX - POLL_ASKS)) == 0);
    // Op `user` holds bytes at .. at + len of lent buffer `id`.
    predicate lent_at(struct shared *d, uint64_t user, integer id, integer at, integer len) =
        \let h = d->held[(uint32_t)user];
        h.lent == id % RATEV_MAX_HELD + 1 && h.bytes == d->lent[id % RATEV_MAX_HELD].bytes + at && h.len == len &&
        at + len <= d->lent[id % RATEV_MAX_HELD].size;
*/
// Piece i of the ratev_pieces at `data`, which needn't be aligned. Apart for WP, as entry_at.
/*@ requires \valid(piece) && \valid_read(data + (i * sizeof(struct ratev_piece) .. (i + 1) * sizeof(struct ratev_piece) - 1));
    requires i < RATEV_MAX_PIECES && \separated(piece, data + (i * sizeof(struct ratev_piece) .. (i + 1) * sizeof(struct ratev_piece) - 1));
    assigns *piece;
*/
static void piece_at(const uint8_t *data, uint32_t i, struct ratev_piece *piece) {
    memcpy(piece, data + i * sizeof *piece, sizeof *piece);
}

// Writes piece i of a struct pieces of `count`: `len` bytes at `at`, of lent entry `entry`. Apart for WP, as entry_at.
/*@ requires i < count <= RATEV_MAX_PIECES && \valid(bytes + (0 .. PIECES_SIZE(count) - 1));
    assigns bytes[0 .. PIECES_SIZE(count) - 1];
*/
static void write_piece(uint8_t *bytes, uint32_t count, uint32_t i, uint32_t entry, uint8_t *at, size_t len) {
    struct pieces *p = (struct pieces *)bytes;
    p->count = count;
    p->entries[i] = entry;
    p->slices[i].bytes = (void *)at;
    p->slices[i].len = len;
}

// Makes a struct pieces, at `bytes`, of a SENDV's `count` ratev_pieces at `data`, and their buffers its: all of
// them, or on an error none. Apart, so that the other ops' push doesn't pay for it.
/*@ requires SHARED_OK(d) && 0 < count <= RATEV_MAX_PIECES;
    requires \valid_read(data + (0 .. count * sizeof(struct ratev_piece) - 1));
    requires buf_ok(d, bytes, PIECES_SIZE(count));
    assigns bytes[0 .. PIECES_SIZE(count) - 1], d->lent[0 .. d->lent_cap - 1].phase, d->lent[0 .. d->lent_cap - 1].sends;
    ensures SHARED_OK(d);
    ensures \result == 0 || \result == -RATEV_ENOENT || \result == -RATEV_EBUSY || \result == -RATEV_EINVAL;
    ensures \result != 0 ==> \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \old(d->lent[j]);
    // Only what is the caller's, or read by other sends already, becomes this op's to read.
    ensures \forall integer j; 0 <= j < d->lent_cap && \old(d->lent[j].phase) != LENT && \old(d->lent[j].phase) != SENDING ==> d->lent[j] == \old(d->lent[j]);
    ensures \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \old(d->held[j]);
*/
static __attribute__((noinline)) int gather(struct shared *d, const uint8_t *data, uint32_t count, uint8_t *bytes) {
    struct ratev_piece piece;
    uint32_t entries[RATEV_MAX_PIECES];
    uint64_t room = RATEV_MAX_DATA;
    /*@ loop invariant 0 <= i <= count;
        loop invariant room <= RATEV_MAX_DATA;
        loop invariant \forall integer j; 0 <= j < i ==> entries[j] < d->lent_cap &&
            (d->lent[entries[j]].phase == LENT || d->lent[entries[j]].phase == SENDING);
        loop assigns i, room, piece, entries[0 .. RATEV_MAX_PIECES - 1], bytes[0 .. PIECES_SIZE(count) - 1];
        loop variant count - i; */
    for (uint32_t i = 0; i < count; i++) {
        piece_at(data, i, &piece);
        struct lent *l = lent_of(d, piece.id);
        if (!l) return -RATEV_ENOENT;
        if (l->phase == HELD) return -RATEV_EBUSY;
        if (piece.at > l->size || piece.len > l->size - piece.at || piece.len > room) return -RATEV_EINVAL;
        //@ assert lent_ok(d, piece.id % RATEV_MAX_HELD);
        room -= piece.len;
        entries[i] = (uint32_t)ID_INDEX(piece.id);
        write_piece(bytes, count, i, entries[i], l->bytes + piece.at, piece.len);
    }
    /*@ loop invariant 0 <= i <= count;
        loop invariant SHARED_OK(d);
        loop invariant \forall integer j; 0 <= j < count ==> entries[j] < d->lent_cap &&
            (d->lent[entries[j]].phase == LENT || d->lent[entries[j]].phase == SENDING);
        loop invariant \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
        loop invariant \forall integer j; 0 <= j < d->lent_cap && \at(d->lent[j].phase, Pre) != LENT && \at(d->lent[j].phase, Pre) != SENDING ==>
            d->lent[j] == \at(d->lent[j], Pre);
        loop assigns i, d->lent[0 .. d->lent_cap - 1].phase, d->lent[0 .. d->lent_cap - 1].sends;
        loop variant count - i; */
    for (uint32_t i = 0; i < count; i++) {
        const struct lent *l = &d->lent[entries[i]];
        send_by(d, entries[i], SENDING, l->phase == SENDING ? l->sends + 1 : 1);
    }
    return 0;
}

// The op push checked, of held length `len` and head m, queued: its held slot, its lent buffer,
// the backend's room, then its held bytes. Apart from push for the proof, so that its goals and
// push's stay small. The op by pointer: a copy would reload the fd and opcode, which the caller
// has just stored apart, as one word, and wait for both stores (docs/IO_URING.md). Its user and
// opcode are read once, first: nothing tells the proof the op isn't in the driver's memory.
// Its assigns is left out: it writes a block pooled gives it, which the caller can't name.
/*@ requires SHARED_OK(d) && \valid_read(op) && \valid_read(m) && \separated(m, d);
    requires op->opcode < RATEV_OPCODES && OPCODES[op->opcode].gathers == 0 && len <= RATEV_MAX_DATA - OPCODES[op->opcode].head;
    requires KINDS[OPCODES[op->opcode].data].way != NOWHERE ==> !no_slot(op->user);
    requires id != 0 ==> KINDS[OPCODES[op->opcode].data].plain != 0 && data == \null;
    requires 0 <= m->head.addr_len <= 128 && m->control_len <= CONTROL;
    requires OPCODES[op->opcode].data == IN_PEER ==> m->head.addr_len > 0;
    requires data != \null && KINDS[OPCODES[op->opcode].data].way == INWARD && OPCODES[op->opcode].data != IN_PEER ==>
        \valid_read(data + (0 .. len - 1));
    ensures SHARED_OK(d);
    ensures \result == 0 || \result == -RATEV_EINVAL || \result == -RATEV_ENOMEM || \result == -RATEV_EEXIST ||
        \result == -RATEV_ENOENT || \result == -RATEV_EBUSY;
    ensures \result == 0 && \old(KINDS[OPCODES[op->opcode].data].way != NOWHERE) ==>
        holds(d, \old(op->user)) && d->held[(uint32_t)\old(op->user)].phase == IN_OS;
    ensures \result == 0 && id != 0 ==> lent_at(d, \old(op->user), id, at, len);
*/
static int enqueue(struct shared *d, const struct ratev_op *op, const uint8_t *data, size_t len, uint64_t id, size_t at, const struct mhead *m) {
    uint64_t user = op->user;
    uint32_t opcode = op->opcode;
    enum data kind = OPCODES[opcode].data;
    struct held *held = KINDS[kind].way != NOWHERE ? held_slot(d, user) : NULL;
    //@ assert SHARED_OK(d);
    if (KINDS[kind].way != NOWHERE && !held) return -RATEV_ENOMEM;
    if (held && held->bytes) return -RATEV_EEXIST;
    struct lent *lent = id ? lent_of(d, id) : NULL;
    if (id && !lent) return -RATEV_ENOENT;
    if (lent && lent->phase != LENT) return -RATEV_EBUSY;
    if (lent && (at > lent->size || len > lent->size - at)) return -RATEV_EINVAL;
    int room = backend_room(d, op);
    if (room) return room;
    if (held) {
        // CONNECT holds its sockaddr alone; a datagram op its head, then its payload.
        uint32_t msg = OPCODES[opcode].head;
        size_t size = kind == IN_PEER ? (size_t)m->head.addr_len : len;
        //@ assert KINDS[kind].plain != 0 ==> msg == 0 && KINDS[kind].room == 0 && kind != IN_PEER;
        unsigned k = class_of(size + msg);
        //@ assert lent != \null ==> lent_ok(d, id % RATEV_MAX_HELD) && msg == 0 && at + size <= lent->size;
        uint8_t *bytes = lent ? lent->bytes + at : pooled(d, k);
        //@ assert SHARED_OK(d);
        if (!bytes) return -RATEV_ENOMEM;
        //@ assert lent == \null ==> buf_ok(d, bytes, 1 << (MIN_SHIFT + k)) && size + msg <= 1 << (MIN_SHIFT + k);
        //@ assert buf_ok(d, bytes, size + msg);
        fill(bytes, kind, msg, m, lent || KINDS[kind].way != INWARD ? NULL : data, size);
        hold(d, held, (struct held){.user = user, .bytes = bytes, .len = size, .output = KINDS[kind].way == OUTWARD, .msg = msg,
                                    .lent = lent ? (uint32_t)ID_INDEX(id) + 1 : 0, .class = k, .opcode = opcode});
        //@ assert holds(d, user) && held->phase == IN_OS && \separated(held, held->bytes + (0 .. held_size(*held) - 1));
    }
    backend_queue(d, op, held);
    return 0;
}

// The op push_pieces checked, of `count` pieces at `data` and head m, queued: enqueue, for an op that gathers. Its assigns is
// left out as enqueue's is.
/*@ requires SHARED_OK(d) && \valid_read(op) && \valid_read(m) && \separated(m, d);
    requires op->opcode < RATEV_OPCODES && OPCODES[op->opcode].gathers != 0 && !no_slot(op->user);
    requires 0 < count <= RATEV_MAX_PIECES && \valid_read(data + (0 .. count * sizeof(struct ratev_piece) - 1));
    requires 0 <= m->head.addr_len <= 128 && m->control_len <= CONTROL;
    ensures SHARED_OK(d);
    ensures \result == 0 || \result == -RATEV_EINVAL || \result == -RATEV_ENOMEM || \result == -RATEV_EEXIST ||
        \result == -RATEV_ENOENT || \result == -RATEV_EBUSY;
    ensures \result == 0 ==> holds(d, \old(op->user)) && d->held[(uint32_t)\old(op->user)].phase == IN_OS;
*/
static int enqueue_pieces(struct shared *d, const struct ratev_op *op, const uint8_t *data, uint32_t count, const struct mhead *m) {
    uint64_t user = op->user;
    uint32_t opcode = op->opcode, msg = OPCODES[opcode].head;
    struct held *held = held_slot(d, user);
    //@ assert SHARED_OK(d);
    if (!held) return -RATEV_ENOMEM;
    if (held->bytes) return -RATEV_EEXIST;
    int bad = backend_room(d, op);
    if (bad) return bad;
    size_t size = PIECES_SIZE(count);
    unsigned k = class_of(size + msg);
    uint8_t *bytes = pooled(d, k);
    //@ assert SHARED_OK(d);
    if (!bytes) return -RATEV_ENOMEM;
    //@ assert buf_ok(d, bytes, 1 << (MIN_SHIFT + k)) && size + msg <= 1 << (MIN_SHIFT + k);
    fill(bytes, msg ? IN_META : NO_DATA, msg, m, NULL, 0);
    bad = gather(d, data, count, bytes + msg);
    //@ assert SHARED_OK(d);
    if (bad) {
        unpool(d, bytes, k);
        return bad;
    }
    hold(d, held, (struct held){.user = user, .bytes = bytes, .len = size, .msg = msg, .class = k, .opcode = opcode});
    //@ assert holds(d, user) && held->phase == IN_OS && \separated(held, held->bytes + (0 .. held_size(*held) - 1));
    backend_queue(d, op, held);
    return 0;
}

// push of an op that gathers: apart, so the others' path never asks about pieces. Errors in push's order.
/*@ requires SHARED_OK(d) && \valid_read(op) && op->opcode < RATEV_OPCODES && OPCODES[op->opcode].gathers != 0;
    requires data != \null ==> \valid_read(data + (0 .. data_len - 1));
    ensures SHARED_OK(d);
    ensures \result == 0 || \result == -RATEV_EINVAL || \result == -RATEV_EAFNOSUPPORT || \result == -RATEV_EOPNOTSUPP ||
        \result == -RATEV_ENOMEM || \result == -RATEV_EEXIST || \result == -RATEV_ENOENT || \result == -RATEV_EBUSY;
    ensures reserved(\old(op->user)) ==> \result == -RATEV_EINVAL;
    ensures no_slot(\old(op->user)) ==> \result == -RATEV_EINVAL || \result == -RATEV_EAFNOSUPPORT || \result == -RATEV_EOPNOTSUPP;
    ensures \old(!len_ok(*op, data, data_len, id)) ==> \result == -RATEV_EINVAL;
    // Never of a lent buffer (id): the list of pieces is the caller's.
    ensures \result == 0 ==> id == 0 && holds(d, \old(op->user)) && d->held[(uint32_t)\old(op->user)].phase == IN_OS;
*/
static __attribute__((noinline)) int push_pieces(struct shared *d, const struct ratev_op *op, const uint8_t *data, size_t data_len, uint64_t id) {
    int64_t len = check_len(op, data, data_len, id);
    if (len < 0) return (int)len;
    uint32_t count = (uint32_t)((size_t)len / sizeof(struct ratev_piece));
    if (!len || (size_t)len % sizeof(struct ratev_piece) || (size_t)len > RATEV_MAX_PIECES * sizeof(struct ratev_piece)) return -RATEV_EINVAL;
    int bad = check_user(op->user, NOWHERE);
    if (bad) return bad;
    //@ assert id == 0 && data != \null && len == count * sizeof(struct ratev_piece) && len <= data_len && 0 < count <= RATEV_MAX_PIECES;
    // What a segment divides: the pieces' bytes together. One past its buffer is gather's to refuse.
    struct ratev_piece piece;
    size_t payload = 0;
    /*@ loop invariant 0 <= i <= count;
        loop assigns i, payload, piece;
        loop variant count - i; */
    for (uint32_t i = 0; i < count; i++) {
        piece_at(data, i, &piece);
        payload += piece.len;
    }
    struct ratev_dgram dgram;
    struct mhead m;
    bad = check_addr(OPCODES[op->opcode].data == IN_PIECES_META ? IN_META : NO_DATA, data, (size_t)len, payload, &dgram, &m);
    if (!bad) bad = check_user(op->user, INWARD);
    return bad ? bad : enqueue_pieces(d, op, data, count, &m);
}

// push and push_buf_at: `id` 0 copies `data` in (or allocates for output); another id is a lent
// buffer, whose `data_len` bytes from `at` the op sends or receives into. Each check is a checker
// above, then enqueue acts.
/*@ requires SHARED_OK(d) && \valid_read(op);
    requires data != \null ==> \valid_read(data + (0 .. data_len - 1));
    requires id != 0 ==> data == \null;
    ensures SHARED_OK(d);
    ensures \result == 0 || \result == -RATEV_EBADF || \result == -RATEV_EINVAL || \result == -RATEV_EAFNOSUPPORT ||
        \result == -RATEV_EOPNOTSUPP || \result == -RATEV_ENOMEM || \result == -RATEV_EEXIST || \result == -RATEV_ENOENT ||
        \result == -RATEV_EBUSY;
    ensures \old(op->opcode) >= RATEV_OPCODES ==> \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures reserved(\old(op->user)) ==> \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures \old(op->opcode < RATEV_OPCODES && KINDS[OPCODES[op->opcode].data].way != NOWHERE && no_slot(op->user)) ==>
        \result == -RATEV_EBADF || \result == -RATEV_EINVAL || \result == -RATEV_EAFNOSUPPORT || \result == -RATEV_EOPNOTSUPP;
    ensures \old(op->opcode < RATEV_OPCODES && !len_ok(*op, data, data_len, id)) ==> \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures \old(op->opcode < RATEV_OPCODES && !opens_ok(*op, data, data_len)) ==> \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures \old(op->opcode < RATEV_OPCODES && !halves_ok(*op)) ==> \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures \old(op->opcode < RATEV_OPCODES && !events_ok(*op)) ==> \result == -RATEV_EBADF || \result == -RATEV_EINVAL;
    ensures \result == 0 ==> \old(op->opcode < RATEV_OPCODES && !reserved(op->user) && len_ok(*op, data, data_len, id) &&
        opens_ok(*op, data, data_len) && halves_ok(*op) && events_ok(*op) && !(KINDS[OPCODES[op->opcode].data].way != NOWHERE && no_slot(op->user)));
    ensures \result == 0 && \old(KINDS[OPCODES[op->opcode].data].way != NOWHERE) ==>
        holds(d, \old(op->user)) && d->held[(uint32_t)\old(op->user)].phase == IN_OS;
    // A lent op's bytes are the lent buffer's from `at`, none past its size.
    ensures \result == 0 && id != 0 ==> lent_at(d, \old(op->user), id, at, data_len);
*/
static int push(struct shared *d, const struct ratev_op *op, const uint8_t *data, size_t data_len, uint64_t id, size_t at) {
    int bad = check_opcode(d, op);
    if (bad) return bad;
    if (GATHERS(op->opcode)) return push_pieces(d, op, data, data_len, id);
    enum data kind = OPCODES[op->opcode].data;
    int64_t len = check_len(op, data, data_len, id);
    if (len < 0) return (int)len;
    if (kind == IN_PATH && (check_path(data, data_len) || check_flags(op->len))) return -RATEV_EINVAL;
    if (kind == HOW && (!op->len || op->len > (RATEV_SHUT_READ | RATEV_SHUT_WRITE))) return -RATEV_EINVAL;
    if (kind == EVENTS && (!op->len || (op->len & ~POLL_ASKS))) return -RATEV_EINVAL;
    // CONTRACT.md's order: the users the driver keeps before the address, an op with data's
    // user that keys no slot after it.
    bad = check_user(op->user, NOWHERE);
    if (bad) return bad;
    struct ratev_dgram dgram;
    struct mhead m;
    bad = check_addr(kind, data, (size_t)len, (size_t)len, &dgram, &m);
    if (!bad) bad = check_user(op->user, KINDS[kind].way);
    if (bad) return bad;
    //@ assert KINDS[kind].way == INWARD && kind != IN_PEER && id == 0 ==> KINDS[kind].room == 0 && len <= data_len;
    return enqueue(d, op, data, (size_t)len, id, at, &m);
}

int ratev_driver_push(int64_t handle, const struct ratev_op *op, const uint8_t *data, size_t data_len) {
    struct shared *d = owned(handle);
    return d ? push(d, op, data, data_len, 0, 0) : -RATEV_EBADF;
}

int ratev_driver_push_buf(int64_t handle, const struct ratev_op *op, uint64_t id, size_t len) {
    return ratev_driver_push_buf_at(handle, op, id, 0, len);
}

int ratev_driver_push_buf_at(int64_t handle, const struct ratev_op *op, uint64_t id, size_t at, size_t len) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    // Id 0 names no buffer: push would take it for "copy".
    return id ? push(d, op, NULL, len, id, at) : -RATEV_ENOENT;
}

struct held *reaped(struct shared *d, uint64_t user, int32_t result, uint32_t flags) {
    struct held *held = held_of(d, user);
    if (!held) return NULL;
    //@ assert held_ok(d, (uint32_t)user);
    let_go(held, result, flags | (ZC_COPIES && ZERO_COPY(held->opcode) ? RATEV_MSG_COPIED : 0));
    //@ assert held_ok(d, (uint32_t)user);
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)user ==> d->held[j] == \at(d->held[j], Pre); */
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)user ==>
            held_val(\at(d->held[j], Pre), j, d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && j != (uint32_t)user ==> held_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> held_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \at(d->lent[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==>
            lent_val(\at(d->lent[j], Pre), d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> lent_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==>
            d->held[j].bytes == \at(d->held[j].bytes, Pre) && d->held[j].user == \at(d->held[j].user, Pre) && d->held[j].lent == \at(d->held[j].lent, Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> lent_linked(d, j); */
    /*@ assert \forall integer k; 0 <= k < d->lent_cap ==> held_linked(d, k); */
    return held;
}

/*@ // Caller memory for a take of `user` on `handle`: outside the driver's struct, tables and
    // the process-wide ones, and outside the op's held bytes, which take copies from.
    predicate take_out(int64_t handle, uint64_t user, uint8_t *p, integer n) =
        live(handle) ==> caller(drv(handle), p, n) &&
            (holds(drv(handle), user) ==>
                \separated(p + (0 .. n - 1), drv(handle)->held[(uint32_t)user].bytes + (0 .. held_size(drv(handle)->held[(uint32_t)user]) - 1)));
    // The bytes a take of `user` on `handle` copies out, at most: min(out_len, arrived) of a reaped
    // op, none otherwise. The rest of a reused buffer holds an earlier op's, and stays put.
    logic integer took_of(struct shared *d, uint64_t user, integer out_len) =
        \let h = d->held[(uint32_t)user];
        holds(d, user) && h.phase == FREED ? (out_len < arrived_of(h) ? out_len : arrived_of(h)) : 0;
    logic integer took(int64_t handle, uint64_t user, integer out_len) = live(handle) ? took_of(drv(handle), user, out_len) : 0;
*/
/*@ requires table_ok && ids_left && returns_live(handle);
    requires out == \null || (\valid(out + (0 .. out_len - 1)) && take_out(handle, user, out, out_len));
    assigns out[0 .. out_len - 1], thread_id, last_thread_id,
        drv(handle)->held[0 .. 2 * RATEV_MAX_HELD - 1].bytes, drv(handle)->lent[0 .. RATEV_MAX_HELD - 1], drv(handle)->lent_free,
        drv(handle)->spare[0 .. CLASSES * SPARES - 1], drv(handle)->spares[0 .. CLASSES - 1], drv(handle)->spare_bytes,
        table[(uint32_t)handle].returns;
    ensures live(handle) ==> SHARED_OK(drv(handle));
    ensures !live(handle) ==> \result == -RATEV_EBADF;
    ensures \result >= 0 ==> \result <= out_len;
*/
int ratev_driver_take(int64_t handle, uint64_t user, uint8_t *out, size_t out_len) {
    return ratev_driver_take_msg(handle, user, out, out_len, NULL, 0);
}

// Writes op `held`'s struct ratev_msg to `msg`, if it has room and the op reports one.
// WP checks it in its byte-level model: it reads a head out of held bytes (the cast) and
// writes a struct ratev_msg into the caller's bytes (docs/DRIVER_PROOFS.md).
/*@ requires \valid_read(held) && held->opcode < RATEV_OPCODES;
    requires held->msg == OPCODES[held->opcode].head && \valid_read(held->bytes + (0 .. held->msg - 1));
    requires msg == \null || \valid((uint8_t *)msg + (0 .. msg_len - 1));
    requires msg == \null || \separated((uint8_t *)msg + (0 .. msg_len - 1), held);
    assigns ((uint8_t *)msg)[0 .. msg_len - 1];
*/
static void write_msg(const struct held *held, void *msg, size_t msg_len) {
    uint32_t size = OPCODES[held->opcode].reports;
    if (!msg || !size || msg_len < size) return;
    // Only of an op that succeeded: a reused head holds another op's sender. Only a RECVFROM
    // and a RECVMSG have a head, and name one; only a RECVMSG has control messages.
    struct head *head = held->output && held->msg ? (struct head *)held->bytes : NULL;
    struct ratev_dgram m = {0};
    if (held->result >= 0 && head) from_sockaddr(head->addr, head->addr_len, &m.peer);
    if (held->result >= 0) m.flags = held->flags & (RATEV_MSG_TRUNC | RATEV_MSG_COPIED);
    if (held->result >= 0 && head && held->msg == sizeof(struct mhead)) {
        const struct mhead *mh = (const struct mhead *)held->bytes;
        from_control(mh->control, mh->control_len, &m);
    }
    memcpy(msg, &m, size);
}

// Frees a taken op's slot: its buffers to the caller, its own bytes to the pool. Apart from take_held for the proof:
// the copies stay out of its goals.
/*@ requires SHARED_OK(d) && away(d) && d->slot < DRIVERS;
    requires (uint32_t)held->user < d->held_cap && held == &d->held[(uint32_t)held->user] && held->bytes != \null;
    assigns held->bytes, d->lent[0 .. d->lent_cap - 1].phase, d->lent[0 .. d->lent_cap - 1].sends,
        d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
    ensures SHARED_OK(d) && held->bytes == \null;
    // What its assigns leave, stated for take_held's prover.
    ensures d->slot == \old(d->slot) && d->held == \old(d->held) && d->held_cap == \old(d->held_cap);
    ensures table[d->slot].driver == \old(table[d->slot].driver) && table[d->slot].generation == \old(table[d->slot].generation);
*/
static void vacate(struct shared *d, struct held *held) {
    // Only a take's op gathers here: its bytes aren't plain, for take_buf, nor in a lent buffer, for ratev_buf_free.
    if (GATHERS(held->opcode)) give_back(d, held->bytes + held->msg, (uint32_t)((held->len - PIECES_SIZE(0)) / sizeof(struct slice)));
    //@ assert SHARED_OK(d) && *held == \at(*held, Pre);
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre) && d->slot == \at(d->slot, Pre);
    uint8_t *own = release(d, held);
    //@ assert SHARED_OK(d) && table[d->slot].driver == \at(table[d->slot].driver, Pre) && table[d->slot].generation == \at(table[d->slot].generation, Pre);
    if (own) unpool(d, own, held->class);
}

// take_msg's work once the owner is known: the op's arrived bytes, at most out_len, then its
// message, then its slot freed. Apart from take_msg for the proof, so the handle table isn't in
// its goals.
/*@ requires SHARED_OK(d) && away(d) && d->slot < DRIVERS;
    requires out == \null || (\valid(out + (0 .. out_len - 1)) && theirs(d, out, out_len));
    requires msg == \null || (\valid((uint8_t *)msg + (0 .. msg_len - 1)) && theirs(d, (uint8_t *)msg, msg_len));
    requires holds(d, user) ==> \let h = d->held[(uint32_t)user];
        (out == \null || \separated(out + (0 .. out_len - 1), h.bytes + (0 .. held_size(h) - 1))) &&
        (msg == \null || \separated((uint8_t *)msg + (0 .. msg_len - 1), h.bytes + (0 .. held_size(h) - 1)));
    assigns out[0 .. took_of(d, user, out_len) - 1], ((uint8_t *)msg)[0 .. msg_len - 1],
        { d->held[i].bytes | integer i; i == (uint32_t)user && i < d->held_cap },
        d->lent[0 .. d->lent_cap - 1].phase, d->lent[0 .. d->lent_cap - 1].sends,
        d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
    ensures SHARED_OK(d) && d->slot == \old(d->slot);
    ensures table[d->slot].driver == \old(table[d->slot].driver) && table[d->slot].generation == \old(table[d->slot].generation);
    ensures !\old(holds(d, user)) <==> \result == -RATEV_ENOENT;
    ensures \old(holds(d, user) && d->held[(uint32_t)user].phase != FREED) <==> \result == -RATEV_EBUSY;
    ensures \result >= 0 || \result == -RATEV_ENOENT || \result == -RATEV_EBUSY;
    ensures \result >= 0 ==> !holds(d, user);
    ensures \result >= 0 && out != \null ==> \result == \old(took_of(d, user, out_len));
    ensures \result >= 0 && out == \null ==> \result == 0;
    ensures \result >= 0 && out != \null && (msg == \null || \separated(out + (0 .. out_len - 1), (uint8_t *)msg + (0 .. msg_len - 1))) ==>
        \forall integer i; 0 <= i < \result ==> out[i] == \old(d->held[(uint32_t)user].bytes[d->held[(uint32_t)user].msg + i]);
*/
static int take_held(struct shared *d, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len) {
    struct held *held = held_of(d, user);
    if (!held) return -RATEV_ENOENT;
    if (held->phase != FREED) return -RATEV_EBUSY;
    //@ assert held_ok(d, (uint32_t)user) && \separated(held, d->held[(uint32_t)user].bytes + (0 .. held_size(*held) - 1));
    size_t n = out_len < arrived(held) ? out_len : arrived(held);
    if (n && out) copy_bytes(out, held->bytes + held->msg, n);
    /*@ assert copied: out != \null ==>
            \forall integer i; 0 <= i < n ==> out[i] == \at(d->held[(uint32_t)user].bytes[d->held[(uint32_t)user].msg + i], Pre); */
    write_msg(held, msg, msg_len);
    /*@ assert out != \null && (msg == \null || \separated(out + (0 .. out_len - 1), (uint8_t *)msg + (0 .. msg_len - 1))) ==>
            \forall integer i; 0 <= i < n ==> out[i] == \at(d->held[(uint32_t)user].bytes[d->held[(uint32_t)user].msg + i], Pre); */
    //@ assert \separated(&table[d->slot], d) && \separated(&table[d->slot], d->held + (0 .. d->held_cap - 1)) && \separated(&table[d->slot], d->lent + (0 .. d->lent_cap - 1));
    vacate(d, held);
    return out ? (int)n : 0;
}

/*@ requires table_ok && ids_left && returns_live(handle);
    requires out == \null || (\valid(out + (0 .. out_len - 1)) && take_out(handle, user, out, out_len));
    requires msg == \null || (\valid((uint8_t *)msg + (0 .. msg_len - 1)) && take_out(handle, user, (uint8_t *)msg, msg_len));
    assigns out[0 .. took(handle, user, out_len) - 1], ((uint8_t *)msg)[0 .. msg_len - 1], thread_id, last_thread_id,
        drv(handle)->held[0 .. 2 * RATEV_MAX_HELD - 1].bytes, drv(handle)->lent[0 .. RATEV_MAX_HELD - 1], drv(handle)->lent_free,
        drv(handle)->spare[0 .. CLASSES * SPARES - 1], drv(handle)->spares[0 .. CLASSES - 1], drv(handle)->spare_bytes,
        table[(uint32_t)handle].returns;
    ensures live(handle) ==> SHARED_OK(drv(handle));
    ensures !live(handle) ==> \result == -RATEV_EBADF;
    ensures \result >= 0 ==> \result <= out_len && (out == \null ==> \result == 0);
    ensures \result >= 0 || \result == -RATEV_EBADF || \result == -RATEV_ENOENT || \result == -RATEV_EBUSY;
    ensures live(handle) && !\old(holds(drv(handle), user)) && \result != -RATEV_EBADF ==> \result == -RATEV_ENOENT;
    ensures \result >= 0 ==> \old(drv(handle)->held[(uint32_t)user].phase) == FREED && !holds(drv(handle), user);
    ensures \result >= 0 && out != \null ==> \result == \old(took(handle, user, out_len));
    ensures \result >= 0 && out != \null && (msg == \null || \separated(out + (0 .. out_len - 1), (uint8_t *)msg + (0 .. msg_len - 1))) ==>
        \forall integer i; 0 <= i < \result ==> out[i] == \old(drv(handle)->held[(uint32_t)user].bytes[drv(handle)->held[(uint32_t)user].msg + i]);
*/
int ratev_driver_take_msg(int64_t handle, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    //@ assert \at(live(handle), Pre) && d == \at(drv(handle), Pre);
    /*@ assert d->held == \at(drv(handle)->held, Pre) && d->held_cap == \at(drv(handle)->held_cap, Pre) &&
            d->lent == \at(drv(handle)->lent, Pre) && d->lent_cap == \at(drv(handle)->lent_cap, Pre); */
    /*@ assert holds(d, user) ==> d->held[(uint32_t)user] == \at(drv(handle)->held[(uint32_t)user], Pre) &&
            \at(holds(drv(handle), user), Pre); */
    //@ assert \at(took(handle, user, out_len), Pre) == \at(took_of(drv(handle), user, out_len), Pre);
    /*@ assert holds(d, user) ==> d->held[(uint32_t)user].phase == \at(drv(handle)->held[(uint32_t)user].phase, Pre) &&
            arrived_of(d->held[(uint32_t)user]) == \at(arrived_of(drv(handle)->held[(uint32_t)user]), Pre); */
    //@ assert took_of(d, user, out_len) == \at(took(handle, user, out_len), Pre) || !holds(d, user);
    //@ check out != \null ==> theirs(d, out, out_len);
    //@ check msg != \null ==> theirs(d, (uint8_t *)msg, msg_len);
    // Where take_held writes, in this function's terms.
    //@ assert d->held_cap <= 2 * RATEV_MAX_HELD && d->lent_cap <= RATEV_MAX_HELD;
    //@ assert took_of(d, user, out_len) <= \at(took(handle, user, out_len), Pre);
    int n = take_held(d, user, out, out_len, msg, msg_len);
    //@ assert d == drv(handle) && live(handle);
    return n;
}

/*@ requires lent == \null || \valid_read(lent);
    assigns \nothing;
    ensures \result.ptr != \null;
    ensures lent != \null && lent->ptr != \null ? \result.ptr == lent->ptr && \result.len == lent->size : \result.len == 0;
*/
struct ratev_bytes ratev_buf_bytes(const struct ratev_lent *lent) {
    // A valid empty slice still has a non-null, aligned address.
    static uint8_t none[1];
    return lent && lent->ptr ? (struct ratev_bytes){lent->ptr, (size_t)lent->size} : (struct ratev_bytes){none, 0};
}

/*@ // The out-parameters of a lent buffer on driver d: an id, a pointer and a size (or NULL,
    // none: alloc's), apart from each other and from the driver's struct and tables.
    predicate buf_outs(struct shared *d, uint64_t *id, uint8_t **ptr, size_t *size) =
        \valid(id) && \valid(ptr) && \separated(id, ptr) &&
        \separated(id, d) && \separated(ptr, d) &&
        \separated(id, d->held + (0 .. d->held_cap - 1)) && \separated(ptr, d->held + (0 .. d->held_cap - 1)) &&
        \separated(id, d->lent + (0 .. d->lent_cap - 1)) && \separated(ptr, d->lent + (0 .. d->lent_cap - 1)) &&
        (size != \null ==> \valid(size) && \separated(id, size) && \separated(ptr, size) && \separated(size, d) &&
            \separated(size, d->held + (0 .. d->held_cap - 1)) && \separated(size, d->lent + (0 .. d->lent_cap - 1)));
*/
// Gives lent buffer `index` to the caller: its id to *id, its bytes to *ptr, and its size to
// *size unless NULL (alloc's caller knows it). Apart for the proof: a store into the caller's
// memory keeps the invariant only in a small context.
/*@ requires SHARED_OK(d) && index < d->lent_cap && d->lent[index].phase != UNLENT && buf_outs(d, id, ptr, size);
    assigns *id, *ptr, *size;
    ensures SHARED_OK(d);
    ensures *id == lent_id(d->lent[index].serial, d->slot, index) && lends(d, *id) && *ptr == d->lent[index].bytes;
    ensures size != \null ==> *size == d->lent[index].size;
    ensures d->held == \old(d->held) && d->held_cap == \old(d->held_cap) && d->lent == \old(d->lent) && d->lent_cap == \old(d->lent_cap) &&
        d->slot == \old(d->slot) && d->lent_serial == \old(d->lent_serial);
    ensures \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \old(d->held[j]);
    ensures \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \old(d->lent[j]);
*/
static void lend_out(struct shared *d, uint32_t index, uint64_t *id, uint8_t **ptr, size_t *size) {
    //@ assert lent_ok(d, index);
    *id = LENT_ID(d, d->lent[index].serial, index);
    *ptr = d->lent[index].bytes;
    if (size) *size = d->lent[index].size;
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \at(d->lent[j], Pre);
    //@ assert \forall integer i_; 0 <= i_ < CLASSES * SPARES ==> d->spare[i_] == \at(d->spare[i_], Pre);
    /*@ assert \forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + d->spares[k_] ==> spare_ok(d, k_, j_); */
    //@ assert *id == lent_id(d->lent[index].serial, d->slot, index);
    //@ assert *ptr == d->lent[index].bytes;
}

// UNLENT to LENT: a new buffer of `len` bytes, all the caller's, under a new id. Its assigns is
// left out: a grown lent table is new memory, which no clause can name before the call.
/*@ requires table_ok && ids_left && returns_live(handle);
    requires id != \null ==> \valid(id) && \separated(id, &table[0 .. DRIVERS - 1]) && \separated(id, drv(handle)) &&
        \separated(id, drv(handle)->held + (0 .. drv(handle)->held_cap - 1)) && \separated(id, drv(handle)->lent + (0 .. drv(handle)->lent_cap - 1));
    requires ptr != \null ==> \valid(ptr) && \separated(ptr, &table[0 .. DRIVERS - 1]) && \separated(ptr, drv(handle)) &&
        \separated(ptr, drv(handle)->held + (0 .. drv(handle)->held_cap - 1)) &&
        \separated(ptr, drv(handle)->lent + (0 .. drv(handle)->lent_cap - 1)) && \separated(id, ptr);
    ensures live(handle) ==> SHARED_OK(drv(handle));
    ensures !live(handle) ==> \result == -RATEV_EBADF;
    ensures \result == 0 || \result == -RATEV_EBADF || \result == -RATEV_EINVAL || \result == -RATEV_ENOMEM;
    ensures \result != -RATEV_EBADF && (len > RATEV_MAX_DATA || id == \null || ptr == \null) ==> \result == -RATEV_EINVAL;
    ensures \result == 0 ==> drv(handle)->lent_serial == \old(drv(handle)->lent_serial) % LENT_SERIALS + 1 &&
        lends(drv(handle), *id) && *id / RATEV_MAX_HELD / DRIVERS == drv(handle)->lent_serial;
    ensures \result == 0 ==> \let l = drv(handle)->lent[*id % RATEV_MAX_HELD]; l.phase == LENT && l.bytes == *ptr && l.size == len;
*/
int ratev_buf_alloc(int64_t handle, size_t len, uint64_t *id, uint8_t **ptr) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    //@ assert away(d) && d == drv(handle) && live(handle) && d->lent_serial == \at(drv(handle)->lent_serial, Pre);
    if (len > RATEV_MAX_DATA || !id || !ptr) return -RATEV_EINVAL;
    //@ assert \valid(id) && \separated(id, d->lent + (0 .. d->lent_cap - 1)) && \valid(ptr) && \separated(ptr, d->lent + (0 .. d->lent_cap - 1));
    if (lent_room(d)) {
        //@ assert d == drv(handle) && live(handle) && SHARED_OK(d);
        return -RATEV_ENOMEM;
    }
    //@ assert d == drv(handle) && live(handle) && d->lent_serial == \at(drv(handle)->lent_serial, Pre);
    //@ assert \separated(id, d->lent + (0 .. d->lent_cap - 1)) && \separated(ptr, d->lent + (0 .. d->lent_cap - 1));
    unsigned k = class_of(len);
    uint8_t *bytes = pooled(d, k);
    if (!bytes) return -RATEV_ENOMEM;
    //@ assert d == drv(handle) && live(handle) && away(d) && d->lent_free < d->lent_cap;
    //@ assert \separated(&table[(uint32_t)handle].driver, d->lent + d->lent_free) && \separated(&table[(uint32_t)handle].generation, d->lent + d->lent_free);
    uint32_t index = lend(d, bytes, len, k);
    //@ assert d->lent_serial == \at(drv(handle)->lent_serial, Pre) % LENT_SERIALS + 1;
    //@ assert d == drv(handle) && live(handle);
    //@ assert \separated(id, d->lent + (0 .. d->lent_cap - 1)) && \separated(ptr, d->lent + (0 .. d->lent_cap - 1));
    /*@ assert \separated(&table[(uint32_t)handle].driver, id) && \separated(&table[(uint32_t)handle].generation, id) &&
            \separated(&table[(uint32_t)handle].driver, ptr) && \separated(&table[(uint32_t)handle].generation, ptr); */
    lend_out(d, index, id, ptr, NULL);
    //@ assert d == drv(handle) && live(handle);
    //@ assert *id % RATEV_MAX_HELD == index && d->lent[index].phase == LENT && d->lent[index].bytes == *ptr && d->lent[index].size == len;
    return 0;
}

/*@ // Op `user`'s held bytes are plain, which a lent buffer may carry.
    predicate plain(struct shared *d, uint64_t user) = KINDS[OPCODES[d->held[(uint32_t)user].opcode].data].plain != 0;
*/
// take_buf_msg's work once the owner is known: a reaped op's bytes to the caller, LENT, and its
// slot freed. A lent buffer keeps its id; the driver's own bytes leave the slot before they enter
// the lent table under a new id, so no block is ever both. Apart for the proof, as take_held is.
// No assigns: a grown lent table is new memory, which no clause can name before the call.
/*@ requires SHARED_OK(d) && away(d) && d->slot < DRIVERS && size != \null && buf_outs(d, id, ptr, size);
    requires \separated(&table[0 .. DRIVERS - 1], id, ptr, size);
    requires msg == \null || (\valid((uint8_t *)msg + (0 .. msg_len - 1)) && theirs(d, (uint8_t *)msg, msg_len));
    ensures SHARED_OK(d) && away(d) && d->slot == \old(d->slot);
    ensures table[d->slot].driver == \old(table[d->slot].driver) && table[d->slot].generation == \old(table[d->slot].generation);
    ensures d->held == \old(d->held) && d->held_cap == \old(d->held_cap);
    ensures \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \old(d->held[i]);
    ensures \result >= 0 || \result == -RATEV_ENOENT || \result == -RATEV_EBUSY || \result == -RATEV_EINVAL || \result == -RATEV_ENOMEM;
    ensures !\old(holds(d, user)) <==> \result == -RATEV_ENOENT;
    ensures \old(holds(d, user) && d->held[(uint32_t)user].phase != FREED) <==> \result == -RATEV_EBUSY;
    ensures \old(holds(d, user) && d->held[(uint32_t)user].phase == FREED && !plain(d, user)) <==> \result == -RATEV_EINVAL;
    ensures \result == -RATEV_ENOMEM ==> \old(holds(d, user) && d->held[(uint32_t)user].lent == 0);
    ensures \result >= 0 ==> !holds(d, user) && \result == \old(arrived_of(d->held[(uint32_t)user])) && lends(d, *id) &&
        \let l = d->lent[*id % RATEV_MAX_HELD]; l.phase == LENT && l.bytes == *ptr && l.size == *size;
    ensures \result >= 0 && \old(d->held[(uint32_t)user].lent) != 0 ==>
        *id == \old(lent_id(d->lent[d->held[(uint32_t)user].lent - 1].serial, d->slot, d->held[(uint32_t)user].lent - 1));
    ensures \result >= 0 && \old(d->held[(uint32_t)user].lent) == 0 ==>
        *ptr == \old(d->held[(uint32_t)user].bytes) && *size == \old(d->held[(uint32_t)user].len) &&
        d->lent_serial == \old(d->lent_serial) % LENT_SERIALS + 1 && *id / RATEV_MAX_HELD / DRIVERS == d->lent_serial;
*/
static int take_buf_held(struct shared *d, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size, void *msg, size_t msg_len) {
    struct held *held = held_of(d, user);
    if (!held) return -RATEV_ENOENT;
    if (held->phase != FREED) return -RATEV_EBUSY;
    // Only plain bytes become a lent buffer: no head, no sockaddr, no time.
    if (!KINDS[OPCODES[held->opcode].data].plain) return -RATEV_EINVAL;
    //@ assert held_ok(d, (uint32_t)user) && held->msg == 0 && \separated(held, d->lent + (0 .. d->lent_cap - 1));
    if (!held->lent && lent_room(d)) return -RATEV_ENOMEM;
    //@ assert held == &d->held[(uint32_t)user] && holds(d, user) && *held == \at(d->held[(uint32_t)user], Pre);
    //@ assert buf_outs(d, id, ptr, size);
    //@ assert msg == \null || theirs(d, (uint8_t *)msg, msg_len);
    int n = (int)arrived(held);
    write_msg(held, msg, msg_len);
    //@ assert SHARED_OK(d) && buf_outs(d, id, ptr, size) && (held->lent == 0 ==> d->lent_free != LENT_NONE);
    //@ assert \separated(&table[d->slot], d) && \separated(&table[d->slot], d->held + (0 .. d->held_cap - 1)) && \separated(&table[d->slot], d->lent + (0 .. d->lent_cap - 1));
    uint8_t *own = release(d, held);
    uint32_t index = own ? lend(d, own, held->len, held->class) : held->lent - 1;
    //@ assert index < d->lent_cap && d->lent[index].phase == LENT && buf_outs(d, id, ptr, size);
    //@ assert table[d->slot].driver == \at(table[d->slot].driver, Pre) && table[d->slot].generation == \at(table[d->slot].generation, Pre);
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && away(d);
    //@ assert \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \at(d->held[i], Pre);
    lend_out(d, index, id, ptr, size);
    //@ assert *id % RATEV_MAX_HELD == index && !holds(d, user) && n == \at(arrived_of(d->held[(uint32_t)user]), Pre);
    return n;
}

/*@ requires table_ok && ids_left && returns_live(handle);
    requires id != \null && ptr != \null && size != \null ==>
        \separated(&table[0 .. DRIVERS - 1], id, ptr, size) && (live(handle) ==> buf_outs(drv(handle), id, ptr, size));
    ensures live(handle) ==> SHARED_OK(drv(handle));
    ensures !live(handle) ==> \result == -RATEV_EBADF;
    ensures \result >= 0 || \result == -RATEV_EBADF || \result == -RATEV_EINVAL || \result == -RATEV_ENOENT ||
        \result == -RATEV_EBUSY || \result == -RATEV_ENOMEM;
    ensures \result != -RATEV_EBADF && (id == \null || ptr == \null || size == \null) ==> \result == -RATEV_EINVAL;
*/
int ratev_driver_take_buf(int64_t handle, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size) {
    return ratev_driver_take_buf_msg(handle, user, id, ptr, size, NULL, 0);
}

/*@ requires table_ok && ids_left && returns_live(handle);
    requires id != \null && ptr != \null && size != \null ==>
        \separated(&table[0 .. DRIVERS - 1], id, ptr, size) && (live(handle) ==> buf_outs(drv(handle), id, ptr, size));
    requires msg != \null ==> \valid((uint8_t *)msg + (0 .. msg_len - 1)) && (live(handle) ==> theirs(drv(handle), (uint8_t *)msg, msg_len));
    ensures live(handle) ==> SHARED_OK(drv(handle));
    ensures !live(handle) ==> \result == -RATEV_EBADF;
    ensures \result >= 0 || \result == -RATEV_EBADF || \result == -RATEV_EINVAL || \result == -RATEV_ENOENT ||
        \result == -RATEV_EBUSY || \result == -RATEV_ENOMEM;
    ensures \result != -RATEV_EBADF && (id == \null || ptr == \null || size == \null) ==> \result == -RATEV_EINVAL;
    ensures live(handle) && !\old(holds(drv(handle), user)) && \result != -RATEV_EBADF && id != \null && ptr != \null && size != \null ==>
        \result == -RATEV_ENOENT;
    ensures \result == -RATEV_EBUSY ==> \old(holds(drv(handle), user) && drv(handle)->held[(uint32_t)user].phase != FREED);
    ensures \result == -RATEV_EINVAL && id != \null && ptr != \null && size != \null ==>
        \old(holds(drv(handle), user) && drv(handle)->held[(uint32_t)user].phase == FREED && !plain(drv(handle), user));
    ensures \result == -RATEV_ENOMEM ==> \old(holds(drv(handle), user) && drv(handle)->held[(uint32_t)user].lent == 0);
    ensures \result >= 0 ==> \old(drv(handle)->held[(uint32_t)user].phase) == FREED && !holds(drv(handle), user) &&
        \result == \old(arrived_of(drv(handle)->held[(uint32_t)user])) && lends(drv(handle), *id) &&
        \let l = drv(handle)->lent[*id % RATEV_MAX_HELD]; l.phase == LENT && l.bytes == *ptr && l.size == *size;
    ensures \result >= 0 && \old(drv(handle)->held[(uint32_t)user].lent) == 0 ==>
        *ptr == \old(drv(handle)->held[(uint32_t)user].bytes) && *size == \old(drv(handle)->held[(uint32_t)user].len) &&
        drv(handle)->lent_serial == \old(drv(handle)->lent_serial) % LENT_SERIALS + 1 && *id / RATEV_MAX_HELD / DRIVERS == drv(handle)->lent_serial;
*/
int ratev_driver_take_buf_msg(int64_t handle, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size, void *msg, size_t msg_len) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    if (!id || !ptr || !size) return -RATEV_EINVAL;
    //@ assert away(d) && d == \at(drv(handle), Pre) && \at(live(handle), Pre) && d->lent_serial == \at(drv(handle)->lent_serial, Pre);
    /*@ assert holds(d, user) ==> d->held[(uint32_t)user] == \at(drv(handle)->held[(uint32_t)user], Pre) &&
            \at(holds(drv(handle), user), Pre); */
    int n = take_buf_held(d, user, id, ptr, size, msg, msg_len);
    //@ assert d == drv(handle) && live(handle);
    return n;
}

// Puts LENT entry `index` back on the free list, UNLENT: lend undone.
/*@ requires SHARED_OK(d) && index < d->lent_cap && d->lent[index].phase == LENT;
    assigns d->lent[index], d->lent_free;
    ensures SHARED_OK(d);
    ensures d->lent[index].phase == UNLENT && d->lent_free == index;
    ensures \forall integer j; 0 <= j < d->lent_cap && j != index ==> d->lent[j] == \old(d->lent[j]);
    ensures \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \old(d->held[j]);
*/
static void unlend(struct shared *d, uint32_t index) {
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->held[j].lent != index + 1 && d->held[j].lent <= d->lent_cap; */
    d->lent[index] = (struct lent){.next = d->lent_free, .phase = UNLENT};
    d->lent_free = index;
    //@ assert d->held == \at(d->held, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->lent_cap == \at(d->lent_cap, Pre);
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != index ==> d->lent[j] == \at(d->lent[j], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==>
            held_val(\at(d->held[j], Pre), j, d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> held_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap && j != index ==>
            lent_val(\at(d->lent[j], Pre), d, d->held, d->held_cap, d->lent, d->lent_cap); */
    /*@ assert \forall integer j; 0 <= j < d->lent_cap ==> lent_ok(d, j); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null && d->held[j].lent != 0 ==>
            d->lent[d->held[j].lent - 1] == \at(d->lent[d->held[j].lent - 1], Pre); */
    /*@ assert \forall integer j; 0 <= j < d->held_cap ==> lent_linked(d, j); */
    /*@ assert \forall integer k; 0 <= k < d->lent_cap ==> held_linked(d, k); */
    /*@ assert \forall integer i_; 0 <= i_ < CLASSES * SPARES ==> d->spare[i_] == \at(d->spare[i_], Pre); */
    /*@ assert \forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + d->spares[k_] ==> spare_ok(d, k_, j_); */
}

/*@ // Lent buffer `id` is HELD by an op the OS still has, or read by the sends that gather it: freeing it would pull
    // bytes from under the OS.
    predicate busy(struct shared *d, uint64_t id) =
        \let l = d->lent[id % RATEV_MAX_HELD];
        l.phase == SENDING || (l.phase == HELD && d->held[(uint32_t)l.user].phase != FREED);
*/
// ratev_buf_free's work once the owner is known: 0, -ENOENT or -EBUSY. A LENT buffer goes back to
// the pool and its entry to the free list; a HELD one too once the OS let go of it, its held slot
// first.
/*@ requires SHARED_OK(d) && away(d) && d->slot < DRIVERS;
    assigns d->lent[0 .. d->lent_cap - 1], d->lent_free, d->held[0 .. d->held_cap - 1].bytes,
        d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
    ensures SHARED_OK(d) && d->slot == \old(d->slot);
    ensures d->held == \old(d->held) && d->lent == \old(d->lent) && d->held_cap == \old(d->held_cap) && d->lent_cap == \old(d->lent_cap);
    ensures table[d->slot].driver == \old(table[d->slot].driver) && table[d->slot].generation == \old(table[d->slot].generation);
    ensures table[d->slot].returns == \old(table[d->slot].returns);
    ensures \result == 0 || \result == -RATEV_ENOENT || \result == -RATEV_EBUSY;
    ensures \result == -RATEV_ENOENT ==> !lends(d, id);
    ensures \result == -RATEV_EBUSY ==> lends(d, id) && busy(d, id);
    ensures !\old(lends(d, id)) <==> \result == -RATEV_ENOENT;
    ensures \old(lends(d, id) && busy(d, id)) <==> \result == -RATEV_EBUSY;
    ensures \result == 0 ==> d->lent[id % RATEV_MAX_HELD].phase == UNLENT && d->lent_free == id % RATEV_MAX_HELD;
    ensures \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \old(d->held[i]);
    // Only the freed entry changes; on an error, none. So no id becomes lent, and a buffer the OS
    // has stays so.
    ensures \forall integer k; 0 <= k < d->lent_cap && (k != id % RATEV_MAX_HELD || \result != 0) ==> d->lent[k] == \old(d->lent[k]);
    ensures \forall integer k; 0 <= k < d->lent_cap && d->lent[k].phase != UNLENT ==> d->lent[k] == \old(d->lent[k]);
    ensures \forall integer k; 0 <= k < d->lent_cap && \old(d->lent[k].phase == HELD && d->held[(uint32_t)d->lent[k].user].phase != FREED) ==>
        d->lent[k] == \old(d->lent[k]) && d->held[(uint32_t)d->lent[k].user].phase == \old(d->held[(uint32_t)d->lent[k].user].phase);
    ensures \forall integer k; 0 <= k < d->lent_cap && \old(d->lent[k].phase) == SENDING ==> d->lent[k] == \old(d->lent[k]);
*/
static int free_lent(struct shared *d, uint64_t id) {
    struct lent *lent = lent_of(d, id);
    if (!lent) return -RATEV_ENOENT;
    uint32_t index = (uint32_t)ID_INDEX(id);
    // A HELD buffer is free to go only once the OS let go of it: its held slot goes with it.
    //@ assert lent_ok(d, index) && held_linked(d, index);
    struct held *held = lent->phase == HELD ? held_of(d, lent->user) : NULL;
    if (lent->phase == SENDING || (held && held->phase != FREED)) return -RATEV_EBUSY;
    //@ assert held != \null ==> held->lent == index + 1;
    if (held) release(d, held);
    //@ assert \forall integer k; 0 <= k < d->lent_cap && k != index ==> d->lent[k] == \at(d->lent[k], Pre);
    //@ assert \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \at(d->held[i], Pre);
    //@ assert away(d) && d->slot == \at(d->slot, Pre) && table[d->slot].driver == \at(table[d->slot].driver, Pre) && table[d->slot].generation == \at(table[d->slot].generation, Pre) && table[d->slot].returns == \at(table[d->slot].returns, Pre);
    //@ assert lent->phase == LENT && lent_ok(d, index);
    uint8_t *bytes = lent->bytes;
    unsigned k = lent->class;
    unlend(d, index);
    //@ assert \forall integer k; 0 <= k < d->lent_cap && k != index ==> d->lent[k] == \at(d->lent[k], Pre);
    //@ assert \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \at(d->held[i], Pre);
    //@ assert away(d) && d->slot == \at(d->slot, Pre) && table[d->slot].driver == \at(table[d->slot].driver, Pre) && table[d->slot].generation == \at(table[d->slot].generation, Pre) && table[d->slot].returns == \at(table[d->slot].returns, Pre);
    unpool(d, bytes, k);
    //@ assert \forall integer k; 0 <= k < d->lent_cap && k != index ==> d->lent[k] == \at(d->lent[k], Pre);
    //@ assert d->slot == \at(d->slot, Pre) && table[d->slot].driver == \at(table[d->slot].driver, Pre) && table[d->slot].generation == \at(table[d->slot].generation, Pre) && table[d->slot].returns == \at(table[d->slot].returns, Pre);
    //@ assert \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \at(d->held[i], Pre);
    // Freed, so it was no buffer the OS has; every other entry and the held slot of each HELD one
    // are as they were.
    //@ assert d->lent[index].phase == UNLENT && !\at(busy(d, id), Pre);
    /*@ assert \forall integer k; 0 <= k < d->lent_cap && k != index && \at(d->lent[k].phase, Pre) == HELD ==>
            d->held[(uint32_t)d->lent[k].user] == \at(d->held[(uint32_t)d->lent[k].user], Pre); */
    //@ assert d->lent_cap == \at(d->lent_cap, Pre) && d->held_cap == \at(d->held_cap, Pre) && d->lent == \at(d->lent, Pre) && d->held == \at(d->held, Pre);
    //@ assert \forall integer k; 0 <= k < d->lent_cap && d->lent[k].phase != UNLENT ==> d->lent[k] == \at(d->lent[k], Pre);
    /*@ assert \forall integer k; 0 <= k < d->lent_cap && \at(d->lent[k].phase == HELD && d->held[(uint32_t)d->lent[k].user].phase != FREED, Pre) ==>
            d->lent[k] == \at(d->lent[k], Pre) && d->held[(uint32_t)d->lent[k].user].phase == \at(d->held[(uint32_t)d->lent[k].user].phase, Pre); */
    return 0;
}

// axiom: a buffer the OS still has is never freed: -EBUSY, and it stays HELD (CONTRACT.md §6).
/*@ requires table_ok && ids_left && returns_live(handle);
    assigns thread_id, last_thread_id, table[(uint32_t)handle].returns,
        drv(handle)->held[0 .. 2 * RATEV_MAX_HELD - 1].bytes, drv(handle)->lent[0 .. RATEV_MAX_HELD - 1], drv(handle)->lent_free,
        drv(handle)->spare[0 .. CLASSES * SPARES - 1], drv(handle)->spares[0 .. CLASSES - 1], drv(handle)->spare_bytes;
    ensures live(handle) ==> SHARED_OK(drv(handle));
    ensures !live(handle) ==> \result == -RATEV_EBADF;
    ensures \result == 0 || \result == -RATEV_EBADF || \result == -RATEV_ENOENT || \result == -RATEV_EBUSY;
    ensures \result == -RATEV_ENOENT ==> !lends(drv(handle), id);
    ensures \result == -RATEV_EBUSY ==> lends(drv(handle), id) && busy(drv(handle), id);
    ensures \result == 0 ==> drv(handle)->lent[id % RATEV_MAX_HELD].phase == UNLENT;
*/
int ratev_buf_free(int64_t handle, uint64_t id) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    //@ assert away(d) && d == drv(handle) && live(handle);
    int r = free_lent(d, id);
    //@ assert d == drv(handle) && live(handle);
    return r;
}

#ifdef RATEV_TEST_HOOKS
// Test builds only: how many ids given back off the owner's thread were bad when it freed them.
uint64_t ratev_test_dropped_returns;
#define DROPPED_RETURN() __atomic_add_fetch(&ratev_test_dropped_returns, 1, __ATOMIC_RELAXED)
#else
#define DROPPED_RETURN() ((void)0)
#endif

// Takes the slot's return stack, leaving `then`, and frees each id on it with ratev_buf_free's
// checks, and its node: a stale, double or busy id is dropped (and counted in test builds).
// Apart from take_returns for the proof: without the handle table in its goals they fit the
// prover.
/*@ requires SHARED_OK(d) && away(d) && returns_ok(table[d->slot].returns, d);
    assigns table[d->slot].returns, d->lent[0 .. d->lent_cap - 1], d->lent_free, d->held[0 .. d->held_cap - 1].bytes,
        d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
    ensures SHARED_OK(d) && table[d->slot].returns == then;
    ensures d->held == \old(d->held) && d->lent == \old(d->lent);
    ensures \forall integer i; 0 <= i < d->held_cap && d->held[i].bytes != \null ==> d->held[i] == \old(d->held[i]);
    // Every id given back is freed, unless it names no lent buffer or the OS still has it.
    ensures \let h = \old(table[d->slot].returns); h != \null ==>
        \forall integer j; 0 <= j < returned_len(h) ==> \let id = \old(returned_at(h, j)->id); !lends(d, id) || busy(d, id);
*/
static void free_returns(struct shared *d, struct returned *then) {
    struct returned *r = __atomic_exchange_n(&table[d->slot].returns, then, __ATOMIC_ACQUIRE);
    // The exchange wrote the table alone.
    //@ assert d->held == \at(d->held, Pre) && d->lent == \at(d->lent, Pre);
    //@ assert \forall integer j; 0 <= j < d->held_cap ==> d->held[j] == \at(d->held[j], Pre);
    //@ assert \forall integer j; 0 <= j < d->lent_cap ==> d->lent[j] == \at(d->lent[j], Pre);
    //@ assert \forall integer j; 0 <= j < CLASSES * SPARES ==> d->spare[j] == \at(d->spare[j], Pre);
    //@ ghost size_t i = 0;
    /*@ loop invariant SHARED_OK(d);
        loop invariant table[d->slot].returns == then;
        loop invariant d->held == \at(d->held, Pre);
        loop invariant d->held_cap == \at(d->held_cap, Pre);
        loop invariant d->lent == \at(d->lent, Pre);
        loop invariant d->lent_cap == \at(d->lent_cap, Pre);
        loop invariant \forall integer j; 0 <= j < d->held_cap && d->held[j].bytes != \null ==> d->held[j] == \at(d->held[j], Pre);
        loop invariant \let h = \at(table[d->slot].returns, Pre);
            r == \null || (h != \null && i < returned_len(h) && r == returned_at(h, i));
        loop invariant \let h = \at(table[d->slot].returns, Pre); h != \null ==>
            \forall integer j; 0 <= j < i && j < returned_len(h) ==> \let id = \at(returned_at(h, j)->id, Pre); !lends(d, id) || busy(d, id);
        loop invariant \let h = \at(table[d->slot].returns, Pre); r == \null && h != \null ==> i >= returned_len(h);
        loop assigns r, i, \at(d->lent, Pre)[0 .. \at(d->lent_cap, Pre) - 1], d->lent_free,
            \at(d->held, Pre)[0 .. \at(d->held_cap, Pre) - 1].bytes,
            d->spare[0 .. CLASSES * SPARES - 1], d->spares[0 .. CLASSES - 1], d->spare_bytes;
        loop variant returned_len(\at(table[d->slot].returns, Pre)) - i;
    */
    while (r) {
        // Each node as it was: only the table and the driver's tables were written, apart from
        // every node.
        //@ assert \let k = (integer)i; \at(node_ok(table[d->slot].returns, k, d), Pre);
        //@ assert \let p = r; p->next == \at(p->next, Pre);
        //@ assert \let p = r; p->id == \at(p->id, Pre);
        struct returned *next = r->next;
        //@ assert \let h = \at(table[d->slot].returns, Pre); \let k = (integer)i; k + 1 < returned_len(h) ==> \at(node_ok(h, k + 1, d), Pre);
        //@ assert \let h = \at(table[d->slot].returns, Pre); \let k = (integer)i; next == \null ==> k + 1 >= returned_len(h);
        if (free_lent(d, r->id)) DROPPED_RETURN();
        // No id became lent, a buffer the OS has stays so, and this one is freed unless it is one.
        /*@ assert \forall uint64_t x; \let k = x % RATEV_MAX_HELD; \at(lends(d, x) && busy(d, x), LoopCurrent) ==>
                d->lent[k] == \at(d->lent[k], LoopCurrent) && (d->lent[k].phase == HELD ==>
                    d->held[(uint32_t)d->lent[k].user].phase == \at(d->held[(uint32_t)d->lent[k].user].phase, LoopCurrent)); */
        //@ assert \forall uint64_t x; \at(lends(d, x) && busy(d, x), LoopCurrent) ==> lends(d, x) && busy(d, x);
        //@ assert \forall uint64_t x; !\at(lends(d, x), LoopCurrent) ==> !lends(d, x);
        //@ assert \let p = r; !lends(d, p->id) || busy(d, p->id);
        free_node(r);
        r = next;
        //@ ghost i++;
    }
}

// The owner frees what other threads gave back. Every owner call runs it, in owned(); close
// drains with free_returns itself (drain_closed), leaving CLOSED.
static void take_returns(struct shared *d, struct returned *then) {
    if (!then && !__atomic_load_n(&table[d->slot].returns, __ATOMIC_RELAXED)) return;
    free_returns(d, then);
}

int ratev_buf_return(uint64_t id) {
    uint32_t slot = ID_SLOT(id);
    if (!ID_SERIAL(id)) return -RATEV_ENOENT;
    uint64_t owner = __atomic_load_n(&table[slot].owner, __ATOMIC_ACQUIRE);
    if (!owner) return -RATEV_EBADF;
    // Its owner frees it at once; it may read the generation, which only it can change.
    if (owner == self()) return ratev_buf_free((int64_t)((uint64_t)table[slot].generation << 32 | slot), id);
    struct returned *r = malloc(sizeof *r);
    if (!r) return -RATEV_ENOMEM;
    r->id = id;
    r->next = __atomic_load_n(&table[slot].returns, __ATOMIC_RELAXED);
    // Taking the whole stack at once makes this push ABA-free: a head seen again is a live one.
    for (;;) {
        if (r->next == CLOSED) {
            free_node(r);
            return -RATEV_EBADF;
        }
        if (__atomic_compare_exchange_n(&table[slot].returns, &r->next, r, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;
    }
}

#ifdef RATEV_TEST_HOOKS
// Test builds only (sys/Makefile's driver_test): 0 makes drain cancel nothing, so an op that
// never completes shows its timeout.
int ratev_test_drain_cancels = 1;
#define DRAIN_CANCELS() __atomic_load_n(&ratev_test_drain_cancels, __ATOMIC_RELAXED)
// And 1 makes drain's own TIMEOUT refused, as when memory is out.
int ratev_test_drain_timer_fails = 0;
#define DRAIN_TIMER_FAILS() __atomic_load_n(&ratev_test_drain_timer_fails, __ATOMIC_RELAXED)
#else
#define DRAIN_CANCELS() 1
#define DRAIN_TIMER_FAILS() 0
#endif

// Pushes `op` (without data, or a TIMEOUT's), submitting the queue while it is full.
static int push_now(int64_t handle, struct shared *d, const struct ratev_op *op, const void *data, size_t len) {
    int r;
    while ((r = push(d, op, data, len, 0, 0)) == -RATEV_EBUSY) ratev_driver_wait(handle, 0);
    return r;
}

int ratev_driver_drain(int64_t handle, int32_t timeout_ms) {
    struct shared *d = owned(handle);
    if (!d) return -RATEV_EBADF;
    // One cancel per op whose data the OS has: the caller pushes nothing while drain runs.
    for (size_t i = 0; i < d->held_cap && DRAIN_CANCELS(); i++) {
        struct ratev_op cancel = {.opcode = RATEV_CANCEL, .addr = d->held[i].user};
        int r = d->held[i].bytes && d->held[i].phase == IN_OS ? push_now(handle, d, &cancel, NULL, 0) : 0;
        if (r) return r;
    }
    // The deadline is a TIMEOUT of drain's own, keyed by a free held slot so it holds no op's
    // data; once nothing else is held it is cancelled, and taken like the rest.
    uint32_t timer = 1;
    while (timer < d->held_cap && d->held[timer].bytes) timer++;
    const int64_t span[2] = {timeout_ms / 1000, (int64_t)(timeout_ms % 1000) * 1000000};
    for (int timing = 0, cutting = 0;;) {
        // Take what the OS let go of; count what it still has, the timer apart.
        size_t left = 0;
        int expired = 0;
        for (uint32_t i = 0; i < d->held_cap; i++) {
            if (!d->held[i].bytes) continue;
            int mine = timing && i == timer;
            if (d->held[i].phase == FREED) {
                expired |= mine;
                ratev_driver_take(handle, d->held[i].user, NULL, 0);
            } else {
                left += !mine;
            }
        }
        int ticking = timing && timer < d->held_cap && d->held[timer].bytes;
        if (!left && !ticking) return 0;
        if (expired) return -RATEV_ETIME;
        struct ratev_op op = {.user = timer, .opcode = left ? RATEV_TIMEOUT : RATEV_CANCEL, .addr = timer};
        int r = 0;
        if (left && !timing && timeout_ms >= 0) r = DRAIN_TIMER_FAILS() ? -RATEV_ENOMEM : push_now(handle, d, &op, span, sizeof span), timing = r == 0;
        if (!left && !cutting) r = push_now(handle, d, &op, NULL, 0), cutting = r == 0;
        // Either refused: without its timer drain would wait past its deadline, without its
        // cancel for a timer that may never fire.
        if (r) return r;
        ratev_driver_wait(handle, 1);
        struct ratev_done done[64];
        while (ratev_driver_reap(handle, done, 64) == 64) {}
    }
}
