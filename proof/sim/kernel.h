// The simulated kernel: one io_uring, its files and its memory, behind fakes of the system calls
// uring.c, common.c and posix.c make. Every choice Linux has is a choose() the explorer (sim.c)
// goes through, by outcomes.h's tables. It checks as it runs: no request nobody pushed, none on
// another file than its op's, no memory freed under a request.

// Fails the run with a message; and what a replayed trace prints of a step.
#define FAIL(...) fail(__VA_ARGS__)
#define CHECK(cond, ...) do { if (!(cond)) FAIL(__VA_ARGS__); } while (0)
#define NOTE(...) do { if (verbose) printf(__VA_ARGS__); } while (0)

enum {
    SQES = 4, CQES = 8, REQS = 16, SLOTS = 8, FDS = 16, FILES = 14, BUFS = 2, BLOCKS = 40,
    RING_FD = 3, EVENT_FD, FIRST_FD, // a fresh process's lowest free number
    OUTSIDE = 900,                   // numbers of files no op can name: a dup, probe_write_flags' pipe
    NONE = -1,
};

// DUP: no kind, but one more number of the file before it in a scenario.
enum file_kind { NO_FILE, DUP, STREAM, DGRAM, LISTENER, REGULAR, RING_FILE, EVENT_FILE };

// Whose completion a CQE is.
enum source { MAIN, NOTIFICATION, DRIVERS };

struct req {
    struct io_uring_sqe sqe;
    int32_t res;  // POSTING's
    uint32_t flags;
    uint8_t state; // enum req_state
    int8_t op;     // of W.ops, or NONE: the driver's own
    int8_t file;
    int8_t block;  // the memory it uses
    uint32_t none; // no padding: canon hashes it whole
};
_Static_assert(sizeof(struct req) == sizeof(struct io_uring_sqe) + 16, "no padding");

// The caller's record of an op it pushed.
enum op_phase { FREE, QUEUED, INFLIGHT, REAPED };
struct op {
    uint64_t user;
    int32_t res;    // of its last CQE, then what its completion must say
    uint32_t flags; // RATEV_MSG_* that take_msg must report
    uint8_t phase, opcode;
    int8_t fd, file, buf, target; // a lent buffer's index; the op a CANCEL names
    uint8_t len;
    uint8_t cut;    // a CANCEL of it was pushed, or the library closed its fd
    uint8_t cancelled; // a CANCEL of it ran
    uint8_t copied; // a SEND_ZC sent again
    uint8_t paused; // the driver waits for its peer's room, under its user
    uint8_t late;   // sent again after its cancel or its fd's close, which it must not be
    uint8_t at;     // where in its lent buffer it begins
    uint8_t none[3];
};
_Static_assert(sizeof(struct op) == 32, "no padding");

static struct world {
    struct {
        uint32_t sq_head, sq_tail, sq_mask, sq_array[SQES];
        uint32_t cq_head, cq_tail, cq_mask;
        struct io_uring_cqe cqes[CQES];
        struct { int8_t op; uint8_t source; } from[CQES + REQS]; // beside cqes, then `over`
        struct io_uring_cqe over[REQS]; // CQEs the ring had no room for
    } ring;
    struct io_uring_sqe sqes[SQES];
    struct req reqs[REQS];
    int nreqs, nover;
    struct file {
        uint8_t kind;
        uint8_t closing; // a CLOSE of it is queued, or running
        uint8_t passed;  // came with a RECVMSG: the driver's to close
    } files[FILES];
    int8_t fds[FDS];
    uint8_t mapped, events, link_failed, locked, took_part;
    // The caller.
    int64_t driver;
    struct op ops[SLOTS];
    struct { uint64_t id; uint8_t *ptr; size_t size; int8_t op; uint8_t live; } bufs[BUFS];
    struct { uint64_t id; uint8_t *ptr; } gathered[2]; // what SENDVs send, all of them at once: byte i of op k at [i].ptr[k]
    int8_t closing_fd;         // the fd ratev_close is closing now
    uint8_t draining, over, reaping, varies;
    uint8_t named;             // another thread's close has named its fd, and closes it yet
    uint8_t moved;             // the last step was the kernel's
    uint8_t owed;              // a notify no wait that may block has ended for
    struct { uint32_t min, usec; int64_t ns; } wait;
    uint8_t pushes, notifies, faults, reuses; // what is left of the scenario's
} W;

// The driver's memory: blocks of an arena, so a state can be saved and hashed.
static _Alignas(16) uint8_t arena[1 << 18];
static struct block { uint32_t at, size; int live; } blocks[BLOCKS];
static int nblocks;

