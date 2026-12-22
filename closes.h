// posix.c's closes: ratev_close, and how closes on many threads keep clear of a driver that opens or
// closes, and of a resend, without keeping each other out (NERFS.md #10). Apart, for GenMC runs it
// (proof/genmc/closes.c), which can't read the rest of posix.c.

#ifndef RATEV_CLOSES_H
#define RATEV_CLOSES_H

#include "common.h"

#include <errno.h>
#include <sched.h>
#include <unistd.h>

#ifdef __FRAMAC__
// As deque.c's: Frama-C's builtin takes pointers of one type a program, which common.c's CAS has.
#define __atomic_compare_exchange_n(p, e, d, weak, success, failure) \
    ({ int ok_ = *(p) == *(e); if (ok_) *(p) = (d); else *(e) = *(p); ok_; })
#endif

uint32_t fd_closes[CLOSE_COUNTS];

// The closes under way, each in a cache line of its own: the fd it closes, or 0. A thread starts at its
// own, and takes the next one free: a signal handler's close, or more threads than there are.
#ifndef CLOSERS
#define CLOSERS 1024
#endif
#define NAMED(fd) ((uint32_t)(fd) | UINT32_C(1) << 31)
static struct closer {
    _Alignas(64) uint32_t fd;
} closers[CLOSERS];
// Those that were ever taken lie below this.
static uint32_t closers_used;
// Whether stop_closes ran, and let_closes didn't yet; and what it found, under `table_lock`.
static uint32_t stopped;
static uint32_t under_way[CLOSERS], ways;

// Store, then look, on both sides, in one order for all (seq_cst): a close that doesn't see `stopped`
// has its fd where stop_closes sees it.
uint32_t *begin_close(int fd) {
    static uint32_t threads;
    static _Thread_local uint32_t home;
    if (!home) home = 1 + __atomic_fetch_add(&threads, 1, __ATOMIC_RELAXED) % CLOSERS;
    for (uint32_t k = home - 1;;) {
        uint32_t used = __atomic_load_n(&closers_used, __ATOMIC_SEQ_CST), nobody = 0;
        while (used <= k && !__atomic_compare_exchange_n(&closers_used, &used, k + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        if (!__atomic_compare_exchange_n(&closers[k].fd, &nobody, NAMED(fd), 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            k = (k + 1) % CLOSERS;
            if (k == home - 1) sched_yield();
            continue;
        }
        if (!__atomic_load_n(&stopped, __ATOMIC_SEQ_CST)) return &closers[k].fd;
        end_close(&closers[k].fd);
        // Until who stopped them is done.
        lock_table();
        unlock_table();
    }
}

void end_close(uint32_t *closer) {
    __atomic_store_n(closer, 0, __ATOMIC_RELEASE);
}

uint32_t stop_closes(void) {
    __atomic_store_n(&stopped, 1, __ATOMIC_SEQ_CST);
    ways = 0;
    uint32_t used = __atomic_load_n(&closers_used, __ATOMIC_SEQ_CST);
    for (uint32_t k = 0; k < used; k++) {
        uint32_t fd = __atomic_load_n(&closers[k].fd, __ATOMIC_SEQ_CST);
        if (fd) under_way[ways++] = fd;
    }
    return ways;
}

int is_closing(int fd) {
    for (uint32_t k = 0; k < ways; k++)
        if (under_way[k] == NAMED(fd)) return 1;
    return 0;
}

void await_closes(const int fds[2]) {
    uint32_t used = __atomic_load_n(&closers_used, __ATOMIC_SEQ_CST);
    for (uint32_t k = 0; k < used; k++)
        for (uint32_t fd; (fd = __atomic_load_n(&closers[k].fd, __ATOMIC_ACQUIRE)) == NAMED(fds[0]) || fd == NAMED(fds[1]);) sched_yield();
}

void let_closes(void) {
    __atomic_store_n(&stopped, 0, __ATOMIC_SEQ_CST);
}

void forget_closes(void) {
    for (uint32_t k = 0; k < closers_used; k++) closers[k].fd = 0;
}

int ratev_close(int32_t fd) {
    uint32_t *closer = begin_close(fd);
    __atomic_add_fetch(closes_of(fd), 1, __ATOMIC_RELAXED);
    // Named, so no driver opens on the number between check and close.
    int result = any_driver_fd(fd) ? -RATEV_EBADF : close(fd) < 0 ? error_of(errno) : 0;
    end_close(closer);
    return result;
}

#endif
