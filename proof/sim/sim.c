// Explores the real uring.c, common.c and posix.c against a simulated io_uring (kernel.h,
// outcomes.h): every sequence of a scenario's calls and of the kernel's choices, up to the
// scenario's bounds, checking CONTRACT.md after each step (docs/DRIVER_PROOFS.md, "The simulated
// kernel"). Exhaustive to those bounds, and no proof past them.
//
//   sim                      every scenario's name
//   sim SCENARIO [STATES]    explore it (STATES: give up past so many)
//   sim SCENARIO -c          explore it, checking that states taken for one behave as one
//   sim SCENARIO -r TRACE    replay a trace that a failure printed
//
// Depth first over the states between two calls. A step is one call, or one completion of the
// kernel's: from a saved state it runs again once per list of its choices. A state is saved and
// restored as bytes, and known again by a hash of what the driver, the kernel and the caller can
// still tell apart (canon). A failure is then searched for again with ever deeper bounds, so the
// trace it prints is a shortest one.
#define _GNU_SOURCE
#include "ratev.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#ifndef RWF_NOSIGNAL
#define RWF_NOSIGNAL 0x100
#endif

// ---- Choices ----------------------------------------------------------------------------

// One step's: which of how many, in the order made. Those up to `given` are the run's to repeat,
// the rest are 0.
enum { CHOICES = 250, DEPTH = 2000 };
struct choices { uint8_t pick[CHOICES], of[CHOICES]; int n; };
static struct choices now;
static int given, verbose;
static jmp_buf stop;
enum { RAN, PRUNED, FAILED };
static char failure[256];

static int choose(int n) {
    if (now.n == CHOICES || n > 255) fprintf(stderr, "sim: too many choices\n"), exit(2);
    if (now.n >= given) now.pick[now.n] = 0;
    now.of[now.n] = (uint8_t)n;
    return now.pick[now.n++];
}

static _Noreturn void prune(void) {
    longjmp(stop, PRUNED);
}

__attribute__((format(printf, 1, 2))) static _Noreturn void fail(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(failure, sizeof failure, fmt, args);
    va_end(args);
    longjmp(stop, FAILED);
}

#include "outcomes.h"
#include "kernel.h"

// ---- Scenarios --------------------------------------------------------------------------

#define OP(name) (1u << RATEV_##name)
// What a scenario's caller does beside pushing `ops`, waiting, reaping and taking.
enum may {
    CANCELS_OPS = 1, // pushes a CANCEL of any op of its own
    CANCELS_KEPT = 2, // pushes a CANCEL of the users the driver keeps, and of one nobody has
    CLOSES_FDS = 4,  // ratev_close
    REUSES_FDS = 8,  // another file takes a closed number
    LENDS = 16,      // push_buf, take_buf, buf_free
    TWINS = 32,      // a NOP or a READABLE under the user of an op with data
    DRAINS = 64,     // drain, then close, at any point
    SHUTS = 128,     // close at any point
    ONE_BY_ONE = 256, // reaps one at a time too
    VARIES = 512,    // the kernel's short counts and ends of file too
    UNIX = 1024,     // addresses are Unix ones, not IPv4
    POLLS_TOO = 2048, // ratev_driver_poll beside wait and reap
    GAUGED = 4096,   // the driver's clock of blocked time runs (ratev_driver_info)
};
struct bound { uint32_t min, usec; int64_t ns; };
static const struct bound PLAIN[] = {{0, 0, -1}, {1, 0, -1}}, LOOKS[] = {{0, 0, -1}, {1, 0, -1}, {2, 0, -1}, {1, 0, 0}},
                          TIMED[] = {{1, 0, -1}, {2, 50, -1}, {2, 0, 3000}, {2, 50, 3000}, {1, 0, 0}};
#define WAITS(list) list, sizeof list / sizeof *list
#define SOCKETS OP(SEND) | OP(RECV)

static const struct scenario {
    const char *name;
    uint32_t ops, may;
    uint8_t files[3];
    const struct bound *waits;
    size_t nwaits;
    uint8_t pushes, notifies, faults, reuses;
    uint8_t cqes;        // CQ size: the kernel's is 2 * entries; 2 overflows sooner
    const char *off;     // RATEV_URING_OFF
    int no_min_wait;     // a kernel without IORING_FEAT_MIN_TIMEOUT
    uint32_t start;      // the rings' first index: after 2^32 - start operations
} SCENARIOS[] = {
    // name, ops, may, files, waits, pushes notifies faults reuses, cqes, off, no_min_wait, start
    {"zc", OP(SEND_ZC), CANCELS_OPS | CLOSES_FDS | REUSES_FDS | SHUTS, {STREAM}, WAITS(PLAIN), 3, 0, 1, 1, 4, NULL, 0, 0},
    {"zc_refused", OP(SEND_ZC), CANCELS_OPS | CLOSES_FDS | REUSES_FDS | SHUTS, {STREAM}, WAITS(PLAIN), 2, 0, 3, 1, 4, NULL, 0, 0},
    {"zc_close", OP(SEND_ZC) | OP(CLOSE), REUSES_FDS | SHUTS, {STREAM}, WAITS(PLAIN), 3, 0, 1, 1, 4, NULL, 0, 0},
    {"zc_close_refused", OP(SEND_ZC) | OP(CLOSE), REUSES_FDS, {STREAM}, WAITS(PLAIN), 2, 0, 3, 1, 4, NULL, 0, 0},
    {"zc_drain", OP(SEND_ZC) | OP(RECV), DRAINS, {STREAM}, WAITS(PLAIN), 2, 0, 1, 0, 4, NULL, 0, 0},
    {"wake", OP(NOP), POLLS_TOO, {0}, WAITS(LOOKS), 2, 3, 1, 0, 4, NULL, 0, -2u},
    {"wake_eventfd", OP(NOP), SHUTS | POLLS_TOO, {0}, WAITS(LOOKS), 2, 3, 1, 0, 4, "msg_ring", 0, -2u},
    {"wake_gauged", OP(NOP) | OP(POLL), POLLS_TOO | GAUGED, {STREAM}, WAITS(LOOKS), 2, 3, 1, 0, 4, NULL, 0, -2u},
    {"timed", OP(NOP) | OP(RECV), POLLS_TOO, {STREAM}, WAITS(TIMED), 2, 1, 1, 0, 4, NULL, 0, 0},
    {"timed_old", OP(NOP) | OP(RECV), POLLS_TOO, {STREAM}, WAITS(TIMED), 2, 1, 1, 0, 4, NULL, 1, 0},
    {"timed_gauged", OP(NOP) | OP(RECV), POLLS_TOO | GAUGED, {STREAM}, WAITS(TIMED), 2, 1, 1, 0, 4, NULL, 0, 0},
    {"polls", OP(POLL) | OP(READABLE) | OP(RECV) | OP(CLOSE), POLLS_TOO | ONE_BY_ONE | VARIES | CANCELS_OPS | REUSES_FDS | SHUTS, {STREAM}, WAITS(PLAIN), 2, 1, 1, 1, 2, NULL, 0, 0},
    {"overflow", OP(NOP) | OP(SEND_ZC), ONE_BY_ONE, {STREAM}, WAITS(PLAIN), 3, 1, 1, 0, 2, NULL, 0, -1u},
    {"streams", OP(READ) | OP(WRITE) | OP(RECV) | OP(SEND) | OP(CONNECT) | OP(READABLE) | OP(SHUTDOWN), VARIES | CANCELS_OPS | SHUTS, {STREAM}, WAITS(PLAIN), 2, 0, 1, 0, 4, NULL, 0, 0},
    {"cuts", OP(RECV) | OP(CONNECT) | OP(READABLE) | OP(CLOSE), CANCELS_OPS | REUSES_FDS | UNIX, {STREAM, STREAM}, WAITS(PLAIN), 3, 0, 0, 1, 4, NULL, 0, 0},
    {"reused", OP(RECV) | OP(POLL) | OP(CLOSE), CLOSES_FDS | REUSES_FDS, {STREAM}, WAITS(PLAIN), 3, 0, 0, 1, 4, NULL, 0, 0},
    {"close_full", OP(RECV) | OP(CLOSE), 0, {STREAM}, WAITS(PLAIN), 4, 0, 1, 0, 4, NULL, 0, 0},
    {"dups", OP(RECV) | OP(POLL) | OP(READABLE) | OP(CLOSE), CANCELS_OPS | REUSES_FDS, {STREAM, DUP}, WAITS(PLAIN), 3, 0, 0, 1, 4, NULL, 0, 0},
    {"datagrams", OP(SENDTO) | OP(RECVFROM) | OP(RECV_DGRAM) | OP(SENDMSG) | OP(RECVMSG), VARIES | CANCELS_OPS, {DGRAM}, WAITS(PLAIN), 2, 0, 1, 0, 4, NULL, 0, 0},
    {"unix", OP(CONNECT) | OP(SEND) | OP(SENDTO) | OP(SENDMSG) | OP(RECVFROM), CANCELS_OPS | CLOSES_FDS | REUSES_FDS | UNIX, {DGRAM}, WAITS(PLAIN), 2, 0, 1, 1, 4, NULL, 0, 0},
    {"unix_reused", OP(SEND), CANCELS_OPS | CLOSES_FDS | REUSES_FDS | UNIX, {STREAM, DGRAM}, WAITS(PLAIN), 2, 0, 0, 1, 4, NULL, 0, 0},
    {"unix_drain", OP(CONNECT) | OP(SEND) | OP(SENDTO) | OP(SENDMSG) | OP(RECVFROM), CANCELS_OPS | DRAINS | UNIX, {DGRAM}, WAITS(PLAIN), 2, 0, 0, 0, 4, NULL, 0, 0},
    {"interrupted", OP(WRITE) | OP(CONNECT) | OP(CLOSE), CANCELS_OPS | CLOSES_FDS | REUSES_FDS, {STREAM}, WAITS(PLAIN), 2, 0, 2, 1, 4, NULL, 0, 0},
    {"interrupted_drain", OP(WRITE) | OP(CONNECT), DRAINS, {STREAM}, WAITS(PLAIN), 1, 0, 2, 0, 4, NULL, 0, 0},
    {"recvmsg", OP(RECVMSG), REUSES_FDS | VARIES, {DGRAM}, WAITS(PLAIN), 2, 0, 1, 1, 4, NULL, 0, 0},
    {"files", OP(OPENAT) | OP(FSYNC) | OP(STATX) | OP(FTRUNCATE) | OP(ACCEPT) | OP(CLOSE), CANCELS_OPS, {REGULAR, LISTENER}, WAITS(PLAIN), 2, 0, 1, 0, 4, NULL, 0, 0},
    {"lent", OP(SEND_ZC) | OP(RECV) | OP(SEND), LENDS | CANCELS_OPS | SHUTS, {STREAM}, WAITS(PLAIN), 2, 0, 1, 0, 4, NULL, 0, 0},
    {"gathered", OP(SENDV) | OP(CLOSE), CANCELS_OPS | REUSES_FDS | SHUTS | VARIES, {STREAM}, WAITS(PLAIN), 2, 0, 2, 1, 4, NULL, 0, 0},
    {"gathered_unix", OP(SENDV), CANCELS_OPS | CLOSES_FDS | UNIX, {DGRAM}, WAITS(PLAIN), 2, 0, 0, 0, 4, NULL, 0, 0},
    {"gathered_zc", OP(SENDMSG_ZC) | OP(CLOSE), CANCELS_OPS | REUSES_FDS | SHUTS, {DGRAM}, WAITS(PLAIN), 2, 0, 3, 1, 4, NULL, 0, 0},
    {"zc_unix", OP(SEND_ZC) | OP(SENDMSG_ZC), CANCELS_OPS | CLOSES_FDS | UNIX, {DGRAM}, WAITS(PLAIN), 2, 0, 1, 0, 4, NULL, 0, 0},
    {"twins", OP(RECV) | OP(TIMEOUT), TWINS | CANCELS_OPS | CANCELS_KEPT, {STREAM}, WAITS(PLAIN), 3, 1, 0, 0, 4, NULL, 0, 0},
    {"drains", OP(RECV) | OP(SEND) | OP(TIMEOUT) | OP(CONNECT) | OP(READABLE), DRAINS, {STREAM}, WAITS(PLAIN), 2, 0, 1, 0, 4, NULL, 0, 0},
};
static const struct scenario *sc;