static int block_of(const void *p) {
    for (int b = 0; b < nblocks; b++)
        if (blocks[b].live && (const uint8_t *)p >= arena + blocks[b].at && (const uint8_t *)p < arena + blocks[b].at + blocks[b].size) return b;
    return NONE;
}

static void *sim_malloc(size_t size) {
    uint32_t cap = ((uint32_t)size + 15) & ~15u, at = nblocks ? blocks[nblocks - 1].at + ((blocks[nblocks - 1].size + 15) & ~15u) : 0;
    int b = 0;
    while (b < nblocks && (blocks[b].live || ((blocks[b].size + 15) & ~15u) != cap)) b++;
    if (b == nblocks) {
        CHECK(nblocks < BLOCKS && at + cap <= sizeof arena, "sim: the arena is full");
        blocks[nblocks++].at = at;
    }
    blocks[b].size = (uint32_t)size;
    blocks[b].live = 1;
    // Not zero: nothing may rely on it, and take must not show it.
    memset(arena + blocks[b].at, 0xcc, cap);
    return arena + blocks[b].at;
}

static void sim_free(void *p) {
    if (!p) return;
    int b = block_of(p);
    CHECK(b != NONE && arena + blocks[b].at == (uint8_t *)p, "a free of no block, or twice");
    for (int i = 0; i < W.nreqs; i++) CHECK(W.reqs[i].block != b, "freed the memory of a %s the kernel still has", KOPS[W.reqs[i].sqe.opcode].name);
    blocks[b].live = 0;
}

static void *sim_calloc(size_t n, size_t size) {
    return memset(sim_malloc(n * size), 0, n * size);
}

static void *sim_realloc(void *p, size_t size) {
    void *grown = sim_malloc(size);
    if (p) memcpy(grown, p, blocks[block_of(p)].size);
    sim_free(p);
    return grown;
}

// ---- Files ------------------------------------------------------------------------------

static int new_file(enum file_kind kind) {
    int f = 0, fd = FIRST_FD;
    while (f < FILES && W.files[f].kind) f++;
    while (fd < FDS && W.fds[fd] != NONE) fd++;
    CHECK(f < FILES && fd < FDS, "sim: too many files");
    W.files[f] = (struct file){.kind = kind};
    W.fds[fd] = (int8_t)f;
    return fd;
}

static int file_at(int fd) {
    return fd >= 0 && fd < FDS ? W.fds[fd] : NONE;
}

// Forgets the files nothing names any more, so states that differ only in them are one.
static void sweep_files(void) {
    uint32_t used = 0;
    for (int fd = 0; fd < FDS; fd++) used |= W.fds[fd] == NONE ? 0 : 1u << W.fds[fd];
    for (int i = 0; i < W.nreqs; i++) used |= W.reqs[i].file == NONE ? 0 : 1u << W.reqs[i].file;
    for (int i = 0; i < SLOTS; i++) used |= W.ops[i].phase == FREE || W.ops[i].file == NONE ? 0 : 1u << W.ops[i].file;
    for (int f = 0; f < FILES; f++)
        if (!(used >> f & 1)) W.files[f] = (struct file){0};
}

static int sim_close(int fd) {
    if (fd >= OUTSIDE) return 0;
    int f = file_at(fd);
    if (f == NONE) return errno = EBADF, -1;
    if (W.files[f].kind == RING_FILE || W.files[f].kind == EVENT_FILE) CHECK(W.over, "closed the driver's own fd %d", fd);
    else CHECK(fd == W.closing_fd || W.files[f].passed, "closed fd %d, the caller's", fd);
    W.fds[fd] = NONE;
    return 0;
}

// ---- The caller's bytes -----------------------------------------------------------------

// Byte i of what op k sends, and of what the kernel writes for it.
#define SENT(k, i) ((uint8_t)(0x40 | (k) << 2 | (i)))
#define GOT(k, i) ((uint8_t)(0x80 | (k) << 2 | (i)))

static const char *op_name(const struct req *r) {
    static char name[32];
    snprintf(name, sizeof name, r->op == NONE ? "the driver's %s" : "%s #%d", KOPS[r->sqe.opcode].name, r->op);
    return name;
}

// ---- What a request does as it ends -----------------------------------------------------
// Each may change the result. A request on a wrong file never gets here (issue).

