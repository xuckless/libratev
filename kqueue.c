// kqueue backend of the libratev ABI (ratev.h), for macOS and FreeBSD. common.c keeps
// the handles, held data and push's checks; this file emulates completions on a readiness
// API (CONTRACT.md §14, "kqueue"):
//
// - wait starts each queued op in push order by trying its syscall at once, into or from
//   the driver's own buffer. One that would block joins its fd's list for EVFILT_READ or
//   EVFILT_WRITE, a READABLE or POLL its list of polls, and is tried again each time its filter
//   fires. Several ops share one fd's filter, which is armed one-shot whenever one waits for it. If
//   it fires and none of its list can go on, it would fire at once again: they are tried again after
//   a pause instead.
// - TIMEOUT is an EVFILT_TIMER, notify an EVFILT_USER: the kqueue is the driver's only fd.
// - A completed op queues its completion here, which reap hands out.

#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

// SEND_ZC is SEND here: every one is sent from a copy (common.h).
const int ZC_COPIES = 1;

// What an op waits for when its first try would block: its fd's EVFILT_READ or EVFILT_WRITE, or, a
// READABLE or a POLL, either or both, as its events say. A TIMEOUT, and an op that is LATER, wait for a
// timer instead. Ops without a row never wait for their fd.
enum waits { NEVER, READING, WRITING, POLLING };
static const enum waits WAITS[RATEV_OPCODES] = {
    [RATEV_READ] = READING,
    [RATEV_WRITE] = WRITING,
    [RATEV_CONNECT] = WRITING,
    [RATEV_RECV] = READING,
    [RATEV_SEND] = WRITING,
    [RATEV_READABLE] = POLLING,
    [RATEV_SENDTO] = WRITING,
    [RATEV_RECVFROM] = READING,
    [RATEV_SEND_ZC] = WRITING,
    [RATEV_RECV_DGRAM] = READING,
    [RATEV_SENDMSG] = WRITING,
    [RATEV_RECVMSG] = READING,
    [RATEV_POLL] = POLLING,
    [RATEV_SENDV] = WRITING,
    [RATEV_SENDMSG_ZC] = WRITING,
};
// Each fd has a list of waiting ops per enum waits but NEVER.
#define SIDES 3
#define SIDE(opcode) (WAITS[opcode] - READING)
// The poll events that a filter tells of.
#define READ_FILTER (RATEV_POLL_READ | RATEV_POLL_PEER_HUP)
#define WRITE_FILTER RATEV_POLL_WRITE

// SEND never raises SIGPIPE: FreeBSD has MSG_NOSIGNAL; macOS sets SO_NOSIGPIPE first.
#if defined(MSG_NOSIGNAL) && !defined(__APPLE__)
#define SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
#define SEND_FLAGS MSG_DONTWAIT
#endif
// The most entries open takes, as io_uring's.
#define MAX_ENTRIES 32768
// kevent changes batched per call, and events taken per call.
#define CHANGES 64
// macOS takes 13 us to say that nothing is ready at a timeout of zero, and 0.3 us at KEVENT_FLAG_IMMEDIATE, which only
// kevent64 takes. A kqueue is for one of the two calls alone, so there every call is kevent64.
#ifdef __APPLE__
typedef struct kevent64_s event;
#define SET(ev, ident, filter, flags, fflags, data, udata) EV_SET64(ev, ident, filter, flags, fflags, data, udata, 0, 0)
#else
typedef struct kevent event;
#define SET(ev, ident, filter, flags, fflags, data, udata) EV_SET(ev, ident, filter, flags, fflags, data, (void *)(udata))
#endif
// Ops wait only on fds below this, as the driver's own fds are (common.c); one above
// completes with -EBADF.
#define WATCH_FDS (1u << 20)
// No op: ends a list.
#define NONE UINT32_MAX
// attempt's results for an op that isn't done: its fd's filter will fire when it can go on; nothing
// says when, so it tries again after a pause; and a TIMEOUT, whose timer is set.
#define WAIT INT32_MIN
#define LATER (INT32_MIN + 1)
#define TIMED (INT32_MIN + 2)

// One op's lifecycle: pushed, started and waiting on its fd's filter or on a timer, and
// FREE again once it completed.
enum phase { FREE, QUEUED, WATCHING, TIMING };

