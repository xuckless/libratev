// io_uring backend of the libratev ABI (ratev.h), on raw syscalls. common.c keeps
// the handles, held data and push's checks; this file is the ring.

#define _GNU_SOURCE
// Linux has two backends behind one ABI: epoll.c picks one at the first open, and calls
// this file's hooks by these names (common.h's declarations of them included).
#define backend_open uring_open
#define backend_close uring_close
#define backend_notify uring_notify
#define backend_room uring_room
#define backend_queue uring_queue
#define backend_wait uring_wait
#define backend_reap uring_reap
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

// Linux 6.18's, for headers older than it.
#ifndef RWF_NOSIGNAL
#define RWF_NOSIGNAL 0x100
#endif

// libratev opcode -> io_uring opcode, its per-op flags, its ioprio flags, and whether
// op->offset is a file position; where its bytes go is common.c's OPCODES. Every other SQE
// field is 0 or the driver's own: axiom: no integer from the caller becomes an address,
// so `off` (ACCEPT's and SEND's addr2) passes only for READ, WRITE and FTRUNCATE (its length).
// A new opcode is one row here, one in common.c and one in ratev.h.
static const struct {
    uint8_t op;
    uint32_t op_flags;
    uint16_t ioprio;
    int position;
} OPS[RATEV_OPCODES] = {
    [RATEV_NOP] = {IORING_OP_NOP, 0, 0, 0},
    [RATEV_READ] = {IORING_OP_READ, 0, 0, 1},
    [RATEV_WRITE] = {IORING_OP_WRITE, 0, 0, 1},
    [RATEV_ACCEPT] = {IORING_OP_ACCEPT, SOCK_CLOEXEC, IORING_ACCEPT_DONTWAIT, 0},
    [RATEV_CONNECT] = {IORING_OP_CONNECT, 0, 0, 0},
    [RATEV_RECV] = {IORING_OP_RECV, 0, 0, 0},
    [RATEV_SEND] = {IORING_OP_SEND, MSG_NOSIGNAL, 0, 0},
    [RATEV_CLOSE] = {IORING_OP_CLOSE, 0, 0, 0},
    [RATEV_TIMEOUT] = {IORING_OP_TIMEOUT, 0, 0, 0},
    [RATEV_CANCEL] = {IORING_OP_ASYNC_CANCEL, 0, 0, 0},
    // ACCEPT never waits; READABLE waits instead. ACCEPT's own wait is exclusive, and a
    // connection that lands while one is being cancelled wakes only that one (ISSUES.md, kernel 1).
    [RATEV_READABLE] = {IORING_OP_POLL_ADD, POLLIN, 0, 0},
    [RATEV_SENDTO] = {IORING_OP_SENDMSG, MSG_NOSIGNAL, 0, 0},
    [RATEV_RECVFROM] = {IORING_OP_RECVMSG, 0, 0, 0},
    // Two CQEs: the result (IORING_CQE_F_MORE if a notification follows), then the
    // notification (IORING_CQE_F_NOTIF) once the kernel is done with the buffer.
    [RATEV_SEND_ZC] = {IORING_OP_SEND_ZC, MSG_NOSIGNAL, 0, 0},
    // MSG_TRUNC: the result is the datagram's whole length, which reap cuts and flags. On a
    // TCP socket it would drop the bytes it counts (tcp(7)), so RECV_DGRAM is for datagrams.
    [RATEV_RECV_DGRAM] = {IORING_OP_RECV, MSG_TRUNC, 0, 0},
    // A msghdr with control messages: UDP_SEGMENT, IP_TOS, IP_PKTINFO out; UDP_GRO, the TOS and
    // the packet info back in.
    [RATEV_SENDMSG] = {IORING_OP_SENDMSG, MSG_NOSIGNAL, 0, 0},
    // The fds a peer sends along are close-on-exec until reap closes them.
    [RATEV_RECVMSG] = {IORING_OP_RECVMSG, MSG_CMSG_CLOEXEC, 0, 0},
    // Files (2.5): the kernel runs the blocking ones in its own workers. STATX of the fd itself:
    // an empty path, and the room as its buffer, which reap turns into a ratev_stat.
    [RATEV_OPENAT] = {IORING_OP_OPENAT, 0, 0, 0},
    [RATEV_FSYNC] = {IORING_OP_FSYNC, 0, 0, 0},
    [RATEV_STATX] = {IORING_OP_STATX, AT_EMPTY_PATH, 0, 0},
    [RATEV_FTRUNCATE] = {IORING_OP_FTRUNCATE, 0, 0, 1}, // 6.9
    [RATEV_SHUTDOWN] = {IORING_OP_SHUTDOWN, 0, 0, 0},
    // READABLE, with op->len's events.
    [RATEV_POLL] = {IORING_OP_POLL_ADD, 0, 0, 0},
    [RATEV_SENDV] = {IORING_OP_SENDMSG, MSG_NOSIGNAL, 0, 0},
    [RATEV_SENDMSG_ZC] = {IORING_OP_SENDMSG_ZC, MSG_NOSIGNAL, 0, 0}, // 6.1; its CQEs are SEND_ZC's
};
_Static_assert(RATEV_POLL_READ == POLLIN && RATEV_POLL_WRITE == POLLOUT && RATEV_POLL_PEER_HUP == POLLRDHUP &&
                   RATEV_POLL_ERROR == POLLERR && RATEV_POLL_HUP == POLLHUP,
               "a POLL's result passes unchanged: its CQE doesn't say what op it was");
_Static_assert(sizeof(struct statx) <= STAT_ROOM, "STATX's room holds a statx");

// WRITE's further flag: RWF_NOSIGNAL where the kernel has it, else 0, and a WRITE to a pipe or
// socket nobody reads raises SIGPIPE, as write(2) does (CONTRACT.md §8). Set under `table_lock`, by
// the process's first open that can tell.
static uint32_t write_flags;
static void probe_write_flags(void) {
    static int probed;
    int fds[2];
    if (probed || pipe2(fds, O_CLOEXEC) < 0) return;
    struct iovec iov = {"", 1};
    write_flags = syscall(__NR_pwritev2, fds[1], &iov, 1, -1L, -1L, RWF_NOSIGNAL) == 1 ? RWF_NOSIGNAL : 0;
    probed = 1;
    close(fds[0]);
    close(fds[1]);
}