static void sends(struct req *r, int32_t *res) {
    int quiet = r->sqe.opcode == IORING_OP_WRITE ? r->sqe.rw_flags & RWF_NOSIGNAL : r->sqe.msg_flags & MSG_NOSIGNAL;
    CHECK(*res != -EPIPE || quiet, "%s raises SIGPIPE", op_name(r));
    const uint8_t *bytes = (const uint8_t *)(uintptr_t)r->sqe.addr;
    uint32_t len = r->sqe.len;
    if (r->sqe.opcode == IORING_OP_SENDMSG || r->sqe.opcode == IORING_OP_SENDMSG_ZC) {
        const struct msghdr *m = (const struct msghdr *)bytes;
        int meta = W.ops[r->op].opcode == RATEV_SENDMSG_ZC;
        if (meta || W.ops[r->op].opcode == RATEV_SENDV) {
            CHECK(block_of(m->msg_iov) == r->block && m->msg_iovlen == 2 && block_of(m->msg_name) == (meta ? r->block : NONE) && block_of(m->msg_control) == (meta ? r->block : NONE), "%s's iovecs", op_name(r));
            for (int i = 0; i < 2; i++) {
                CHECK(m->msg_iov[i].iov_base == W.gathered[i].ptr + r->op && m->msg_iov[i].iov_len == 1, "%s's piece %d is of other bytes", op_name(r), i);
                CHECK(W.gathered[i].ptr[r->op] == SENT(r->op, i), "%s sends other bytes than those pushed", op_name(r));
            }
            return;
        }
        CHECK(block_of(m->msg_iov) == r->block && block_of(m->msg_iov->iov_base) == r->block && m->msg_iovlen == 1, "%s's iovec is outside its memory", op_name(r));
        CHECK(!m->msg_name || (block_of(m->msg_name) == r->block && m->msg_namelen <= 128), "%s's address is outside its memory", op_name(r));
        bytes = m->msg_iov->iov_base;
        len = (uint32_t)m->msg_iov->iov_len;
    }
    CHECK(len == W.ops[r->op].len, "%s sends %u bytes of %d", op_name(r), len, W.ops[r->op].len);
    for (uint32_t i = 0; i < len; i++) CHECK(bytes[i] == SENT(r->op, i), "%s sends other bytes than those pushed", op_name(r));
}

static void receives(struct req *r, int32_t *res) {
    uint8_t *bytes = (uint8_t *)(uintptr_t)r->sqe.addr;
    if (r->op == NONE) {
        // The driver's READ of its eventfd.
        memcpy(bytes, &(uint64_t){W.events}, 8);
        W.events = 0;
        *res = 8;
        return;
    }
    if (r->sqe.opcode == IORING_OP_RECVMSG) {
        struct msghdr *m = (struct msghdr *)bytes;
        if (*res < 0) return; // and the msghdr stays as it was
        CHECK(block_of(m->msg_iov) == r->block && block_of(m->msg_iov->iov_base) == r->block, "%s's iovec is outside its memory", op_name(r));
        CHECK(block_of(m->msg_name) == r->block && m->msg_namelen <= 128, "%s's address is outside its memory", op_name(r));
        bytes = m->msg_iov->iov_base;
        *(struct sockaddr_in *)m->msg_name = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons((uint16_t)(1 + r->op))};
        m->msg_namelen = sizeof(struct sockaddr_in);
        m->msg_flags = *res == W.ops[r->op].len && choose(2) ? MSG_TRUNC : 0;
        if (m->msg_flags) W.ops[r->op].flags |= RATEV_MSG_TRUNC;
        // A peer may send an fd along, which opens here if there is room.
        if (m->msg_control && choose(2)) {
            CHECK(m->msg_controllen >= CMSG_LEN(sizeof(int)) && block_of(m->msg_control) == r->block, "%s's control room is outside its memory", op_name(r));
            CHECK(r->sqe.msg_flags & MSG_CMSG_CLOEXEC, "%s lets an exec'd program keep the fds a peer sent", op_name(r));
            struct cmsghdr *c = m->msg_control;
            int fd = new_file(STREAM);
            W.files[W.fds[fd]].passed = 1;
            *c = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof fd), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
            memcpy(CMSG_DATA(c), &fd, sizeof fd);
            m->msg_controllen = CMSG_SPACE(sizeof fd);
            NOTE(" with fd %d", fd);
        } else {
            m->msg_controllen = 0;
        }
    }
    if (*res < 0) return;
    int n = *res < W.ops[r->op].len ? *res : W.ops[r->op].len;
    CHECK(block_of(bytes + n - (n > 0)) == r->block, "%s writes past its memory", op_name(r));
    for (int i = 0; i < n; i++) bytes[i] = GOT(r->op, i);
}

