// Checks outcomes.h against this machine's kernel: random requests, as uring.c makes them, on real
// sockets, pipes and files, with peers that send, stop reading or hang up, cancels and closes. Each
// completion must be one the tables allow after what came before it, else the simulator (sim.c)
// never tried the driver against something Linux does. Then it says which rows it never saw: those
// rest on their source alone.
//
//   real [ROUNDS] [SEED]
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>

#include "outcomes.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define ROWS(table) (sizeof table / sizeof *table)
#define DIE(...) do { fprintf(stderr, "real: " __VA_ARGS__); fprintf(stderr, "\n"); exit(1); } while (0)
#define NEED(call) ({ long r_ = (long)(call); if (r_ < 0) DIE("%s: %s", #call, strerror(errno)); (int)r_; })

enum { ENTRIES = 32, REQS = 24, BYTES = 2, MANY = 1 << 20, CUTTER = 1000, NOTIFY };

static int ring;
static uint32_t *sq_tail, sq_mask, *cq_head, *cq_tail, cq_mask, queued;
static struct io_uring_sqe *sqes;
static struct io_uring_cqe *cqes;

static void open_ring(void) {
    struct io_uring_params p = {.flags = IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN};
    ring = NEED(syscall(__NR_io_uring_setup, ENTRIES, &p));
    size_t size = p.cq_off.cqes + p.cq_entries * sizeof *cqes, sq = p.sq_off.array + p.sq_entries * 4;
    char *at = mmap(NULL, size > sq ? size : sq, PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQ_RING);
    sqes = mmap(NULL, p.sq_entries * sizeof *sqes, PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQES);
    if (at == MAP_FAILED || sqes == MAP_FAILED) DIE("mmap");
    sq_tail = (uint32_t *)(at + p.sq_off.tail);
    sq_mask = p.sq_entries - 1;
    cq_head = (uint32_t *)(at + p.cq_off.head);
    cq_tail = (uint32_t *)(at + p.cq_off.tail);
    cq_mask = p.cq_entries - 1;
    cqes = (struct io_uring_cqe *)(at + p.cq_off.cqes);
    for (uint32_t i = 0; i <= sq_mask; i++) ((uint32_t *)(at + p.sq_off.array))[i] = i;
}

static struct io_uring_sqe *sqe(uint8_t op, int fd, uint64_t user) {
    struct io_uring_sqe *s = &sqes[(*sq_tail + queued++) & sq_mask];
    *s = (struct io_uring_sqe){.opcode = op, .fd = fd, .user_data = user};
    return s;
}

// Submits what is queued, and waits for `min` completions or a millisecond: enter's result.
static int enter(uint32_t min) {
    struct __kernel_timespec ms = {0, 1000000};
    struct io_uring_getevents_arg arg = {.ts = (uint64_t)(uintptr_t)&ms};
    uint32_t n = queued;
    __atomic_store_n(sq_tail, *sq_tail + queued, __ATOMIC_RELEASE);
    queued = 0;
    long r = syscall(__NR_io_uring_enter, ring, n, min, IORING_ENTER_GETEVENTS | (min ? IORING_ENTER_EXT_ARG : 0), min ? &arg : NULL, min ? sizeof arg : 0);
    return r < 0 ? -errno : (int)r;
}

// A request, by its user: the states it may be in, for all the kernel said yet.
static struct req {
    uint8_t op, busy;
    uint32_t states;
    int target; // an ASYNC_CANCEL's
    int file;   // which of `files` it acts on
    enum where where;
    int trunc, len;
    uint32_t events; // POLL_ADD's
    union {
        uint8_t bytes[4096]; // whole pages for SEND_ZC
        struct statx stx;
        struct sockaddr_un un;
        struct __kernel_timespec ts;
        struct { struct msghdr hdr; struct iovec iov; struct sockaddr_storage name; uint8_t data[BYTES]; } msg;
    } mem;
} reqs[REQS];
enum { NONE = -1 };
static unsigned long outcomes_seen[ROWS(OUTCOMES)], cancels_seen[ROWS(CANCELS)];
static unsigned rounds_seed;

static int pick(int n) {
    return (int)((unsigned)rand_r(&rounds_seed) >> 8) % n;
}