struct op {
    uint64_t user;
    uint64_t arg;   // READ, WRITE: the file position; CANCEL: the target's user; OPENAT: the mode;
                    // FTRUNCATE: the length
    uint64_t flags; // OPENAT: RATEV_O_*; FSYNC: RATEV_FSYNC_DATA; SHUTDOWN: RATEV_SHUT_* (op->len);
                    // READABLE, POLL: POLL_EVENTS
    uint8_t *bytes; // the op's held data, or NULL
    size_t len;
    int32_t fd;
    uint32_t opcode;
    uint32_t next;  // the next op in its fd's list, or in the free list
    uintptr_t seq;  // moves on at each use of the record, so a timer's event names one use
    uint32_t msg_flags; // RECVFROM, RECV_DGRAM, RECVMSG: RATEV_MSG_TRUNC, for reaped
    uint32_t pause; // pause_until's
    enum phase phase;
};

// One list of ops waiting on an fd, oldest first.
struct watch {
    uint32_t head, tail;
};

struct fd_watch {
    struct watch side[SIDES]; // readers, writers, polls
    // What its filters are armed for: WRITE; READ, or PEER_HUP alone, for which EVFILT_READ has a
    // low-water mark that no waiting bytes reach.
    uint32_t armed;
};

struct ratev_driver {
    struct shared shared; // fds: the kqueue, twice
    uint32_t entries;
    // Pushed ops not yet started, in push order.
    uint32_t *queue;
    uint32_t queued;
    // Op records, and the free ones' list. `live`: those not FREE.
    struct op *ops;
    uint32_t ops_cap, free, live;
    uint32_t pausing; // ops that are TIMING and no TIMEOUT
    // By fd: the ops waiting on it and its filters.
    struct fd_watch *watches;
    uint32_t watches_cap;
    // Completions ready to reap, from done[done_head]; flags bit 0 marks an op with data's own,
    // the bits above its RATEV_MSG_* flags.
    // There is always room for one per live op, so finishing never fails.
    struct ratev_done *done;
    size_t done_head, done_len, done_cap;
    event changes[CHANGES];
    int nchanges;
    event events[CHANGES];
    event receipts[CHANGES];
    // A notify arrived and hasn't yet ended a wait.
    int woken;
};

static const struct timespec ZERO;

// kevent, on either system; &ZERO never waits. macOS before 10.11 ignores the flag, so the timeout goes with it.
static int ask(int fd, const event *changes, int nchanges, event *events, int nevents, const struct timespec *timeout) {
#ifdef __APPLE__
    return kevent64(fd, changes, nchanges, events, nevents, timeout == &ZERO ? KEVENT_FLAG_IMMEDIATE : 0, timeout);
#else
    return kevent(fd, changes, nchanges, events, nevents, timeout);
#endif
}

static int32_t cancel(struct ratev_driver *d, uint64_t user);
static void cut_timing(struct ratev_driver *d, uint32_t i);

static struct ratev_driver *driver(struct shared *s) {
    return (struct ratev_driver *)s;
}

static int kq(const struct ratev_driver *d) {
    return d->shared.fds[0];
}

// Queues the op's completion and frees its record.
static void finish(struct ratev_driver *d, uint32_t i, int32_t result) {
    struct op *o = &d->ops[i];
    d->done[d->done_len++] = (struct ratev_done){.user = o->user, .result = result, .flags = (o->bytes != NULL) | o->msg_flags << 1};
    o->phase = FREE;
    o->next = d->free;
    d->free = i;
    d->live--;
}

// Takes op i out of its fd's list.
static void drop(struct ratev_driver *d, struct watch *w, uint32_t i) {
    uint32_t *link = &w->head, prev = NONE;
    while (*link != i) {
        prev = *link;
        link = &d->ops[*link].next;
    }
    *link = d->ops[i].next;
    if (w->tail == i) w->tail = prev;
}

static void dispatch(struct ratev_driver *d, const event *ev);

// Hands the kernel the pending changes without waiting. Each asks for a receipt, so the
// call takes none of the kqueue's events; a change that failed fails its ops.
static void flush(struct ratev_driver *d) {
    for (int k = 0; k < d->nchanges; k++) d->changes[k].flags |= EV_RECEIPT;
    int n = ask(kq(d), d->changes, d->nchanges, d->receipts, d->nchanges, &ZERO);
    for (int k = 0; n < 0 && k < d->nchanges; k++) {
        d->receipts[k] = d->changes[k];
        d->receipts[k].flags |= EV_ERROR;
        d->receipts[k].data = errno;
    }
    n = n < 0 ? d->nchanges : n;
    d->nchanges = 0;
    for (int k = 0; k < n; k++) dispatch(d, &d->receipts[k]);
}