static int unix_sockets(void) {
    return (sc->may & UNIX) != 0;
}

static int refused(void) {
    return W.faults < sc->faults;
}

// ---- The driver -------------------------------------------------------------------------

static long fake___NR_io_uring_setup(uint32_t entries, struct io_uring_params *p) {
    if (p->flags & ~(IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN)) return errno = EINVAL, -1;
    p->sq_entries = entries;
    p->cq_entries = sc->cqes;
    p->features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_RECVSEND_BUNDLE | (sc->no_min_wait ? 0 : IORING_FEAT_MIN_TIMEOUT);
    p->sq_off.head = offsetof(__typeof__(W.ring), sq_head);
    p->sq_off.tail = offsetof(__typeof__(W.ring), sq_tail);
    p->sq_off.ring_mask = offsetof(__typeof__(W.ring), sq_mask);
    p->sq_off.array = offsetof(__typeof__(W.ring), sq_array);
    p->cq_off.head = offsetof(__typeof__(W.ring), cq_head);
    p->cq_off.tail = offsetof(__typeof__(W.ring), cq_tail);
    p->cq_off.ring_mask = offsetof(__typeof__(W.ring), cq_mask);
    p->cq_off.cqes = offsetof(__typeof__(W.ring), cqes);
    W.ring.sq_mask = entries - 1;
    W.ring.cq_mask = p->cq_entries - 1;
    W.ring.sq_head = W.ring.sq_tail = W.ring.cq_head = W.ring.cq_tail = sc->start;
    W.fds[RING_FD] = FILES - 1;
    W.files[FILES - 1] = (struct file){.kind = RING_FILE};
    return RING_FD;
}

static int sim_eventfd(void) {
    W.fds[EVENT_FD] = FILES - 2;
    W.files[FILES - 2] = (struct file){.kind = EVENT_FILE};
    return EVENT_FD;
}

#define syscall(n, ...) fake_##n(__VA_ARGS__)
#define mmap(at, len, prot, flags, fd, offset) sim_mmap(offset)
#define munmap(p, n) ((void)(W.mapped--))
#define eventfd(n, flags) sim_eventfd()
#define pipe2(fds, flags) sim_pipe2(fds, flags)
#define close(fd) sim_close(fd)
#define fcntl(fd, op, arg) (file_at(fd) == NONE ? (errno = EBADF, -1) : OUTSIDE)
#define write(fd, bytes, n) sim_write(fd, bytes, n)
#define getsockopt(fd, level, name, value, len) sim_getsockopt(fd, name, value)
#define getenv(name) ((char *)sc->off)
#define malloc(n) sim_malloc(n)
#define calloc(n, size) sim_calloc(n, size)
#define realloc(p, n) sim_realloc(p, n)
#define free(p) sim_free(p)
#define pthread_mutex_lock(m) ((void)(m), sim_lock(1))
#define pthread_mutex_unlock(m) ((void)(m), sim_lock(0))
#undef pthread_atfork
#define pthread_atfork(before, parent, child) ((void)(before), (void)(parent), (void)(child), 0)

#include "uring.c"

// common.c's calls of the backend, watched: ratev_driver_poll makes both in one, so what a wait owes is
// checked as it returns, and what a reap must give is what the ring holds as it starts: a resend posts
// more, and moves ops[].res.
static struct { uint32_t head, tail; __typeof__(W.ring.from[0]) from[CQES]; struct io_uring_cqe cqes[CQES]; } found;
static int waited;

static int watched_wait(struct shared *d, uint32_t min, uint32_t usec, int64_t ns) {
    if (W.draining) return uring_wait(d, min, usec, ns);
    W.took_part = 0;
    int faults = W.faults;
    waited = uring_wait(d, min, usec, ns);
    NOTE("  wait = %d\n", waited);
    CHECK(waited >= 0 || (faults > W.faults && (waited == -RATEV_EINTR || waited == -RATEV_EAGAIN || waited == -RATEV_EBUSY)), "wait gives %d", waited);
    CHECK(waited < 0 || W.took_part || W.ring.sq_head == ((struct ratev_driver *)d)->sq_local_tail, "wait leaves ops queued");
    if (waited >= 0 && W.wait.min && W.wait.ns) W.owed = 0;
    return waited;
}