// Whether row o's result is `res`. An error the driver treats as any other may stand for any other.
static int is(const struct outcome *o, const struct req *r, int32_t res) {
    static const int32_t SPECIAL[] = {-ENOMEM, -EINTR, -ECANCELED, -ETIME, -EAGAIN};
    for (size_t i = 0; i < ROWS(SPECIAL); i++)
        if (res == SPECIAL[i] || o->res == SPECIAL[i]) return res == o->res;
    switch (o->res) {
    case FULL: return res == r->len;
    case SHORT: return res > 0 && res < r->len;
    case LONG: return r->trunc && res > r->len;
    case NEW_FD: return res >= 0;
    // An event asked for, and beside it none but those that come unasked.
    case MASK: return res > 0 && res & (int32_t)r->events && !(res & ~(int32_t)(r->events | POLLERR | POLLHUP | POLLRDHUP));
    case POLLERR | POLLHUP: return res > 0 && res & o->res && !(res & ~(o->res | POLLRDHUP));
    default: return o->res < 0 ? res < 0 : res == o->res;
    }
}

static const char *name(const struct req *r) {
    return KOPS[r->op].name;
}

// A CQE of a request: moves its states on by the rows that allow it.
static void completed(struct req *r, int32_t res, uint32_t flags) {
    uint32_t next = 0;
    flags &= IORING_CQE_F_MORE | IORING_CQE_F_NOTIF;
    if (!r->busy) DIE("%s completes twice: %d, flags %x", name(r), res, flags);
    for (size_t o = 0; o < ROWS(OUTCOMES); o++) {
        const struct outcome *row = &OUTCOMES[o];
        if ((row->op != ROW_OP(r->op) && (row->op != ANY || ROW_OP(r->op) == IORING_OP_SEND_ZC)) || !(row->from & r->states)) continue;
        if (row->flags != flags || (!(flags & IORING_CQE_F_NOTIF) && !is(row, r, res))) continue;
        outcomes_seen[o]++;
        next |= IN(row->next == POSTING && r->op == IORING_OP_CLOSE ? GONE : row->next);
    }
    // POSTING's: the result a notification came before.
    if (r->states & IN(POSTING) && flags == IORING_CQE_F_MORE) next |= IN(GONE);
    if (!next) DIE("no row allows %s: %d, flags %x, in states %x", name(r), res, flags, r->states);
    r->states = next;
    r->busy = next != IN(GONE);
}

// What cancel `by` said of request r.
static void cancelled(struct req *r, int32_t res) {
    uint32_t next = 0;
    if (r->states == IN(GONE) || r->states & (IN(KEEPING) | IN(CUT))) {
        if (res != -ENOENT && res != -EALREADY) DIE("a cancel of a %s that is over: %d", name(r), res);
        return;
    }
    for (size_t c = 0; c < ROWS(CANCELS); c++) {
        if ((CANCELS[c].where != r->where && (r->where != RETRIED || CANCELS[c].where != WORKER)) || !(CANCELS[c].from & r->states) || CANCELS[c].res != res) continue;
        cancels_seen[c]++;
        next |= IN(CANCELS[c].next);
    }
    if (r->where == INLINE && res == -ENOENT) next = r->states;
    if (!next) DIE("no row allows a cancel of %s: %d, in states %x", name(r), res, r->states);
    r->states = next;
}

// The completions so far. A cancel's says what its target's may be, and both may come in one batch in
// either order: the cancels first.
static void reap(void) {
    uint32_t tail = __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE);
    for (int cancels = 1; cancels >= 0; cancels--) {
        for (uint32_t i = *cq_head; i != tail; i++) {
            struct io_uring_cqe *c = &cqes[i & cq_mask];
            if (c->user_data >= CUTTER) continue;
            struct req *r = &reqs[c->user_data];
            if ((r->op == IORING_OP_ASYNC_CANCEL) != cancels) continue;
            if (cancels) {
                r->busy = 0;
                cancelled(&reqs[r->target], c->res);
                continue;
            }
            if ((r->op == IORING_OP_OPENAT || r->op == IORING_OP_ACCEPT) && c->res >= 0) close(c->res);
            completed(r, c->res, c->flags);
        }
    }
    __atomic_store_n(cq_head, tail, __ATOMIC_RELEASE);
}

