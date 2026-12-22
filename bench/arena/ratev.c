// The arena's server on libratev, on io_uring or epoll (RATEV_BACKEND): one wait a batch, as docs/IO_URING.md's
// submit policy for request and reply loads. FLAGS, any of:
//   l  lent buffers: RECV and SEND straight from the connection's own (push_buf, take_buf), no copies
//   p  pair: the next RECV is pushed with the SEND, not after it
//   d  direct: the reply by send(2) at once, by this server and not the driver; a SEND for what the socket refused
//   b  batched ACCEPTs: after each READABLE as many as the last batch says will get one: twice it if all did, to BATCH, else
//      those that did. One that gets none takes an fd and gives it back, under a lock the process's threads share
//   w  an idle connection holds no buffers: it waits with READABLE, and has them from the first byte to the reply's last
//   s  the same, waiting with a RECV of SMALL bytes into the driver's own buffer (not with p, nor is w)
//   N  a number: at most N completions reaped a wait, not MOST; 9999: all there are
#include "app.h"
#include "ratev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#define CONNS (RATEV_MAX_HELD / 2 - 1) // each has two held slots
#define BATCH 16
#define SMALL 512
// A wait's share of completions: past it, what came first has left the cache by its reply (docs/IO_URING.md).
#define MOST 128

// A user names a connection's buffer (low 32 bits, its held slot: 2c + 1 receives, 2c + 2 sends) and the op.
enum kind { RECV_OP = 1, SEND_OP, CLOSE_OP, READY_OP, LISTEN_OP, ACCEPT_OP };
#define USER(kind, c) ((uint64_t)(kind) << 32 | (2 * (uint32_t)(c) + ((kind) == SEND_OP ? 2 : 1)))

// HELD: the peer's next bytes came before the SEND ended (p), and wait for it.
enum phase { OPEN, HELD, CLOSING };
// How a connection with nothing to answer waits: w and s, or with its buffers.
enum idle { BUFFERED, READY, SMALL_RECV };
struct conn {
    struct bytes b; // b.in is NULL while it has no buffers
    enum phase phase;
    int fd, ops;           // ops in flight: the entry is free again at 0
    uint32_t next;         // the next free entry
    uint64_t in_id, out_id; // lent
};

struct server {
    int64_t d;
    enum app app;
    int lent, pair, direct, listener;
    enum idle idle;
    int batch, accepts, accepting, got; // the most ACCEPTs pushed at once, how many now, those in flight, and that got one
    uint32_t used, free;
    struct conn *conns;
};

static void push(struct server *s, const struct ratev_op *op, const uint8_t *data, uint64_t id, size_t at, size_t len) {
    int r;
    while ((r = id ? ratev_driver_push_buf_at(s->d, op, id, at, len) : ratev_driver_push(s->d, op, data, len)) == -RATEV_EBUSY) ratev_driver_wait(s->d, 0);
    if (r) fprintf(stderr, "push of opcode %u: %d\n", op->opcode, r), exit(1);
}

static void push_conn(struct server *s, struct conn *c, enum kind kind) {
    static const uint32_t OPCODE[] = {[RECV_OP] = RATEV_RECV, [SEND_OP] = RATEV_SEND, [CLOSE_OP] = RATEV_CLOSE, [READY_OP] = RATEV_READABLE};
    struct bytes *b = &c->b;
    struct ratev_op op = {.user = USER(kind, c - s->conns), .fd = c->fd, .opcode = OPCODE[kind]};
    c->ops++;
    switch (kind) {
    case RECV_OP:
        op.len = b->in ? CAP - b->have : SMALL;
        if (!b->in) {
            push(s, &op, NULL, 0, 0, 0);
            break;
        }
        push(s, &op, NULL, s->lent ? c->in_id : 0, b->have, s->lent ? CAP - b->have : 0);
        break;
    case SEND_OP:
        push(s, &op, b->src + b->off, s->lent ? b->src == b->in ? c->in_id : c->out_id : 0, b->off, b->len - b->off);
        break;
    default:
        push(s, &op, NULL, 0, 0, 0);
    }
}

static void end(struct server *s, struct conn *c) {
    if (c->phase != CLOSING) push_conn(s, c, CLOSE_OP);
    c->phase = CLOSING;
}

static void borrow(struct server *s, struct conn *c) {
    if (!s->lent) c->b.in = malloc(CAP), c->b.out = malloc(CAP);
    else if (ratev_buf_alloc(s->d, CAP, &c->in_id, &c->b.in) || ratev_buf_alloc(s->d, CAP, &c->out_id, &c->b.out)) fprintf(stderr, "no memory for buffers\n"), exit(1);
}

static void give_back(struct server *s, struct conn *c) {
    if (!s->lent) free(c->b.in), free(c->b.out);
    else ratev_buf_free(s->d, c->in_id), ratev_buf_free(s->d, c->out_id);
    c->b.in = c->b.out = NULL;
}

// Waits for c's next bytes, all it had being answered or only part of a request.
static void receive(struct server *s, struct conn *c) {
    int idle = s->idle != BUFFERED && !c->b.have;
    if (idle && c->b.in) give_back(s, c);
    push_conn(s, c, idle && s->idle == READY ? READY_OP : RECV_OP);
}

