// What Linux may do with each request, as the simulated kernel (kernel.h) does it: one row per
// behaviour, with its source. The explorer takes every row that fits, so a behaviour missing here
// is one the driver was never tried against; real.c runs random requests on this machine's kernel
// and fails on a completion no row allows.
//
// A new opcode of uring.c's is a row of KOPS, its results in OUTCOMES, and a function (kernel.h) if
// it does more than end. "kernel" is the Linux source, by file; "man" its man page.
#include <errno.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>

// A request's life in the kernel. The explorer moves it by the rows below.
enum req_state {
    GONE,
    WAITING,   // for something outside (a peer, a clock): may never end by itself, but a cancel gets it
    COMING,    // ends soon by itself: running, or its end is on its way
    SIGNALLED, // in a worker, where a cancel's signal reached it: ends soon, maybe with -EINTR
    UNFILED,   // its fd names no file: its -EBADF is on its way
    CUT,       // cancelled: its -ECANCELED is on its way
    POSTING,   // ended with a fixed result, whose CQE is on its way
    KEEPING, // SEND_ZC: its result is posted, and the kernel still reads its bytes
};
#define IN(state) (1u << (state))
#define RUNS (IN(WAITING) | IN(COMING) | IN(SIGNALLED))

// Where a request waits, which says what a cancel may find. RETRIED: where a full peer still polls as
// ready, so it is tried again and again as task work, then in a worker.
enum where { INLINE, POLLED, WORKER, TIMER, RETRIED };

// Which field of the SQE names the memory the kernel uses until the request ended.
enum mem { NO_MEM, ADDR, OFF };

static const struct kop {
    const char *name;
    enum req_state start;
    enum where where;
    int file; // acts on sqe->fd
    enum mem mem;
} KOPS[IORING_OP_LAST] = {
    [IORING_OP_NOP] = {"NOP", COMING, INLINE, 0, NO_MEM},
    [IORING_OP_READ] = {"READ", WAITING, WORKER, 1, ADDR},
    [IORING_OP_WRITE] = {"WRITE", WAITING, WORKER, 1, ADDR},
    [IORING_OP_ACCEPT] = {"ACCEPT", COMING, INLINE, 1, NO_MEM}, // IORING_ACCEPT_DONTWAIT: never waits
    [IORING_OP_CONNECT] = {"CONNECT", WAITING, WORKER, 1, ADDR},
    [IORING_OP_RECV] = {"RECV", WAITING, POLLED, 1, ADDR},
    [IORING_OP_SEND] = {"SEND", WAITING, POLLED, 1, ADDR},
    [IORING_OP_CLOSE] = {"CLOSE", COMING, INLINE, 1, NO_MEM},
    [IORING_OP_TIMEOUT] = {"TIMEOUT", WAITING, TIMER, 0, ADDR},
    [IORING_OP_ASYNC_CANCEL] = {"ASYNC_CANCEL", POSTING, INLINE, 0, NO_MEM},
    [IORING_OP_POLL_ADD] = {"POLL_ADD", WAITING, POLLED, 1, NO_MEM},
    [IORING_OP_SENDMSG] = {"SENDMSG", WAITING, POLLED, 1, ADDR},
    [IORING_OP_RECVMSG] = {"RECVMSG", WAITING, POLLED, 1, ADDR},
    [IORING_OP_SEND_ZC] = {"SEND_ZC", WAITING, POLLED, 1, ADDR},
    [IORING_OP_SENDMSG_ZC] = {"SENDMSG_ZC", WAITING, POLLED, 1, ADDR},
    [IORING_OP_OPENAT] = {"OPENAT", COMING, WORKER, 0, ADDR},
    [IORING_OP_FSYNC] = {"FSYNC", COMING, WORKER, 1, NO_MEM},
    [IORING_OP_STATX] = {"STATX", COMING, WORKER, 1, OFF},
    [IORING_OP_FTRUNCATE] = {"FTRUNCATE", COMING, WORKER, 1, NO_MEM},
    [IORING_OP_SHUTDOWN] = {"SHUTDOWN", COMING, WORKER, 1, NO_MEM},
    [IORING_OP_MSG_RING] = {"MSG_RING", COMING, INLINE, 0, NO_MEM}, // the CQE a notify posts into the ring
};

// A result that depends on the request.
enum { FULL = 0x10000, SHORT, LONG, NEW_FD, MASK };
#define ERESTARTSYS 512 // the kernel's own: EINTR, where a system call returns it
#define ANY 255 // every opcode but SEND_ZC, whose rows are its own
// The rows' opcode for an SQE's: a SENDMSG_ZC ends as a SEND_ZC does (one function in the kernel's net.c).
#define ROW_OP(op) ((op) == IORING_OP_SENDMSG_ZC ? IORING_OP_SEND_ZC : (op))