// A datagram op's msghdr and iovec, in its head's `os`, where they stay while the kernel
// has the op: the kernel writes a RECVFROM's sender's length and its flags back into it.
struct msg {
    struct msghdr hdr;
    struct iovec iov;
};
_Static_assert(sizeof(struct msg) <= sizeof(((struct head *)0)->os), "a head holds the msghdr");

// Setup flags to try, best first. The first that the kernel takes wins;
// the last (none) works on any kernel with IORING_FEAT_SINGLE_MMAP.
static const uint32_t SETUP_FLAGS[] = {
    IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,
    IORING_SETUP_SUBMIT_ALL,
    0,
};

// The io_uring features the driver takes where the kernel has them, each with its own fallback
// and none visible through the ABI. RATEV_URING_OFF, a comma-separated list of their names,
// turns any off, to measure it (docs/IO_URING.md has each one's numbers, and the features
// measured and left out). A new feature is a row here and a bit in `features`.
enum feature { MSG_RING, FEATURES };
static const char *const FEATURE_NAMES[FEATURES] = {
    // notify posts a CQE (IORING_REGISTER_SEND_MSG_RING, 6.13) instead of writing the eventfd,
    // whose READ the next wait then arms again: −27% CPU per cross-thread wake
    [MSG_RING] = "msg_ring",
};
#define HAS(d, f) ((d)->features & (1u << (f)))

// A MSG_RING notify's state: none posted; one posted and not yet reaped; and that, with a
// later notify skipped, which the reap owes a wake. notify moves it under `table_lock`, reap
// back to NONE; NEXT_WAKE is notify's move. Coalesced, so notifies can't pile CQEs up.
enum wake { WAKE_NONE, WAKE_POSTED, WAKE_OWED };
static const uint8_t NEXT_WAKE[] = {[WAKE_NONE] = WAKE_POSTED, [WAKE_POSTED] = WAKE_OWED, [WAKE_OWED] = WAKE_OWED};

const int ZC_COPIES = 0;

// held.op of an op that a CANCEL was pushed for: it isn't sent again.
#define NO_FD UINT32_MAX

// How an op with data is in the kernel. It WAITS there until it can go on. But a datagram that can't
// go at once may lose its bytes there: the kernel copied them before it found the peer full, and sends
// what is left of them, none, once there is room (ISSUES.md, kernel 3). So a datagram's send only
// TRIES (MSG_DONTWAIT), and where that finds no room for a kind that loses its bytes, reap has it wait
// here: it POLLS its fd, a connected Unix socket's, which tells of its peer's room; or, as no fd
// does of a peer that the op names, it PAUSES (a TIMEOUT). Each under the op's own user, for a cancel to
// find. Then it TRIES again.
enum how { WAITS, TRIES, POLLS, PAUSES };

// No op: ends a list.
#define END UINT32_MAX

// An op's place in the list of its fd's ops that may wait: those with data, by their held slot, and
// the polls, by POLL_ID | their record. A CLOSE cancels each by its user, which the kernel looks up; by
// fd it goes through every request of the ring.
#define POLL_ID (UINT32_C(1) << 31)
struct link {
    int32_t fd;      // -1: the op has none, and is in no list
    uint32_t closes; // closes_of fd at push
    uint32_t next, prev;
};

// What reap needs beside its held slot to send an op with data again: by the slot's index.
struct again {
    struct link link;
    uint64_t offset; // op->offset
    uint32_t len;    // op->len, of an OPENAT its flags: the others' is the held bytes'
    uint32_t pause;  // pause_until's
    enum how how;
};

// A READABLE or a POLL in flight, which holds no slot.
struct poll {
    uint64_t user;
    struct link link;
    uint32_t next, prev; // in its user's bucket, for a CANCEL; `next` in the free list
};

// An fd number's ops, until the library closes it.
struct fd_ops {
    uint32_t closes; // 1 + closes_of it, when this was begun: another says it is an older file's
    uint32_t first;  // the last pushed, or END
    uint8_t how;     // 1 + enum how a SEND goes there, once one asked the socket
};

// Whether a signal ended an op. A worker gives some ops' errors raw, as the kernel has them inside
// (ERESTARTSYS .. ERESTART_RESTARTBLOCK), where a system call would have made them EINTR.
#define INTERRUPTED(res) ((res) == -EINTR || ((res) <= -512 && (res) >= -516))

// The driver's own fds, in shared.fds: the ring and the notify eventfd.
enum { RING, EVENT };

// Nothing is kept of an fd at or above this: a CLOSE there cancels by fd.
#define KEPT_FDS (1u << 20)

// Where every driver's eventfd READ writes its count, which nobody reads. Not in the driver: the
// kernel lets go of the READ some time after close (CONTRACT.md §11), and close frees the driver.
static uint64_t notify_count;

struct ratev_driver {
    struct shared shared;
    uint32_t features; // 1 << enum feature, for each in use
    uint8_t wake;   // enum wake, atomic
    // The owner's: a notify no wait that may block has ended for is owed to the next. Its CQE is one
    // if it came after the last such wait returned, where the CQ's tail was `waited`.
    int rewake;
    uint32_t waited;
    // Whether the kernel has min_wait_usec (IORING_FEAT_MIN_TIMEOUT, 6.12): else wait_min ends
    // at the first completion, which its contract allows.
    int min_wait;
    // Whether a read on event_fd is in flight; re-armed by wait after reap sees it.
    int notify_armed;
    // By held slot; room grows it to the held table's size.
    struct again *again;
    size_t again_cap;
    uint32_t waiting, pausing; // how many ops are not WAITS or TRIES, and of them how many PAUSE
    // By fd.
    struct fd_ops *fds;
    uint32_t fds_cap;
    // The polls' records, their free list, and as many buckets, by a hash of the user.
    struct poll *polls;
    uint32_t polls_cap, polls_free;
    uint32_t *buckets;

    void *ring;
    size_t ring_size;
    struct io_uring_sqe *sqes;
    size_t sqes_size;

    uint32_t sq_entries;
    uint32_t sq_mask;
    uint32_t *sq_head;
    uint32_t *sq_tail;
    // Our tail; published to *sq_tail by wait. Ahead of it are pushed, unsubmitted ops.
    uint32_t sq_local_tail;