// Answers what c received, and goes on: with the SEND, or, with nothing whole to answer, the next RECV.
static void answer(struct server *s, struct conn *c) {
    struct bytes *b = &c->b;
    c->phase = OPEN;
    if (app_answer(s->app, b)) {
        end(s, c);
        return;
    }
    // An echo is sent from the bytes that came: with a RECV beside it, that goes into the other buffer.
    if (s->pair && b->src == b->in) {
        uint64_t id = c->in_id;
        c->in_id = c->out_id, c->out_id = id;
        b->in = b->out, b->out = b->src;
    }
    while (s->direct && b->off < b->len) {
        ssize_t n = send(c->fd, b->src + b->off, b->len - b->off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n <= 0) break;
        b->off += (size_t)n;
    }
    int whole = b->off == b->len;
    if (!whole) push_conn(s, c, SEND_OP);
    if (whole) receive(s, c);
    else if (s->pair) push_conn(s, c, RECV_OP);
}

static void listen_again(struct server *s, enum kind kind) {
    push(s, &(struct ratev_op){.user = (uint64_t)kind << 32, .fd = s->listener, .opcode = kind == LISTEN_OP ? RATEV_READABLE : RATEV_ACCEPT}, NULL, 0, 0, 0);
}

static void accepted(struct server *s, int fd) {
    uint32_t i = s->free ? s->free : ++s->used;
    if (i == CONNS) fprintf(stderr, "too many connections\n"), exit(1);
    struct conn *c = &s->conns[i];
    if (s->free) s->free = c->next;
    if (s->idle == BUFFERED && !c->b.in) borrow(s, c);
    c->b.have = c->b.off = c->b.len = 0;
    c->fd = fd;
    c->phase = OPEN;
    receive(s, c);
}

static void done(struct server *s, const struct ratev_done *got) {
    enum kind kind = got->user >> 32;
    if (kind == LISTEN_OP || kind == ACCEPT_OP) {
        if (kind == LISTEN_OP) {
            for (s->got = 0; s->accepting < s->accepts; s->accepting++) listen_again(s, ACCEPT_OP);
            return;
        }
        if (got->result >= 0) s->got++, accepted(s, got->result);
        if (--s->accepting) return;
        s->accepts = s->got < s->accepts ? s->got + !s->got : 2 * s->accepts < s->batch ? 2 * s->accepts : s->batch;
        listen_again(s, LISTEN_OP);
        return;
    }
    struct conn *c = &s->conns[((uint32_t)got->user - 1) / 2];
    struct bytes *b = &c->b;
    uint64_t id;
    uint8_t *ptr;
    size_t size;
    if (kind == RECV_OP || kind == SEND_OP) {
        int small = !b->in;
        if (small) borrow(s, c);
        if (s->lent && !small) ratev_driver_take_buf(s->d, got->user, &id, &ptr, &size);
        else ratev_driver_take(s->d, got->user, kind == RECV_OP ? b->in + b->have : NULL, CAP - b->have);
    }
    c->ops--;
    if (c->phase != CLOSING && got->result <= 0 && kind != CLOSE_OP) {
        end(s, c);
    } else if (c->phase == CLOSING) {
        if (c->ops) return;
        if (s->idle != BUFFERED && b->in) give_back(s, c);
        c->next = s->free, s->free = (uint32_t)(c - s->conns);
    } else if (kind == READY_OP) {
        borrow(s, c);
        push_conn(s, c, RECV_OP);
    } else if (kind == RECV_OP) {
        b->have += (size_t)got->result;
        if (b->off < b->len) c->phase = HELD;
        else answer(s, c);
    } else {
        b->off += (size_t)got->result;
        if (b->off < b->len) push_conn(s, c, SEND_OP);
        else if (c->phase == HELD) answer(s, c);
        else if (!s->pair) receive(s, c);
    }
}

static void serve(int port, enum app app, const char *flags) {
    struct server s = {.d = ratev_driver_open(4096), .app = app, .lent = strchr(flags, 'l') != NULL, .pair = strchr(flags, 'p') != NULL, .direct = strchr(flags, 'd') != NULL, .batch = strchr(flags, 'b') ? BATCH : 1, .accepts = 1,
                       .idle = strchr(flags, 'w') ? READY : strchr(flags, 's') ? SMALL_RECV : BUFFERED, .listener = app_listen(port, 0), .conns = calloc(CONNS, sizeof *s.conns)};
    if (s.d < 0) fprintf(stderr, "open: %lld\n", (long long)s.d), exit(1);
    struct ratev_done got[MOST];
    const char *digits = strpbrk(flags, "123456789");
    int most = digits ? atoi(digits) : MOST;
    listen_again(&s, LISTEN_OP);
    for (;;) {
        ratev_driver_wait(s.d, 1);
        for (int n, left = most; left > 0 && (n = ratev_driver_reap(s.d, got, left < MOST ? (size_t)left : MOST)) > 0; left -= n) {
            for (int i = 0; i < n; i++) done(&s, &got[i]);
        }
    }
}

int main(int argc, char **argv) {
    app_main(argc, argv, serve);
}