// What a round's requests act on, and the peer of each that has one.
enum { TCP, UNIX, UDP, PIPE_OUT, PIPE_IN, DISK, LISTEN, FULL_UNIX, FULL_DGRAM, LISTENED, KINDS };
static struct { int fd, peer; } files[KINDS];
static struct sockaddr_in listened;
static struct sockaddr_un full = {.sun_family = AF_UNIX}, full_dgram = {.sun_family = AF_UNIX};

// The opcodes, and the files each may be asked of.
static const struct { uint8_t op; uint32_t files; } ASKS[] = {
    {IORING_OP_NOP, 1u << TCP},
    {IORING_OP_READ, 1u << TCP | 1u << PIPE_IN | 1u << DISK},
    {IORING_OP_WRITE, 1u << TCP | 1u << PIPE_OUT | 1u << DISK},
    {IORING_OP_RECV, 1u << TCP | 1u << UNIX | 1u << UDP},
    {IORING_OP_SEND, 1u << TCP | 1u << UNIX | 1u << UDP},
    {IORING_OP_SEND_ZC, 1u << TCP | 1u << UDP},
    {IORING_OP_SENDMSG_ZC, 1u << TCP | 1u << UDP},
    {IORING_OP_RECVMSG, 1u << UDP | 1u << UNIX},
    {IORING_OP_SENDMSG, 1u << UDP | 1u << UNIX | 1u << FULL_DGRAM},
    {IORING_OP_POLL_ADD, 1u << TCP | 1u << UNIX | 1u << PIPE_IN | 1u << PIPE_OUT | 1u << LISTEN},
    {IORING_OP_ACCEPT, 1u << LISTEN},
    {IORING_OP_CONNECT, 1u << FULL_UNIX | 1u << LISTENED},
    {IORING_OP_TIMEOUT, 1u << TCP},
    {IORING_OP_OPENAT, 1u << TCP},
    {IORING_OP_FSYNC, 1u << DISK | 1u << PIPE_IN},
    {IORING_OP_STATX, 1u << DISK | 1u << TCP},
    {IORING_OP_FTRUNCATE, 1u << DISK | 1u << PIPE_IN},
    {IORING_OP_SHUTDOWN, 1u << TCP | 1u << UNIX | 1u << LISTENED},
};

// What a POLL_ADD asks for.
static const uint32_t MASKS[] = {POLLIN, POLLOUT, POLLRDHUP, POLLIN | POLLOUT, POLLIN | POLLRDHUP, POLLOUT | POLLRDHUP};

