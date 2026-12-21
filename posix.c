// What the POSIX backends (uring.c, epoll.c, kqueue.c) share beyond common.c: native errors as
// RATEV_E*, ratev_close, the clock and the file ops. The socket helpers are socket.c's.

#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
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
    ++*closes_of(fd);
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

int32_t file_op(uint32_t opcode, int fd, uint8_t *bytes, uint64_t flags, uint64_t offset) {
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
    }
    return r < 0 ? error_of(errno) : r;
}
