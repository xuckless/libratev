// What the POSIX backends (uring.c, epoll.c, kqueue.c) share beyond common.c: native errors as
// RATEV_E*, ratev_close, the clock and the ops of one plain call. The socket helpers are socket.c's.

#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// macOS declares no fdatasync: FSYNC_DATA is fsync there, which, as macOS's fsync always does,
// flushes to the drive but not out of its cache (F_FULLFSYNC would).
#ifdef __APPLE__
#define fdatasync fsync
#endif

#ifdef __linux__
// The contract's errors are Linux's own numbers, so native errors pass through as they are,
// and so do those outside the table (CONTRACT.md, "Errors").
#define SAME_AS_LINUX(name, value) _Static_assert(RATEV_##name == name, "RATEV_" #name " is Linux's " #name);
RATEV_ERRORS(SAME_AS_LINUX)
#undef SAME_AS_LINUX

int error_of(int e) {
    return -e;
}
#else
// FreeBSD has no ETIME, and nothing native gives it: a negative number matches no errno.
#ifndef ETIME
#define ETIME (-1)
#endif
// native errno -> RATEV_E*, one row per RATEV_ERRORS row.
#define NATIVE_ROW(name, value) {name, RATEV_##name},
static const struct {
    int native, ratev;
} ERRORS[] = {RATEV_ERRORS(NATIVE_ROW)};
#undef NATIVE_ROW

int error_of(int e) {
    for (size_t i = 0; i < sizeof ERRORS / sizeof *ERRORS; i++) {
        if (ERRORS[i].native == e) return -ERRORS[i].ratev;
    }
    return -RATEV_EIO;
}
#endif

// By fd modulo the table: past Linux's default nr_open two numbers share a count, which only
// refuses a resend too many.
#define CLOSE_COUNTS (1u << 20)
uint32_t *closes_of(int fd) {
    static uint32_t closes[CLOSE_COUNTS];
    return &closes[(uint32_t)fd % CLOSE_COUNTS];
}

int ratev_close(int32_t fd) {
    lock_table();
    int theirs = any_driver_fd(fd);
    // A file's last close may block (a socket's SO_LINGER, a terminal's output), and every notify
    // waits for the lock: a dup makes the one under it not the last. Out of fds it is all the same.
    int last = theirs ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    __atomic_add_fetch(closes_of(fd), 1, __ATOMIC_RELAXED);
    // Under the lock, so no driver opens or closes the number between check and close.
    int result = theirs ? -RATEV_EBADF : close(fd) < 0 ? error_of(errno) : 0;
    unlock_table();
    if (last >= 0 && close(last) < 0 && !result) result = error_of(errno);
    return result;
}

void close_rights(const struct mhead *m) {
    int fds[RIGHTS];
    for (int n = rights(m->control, m->control_len, fds); n > 0; n--) close(fds[n - 1]);
}

// CLOCK_MONOTONIC, which io_uring's and kqueue's timers count on too.
uint64_t ratev_clock_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

#define PAUSE_NS 62500
#define MOST_PAUSE_NS 1000000
#define PAUSE_SHARE_NS 31250
uint64_t pause_until(uint32_t *pause, uint32_t others) {
    *pause = !*pause ? PAUSE_NS : *pause < MOST_PAUSE_NS ? 2 * *pause : MOST_PAUSE_NS;
    uint64_t until = ratev_clock_ns() + *pause + (uint64_t)others * PAUSE_SHARE_NS;
    // Down to a whole pause, so that ops that pause as long wake the thread once together.
    return until - until % *pause;
}

int64_t write_op(int fd, const uint8_t *bytes, size_t len, uint64_t offset) {
#ifdef F_SETNOSIGPIPE
    // macOS sends SIGPIPE to the process, where no mask of this thread's holds it, but has a flag
    // against it, the file's. A socket shut down both ways refuses the flag, as it would the write.
    if (fcntl(fd, F_SETNOSIGPIPE, 1) < 0 && errno == EINVAL) {
        errno = EPIPE;
        return -1;
    }
#else
    // Blocked for the call, and one the call raised taken: the program's handling of it stays. One
    // pending before is the program's own, which can only be if it blocked it itself.
    sigset_t sigpipe, was, pending;
    sigemptyset(&sigpipe);
    sigemptyset(&pending);
    sigaddset(&sigpipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &sigpipe, &was);
    if (sigismember(&was, SIGPIPE)) sigpending(&pending);
    int theirs = sigismember(&pending, SIGPIPE);
#endif
    int64_t n = offset == UINT64_MAX ? write(fd, bytes, len) : pwrite(fd, bytes, len, (off_t)offset);
    // A pipe or socket has no position: io_uring ignores it there, and so does this.
    if (n < 0 && errno == ESPIPE) n = write(fd, bytes, len);
#ifndef F_SETNOSIGPIPE
    int err = errno, taken;
    if (n < 0 && err == EPIPE && !theirs) {
        // None, on the BSDs, if the program ignores it.
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE)) sigwait(&sigpipe, &taken);
    }
    pthread_sigmask(SIG_SETMASK, &was, NULL);
    errno = err;
#endif
    return n;
}

// RATEV_O_* -> open(2)'s: the access mode by [reads][writes], then a row per other flag.
static const int ACCESS[2][2] = {{O_RDONLY, O_WRONLY}, {O_RDONLY, O_RDWR}};
static const struct {
    uint32_t ratev;
    int native;
} OPEN_FLAGS[] = {{RATEV_O_APPEND, O_APPEND}, {RATEV_O_CREATE, O_CREAT}, {RATEV_O_TRUNCATE, O_TRUNC}, {RATEV_O_EXCL, O_CREAT | O_EXCL}};

int open_flags(uint64_t flags) {
    int native = O_CLOEXEC | ACCESS[(flags & RATEV_O_READ) != 0][(flags & (RATEV_O_WRITE | RATEV_O_APPEND)) != 0];
    for (size_t i = 0; i < sizeof OPEN_FLAGS / sizeof *OPEN_FLAGS; i++) native |= flags & OPEN_FLAGS[i].ratev ? OPEN_FLAGS[i].native : 0;
    return native;
}

_Static_assert(SHUT_NATIVE(RATEV_SHUT_READ) == SHUT_RD && SHUT_NATIVE(RATEV_SHUT_WRITE) == SHUT_WR &&
                   SHUT_NATIVE(RATEV_SHUT_READ | RATEV_SHUT_WRITE) == SHUT_RDWR,
               "SHUT_NATIVE is shutdown(2)'s how");

int32_t plain_op(uint32_t opcode, int fd, uint8_t *bytes, uint64_t flags, uint64_t offset) {
    struct stat st;
    int r = -1;
    errno = EINVAL;
    switch (opcode) {
    case RATEV_OPENAT: r = open((const char *)bytes, open_flags(flags), (mode_t)(offset & 07777)); break;
    case RATEV_FSYNC: r = flags & RATEV_FSYNC_DATA ? fdatasync(fd) : fsync(fd); break;
    case RATEV_STATX:
        r = fstat(fd, &st);
        if (r == 0) {
            memcpy(bytes, &(struct ratev_stat){(uint64_t)st.st_size}, sizeof(struct ratev_stat));
            r = sizeof(struct ratev_stat);
        }
        break;
    // A length past off_t's: -EINVAL, as io_uring's.
    case RATEV_FTRUNCATE: r = offset > INT64_MAX ? -1 : ftruncate(fd, (off_t)offset); break;
    case RATEV_SHUTDOWN: r = shutdown(fd, SHUT_NATIVE(flags)); break;
    }
    return r < 0 ? error_of(errno) : r;
}