// Adds a change for the next kevent call.
static void change(struct ratev_driver *d, uintptr_t ident, short filter, unsigned short flags, unsigned fflags,
                   intptr_t data, uintptr_t udata) {
    if (d->nchanges == CHANGES) flush(d);
    SET(&d->changes[d->nchanges], ident, filter, flags, fflags, data, udata);
    d->nchanges++;
}

// Arms fd's filters for what its lists wait for, unless they are armed for that already.
static void arm(struct ratev_driver *d, uint32_t fd) {
    struct fd_watch *f = &d->watches[fd];
    uint32_t want = (f->side[0].head != NONE ? RATEV_POLL_READ : 0) | (f->side[1].head != NONE ? RATEV_POLL_WRITE : 0);
    for (uint32_t i = f->side[2].head; i != NONE; i = d->ops[i].next) want |= (uint32_t)d->ops[i].flags;
    uint32_t reads = want & RATEV_POLL_READ ? RATEV_POLL_READ : want & RATEV_POLL_PEER_HUP;
    if (reads && !(f->armed & (RATEV_POLL_READ | reads))) {
        int hup = reads == RATEV_POLL_PEER_HUP;
        change(d, fd, EVFILT_READ, EV_ADD | EV_ONESHOT, hup ? NOTE_LOWAT : 0, hup ? INT32_MAX : 0, 0);
        f->armed = (f->armed & WRITE_FILTER) | reads;
    }
    if ((want & WRITE_FILTER) && !(f->armed & WRITE_FILTER)) {
        change(d, fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, 0);
        f->armed |= WRITE_FILTER;
    }
}

// Makes op i, whose try would block, wait on its fd's list.
static void watch(struct ratev_driver *d, uint32_t i) {
    struct op *o = &d->ops[i];
    if (o->fd < 0 || (uint32_t)o->fd >= WATCH_FDS) {
        finish(d, i, -RATEV_EBADF);
        return;
    }
    if ((uint32_t)o->fd >= d->watches_cap) {
        uint32_t cap = d->watches_cap ? d->watches_cap : 64;
        while (cap <= (uint32_t)o->fd) cap *= 2;
        struct fd_watch *grown = realloc(d->watches, cap * sizeof *grown);
        if (!grown) {
            finish(d, i, -RATEV_ENOMEM);
            return;
        }
        for (uint32_t fd = d->watches_cap; fd < cap; fd++) grown[fd] = (struct fd_watch){.side = {{NONE, NONE}, {NONE, NONE}, {NONE, NONE}}};
        d->watches = grown;
        d->watches_cap = cap;
    }
    struct fd_watch *f = &d->watches[o->fd];
    struct watch *w = &f->side[SIDE(o->opcode)];
    // An fd nobody waits on registers again: its filters may be armed in name only, left by a
    // cancel that emptied its lists, after which the fd was closed (and the knotes with it) and the
    // number reused. EV_ADD on a live knote just re-arms it.
    if (f->side[0].head == NONE && f->side[1].head == NONE && f->side[2].head == NONE) f->armed = 0;
    o->phase = WATCHING;
    o->next = NONE;
    if (w->tail == NONE) w->head = i;
    else d->ops[w->tail].next = i;
    w->tail = i;
    arm(d, (uint32_t)o->fd);
}

// What a try that gave `r` leaves of op i, which is in no list: it is done, or waits again. An
// interrupted op did nothing, so it tries again (CONTRACT.md §8, "Interrupted ops"); after a pause,
// since what interrupts it may do so each time. But a CLOSE closed its fd.
static void settle(struct ratev_driver *d, uint32_t i, int32_t r) {
    struct op *o = &d->ops[i];
    switch (r == -RATEV_EINTR && o->opcode != RATEV_CLOSE ? LATER : r) {
    case WAIT:
        watch(d, i);
        return;
    case LATER: {
        uint64_t until = pause_until(&o->pause, d->pausing++), now = ratev_clock_ns();
        o->phase = TIMING;
        change(d, i, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS, until > now ? (intptr_t)(until - now) : 1, o->seq);
        return;
    }
    case TIMED:
        o->phase = TIMING;
        return;
    default:
        finish(d, i, r);
    }
}

