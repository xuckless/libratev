// The floor on io_uring: raw syscalls, no library, no checks, nothing kept per op. One enter a batch,
// a multishot ACCEPT, one RECV and one SEND a request. FLAGS, any of:
//   l  link: the next RECV goes in with the SEND, linked after it, and the SEND posts no completion unless
//      it fails. One pass of the loop a request instead of two
//   f  registered files; r  registered ring fd
//   m  multishot RECV into a ring of provided buffers of 2 KB (HTTP) or 16 KB
//   x  a plain ring, with no setup flags, as libxev opens it: completions post as they come, not when the loop enters
//   a  one ACCEPT a connection, not a multishot one; c  CLOSE as libratev does it: an op, hard-linked after a cancel of
//      the fd's ops, and not close(2)
//   p  provided buffers as m, but one RECV a request; not multishot
//   w  an idle connection holds no buffers: it waits with a POLL (with m or p: in its RECV, which names none), and has
//      its two from the first byte to the reply's last
//   N  a number: at most N completions handled an enter, not all there are
//   d  the reply by send(2) at once, not by an op; the ring only for what the socket doesn't take
#define _GNU_SOURCE
#include "app.h"

#include <errno.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#define ENTRIES 4096
#define CQES (4 * ENTRIES)
#define BUFS 4096 // provided buffers (m)
#define FILES 65536

// What an op was, in the low bits of its user_data; the rest is its connection.
enum kind { ACCEPT_OP, RECV_OP, SEND_OP, POLL_OP, KINDS };

struct conn {
    struct bytes b;
    int fd, armed; // armed: a multishot RECV is on (m)
    uint8_t buf[][CAP]; // two, or none (w)
};

// A pair of buffers no connection has (w).
union pair {
    union pair *next;
    uint8_t buf[2][CAP];
};

struct ring {
    int fd;
    uint32_t *sq_head, *sq_tail, tail, *cq_head, *cq_tail;
    struct io_uring_sqe *sqes;
    struct io_uring_cqe *cqes;
};

static long sys(long nr, long a, long b, long c, long d) {
    long r = syscall(nr, a, b, c, d, 0L, 0L);
    if (r < 0 && errno != EINTR) perror("io_uring"), exit(1);
    return r;
}

static struct ring open_ring(int plain) {
    struct io_uring_params p = {.flags = IORING_SETUP_CQSIZE | IORING_SETUP_NO_SQARRAY | (plain ? 0 : IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN),
                                .cq_entries = CQES};
    struct ring r = {.fd = (int)sys(__NR_io_uring_setup, ENTRIES, (long)&p, 0, 0)};
    char *m = mmap(NULL, p.cq_off.cqes + CQES * sizeof(struct io_uring_cqe), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r.fd, IORING_OFF_SQ_RING);
    r.sqes = mmap(NULL, ENTRIES * sizeof *r.sqes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r.fd, IORING_OFF_SQES);
    r.sq_head = (uint32_t *)(m + p.sq_off.head);
    r.sq_tail = (uint32_t *)(m + p.sq_off.tail);
    r.cq_head = (uint32_t *)(m + p.cq_off.head);
    r.cq_tail = (uint32_t *)(m + p.cq_off.tail);
    r.cqes = (struct io_uring_cqe *)(m + p.cq_off.cqes);
    return r;
}

static void enter(struct ring *r, uint32_t wait, int registered) {
    uint32_t pending = r->tail - __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
    __atomic_store_n(r->sq_tail, r->tail, __ATOMIC_RELEASE);
    sys(__NR_io_uring_enter, registered ? 0 : r->fd, pending, wait, IORING_ENTER_GETEVENTS | (registered ? IORING_ENTER_REGISTERED_RING : 0));
}

static struct io_uring_sqe *sqe(struct ring *r, uint8_t op, int fd, const void *addr, size_t len, uint64_t user) {
    struct io_uring_sqe *s = &r->sqes[r->tail++ & (ENTRIES - 1)];
    *s = (struct io_uring_sqe){.opcode = op, .fd = fd, .addr = (uint64_t)(uintptr_t)addr, .len = (uint32_t)len, .user_data = user};
    return s;
}