static int watched_reap(struct shared *d, struct ratev_done *out, size_t cap) {
    if (W.draining) return uring_reap(d, out, cap);
    found.head = W.ring.cq_head, found.tail = W.ring.cq_tail;
    memcpy(found.from, W.ring.from, sizeof found.from);
    memcpy(found.cqes, W.ring.cqes, sizeof found.cqes);
    W.took_part = 0;
    W.reaping = 1;
    int r = uring_reap(d, out, cap);
    W.reaping = 0;
    NOTE("  reap = %d\n", r);
    return r;
}
#undef backend_wait
#undef backend_reap
#define backend_wait watched_wait
#define backend_reap watched_reap
#include "common.c"
#include "posix.c"

#undef realloc
#undef calloc
#undef free
#undef malloc
#undef close

// ---- States -----------------------------------------------------------------------------

// The driver's spare buffers are most of its struct and nearly all unused: only the first of each
// class are saved.
enum { SPARE_USED = 6 };
struct saved { struct world w; struct block blocks[BLOCKS]; int nblocks; uint32_t closes[FDS]; __typeof__(table[0]) slot; uint64_t serial, fds; uint8_t *bytes; size_t size; };

static size_t each_range(uint8_t *to, int restore) {
    size_t n = 0;
#define RANGE(p, len) (restore ? memcpy((p), to + n, (len)) : memcpy(to + n, (p), (len)), n += (len))
    for (int b = 0; b < nblocks; b++) {
        uint8_t *p = arena + blocks[b].at;
        // A dead block's bytes are nobody's: sim_malloc writes over them.
        if (!blocks[b].live) continue;
        if (b) { RANGE(p, blocks[b].size); continue; }
        struct ratev_driver *d = (struct ratev_driver *)p;
        RANGE(p, offsetof(struct ratev_driver, shared.spare));
        for (int k = 0; k < CLASSES; k++) RANGE(d->shared.spare + k * SPARES, SPARE_USED * sizeof *d->shared.spare);
        size_t rest = offsetof(struct ratev_driver, shared.spares);
        RANGE(p + rest, sizeof *d - rest);
    }
#undef RANGE
    return n;
}

static void save(struct saved *s) {
    s->w = W;
    memcpy(s->blocks, blocks, sizeof blocks);
    s->nblocks = nblocks;
    s->slot = table[0];
    s->serial = lent_serials[0];
    s->fds = driver_fds[0];
    for (int fd = 0; fd < FDS; fd++) s->closes[fd] = *closes_of(fd);
    size_t most = 0;
    for (int b = 0; b < nblocks; b++) most += blocks[b].size;
    if (s->size < most) s->bytes = realloc(s->bytes, s->size = most);
    each_range(s->bytes, 0);
}

static void restore(struct saved *s) {
    W = s->w;
    memcpy(blocks, s->blocks, sizeof blocks);
    nblocks = s->nblocks;
    table[0] = s->slot;
    lent_serials[0] = s->serial;
    driver_fds[0] = s->fds;
    // A step that was cut short may have left them.
    forget_closes();
    stopped = 0;
    for (int fd = 0; fd < FDS; fd++) *closes_of(fd) = s->closes[fd];
    each_range(s->bytes, 1);
}

static struct ratev_driver *the_driver(void) {
    return (struct ratev_driver *)table[0].driver;
}

static uint64_t hash(const void *bytes, size_t n, uint64_t h) {
    const uint8_t *p = bytes;
    for (; n; n -= n < 8 ? n : 8, p += 8) {
        uint64_t word = 0;
        memcpy(&word, p, n < 8 ? n : 8);
        __uint128_t m = (__uint128_t)(h ^ word ^ 0x9e3779b97f4a7c15u) * 0xd6e8feb86659fd93u;
        h = (uint64_t)m ^ (uint64_t)(m >> 64);
    }
    return h;
}

static int has_data(uint32_t opcode) {
    return KINDS[OPCODES[opcode].data].way != NOWHERE;
}

// Whether the kernel, or a CQE not reaped yet, still has op k: all its CQEs, or just its completion.
static int in_kernel(int k, int completion) {
    for (int i = 0; i < W.nreqs; i++)
        if (W.reqs[i].op == k && (!completion || W.reqs[i].state != KEEPING)) return 1;
    for (uint32_t i = W.ring.cq_head; i != W.ring.cq_tail; i++)
        if (W.ring.from[i & W.ring.cq_mask].op == k && (!completion || W.ring.from[i & W.ring.cq_mask].source == MAIN)) return 1;
    for (int i = 0; i < W.nover; i++)
        if (W.ring.from[CQES + i].op == k && (!completion || W.ring.from[CQES + i].source == MAIN)) return 1;
    return 0;
}

// The driver's blocks, numbered as canon meets them: which of its buffers an op got is nobody's
// business, so states that differ in it are one.
static uint8_t numbers[BLOCKS];
static int numbered;
static uint64_t place(uint64_t address) {
    int b = block_of((const uint8_t *)(uintptr_t)address);
    if (b == NONE) return address;
    if (!numbers[b]) numbers[b] = (uint8_t)++numbered;
    return (uint64_t)numbers[b] << 32 | (uint32_t)((uintptr_t)address - (uintptr_t)(arena + blocks[b].at));
}

static struct io_uring_sqe placed(struct io_uring_sqe s) {
    if (KOPS[s.opcode].mem == ADDR) s.addr = place(s.addr);
    if (KOPS[s.opcode].mem == OFF) s.off = place(s.off);
    return s;
}

// Whether no notify is left, nor any trace of one: `waited` then says nothing any more.
static int unnotified(void) {
    if (W.notifies || W.events || W.owed) return 0;
    for (int i = 0; i < W.nreqs; i++)
        if (W.reqs[i].sqe.opcode == IORING_OP_MSG_RING) return 0;
    for (uint32_t i = W.ring.cq_head; i != W.ring.cq_tail; i++)
        if (W.ring.cqes[i & W.ring.cq_mask].user_data == NOTIFY_USER) return 0;
    for (int i = 0; i < W.nover; i++)
        if (W.ring.over[i].user_data == NOTIFY_USER) return 0;
    return 1;
}

// How many of block b's bytes can matter to anyone. With a head, all: a failed RECVMSG must not take
// its old control messages for its own. Else what an op sends, or has received; a spare's or a lent
// buffer's are whatever they were.
static uint32_t matters(int b, const uint8_t **from) {
    const struct shared *d = &the_driver()->shared;
    if (!blocks[b].live || b == block_of(d->held) || b == block_of(the_driver()->again) || b == block_of(the_driver()->fds) || b == block_of(the_driver()->polls) || b == block_of(the_driver()->buckets) || (d->lent && b == block_of(d->lent))) return 0;
    *from = arena + blocks[b].at;
    if (blocks[b].size > 1u << MIN_SHIFT) return blocks[b].size;
    for (int k = 0; k < SLOTS; k++) {
        const struct op *o = &W.ops[k];
        const struct held *h = o->phase != FREE && has_data(o->opcode) ? held_of(&the_driver()->shared, o->user) : NULL;
        if (!h || block_of(h->bytes) != b) continue;
        *from = h->bytes;
        if (!h->output) return (uint32_t)h->len;
        return o->phase == QUEUED || in_kernel(k, 1) || o->res < 0 ? 0 : (uint32_t)o->res;
    }
    return 0;
}