static int tcp_pair(int *peer) {
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
    socklen_t len = sizeof at;
    int listener = NEED(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    NEED(bind(listener, (struct sockaddr *)&at, len));
    NEED(listen(listener, 1));
    NEED(getsockname(listener, (struct sockaddr *)&at, &len));
    int fd = NEED(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    // Small, so that a send waits.
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &(int){1}, sizeof(int));
    NEED(connect(fd, (struct sockaddr *)&at, len));
    *peer = NEED(accept(listener, NULL, NULL));
    close(listener);
    return fd;
}

static void open_files(void) {
    int two[2];
    files[TCP].fd = tcp_pair(&files[TCP].peer);
    NEED(socketpair(AF_UNIX, pick(2) ? SOCK_STREAM : SOCK_DGRAM, 0, two));
    files[UNIX].fd = two[0], files[UNIX].peer = two[1];
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}}, to = at;
    socklen_t len = sizeof at;
    for (int i = 0; i < 2; i++) NEED(bind(two[i] = NEED(socket(AF_INET, SOCK_DGRAM, 0)), (struct sockaddr *)&at, sizeof at));
    NEED(getsockname(two[0], (struct sockaddr *)&at, &len));
    NEED(getsockname(two[1], (struct sockaddr *)&to, &len));
    NEED(connect(two[0], (struct sockaddr *)&to, len));
    NEED(connect(two[1], (struct sockaddr *)&at, len));
    files[UDP].fd = two[0], files[UDP].peer = two[1];
    NEED(pipe(two));
    files[PIPE_IN].fd = two[0], files[PIPE_IN].peer = two[1];
    NEED(pipe(two));
    files[PIPE_OUT].fd = two[1], files[PIPE_OUT].peer = two[0];
    fcntl(two[1], F_SETPIPE_SZ, 4096);
    files[DISK].fd = NEED(open("/tmp", O_TMPFILE | O_RDWR, 0600)), files[DISK].peer = NONE;
    files[LISTEN].fd = NEED(socket(AF_INET, SOCK_STREAM, 0)), files[LISTEN].peer = NEED(socket(AF_INET, SOCK_STREAM, 0));
    NEED(listen(files[LISTEN].fd, 1));
    NEED(getsockname(files[LISTEN].fd, (struct sockaddr *)&at, &len));
    if (pick(2)) NEED(connect(files[LISTEN].peer, (struct sockaddr *)&(struct sockaddr_in){.sin_family = AF_INET, .sin_port = at.sin_port, .sin_addr = {htonl(INADDR_LOOPBACK)}}, len));
    files[FULL_UNIX].fd = NEED(socket(AF_UNIX, SOCK_STREAM, 0)), files[FULL_UNIX].peer = NONE;
    // To the listener, or to a number nobody listens on.
    files[LISTENED].fd = NEED(socket(AF_INET, SOCK_STREAM, 0)), files[LISTENED].peer = NONE;
    listened = at;
    if (pick(2)) listened.sin_port = htons(1);
    files[FULL_DGRAM].fd = NEED(socket(AF_UNIX, SOCK_DGRAM, 0)), files[FULL_DGRAM].peer = NONE;
}

// Something the peers do: bytes sent, or taken so that a send can go on, or a hang-up.
static void peers(void) {
    static uint8_t junk[8192];
    int k = pick(KINDS), peer = files[k].peer;
    if (peer == NONE || k == LISTEN) return;
    signal(SIGPIPE, SIG_IGN); // the peers' own: a request may raise none
    switch (pick(4)) {
    case 0: if (k != PIPE_OUT && write(peer, junk, (size_t)(1 + pick(3))) < 0) {} break;
    case 1: if (k != PIPE_IN && fcntl(peer, F_SETFL, O_NONBLOCK) == 0 && read(peer, junk, sizeof junk) < 0) {} break;
    // Its own socket full, so its sends wait.
    case 2: if (k != PIPE_IN && k != UDP && fcntl(files[k].fd, F_SETFL, O_NONBLOCK) == 0) while (write(files[k].fd, junk, sizeof junk) > 0) {} fcntl(files[k].fd, F_SETFL, 0); break;
    case 3:
        if (k == TCP) setsockopt(peer, SOL_SOCKET, SO_LINGER, &(struct linger){pick(2), 0}, sizeof(struct linger));
        close(peer);
        files[k].peer = NONE;
    }
    signal(SIGPIPE, SIG_DFL);
}