static void opens(struct req *r, int32_t *res) {
    CHECK(r->sqe.opcode != IORING_OP_ACCEPT || r->sqe.ioprio & IORING_ACCEPT_DONTWAIT, "an ACCEPT that waits");
    if (*res >= 0) *res = new_file(r->sqe.opcode == IORING_OP_ACCEPT ? STREAM : REGULAR);
}

static void closes(struct req *r, int32_t *res) {
    if (*res < 0) return;
    if (W.fds[r->sqe.fd] != r->file) {
        *res = -EBADF;
        return;
    }
    for (int i = 0; i < W.nreqs; i++)
        CHECK(W.reqs[i].file != r->file || W.reqs[i].sqe.fd != r->sqe.fd || W.reqs[i].state != WAITING || W.reqs[i].op == r->op, "a CLOSE leaves op #%d waiting on its fd", W.reqs[i].op);
    W.fds[r->sqe.fd] = NONE;
}

static void stats(struct req *r, int32_t *res) {
    uint8_t *room = (uint8_t *)(uintptr_t)r->sqe.off;
    CHECK(block_of(room + sizeof(struct statx) - 1) == r->block, "a STATX writes past its memory");
    if (*res == 0) *(struct statx *)room = (struct statx){.stx_mask = STATX_SIZE, .stx_size = GOT(r->op, 0)};
}

static void shuts(struct req *r, int32_t *res) {
    (void)res;
    CHECK(r->sqe.len == SHUT_WR, "a SHUTDOWN of other halves than those pushed");
}

// What sim.c's POLLs ask for: not READABLE's.
#define POLL_MASK (RATEV_POLL_WRITE | RATEV_POLL_PEER_HUP)
static void polls(struct req *r, int32_t *res) {
    (void)res;
    CHECK(r->sqe.poll32_events == (W.ops[r->op].opcode == RATEV_POLL ? POLLOUT | POLLRDHUP : W.ops[r->op].opcode == RATEV_READABLE ? POLLIN : POLLOUT) && !r->sqe.len, "%s waits for %x", op_name(r), r->sqe.poll32_events);
}

static void (*const EFFECTS[IORING_OP_LAST])(struct req *, int32_t *) = {
    [IORING_OP_READ] = receives, [IORING_OP_RECV] = receives, [IORING_OP_RECVMSG] = receives,
    [IORING_OP_WRITE] = sends, [IORING_OP_SEND] = sends, [IORING_OP_SEND_ZC] = sends, [IORING_OP_SENDMSG_ZC] = sends, [IORING_OP_SENDMSG] = sends,
    [IORING_OP_ACCEPT] = opens, [IORING_OP_OPENAT] = opens, [IORING_OP_CLOSE] = closes, [IORING_OP_STATX] = stats,
    [IORING_OP_SHUTDOWN] = shuts, [IORING_OP_POLL_ADD] = polls,
};

// ---- Completions ------------------------------------------------------------------------

static void flush_overflow(void) {
    while (W.nover && W.ring.cq_tail - W.ring.cq_head <= W.ring.cq_mask) {
        uint32_t at = W.ring.cq_tail++ & W.ring.cq_mask;
        W.ring.cqes[at] = W.ring.over[0];
        W.ring.from[at] = W.ring.from[CQES];
        W.nover--;
        memmove(W.ring.over, W.ring.over + 1, (size_t)W.nover * sizeof *W.ring.over);
        memmove(W.ring.from + CQES, W.ring.from + CQES + 1, (size_t)W.nover * sizeof *W.ring.from);
    }
}

static void post(const struct req *r, int32_t res, uint32_t flags) {
    CHECK(W.nover < REQS, "sim: too many CQEs");
    // Behind those that overflowed, so the order stays (kernel io_uring.c, io_cqe_cache_refill).
    uint32_t at = W.nover++;
    W.ring.over[at] = (struct io_uring_cqe){.user_data = r->sqe.user_data, .res = res, .flags = flags};
    W.ring.from[CQES + at].op = r->op;
    W.ring.from[CQES + at].source = r->op == NONE ? DRIVERS : flags & IORING_CQE_F_NOTIF ? NOTIFICATION : MAIN;
    if (W.nover == 1) flush_overflow();
    if (r->op != NONE && !(flags & IORING_CQE_F_NOTIF)) W.ops[r->op].res = res;
}

struct kstep { int8_t req; const struct outcome *row; }; // row NULL: a POSTING one's CQE