// A state's name: what anyone can still tell of it. Left out or made relative: the rings' indices
// but for their distances, a lent id's serial, the count of closes but for whether it moved since an
// op with data was pushed or its fd's kind was asked, how long an op pauses, how long ago `waited` was once it is behind, which block of its class each
// buffer is, and bytes nobody may read. Two states with one name must have the same futures: -c
// checks that, one step at a time.
static uint64_t canon(void) {
    static uint8_t buf[1 << 16];
    size_t n = 0;
    memset(numbers, 0, sizeof numbers);
    numbered = 0;
#define PUT(p, len) (memcpy(buf + n, (p), (len)), n += (len))
#define VALUE(v) do { int64_t v_ = (int64_t)(v); PUT(&v_, 8); } while (0)
    const struct ratev_driver *d = the_driver();
    VALUE(d->features | (uint32_t)d->wake << 8 | (uint32_t)(d->rewake != 0) << 16 | (uint32_t)d->notify_armed << 17);
    VALUE((int32_t)(d->waited - W.ring.cq_head) > 0 && !unnotified() ? d->waited - W.ring.cq_head : 0);
    for (size_t i = 0; i < d->shared.held_cap; i++) {
        struct held h = d->shared.held[i];
        if (!h.bytes) continue;
        if (h.phase == IN_OS) h.result = h.op != NO_FD && d->again[i].link.closes == *closes_of((int)h.op);
        VALUE(i);
        VALUE(h.user);
        VALUE(place((uintptr_t)h.bytes));
        VALUE(h.len);
        VALUE(h.phase | (uint64_t)h.lent << 8 | (uint64_t)h.class << 16 | (uint64_t)h.opcode << 24 | (uint64_t)h.flags << 32);
        VALUE(h.result);
        VALUE(h.phase == IN_OS ? h.op | (uint64_t)d->again[i].how << 32 : 0);
        VALUE(h.notifs);
    }
    // The lists: what a CLOSE cancels, and in what order.
    for (uint32_t fd = FIRST_FD; fd < d->fds_cap && fd < FDS; fd++) {
        int known = d->fds[fd].closes == *closes_of((int)fd) + 1;
        VALUE(known ? 1 + d->fds[fd].how : 0);
        for (uint32_t id = known ? d->fds[fd].first : UINT32_MAX; id != UINT32_MAX; id = link_of(the_driver(), id)->next) VALUE(id);
        VALUE(-1);
    }
    // The polls' records: which is whose, and which comes next.
    uint8_t spare[SLOTS + 1] = {0};
    uint32_t next = d->polls_cap ? d->polls_free : UINT32_MAX;
    for (int i = 0; i <= SLOTS && next != UINT32_MAX; i++, next = d->polls[next].next) {
        VALUE(next);
        if (next <= SLOTS) spare[next] = 1;
    }
    for (uint32_t k = 0; k <= SLOTS && k < d->polls_cap; k++) VALUE(spare[k] ? 0 : d->polls[k].user);
    VALUE(d->shared.lent_free);
    for (size_t i = 0; i < d->shared.lent_cap && i < BUFS + 2; i++) {
        const struct lent *l = &d->shared.lent[i];
        VALUE(l->phase | (uint64_t)l->next << 8);
        if (l->phase == UNLENT) continue;
        VALUE(place((uintptr_t)l->bytes));
        VALUE(l->size);
        VALUE(l->phase == HELD ? l->user : 0);
    }
    VALUE(d->sq_local_tail - W.ring.sq_head);
    for (uint32_t i = W.ring.sq_head; i != d->sq_local_tail; i++) {
        struct io_uring_sqe s = placed(W.sqes[i & W.ring.sq_mask]);
        PUT(&s, sizeof s);
    }
    VALUE(W.ring.cq_tail - W.ring.cq_head);
    for (uint32_t i = W.ring.cq_head; i != W.ring.cq_tail; i++) {
        PUT(&W.ring.cqes[i & W.ring.cq_mask], sizeof *W.ring.cqes);
        PUT(&W.ring.from[i & W.ring.cq_mask], sizeof *W.ring.from);
    }
    VALUE(W.nover);
    PUT(W.ring.over, (size_t)W.nover * sizeof *W.ring.over);
    PUT(W.ring.from + CQES, (size_t)W.nover * sizeof *W.ring.from);
    for (int k = 0; k < CLASSES; k++) {
        if (!d->shared.spares[k]) continue;
        CHECK(d->shared.spares[k] <= SPARE_USED, "sim: more spare buffers than are saved");
        VALUE(k << 8 | (int)d->shared.spares[k]);
        for (uint32_t j = 0; j < d->shared.spares[k] && k; j++) VALUE(place((uintptr_t)d->shared.spare[k * SPARES + j]));
    }
    for (int v = 1; v <= numbered; v++) {
        int b = 0;
        while (numbers[b] != v) b++;
        const uint8_t *from = NULL;
        uint32_t len = matters(b, &from);
        if (len) PUT(from, len);
    }
    // The requests in one order, whatever order they came in: the explorer tries each at each step.
    struct req sorted[REQS];
    for (int i = 0; i < W.nreqs; i++) {
        struct req r = W.reqs[i];
        r.sqe = placed(r.sqe);
        r.block = 0;
        int j = i;
        for (; j && memcmp(&sorted[j - 1], &r, sizeof r) > 0; j--) sorted[j] = sorted[j - 1];
        sorted[j] = r;
    }
    VALUE(W.nreqs);
    PUT(sorted, (size_t)W.nreqs * sizeof *sorted);
    PUT(W.files, sizeof W.files);
    PUT(W.fds, sizeof W.fds);
    VALUE(W.events);
    for (int i = 0; i < SLOTS; i++)
        if (W.ops[i].phase != FREE) PUT(&W.ops[i], sizeof *W.ops);
        else VALUE(0);
    for (int i = 0; i < BUFS; i++) VALUE(W.bufs[i].live ? (int64_t)(W.bufs[i].id % RATEV_MAX_HELD + 1) << 8 | (uint8_t)W.bufs[i].op : 0);
    VALUE(W.owed | W.pushes << 8 | W.notifies << 16 | W.faults << 24 | (int64_t)W.reuses << 32 | (int64_t)W.moved << 40);
#undef PUT
#undef VALUE
    CHECK(n <= sizeof buf, "sim: canon's buffer is too small");
    return hash(buf, n, 1) | 1;
}

// ---- The caller -------------------------------------------------------------------------

static int interrupted(int32_t res) {
    return res == -EINTR || res == -ERESTARTSYS;
}

// Whether op o, which ended with `res`, did nothing and must go again: a SEND_ZC as a SEND, once; one
// that found no room after a pause, or a poll.
static int goes_again(const struct op *o, int32_t res) {
    if (o->paused) return res != -ECANCELED;
    return has_data(o->opcode) && (interrupted(res) || res == -EAGAIN || (ZERO_COPY(o->opcode) && res == -ENOMEM && !o->copied));
}

// Whether the kernel has a request of op k's, but one that only keeps its bytes.
static int in_requests(int k) {
    for (int i = 0; i < W.nreqs; i++)
        if (W.reqs[i].op == k && W.reqs[i].state != KEEPING) return 1;
    return 0;
}

static int owner_of(const struct io_uring_sqe *s) {
    int tagged = TAGGED(s->user_data);
    uint64_t user = tagged ? s->user_data & ~DATA_TAG : s->opcode == IORING_OP_POLL_ADD ? the_driver()->polls[s->user_data >> 32].user : s->user_data;
    if (s->user_data == NOTIFY_USER) {
        CHECK(s->opcode == IORING_OP_READ && s->fd == EVENT_FD && s->len == 8, "an SQE of the notify's user that isn't its READ");
        for (int i = 0; i < W.nreqs; i++) CHECK(W.reqs[i].op != NONE || W.reqs[i].sqe.opcode != IORING_OP_READ, "the notify's READ twice");
        return NONE;
    }
    if (s->user_data == CUT_USER) {
        CHECK(s->opcode == IORING_OP_ASYNC_CANCEL, "an SQE of the cut's user that isn't one");
        return NONE;
    }
    for (int k = 0; k < SLOTS; k++) {
        struct op *o = &W.ops[k];
        if (tagged && o->phase == INFLIGHT && o->user == user && !o->paused && o->res == -EAGAIN && !in_requests(k) &&
            (s->opcode == IORING_OP_TIMEOUT || s->opcode == IORING_OP_POLL_ADD)) {
            CHECK(s->opcode == IORING_OP_TIMEOUT ? s->timeout_flags == IORING_TIMEOUT_ABS : s->fd == o->fd && s->poll32_events == POLLOUT, "op #%d waits for something else", k);
            CHECK(s->opcode == IORING_OP_TIMEOUT || o->opcode != RATEV_SENDTO, "op #%d waits for its own fd, not its peer", k);
            o->paused = 1;
            o->late |= o->cut;
            return k;
        }
        int again = o->phase == INFLIGHT, zc = again && ZERO_COPY(o->opcode);
        if ((again ? tagged : o->phase == QUEUED) && o->user == user && has_data(o->opcode) == tagged && (zc ? COPIES[o->opcode] : OPS[o->opcode].op) == s->opcode) {
            CHECK(o->buf == NONE || s->addr == (uintptr_t)(W.bufs[o->buf].ptr + o->at), "op #%d is at another place of its lent buffer", k);
            CHECK(!OPS[o->opcode].position || o->fd < 0 || s->off == 7, "op #%d's file position is %lld", k, (long long)s->off);
            CHECK(o->opcode != RATEV_OPENAT || s->open_flags == (O_WRONLY | O_CLOEXEC), "op #%d opens with flags %x", k, s->open_flags);
            if (!again) return k;
            CHECK(goes_again(o, o->res), "op #%d is sent twice", k);
            CHECK(!in_requests(k), "op #%d is sent twice", k);
            CHECK(o->opcode != RATEV_CONNECT || s->flags & IOSQE_ASYNC, "op #%d connects again, and doesn't wait for the connect in progress", k);
            o->paused = 0;
            o->copied |= (uint8_t)zc;
            o->late |= o->cut;
            return k;
        }
    }
    CHECK(W.draining && (s->opcode == IORING_OP_ASYNC_CANCEL || s->opcode == IORING_OP_TIMEOUT), "an SQE nobody pushed: %s", KOPS[s->opcode].name);
    return NONE;
}

