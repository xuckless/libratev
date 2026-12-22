// libratev ABI: completion-based I/O, one driver per worker thread.
//
// libratev is a standalone C library that async runtimes in any language, with any
// async discipline, can build on. One ABI over four backends: io_uring (uring.c), epoll
// (epoll.c), kqueue (kqueue.c) and IOCP (iocp.c). A runtime sees only this file, so
// backends never leak into it. docs/CONTRACT.md is the full specification: what every
// backend must do and what every binding may rely on.
//
// Every function is safe at any arguments, on any thread, at any time, and
// touches only the bytes its arguments point to, during the call. Bindings may
// take these as axioms (ratio's proofs do), so this is a contract, not a guideline:
// - A driver is an integer handle, not a pointer. A stale or made-up handle
//   gives -EBADF.
// - Only the thread that opened a driver may push, wait, reap, take or close
//   it; any other gets -EBADF, also one that starts after the owner exits.
//   notify works from any thread, even racing a close. An owner that exits
//   without closing its driver leaks it until the process exits.
// - A forked child has none of its parent's drivers: any call on their handles
//   gives -EBADF there.
// - The driver owns all memory the kernel reads or writes. push copies input
//   bytes in; take copies output bytes out, only after the op's completion
//   was reaped, and only the bytes the op received. Ops still in flight at
//   close leak their buffers, since closing a ring doesn't wait for the
//   kernel to let go of them.
//
// Errors are negative RATEV_E* values (below), the same on every OS: each
// backend maps its native errors to them. -EBADF in these comments means
// -RATEV_EBADF, and so on.

#ifndef RATEV_H
#define RATEV_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The ABI's version: the major changes with any incompatible change, the minor
// with additions (CONTRACT.md, "Version").
#define RATEV_DRIVER_VERSION_MAJOR 3
#define RATEV_DRIVER_VERSION_MINOR 2

// Every error the driver gives, negated, and every op result's error. The
// values are Linux's (asm-generic), so the io_uring backend passes the
// kernel's through unchanged; other backends translate theirs, and give
// RATEV_EIO for a native error with no row here. A row is name, value.
#define RATEV_ERRORS(X)            \
    X(EPERM, 1)                    \
    X(ENOENT, 2)                   \
    X(EINTR, 4)                    \
    X(EIO, 5)                      \
    X(EBADF, 9)                    \
    X(EAGAIN, 11)                  \
    X(ENOMEM, 12)                  \
    X(EACCES, 13)                  \
    X(EBUSY, 16)                   \
    X(EEXIST, 17)                  \
    X(ENOTDIR, 20)                 \
    X(EISDIR, 21)                  \
    X(EINVAL, 22)                  \
    X(ENFILE, 23)                  \
    X(EMFILE, 24)                  \
    X(EFBIG, 27)                   \
    X(ENOSPC, 28)                  \
    X(ESPIPE, 29)                  \
    X(EROFS, 30)                   \
    X(EPIPE, 32)                   \
    X(ENAMETOOLONG, 36)            \
    X(ENOSYS, 38)                  \
    X(ELOOP, 40)                   \
    X(ETIME, 62)                   \
    X(ENOTSOCK, 88)                \
    X(EDESTADDRREQ, 89)            \
    X(EMSGSIZE, 90)                \
    X(ENOPROTOOPT, 92)             \
    X(EOPNOTSUPP, 95)              \
    X(EAFNOSUPPORT, 97)            \
    X(EADDRINUSE, 98)              \
    X(EADDRNOTAVAIL, 99)           \
    X(ENETDOWN, 100)               \
    X(ENETUNREACH, 101)            \
    X(ECONNABORTED, 103)           \
    X(ECONNRESET, 104)             \
    X(ENOBUFS, 105)                \
    X(EISCONN, 106)                \
    X(ENOTCONN, 107)               \
    X(ETIMEDOUT, 110)              \
    X(ECONNREFUSED, 111)           \
    X(EHOSTUNREACH, 113)           \
    X(EALREADY, 114)               \
    X(EINPROGRESS, 115)            \
    X(ECANCELED, 125)

#define RATEV_ERROR_VALUE(name, value) RATEV_##name = value,
enum ratev_error { RATEV_ERRORS(RATEV_ERROR_VALUE) };
#undef RATEV_ERROR_VALUE