static int fits(const struct req *r, const struct outcome *o) {
    if (!(o->from & IN(r->state)) || (o->kind == FAULT && !W.faults) || (o->kind == VARIANT && !W.varies)) return 0;
    if (o->op != ROW_OP(r->sqe.opcode) && (o->op != ANY || ROW_OP(r->sqe.opcode) == IORING_OP_SEND_ZC)) return 0;
    if (o->res == -EINTR && o->from != IN(SIGNALLED) && (where_of(&r->sqe) != WORKER || r->op == NONE)) return 0;
    if (r->op == NONE && r->sqe.opcode == IORING_OP_READ) return o->res == FULL && W.events;
    if (o->res == -EAGAIN && r->sqe.opcode != IORING_OP_ACCEPT) return only_tries(&r->sqe);
    if (o->res == LONG) return r->sqe.msg_flags & MSG_TRUNC;
    return o->res != SHORT || W.ops[r->op].len > 1;
}

// Every completion the kernel could make next.
static int ksteps(struct kstep *out) {
    int n = 0;
    for (int8_t i = 0; i < W.nreqs; i++) {
        if (W.reqs[i].state == POSTING) out[n++] = (struct kstep){i, NULL};
        for (size_t o = 0; o < sizeof OUTCOMES / sizeof *OUTCOMES; o++)
            if (fits(&W.reqs[i], &OUTCOMES[o])) out[n++] = (struct kstep){i, &OUTCOMES[o]};
    }
    return n;
}

static void complete(struct kstep k) {
    struct req *r = &W.reqs[k.req];
    const struct outcome *o = k.row;
    int32_t res = r->res;
    uint32_t flags = r->flags;
    int next = GONE;
    if (o) {
        W.faults -= o->kind == FAULT;
        int len = r->op == NONE ? 0 : W.ops[r->op].len;
        res = o->res == FULL ? len : o->res == SHORT ? 1 : o->res == LONG ? len + 1 : o->res == MASK ? (int32_t)r->sqe.poll32_events : o->res == NEW_FD ? 0 : o->res;
        flags = o->flags;
        next = o->next;
        NOTE("  kernel: %s", op_name(r));
        if (!(flags & IORING_CQE_F_NOTIF && o->from == IN(KEEPING)) && EFFECTS[r->sqe.opcode]) EFFECTS[r->sqe.opcode](r, &res);
    } else {
        NOTE("  kernel: %s", op_name(r));
    }
    r->state = (uint8_t)next;
    if (next == POSTING) {
        // Its notification came first (SEND_ZC), or it did its work and says so later (CLOSE).
        r->res = res;
        r->flags = flags & IORING_CQE_F_NOTIF ? IORING_CQE_F_MORE : 0;
        NOTE(flags & IORING_CQE_F_NOTIF ? " is notified first\n" : " is done, %d\n", res);
        if (flags & IORING_CQE_F_NOTIF) post(r, 0, flags);
        return;
    }
    NOTE(flags & IORING_CQE_F_NOTIF ? " lets go of its bytes\n" : " completes, %d%s\n", res, flags & IORING_CQE_F_MORE ? ", MORE" : "");
    post(r, res, flags);
    if (next == GONE) *r = W.reqs[--W.nreqs];
}

// ---- Submission -------------------------------------------------------------------------

// Cancels request r, as one CANCELS row says: that row's result.
static int32_t cut(struct req *r) {
    const struct cancel *rows[8];
    int n = 0;
    enum where where = where_of(&r->sqe);
    for (size_t c = 0; c < sizeof CANCELS / sizeof *CANCELS; c++)
        if ((CANCELS[c].where == where || (where == RETRIED && CANCELS[c].where == WORKER)) && CANCELS[c].from & IN(r->state)) rows[n++] = &CANCELS[c];
    if (!n) return -ENOENT;
    const struct cancel *c = rows[choose(n)];
    r->state = c->next;
    NOTE("    %s: %d\n", op_name(r), c->res);
    return c->res;
}

// Whether the kernel refused anything yet.
static int refused(void);