static void sim_notify(void) {
    W.notifies--;
    NOTE("  another thread: notify\n");
    CHECK(ratev_driver_notify(W.driver) == 0, "a notify of a live driver fails");
    W.owed = 1;
}

static void act_notify(int a, int b) {
    (void)a, (void)b;
    sim_notify();
}

static void act_kernel(int a, int b) {
    (void)b;
    struct kstep k[128];
    ksteps(k);
    complete(k[a]);
    W.moved = 1;
}

// Whether queued ops name file f: the kernel looks their numbers up at the next wait, so closing it
// or giving its number away before is the caller's mistake (CONTRACT.md §10).
static int queued_on(int f) {
    for (int k = 0; k < SLOTS; k++)
        if (W.ops[k].phase == QUEUED && W.ops[k].file == f) return 1;
    return 0;
}

static void push_op(uint32_t opcode, int fd, uint64_t user, uint64_t target_user, int target, int buf, int at) {
    int k = 0;
    while (W.ops[k].phase != FREE) k++;
    struct ratev_op op = {.user = user ? user : UINT64_C(1) << 32 | (uint32_t)(k + 1), .addr = target_user, .len = 2, .offset = 7, .opcode = opcode, .fd = fd};
    struct { _Alignas(8) uint8_t b[2 * sizeof(struct ratev_piece) + sizeof(struct ratev_dgram)]; } data;
    memset(&data, 0, sizeof data);
    size_t len = 0;
    data.b[0] = SENT(k, 0), data.b[1] = SENT(k, 1);
    struct ratev_addr addr = {.family = RATEV_AF_INET, .port = (uint16_t)(1 + k), .bytes = {127, 0, 0, 1}};
    if (sc->may & UNIX) addr = (struct ratev_addr){.family = RATEV_AF_UNIX, .len = 2, .bytes = {0, 'a'}};
    switch (OPCODES[opcode].data) {
    case IN_LEN: len = 2; break;
    case IN_PEER: len = sizeof addr; memcpy(data.b, &addr, len); break;
    case IN_MSG: len = 2 + sizeof addr; memcpy(data.b + 2, &addr, sizeof addr); break;
    case IN_META: len = 2 + sizeof(struct ratev_dgram); memcpy(data.b + 2, &(struct ratev_dgram){.peer = addr, .tos = 1}, sizeof(struct ratev_dgram)); break;
    case IN_TIME: len = 16; memcpy(data.b, (const int64_t[2]){0, 1000}, len); break;
    case IN_PATH: len = 2; memcpy(data.b, "f", 2); op.len = RATEV_O_WRITE; break;
    case IN_PIECES:
    case IN_PIECES_META:
        len = 2 * sizeof(struct ratev_piece);
        for (int i = 0; i < 2; i++) memcpy(data.b + (size_t)i * sizeof(struct ratev_piece), &(struct ratev_piece){W.gathered[i].id, (uint64_t)k, 1}, sizeof(struct ratev_piece));
        if (opcode == RATEV_SENDV) break;
        memcpy(data.b + len, &(struct ratev_dgram){.peer = addr, .tos = 1}, sizeof(struct ratev_dgram));
        len += sizeof(struct ratev_dgram);
        break;
    case OUT_STAT: op.len = 0; break;
    case EVENTS: op.len = opcode == RATEV_POLL ? POLL_MASK : op.len; break;
    default: break;
    }
    // Before the push: one that needs room submits what is queued.
    for (int i = 0; i < SLOTS && opcode == RATEV_CLOSE; i++) W.ops[i].cut |= W.ops[i].phase != FREE && W.ops[i].fd == fd;
    struct op o = {.user = op.user, .phase = QUEUED, .opcode = (uint8_t)opcode, .fd = (int8_t)fd, .file = (int8_t)file_at(fd), .buf = (int8_t)buf, .target = (int8_t)target, .len = 2, .at = (uint8_t)at};
    int r;
    if (buf == NONE) {
        r = ratev_driver_push(W.driver, &op, data.b, len);
        memset(&data, 0xee, sizeof data); // the caller's again: the kernel must never see this
    } else {
        if (OPCODES[opcode].data == IN_LEN) memcpy(W.bufs[buf].ptr + at, data.b, 2);
        r = ratev_driver_push_buf_at(W.driver, &op, W.bufs[buf].id, (size_t)at, 2);
    }
    NOTE("push %s, op #%d, fd %d, user %llx%s: %d\n", KOPS[OPS[opcode].op].name, k, fd, (unsigned long long)op.user, buf == NONE ? "" : ", lent", r);
    if (r == -RATEV_EBUSY) {
        CHECK(W.ring.sq_mask + 1 - (the_driver()->sq_local_tail - W.ring.sq_head) < 1u + (uint32_t)OPCODES[opcode].closes, "push gives -EBUSY with room");
        prune();
    }
    CHECK(r == 0, "push gives %d", r);
    if (buf != NONE) W.bufs[buf].op = (int8_t)k;
    W.pushes--;
    W.ops[k] = o;
    if (target >= 0) W.ops[target].cut = 1;
    if (opcode == RATEV_CLOSE && o.file != NONE) W.files[o.file].closing = 1;
}

static void act_push(int a, int b) {
    push_op((uint32_t)a, b, 0, 0, NONE, NONE, 0);
}

// A NOP or a READABLE under the user of op b.
static void act_twin(int a, int b) {
    push_op((uint32_t)a, a == RATEV_NOP ? 0 : FIRST_FD, W.ops[b].user, 0, NONE, NONE, 0);
}

// The target is the op with data of that user, if there is one: one not taken yet too, which leaves
// the CANCEL nothing to find (CONTRACT.md §10).
static void act_cancel(int a, int b) {
    (void)b;
    for (int i = 0; i < SLOTS; i++)
        if (W.ops[i].user == W.ops[a].user && has_data(W.ops[i].opcode) && W.ops[i].phase != FREE) a = i;
    push_op(RATEV_CANCEL, 0, 0, W.ops[a].user, a, NONE, 0);
}

enum { LENT_SIZE = 4 }; // two ops' bytes

static const uint64_t KEPT[] = {NOTIFY_USER, DATA_TAG, DATA_TAG | 1, POLL_USER, 999};
static void act_cancel_kept(int a, int b) {
    (void)b;
    push_op(RATEV_CANCEL, 0, 0, KEPT[a], NONE, NONE, 0);
}

// From the first byte or the third of lent buffer b % BUFS.
static void act_push_buf(int a, int b) {
    push_op((uint32_t)a, FIRST_FD, 0, 0, NONE, b % BUFS, b / BUFS * 2);
}

static void act_alloc(int a, int b) {
    (void)b;
    CHECK(ratev_buf_alloc(W.driver, W.bufs[a].size = LENT_SIZE, &W.bufs[a].id, &W.bufs[a].ptr) == 0, "buf_alloc fails");
    NOTE("buf_alloc: buffer %d\n", a);
    for (int i = 0; i < W.nreqs; i++) CHECK(W.reqs[i].block != block_of(W.bufs[a].ptr), "buf_alloc lends the memory of %s", op_name(&W.reqs[i]));
    W.bufs[a].live = 1;
    W.bufs[a].op = NONE;
}