// Whether every scenario tries a row, or only as one of its `faults`, or only if it VARIES: another
// count, where the driver does nothing else with it.
enum rare { ALWAYS, FAULT, VARIANT };

static const struct outcome {
    uint8_t op;
    uint8_t from;    // IN(state) it may happen in
    int32_t res;
    uint32_t flags;  // the CQE's
    uint8_t next;    // enum req_state
    uint8_t kind;    // enum rare
    const char *source;
} OUTCOMES[] = {
    {ANY, IN(CUT), -ECANCELED, 0, GONE, ALWAYS, "man io_uring_prep_cancel(3)"},
    {ANY, IN(SIGNALLED), -ECANCELED, 0, GONE, ALWAYS, "seen: a worker that had not begun the op; kernel io_uring.c, io_wq_submit_work"},
    {ANY, IN(SIGNALLED), -EINTR, 0, GONE, ALWAYS, "kernel io-wq.c: a cancel signals the worker; seen, a CONNECT to a full Unix backlog"},
    {ANY, IN(WAITING) | IN(COMING), -EINTR, 0, GONE, FAULT, "seen: a pty's WRITE, under signals to the process. Of a WORKER's op only (fits)"},
    {IORING_OP_OPENAT, IN(COMING), -ERESTARTSYS, 0, GONE, FAULT, "kernel openclose.c, io_openat2: the error as the file system gave it"},
    {IORING_OP_FSYNC, IN(COMING), -ERESTARTSYS, 0, GONE, FAULT, "kernel sync.c, io_fsync: the same"},
    {ANY, IN(UNFILED), -EBADF, 0, GONE, ALWAYS, "man io_uring_enter(2)"},
    {IORING_OP_NOP, IN(COMING), 0, 0, GONE, ALWAYS, "man io_uring_prep_nop(3)"},
    {IORING_OP_MSG_RING, IN(COMING), 0, 0, GONE, ALWAYS, "man io_uring_register(2), IORING_REGISTER_SEND_MSG_RING: at once, or as the target's task work"},
    {IORING_OP_READ, RUNS, FULL, 0, GONE, ALWAYS, "man read(2)"},
    {IORING_OP_READ, RUNS, SHORT, 0, GONE, VARIANT, "man read(2)"},
    {IORING_OP_READ, RUNS, 0, 0, GONE, VARIANT, "man read(2): end of file"},
    {IORING_OP_READ, RUNS, -ECONNRESET, 0, GONE, FAULT, "man recv(2)"},
    {IORING_OP_WRITE, RUNS, FULL, 0, GONE, ALWAYS, "man write(2)"},
    {IORING_OP_WRITE, RUNS, SHORT, 0, GONE, VARIANT, "man write(2)"},
    {IORING_OP_WRITE, RUNS, -EPIPE, 0, GONE, FAULT, "man write(2)"},
    {IORING_OP_ACCEPT, IN(COMING), NEW_FD, 0, GONE, ALWAYS, "man accept(2)"},
    {IORING_OP_ACCEPT, IN(COMING), -EAGAIN, 0, GONE, ALWAYS, "man io_uring_prep_accept(3): IORING_ACCEPT_DONTWAIT"},
    {IORING_OP_CONNECT, RUNS, 0, 0, GONE, ALWAYS, "man connect(2)"},
    {IORING_OP_CONNECT, RUNS, -ECONNREFUSED, 0, GONE, FAULT, "man connect(2)"},
    {IORING_OP_RECV, RUNS, FULL, 0, GONE, ALWAYS, "man recv(2)"},
    {IORING_OP_RECV, RUNS, SHORT, 0, GONE, VARIANT, "man recv(2)"},
    {IORING_OP_RECV, RUNS, LONG, 0, GONE, ALWAYS, "man recv(2): MSG_TRUNC gives a datagram's whole length"},
    {IORING_OP_RECV, RUNS, 0, 0, GONE, VARIANT, "man recv(2): end of stream"},
    {IORING_OP_RECV, RUNS, -ECONNRESET, 0, GONE, FAULT, "man recv(2)"},
    {IORING_OP_SEND, RUNS, FULL, 0, GONE, ALWAYS, "man send(2)"},
    {IORING_OP_SEND, RUNS, SHORT, 0, GONE, VARIANT, "man send(2)"},
    {IORING_OP_SEND, RUNS, -EPIPE, 0, GONE, FAULT, "man send(2)"},
    {IORING_OP_SEND, RUNS, -ENOMEM, 0, GONE, FAULT, "man send(2)"},
    {IORING_OP_CLOSE, IN(COMING), 0, 0, POSTING, ALWAYS, "man close(2)"},
    {IORING_OP_TIMEOUT, RUNS, -ETIME, 0, GONE, ALWAYS, "man io_uring_prep_timeout(3)"},
    {IORING_OP_POLL_ADD, RUNS, MASK, 0, GONE, ALWAYS, "man io_uring_prep_poll_add(3)"},
    {IORING_OP_POLL_ADD, RUNS, POLLERR | POLLHUP, 0, GONE, VARIANT, "man poll(2): both come unasked"},
    {IORING_OP_POLL_ADD, RUNS, POLLRDHUP, 0, GONE, VARIANT, "seen on 7.0, not 7.3.9: the peer's half close ends a POLLOUT alone (driver_test, polls)"},
    {IORING_OP_SENDMSG, RUNS, FULL, 0, GONE, ALWAYS, "man sendmsg(2)"},
    {IORING_OP_SEND, IN(COMING), -EAGAIN, 0, GONE, ALWAYS, "man send(2): MSG_DONTWAIT (fits)"},
    {IORING_OP_SENDMSG, IN(COMING), -EAGAIN, 0, GONE, ALWAYS, "man send(2): MSG_DONTWAIT (fits)"},
    {IORING_OP_SENDMSG, RUNS, -EPIPE, 0, GONE, FAULT, "man sendmsg(2)"},
    {IORING_OP_RECVMSG, RUNS, FULL, 0, GONE, ALWAYS, "man recvmsg(2)"},
    {IORING_OP_RECVMSG, RUNS, SHORT, 0, GONE, VARIANT, "man recvmsg(2)"},
    {IORING_OP_RECVMSG, RUNS, 0, 0, GONE, VARIANT, "man recvmsg(2): an empty datagram, or end of stream"},
    {IORING_OP_RECVMSG, RUNS, -ECONNREFUSED, 0, GONE, FAULT, "man recvmsg(2)"},
    {IORING_OP_OPENAT, RUNS, NEW_FD, 0, GONE, ALWAYS, "man open(2)"},
    {IORING_OP_OPENAT, RUNS, -ENOENT, 0, GONE, FAULT, "man open(2)"},
    {IORING_OP_FSYNC, RUNS, 0, 0, GONE, ALWAYS, "man fsync(2)"},
    {IORING_OP_FSYNC, RUNS, -EIO, 0, GONE, FAULT, "man fsync(2)"},
    {IORING_OP_STATX, RUNS, 0, 0, GONE, ALWAYS, "man statx(2)"},
    {IORING_OP_STATX, RUNS, -EACCES, 0, GONE, FAULT, "man statx(2)"},
    {IORING_OP_FTRUNCATE, RUNS, 0, 0, GONE, ALWAYS, "man ftruncate(2)"},
    {IORING_OP_FTRUNCATE, RUNS, -EIO, 0, GONE, FAULT, "man ftruncate(2)"},
    {IORING_OP_SHUTDOWN, RUNS, 0, 0, GONE, ALWAYS, "man shutdown(2)"},
    {IORING_OP_SHUTDOWN, RUNS, -ENOTCONN, 0, GONE, FAULT, "man shutdown(2)"},
    // The kernel's MORE promises a notification, errors and cancels included.
    {IORING_OP_SEND_ZC, RUNS, FULL, IORING_CQE_F_MORE, KEEPING, ALWAYS, "man io_uring_prep_send_zc(3)"},
    {IORING_OP_SEND_ZC, RUNS, SHORT, IORING_CQE_F_MORE, KEEPING, VARIANT, "man send(2)"},
    {IORING_OP_SEND_ZC, RUNS, -EPIPE, IORING_CQE_F_MORE, KEEPING, FAULT, "kernel net.c, io_send_zc: errors too"},
    {IORING_OP_SEND_ZC, RUNS, -ENOMEM, IORING_CQE_F_MORE, KEEPING, FAULT, "past RLIMIT_MEMLOCK: driver_test's send_zc"},
    {IORING_OP_SEND_ZC, RUNS, -ENOMEM, 0, GONE, FAULT, "kernel net.c, io_send_zc_prep: no memory for the notification"},
    {IORING_OP_SEND_ZC, IN(CUT), -ECANCELED, IORING_CQE_F_MORE, KEEPING, ALWAYS, "kernel net.c, io_sendrecv_fail"},
    {IORING_OP_SEND_ZC, IN(UNFILED), -ENOMEM, IORING_CQE_F_MORE, KEEPING, FAULT, "seen: past RLIMIT_MEMLOCK, before the fd is looked up"},
    {IORING_OP_SEND_ZC, IN(UNFILED), -EBADF, IORING_CQE_F_MORE, KEEPING, ALWAYS, "kernel net.c, io_sendrecv_fail"},
    {IORING_OP_SEND_ZC, IN(KEEPING), 0, IORING_CQE_F_NOTIF, GONE, ALWAYS, "man io_uring_prep_send_zc(3)"},
    // Not seen, and not promised either: the man page says which CQE announces, not which is first.
    {IORING_OP_SEND_ZC, RUNS, FULL, IORING_CQE_F_NOTIF, POSTING, FAULT, "not excluded by the man page: the notification first"},
};