static int32_t cancel(const struct req *by) {
    const struct io_uring_sqe *s = &by->sqe;
    if (s->cancel_flags & IORING_ASYNC_CANCEL_FD) {
        CHECK(refused(), "a CLOSE cancels by fd, which goes through every request");
        CHECK(s->cancel_flags == (IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL), "a cancel by fd of one op alone");
        int f = file_at(s->fd), hit = 0;
        if (f == NONE) return -EBADF;
        for (int i = 0; i < W.nreqs; i++) hit += W.reqs[i].file == f && cut(&W.reqs[i]) != -ENOENT;
        return hit; // 0 too: none is no error with ALL (real.c, links)
    }
    CHECK(!s->cancel_flags, "cancel flags %x", s->cancel_flags);
    int target = by->op == NONE ? NONE : W.ops[by->op].target, hit = 0;
    int32_t res = -ENOENT;
    if (target != NONE) W.ops[target].cancelled = 1;
    for (int i = 0; i < W.nreqs && res == -ENOENT; i++) {
        struct req *r = &W.reqs[i];
        if (r->sqe.user_data != s->addr) continue;
        CHECK(r->op != NONE || W.draining, "a CANCEL reaches %s", op_name(r));
        CHECK(by->op == NONE || r->op == target, "a CANCEL of op #%d reaches %s", target, op_name(r));
        CHECK(by->op != NONE || W.draining || W.ops[r->op].phase != INFLIGHT || W.ops[r->op].cut, "a CLOSE cuts off %s, of another fd", op_name(r));
        CHECK(by->op != NONE || W.draining || W.ops[r->op].phase != INFLIGHT || r->file == file_at(r->sqe.fd) || r->file == NONE, "a CLOSE cuts off %s, of a file its number no longer names", op_name(r));
        hit = 1;
        res = cut(r);
    }
    for (int i = 0; i < W.nreqs && target != NONE; i++) CHECK(hit || W.reqs[i].op != target || W.reqs[i].state != WAITING, "a CANCEL misses op #%d", target);
    return res;
}

// The op an SQE is for: the first queued one with its user, opcode and bytes; the SEND_ZC a SEND
// sends again; NONE for the driver's own. Anything else nobody pushed.
static int owner_of(const struct io_uring_sqe *s);

static int unix_sockets(void);

static void issue(const struct io_uring_sqe *s) {
    const struct kop *k = &KOPS[s->opcode];
    CHECK(k->name && s->opcode != IORING_OP_MSG_RING, "opcode %d isn't modelled", s->opcode);
    CHECK(W.nreqs < REQS, "sim: too many requests");
    struct req r = {.sqe = *s, .state = k->start, .file = NONE, .block = NONE, .op = (int8_t)owner_of(s)};
    NOTE("  submitted: %s, fd %d\n", op_name(&r), s->fd);
    if (only_tries(s)) r.state = COMING;
    // The time of an op's pause is on the driver's stack: the kernel has read it by now.
    int read = r.op != NONE && W.ops[r.op].paused;
    if (read) r.sqe.addr = 0;
    if (k->mem != NO_MEM && !read) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)(k->mem == OFF ? s->off : s->addr);
        r.block = (int8_t)block_of(p);
        // Only the driver's own requests may name its static memory.
        CHECK(r.block != NONE || (r.op == NONE && !(p >= arena && p < arena + sizeof arena)), "%s names memory that isn't the driver's", op_name(&r));
        for (int i = 0; i < W.nreqs && r.block != NONE; i++)
            CHECK(W.reqs[i].block != r.block || W.reqs[i].op == r.op, "%s has the memory of op #%d", op_name(&r), W.reqs[i].op);
    }
    if (k->file) {
        r.file = (int8_t)(s->opcode == IORING_OP_STATX && s->fd == AT_FDCWD ? FILES : file_at(s->fd));
        if (r.op != NONE) CHECK(r.file == W.ops[r.op].file || r.file == NONE, "%s, pushed on file %d, reaches file %d", op_name(&r), W.ops[r.op].file, r.file);
        if (r.file == NONE) r.state = UNFILED;
        // One that waits in the kernel for its peer's room loses its bytes (ISSUES.md, kernel 3).
        CHECK(r.file == NONE || r.file == FILES || W.files[r.file].kind != DGRAM || (s->opcode != IORING_OP_SEND && s->opcode != IORING_OP_SENDMSG) || only_tries(s) || !unix_sockets(),
              "%s waits in the kernel for a Unix peer's room", op_name(&r));
    }
    if (s->opcode == IORING_OP_CLOSE && W.link_failed) r.state = POSTING, r.res = -ECANCELED;
    if (s->opcode == IORING_OP_ASYNC_CANCEL) r.res = cancel(&r);
    W.link_failed = s->flags & IOSQE_IO_LINK && !(s->flags & IOSQE_IO_HARDLINK) && r.res < 0;
    if (r.op != NONE) W.ops[r.op].phase = INFLIGHT;
    W.reqs[W.nreqs++] = r;
    // A CLOSE runs at once, or after the rest of the batch: its link's end is task work.
    if (s->opcode == IORING_OP_CLOSE && r.state == COMING && choose(2)) {
        struct kstep all[128];
        for (int i = ksteps(all); i-- > 0;)
            if (all[i].req == W.nreqs - 1) { complete(all[i]); break; }
    }
}