// Op k is over: its slot is another's from now on.
static void retire(int k) {
    W.ops[k].phase = FREE;
    for (int i = 0; i < SLOTS; i++) W.ops[i].target = W.ops[i].target == k ? NONE : W.ops[i].target;
}

static void act_free(int a, int b) {
    (void)b;
    int k = W.bufs[a].op;
    int busy = k != NONE && (W.ops[k].phase != REAPED || in_kernel(k, 0));
    int r = ratev_buf_free(W.driver, W.bufs[a].id);
    NOTE("buf_free buffer %d: %d\n", a, r);
    CHECK(r == (busy ? -RATEV_EBUSY : 0), "buf_free gives %d", r);
    if (busy) return;
    W.bufs[a].live = 0;
    if (k != NONE) retire(k);
}

static const struct bound *bounds(int a) {
    const struct bound *w = &sc->waits[a];
    W.wait.min = w->min, W.wait.usec = w->usec, W.wait.ns = w->ns;
    NOTE("wait or poll: min %u, %u us, %lld ns\n", w->min, w->usec, (long long)w->ns);
    return w;
}

static void act_wait(int a, int b) {
    (void)b;
    const struct bound *w = bounds(a);
    CHECK(ratev_driver_wait_min(W.driver, w->min, w->usec, w->ns) == waited, "wait_min gives another result than its wait");
}

// What op k's completion must say, once the kernel said W.ops[k].res.
static int32_t expected(struct op *o) {
    int32_t res = interrupted(o->res) ? -EINTR : o->res;
    if (goes_again(o, res)) return o->cut ? -ECANCELED : -ENOMEM;
    if (o->copied) o->flags |= RATEV_MSG_COPIED;
    if (o->opcode == RATEV_RECV_DGRAM && res > o->len) return o->flags |= RATEV_MSG_TRUNC, o->len;
    if (o->opcode == RATEV_STATX && res == 0) return sizeof(struct ratev_stat);
    return res;
}

// The `r` completions a reap gave, of room for `cap`: those `found`, and no others.
static void reaped_all(const struct ratev_done *done, int r, int cap) {
    uint32_t head = found.head, tail = found.tail;
    __typeof__(&*found.from) from = found.from;
    const struct io_uring_cqe *cqes = found.cqes;
    int n = 0;
    CHECK(r >= 0 && r <= cap && W.ring.cq_head - head <= tail - head, "reap gives %d, and moves the head by %u", r, W.ring.cq_head - head);
    CHECK(W.ring.cq_head == tail || r == cap, "reap leaves completions behind");
    for (uint32_t i = head; i != W.ring.cq_head; i++) {
        int at = (int)(i & W.ring.cq_mask), k = from[at].op;
        if (from[at].source != MAIN) continue;
        struct op *o = &W.ops[k];
        // This one sent it again, which owner_of checked: that request's completion is the op's.
        if (in_kernel(k, 1)) continue;
        int again = goes_again(o, cqes[at].res);
        CHECK(n < r, "op #%d's completion is lost", k);
        o->res = cqes[at].res;
        int32_t want = expected(o);
        // A kernel that takes nothing leaves -ENOMEM, cut or not.
        if (again && want == -ECANCELED && W.took_part && done[n].result == -ENOMEM) want = -ENOMEM;
        CHECK(want != -ENOMEM || !again || o->copied || W.took_part, "op #%d did nothing, and isn't sent again", k);
        CHECK(want != -ECANCELED || o->cut, "op #%d is cancelled, and nobody did", k);
        CHECK(!o->late, "op #%d was sent again after its cancel, or its fd's close", k);
        CHECK(done[n].user == o->user && done[n].result == want, "op #%d's completion is user %llx, %d, not %llx, %d", k, (unsigned long long)done[n].user, done[n].result, (unsigned long long)o->user, want);
        NOTE("  op #%d: %d\n", k, want);
        o->res = want;
        o->phase = REAPED;
        if (!has_data(o->opcode)) retire(k);
        // Its file is no more of its business.
        o->fd = o->file = o->target = NONE;
        o->cut = o->cancelled = 0;
        n++;
    }
    CHECK(n == r, "reap invents a completion of user %llx", (unsigned long long)done[n].user);
}

static void act_reap(int cap, int b) {
    (void)b;
    struct ratev_done done[CQES];
    NOTE("reap(%d)\n", cap);
    int r = ratev_driver_reap(W.driver, done, (size_t)cap);
    reaped_all(done, r, cap);
}

// ratev_driver_poll: the wait's error shows only with nothing reaped.
static void act_poll(int a, int cap) {
    struct ratev_done done[CQES];
    const struct bound *w = bounds(a);
    uint32_t head = W.ring.cq_head;
    int r = ratev_driver_poll(W.driver, done, (size_t)cap, w->min, w->usec, w->ns);
    NOTE("  poll = %d\n", r);
    CHECK(found.head == head, "poll reaps twice, or never");
    CHECK(r >= 0 || r == waited, "poll gives %d, its wait %d", r, waited);
    if (r <= 0) CHECK(r == (waited < 0 ? waited : 0), "poll hides its wait's %d", waited);
    reaped_all(done, r < 0 ? 0 : r, cap);
}

// take of a reaped op the kernel let go of; b: take_buf, into free buffer b.
static void act_take(int k, int b) {
    struct op *o = &W.ops[k];
    uint8_t out[8];
    memset(out, 0xee, sizeof out);
    union { struct ratev_msg msg; struct ratev_dgram dgram; } m;
    memset(&m, 0xee, sizeof m);
    int output = KINDS[OPCODES[o->opcode].data].way == OUTWARD, arrived = output && o->res > 0 ? o->res : 0, r;
    if (b == NONE) {
        r = ratev_driver_take_msg(W.driver, o->user, out, sizeof out, &m, sizeof m);
    } else {
        size_t size;
        uint64_t id;
        uint8_t *ptr;
        r = ratev_driver_take_buf_msg(W.driver, o->user, &id, &ptr, &size, &m, sizeof m);
        if (r >= 0) {
            CHECK(o->buf == NONE || id == W.bufs[b].id, "take_buf gives another buffer than was pushed");
            memcpy(out, ptr + o->at, (size_t)arrived);
            W.bufs[b].id = id, W.bufs[b].ptr = ptr, W.bufs[b].size = size, W.bufs[b].live = 1;
        }
    }
    NOTE("take%s op #%d: %d\n", b == NONE ? "" : "_buf", k, r);
    CHECK(r == arrived, "take of op #%d gives %d, not %d", k, r, arrived);
    if (o->opcode == RATEV_STATX) {
        CHECK(!arrived || *(uint64_t *)out == GOT(k, 0), "a STATX's size is another");
    } else {
        for (int i = 0; i < (int)sizeof out; i++) CHECK(out[i] == (i < arrived ? GOT(k, i) : 0xee), "take of op #%d gives a byte nobody sent it", k);
    }
    if (OPCODES[o->opcode].reports) {
        CHECK(m.msg.flags == (o->res >= 0 ? o->flags : 0), "op #%d's flags are %x, not %x", k, m.msg.flags, o->flags);
        CHECK(o->opcode != RATEV_RECVFROM || o->res < 0 || m.msg.from.port == 1 + k, "op #%d's sender is another", k);
    }
    if (o->buf != NONE) W.bufs[o->buf].op = NONE;
    else if (b != NONE) W.bufs[b].op = NONE;
    retire(k);
}

// begin_close's, for a ratev_close of another thread that has yet to count and close (W.named).
static uint32_t *named;
static void act_close_fd(int fd, int b) {
    (void)b;
    NOTE("ratev_close(%d)\n", fd);
    W.closing_fd = (int8_t)fd;
    CHECK((W.named ? (++*closes_of(fd), sim_close(fd)) : ratev_close(fd)) == 0, "ratev_close fails");
    if (W.named) end_close(named), W.named = 0;
    W.closing_fd = NONE;
    for (int i = 0; i < SLOTS; i++) W.ops[i].cut |= W.ops[i].phase != FREE && W.ops[i].fd == fd;
}