// Sets O_NONBLOCK on fd, which pipes, files and macOS's sends need, having no per-call flag. It changes
// the open file for every holder (CONTRACT.md §14). 0, or -1 with errno.
static int nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : flags & O_NONBLOCK ? 0 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// A syscall's count, WAIT if it failed with `waits`, or its error.
static int32_t result(ssize_t n, int waits) {
    return n >= 0 ? (int32_t)n : errno == waits ? WAIT : error_of(errno);
}

// recvmsg that never waits and keeps none of the fds that a Unix peer sent along.
static ssize_t receive(int fd, struct msghdr *m) {
#ifdef __APPLE__
    // macOS opens every fd sent, also where the control buffer has no room for it or there is none,
    // and names only those that fit: so each receive has room for the most one message has, 512.
    _Alignas(struct cmsghdr) uint8_t room[CMSG_SPACE(512 * sizeof(int)) + CONTROL];
    struct msghdr all = *m;
    all.msg_control = room;
    all.msg_controllen = sizeof room;
    ssize_t n = recvmsg(fd, &all, MSG_DONTWAIT);
    if (n < 0) return n;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&all); c; c = CMSG_NXTHDR(&all, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        uint8_t *end = (uint8_t *)c + c->cmsg_len;
        for (uint8_t *at = CMSG_DATA(c); at + sizeof(int) <= end; at += sizeof(int)) {
            int passed;
            memcpy(&passed, at, sizeof passed);
            close(passed);
        }
    }
    m->msg_namelen = all.msg_namelen;
    m->msg_flags = all.msg_flags;
    if (m->msg_controllen > all.msg_controllen) m->msg_controllen = all.msg_controllen;
    if (m->msg_controllen) memcpy(m->msg_control, room, m->msg_controllen);
    return n;
#else
    return recvmsg(fd, m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
#endif
}

// read, on what has no position: a socket's is a receive where that takes care of passed fds.
static ssize_t read_stream(int fd, uint8_t *bytes, size_t len) {
#ifdef __APPLE__
    struct iovec iov = {bytes, len};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1};
    ssize_t n = receive(fd, &m);
    if (n >= 0 || errno != ENOTSOCK) return n;
#endif
    return read(fd, bytes, len);
}