    uint32_t cq_mask;
    uint32_t *cq_head;
    uint32_t *cq_tail;
    struct io_uring_cqe *cqes;
};

static int sys_setup(uint32_t entries, struct io_uring_params *params) {
    long fd = syscall(__NR_io_uring_setup, entries, params);
    return fd < 0 ? -errno : (int)fd;
}

static int sys_enter(int fd, uint32_t submit, uint32_t min_complete, uint32_t flags, struct io_uring_getevents_arg *arg) {
    long n = syscall(__NR_io_uring_enter, fd, submit, min_complete, flags, arg, arg ? sizeof *arg : 0);
    return n < 0 ? -errno : (int)n;
}

#ifdef RATEV_TEST_HOOKS
// Test builds only (sys/Makefile's driver_test): 1 makes drivers opened after it act as on a
// kernel without min_wait_usec.
int ratev_test_no_min_wait = 0;
#define NO_MIN_WAIT() __atomic_load_n(&ratev_test_no_min_wait, __ATOMIC_RELAXED)
// And 1 makes the opcode probe at open find one missing, as on a kernel older than 6.10.
int ratev_test_probe_fails = 0;
#define PROBE_FAILS() __atomic_load_n(&ratev_test_probe_fails, __ATOMIC_RELAXED)
#else
#define NO_MIN_WAIT() 0
#define PROBE_FAILS() 0
#endif
// The features a driver of the calling thread's took (1 << enum feature each), or -EBADF.
#ifdef RATEV_TEST_HOOKS
int64_t ratev_test_uring_features(int64_t handle);
#endif
// Unmaps and closes what open made.
void backend_close(struct shared *shared) {
    struct ratev_driver *d = (struct ratev_driver *)shared;
    if (d->sqes && d->sqes != MAP_FAILED) munmap(d->sqes, d->sqes_size);
    if (d->ring && d->ring != MAP_FAILED) munmap(d->ring, d->ring_size);
    if (d->shared.fds[EVENT] >= 0) close(d->shared.fds[EVENT]);
    close(d->shared.fds[RING]);
    free(d->again);
    free(d->fds);
    free(d->polls);
    free(d->buckets);
    free(d);
}

