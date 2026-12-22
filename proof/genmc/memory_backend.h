// A backend of plain memory under the real common.c, for the harnesses that check common.c's
// own atomics (returns.c, notify.c): no OS, no ops. Notify is an eventfd's write, a seq_cst
// add on the driver's counter, which a woken owner reads; that much is a model of the OS.
// Every hook a harness must not reach fails.

#include "harness.h"
#include "common.c"

struct ratev_driver {
    struct shared shared; // first, as in every backend
    uint64_t wakes;       // the eventfd's counter
};

const int ZC_COPIES = 0;

// The driver's fd, and its end: closes.c has a table of files.
#ifndef FD_OPEN
#define FD_OPEN() 10
#define FD_CLOSE(fd) ((void)(fd))
#define FD_IS_OURS(fd) 1
#endif

struct shared *backend_open(uint32_t entries, int *err) {
    (void)entries;
    struct ratev_driver *d = malloc(sizeof *d);
    int fd = FD_OPEN();
    *d = (struct ratev_driver){.shared.fds = {fd, fd}};
    // As a real one's next call on it would find.
    if (!FD_IS_OURS(fd)) {
        *err = -RATEV_EBADF;
        backend_close(&d->shared);
        return NULL;
    }
    return &d->shared;
}

void backend_close(struct shared *d) {
    FD_CLOSE(d->fds[0]);
    free(d);
}

int backend_notify(struct shared *d) {
    __atomic_add_fetch(&((struct ratev_driver *)d)->wakes, 1, __ATOMIC_SEQ_CST);
    return 0;
}

// Ops and waits: no harness here pushes or waits.
int backend_room(struct shared *d, const struct ratev_op *op) UNREACHED
void backend_queue(struct shared *d, const struct ratev_op *op, struct held *held) UNREACHED
int backend_wait(struct shared *d, uint32_t m, uint32_t u, int64_t n) UNREACHED
int backend_reap(struct shared *d, struct ratev_done *o, size_t c) UNREACHED