// What a cancel may do to a request it names (WAITING or COMING), by where it is.
static const struct cancel {
    enum where where;
    uint8_t from;
    int32_t res; // the cancel's
    uint8_t next;
    const char *source;
} CANCELS[] = {
    {POLLED, IN(WAITING), 0, CUT, "man io_uring_prep_cancel(3)"},
    {POLLED, IN(WAITING), -ENOENT, COMING, "man io_uring_prep_cancel(3): it ended first, its CQE on its way"},
    {POLLED, IN(COMING), -ENOENT, COMING, "as above"},
    {WORKER, IN(WAITING) | IN(COMING) | IN(UNFILED), 0, CUT, "man io_uring_prep_cancel(3): it hadn't started"},
    {WORKER, IN(WAITING) | IN(COMING) | IN(SIGNALLED), -EALREADY, SIGNALLED, "man io_uring_prep_cancel(3): it is running"},
    {WORKER, IN(WAITING) | IN(COMING), -ENOENT, COMING, "it ended first"},
    {WORKER, IN(UNFILED), -EALREADY, UNFILED, "seen: a worker looks the fd up"},
    {WORKER, IN(UNFILED), -EALREADY, CUT, "seen: or hasn't yet"},
    {WORKER, IN(SIGNALLED), -ENOENT, SIGNALLED, "it ended since"},
    {WORKER, IN(UNFILED), -ENOENT, UNFILED, "it ended first"},
    {POLLED, IN(UNFILED), -ENOENT, UNFILED, "it ended first"},
    {RETRIED, IN(WAITING) | IN(COMING), -ENOENT, WAITING, "seen, and ISSUES.md, kernel 2: between two tries no cancel finds it"},
    {TIMER, IN(WAITING), 0, CUT, "man io_uring_prep_cancel(3)"},
    {TIMER, IN(WAITING), -EALREADY, COMING, "kernel timeout.c, io_timeout_extract: its timer is firing"},
    {TIMER, IN(WAITING) | IN(COMING), -ENOENT, COMING, "it fired first"},
};

