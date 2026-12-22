// Closes side by side (posix.c: ratev_close, begin_close, stop_closes, await_closes; common.c: open and
// close of a driver). One thread closes fd 0 twice, the second time by mistake; meanwhile the owner opens
// a driver, which may get the number, and closes it.
//
// Checked under RC11: no close, not the mistaken one either, ever hits the fd of a driver that open gave,
// from then until its own close; and open gives one, though a close hit it halfway. (One that open made and gave up, as a close under way named its number,
// may be hit: a number closed twice may close any file, CONTRACT.md §12.) The file table is the kernel's:
// seq_cst, the lowest free number first.

enum { FREE_FD, CALLERS, DRIVERS_FD };
static int files[3];
static int given = -1; // the driver's fd once open gave it, the owner's alone
static int take_fd(void);
static void drop_fd(int fd);
#define FD_OPEN() take_fd()
#define FD_CLOSE(fd) drop_fd(fd)
#define FD_IS_OURS(fd) (__atomic_load_n(&files[fd], __ATOMIC_SEQ_CST) == DRIVERS_FD)
static int model_close(int fd);
#include <unistd.h>
#define close(fd) model_close(fd)
#include "memory_backend.h"

static int take_fd(void) {
    for (int fd = 0; fd < 3; fd++) {
        int none = FREE_FD;
        if (__atomic_compare_exchange_n(&files[fd], &none, DRIVERS_FD, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return fd;
    }
    assert(!"the harness has too few fds");
    return -1;
}

static void drop_fd(int fd) {
    int was = __atomic_exchange_n(&files[fd], FREE_FD, __ATOMIC_SEQ_CST);
    assert((fd != given || was == DRIVERS_FD) && "a close hit a driver's fd");
}

static int model_close(int fd) {
    return __atomic_exchange_n(&files[fd], FREE_FD, __ATOMIC_SEQ_CST) == FREE_FD ? -1 : 0;
}

static void *closer(void *arg) {
    (void)arg;
    for (int k = 0; k < 2; k++) ratev_close(0);
    return NULL;
}

int main(void) {
    files[0] = CALLERS;
    pthread_t thread;
    pthread_create(&thread, NULL, closer, NULL);
    int64_t d = ratev_driver_open(4);
    assert(d >= 0);
    given = owned(d)->fds[0];
    assert(ratev_driver_close(d) == 0);
    pthread_join(thread, NULL);
    return 0;
}