static void serve(int port, enum app app, const char *flags) {
    int link = strchr(flags, 'l') != NULL, files = strchr(flags, 'f') != NULL, reg = strchr(flags, 'r') != NULL;
    int shot = strchr(flags, 'm') != NULL, multi = strpbrk(flags, "mp") != NULL, lean = strchr(flags, 'w') != NULL, direct = strchr(flags, 'd') != NULL, single = strchr(flags, 'a') != NULL, cancel = strchr(flags, 'c') != NULL, fixed = files ? IOSQE_FIXED_FILE : 0;
    const char *digits = strpbrk(flags, "123456789");
    uint32_t most = digits ? (uint32_t)atoi(digits) : UINT32_MAX;
    union pair *spare = NULL;
    size_t size = app == HTTP ? 2048 : CAP;
    struct ring ring = open_ring(strchr(flags, 'x') != NULL), *r = &ring;
    if (reg) {
        struct io_uring_rsrc_update up = {.offset = 0, .data = (uint64_t)r->fd};
        sys(__NR_io_uring_register, r->fd, IORING_REGISTER_RING_FDS, (long)&up, 1);
    }
    if (files) {
        struct io_uring_rsrc_register t = {.nr = FILES, .flags = IORING_RSRC_REGISTER_SPARSE};
        sys(__NR_io_uring_register, r->fd, IORING_REGISTER_FILES2, (long)&t, sizeof t);
    }
    struct io_uring_buf_ring *bufs = NULL;
    uint8_t *pool = NULL;
    if (multi) {
        bufs = mmap(NULL, BUFS * sizeof(struct io_uring_buf), PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_POPULATE, -1, 0);
        pool = mmap(NULL, BUFS * size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_POPULATE, -1, 0);
        struct io_uring_buf_reg t = {.ring_addr = (uint64_t)(uintptr_t)bufs, .ring_entries = BUFS};
        sys(__NR_io_uring_register, r->fd, IORING_REGISTER_PBUF_RING, (long)&t, 1);
        for (uint32_t i = 0; i < BUFS; i++) bufs->bufs[i].addr = (uint64_t)(uintptr_t)(pool + i * size), bufs->bufs[i].len = (uint32_t)size, bufs->bufs[i].bid = (uint16_t)i;
        __atomic_store_n(&bufs->tail, BUFS, __ATOMIC_RELEASE);
    }
    int listener = app_listen(port, 0);
    struct io_uring_sqe *a = sqe(r, IORING_OP_ACCEPT, listener, NULL, 0, ACCEPT_OP);
    a->ioprio = single ? 0 : IORING_ACCEPT_MULTISHOT;
    if (files) a->file_index = IORING_FILE_INDEX_ALLOC;
    for (;;) {
        enter(r, 1, reg);
        uint32_t head = *r->cq_head, tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
        if (tail - head > most) tail = head + most;
        for (; head != tail; head++) {
            // Room for a SEND and its RECV, which an enter between them would unlink.
            if (r->tail - __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE) > ENTRIES - 2) enter(r, 0, reg);
            struct io_uring_cqe *e = &r->cqes[head & (CQES - 1)];
            enum kind kind = e->user_data % KINDS;
            struct conn *c = (struct conn *)(uintptr_t)(e->user_data - kind);
            if (kind == ACCEPT_OP) {
                if (e->res < 0) fprintf(stderr, "accept: %d\n", e->res), exit(1);
                if (single) sqe(r, IORING_OP_ACCEPT, listener, NULL, 0, ACCEPT_OP);
                else if (!(e->flags & IORING_CQE_F_MORE)) fprintf(stderr, "the multishot ACCEPT ended\n"), exit(1);
                c = malloc(sizeof *c + (lean ? 0 : 2 * CAP));
                if (!c) fprintf(stderr, "no memory for a connection\n"), exit(1);
                c->fd = e->res;
                c->armed = 0;
                c->b = (struct bytes){.in = lean ? NULL : c->buf[0], .out = lean ? NULL : c->buf[1]};
            } else if (!c) {
                continue; // a CLOSE, or its cancel
            } else if (e->res <= 0 && !(multi && e->res == -ENOBUFS)) {
                // A failed linked SEND cancels its RECV, whose completion is the last.
                if (kind == SEND_OP && link) continue;
                if (files) sqe(r, IORING_OP_CLOSE, 0, NULL, 0, SEND_OP)->file_index = (uint32_t)c->fd + 1;
                else if (cancel) {
                    struct io_uring_sqe *s = sqe(r, IORING_OP_ASYNC_CANCEL, c->fd, NULL, 0, SEND_OP);
                    s->cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
                    s->flags = IOSQE_IO_HARDLINK;
                    sqe(r, IORING_OP_CLOSE, c->fd, NULL, 0, SEND_OP);
                } else close(c->fd);
                if (lean && c->b.in) ((union pair *)c->b.in)->next = spare, spare = (union pair *)c->b.in;
                free(c);
                continue;
            } else if (kind == SEND_OP) {
                c->b.off += (size_t)e->res;
            } else if (multi && e->res < 0) {
                c->armed = 0;
            } else {
                if (!c->b.in) {
                    union pair *p = spare ? spare : malloc(sizeof *p);
                    if (spare) spare = p->next;
                    c->b.in = p->buf[0], c->b.out = p->buf[1];
                }
                if (multi) {
                    uint16_t bid = (uint16_t)(e->flags >> IORING_CQE_BUFFER_SHIFT);
                    memcpy(c->b.in + c->b.have, pool + bid * size, (size_t)e->res);
                    uint16_t at = bufs->tail;
                    bufs->bufs[at & (BUFS - 1)] = (struct io_uring_buf){.addr = (uint64_t)(uintptr_t)(pool + bid * size), .len = (uint32_t)size, .bid = bid, .resv = at & (BUFS - 1) ? 0 : at};
                    __atomic_store_n(&bufs->tail, (uint16_t)(at + 1), __ATOMIC_RELEASE);
                    c->armed = (e->flags & IORING_CQE_F_MORE) != 0;
                }
                if (kind == RECV_OP) c->b.have += (size_t)e->res;
                if (kind == RECV_OP && app_answer(app, &c->b)) shutdown(c->fd, SHUT_RDWR);
            }
            struct bytes *b = &c->b;
            while (direct && b->off < b->len) {
                ssize_t n = send(c->fd, b->src + b->off, b->len - b->off, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (n <= 0) break;
                b->off += (size_t)n;
            }
            uint64_t user = (uint64_t)(uintptr_t)c;
            if (b->off < b->len) {
                struct io_uring_sqe *s = sqe(r, IORING_OP_SEND, c->fd, b->src + b->off, b->len - b->off, user + SEND_OP);
                s->msg_flags = MSG_NOSIGNAL | (link ? MSG_WAITALL : 0);
                s->flags = (uint8_t)(fixed | (link ? IOSQE_IO_LINK | IOSQE_CQE_SKIP_SUCCESS : 0));
                if (!link) continue;
                b->off = b->len;
            }
            if (lean && kind != POLL_OP && b->in && !b->have) {
                ((union pair *)b->in)->next = spare, spare = (union pair *)b->in;
                b->in = b->out = NULL;
            }
            if (multi && c->armed) continue;
            if (!multi && !b->in) {
                sqe(r, IORING_OP_POLL_ADD, c->fd, NULL, 0, user + POLL_OP)->poll32_events = POLLIN;
                continue;
            }
            struct io_uring_sqe *s = sqe(r, IORING_OP_RECV, c->fd, multi ? NULL : b->in + b->have, multi ? 0 : CAP - b->have, user + RECV_OP);
            s->flags = (uint8_t)(fixed | (multi ? IOSQE_BUFFER_SELECT : 0));
            if (shot) s->ioprio = IORING_RECV_MULTISHOT, c->armed = 1;
        }
        __atomic_store_n(r->cq_head, head, __ATOMIC_RELEASE);
    }
}

int main(int argc, char **argv) {
    app_main(argc, argv, serve);
}