// Whether request `s` is a send that never waits.
static int only_tries(const struct io_uring_sqe *s) {
    return (s->opcode == IORING_OP_SEND || s->opcode == IORING_OP_SENDMSG) && s->msg_flags & MSG_DONTWAIT;
}

// Where request `s` waits: a CONNECT or a send to a Unix address is RETRIED, unless it went to a worker
// at once, or doesn't wait.
static enum where where_of(const struct io_uring_sqe *s) {
    const struct sockaddr *to = NULL;
    if (s->opcode == IORING_OP_CONNECT) to = (const struct sockaddr *)(uintptr_t)s->addr;
    if (s->opcode == IORING_OP_SENDMSG) to = ((const struct msghdr *)(uintptr_t)s->addr)->msg_name;
    if (s->flags & IOSQE_ASYNC) return WORKER;
    if (only_tries(s)) return INLINE;
    return to && to->sa_family == AF_UNIX ? RETRIED : KOPS[s->opcode].where;
}

// What a submission of `n` requests, or a wait for completions, may do beside what is asked: each
// a branch of kernel.h's fake enter, by this name.
enum enters { TAKES_PART, INTERRUPTED, OVERFLOWN, ENTERS };
static const struct enter {
    int err;
    const char *source;
} ENTER_FAULTS[ENTERS] = {
    [TAKES_PART] = {EAGAIN, "man io_uring_enter(2), EAGAIN; kernel io_uring.c, io_submit_sqes: no memory for a request: the count so far, or -EAGAIN; it doesn't wait then"},
    [INTERRUPTED] = {EINTR, "man io_uring_enter(2), EINTR: only where nothing was submitted, else the count"},
    [OVERFLOWN] = {EBUSY, "man io_uring_enter(2), EBUSY: overflowed CQEs that don't fit the ring yet"},
};