struct shared *backend_open(uint32_t entries, int *err) {
    const char *off = getenv("RATEV_URING_OFF");
    uint32_t on = (1u << FEATURES) - 1;
    for (uint32_t f = 0; off && f < FEATURES; f++) {
        size_t n = strlen(FEATURE_NAMES[f]);
        for (const char *at = off; (at = strstr(at, FEATURE_NAMES[f])); at += n)
            if ((at == off || at[-1] == ',') && (at[n] == ',' || !at[n])) on &= ~(1u << f);
    }
    struct io_uring_params params;
    int fd = -RATEV_EINVAL;
    for (size_t i = 0; i < sizeof SETUP_FLAGS / sizeof *SETUP_FLAGS && fd == -RATEV_EINVAL; i++) {
        memset(&params, 0, sizeof params);
        params.flags = SETUP_FLAGS[i];
        // Four at least, for a CLOSE that has more to cancel than the queue has room for; 0 stays 0, which the kernel refuses.
        fd = sys_setup(entries && entries < 4 ? 4 : entries, &params);
    }
    if (fd < 0) {
        *err = fd;
        return NULL;
    }
    // Every opcode of OPS, and ACCEPT's IORING_ACCEPT_DONTWAIT, which came in 6.10 with
    // IORING_FEAT_RECVSEND_BUNDLE: a kernel short of any gives -ENOSYS, so Linux falls back to
    // epoll (CONTRACT.md §9) instead of failing those ops later.
    _Alignas(8) uint8_t probed[sizeof(struct io_uring_probe) + 256 * sizeof(struct io_uring_probe_op)] = {0};
    struct io_uring_probe *probe = (struct io_uring_probe *)probed;
    int has = !PROBE_FAILS() && syscall(__NR_io_uring_register, fd, IORING_REGISTER_PROBE, probe, 256) >= 0 && (params.features & IORING_FEAT_RECVSEND_BUNDLE);
    for (size_t k = 0; k < RATEV_OPCODES && has; k++) has = OPS[k].op <= probe->last_op && (probe->ops[OPS[k].op].flags & IO_URING_OP_SUPPORTED);
    if (!has || !(params.features & IORING_FEAT_SINGLE_MMAP)) {
        close(fd);
        *err = -RATEV_ENOSYS;
        return NULL;
    }
    struct ratev_driver *d = calloc(1, sizeof *d);
    if (!d) {
        close(fd);
        *err = -RATEV_ENOMEM;
        return NULL;
    }
    probe_write_flags();
    d->shared.fds[RING] = fd;
    d->polls_free = END;
    d->features = on;
    d->min_wait = (params.features & IORING_FEAT_MIN_TIMEOUT) && !NO_MIN_WAIT();
    size_t sq_size = params.sq_off.array + params.sq_entries * sizeof(uint32_t);
    size_t cq_size = params.cq_off.cqes + params.cq_entries * sizeof(struct io_uring_cqe);
    d->ring_size = sq_size > cq_size ? sq_size : cq_size;
    d->sqes_size = params.sq_entries * sizeof(struct io_uring_sqe);
    d->ring = mmap(NULL, d->ring_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
    d->sqes = mmap(NULL, d->sqes_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    d->shared.fds[EVENT] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (d->ring == MAP_FAILED || d->sqes == MAP_FAILED || d->shared.fds[EVENT] < 0) {
        *err = -errno;
        backend_close(&d->shared);
        return NULL;
    }

    char *ring = d->ring;
    d->sq_entries = params.sq_entries;
    d->sq_mask = *(uint32_t *)(ring + params.sq_off.ring_mask);
    d->sq_head = (uint32_t *)(ring + params.sq_off.head);
    d->sq_tail = (uint32_t *)(ring + params.sq_off.tail);
    d->sq_local_tail = *d->sq_tail;
    // Slot i of the SQ array always names SQE i, so pushing only moves the tail.
    uint32_t *array = (uint32_t *)(ring + params.sq_off.array);
    for (uint32_t i = 0; i < params.sq_entries; i++) array[i] = i;

    d->cq_mask = *(uint32_t *)(ring + params.cq_off.ring_mask);
    d->cq_head = (uint32_t *)(ring + params.cq_off.head);
    d->cq_tail = (uint32_t *)(ring + params.cq_off.tail);
    d->cqes = (struct io_uring_cqe *)(ring + params.cq_off.cqes);
    return &d->shared;
}

#ifdef RATEV_TEST_HOOKS
int64_t ratev_test_uring_features(int64_t handle) {
    struct ratev_driver *d = (struct ratev_driver *)owned(handle);
    return d ? (int64_t)d->features : -RATEV_EBADF;
}
#endif

int backend_notify(struct shared *shared) {
    struct ratev_driver *d = (struct ratev_driver *)shared;
    // MSG_RING: a CQE of user NOTIFY_USER and result 0, which the eventfd's READ never gives,
    // unless one is posted and not reaped yet. A kernel that refuses it gets the eventfd from
    // then on, whose READ every wait keeps armed.
    if (HAS(d, MSG_RING)) {
        uint8_t was = __atomic_load_n(&d->wake, __ATOMIC_ACQUIRE);
        while (!__atomic_compare_exchange_n(&d->wake, &was, NEXT_WAKE[was], 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
        if (was != WAKE_NONE) return 0;
        struct io_uring_sqe msg = {.opcode = IORING_OP_MSG_RING, .fd = d->shared.fds[RING], .addr = IORING_MSG_DATA, .off = NOTIFY_USER};
        if (syscall(__NR_io_uring_register, -1, IORING_REGISTER_SEND_MSG_RING, &msg, 1) >= 0) return 0;
        // No CQE was posted, so nothing reaps one: notifies under `table_lock` are the only movers.
        __atomic_store_n(&d->wake, WAKE_NONE, __ATOMIC_RELEASE);
        d->features &= ~(1u << MSG_RING);
    }
    uint64_t one = 1;
    // EAGAIN means the counter is already non-zero: a wake is pending anyway.
    return write(d->shared.fds[EVENT], &one, sizeof one) < 0 && errno != EAGAIN ? -errno : 0;
}

// How many SQEs are free.
static uint32_t free_sqes(struct ratev_driver *d) {
    return d->sq_entries - (d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE));
}

// The next SQE, zeroed: one is free.
static inline struct io_uring_sqe *fresh_sqe(struct ratev_driver *d) {
    struct io_uring_sqe *sqe = &d->sqes[d->sq_local_tail & d->sq_mask];
    memset(sqe, 0, sizeof *sqe);
    return sqe;
}

// Or NULL if the queue is full.
static struct io_uring_sqe *next_sqe(struct ratev_driver *d) {
    return free_sqes(d) ? fresh_sqe(d) : NULL;
}

// A CLOSE takes two SQEs: the cancel that cuts its fd's ops off, then the close.
// The ops that may wait on op->fd, which a CLOSE of it cuts off. The others end by themselves.
static const uint8_t ON_FD[RATEV_OPCODES] = {
    [RATEV_READ] = 1, [RATEV_WRITE] = 1, [RATEV_CONNECT] = 1, [RATEV_RECV] = 1, [RATEV_SEND] = 1, [RATEV_READABLE] = 1,
    [RATEV_SENDTO] = 1, [RATEV_RECVFROM] = 1, [RATEV_SEND_ZC] = 1, [RATEV_RECV_DGRAM] = 1, [RATEV_SENDMSG] = 1,
    [RATEV_RECVMSG] = 1, [RATEV_STATX] = 1, [RATEV_POLL] = 1, [RATEV_SENDV] = 1, [RATEV_SENDMSG_ZC] = 1,
};

static uint32_t *bucket_of(struct ratev_driver *d, uint64_t user) {
    return &d->buckets[(user * UINT64_C(0x9E3779B97F4A7C15) >> 32) & (d->polls_cap - 1)];
}

// Puts poll k in its user's bucket.
static inline void name_poll(struct ratev_driver *d, uint32_t k) {
    uint32_t *head = bucket_of(d, d->polls[k].user);
    d->polls[k].next = *head;
    d->polls[k].prev = END;
    if (*head != END) d->polls[*head].prev = k;
    *head = k;
}

static inline struct link *link_of(struct ratev_driver *d, uint32_t id) {
    return id & POLL_ID ? &d->polls[id & ~POLL_ID].link : &d->again[id].link;
}

// What the driver keeps of fd, whose count of closes is `closes`, or NULL.
static inline struct fd_ops *ops_of(struct ratev_driver *d, int fd, uint32_t closes) {
    if ((uint32_t)fd >= d->fds_cap) return NULL;
    struct fd_ops *f = &d->fds[fd];
    if (f->closes != closes + 1) *f = (struct fd_ops){.closes = closes + 1, .first = END};
    return f;
}

// Puts op `id` in the list `f` of its fd, if it has one; unlist takes it out, maybe of the list of an
// older file, which `fds` has forgotten.
static inline void list(struct ratev_driver *d, struct fd_ops *f, uint32_t id, int fd, uint32_t closes) {
    struct link *l = link_of(d, id);
    l->fd = fd;
    l->closes = closes;
    l->next = l->prev = END;
    if (!f) return;
    if (f->first != END) {
        l->next = f->first;
        link_of(d, f->first)->prev = id;
    }
    f->first = id;
}

static inline void unlist(struct ratev_driver *d, uint32_t id) {
    struct link *l = link_of(d, id);
    if (l->next != END) link_of(d, l->next)->prev = l->prev;
    if (l->prev != END) link_of(d, l->prev)->next = l->next;
    else if ((uint32_t)l->fd < d->fds_cap && d->fds[l->fd].closes == l->closes + 1 && d->fds[l->fd].first == id) d->fds[l->fd].first = l->next;
}

// Makes room for what `op` needs kept. Apart: it is rare, and room runs for every push.
static __attribute__((cold, noinline)) int grow(struct ratev_driver *d, const struct ratev_op *op) {
    struct shared *shared = &d->shared;
    if (d->again_cap < shared->held_cap) {
        struct again *grown = realloc(d->again, shared->held_cap * sizeof *grown);
        if (!grown) return -RATEV_ENOMEM;
        d->again = grown;
        d->again_cap = shared->held_cap;
    }
    if (ON_FD[op->opcode] && (uint32_t)op->fd >= d->fds_cap && (uint32_t)op->fd < KEPT_FDS) {
        uint32_t cap = d->fds_cap ? d->fds_cap : 64;
        while (cap <= (uint32_t)op->fd) cap *= 2;
        struct fd_ops *grown = realloc(d->fds, cap * sizeof *grown);
        if (!grown) return -RATEV_ENOMEM;
        memset(grown + d->fds_cap, 0, (cap - d->fds_cap) * sizeof *grown);
        d->fds = grown;
        d->fds_cap = cap;
    }
    if (OPS[op->opcode].op == IORING_OP_POLL_ADD && d->polls_free == END) {
        uint32_t old = d->polls_cap, cap = old ? old * 2 : 64;
        struct poll *grown = realloc(d->polls, cap * sizeof *grown);
        if (!grown) return -RATEV_ENOMEM;
        d->polls = grown;
        uint32_t *buckets = malloc(cap * sizeof *buckets);
        if (!buckets) return -RATEV_ENOMEM;
        free(d->buckets);
        d->buckets = buckets;
        d->polls_cap = cap;
        for (uint32_t k = 0; k < cap; k++) buckets[k] = END;
        for (uint32_t k = 0; k < old; k++) name_poll(d, k);
        for (uint32_t k = old; k < cap; k++) grown[k].next = k + 1 < cap ? k + 1 : END;
        d->polls_free = old;
    }
    return 0;
}

int backend_room(struct shared *shared, const struct ratev_op *op) {
    struct ratev_driver *d = (struct ratev_driver *)shared;
    if (free_sqes(d) <= (uint32_t)OPCODES[op->opcode].closes) return -RATEV_EBUSY;
    int fds = (uint32_t)op->fd >= d->fds_cap && (uint32_t)op->fd < KEPT_FDS && ON_FD[op->opcode];
    int polls = d->polls_free == END && OPS[op->opcode].op == IORING_OP_POLL_ADD;
    return d->again_cap < shared->held_cap || fds || polls ? grow(d, op) : 0;
}

// How `op` goes first. SENDTO and SENDMSG are datagrams; a SEND's or SENDV's socket is asked once, until the
// library closes its number.
static enum how how_first(const struct ratev_op *op, struct fd_ops *f) {
    if (op->opcode == RATEV_SENDTO || op->opcode == RATEV_SENDMSG) return TRIES;
    if (op->opcode != RATEV_SEND && op->opcode != RATEV_SENDV) return WAITS;
    if (!f) return TRIES;
    if (!f->how) {
        int type = SOCK_STREAM;
        socklen_t len = sizeof type;
        getsockopt(op->fd, SOL_SOCKET, SO_TYPE, &type, &len);
        f->how = 1 + (type == SOCK_STREAM || type == SOCK_SEQPACKET ? WAITS : TRIES);
    }
    return f->how - 1;
}

// How a send that found no room goes on: a stream's, and IP's, keep their bytes in the kernel.
static enum how how_on(int fd, const struct held *held) {
    int domain = AF_UNSPEC, type = SOCK_DGRAM;
    socklen_t len = sizeof type;
    getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len);
    getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len);
    int names = OPCODES[held->opcode].head && ((const struct head *)held->bytes)->addr_len;
    return type == SOCK_STREAM || type == SOCK_SEQPACKET || domain == AF_INET || domain == AF_INET6 ? WAITS : domain == AF_UNIX && !names ? POLLS : PAUSES;
}

// Fills `sqe`, zeroed, with `op`, whose bytes `held` has: for push, or for reap to send it again. Inline:
// push runs it for every op, and a call costs it 10 cycles.
static inline __attribute__((always_inline)) void prepare(struct ratev_driver *d, struct io_uring_sqe *sqe, const struct ratev_op *op, struct held *held, enum how how) {
    struct shared *shared = &d->shared;
    sqe->opcode = OPS[op->opcode].op;
    sqe->rw_flags = (__kernel_rwf_t)(OPS[op->opcode].op_flags | (op->opcode == RATEV_WRITE ? write_flags : 0));
    sqe->ioprio = OPS[op->opcode].ioprio;
    sqe->fd = op->fd;
    sqe->off = OPS[op->opcode].position ? op->offset : 0;
    sqe->user_data = held ? op->user | DATA_TAG : op->user;
    if (held) sqe->addr = (uint64_t)(uintptr_t)held->bytes;
    if (how == TRIES) sqe->msg_flags |= MSG_DONTWAIT;
    uint32_t len = held ? (uint32_t)held->len : 0, target = (uint32_t)op->addr;
    switch (OPCODES[op->opcode].data) {
    case NO_DATA:
        if (op->opcode == RATEV_FSYNC && (op->len & RATEV_FSYNC_DATA)) sqe->fsync_flags = IORING_FSYNC_DATASYNC;
        break;
    case IN_PATH:
        sqe->fd = AT_FDCWD;
        sqe->open_flags = (uint32_t)open_flags(op->len);
        sqe->len = (uint32_t)(op->offset & 07777);
        break;
    case OUT_STAT:
        // AT_FDCWD is negative, and an empty path from it the working directory: no fd's.
        if (op->fd < 0) sqe->fd = -1;
        sqe->addr = (uint64_t)(uintptr_t)"";
        sqe->len = STATX_SIZE;
        sqe->off = (uint64_t)(uintptr_t)held->bytes;
        break;
    case IN_LEN: case OUT_LEN: sqe->len = len; break;
    case IN_PEER:
        sqe->off = len;
        // To a Unix socket, in a kernel worker at once: to a full backlog it fails and yet polls as ready,
        // so the ring would try it again and again, and a cancel finds nothing between two tries
        // (ISSUES.md, kernel 2).
        if (((const struct sockaddr *)held->bytes)->sa_family == AF_UNIX) sqe->flags = IOSQE_ASYNC;
        break;
    // The head's msghdr names its sockaddr and the payload after it.
    // SENDMSG's and RECVMSG's name their control messages too.
    case IN_MSG: case OUT_MSG: case IN_META: case OUT_META: case IN_PIECES_META: {
        struct head *head = (struct head *)held->bytes;
        struct msg *m = (struct msg *)head->os;
        struct mhead *mh = held->msg == sizeof *mh ? (struct mhead *)held->bytes : NULL;
        m->iov = (struct iovec){held->bytes + held->msg, held->len};
        m->hdr = (struct msghdr){.msg_name = head->addr_len ? head->addr : NULL, .msg_namelen = (socklen_t)head->addr_len, .msg_iov = &m->iov, .msg_iovlen = 1,
                                 .msg_control = mh && mh->control_len ? mh->control : NULL, .msg_controllen = mh ? mh->control_len : 0};
        if (GATHERS(op->opcode)) {
            struct pieces *p = (struct pieces *)(held->bytes + held->msg);
            m->hdr.msg_iov = (struct iovec *)p->slices;
            m->hdr.msg_iovlen = p->count;
        }
        sqe->addr = (uint64_t)(uintptr_t)&m->hdr;
        sqe->len = 1;
        break;
    }
    case IN_PIECES: {
        struct pieces *p = (struct pieces *)held->bytes;
        struct msghdr *m = (struct msghdr *)p->os;
        *m = (struct msghdr){.msg_iov = (struct iovec *)p->slices, .msg_iovlen = p->count};
        sqe->addr = (uint64_t)(uintptr_t)m;
        sqe->len = 1;
        break;
    }
    case IN_TIME: sqe->len = 1; sqe->off = 0; break;
    case HOW: sqe->len = (uint32_t)SHUT_NATIVE(op->len); break;
    case EVENTS: sqe->poll32_events = POLL_EVENTS(op); break;
    // A target that holds data is known to the kernel by its tagged user. The users the driver
    // keeps name its own ops, and others' tagged: those find nothing, as CUT_USER does.
    case KEY:
        sqe->addr = op->addr == NOTIFY_USER || TAGGED(op->addr) || target == POLL_USER ? CUT_USER : op->addr;
        if (target < shared->held_cap && shared->held[target].bytes && shared->held[target].user == op->addr) {
            sqe->addr |= DATA_TAG;
            shared->held[target].op = NO_FD;
            break;
        }
        // Or it is a poll, known by its record.
        for (uint32_t k = d->polls_cap ? *bucket_of(d, op->addr) : END; k != END; k = d->polls[k].next) {
            if (d->polls[k].user != op->addr) continue;
            sqe->addr = (uint64_t)k << 32 | POLL_USER;
            break;
        }
        break;
    }
}

static int submit(struct ratev_driver *d, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);

// A CLOSE first cancels this driver's ops on its fd number, as the other backends cut them off
// (CONTRACT.md §10): each by its user, those that don't fit in the queue after it was submitted. Where
// no list has them, or the kernel didn't take the queue, one cancel by the fd's file. Hard-linked,
// so the close runs after them whatever they find; reap drops their completions. CUT_USER holds no
// data, so no held slot is touched.
// Apart, as other pushes pay for the registers its calls need. Gives the SQE for the close.
static __attribute__((cold, noinline)) struct io_uring_sqe *cut_off(struct ratev_driver *d, int fd) {
    struct fd_ops *f = ops_of(d, fd, __atomic_load_n(closes_of(fd), __ATOMIC_RELAXED));
    int by_fd = (uint32_t)fd >= KEPT_FDS;
    for (uint32_t id = f ? f->first : END; id != END || by_fd;) {
        if (free_sqes(d) < 3) submit(d, 0, 0, -1);
        by_fd |= free_sqes(d) < 3;
        struct io_uring_sqe *sqe = next_sqe(d);
        sqe->opcode = IORING_OP_ASYNC_CANCEL;
        sqe->flags = IOSQE_IO_HARDLINK;
        sqe->user_data = CUT_USER;
        d->sq_local_tail++;
        if (by_fd) {
            sqe->fd = fd;
            sqe->cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
            break;
        }
        sqe->fd = -1;
        sqe->addr = id & POLL_ID ? (uint64_t)(id & ~POLL_ID) << 32 | POLL_USER : d->shared.held[id].user | DATA_TAG;
        id = link_of(d, id)->next;
    }
    // The cancel can't reach an op that reap will send again: resend sees this.
    uint32_t *closer = begin_close(fd);
    __atomic_add_fetch(closes_of(fd), 1, __ATOMIC_RELAXED);
    end_close(closer);
    return next_sqe(d);
}

void backend_queue(struct shared *shared, const struct ratev_op *op, struct held *held) {
    struct ratev_driver *d = (struct ratev_driver *)shared;
    struct io_uring_sqe *sqe = OPCODES[op->opcode].closes ? cut_off(d, op->fd) : fresh_sqe(d); // room found it free
    enum how how = WAITS;
    int fd = ON_FD[op->opcode] ? op->fd : -1;
    uint32_t closes = fd >= 0 ? __atomic_load_n(closes_of(fd), __ATOMIC_RELAXED) : 0;
    struct fd_ops *f = fd >= 0 ? ops_of(d, fd, closes) : NULL;
    if (held) {
        held->op = (uint32_t)op->fd;
        how = how_first(op, f);
        struct again *again = &d->again[(uint32_t)op->user];
        again->offset = op->offset;
        again->len = (uint32_t)op->len;
        again->pause = 0;
        again->how = how;
        list(d, f, (uint32_t)op->user, fd, closes);
    }
    prepare(d, sqe, op, held, how);
    if (sqe->opcode == IORING_OP_POLL_ADD) {
        uint32_t k = d->polls_free;
        d->polls_free = d->polls[k].next;
        d->polls[k].user = op->user;
        name_poll(d, k);
        list(d, f, POLL_ID | k, fd, closes);
        sqe->user_data = (uint64_t)k << 32 | POLL_USER;
    }
    d->sq_local_tail++;
}

// Hands the kernel everything it hasn't consumed, so ops left by an enter that failed go
// too, and waits for `min_complete` completions, or for one past `min_usec`, or for `max_ns`.
// Without the kernel's min_wait_usec, one completion ends it. With neither time, a plain enter.
static int submit(struct ratev_driver *d, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    uint32_t pending = d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE);
    __atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELEASE);
    if (min_usec && !d->min_wait && min_complete > 1) min_complete = 1;
    // The kernel applies max_ns only once min_usec has passed.
    if (max_ns >= 0 && min_usec > (uint64_t)max_ns / 1000) min_usec = (uint32_t)(max_ns / 1000);
    struct __kernel_timespec max = {max_ns / 1000000000, max_ns % 1000000000};
    struct io_uring_getevents_arg arg = {
        .min_wait_usec = d->min_wait ? min_usec : 0,
        .ts = max_ns >= 0 ? (uint64_t)(uintptr_t)&max : 0,
    };
    int ext = min_complete && (arg.min_wait_usec || arg.ts);
    // GETEVENTS also runs deferred task work, which posts completions.
    int n = sys_enter(d->shared.fds[RING], pending, min_complete, IORING_ENTER_GETEVENTS | (ext ? IORING_ENTER_EXT_ARG : 0), ext ? &arg : NULL);
    // The time bound passing is no error.
    return n == -ETIME ? 0 : n;
}

