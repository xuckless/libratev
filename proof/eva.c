// Frama-C/Eva only (make eva, docs/DRIVER_PROOFS.md "Stage 5"): a closed program over the
// driver's files that need no kernel ring (common.c, socket.c, posix.c, version.c), for Eva to
// look for undefined behaviour in. Its backend is a model of the OS, not uring.c or epoll.c:
// room for every op or -EBUSY, and at reap any op the OS has completes with any result, an
// output's bytes, sender and control messages all unknown within their room, as a backend
// writes them. main calls every entry point in any order with any arguments: handles live,
// stale and forged, any user, op, length and lease id, and bytes Eva knows nothing of.

#include "../common.h"

#include "__fc_builtin.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

// common.c's hooks under __FRAMAC__, as the build defines them.
uint8_t *new_block(struct shared *d, size_t size) {
    (void)d;
    return malloc(size);
}
void free_block(uint8_t *bytes) {
    free(bytes);
}
void free_held(struct held *held) {
    free(held);
}
void free_lents(struct lent *lent) {
    free(lent);
}
void free_node(struct returned *r) {
    free(r);
}
void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n) {
    memcpy(dst, src, n);
}

// The backend: the fds main asks for, and no records of its own.
static int open_fd;
struct shared *backend_open(uint32_t entries, int *err) {
    (void)entries;
    struct shared *d = calloc(1, sizeof *d);
    if (!d) *err = -RATEV_ENOMEM;
    else d->fds[0] = d->fds[1] = open_fd;
    return d;
}
void backend_close(struct shared *d) {
    free(d);
}
int backend_notify(struct shared *d) {
    (void)d;
    return 0;
}
int backend_room(struct shared *d, const struct ratev_op *op) {
    (void)d, (void)op;
    return Frama_C_nondet(0, -RATEV_EBUSY);
}
void backend_queue(struct shared *d, const struct ratev_op *op, struct held *held) {
    (void)d, (void)op, (void)held;
}
// These two record their calls in common.c's ghosts, as their contracts there say: with one false, Eva
// takes nothing after the call to run, and checks none of it.
/*@ ghost
    extern uint32_t wait_min_complete, wait_min_usec;
    extern int64_t wait_max_ns;
    extern int wait_result, waits;
    extern size_t reap_cap;
    extern int reap_result, reaps;
*/
int backend_wait(struct shared *d, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    (void)min_complete, (void)min_usec, (void)max_ns;
    if (d->timed) d->idle_ns += Frama_C_unsigned_int_interval(0, UINT_MAX);
    int result = Frama_C_nondet(0, -RATEV_EINTR);
    /*@ ghost
        wait_min_complete = min_complete;
        wait_min_usec = min_usec;
        wait_max_ns = max_ns;
        wait_result = result;
        waits++;
    */
    return result;
}
int backend_reap(struct shared *d, struct ratev_done *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < d->held_cap && n < cap; i++) {
        struct held *h = &d->held[i];
        if (!h->bytes || h->phase != IN_OS || Frama_C_nondet(0, 1)) continue;
        if (h->output) Frama_C_make_unknown((char *)h->bytes, h->msg + h->len);
        if (h->output && h->msg) ((struct head *)h->bytes)->addr_len = Frama_C_interval(0, 128);
        if (h->output && h->msg == sizeof(struct mhead)) ((struct mhead *)h->bytes)->control_len = Frama_C_interval(0, CONTROL);
        if (h->opcode == RATEV_RECVMSG) close_rights((struct mhead *)h->bytes);
        int32_t result = Frama_C_interval(-4095, h->output ? (int32_t)h->len : INT_MAX);
        out[n++] = (struct ratev_done){h->user, result, 0};
        reaped(d, h->user, result, Frama_C_interval(0, 3));
    }
    /*@ ghost
        reap_cap = cap;
        reap_result = (int)n;
        reaps++;
    */
    return (int)n;
}

// A caller's buffers.
#define ROOM 512

static uint64_t any_u64(void) {
    return Frama_C_unsigned_long_long_interval(0, ULLONG_MAX);
}