// The library's version, major << 16 | minor. A binding refuses a library
// whose major differs from the header's it was built against.
uint32_t ratev_driver_version(void);

// What to do, and which ratev_op fields and data each opcode reads. `data`
// is push's byte slice; "an address" is a struct ratev_addr (below), never an OS
// sockaddr. Add an opcode as a row here and in each backend's table.
enum ratev_opcode {
    RATEV_NOP = 0,       // -
    RATEV_READ = 1,      // fd, len (bytes to read), offset (-1 = current position); output
    RATEV_WRITE = 2,     // fd, data, offset (-1 = current position)
    RATEV_ACCEPT = 3,    // fd (listener); result is the new fd, or -EAGAIN at once if none waits
    RATEV_CONNECT = 4,   // fd, data (exactly an address)
    RATEV_RECV = 5,      // fd, len (bytes to receive); output
    RATEV_SEND = 6,      // fd, data
    RATEV_CLOSE = 7,     // fd
    RATEV_TIMEOUT = 8,   // data (16 bytes: seconds, nanoseconds; i64 each); result is -ETIME when it fires
    RATEV_CANCEL = 9,    // addr (user value of the op to cancel; while an op with data holds it, that op)
    RATEV_READABLE = 10, // fd; completes when the fd has data or a connection waiting
    RATEV_SENDTO = 11,   // fd, data (the datagram's bytes, then an address: the destination)
    RATEV_RECVFROM = 12, // fd, len (bytes to receive); output, and the sender, for take_msg
    RATEV_SEND_ZC = 13,  // fd, data: SEND, from the driver's buffer without the OS's copy where it can
                         // (io_uring); take frees the data only after the OS's notification. Pays
                         // off for sends of 64 KB and up (CONTRACT.md §8). Where the OS can't pin
                         // the pages it is a plain SEND, and take_msg says RATEV_MSG_COPIED
    RATEV_RECV_DGRAM = 14, // fd, len: RECV of one datagram on a datagram socket; take_msg says if
                           // it was cut (RATEV_MSG_TRUNC), with no sender. Not for stream sockets
    RATEV_SENDMSG = 15,  // fd, data (the bytes, then a struct ratev_dgram: destination, GSO segment, TOS,
                         // source address); one datagram, or with a segment many (2.3)
    RATEV_RECVMSG = 16,  // fd, len; output, and a struct ratev_dgram for take_msg: sender, GRO segment,
                         // TOS, local address, truncation (2.3)
    // Files (2.5). [iocp]: -EOPNOTSUPP, all four.
    RATEV_OPENAT = 17,    // data (a path, relative to the working directory, ending in its only NUL, at
                          // most RATEV_FILE_PATH_MAX bytes with it), len (RATEV_O_*), offset (the
                          // permission bits a CREATE gives); result is the new fd, close-on-exec, blocking
    RATEV_FSYNC = 18,     // fd, len (RATEV_FSYNC_DATA: the data alone, as fdatasync)
    RATEV_STATX = 19,     // fd; output, one struct ratev_stat (op->len is ignored); result is its size
    RATEV_FTRUNCATE = 20, // fd, offset (the new length)
    RATEV_SHUTDOWN = 21,  // fd, len (RATEV_SHUT_*): ends one half of a connected stream socket, or both,
                          // leaving the fd open (2.7)
    RATEV_POLL = 22,      // fd, len (RATEV_POLL_*, or'ed): completes once, when any of these holds, now or
                          // later; result is those that hold. For code that makes its own calls (2.8)
    RATEV_SENDV = 23,     // fd, data (1 to RATEV_MAX_PIECES struct ratev_piece): SEND of bytes that lie in several
                          // lent buffers, one after the other, by one call of the OS: a head and its
                          // body (3.1). A datagram socket sends them as one datagram
    RATEV_SENDMSG_ZC = 24, // fd, data (pieces as SENDV's, then a struct ratev_dgram as SENDMSG's): SENDMSG from
                          // lent buffers, without the OS's copy where it can, as SEND_ZC (3.2). Pays off
                          // from about 8 KB, so for a GSO batch (`segment`). take_msg says RATEV_MSG_COPIED
    RATEV_OPCODES = 25,
};