int backend_wait(struct shared *shared, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct ratev_driver *d = (struct ratev_driver *)shared;
    // A wait without the notify read armed can't be woken: a full queue goes in first
    // to make room for it.
    int first = !d->notify_armed && !next_sqe(d) ? submit(d, 0, 0, -1) : 0;
    if (first < 0) return first;
    struct io_uring_sqe *sqe = d->notify_armed ? NULL : next_sqe(d);
    // A queue the kernel didn't take leaves it unarmed until the next wait.
    if (sqe) {
        sqe->opcode = IORING_OP_READ;
        sqe->fd = d->shared.fds[EVENT];
        sqe->addr = (uint64_t)(uintptr_t)&notify_count;
        sqe->len = sizeof notify_count;
        sqe->off = (uint64_t)-1;
        sqe->user_data = NOTIFY_USER;
        d->sq_local_tail++;
        d->notify_armed = 1;
    }
    // A notify a reap owes ends this wait at once; and one that may not block asks for nothing, or the
    // kernel would set a timer for no time at all.
    uint32_t want = d->rewake || !max_ns ? 0 : min_complete;
    // A timed driver submits first, so that the time is what it blocked, not its ops' work.
    int block = 1, timed = d->shared.timed && want;
    if (timed) {
        int sent = submit(d, 0, 0, -1);
        if (sent < 0) return sent;
        first += sent;
        block = __atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE) - *d->cq_head < want;
    }
    uint64_t since = timed && block ? ratev_clock_ns() : 0;
    int rest = block ? submit(d, want, min_usec, max_ns) : 0;
    if (since) d->shared.idle_ns += ratev_clock_ns() - since;
    if (rest < 0) return rest;
    // Every notify up to now ended this wait, or came with what did; one that couldn't block
    // leaves them to the next.
    if (min_complete && max_ns) {
        d->rewake = 0;
        d->waited = __atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE);
    }
    return first + rest;
}