static void ask(int user) {
    struct req *r = &reqs[user];
    int a = pick(ROWS(ASKS)), k;
    do k = pick(KINDS); while (!(ASKS[a].files >> k & 1));
    r->op = ASKS[a].op, r->busy = 1, r->file = k, r->trunc = 0, r->len = BYTES;
    r->states = IN(KOPS[r->op].start);
    // A request whose event is there already ends at once, as one on its way.
    if (r->states & IN(WAITING)) r->states |= IN(COMING);
    memset(&r->mem, 'x', sizeof r->mem);
    struct io_uring_sqe *s = sqe(r->op, files[k].fd, (uint64_t)user);
    s->addr = (uint64_t)(uintptr_t)&r->mem;
    s->len = BYTES;
    switch (r->op) {
    case IORING_OP_NOP: s->addr = s->len = 0; break;
    case IORING_OP_READ: s->off = pick(2) ? 0 : (uint64_t)-1; break;
    case IORING_OP_WRITE: s->rw_flags = 0x100 /* RWF_NOSIGNAL */; s->off = (uint64_t)-1; break;
    case IORING_OP_SEND: case IORING_OP_SEND_ZC: s->msg_flags = MSG_NOSIGNAL; break;
    case IORING_OP_RECV: r->trunc = k == UDP && pick(2); s->msg_flags = r->trunc ? MSG_TRUNC : 0; break;
    case IORING_OP_SENDMSG: case IORING_OP_SENDMSG_ZC: case IORING_OP_RECVMSG:
        r->mem.msg.iov = (struct iovec){r->mem.msg.data, BYTES};
        r->mem.msg.hdr = (struct msghdr){.msg_iov = &r->mem.msg.iov, .msg_iovlen = 1};
        if (r->op == IORING_OP_RECVMSG) r->mem.msg.hdr.msg_name = &r->mem.msg.name, r->mem.msg.hdr.msg_namelen = sizeof r->mem.msg.name;
        if (k == FULL_DGRAM) r->mem.msg.name = (struct sockaddr_storage){0}, memcpy(&r->mem.msg.name, &full_dgram, sizeof full_dgram), r->mem.msg.hdr.msg_name = &r->mem.msg.name, r->mem.msg.hdr.msg_namelen = sizeof full_dgram;
        s->msg_flags = MSG_NOSIGNAL;
        s->len = 1;
        break;
    case IORING_OP_POLL_ADD: s->addr = s->len = 0; s->poll32_events = r->events = MASKS[pick(ROWS(MASKS))]; break;
    case IORING_OP_ACCEPT: s->addr = s->len = 0; s->ioprio = IORING_ACCEPT_DONTWAIT; break;
    case IORING_OP_CONNECT: r->mem.un = full; s->len = 0; s->off = sizeof full;
        if (k == LISTENED) memcpy(&r->mem.un, &listened, sizeof listened), s->off = sizeof listened;
        break;
    case IORING_OP_TIMEOUT: r->mem.ts = (struct __kernel_timespec){0, pick(2) * 300000}; s->len = 1; break;
    case IORING_OP_OPENAT: s->fd = AT_FDCWD; s->addr = (uint64_t)(uintptr_t)(pick(2) ? "/dev/null" : "/nowhere"); s->len = 0; break;
    case IORING_OP_FSYNC: s->addr = s->len = 0; break;
    case IORING_OP_STATX: s->off = s->addr; s->addr = (uint64_t)(uintptr_t)""; s->len = STATX_SIZE; s->statx_flags = AT_EMPTY_PATH; break;
    case IORING_OP_SHUTDOWN: s->addr = 0; s->len = SHUT_WR; break;
    case IORING_OP_FTRUNCATE: s->addr = s->len = 0; s->off = 2; break;
    }
    // As the driver sends those to a Unix address, or not.
    if (where_of(s) == RETRIED && pick(4)) s->flags = IOSQE_ASYNC;
    r->where = where_of(s);
    // More than a socket or a pipe takes: a short count.
    static uint8_t many[MANY];
    if ((r->op == IORING_OP_WRITE || r->op == IORING_OP_SEND || r->op == IORING_OP_SEND_ZC) && (k == TCP || k == PIPE_OUT) && !pick(3))
        s->addr = (uint64_t)(uintptr_t)many, s->len = MANY, r->len = MANY;
    if (pick(16) || !KOPS[r->op].file) return;
    s->fd = -1;
    r->states = IN(UNFILED);
}