// Tries op i: at its start or after a pause (ev NULL), or again once its filter fired.
// Gives its result, or WAIT, LATER or TIMED. One arm per opcode.
static int32_t attempt(struct ratev_driver *d, uint32_t i, const event *ev) {
    struct op *o = &d->ops[i];
    switch (o->opcode) {
    case RATEV_NOP:
        return 0;
    case RATEV_READ: {
        if (!ev && nonblocking(o->fd) < 0) return error_of(errno);
        ssize_t n = o->arg == UINT64_MAX ? read_stream(o->fd, o->bytes, o->len) : pread(o->fd, o->bytes, o->len, (off_t)o->arg);
        // A pipe or socket has no position: io_uring ignores it there, and so does this.
        if (n < 0 && errno == ESPIPE) n = read_stream(o->fd, o->bytes, o->len);
        return result(n, EAGAIN);
    }
    case RATEV_WRITE: {
        if (!ev && nonblocking(o->fd) < 0) return error_of(errno);
        return result(write_op(o->fd, o->bytes, o->len, o->arg), EAGAIN);
    }
    case RATEV_ACCEPT: {
        // ACCEPT never waits: a blocking listener is made non-blocking.
        if (nonblocking(o->fd) < 0) return error_of(errno);
        int fd = accept(o->fd, NULL, NULL);
        if (fd < 0) return error_of(errno);
        // The new fd is blocking and close-on-exec; a BSD accept gives it the listener's O_NONBLOCK.
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
            int err = error_of(errno);
            close(fd);
            return err;
        }
        return fd;
    }
    case RATEV_CONNECT: {
        if (ev) {
            int err = 0;
            socklen_t len = sizeof err;
            if (getsockopt(o->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) err = errno;
            return err ? error_of(err) : 0;
        }
        // Non-blocking for the connect alone: the socket keeps the caller's flags.
        int flags = fcntl(o->fd, F_GETFL);
        if (flags < 0) return error_of(errno);
        fcntl(o->fd, F_SETFL, flags | O_NONBLOCK);
        int r = connect(o->fd, (const struct sockaddr *)o->bytes, (socklen_t)o->len), err = errno;
        fcntl(o->fd, F_SETFL, flags);
        return r == 0 ? 0 : err == EINPROGRESS ? WAIT : error_of(err);
    }
    // SEND_ZC is SEND: a readiness API has no zero-copy send to wait on.
    case RATEV_SEND:
    case RATEV_SEND_ZC:
    case RATEV_SENDV:
    case RATEV_SENDMSG_ZC:
    case RATEV_SENDTO:
    case RATEV_SENDMSG: {
#ifdef SO_NOSIGPIPE
        // A socket shut down both ways refuses the option (EINVAL), and a send on it would raise
        // the signal: it gives the send's own error instead.
        int on = 1;
        // And its sends ignore MSG_DONTWAIT: one on a full blocking socket would stop the thread.
        if (!ev && nonblocking(o->fd) < 0) return error_of(errno);
        if (!ev && setsockopt(o->fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on) < 0) return error_of(errno == EINVAL ? EPIPE : errno);
#endif
        if (o->opcode == RATEV_SEND || o->opcode == RATEV_SEND_ZC) return result(send(o->fd, o->bytes, o->len, SEND_FLAGS), EAGAIN);
        // A SENDMSG names no destination for the connected peer, and its control messages; a SENDV has neither.
        uint32_t head = OPCODES[o->opcode].head;
        struct head *h = head ? (struct head *)o->bytes : NULL;
        struct mhead *mh = head == sizeof *mh ? (struct mhead *)o->bytes : NULL;
        struct pieces *p = GATHERS(o->opcode) ? (struct pieces *)(o->bytes + head) : NULL;
        struct iovec iov = {o->bytes + head, o->len};
        struct msghdr m = {.msg_name = h && h->addr_len ? h->addr : NULL, .msg_namelen = h ? (socklen_t)h->addr_len : 0,
                           .msg_iov = p ? (struct iovec *)p->slices : &iov, .msg_iovlen = p ? (int)p->count : 1,
                           .msg_control = mh && mh->control_len ? mh->control : NULL, .msg_controllen = mh ? mh->control_len : 0};
        return result(sendmsg(o->fd, &m, SEND_FLAGS), EAGAIN);
    }
    // One datagram: a RECVFROM's sender, a RECVMSG's control messages and either's truncation go
    // to the op at once, since the call is done here. A RECV or RECV_DGRAM asks for no sender, and a
    // RECV says nothing of a cut.
    case RATEV_RECV:
    case RATEV_RECVFROM:
    case RATEV_RECV_DGRAM:
    case RATEV_RECVMSG: {
        uint32_t head = OPCODES[o->opcode].head;
        struct head *h = head ? (struct head *)o->bytes : NULL;
        struct mhead *mh = head == sizeof *mh ? (struct mhead *)o->bytes : NULL;
        struct iovec iov = {o->bytes + head, o->len};
        struct msghdr m = {.msg_name = h ? h->addr : NULL, .msg_namelen = h ? sizeof h->addr : 0, .msg_iov = &iov, .msg_iovlen = 1,
                           .msg_control = mh ? mh->control : NULL, .msg_controllen = mh ? CONTROL : 0};
        ssize_t n = receive(o->fd, &m);
        if (h) h->addr_len = n < 0 ? 0 : (int32_t)m.msg_namelen;
        if (mh && n >= 0) {
            mh->control_len = (uint32_t)m.msg_controllen;
#ifndef __APPLE__
            close_rights(mh);
#endif
        }
        o->msg_flags = n >= 0 && o->opcode != RATEV_RECV && (m.msg_flags & MSG_TRUNC) ? RATEV_MSG_TRUNC : 0;
        return result(n, EAGAIN);
    }
    case RATEV_CLOSE: {
        // Checked again, as push checked it: a driver opened since may have the number. Only EBADF
        // leaves no fd closed: after EINTR or EIO the number is gone too.
        int32_t closed = ratev_close(o->fd);
        if (closed == -RATEV_EBADF) return closed;
        // kqueue dropped the fd's filters with it: its ops would wait forever, or run on
        // whatever file reuses the number. They are cut off, as io_uring cancels (CONTRACT.md §10).
        for (int side = 0; side < SIDES && (uint32_t)o->fd < d->watches_cap; side++) {
            struct watch *w = &d->watches[o->fd].side[side];
            for (uint32_t k = w->head; k != NONE; k = w->head) {
                drop(d, w, k);
                finish(d, k, -RATEV_ECANCELED);
            }
        }
        // And those that pause, but an OPENAT, which has no fd.
        for (uint32_t k = 0; k < d->ops_cap && d->pausing; k++) {
            struct op *p = &d->ops[k];
            if (p->phase == TIMING && p->opcode != RATEV_TIMEOUT && p->opcode != RATEV_OPENAT && p->fd == o->fd) cut_timing(d, k);
        }
        return closed;
    }
    case RATEV_TIMEOUT: {
        int64_t t[2];
        memcpy(t, o->bytes, sizeof t);
        if (t[0] < 0 || t[1] < 0) return -RATEV_EINVAL;
        int64_t ns = t[0] > (INT64_MAX - t[1]) / 1000000000 ? INT64_MAX : t[0] * 1000000000 + t[1];
        change(d, i, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS, (intptr_t)ns, o->seq);
        return TIMED;
    }
    case RATEV_CANCEL:
        return cancel(d, o->arg);
    // A file is always ready, and kqueue has no file ops: the blocking call, here (NERFS.md #31). SHUTDOWN
    // never waits; it wakes the fd's waiting ops, which see the end.
    case RATEV_OPENAT:
    case RATEV_FSYNC:
    case RATEV_STATX:
    case RATEV_FTRUNCATE:
    case RATEV_SHUTDOWN:
        return plain_op(o->opcode, o->fd, o->bytes, o->flags, o->arg);
    case RATEV_READABLE:
    case RATEV_POLL: {
        uint32_t asks = (uint32_t)o->flags, hold = 0;
        if (!ev) {
            // A file is always ready, but at its end kqueue never says so. And only a socket has a
            // low-water mark for a PEER_HUP alone: elsewhere waiting bytes would fire it for ever.
            struct stat st;
            if (fstat(o->fd, &st) < 0) return error_of(errno);
            if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) hold = asks & (RATEV_POLL_READ | RATEV_POLL_WRITE);
            return hold ? (int32_t)hold : asks == RATEV_POLL_PEER_HUP && !S_ISSOCK(st.st_mode) ? -RATEV_EINVAL : WAIT;
        }
        hold = ev->filter == EVFILT_WRITE ? RATEV_POLL_WRITE : RATEV_POLL_READ;
        if (ev->flags & EV_EOF) hold |= RATEV_POLL_HUP | (ev->filter == EVFILT_READ ? RATEV_POLL_PEER_HUP : 0) | (ev->fflags ? RATEV_POLL_ERROR : 0);
        return POLL_ENDS(asks, hold) ? (int32_t)POLL_ENDS(asks, hold) : WAIT;
    }
    }
    return -RATEV_EINVAL;
}