// ---- io_uring_enter ---------------------------------------------------------------------

static int fault(void) {
    if (!W.faults || !choose(2)) return 0;
    W.faults--;
    return 1;
}

// What another thread may do while the owner is in the kernel, or on its way: a notify, and, as a reap
// sends a SEND_ZC again, close its fd and open another file there. No notify while the owner has the
// table's lock, and no close that begins while it stopped them; one that began before goes on.
static void sim_notify(void);
static void sim_name(void);
static void sim_replace(void);
static void others(void) {
    if (W.notifies && !W.locked && choose(2)) sim_notify();
    if (W.reaping && W.reuses) sim_replace();
}

static uint32_t ready(void) {
    return W.ring.cq_tail - W.ring.cq_head;
}

// How many completions of the caller's wait to be reaped.
static uint32_t completions(void) {
    uint32_t n = 0;
    for (uint32_t i = W.ring.cq_head; i != W.ring.cq_tail; i++) n += W.ring.from[i & W.ring.cq_mask].source == MAIN;
    for (int i = 0; i < W.nover; i++) n += W.ring.from[CQES + i].source == MAIN;
    return n;
}

// The wait has nothing left to end it but what may never come: it must be one that may block.
static void blocked(const struct io_uring_getevents_arg *arg) {
    uint32_t have = completions() + W.owed;
    if (W.draining) FAIL("drain waits for good");
    CHECK(!W.owed || W.wait.min > 1, "a notify, and the wait after it blocks");
    CHECK(have < W.wait.min, "%u of %u ready, and the wait blocks", have, W.wait.min);
    CHECK(W.wait.ns < 0 || (arg && arg->ts), "a bounded wait blocks for good");
    CHECK(!W.wait.usec || !have || (arg && arg->min_wait_usec), "one ready, and the wait holds it past min_usec");
}

static int32_t wait_cq(uint32_t min, const struct io_uring_getevents_arg *arg) {
    if (min > W.ring.cq_mask + 1) min = W.ring.cq_mask + 1;
    for (;;) {
        flush_overflow();
        if (ready() >= min) return 0;
        struct kstep k[128];
        // Whether something is sure to end soon: the wait can't be stuck before that.
        int n = ksteps(k), soon = 0;
        for (int i = 0; i < W.nreqs; i++) {
            const struct req *r = &W.reqs[i];
            soon |= r->state != WAITING || (r->op == NONE && (r->sqe.opcode == IORING_OP_TIMEOUT || W.events)) || (r->op != NONE && W.ops[r->op].paused && r->sqe.opcode == IORING_OP_TIMEOUT);
        }
        if (!soon) blocked(arg);
        enum { SIGNAL = 1, OTHERS, MAX_NS, MIN_USEC } extra[4];
        int extras = 0;
        if (W.faults) extra[extras++] = SIGNAL;
        if (W.notifies && !W.locked) extra[extras++] = OTHERS;
        // The kernel's `ts` counts only once min_wait_usec has passed, so either may be next.
        if (arg && arg->ts) extra[extras++] = MAX_NS;
        if (arg && arg->min_wait_usec && ready()) extra[extras++] = MIN_USEC;
        if (n + extras == 0) prune();
        int c = choose(n + extras);
        if (c < n) {
            int fired = W.reqs[k[c].req].sqe.opcode == IORING_OP_TIMEOUT && k[c].row && k[c].row->res == -ETIME;
            complete(k[c]);
            if (fired) return 0; // a timeout wakes every waiter (kernel io_uring.h, io_should_wake)
            continue;
        }
        switch (extra[c - n]) {
        case SIGNAL: W.faults--; NOTE("  kernel: a signal\n"); return -ENTER_FAULTS[INTERRUPTED].err;
        case OTHERS: sim_notify(); break;
        case MAX_NS: NOTE("  kernel: the time is up\n"); return -ETIME;
        case MIN_USEC: NOTE("  kernel: min_usec is up\n"); return 0;
        }
    }
}

static int32_t enter(uint32_t submit, uint32_t min, const struct io_uring_getevents_arg *arg) {
    uint32_t have = W.ring.sq_tail - W.ring.sq_head;
    CHECK(have <= W.ring.sq_mask + 1, "%u SQEs in a queue of %u", have, W.ring.sq_mask + 1);
    uint32_t n = submit < have ? submit : have, take = n;
    if (n && fault()) take = (uint32_t)choose((int)n), W.took_part = 1;
    NOTE("  enter: %u of %u SQEs, min %u\n", take, n, min);
    W.link_failed = 0;
    for (uint32_t i = 0; i < take; i++) {
        const struct io_uring_sqe s = W.sqes[W.ring.sq_array[W.ring.sq_head & W.ring.sq_mask]];
        W.ring.sq_head++;
        issue(&s);
    }
    if (take < n) return take ? (int32_t)take : -ENTER_FAULTS[TAKES_PART].err;
    flush_overflow();
    int32_t r = W.nover && fault() ? -ENTER_FAULTS[OVERFLOWN].err : min ? wait_cq(min, arg) : 0;
    return n ? (int32_t)n : r;
}