// The most bytes one op may carry in or out. SENDTO and RECVFROM carry 256 fewer: the
// driver keeps the peer's address beside their bytes.
#define RATEV_MAX_DATA (64u << 20)
#define RATEV_MAX_DATAGRAM (RATEV_MAX_DATA - 256u)
// SENDMSG and RECVMSG carry 512 fewer: the driver keeps the address and the control messages.
#define RATEV_MAX_DATAGRAM_MSG (RATEV_MAX_DATA - 512u)

// SENDV's data: bytes at .. at + len of lent buffer `id`. A buffer that SENDVs send is theirs to read, any
// number of them at once, and one may name it more than once: until the last is taken, nobody may
// write it, and push_buf and ratev_buf_free of it give -EBUSY. The caller may read it all along. take
// gives them back, each buffer lent under its own id again, and has no bytes; take_buf refuses a SENDV.
#define RATEV_MAX_PIECES 16u
struct ratev_piece {
    uint64_t id;
    uint64_t at;
    uint64_t len;
};

// OPENAT's path, its NUL included: Linux's PATH_MAX.
#define RATEV_FILE_PATH_MAX 4096u
// OPENAT's flags; push refuses others, a set with none of READ, WRITE, APPEND, and CREATE,
// TRUNCATE or EXCL without WRITE or APPEND.
#define RATEV_O_READ 1u
#define RATEV_O_WRITE 2u
#define RATEV_O_APPEND 4u   // every write at the end; writes too
#define RATEV_O_CREATE 8u   // makes the file if it is missing
#define RATEV_O_TRUNCATE 16u
#define RATEV_O_EXCL 32u    // makes the file, -EEXIST if it exists
// FSYNC's flag.
#define RATEV_FSYNC_DATA 1u
// SHUTDOWN's halves, or both or'ed; push refuses any other op->len. WRITE: the peer reads the bytes
// already sent, then its end, and later sends fail with -EPIPE. READ: nothing more is received.
#define RATEV_SHUT_READ 1u
#define RATEV_SHUT_WRITE 2u
// POLL's events; the values are Linux's poll(2)'s. op->len is at least one of the first three, and push
// refuses any other. The result has at least one that holds, or ERROR or HUP, which end every POLL (so may
// PEER_HUP, on io_uring on some kernels): make the call you were waiting for whatever the result, and
// it gives the error or the end. A ready fd is a hint, as for
// poll(2): the call may still find nothing (another op took it), so make it non-blocking.
#define RATEV_POLL_READ 0x1u        // bytes, a datagram or a connection waits, or the stream has ended
#define RATEV_POLL_WRITE 0x4u       // a write has room, or a connect has ended
#define RATEV_POLL_PEER_HUP 0x2000u // the peer ended its sending; bytes it sent may still wait
#define RATEV_POLL_ERROR 0x8u       // result only: the fd failed
#define RATEV_POLL_HUP 0x10u        // result only: hung up
// What STATX gives of a file, the same on every OS: what a newer minor adds goes after.
struct ratev_stat {
    uint64_t size; // in bytes
};

// A socket address, the same on every OS: the driver converts it to and from the OS's
// sockaddr, so no sockaddr layout reaches a binding. Addresses cross the ABI as bytes
// with their length (push's data, the helpers' `addr, addr_len`), which must be exactly
// sizeof(struct ratev_addr) where one is read.
enum ratev_family {
    RATEV_AF_NONE = 0,  // none: an unnamed sender (a Unix socket that never bound)
    RATEV_AF_INET = 1,  // IPv4: bytes[0..4], port
    RATEV_AF_INET6 = 2, // IPv6: bytes[0..16], port, scope
    RATEV_AF_UNIX = 3,  // a Unix socket's path: bytes[0..len], no NUL; len 0 is unnamed
};
#define RATEV_PATH_MAX 108
struct ratev_addr {
    uint16_t family; // RATEV_AF_*
    uint16_t port;   // INET, INET6: host byte order
    uint32_t scope;  // INET6: the scope id (an interface index); else 0
    uint32_t len;    // UNIX: the path's length; else 0
    uint8_t bytes[RATEV_PATH_MAX];
};

// What take_msg gives of a RECVFROM, RECV_DGRAM or SEND_ZC besides its bytes (a RECVMSG: a
// struct ratev_dgram, below).
#define RATEV_MSG_TRUNC 1u  // the datagram was longer than the op's len: the rest is lost
#define RATEV_MSG_COPIED 2u // a SEND_ZC the OS sent from a copy: it couldn't pin the pages
                            // ([uring] -ENOMEM past RLIMIT_MEMLOCK), or has no zero copy