// Ends op i, which is TIMING, before its time.
static void cut_timing(struct ratev_driver *d, uint32_t i) {
    change(d, i, EVFILT_TIMER, EV_DELETE, 0, 0, d->ops[i].seq);
    d->pausing -= d->ops[i].opcode != RATEV_TIMEOUT;
    finish(d, i, -RATEV_ECANCELED);
}

// CANCEL: the op with data under `user` if one holds it, else the first in flight with
// `user`, as io_uring finds its target (CONTRACT.md §10). Nothing here is ever running,
// so the result is 0 or -ENOENT, never -EALREADY.
static int32_t cancel(struct ratev_driver *d, uint64_t user) {
    struct shared *s = &d->shared;
    uint32_t slot = (uint32_t)user, found = NONE;
    if (slot < s->held_cap && s->held[slot].bytes && s->held[slot].user == user) {
        // Its record, unless it completed and another op took that: the users tell, where the
        // bytes might not (a lent buffer's end can be the next block's start).
        struct op *o = &d->ops[s->held[slot].op];
        if ((o->phase == WATCHING || o->phase == TIMING) && o->bytes && o->user == user) found = s->held[slot].op;
    } else {
        for (uint32_t i = 0; i < d->ops_cap && found == NONE; i++) {
            if ((d->ops[i].phase == WATCHING || d->ops[i].phase == TIMING) && d->ops[i].user == user) found = i;
        }
    }
    if (found == NONE) return -RATEV_ENOENT;
    struct op *o = &d->ops[found];
    if (o->phase == TIMING) {
        cut_timing(d, found);
        return 0;
    }
    drop(d, &d->watches[o->fd].side[SIDE(o->opcode)], found);
    finish(d, found, -RATEV_ECANCELED);
    return 0;
}