static void one_round(void) {
    int n = 1 + pick(8);
    open_files();
    // No page can be pinned: SEND_ZC's -ENOMEM.
    struct rlimit lock, none;
    getrlimit(RLIMIT_MEMLOCK, &lock);
    none = (struct rlimit){pick(4) ? lock.rlim_cur : 0, lock.rlim_max};
    setrlimit(RLIMIT_MEMLOCK, &none);
    for (int i = pick(3); i > 0; i--) peers();
    for (int i = 0; i < n; i++) ask(i);
    if (pick(2)) enter(0), reap();
    if (pick(2)) peers();
    int by = n;
    // Cancels by user, or a cut and a close of a file, as a CLOSE of the driver's.
    for (int i = pick(3); i > 0; i--, by++) {
        reqs[by] = (struct req){.op = IORING_OP_ASYNC_CANCEL, .busy = 1, .target = pick(n)};
        sqe(IORING_OP_ASYNC_CANCEL, 0, (uint64_t)by)->addr = (uint64_t)reqs[by].target;
        // One at a time: two of one target in a batch leave no order to check.
        while (reqs[by].busy) enter(1), reap();
    }
    if (pick(3) == 0) {
        int k = pick(KINDS);
        struct io_uring_sqe *s = sqe(IORING_OP_ASYNC_CANCEL, files[k].fd, CUTTER);
        s->flags = IOSQE_IO_HARDLINK;
        s->cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
        reqs[by] = (struct req){.op = IORING_OP_CLOSE, .busy = 1, .states = IN(COMING)};
        sqe(IORING_OP_CLOSE, files[k].fd, (uint64_t)by++);
        for (int i = 0; i < n; i++)
            if (reqs[i].file == k && reqs[i].busy && reqs[i].states & (IN(WAITING) | IN(COMING) | IN(UNFILED))) reqs[i].states |= IN(CUT) | (reqs[i].where == WORKER || reqs[i].where == RETRIED ? IN(SIGNALLED) : 0);
        files[k].fd = NONE;
        enter(1), reap();
    }
    if (pick(2)) peers();
    // All that are left end by a cancel of the whole ring, or once their peers read or hang up.
    for (int spins = 0;; spins++) {
        int busy = 0;
        for (int i = 0; i < by; i++) busy += reqs[i].busy;
        if (!busy) break;
        if (spins >= 3 && spins % 2) {
            sqe(IORING_OP_ASYNC_CANCEL, 0, CUTTER)->cancel_flags = IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL;
            for (int i = 0; i < n; i++)
                if (reqs[i].busy && reqs[i].states & (IN(WAITING) | IN(COMING) | IN(UNFILED))) reqs[i].states |= IN(CUT) | (reqs[i].where == WORKER || reqs[i].where == RETRIED ? IN(SIGNALLED) : 0);
        }
        if (spins == 5)
            for (int k = 0; k < KINDS; k++)
                if (files[k].peer != NONE) close(files[k].peer), files[k].peer = NONE;
        for (int i = 0; i < by && spins == 5000; i++)
            if (reqs[i].busy) DIE("a %s never ends, in states %x, file %d", name(&reqs[i]), reqs[i].states, reqs[i].file);
        enter(1);
        reap();
    }
    for (int k = 0; k < KINDS; k++) {
        if (files[k].fd != NONE) close(files[k].fd);
        if (files[k].peer != NONE) close(files[k].peer);
    }
    setrlimit(RLIMIT_MEMLOCK, &lock);
}

static void alarmed(int sig) {
    (void)sig;
}

// What enter gives a signal, and a MSG_RING its CQE, as kernel.h has them.
static void enters(void) {
    struct __kernel_timespec *never = (struct __kernel_timespec *)reqs[0].mem.bytes;
    sigaction(SIGALRM, &(struct sigaction){.sa_handler = alarmed}, NULL);
    for (int submits = 0; submits < 2; submits++) {
        *never = (struct __kernel_timespec){1000, 0};
        struct io_uring_sqe *s = submits ? sqe(IORING_OP_TIMEOUT, 0, CUTTER) : NULL;
        if (s) s->addr = (uint64_t)(uintptr_t)never, s->len = 1;
        __atomic_store_n(sq_tail, *sq_tail + queued, __ATOMIC_RELEASE);
        queued = 0;
        setitimer(ITIMER_REAL, &(struct itimerval){.it_value = {0, 20000}}, NULL);
        long r = syscall(__NR_io_uring_enter, ring, submits, 1, IORING_ENTER_GETEVENTS, NULL, 0);
        if (submits ? r != 1 : r != -1 || errno != ENTER_FAULTS[INTERRUPTED].err) DIE("a signal ends an enter with %ld, %s", r, strerror(errno));
    }
    struct io_uring_sqe msg = {.opcode = IORING_OP_MSG_RING, .fd = ring, .addr = IORING_MSG_DATA, .off = NOTIFY};
    if (syscall(__NR_io_uring_register, -1, IORING_REGISTER_SEND_MSG_RING, &msg, 1) < 0) return;
    if (enter(1) != 0 || *cq_head + 1 != *cq_tail || cqes[*cq_head & cq_mask].user_data != NOTIFY || cqes[*cq_head & cq_mask].res) DIE("a MSG_RING's CQE");
    for (size_t o = 0; o < ROWS(OUTCOMES); o++) outcomes_seen[o] += OUTCOMES[o].op == IORING_OP_MSG_RING;
    reap();
}