// ---- The system calls -------------------------------------------------------------------

static long result(int32_t r) {
    return r < 0 ? errno = -r, -1 : r;
}

static long fake___NR_io_uring_enter(int fd, uint32_t submit, uint32_t min, uint32_t flags, const struct io_uring_getevents_arg *arg, size_t size) {
    CHECK(fd == RING_FD && flags & IORING_ENTER_GETEVENTS, "an enter without GETEVENTS runs no task work");
    CHECK(!arg == !(flags & IORING_ENTER_EXT_ARG) && size == (arg ? sizeof(struct io_uring_getevents_arg) : 0), "enter's argument");
    if (arg && arg->ts && !W.draining) {
        const struct __kernel_timespec *ts = (const struct __kernel_timespec *)(uintptr_t)arg->ts;
        CHECK(ts->tv_sec * 1000000000 + ts->tv_nsec == W.wait.ns, "enter is bounded by other than max_ns");
        CHECK(W.wait.ns, "a wait that may not block sets the kernel's timer");
        // `ts` counts once min_wait_usec has passed (kernel io_uring.c, io_cqring_schedule_timeout).
        CHECK(arg->min_wait_usec <= W.wait.ns / 1000, "min_usec holds the wait past max_ns");
    }
    if (W.reaping) others();
    int32_t r = enter(submit, min, arg);
    others();
    return result(r);
}

static long fake___NR_io_uring_register(int fd, unsigned op, void *arg, unsigned n) {
    (void)fd, (void)n;
    if (op == IORING_REGISTER_SEND_MSG_RING) {
        const struct io_uring_sqe *s = arg;
        CHECK(s->fd == RING_FD && s->addr == IORING_MSG_DATA, "a MSG_RING to another ring");
        // No memory for the target's task work (kernel msg_ring.c, io_msg_data_remote).
        if (W.faults && choose(2)) {
            W.faults--;
            NOTE("  kernel: MSG_RING refused\n");
            return errno = ENOMEM, -1;
        }
        CHECK(W.nreqs < REQS, "sim: too many requests");
        W.reqs[W.nreqs++] = (struct req){.sqe = {.opcode = IORING_OP_MSG_RING, .user_data = s->off}, .state = COMING, .op = NONE, .file = NONE, .block = NONE};
        return 0;
    }
    struct io_uring_probe *probe = arg;
    probe->last_op = IORING_OP_LAST - 1;
    for (int k = 0; k < IORING_OP_LAST; k++) probe->ops[k].flags = IO_URING_OP_SUPPORTED;
    return 0;
}

static long fake___NR_pwritev2(int fd, const void *iov, int n, long low, long high, int flags) {
    (void)fd, (void)iov, (void)n, (void)low, (void)high, (void)flags;
    return 1;
}

static int sim_getsockopt(int fd, int name, void *value) {
    int f = file_at(fd);
    if (f == NONE) return errno = EBADF, -1;
    *(int *)value = name == SO_DOMAIN ? (unix_sockets() ? AF_UNIX : AF_INET) : W.files[f].kind == DGRAM ? SOCK_DGRAM : SOCK_STREAM;
    return 0;
}

static int sim_pipe2(int *fds, int flags) {
    (void)flags;
    fds[0] = fds[1] = OUTSIDE;
    return 0;
}

static ssize_t sim_write(int fd, const void *bytes, size_t n) {
    CHECK(fd == EVENT_FD && file_at(fd) != NONE && n == 8 && *(const uint64_t *)bytes == 1, "a write to fd %d", fd);
    W.events += W.events < 2; // one or more: the driver never reads how many
    return 8;
}

static void *sim_mmap(off_t offset) {
    W.mapped++;
    return offset == IORING_OFF_SQES ? (void *)W.sqes : (void *)&W.ring;
}

static int sim_lock(int on) {
    CHECK(W.locked != on, "the table's lock taken twice");
    if (on && W.reaping && W.reuses) sim_name();
    W.locked = (uint8_t)on;
    if (!on && W.named) sim_replace();
    return 0;
}