struct ratev_msg {
    struct ratev_addr from; // the sender; family RATEV_AF_NONE if unnamed, the op failed, or not a RECVFROM
    uint32_t flags;         // RATEV_MSG_*
    uint32_t reserved;      // 0
};

// A datagram's metadata (2.3), what SENDMSG reads after its bytes and take_msg gives of a RECVMSG
// (CONTRACT.md §8, "Datagram metadata"). Its first 128 bytes are a struct ratev_msg.
struct ratev_dgram {
    struct ratev_addr peer;  // SENDMSG: the destination, family NONE for a connected socket's peer;
                             // RECVMSG: the sender
    uint32_t flags;          // RECVMSG: RATEV_MSG_TRUNC; SENDMSG: ignored
    uint32_t segment;        // SENDMSG: GSO, the bytes are datagrams of `segment` bytes, the last may be
                             // shorter; 0 or at least the bytes: one datagram. RECVMSG: GRO, the bytes are
                             // datagrams of `segment` bytes coalesced (RATEV_OPT_GRO); 0: one datagram
    struct ratev_addr local; // SENDMSG: the source address (INET or INET6; port ignored), family NONE: the
                             // OS picks. RECVMSG: the address the datagram was sent to (RATEV_OPT_PKTINFO)
    uint32_t tos;            // the IPv4 TOS or IPv6 traffic class byte; ECN is its low 2 bits. SENDMSG:
                             // 0 sends the socket's own; RECVMSG: needs RATEV_OPT_RECV_TOS
    uint32_t ifindex;        // SENDMSG: the interface to send from, 0: any; RECVMSG: the one it came
                             // in on (RATEV_OPT_PKTINFO)
};

// Socket types for the helpers.
enum ratev_socktype {
    RATEV_SOCK_STREAM = 1,
    RATEV_SOCK_DGRAM = 2,
};
// Ops with data are keyed by `user`: its low 32 bits are below this. The driver
// keeps two kinds of user for itself, and push refuses them for any op: UINT64_MAX,
// and those whose low 32 bits are 2^31 plus a number up to RATEV_MAX_HELD. Ops with
// data may not have user 0 either: that is the user of ops nobody waits for, and
// such an op's data would hold slot 0 against the op keyed there.
#define RATEV_MAX_HELD (1u << 20)

// One request. `user` comes back unchanged in its completion. `addr` is read
// only by CANCEL.
struct ratev_op {
    uint64_t user;
    uint64_t addr;
    uint64_t len;
    uint64_t offset;
    int32_t fd;
    uint32_t opcode;
};

// One completion: `result` is the syscall's return value, or -RATEV_E*.
struct ratev_done {
    uint64_t user;
    int32_t result;
    uint32_t flags;
};

// Opens a driver for this thread with room for `entries` queued submissions.
// Returns its handle (>= 0) or -RATEV_E*; -EMFILE also when its fds would land at or
// above 2^20, the kernel's default fd ceiling.
int64_t ratev_driver_open(uint32_t entries);

// Closes the ring, which cancels everything in flight. Returns 0 or -EBADF.
int ratev_driver_close(int64_t driver);

// Queues one op, copying `data` (input ops) or allocating `op->len` bytes
// (output ops). Returns 0, -EBUSY when the queue is full (call wait, then
// retry), -EEXIST if an op with data already holds this user's slot, or
// -EINVAL for an unknown opcode, bad sizes, a user the driver keeps, or data on user 0, or
// -EAFNOSUPPORT for an address whose family is no RATEV_AF_* (-EINVAL for a bad path). -EBADF if
// op->fd is one of the driver's own (its ring or its notify eventfd), for any opcode,
// or for CLOSE, one of any live driver's.
int ratev_driver_push(int64_t driver, const struct ratev_op *op, const uint8_t *data, size_t data_len);

// Submits queued ops and blocks until at least `min_complete` completions
// are ready, or a notify arrives; a notify counts as one, so above 1 it ends the
// wait only with min_complete - 1 others. min_complete = 0 never blocks.
// Returns the number of ops submitted, or -RATEV_E* (-EINTR is harmless).
int ratev_driver_wait(int64_t driver, uint32_t min_complete);