static void act_reuse(int a, int b) {
    (void)a, (void)b;
    W.reuses--;
    // Of the kind of the scenario's last file.
    int last = 2;
    while (sc->files[last] < STREAM) last--;
    int fd = new_file(sc->files[last]);
    NOTE("another file opens as fd %d\n", fd);
}

// Whether the caller may close fd: its own, once.
static int closable(int fd) {
    int f = W.fds[fd];
    return sc->may & CLOSES_FDS && f != NONE && !W.files[f].passed && !W.files[f].closing && !queued_on(f);
}

static void sim_name(void) {
    if (!closable(FIRST_FD) || !choose(2)) return;
    NOTE("  another thread: is about to close fd %d\n", FIRST_FD);
    named = begin_close(FIRST_FD);
    W.named = 1;
}
static void sim_replace(void) {
    if (W.named ? W.locked && !choose(2) : stopped || !closable(FIRST_FD) || !choose(2)) return;
    NOTE("  another thread: ");
    act_close_fd(FIRST_FD, 0);
    act_reuse(0, 0);
}

// drain with timeout a, or none if b, then close: nothing may be left but what the contract says.
static void act_shut(int a, int drain) {
    int r = 0, lent = 0, busy = 0, live = 0, notify = W.notifies > 0;
    if (drain) {
        W.draining = 1;
        NOTE("drain(%d)\n", a);
        r = ratev_driver_drain(W.driver, a);
        NOTE("  = %d\n", r);
        CHECK(r == 0 || (r == -RATEV_ETIME && a >= 0), "drain(%d) gives %d", a, r);
    }
    for (size_t i = 0; i < the_driver()->shared.lent_cap; i++) lent += the_driver()->shared.lent[i].phase == LENT || the_driver()->shared.lent[i].phase == SENDING;
    // Held bytes the kernel may still use are leaked, and no others (CONTRACT.md §11).
    for (int k = 0; k < SLOTS && !drain; k++) busy += has_data(W.ops[k].opcode) && (W.ops[k].phase == QUEUED || W.ops[k].phase == INFLIGHT || (W.ops[k].phase == REAPED && in_kernel(k, 0)));
    W.over = 1;
    NOTE("close\n");
    CHECK(ratev_driver_close(W.driver) == 0, "close fails");
    CHECK(!W.mapped && file_at(RING_FD) == NONE && file_at(EVENT_FD) == NONE, "close leaves the driver's fds or maps");
    for (int i = 0; i < nblocks; i++) live += blocks[i].live;
    CHECK(r || live == lent + busy, "close leaves %d buffers, not %d in the kernel and %d lent", live, busy, lent);
    CHECK(!notify || ratev_driver_notify(W.driver) == -RATEV_EBADF, "a notify reaches a closed driver");
    prune();
}

// ---- One step ---------------------------------------------------------------------------

// What must hold between any two calls.
static void invariants(void) {
    for (int k = 0; k < SLOTS; k++) {
        const struct op *o = &W.ops[k];
        CHECK(o->phase != INFLIGHT || in_kernel(k, 1), "op #%d's completion never comes", k);
        for (int i = 0; i < W.nreqs; i++) CHECK(!o->cancelled || W.reqs[i].op != k || W.reqs[i].state != WAITING, "op #%d waits on after its CANCEL ran", k);
        // One user may name several ops, and only the one with data answers take.
        if (o->phase == FREE || !has_data(o->opcode) || (o->phase == REAPED && !in_kernel(k, 0))) continue;
        int r = ratev_driver_take(W.driver, o->user, NULL, 0);
        CHECK(r == -RATEV_EBUSY, "take of op #%d gives %d while the kernel has its bytes", k, r);
    }
    for (int f = 0; f < FILES; f++) {
        if (!W.files[f].passed) continue;
        int open = 0, reaped = 1;
        for (int fd = 0; fd < FDS; fd++) open |= W.fds[fd] == f;
        for (int k = 0; k < SLOTS; k++) reaped &= W.ops[k].opcode != RATEV_RECVMSG || W.ops[k].phase != INFLIGHT;
        CHECK(!open || !reaped, "an fd that came with a RECVMSG stays open");
    }
}

static struct { void (*run)(int, int); int a, b; } acts[255];
static int nacts;
static void add(void (*run)(int, int), int a, int b) {
    acts[nacts].run = run;
    acts[nacts].a = a;
    acts[nacts++].b = b;
}

static void step(void) {
    nacts = 0;
    // A completion of the kernel's does as well after a push or a take as before it: neither looks at
    // the CQ. So those go first, and until the caller looks again only the kernel moves on.
    int moved = W.moved;
    W.moved = 0;
    struct kstep k[128];
    for (int i = ksteps(k); i-- > 0;) add(act_kernel, i, 0);
    int buf = NONE;
    for (int i = BUFS; i-- > 0;) buf = sc->may & LENDS && !W.bufs[i].live ? i : buf;
    for (int i = 0; i < SLOTS && !moved; i++) {
        const struct op *o = &W.ops[i];
        if (o->phase == REAPED && !in_kernel(i, 0)) {
            add(act_take, i, NONE);
            if (sc->may & LENDS && (o->buf != NONE || buf != NONE)) add(act_take, i, o->buf != NONE ? o->buf : buf);
        }
        if (!W.pushes) continue;
        if ((o->phase == QUEUED || o->phase == INFLIGHT) && sc->may & CANCELS_OPS && o->opcode != RATEV_CANCEL && o->opcode != RATEV_CLOSE && !o->cut) add(act_cancel, i, 0);
        if (sc->may & TWINS && o->phase != FREE && has_data(o->opcode)) add(act_twin, RATEV_NOP, i), add(act_twin, RATEV_READABLE, i);
    }
    for (uint32_t op = 0; op < RATEV_OPCODES && W.pushes && !moved; op++) {
        if (!(sc->ops >> op & 1)) continue;
        if (!KOPS[OPS[op].op].file) { add(act_push, (int)op, 0); continue; }
        if (op == RATEV_STATX) add(act_push, (int)op, AT_FDCWD); // no fd: -EBADF, not the working directory
        if (op == RATEV_CLOSE) add(act_push, (int)op, FDS - 1); // no file there: -EBADF
        for (int fd = FIRST_FD; fd < FDS; fd++) {
            int f = W.fds[fd];
            if (f == NONE || W.files[f].closing || W.files[f].passed) continue;
            if ((W.files[f].kind == LISTENER) != (op == RATEV_ACCEPT) && op != RATEV_CLOSE) continue;
            add(act_push, (int)op, fd);
        }
        for (int i = 0; i < BUFS && sc->may & LENDS; i++)
            if (W.bufs[i].live && W.bufs[i].op == NONE) {
                add(act_push_buf, (int)op, i);
                if (W.bufs[i].size == LENT_SIZE) add(act_push_buf, (int)op, i + BUFS);
            }
    }
    for (int i = 0; i < (int)(sizeof KEPT / sizeof *KEPT) && W.pushes && !moved && sc->may & CANCELS_KEPT; i++) add(act_cancel_kept, i, 0);
    for (int i = 0; i < (int)sc->nwaits; i++) add(act_wait, i, 0);
    for (int i = 0; i < (int)sc->nwaits && sc->may & POLLS_TOO; i++) {
        add(act_poll, i, CQES);
        if (sc->may & ONE_BY_ONE) add(act_poll, i, 1);
    }
    if (ready()) add(act_reap, CQES, 0);
    if (ready() > 1 && sc->may & ONE_BY_ONE) add(act_reap, 1, 0);
    if (W.notifies) add(act_notify, 0, 0);
    for (int fd = FIRST_FD; fd < FDS; fd++)
        if (closable(fd)) add(act_close_fd, fd, 0);
    if (W.reuses && sc->may & REUSES_FDS) add(act_reuse, 0, 0);
    if (buf != NONE && !moved) add(act_alloc, buf, 0);
    for (int i = 0; i < BUFS && sc->may & LENDS && !moved; i++)
        if (W.bufs[i].live) add(act_free, i, 0);
    if (sc->may & DRAINS) add(act_shut, -1, 1), add(act_shut, 5, 1);
    if (sc->may & SHUTS) add(act_shut, 0, 0);
    int a = choose(nacts);
    acts[a].run(acts[a].a, acts[a].b);
    invariants();
    sweep_files();
}

// ---- The explorer -----------------------------------------------------------------------