int main(void) {
    static uint8_t data[ROOM], out[ROOM], msg[ROOM];
    static struct ratev_done done[64];
    Frama_C_make_unknown((char *)data, ROOM);
    // Two opens, at call sites of their own, so Eva keeps their drivers apart: one whose fds are
    // past the bitmap, which open destroys, and the one the calls below use.
    open_fd = INT_MAX;
    ratev_driver_open(Frama_C_unsigned_int_interval(0, UINT_MAX));
    open_fd = Frama_C_interval(0, 1023);
    int64_t live = ratev_driver_open(Frama_C_unsigned_int_interval(0, UINT_MAX));
    uint64_t id = 0;
    uint8_t *ptr = NULL;
    size_t size = 0;
    struct ratev_info info;
    while (Frama_C_nondet(0, 1)) {
        int64_t handle = Frama_C_nondet(0, 1) ? live : Frama_C_long_long_interval(LLONG_MIN, LLONG_MAX);
        uint64_t user = any_u64();
        struct ratev_op op = {user, any_u64(), any_u64(), any_u64(), Frama_C_interval(INT_MIN, INT_MAX),
                              Frama_C_unsigned_int_interval(0, UINT_MAX)};
        size_t len = Frama_C_size_t_interval(0, ROOM);
        // NULL and a buffer at call sites of their own: Eva would join them into one pointer.
        switch (Frama_C_interval(0, 19)) {
        case 0: ratev_driver_push(handle, &op, data, len); break;
        case 1: ratev_driver_push(handle, &op, NULL, len); break;
        case 2: ratev_driver_push_buf(handle, &op, id, any_u64()); break;
        case 3: ratev_driver_push_buf(handle, &op, any_u64(), any_u64()); break;
        case 4: ratev_driver_reap(handle, done, Frama_C_size_t_interval(0, 64)); break;
        case 5: ratev_driver_take(handle, user, out, len); break;
        case 6: ratev_driver_take(handle, user, NULL, 0); break;
        case 7: ratev_driver_take_msg(handle, user, out, len, msg, Frama_C_size_t_interval(0, ROOM)); break;
        case 8: ratev_buf_alloc(handle, any_u64(), &id, &ptr); break;
        case 9: ratev_driver_take_buf(handle, user, &id, &ptr, &size); break;
        case 10: ratev_driver_take_buf_msg(handle, user, &id, &ptr, &size, msg, Frama_C_size_t_interval(0, ROOM)); break;
        case 11: ratev_buf_free(handle, id); break;
        case 12: ratev_buf_free(handle, any_u64()); break;
        case 13: ratev_buf_return(Frama_C_nondet(0, 1) ? id : any_u64()); break;
        case 14: ratev_driver_notify(handle); break;
        case 15: ratev_driver_push_buf_at(handle, &op, Frama_C_nondet(0, 1) ? id : any_u64(), any_u64(), any_u64()); break;
        case 16: ratev_driver_poll(handle, done, Frama_C_size_t_interval(0, 64), Frama_C_unsigned_int_interval(0, UINT_MAX), Frama_C_unsigned_int_interval(0, UINT_MAX), Frama_C_long_long_interval(LLONG_MIN, LLONG_MAX)); break;
        case 17: ratev_driver_info(handle, &info, Frama_C_size_t_interval(0, sizeof info)); break;
        case 18: ratev_driver_info(handle, NULL, sizeof info); break;
        default: ratev_driver_drain(handle, Frama_C_interval(INT_MIN, INT_MAX)); break;
        }
        struct ratev_lent lent = {ptr, size};
        ratev_buf_bytes(&lent);
    }
    ratev_driver_close(live);

    // socket.c and posix.c on any bytes, the OS answering as Frama-C's libc specs allow.
    size_t addr_len = Frama_C_size_t_interval(0, ROOM);
    int32_t fd = Frama_C_interval(INT_MIN, INT_MAX), n = Frama_C_interval(INT_MIN, INT_MAX);
    ratev_listen(data, addr_len, n);
    ratev_listen_shared(data, addr_len, n);
    ratev_bind_datagram(data, addr_len);
    ratev_connect_datagram(fd, data, addr_len);
    ratev_local_addr(fd, out, addr_len);
    ratev_local_port(fd);
    ratev_socket(Frama_C_unsigned_int_interval(0, UINT_MAX));
    ratev_tcp_listen(Frama_C_unsigned_int_interval(0, UINT_MAX), Frama_C_unsigned_short_interval(0, USHRT_MAX), n);
    ratev_tcp_socket();
    ratev_set_option(fd, Frama_C_unsigned_int_interval(0, UINT_MAX), n);
    ratev_pin_thread(Frama_C_unsigned_int_interval(0, UINT_MAX), Frama_C_unsigned_int_interval(0, UINT_MAX));
    ratev_close(fd);
    ratev_clock_ns();
    ratev_driver_version();
    // As epoll.c calls it: OPENAT's path ends in a NUL (push checked), STATX has STAT_ROOM bytes.
    data[ROOM - 1] = 0;
    plain_op(Frama_C_unsigned_int_interval(0, UINT_MAX), fd, data, any_u64(), any_u64());
    return 0;
}