// wait, gathering completions (2.2): blocks until `min_complete` are ready, or until at least one
// is ready and `min_usec` has passed since the wait began, or until `max_ns` nanoseconds have
// passed (< 0: no bound; IOCP rounds it up to a millisecond). A notify counts as a completion, as
// in wait. So a completion, or a notify, is held at most `min_usec` past its arrival, and with
// none the wait ends by `max_ns`; it may end sooner (CONTRACT.md §9). min_usec = 0 waits for all
// min_complete, as wait does: wait(d, n) is wait_min(d, n, 0, -1). The time bound passing is no
// error. Returns as wait does.
int ratev_driver_wait_min(int64_t driver, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);

// A monotonic clock, in nanoseconds since some fixed point in the past (2.2): the one TIMEOUT and
// wait_min count on. For a runtime's own timers. Any thread.
uint64_t ratev_clock_ns(void);

// take, also giving a RECVFROM's sender and flags: for a RECVFROM, RECV_DGRAM or SEND_ZC, if `msg_len`
// is at least sizeof(struct ratev_msg), writes one struct ratev_msg to `msg` (all zero if the op
// failed; only a RECVFROM's names a sender); for a RECVMSG, if it is at least sizeof(struct
// ratev_dgram), one struct ratev_dgram. For any other op `msg` is left alone. take(d, u, out, n) is
// take_msg(d, u, out, n, NULL, 0).
int ratev_driver_take_msg(int64_t driver, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len);

// Copies up to `cap` completions into `out` and returns how many, or -EBADF.
int ratev_driver_reap(int64_t driver, struct ratev_done *out, size_t cap);

// wait_min, then reap, in one call (2.8): how many completions it wrote to `out`, at most `cap`. The
// rest stay ready, so the next call finds them and doesn't block for them. Only with none written does it
// give the wait's error (-EINTR is harmless). 0 means the time passed or a notify came: a call that
// may block uses a pending notify up whatever it returns, so look at what notify was for after each.
// max_ns 0, or min_complete 0, asks if anything is ready, and leaves a notify to the next that may block.
int ratev_driver_poll(int64_t driver, struct ratev_done *out, size_t cap, uint32_t min_complete, uint32_t min_usec,
                      int64_t max_ns);

// Frees the data of op `user`, whose completion was reaped, copying the bytes
// that arrived into `out` first: for an output op (READ, RECV, RECVFROM), the first
// min(out_len, max(result, 0)) of its buffer; for any other, none. Never a byte
// the op's own OS call didn't write. Returns the bytes copied (0 for input ops
// or a NULL `out`), -ENOENT if `user` holds no data, or -EBUSY before its
// completion was reaped.
int ratev_driver_take(int64_t driver, uint64_t user, uint8_t *out, size_t out_len);

// Wakes the owning thread out of ratev_driver_wait. Returns 0 or -EBADF.
int ratev_driver_notify(int64_t driver);

// Which backend a driver runs on, and how idle its owner is (2.8).
enum ratev_backend {
    RATEV_BACKEND_URING = 1,
    RATEV_BACKEND_EPOLL = 2,
    RATEV_BACKEND_KQUEUE = 3,
    RATEV_BACKEND_IOCP = 4,
};
struct ratev_info {
    uint32_t backend; // RATEV_BACKEND_*
    int32_t fallback; // Linux: why the driver runs on epoll and not io_uring, -RATEV_E* (-EPERM: a seccomp
                      // filter or a sysctl refused it; -ENOSYS: the kernel is too old), or 0: it didn't fall back
    uint64_t idle_ns; // how long waits have blocked since the driver's first ratev_driver_info, which
                      // starts the count. Two calls' difference over the time between is the idle share
};
// Fills `info`, of `size` bytes, and returns how many it filled. A later minor adds fields at the end: a
// binding passes its own struct's size, and trusts the fields that lie in what was filled.
// -EBADF, or -EINVAL for a size below 2.8's 16 bytes or a NULL `info`. The owner only.
int ratev_driver_info(int64_t driver, struct ratev_info *info, size_t size);

// Cancels every op with data still in flight, then waits, reaps and takes until no data is
// held, so a following close leaks nothing (2.1). Reaps and drops every completion that comes
// meanwhile, of any op: call it to shut down, after the last push. `timeout_ms` < 0 waits as long
// as it takes. 0 when nothing is held; -ETIME when the time passed first (what is left stays
// held, and close leaks it as before); -EBADF; push's -ENOMEM.
int ratev_driver_drain(int64_t driver, int32_t timeout_ms);

