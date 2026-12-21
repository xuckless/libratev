// Target 4: notify from another thread (common.c: ratev_driver_notify, owned, open, close).
// One thread writes a message and notifies the owner's driver, twice; the owner, meanwhile,
// looks for the wake, closes its driver and opens another, which lands on the same slot.
//
// Checked under RC11: an owner that sees the wake sees the message written before it (no
// race); a notify never touches a closed driver (GenMC: no use after free); one on the
// closed handle gives -EBADF and never wakes the driver that took its slot; and a notify that
// gave 0 woke the first driver. The wake itself is a seq_cst add, standing for the eventfd
// write and read, which are syscalls.

#include "memory_backend.h"

static int64_t first;
static int message;
static int notified[2];

static void *notifier(void *arg) {
    (void)arg;
    message = 42;
    for (int k = 0; k < 2; k++) notified[k] = ratev_driver_notify(first);
    return NULL;
}

int main(void) {
    first = ratev_driver_open(4);
    assert(first >= 0);
    struct ratev_driver *d = (struct ratev_driver *)owned(first);
    pthread_t thread;
    pthread_create(&thread, NULL, notifier, NULL);
    uint64_t woken = __atomic_load_n(&d->wakes, __ATOMIC_SEQ_CST);
    if (woken) assert(message == 42);
    assert(ratev_driver_close(first) == 0);
    int64_t second = ratev_driver_open(4);
    assert(second >= 0 && (uint32_t)second == (uint32_t)first && second != first);
    struct ratev_driver *e = (struct ratev_driver *)owned(second);
    pthread_join(thread, NULL);
    for (int k = 0; k < 2; k++) assert(notified[k] == 0 || notified[k] == -RATEV_EBADF);
    // A wake the owner saw came from a notify that gave 0; the new driver got none.
    assert(!woken || notified[0] == 0 || notified[1] == 0);
    assert(__atomic_load_n(&e->wakes, __ATOMIC_SEQ_CST) == 0);
    assert(ratev_driver_close(second) == 0);
    return 0;
}