// One event from kevent: a wake, a timer that ends a TIMEOUT or a pause, or a filter whose ops are tried again. An
// EV_ERROR event, a change that failed, fails the ops behind it; a receipt does nothing.
static void dispatch(struct ratev_driver *d, const event *ev) {
    int failed = (ev->flags & EV_ERROR) != 0;
    if (failed && ev->data == 0) return;
    switch (ev->filter) {
    case EVFILT_USER:
        d->woken = 1;
        return;
    case EVFILT_TIMER: {
        // A deleted timer's receipt or late event names a record since reused, or freed.
        uintptr_t i = ev->ident;
        if (i < d->ops_cap && d->ops[i].phase == TIMING && d->ops[i].seq == (uintptr_t)ev->udata) {
            int timeout = d->ops[i].opcode == RATEV_TIMEOUT;
            d->pausing -= !timeout;
            settle(d, (uint32_t)i, failed ? error_of((int)ev->data) : timeout ? -RATEV_ETIME : attempt(d, (uint32_t)i, NULL));
        }
        return;
    }
    case EVFILT_READ:
    case EVFILT_WRITE: {
        if (ev->ident >= d->watches_cap) return;
        int writes = ev->filter == EVFILT_WRITE, moved = 0;
        uint32_t tells = writes ? WRITE_FILTER : READ_FILTER;
        struct fd_watch *f = &d->watches[ev->ident];
        f->armed &= ~tells;
        // The filter's list, then the polls that wait for what it tells of. It fired, so if none of them
        // can go on, it would at once again: then each tries again after a pause.
        for (int later = 0; later < 2 && !moved; later++) {
            for (int side = writes; side < SIDES; side += 2 - writes) {
                struct watch *w = &f->side[side];
                for (uint32_t i = w->head, next; i != NONE; i = next) {
                    next = d->ops[i].next;
                    if (WAITS[d->ops[i].opcode] == POLLING && !(d->ops[i].flags & tells)) continue;
                    int32_t r = later ? LATER : failed ? error_of((int)ev->data) : attempt(d, i, ev);
                    // FreeBSD refuses a write filter on a pipe nobody reads: to a POLL that is an event.
                    if (r == -RATEV_EPIPE && d->ops[i].opcode == RATEV_POLL) r = RATEV_POLL_ERROR | RATEV_POLL_HUP;
                    if (r == WAIT) continue;
                    drop(d, w, i);
                    settle(d, i, r);
                    moved = 1;
                }
            }
        }
        arm(d, (uint32_t)ev->ident);
        return;
    }
    }
}

void backend_close(struct shared *s) {
    struct ratev_driver *d = driver(s);
    if (kq(d) >= 0) close(kq(d));
    free(d->queue);
    free(d->ops);
    free(d->watches);
    free(d->done);
    free(d);
}

struct shared *backend_open(uint32_t entries, int *err) {
    if (entries == 0 || entries > MAX_ENTRIES) {
        *err = -RATEV_EINVAL;
        return NULL;
    }
    struct ratev_driver *d = calloc(1, sizeof *d);
    uint32_t *queue = malloc(entries * sizeof *queue);
    if (!d || !queue) {
        free(d);
        free(queue);
        *err = -RATEV_ENOMEM;
        return NULL;
    }
    d->queue = queue;
    d->entries = entries;
    d->free = NONE;
    d->shared.fds[0] = d->shared.fds[1] = kqueue();
    event wake;
    SET(&wake, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0);
    if (kq(d) < 0 || fcntl(kq(d), F_SETFD, FD_CLOEXEC) < 0 || ask(kq(d), &wake, 1, NULL, 0, NULL) < 0) {
        *err = error_of(errno);
        backend_close(&d->shared);
        return NULL;
    }
    d->shared.backend = RATEV_BACKEND_KQUEUE;
    return &d->shared;
}

int backend_notify(struct shared *s) {
    event wake;
    SET(&wake, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0);
    return ask(s->fds[0], &wake, 1, NULL, 0, NULL) < 0 ? error_of(errno) : 0;
}