// ---- Lent buffers (2.1) -----------------------------------------------------------------
// Zero copy, for a caller that keeps one rule: it touches a lent buffer only while it is
// LENT, never between pushing it and taking it back. The driver still owns every byte the OS
// can touch: it lends its own pooled buffers out, takes them back for an op, and never frees
// one the OS may still use. CONTRACT.md §6, "Lent buffers", has the states and which pointer
// is valid when. An id is never 0 and names one buffer of one driver: an id freed, made up,
// or another driver's gives -ENOENT, never another buffer. Closing the driver leaves its LENT
// buffers allocated (their pointers stay valid, on any thread, and are never freed: free them
// first); a HELD one goes as held data does.

// Lends a buffer of `len` bytes (at most RATEV_MAX_DATA): its id into *id, and its bytes,
// the caller's to read and write, into *ptr. 0, or -EBADF, -EINVAL (len; id or ptr NULL), -ENOMEM.
int ratev_buf_alloc(int64_t driver, size_t len, uint64_t *id, uint8_t **ptr);

// Returns a lent buffer to the driver, with the held data of its op if that was reaped and not
// taken. 0, or -EBADF, -ENOENT (no lent buffer has this id), -EBUSY (an op still has it).
int ratev_buf_free(int64_t driver, uint64_t id);

// ratev_buf_free from any thread, even racing close (2.4): the id names its driver. On the
// owner's thread it frees at once, with ratev_buf_free's results. Elsewhere it queues the id and
// returns 0; the owner frees it at its next call into the driver, with ratev_buf_free's checks,
// and drops a stale, doubly freed or busy id (CONTRACT.md §6, "Giving back from any thread").
// -ENOENT (id 0), -EBADF (no driver has the id's slot), -ENOMEM: the buffer stays lent.
int ratev_buf_return(uint64_t id);

// push, with the op's bytes in lent buffer `id` instead of copied in: an input op sends its
// first `len` bytes; an output op receives up to `len` into it (op->len is ignored). For ops
// whose data is plain bytes: READ, WRITE, RECV, SEND. The buffer is the op's until take or
// take_buf gives it back. push's errors, and -EINVAL for another opcode; then -ENOENT (no lent
// buffer has this id), -EBUSY (an op has it), -EINVAL (len above the buffer's size).
int ratev_driver_push_buf(int64_t driver, const struct ratev_op *op, uint64_t id, size_t len);

// push_buf from byte `at` of the buffer (2.7): the op sends, or receives into, bytes at .. at + len,
// and touches no other. So a partial SEND goes on where it stopped, and a RECV appends after bytes
// not parsed yet, with no memmove. take_buf gives the whole buffer back, its own start and size, and
// counts the bytes that arrived, which lie from `at`; take copies them out from there. push_buf's
// errors, -EINVAL also for at + len past the buffer's size (no sum wraps). push_buf(d, op, id, len)
// is push_buf_at(d, op, id, 0, len).
int ratev_driver_push_buf_at(int64_t driver, const struct ratev_op *op, uint64_t id, size_t at, size_t len);

// take without the copy: gives op `user`'s buffer back as a lent one, its id in *id, its bytes
// in *ptr and its size in *size, and returns the bytes that arrived, as take counts them. An op
// pushed with push_buf gives its own buffer and id back; another READ, WRITE, RECV or SEND
// lends out the driver's buffer under a new id (its size is the op's len). take's errors, then
// -EINVAL (id, ptr or size NULL; an op whose data is not plain bytes), -ENOMEM.
int ratev_driver_take_buf(int64_t driver, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size);

// take_buf, also giving the flags as take_msg does: a RECV_DGRAM's RATEV_MSG_TRUNC, a SEND_ZC's
// RATEV_MSG_COPIED. take_buf(d, u, i, p, s) is take_buf_msg(d, u, i, p, s, NULL, 0).
int ratev_driver_take_buf_msg(int64_t driver, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size, void *msg,
                              size_t msg_len);