// What sends a zero-copy op's bytes from a copy.
static const uint8_t COPIES[RATEV_OPCODES] = {[RATEV_SEND_ZC] = IORING_OP_SEND, [RATEV_SENDMSG_ZC] = IORING_OP_SENDMSG};

// Submits the op with data `held` of `user` again, from the same bytes, a zero-copy one from a copy: 0
// if it went, else the op's result. -ECANCELED if its fd was closed, or it was cancelled, while no op
// of it was in the kernel for that to find: the number may name another file by now. -ENOMEM if the
// kernel didn't take it. Submitted with closes stopped, so none comes between the check and the
// kernel's hold on the file. Or, for one that found no room (`full`), what it waits by: enum how.
static __attribute__((cold, noinline)) int32_t resend(struct ratev_driver *d, uint64_t user, struct held *held, int full) {
    if (held->op == NO_FD) return -RATEV_ECANCELED;
    if (!free_sqes(d)) submit(d, 0, 0, -1);
    struct io_uring_sqe *sqe = next_sqe(d);
    if (!sqe) return -RATEV_ENOMEM;
    struct again *again = &d->again[(uint32_t)user];
    uint32_t opcode = held->opcode;
    struct __kernel_timespec at;
    int32_t result = -RATEV_ECANCELED;
    lock_table();
    stop_closes();
    // An OPENAT has no fd for a close to take.
    if (opcode == RATEV_OPENAT || (!is_closing((int)held->op) && __atomic_load_n(closes_of((int)held->op), __ATOMIC_RELAXED) == again->link.closes)) {
        again->how = full ? how_on((int)held->op, held) : again->how == WAITS && !COPIES[opcode] ? WAITS : TRIES;
        switch (again->how) {
        case WAITS:
        case TRIES:
            prepare(d, sqe, &(struct ratev_op){.user = user, .opcode = opcode, .fd = (int32_t)held->op, .len = again->len, .offset = again->offset}, held, again->how);
            // An interrupted connect goes on by itself: only one that blocks waits for that to end.
            if (opcode == RATEV_CONNECT) sqe->flags = IOSQE_ASYNC;
            if (COPIES[opcode]) sqe->opcode = COPIES[opcode];
            break;
        case POLLS:
            *sqe = (struct io_uring_sqe){.opcode = IORING_OP_POLL_ADD, .fd = (int32_t)held->op, .poll32_events = POLLOUT, .user_data = user | DATA_TAG};
            break;
        case PAUSES: {
            uint64_t until = pause_until(&again->pause, d->pausing);
            at = (struct __kernel_timespec){(int64_t)(until / 1000000000), (int64_t)(until % 1000000000)};
            // The kernel reads the time as it takes the SQE, below.
            *sqe = (struct io_uring_sqe){.opcode = IORING_OP_TIMEOUT, .fd = -1, .addr = (uint64_t)(uintptr_t)&at, .len = 1, .timeout_flags = IORING_TIMEOUT_ABS, .user_data = user | DATA_TAG};
            break;
        }
        }
        d->sq_local_tail++;
        submit(d, 0, 0, -1);
        // The queue goes in order, so anything left has this op last: it is taken back.
        result = d->sq_local_tail == __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE) ? 0 : -RATEV_ENOMEM;
        if (result) d->sq_local_tail--;
        else if (COPIES[opcode]) held->flags |= RATEV_MSG_COPIED;
        if (!result) d->waiting += again->how >= POLLS, d->pausing += again->how == PAUSES;
    }
    let_closes();
    unlock_table();
    return result;
}