// A CLOSE linked behind its cancel by fd. The cancel finding nothing is no error, so a soft link holds
// as a hard one does. With no such file the cancel fails, and only behind a hard link does the CLOSE
// still run and say so itself: -EBADF.
static void links(void) {
    static const struct { uint8_t flags; int open; int32_t cancel, close; } LINKS[] = {
        {IOSQE_IO_LINK, 1, 0, 0},
        {IOSQE_IO_HARDLINK, 1, 0, 0},
        {IOSQE_IO_LINK, 0, -EBADF, -ECANCELED},
        {IOSQE_IO_HARDLINK, 0, -EBADF, -EBADF},
    };
    for (size_t i = 0; i < ROWS(LINKS); i++) {
        int fd = LINKS[i].open ? NEED(open("/dev/null", O_RDONLY)) : 1000;
        struct io_uring_sqe *s = sqe(IORING_OP_ASYNC_CANCEL, fd, 0);
        s->flags = LINKS[i].flags;
        s->cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
        sqe(IORING_OP_CLOSE, fd, 1);
        while (*cq_tail - *cq_head < 2) enter(2);
        int32_t res[2];
        for (; *cq_head != *cq_tail; ++*cq_head) res[cqes[*cq_head & cq_mask].user_data] = cqes[*cq_head & cq_mask].res;
        if (res[0] != LINKS[i].cancel || res[1] != LINKS[i].close) DIE("link %zu: the cancel gives %d, the CLOSE %d", i, res[0], res[1]);
    }
}

int main(int argc, char **argv) {
    long rounds = argc > 1 ? atol(argv[1]) : 20000;
    unsigned seed = argc > 2 ? (unsigned)atol(argv[2]) : 1;
    signal(SIGPIPE, SIG_DFL); // none may come
    open_ring();
    enters();
    links();
    // A Unix listener whose backlog is full: a CONNECT to it blocks a kernel worker.
    int listener = NEED(socket(AF_UNIX, SOCK_STREAM, 0));
    snprintf(full.sun_path + 1, sizeof full.sun_path - 1, "ratev-sim-real-%d", (int)getpid());
    NEED(bind(listener, (struct sockaddr *)&full, sizeof full));
    NEED(listen(listener, 0));
    int first = NEED(socket(AF_UNIX, SOCK_STREAM, 0));
    NEED(connect(first, (struct sockaddr *)&full, sizeof full));
    // And a datagram socket with a full queue, from many senders: one runs out of room of its own first.
    int receiver = NEED(socket(AF_UNIX, SOCK_DGRAM, 0));
    snprintf(full_dgram.sun_path + 1, sizeof full_dgram.sun_path - 1, "ratev-sim-dgram-%d", (int)getpid());
    NEED(bind(receiver, (struct sockaddr *)&full_dgram, sizeof full_dgram));
    for (int i = 0; i < 20; i++) {
        int sender = NEED(socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0));
        while (sendto(sender, "", 1, 0, (struct sockaddr *)&full_dgram, sizeof full_dgram) == 1) {}
        close(sender);
    }
    for (long i = 0; i < rounds; i++) {
        rounds_seed = seed + (unsigned)i;
        one_round();
    }
    printf("real: %ld rounds, every completion allowed; rows never seen:\n", rounds);
    for (size_t o = 0; o < ROWS(OUTCOMES); o++)
        if (!outcomes_seen[o]) printf("  %s %d, flags %x (%s)\n", OUTCOMES[o].op == ANY ? "any" : KOPS[OUTCOMES[o].op].name, OUTCOMES[o].res, OUTCOMES[o].flags, OUTCOMES[o].source);
    for (size_t c = 0; c < ROWS(CANCELS); c++)
        if (!cancels_seen[c]) printf("  a cancel in %s: %d (%s)\n", (const char *[]){"INLINE", "POLLED", "WORKER", "TIMER", "RETRIED"}[CANCELS[c].where], CANCELS[c].res, CANCELS[c].source);
    return 0;
}