// A lent buffer as a binding keeps it: the `ptr` and `size` that alloc or take_buf gave. A
// binding may put more after them in its own record.
struct ratev_lent {
    uint8_t *ptr;
    uint64_t size;
};
struct ratev_bytes {
    uint8_t *ptr;
    size_t len;
};
// `lent`'s bytes, {ptr, size}, or {a static non-null pointer, 0} for a NULL ptr. It reads only
// `lent` and touches no table, so it works on any thread. For bindings that can only make a
// slice of foreign memory through a call (such as ratio's Rattle: CONTRACT.md §6, "Leases"); C needs none.
struct ratev_bytes ratev_buf_bytes(const struct ratev_lent *lent);


// Blocking socket setup; no backend runs these asynchronously yet. Each socket is
// close-on-exec and blocking; IPv6 ones are IPV6_V6ONLY. `addr` is a struct ratev_addr of
// `addr_len` bytes. Return an fd, 0, or -RATEV_E*: -EAFNOSUPPORT for a family not
// RATEV_AF_*, or one the OS lacks (Unix datagrams on Windows); -EINVAL for a bad length.
// A stream socket listening on `addr` (TCP: SO_REUSEADDR but on Windows; Unix: the path,
// which must not exist).
int ratev_listen(const void *addr, size_t addr_len, int32_t backlog);
// ratev_listen with SO_REUSEPORT (2.6): several sockets listen on one TCP address, and the
// kernel spreads connections over them (Linux; FreeBSD's SO_REUSEPORT_LB). -EOPNOTSUPP where
// the OS doesn't balance (macOS, Windows) and for a Unix address.
int ratev_listen_shared(const void *addr, size_t addr_len, int32_t backlog);
// An unbound stream socket of `family`, for CONNECT.
int ratev_socket(uint32_t family);
// A datagram socket bound to `addr` (UDP, or Unix); a Unix address of length 0 binds nothing.
int ratev_bind_datagram(const void *addr, size_t addr_len);
// Sets a datagram socket's peer, at once: it then sends there with SEND, and receives only
// from there. 0 or -RATEV_E*.
int ratev_connect_datagram(int32_t fd, const void *addr, size_t addr_len);
// Writes the address `fd` is bound to as a struct ratev_addr. 0 or -RATEV_E*.
int ratev_local_addr(int32_t fd, void *addr, size_t addr_len);
// IPv4 TCP shorthands: `ip` and `port` in host byte order.
int ratev_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog);
int ratev_tcp_socket(void);
// Socket options for ratev_set_option (2.3), the same on every OS: each names the IPv4 or the
// IPv6 option by the socket's family. -EOPNOTSUPP where the OS has none (CONTRACT.md §9).
enum ratev_option {
    RATEV_OPT_GRO = 1,      // UDP_GRO: RECVMSG may coalesce datagrams (Linux)
    RATEV_OPT_RECV_TOS = 2, // IP_RECVTOS, IPV6_RECVTCLASS: RECVMSG gives each datagram's TOS (ECN)
    RATEV_OPT_PKTINFO = 3,  // IP_PKTINFO, IPV6_RECVPKTINFO: RECVMSG gives its local address
    RATEV_OPT_TOS = 4,      // IP_TOS, IPV6_TCLASS: the TOS of every datagram sent
    RATEV_OPT_RCVBUF = 5,   // SO_RCVBUF, in bytes
    RATEV_OPT_SNDBUF = 6,   // SO_SNDBUF, in bytes
    RATEV_OPT_INCOMING_CPU = 7, // SO_INCOMING_CPU (2.6, Linux): the CPU whose connections a shared listener prefers
};
// Sets option `option` of socket `fd` to `value`. 0 or -RATEV_E*: -EINVAL for an unknown option.
int ratev_set_option(int32_t fd, uint32_t option, int32_t value);
// The port a socket is bound to, or -RATEV_E*.
int ratev_local_port(int32_t fd);
// Pins the calling thread to the CPUs it may run on numbered `first` to `first + count - 1`
// in the order of its affinity mask (count 0: `first` to the last), and gives the CPU number
// of the first (2.6, Linux). -EINVAL if `first` is past the mask; -EOPNOTSUPP elsewhere.
int ratev_pin_thread(uint32_t first, uint32_t count);
// close(2), except it refuses with -EBADF an fd that a live driver owns. Returns 0 or -RATEV_E*.
int ratev_close(int32_t fd);

#ifdef __cplusplus
}
#endif

#endif