// The ops whose completion says more than its result, or needs one made of what the kernel wrote.
static const uint8_t REPORTS[RATEV_OPCODES] = {
    [RATEV_SEND_ZC] = 1, [RATEV_SENDMSG_ZC] = 1, [RATEV_RECVFROM] = 1, [RATEV_RECVMSG] = 1, [RATEV_RECV_DGRAM] = 1, [RATEV_STATX] = 1,
};

// Such an op's result, from the kernel's, and its flags for take_msg.
static __attribute__((noinline)) int32_t report(struct held *held, int32_t result, uint32_t *flags) {
    switch (held->opcode) {
    case RATEV_SEND_ZC:
    case RATEV_SENDMSG_ZC: *flags = held->flags & RATEV_MSG_COPIED; break;
    // Its sender and truncation, and a RECVMSG's control messages, from the msghdr the kernel wrote back.
    case RATEV_RECVFROM:
    case RATEV_RECVMSG: {
        struct head *h = (struct head *)held->bytes;
        struct msg *m = (struct msg *)h->os;
        h->addr_len = (int32_t)m->hdr.msg_namelen;
        *flags = m->hdr.msg_flags & MSG_TRUNC ? RATEV_MSG_TRUNC : 0;
        if (held->opcode == RATEV_RECVFROM) break;
        ((struct mhead *)held->bytes)->control_len = (uint32_t)m->hdr.msg_controllen;
        // A failed one's control bytes are an earlier op's.
        if (result >= 0) close_rights((struct mhead *)held->bytes);
        break;
    }
    // MSG_TRUNC made its result the datagram's whole length: cut to the buffer, and flagged.
    case RATEV_RECV_DGRAM:
        if (result <= (int64_t)held->len) break;
        *flags = RATEV_MSG_TRUNC;
        return (int32_t)held->len;
    // Its statx, as the ratev_stat that take copies out.
    case RATEV_STATX: {
        if (result < 0) break;
        struct statx sx;
        memcpy(&sx, held->bytes, sizeof sx);
        memcpy(held->bytes, &(struct ratev_stat){sx.stx_size}, sizeof(struct ratev_stat));
        return sizeof(struct ratev_stat);
    }
    default: break;
    }
    return result;
}