int backend_room(struct shared *s, const struct ratev_op *op) {
    (void)op;
    struct ratev_driver *d = driver(s);
    if (d->queued == d->entries) return -RATEV_EBUSY;
    if (d->free == NONE) {
        uint32_t cap = d->ops_cap ? d->ops_cap * 2 : 64;
        struct op *grown = realloc(d->ops, cap * sizeof *grown);
        if (!grown) return -RATEV_ENOMEM;
        for (uint32_t i = d->ops_cap; i < cap; i++) grown[i] = (struct op){.next = i + 1 < cap ? i + 1 : NONE};
        d->ops = grown;
        d->free = d->ops_cap;
        d->ops_cap = cap;
    }
    if (d->done_len + d->live + 1 > d->done_cap) {
        memmove(d->done, d->done + d->done_head, (d->done_len - d->done_head) * sizeof *d->done);
        d->done_len -= d->done_head;
        d->done_head = 0;
    }
    if (d->done_len + d->live + 1 > d->done_cap) {
        size_t cap = 2 * (d->done_len + d->live + 1);
        struct ratev_done *grown = realloc(d->done, cap * sizeof *grown);
        if (!grown) return -RATEV_ENOMEM;
        d->done = grown;
        d->done_cap = cap;
    }
    return 0;
}

void backend_queue(struct shared *s, const struct ratev_op *op, struct held *held) {
    struct ratev_driver *d = driver(s);
    uint32_t i = d->free;
    struct op *o = &d->ops[i];
    d->free = o->next;
    *o = (struct op){
        .user = op->user,
        .arg = op->opcode == RATEV_CANCEL ? op->addr : op->offset,
        .flags = WAITS[op->opcode] == POLLING ? POLL_EVENTS(op) : op->len,
        .bytes = held ? held->bytes : NULL,
        .len = held ? held->len : 0,
        .fd = op->fd,
        .opcode = op->opcode,
        .next = NONE,
        .seq = o->seq + 1,
        .phase = QUEUED,
    };
    if (held) held->op = i;
    d->queue[d->queued++] = i;
    d->live++;
}

int backend_wait(struct shared *s, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct ratev_driver *d = driver(s);
    uint32_t started = d->queued;
    for (uint32_t k = 0; k < started; k++) {
        uint32_t i = d->queue[k];
        settle(d, i, attempt(d, i, NULL));
    }
    d->queued = 0;
    // Block only while fewer than min_complete completions, a wake counting as one, are ready;
    // with one ready, only until min_usec from the start; with none, only until max_ns.
    uint64_t start = ratev_clock_ns(), gather = start + (uint64_t)min_usec * 1000;
    uint64_t end = max_ns >= 0 && (uint64_t)max_ns < UINT64_MAX - start ? start + (uint64_t)max_ns : UINT64_MAX;
    for (int block = 1; block;) {
        size_t ready = d->done_len - d->done_head + (size_t)d->woken;
        uint64_t until = min_usec && ready && gather < end ? gather : end, now = ratev_clock_ns();
        block = block && min_complete > ready && now < until;
        uint64_t left = now < until ? until - now : 0;
        struct timespec span = {(time_t)(left / 1000000000), (long)(left % 1000000000)};
        int n = ask(kq(d), d->changes, d->nchanges, d->events, CHANGES, !block ? &ZERO : until == UINT64_MAX ? NULL : &span);
        int err = errno;
        if (block && d->shared.timed) d->shared.idle_ns += ratev_clock_ns() - now;
        if (n < 0) {
            // A signal comes after the changes went in; other errors keep them for the next wait.
            if (err == EINTR) d->nchanges = 0;
            return error_of(err);
        }
        d->nchanges = 0;
        for (int k = 0; k < n; k++) dispatch(d, &d->events[k]);
        block = block && min_complete > d->done_len - d->done_head + (size_t)d->woken;
    }
    // The wake ended this wait, or came with what did. One that couldn't block leaves it to the next.
    if (min_complete && max_ns) d->woken = 0;
    return (int)started;
}

int backend_reap(struct shared *s, struct ratev_done *out, size_t cap) {
    struct ratev_driver *d = driver(s);
    size_t n = 0;
    for (; d->done_head < d->done_len && n < cap && n < INT32_MAX; d->done_head++) {
        struct ratev_done done = d->done[d->done_head];
        if (done.flags & 1) reaped(&d->shared, done.user, done.result, done.flags >> 1);
        out[n++] = (struct ratev_done){.user = done.user, .result = done.result};
    }
    if (d->done_head == d->done_len) d->done_head = d->done_len = 0;
    return (int)n;
}