// The states seen, by hash: open addressing, doubled when half full. And, of each, the least depth
// it was seen at (a deeper bound explores it again) and what its successors were (-c).
static struct seen { uint64_t hash, next; uint32_t depth; } *seen;
static size_t nseen, seen_cap;
static uint64_t steps, states_max = UINT64_MAX;
static int bound = DEPTH, checking, deepest;

static struct seen *look(uint64_t h) {
    if (2 * nseen >= seen_cap) {
        struct seen *old = seen;
        size_t cap = seen_cap;
        seen_cap = cap ? 2 * cap : 1 << 16;
        seen = calloc(seen_cap, sizeof *seen);
        if (!seen) fprintf(stderr, "sim: out of memory\n"), exit(2);
        for (size_t i = 0; i < cap; i++) {
            if (!old[i].hash) continue;
            size_t at = old[i].hash >> 7;
            while (seen[at & (seen_cap - 1)].hash) at++;
            seen[at & (seen_cap - 1)] = old[i];
        }
        free(old);
    }
    size_t at = h >> 7;
    while (seen[at & (seen_cap - 1)].hash && seen[at & (seen_cap - 1)].hash != h) at++;
    return &seen[at & (seen_cap - 1)];
}

static struct frame { struct saved from; struct choices path; } *frames;

// One run of a step from the frame's state, by `now`'s choices.
static int run_step(struct frame *f) {
    restore(&f->from);
    now.n = 0;
    steps++;
    int r = setjmp(stop);
    if (r == RAN) step();
    return r;
}

// The next list of choices after `now`: the last that can be is moved on. Whether there is one.
static int next_choices(void) {
    while (now.n && now.pick[now.n - 1] + 1 == now.of[now.n - 1]) now.n--;
    if (now.n) now.pick[now.n - 1]++;
    given = now.n;
    return now.n;
}

// -c: the sum of what one step can make of the state the driver is in, whatever the order.
static uint64_t futures(struct frame *f) {
    uint64_t sum = 1;
    save(&f->from);
    given = 0;
    do {
        int r = run_step(f);
        uint64_t next = r == RAN ? canon() : (uint64_t)r;
        sum += hash(&next, sizeof next, 2);
    } while (next_choices());
    return sum;
}

// Every state after the one the driver is in, `depth` steps in. Whether a run failed.
static int explore(int depth) {
    if (depth > deepest) deepest = depth;
    if (depth == bound) return 0;
    if (depth == DEPTH - 1) fprintf(stderr, "sim: deeper than %d steps\n", DEPTH), exit(2);
    struct frame *f = &frames[depth];
    save(&f->from);
    given = 0;
    do {
        int r = run_step(f);
        f->path = now;
        if (r == FAILED) return 1;
        if (r == PRUNED) continue;
        uint64_t h = canon();
        struct seen *s = look(h);
        int known = s->hash && s->depth <= (uint32_t)depth;
        if (known && !checking) continue;
        if (!known) {
            nseen += !s->hash;
            s->hash = h;
            s->depth = (uint32_t)depth;
        }
        if (nseen > states_max) fprintf(stderr, "sim: past %llu states\n", (unsigned long long)states_max), exit(3);
        if (checking) {
            uint64_t next = futures(&frames[depth + 1]);
            if (known && next != s->next) return snprintf(failure, sizeof failure, "two states of one name differ in what comes next"), 1;
            s->next = next;
            restore(&frames[depth + 1].from);
        }
        if (!known && explore(depth + 1)) return 1;
        now = f->path;
    } while (next_choices());
    return 0;
}

static void begin(void) {
    memset(&W, 0, sizeof W);
    memset(W.fds, NONE, sizeof W.fds);
    memset(table, 0, sizeof *table);
    memset(lent_serials, 0, sizeof *lent_serials);
    memset(blocks, 0, sizeof blocks);
    nblocks = 0;
    driver_fds[0] = 0;
    W.closing_fd = NONE;
    for (int i = 0; i < SLOTS; i++) W.ops[i].file = NONE;
    for (int i = 0; i < 3 && sc->files[i]; i++) {
        if (sc->files[i] == DUP) W.fds[FIRST_FD + i] = W.fds[FIRST_FD + i - 1];
        else new_file(sc->files[i]);
    }
    W.pushes = sc->pushes, W.notifies = sc->notifies, W.faults = sc->faults, W.reuses = sc->reuses;
    W.varies = (sc->may & VARIES) != 0;
    if (setjmp(stop)) fprintf(stderr, "sim: open: %s\n", failure), exit(2);
    int faults = W.faults;
    W.faults = 0;
    W.driver = ratev_driver_open(SQES);
    W.faults = (uint8_t)faults;
    CHECK(W.driver > 0, "open gives %lld", (long long)W.driver);
    struct ratev_info info;
    if (sc->may & GAUGED) CHECK(ratev_driver_info(W.driver, &info, sizeof info) == sizeof info, "info fails");
    for (int i = 0; i < 2 && sc->ops & (OP(SENDV) | OP(SENDMSG_ZC)); i++) {
        CHECK(ratev_buf_alloc(W.driver, SLOTS, &W.gathered[i].id, &W.gathered[i].ptr) == 0, "buf_alloc fails");
        for (int k = 0; k < SLOTS; k++) W.gathered[i].ptr[k] = SENT(k, i);
    }
    // Which began with the rings, at 0.
    the_driver()->waited = sc->start;
}

static void crashed(int sig) {
    (void)sig;
    fail("the driver crashes");
}

int main(int argc, char **argv) {
    sigaction(SIGSEGV, &(struct sigaction){.sa_handler = crashed, .sa_flags = SA_NODEFER}, NULL);
    uint32_t tried = OP(CANCEL);
    for (size_t i = 0; i < sizeof SCENARIOS / sizeof *SCENARIOS; i++) {
        tried |= SCENARIOS[i].ops;
        if (argc < 2) printf("%s\n", SCENARIOS[i].name);
        else if (!strcmp(argv[1], SCENARIOS[i].name)) sc = &SCENARIOS[i];
    }
    // A new opcode of ratev.h's needs its row of KOPS, OUTCOMES and here.
    if (tried != (UINT32_C(1) << RATEV_OPCODES) - 1) return fprintf(stderr, "sim: opcodes %x are in no scenario\n", ~tried & ((UINT32_C(1) << RATEV_OPCODES) - 1)), 2;
    if (argc < 2) return 0;
    if (!sc) return fprintf(stderr, "sim: no scenario %s\n", argv[1]), 2;
    frames = calloc(DEPTH, sizeof *frames);
    begin();
    if (argc > 3 && !strcmp(argv[2], "-r")) {
        // Steps apart by spaces, a step's choices by dots.
        verbose = 1;
        char *at = argv[3];
        for (int depth = 0, r = RAN; *at && r == RAN; depth++) {
            now.n = 0;
            do now.pick[now.n++] = (uint8_t)strtol(at, &at, 10); while (*at == '.' && at++);
            while (*at == ' ') at++;
            given = now.n;
            save(&frames[0].from);
            printf("%d. ", depth + 1);
            r = run_step(&frames[0]);
            if (r == FAILED) printf("FAILED: %s\n", failure);
        }
        return 0;
    }
    checking = argc > 2 && !strcmp(argv[2], "-c");
    if (argc > 2 && !checking) states_max = strtoull(argv[2], NULL, 10);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int failed = explore(0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("%-16s %s: %zu states, %llu steps, %d deep, %.1f s\n", sc->name, failed ? "FAILED" : "ok", nseen, (unsigned long long)steps, deepest,
           (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    if (!failed) return 0;
    printf("  %s\n", failure);
    fflush(stdout);
    // Again, one step deeper each time, for a shortest trace.
    for (bound = 1, failed = 0; !failed; bound++) {
        begin();
        memset(seen, 0, seen_cap * sizeof *seen);
        nseen = 0;
        failed = explore(0);
    }
    printf("  shortest, %d steps: %s\n  sim %s -r '", bound - 1, failure, sc->name);
    for (int d = 0; d < bound - 1; d++)
        for (int i = 0; i < frames[d].path.n; i++) printf("%d%s", frames[d].path.pick[i], i + 1 < frames[d].path.n ? "." : d + 1 < bound - 1 ? " " : "'\n");
    return 1;
}