int backend_reap(struct shared *shared, struct ratev_done *out, size_t cap) {
    struct ratev_driver *d = (struct ratev_driver *)shared;
    uint32_t head = *d->cq_head;
    uint32_t tail = __atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE);
    size_t n = 0;
    for (; head != tail && n < cap && n < INT32_MAX; head++) {
        struct io_uring_cqe *cqe = &d->cqes[head & d->cq_mask];
        // The eventfd's READ (8 bytes, or an error), or a MSG_RING notify (0).
        if (cqe->user_data == NOTIFY_USER) {
            int owed = (int32_t)(head - d->waited) >= 0;
            if (cqe->res) d->notify_armed = 0;
            else owed |= __atomic_exchange_n(&d->wake, WAKE_NONE, __ATOMIC_ACQ_REL) == WAKE_OWED;
            d->rewake |= owed;
            continue;
        }
        if (cqe->user_data == CUT_USER) continue;
        uint64_t user = TAGGED(cqe->user_data) ? cqe->user_data & ~DATA_TAG : cqe->user_data;
        // A SEND_ZC's notification: the kernel let go of its buffer. No completion of its own;
        // the held slot is still the op's, since take refused it until now. It may come
        // before the CQE that announces it: the count goes below 0 until that one comes.
        if (TAGGED(cqe->user_data) && (cqe->flags & IORING_CQE_F_NOTIF)) {
            struct held *zc = held_of(&d->shared, user);
            if (zc && --zc->notifs == 0 && zc->phase == NOTIFYING) zc->phase = FREED;
            continue;
        }
        struct held *held = TAGGED(cqe->user_data) ? held_of(&d->shared, user) : NULL;
        int32_t result = cqe->res;
        uint32_t flags = 0;
        if (held && (cqe->flags & IORING_CQE_F_MORE)) held->notifs++;
        // Maybe it isn't done: one test for all the ways, as nearly every op is.
        if (result < 0 && INTERRUPTED(result)) result = -RATEV_EINTR;
        if (held && (result < 0 || d->waiting)) {
            // A SEND_ZC that couldn't pin its pages (RLIMIT_MEMLOCK) goes again as a SEND from the
            // same bytes, once: its completion is that SEND's, flagged as copied. And a kernel worker's op
            // ends with a signal both when a cancel sends it one, and when the kernel woke the worker for
            // a reason of its own: resend tells which. Nothing was done yet, so it goes again
            // (CONTRACT.md §8, "Interrupted ops").
            int unpinned = COPIES[held->opcode] && result == -RATEV_ENOMEM && !(held->flags & RATEV_MSG_COPIED);
            // A datagram that found no room, and one that waited for some here, aren't done either.
            enum how how = d->again[(uint32_t)user].how;
            int full = how == TRIES && result == -RATEV_EAGAIN, waited = how >= POLLS && result != -RATEV_ECANCELED;
            d->waiting -= how >= POLLS;
            d->pausing -= how == PAUSES;
            if ((unpinned || result == -RATEV_EINTR || full || waited) && !(result = resend(d, user, held, full))) continue;
        }
        if (held) {
            if (REPORTS[held->opcode]) result = report(held, result, &flags);
            unlist(d, (uint32_t)user);
            let_go(held, result, flags);
            if (held->notifs > 0) held->phase = NOTIFYING;
        } else if ((uint32_t)cqe->user_data == POLL_USER) {
            uint32_t k = (uint32_t)(cqe->user_data >> 32);
            struct poll *p = &d->polls[k];
            user = p->user;
            unlist(d, POLL_ID | k);
            if (p->next != END) d->polls[p->next].prev = p->prev;
            *(p->prev != END ? &d->polls[p->prev].next : bucket_of(d, user)) = p->next;
            p->next = d->polls_free;
            d->polls_free = k;
        }
        out[n++] = (struct ratev_done){.user = user, .result = result, .flags = cqe->flags};
    }
    // Behind the head, `waited` says the same of every CQE to come, and never laps it.
    if ((int32_t)(head - d->waited) > 0) d->waited = head;
    __atomic_store_n(d->cq_head, head, __ATOMIC_RELEASE);
    return (int)n;
}
