// IOCP backend of the libratev ABI (ratev.h), for Windows with mingw-w64 (clang or
// gcc). common.c keeps handles, owners, held data and push's checks; this file starts ops,
// waits and reaps, and gives the errors and socket helpers that posix.c gives elsewhere.
//
// ratev.h's promises are what a binding may build on, even prove on (ratio's Rattle proofs
// take them as axioms). The checks that keep them true at any arguments are marked "axiom:".
//
// One completion port for the process ("shared"), not one per driver: Windows binds a
// handle to one port for life, and a runtime may move sockets between workers, each with its own
// driver. Every handle an op touches is bound to the shared port, and each op's record
// names its driver. A router thread dequeues the shared port and reposts each completion
// to its driver's own port, which also takes notify's wake. A completion whose driver has
// closed frees its record and buffer there, once the OS is done with them. The router runs
// while any driver is open: the last close stops it, and the next open starts another.
//
// An fd is a HANDLE or SOCKET value as an int32_t: Windows keeps handles in 32 bits
// (sign-extended, so 64-bit and 32-bit processes can share them) and makes them multiples
// of 4, so an fd < 0 or not a multiple of 4 names nothing and gives -EBADF.
// CONTRACT.md, "IOCP", has the rest.

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <winternl.h>
// winsock's NO_DATA (a resolver error) would hide common.h's.
#undef NO_DATA

#include "common.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

NTSTATUS NTAPI NtReadFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);
NTSTATUS NTAPI NtWriteFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);

#ifndef NT_ERROR
#define NT_ERROR(status) ((ULONG)(status) >> 30 == 3)
#endif
#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#ifndef STATUS_BUFFER_OVERFLOW
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)0x80000005L)
#endif
#ifndef SIO_BASE_HANDLE
#define SIO_BASE_HANDLE _WSAIOR(IOC_WS2, 34)
#endif
// FileModeInformation, which tells a synchronous handle (ntifs.h).
#define FILE_MODE_INFORMATION_CLASS 16
#define SYNCHRONOUS_IO (0x10 | 0x20) // FILE_SYNCHRONOUS_IO_ALERT, _NONALERT

// Win32 and WSA errors -> the contract's. NTSTATUS results go through RtlNtStatusToDosError
// first. A native error with no row is -EIO.
static const struct {
    DWORD native;
    int ratev;
} ERRORS[] = {
    {ERROR_FILE_NOT_FOUND, RATEV_ENOENT},
    {ERROR_PATH_NOT_FOUND, RATEV_ENOENT},
    {ERROR_TOO_MANY_OPEN_FILES, RATEV_EMFILE},
    {ERROR_ACCESS_DENIED, RATEV_EACCES},
    {ERROR_INVALID_HANDLE, RATEV_EBADF},
    {ERROR_NOT_ENOUGH_MEMORY, RATEV_ENOMEM},
    {ERROR_OUTOFMEMORY, RATEV_ENOMEM},
    {ERROR_NOT_ENOUGH_QUOTA, RATEV_ENOMEM},
    {ERROR_WRITE_PROTECT, RATEV_EROFS},
    {ERROR_HANDLE_DISK_FULL, RATEV_ENOSPC},
    {ERROR_DISK_FULL, RATEV_ENOSPC},
    {ERROR_NOT_SUPPORTED, RATEV_EOPNOTSUPP},
    {ERROR_INVALID_FUNCTION, RATEV_EINVAL},
    {ERROR_INVALID_PARAMETER, RATEV_EINVAL},
    {ERROR_NEGATIVE_SEEK, RATEV_EINVAL},
    {ERROR_BROKEN_PIPE, RATEV_EPIPE},
    {ERROR_NO_DATA, RATEV_EPIPE},
    {ERROR_PIPE_NOT_CONNECTED, RATEV_EPIPE},
    {ERROR_DIRECTORY, RATEV_EISDIR},
    {ERROR_FILE_TOO_LARGE, RATEV_EFBIG},
    {ERROR_SEM_TIMEOUT, RATEV_ETIMEDOUT},
    {ERROR_OPERATION_ABORTED, RATEV_ECANCELED}, // also WSA_OPERATION_ABORTED
    {ERROR_NETNAME_DELETED, RATEV_ECONNRESET},  // a reset, as AFD reports it
    {ERROR_CONNECTION_REFUSED, RATEV_ECONNREFUSED},
    {ERROR_PORT_UNREACHABLE, RATEV_ECONNREFUSED},
    {ERROR_CONNECTION_ABORTED, RATEV_ECONNABORTED},
    {ERROR_NETWORK_UNREACHABLE, RATEV_ENETUNREACH},
    {ERROR_HOST_UNREACHABLE, RATEV_EHOSTUNREACH},
    {ERROR_GRACEFUL_DISCONNECT, RATEV_EPIPE},
    {WSAEINTR, RATEV_EINTR},
    {WSAEBADF, RATEV_EBADF},
    {WSAEACCES, RATEV_EACCES},
    {WSAEFAULT, RATEV_EINVAL},
    {WSAEINVAL, RATEV_EINVAL},
    {WSAEMFILE, RATEV_EMFILE},
    {WSAEWOULDBLOCK, RATEV_EAGAIN},
    {WSAEINPROGRESS, RATEV_EINPROGRESS},
    {WSAEALREADY, RATEV_EALREADY},
    {WSAENOTSOCK, RATEV_ENOTSOCK},
    {WSAEDESTADDRREQ, RATEV_EDESTADDRREQ},
    {WSAEMSGSIZE, RATEV_EMSGSIZE},
    {WSAENOPROTOOPT, RATEV_ENOPROTOOPT},
    {WSAEOPNOTSUPP, RATEV_EOPNOTSUPP},
    {WSAEAFNOSUPPORT, RATEV_EAFNOSUPPORT},
    {WSAEADDRINUSE, RATEV_EADDRINUSE},
    {WSAEADDRNOTAVAIL, RATEV_EADDRNOTAVAIL},
    {WSAENETDOWN, RATEV_ENETDOWN},
    {WSAENETUNREACH, RATEV_ENETUNREACH},
    {WSAENETRESET, RATEV_ECONNRESET},
    {WSAECONNABORTED, RATEV_ECONNABORTED},
    {WSAECONNRESET, RATEV_ECONNRESET},
    {WSAENOBUFS, RATEV_ENOBUFS},
    {WSAEISCONN, RATEV_EISCONN},
    {WSAENOTCONN, RATEV_ENOTCONN},
    {WSAESHUTDOWN, RATEV_EPIPE},
    {WSAETIMEDOUT, RATEV_ETIMEDOUT},
    {WSAECONNREFUSED, RATEV_ECONNREFUSED},
    {WSAEHOSTUNREACH, RATEV_EHOSTUNREACH},
    {WSANOTINITIALISED, RATEV_ENOSYS},
};

// A Win32 or WSA error, as -RATEV_E*.
int error_of(int native) {
    for (size_t i = 0; i < sizeof ERRORS / sizeof *ERRORS; i++) {
        if (ERRORS[i].native == (DWORD)native) return -ERRORS[i].ratev;
    }
    return -RATEV_EIO;
}

// What an op gives when its handle reports the end (ERROR_HANDLE_EOF, or a pipe whose
// writer closed, ERROR_BROKEN_PIPE): a read's 0, READABLE's and POLL's "readable", or an error.
#define END_FAILS INT32_MIN
// SEND_ZC is SEND here: every one is sent from a copy (common.h).
const int ZC_COPIES = 1;

static const int32_t AT_END[RATEV_OPCODES] = {
    [RATEV_NOP] = END_FAILS,
    [RATEV_READ] = 0,
    [RATEV_WRITE] = END_FAILS,
    [RATEV_ACCEPT] = END_FAILS,
    [RATEV_CONNECT] = END_FAILS,
    [RATEV_RECV] = 0,
    [RATEV_SEND] = END_FAILS,
    [RATEV_CLOSE] = END_FAILS,
    [RATEV_TIMEOUT] = END_FAILS,
    [RATEV_CANCEL] = END_FAILS,
    [RATEV_READABLE] = RATEV_POLL_READ,
    [RATEV_SENDTO] = END_FAILS,
    [RATEV_RECVFROM] = 0,
    [RATEV_SEND_ZC] = END_FAILS,
    [RATEV_RECV_DGRAM] = 0,
    [RATEV_SENDMSG] = END_FAILS,
    [RATEV_RECVMSG] = 0,
    [RATEV_OPENAT] = END_FAILS,
    [RATEV_FSYNC] = END_FAILS,
    [RATEV_STATX] = END_FAILS,
    [RATEV_FTRUNCATE] = END_FAILS,
    [RATEV_SHUTDOWN] = END_FAILS,
    [RATEV_POLL] = RATEV_POLL_READ,
    [RATEV_SENDV] = END_FAILS,
    [RATEV_SENDMSG_ZC] = END_FAILS,
};
_Static_assert(sizeof(struct slice) == sizeof(WSABUF) && offsetof(struct slice, bytes) == offsetof(WSABUF, buf) && offsetof(struct slice, len) == offsetof(WSABUF, len),
               "a slice is a WSABUF");
_Static_assert(SHUT_NATIVE(RATEV_SHUT_READ) == SD_RECEIVE && SHUT_NATIVE(RATEV_SHUT_WRITE) == SD_SEND &&
                   SHUT_NATIVE(RATEV_SHUT_READ | RATEV_SHUT_WRITE) == SD_BOTH,
               "SHUT_NATIVE is shutdown's how");

// The most queued ops a driver takes, as io_uring's limit.
#define MAX_ENTRIES 32768

// AFD's poll, which READABLE and POLL use on sockets, as wepoll, mio and libuv do: Windows has no
// documented way to wait on a completion port for a socket to be readable.
#define IOCTL_AFD_POLL 0x00012024
#define AFD_POLL_RECEIVE 0x0001
#define AFD_POLL_SEND 0x0004
#define AFD_POLL_DISCONNECT 0x0008
#define AFD_POLL_ABORT 0x0010
#define AFD_POLL_LOCAL_CLOSE 0x0020
#define AFD_POLL_ACCEPT 0x0080
#define AFD_POLL_CONNECT_FAIL 0x0100
// AFD's events as RATEV_POLL_*. A poll waits for each row that has an event it asks for, or ERROR or
// HUP, and its result is the rows that came, less what it didn't ask for.
static const struct {
    ULONG afd;
    uint32_t events;
} AFD_EVENTS[] = {
    {AFD_POLL_RECEIVE | AFD_POLL_ACCEPT, RATEV_POLL_READ},
    {AFD_POLL_SEND, RATEV_POLL_WRITE},
    {AFD_POLL_DISCONNECT, RATEV_POLL_READ | RATEV_POLL_PEER_HUP},
    {AFD_POLL_ABORT, RATEV_POLL_READ | RATEV_POLL_WRITE | RATEV_POLL_PEER_HUP | RATEV_POLL_ERROR | RATEV_POLL_HUP},
    {AFD_POLL_CONNECT_FAIL, RATEV_POLL_READ | RATEV_POLL_WRITE | RATEV_POLL_ERROR | RATEV_POLL_HUP},
};
#define AFD_ROWS (sizeof AFD_EVENTS / sizeof *AFD_EVENTS)
// A connect's end: connected (the socket can send), or failed.
#define AFD_CONNECTED (AFD_POLL_SEND | AFD_POLL_CONNECT_FAIL | AFD_POLL_ABORT)

struct afd_poll {
    LARGE_INTEGER timeout;
    ULONG handles;
    ULONG exclusive;
    struct {
        HANDLE handle;
        ULONG events;
        NTSTATUS status;
    } handle[1];
};

// Keys of a driver's own port (PORT_IO, PORT_NOTIFY, PORT_PENDING) and of the shared port
// (PORT_IO, ROUTER_STOP).
enum port_key {
    PORT_IO = 1,      // an op's completion
    PORT_NOTIFY = 2,  // notify's wake
    PORT_PENDING = 3, // a wake for completions the router couldn't repost (`pending`)
    ROUTER_STOP = 4,  // the last driver closed: the router exits, unless one opened since
};

struct link {
    struct link *prev, *next;
};

// One op the OS or a timer holds, from wait until its completion. Once its driver has
// closed, only the router touches a record still in the OS, and frees it.
struct io {
    OVERLAPPED ov; // first: the port hands back &ov
    struct link link;
    struct io *cancels; // on a target: the CANCELs waiting for its completion, linked
                        // through their own `cancels`
    uint32_t index;     // the driver's entry in `ports`, and its serial there: the router
    uint64_t serial;    // frees the record once they no longer match
    uint64_t user;
    uint32_t opcode;
    HANDLE handle;      // what CancelIoEx cancels: the op's fd, or the AFD device
    HANDLE polled;      // the socket's duplicate that AFD polls, or NULL (afd_poll)
    uint8_t *bytes;     // where the op's held bytes begin, or NULL
    uint8_t *block;     // the whole block they are in (a lent buffer's, for push_buf_at), or NULL:
                        // the record's own once its driver closed
    size_t len;
    int64_t deadline;   // TIMEOUT: when it fires, in QueryPerformanceCounter ns
    int afd;            // a READABLE or POLL went to AFD (a socket), not a zero-byte read
    uint32_t events;    // READABLE, POLL: POLL_EVENTS
    int32_t fd;         // the op's fd
    int cut;            // a CLOSE on this driver closed `fd`: an error is the cut, -ECANCELED
    WSABUF buf;
    DWORD flags;
    struct afd_poll poll;
    uint32_t msg_flags; // RECVFROM, RECV_DGRAM: RATEV_MSG_TRUNC, for reaped
    struct io *pending; // on its driver's `pending` stack: the next record there
    DWORD moved;        // on that stack: the completion's byte count
};

// A pushed op, until wait starts it.
struct queued {
    struct ratev_op op;
    uint8_t *bytes, *block; // as in struct io
    size_t len;
};

// A completion ready to reap. `held` bit 0: the op had data, so reaping it lets take free it;
// the bits above: its RATEV_MSG_* flags.
struct ready {
    uint64_t user;
    int32_t result;
    int held;
};

struct ratev_driver {
    struct shared shared; // first: common.c's part
    uint32_t index;
    uint64_t serial;
    HANDLE port;
    LONG notified; // a notify packet is in the port: later notifies coalesce into it
    int woken;     // a notify was dequeued and no wait that may block has used it yet

    struct queued *queue;
    uint32_t entries, queued;

    // Completions in reap order: [head, end). backend_room makes room for every op pushed
    // and not reaped (`owed`), so a completion never lacks a place.
    struct ready *ready;
    size_t ready_head, ready_end, ready_cap, owed;

    struct link ios;    // ops in the OS, in start order
    struct link timers; // TIMEOUTs not fired, in start order
    // Completions the router couldn't repost to `port`, newest first, linked through
    // `pending`: still in `ios` until wait finishes them. The router pushes (inside a
    // batch, see `routing`), the owner takes the whole stack.
    struct io *pending;
};

// Live drivers as the router finds them: written under `table_lock` by backend_open (a
// whole driver, released) and backend_close (NULL), read by the router without it. An
// io's serial against its driver's tells a reopened entry from the old one.
#define PORTS 1025
static struct ratev_driver *ports[PORTS];
static uint64_t last_serial;

// The router's batches, so close can free a driver without the router taking `table_lock`
// for each (THROUGHPUT_NERFS.md #19). Odd while a batch runs, even between; seq_cst on
// both sides, so of a close's NULL store and a batch's odd store one comes first:
//
//   | router                                   | close (under table_lock)                       |
//   |------------------------------------------|------------------------------------------------|
//   |                                          | CancelIoEx each record in d->ios               |
//   | routing++ (odd), seq_cst                 | ports[i] = NULL, seq_cst                       |
//   | d = ports[i]; d->serial; post to d->port, | e = routing; if e is odd, wait while           |
//   |   or push on d->pending                  |   routing == e                                 |
//   | routing++ (even), seq_cst                | drain d->port and d->pending, free d           |
//
// A batch that loaded d began before close's store, so close saw its odd value and waits
// for its end; a batch that begins after the store loads NULL, or a newer driver whose
// serial isn't the io's, and frees the record: so close walks d->ios, whose records the
// router frees once it can't find d, before the NULL. Close waits on one batch at most:
// the next can't see d. A ROUTER_STOP is handled between batches, under `table_lock`, so close,
// which waits under it, never waits on a router that waits for the lock.
static uint64_t routing;

// Made once, under `table_lock`, and never closed: every handle an op touched stays bound
// to the shared port for life, and the router may use them any time.
static HANDLE shared_port;
static HANDLE afd;

// The router's lifecycle, and the open drivers that keep it running, under `table_lock`.
// The last close posts ROUTER_STOP; the router, seeing it with no driver open, moves to
// STOPPED and exits. An open that finds it STOPPED starts a new one, which takes a stale
// ROUTER_STOP for nothing, since a driver is open.
static enum router { STOPPED, RUNNING } router;
static uint32_t drivers;

#ifdef RATEV_TEST_HOOKS
// Test builds only (sys/Makefile's driver_test): route fails this many reposts, as if
// PostQueuedCompletionStatus had, and the router started last has this thread id.
long ratev_test_failed_reposts;
DWORD ratev_test_router;
#define REPOST_FAILS() (__atomic_load_n(&ratev_test_failed_reposts, __ATOMIC_RELAXED) > 0 && __atomic_sub_fetch(&ratev_test_failed_reposts, 1, __ATOMIC_RELAXED) >= 0)
#define ROUTER_STARTED(id) __atomic_store_n(&ratev_test_router, (id), __ATOMIC_RELAXED)
#else
#define REPOST_FAILS() 0
#define ROUTER_STARTED(id) (void)(id)
#endif

// The handle an fd names, or NULL: no handle is negative or has its low two bits set.
static HANDLE handle_of(int32_t fd) {
    return fd < 0 || (fd & 3) ? NULL : (HANDLE)(intptr_t)fd;
}

static int fd_of(HANDLE h) {
    return (uintptr_t)h > INT32_MAX ? INT32_MAX : (int)(intptr_t)h;
}

// Winsock, and ConnectEx, which Windows hands out only through a socket.
static INIT_ONCE winsock_once = INIT_ONCE_STATIC_INIT;
static LPFN_CONNECTEX connect_ex;

static BOOL CALLBACK start_winsock(INIT_ONCE *once, void *param, void **context) {
    (void)once, (void)param, (void)context;
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return FALSE;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    GUID guid = WSAID_CONNECTEX;
    DWORD n;
    int ok = s != INVALID_SOCKET && WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof guid, &connect_ex,
                                             sizeof connect_ex, &n, NULL, NULL) == 0;
    if (s != INVALID_SOCKET) closesocket(s);
    return ok;
}

static int winsock(void) {
    return InitOnceExecuteOnce(&winsock_once, start_winsock, NULL, NULL);
}

int sockets_ready(void) {
    return winsock();
}

static int64_t now_ns(void) {
    LARGE_INTEGER frequency, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    int64_t f = frequency.QuadPart;
    return now.QuadPart / f * 1000000000 + now.QuadPart % f * 1000000000 / f;
}

static void link_tail(struct link *list, struct link *l) {
    l->prev = list->prev;
    l->next = list;
    list->prev->next = l;
    list->prev = l;
}

static void unlink_io(struct io *io) {
    io->link.prev->next = io->link.next;
    io->link.next->prev = io->link.prev;
}

static struct io *io_of(struct link *l) {
    return (struct io *)((char *)l - offsetof(struct io, link));
}

static void close_polled(struct io *io) {
    if (io->polled) CloseHandle(io->polled);
    io->polled = NULL;
}

static void free_io(struct io *io) {
    close_polled(io);
    free(io);
}

// Frees a record whose driver has closed, with the CANCELs waiting on it and its buffer:
// the held table that kept the buffer is gone.
static void free_orphan(struct io *io) {
    while (io->cancels) {
        struct io *next = io->cancels->cancels;
        free(io->cancels);
        io->cancels = next;
    }
    free(io->block);
    free_io(io);
}

// The router: hands each completion of the shared port to its driver's port, or frees
// its record if the driver has closed. Each batch inside `routing`, so backend_close,
// which waits for it, finds every packet posted to its port and every record on its
// `pending`.
// It exits through FreeLibraryAndExitThread, dropping the hold start_router took on this
// module, so a DLL unloaded after its last driver closed never runs code that is gone.
static DWORD WINAPI route(void *module) {
    for (int stop = 0; !stop;) {
        OVERLAPPED_ENTRY got[64];
        ULONG n = 0;
        if (!GetQueuedCompletionStatusEx(shared_port, got, 64, &n, INFINITE, FALSE)) continue;
        struct io *orphans = NULL;
        int stopping = 0;
        __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        for (ULONG i = 0; i < n; i++) {
            struct io *io = (struct io *)got[i].lpOverlapped;
            stopping |= got[i].lpCompletionKey == ROUTER_STOP;
            // A packet that names no entry of `ports` isn't the driver's (the caller's own I/O on
            // a bound handle, against CONTRACT.md's IOCP rules): left alone, never freed.
            if (got[i].lpCompletionKey != PORT_IO || !io || io->index >= PORTS) continue;
            struct ratev_driver *d = __atomic_load_n(&ports[io->index], __ATOMIC_SEQ_CST);
            if (d && d->serial != io->serial) d = NULL;
            if (!d) {
                io->link.next = (struct link *)orphans;
                orphans = io;
            } else if (REPOST_FAILS() || !PostQueuedCompletionStatus(d->port, got[i].dwNumberOfBytesTransferred, PORT_IO, &io->ov)) {
                // Its port is out of memory: the record stays in the driver's `ios`, and goes
                // on its `pending` for wait to finish. The wake is a try: without it, the
                // driver's next packet or timer finds the record.
                io->moved = got[i].dwNumberOfBytesTransferred;
                io->pending = __atomic_load_n(&d->pending, __ATOMIC_RELAXED);
                while (!__atomic_compare_exchange_n(&d->pending, &io->pending, io, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
                PostQueuedCompletionStatus(d->port, 0, PORT_PENDING, NULL);
            }
        }
        __atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST);
        if (stopping) {
            lock_table();
            stop = !drivers;
            if (stop) router = STOPPED;
            unlock_table();
        }
        while (orphans) {
            struct io *next = (struct io *)orphans->link.next;
            free_orphan(orphans);
            orphans = next;
        }
    }
    FreeLibraryAndExitThread(module, 0);
    return 0;
}

// Under `table_lock`: makes the shared port, once, and starts the router if it is stopped.
// The router holds this module (the DLL, or the program it is linked into) until it exits.
static int start_router(void) {
    if (!shared_port) {
        HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
        if (!port) return error_of((int)GetLastError());
        keep_driver_fd(fd_of(port));
        __atomic_store_n(&shared_port, port, __ATOMIC_RELEASE);
    }
    if (router == RUNNING) return 0;
    HMODULE module;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(uintptr_t)route, &module)) {
        return error_of((int)GetLastError());
    }
    DWORD id;
    HANDLE thread = CreateThread(NULL, 0, route, module, 0, &id);
    if (!thread) {
        FreeLibrary(module);
        return -RATEV_ENOMEM;
    }
    CloseHandle(thread);
    ROUTER_STARTED(id);
    router = RUNNING;
    return 0;
}

// The AFD device that polls go through, opened at the first and kept.
static HANDLE afd_device(void) {
    HANDLE h = __atomic_load_n(&afd, __ATOMIC_ACQUIRE);
    if (h) return h;
    lock_table();
    if (!afd) {
        static WCHAR name[] = L"\\Device\\Afd\\Ratev";
        UNICODE_STRING path = {sizeof name - sizeof *name, sizeof name, name};
        OBJECT_ATTRIBUTES attributes = {.Length = sizeof attributes, .ObjectName = &path};
        IO_STATUS_BLOCK status;
        HANDLE device = NULL;
        NTSTATUS r = NtCreateFile(&device, SYNCHRONIZE, &attributes, &status, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  FILE_OPEN, 0, NULL, 0);
        if (!NT_ERROR(r) && CreateIoCompletionPort(device, shared_port, PORT_IO, 0)) {
            keep_driver_fd(fd_of(device));
            __atomic_store_n(&afd, device, __ATOMIC_RELEASE);
        } else if (!NT_ERROR(r)) {
            CloseHandle(device);
        }
    }
    h = afd;
    unlock_table();
    return h;
}

static void free_driver(struct ratev_driver *d) {
    free(d->ready);
    free(d->queue);
    if (d->port) CloseHandle(d->port);
    free(d);
}

// fds: the driver's port, and the shared port, so push refuses ops on either.
struct shared *backend_open(uint32_t entries, int *err) {
    if (entries == 0 || entries > MAX_ENTRIES) {
        *err = -RATEV_EINVAL;
        return NULL;
    }
    uint32_t index = 0;
    while (index < PORTS && ports[index]) index++;
    *err = !winsock() ? -RATEV_ENOSYS : index == PORTS ? -RATEV_EMFILE : 0;
    if (*err) return NULL;
    struct ratev_driver *d = calloc(1, sizeof *d);
    if (!d || !(d->queue = calloc(entries, sizeof *d->queue))) {
        free(d);
        *err = -RATEV_ENOMEM;
        return NULL;
    }
    d->entries = entries;
    d->ios.prev = d->ios.next = &d->ios;
    d->timers.prev = d->timers.next = &d->timers;
    d->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    *err = !d->port ? error_of((int)GetLastError()) : start_router();
    if (*err) {
        free_driver(d);
        return NULL;
    }
    d->shared.backend = RATEV_BACKEND_IOCP;
    d->shared.fds[0] = fd_of(d->port);
    d->shared.fds[1] = fd_of(shared_port);
    d->index = index;
    d->serial = ++last_serial;
    __atomic_store_n(&ports[index], d, __ATOMIC_RELEASE);
    drivers++;
    return &d->shared;
}

// Close, under `table_lock`: once the router's batch that may have found this driver ends
// (`routing`), it can't reach it. The OS keeps going with the ops it holds, so each is
// cancelled and its record, with its buffer, left to the router, which frees it when its
// completion comes. Those already posted to the port, or on `pending`, are freed here. The
// last driver to close stops the router; if the post fails it runs on.
void backend_close(struct shared *s) {
    struct ratev_driver *d = (struct ratev_driver *)s;
    // Cancel while the router still finds this driver: it reposts a record that completes
    // now, never frees it, so the walk reads no freed link. Once the entry is NULL it may.
    for (struct link *l = d->ios.next; l != &d->ios; l = l->next) {
        struct io *io = io_of(l);
        CancelIoEx(io->handle, &io->ov);
    }
    __atomic_store_n(&ports[d->index], NULL, __ATOMIC_SEQ_CST);
    uint64_t batch = __atomic_load_n(&routing, __ATOMIC_SEQ_CST);
    while (batch % 2 && __atomic_load_n(&routing, __ATOMIC_SEQ_CST) == batch) SwitchToThread();
    if (!--drivers) PostQueuedCompletionStatus(shared_port, 0, ROUTER_STOP, NULL);
    OVERLAPPED_ENTRY got[64];
    ULONG n;
    while (GetQueuedCompletionStatusEx(d->port, got, 64, &n, 0, FALSE)) {
        for (ULONG i = 0; i < n; i++) {
            if (got[i].lpCompletionKey == PORT_IO) free_orphan((struct io *)got[i].lpOverlapped);
        }
    }
    for (struct io *io = __atomic_exchange_n(&d->pending, NULL, __ATOMIC_ACQUIRE), *next; io; io = next) {
        next = io->pending;
        free_orphan(io);
    }
    while (d->timers.next != &d->timers) {
        struct io *io = io_of(d->timers.next);
        unlink_io(io);
        free(io);
    }
    free_driver(d);
}

int backend_notify(struct shared *s) {
    struct ratev_driver *d = (struct ratev_driver *)s;
    if (InterlockedExchange(&d->notified, 1) || PostQueuedCompletionStatus(d->port, 0, PORT_NOTIFY, NULL)) return 0;
    InterlockedExchange(&d->notified, 0);
    return error_of((int)GetLastError());
}

int backend_room(struct shared *s, const struct ratev_op *op) {
    (void)op;
    struct ratev_driver *d = (struct ratev_driver *)s;
    if (d->queued == d->entries) return -RATEV_EBUSY;
    if (d->owed < d->ready_cap) return 0;
    size_t cap = d->ready_cap ? 2 * d->ready_cap : 64;
    struct ready *grown = realloc(d->ready, cap * sizeof *grown);
    if (!grown) return -RATEV_ENOMEM;
    d->ready = grown;
    d->ready_cap = cap;
    return 0;
}

void backend_queue(struct shared *s, const struct ratev_op *op, struct held *held) {
    struct ratev_driver *d = (struct ratev_driver *)s;
    d->queue[d->queued++] = (struct queued){
        .op = *op,
        .bytes = held ? held->bytes : NULL,
        .block = !held ? NULL : held->lent ? s->lent[held->lent - 1].bytes : held->bytes,
        .len = held ? held->len : 0,
    };
    d->owed++;
}

// Queues a completion for reap; backend_room made room for it.
static void complete(struct ratev_driver *d, uint64_t user, int32_t result, int held) {
    if (d->ready_end == d->ready_cap) {
        memmove(d->ready, d->ready + d->ready_head, (d->ready_end - d->ready_head) * sizeof *d->ready);
        d->ready_end -= d->ready_head;
        d->ready_head = 0;
    }
    d->ready[d->ready_end++] = (struct ready){user, result, held};
}

// An op's result for a native error: the end of a handle is a read's 0 or READABLE's
// hang-up, not an error.
static int32_t failed(uint32_t opcode, DWORD native) {
    int end = native == ERROR_HANDLE_EOF || native == ERROR_BROKEN_PIPE;
    return end && AT_END[opcode] != END_FAILS ? AT_END[opcode] : error_of((int)native);
}

// Binds a handle to the shared port. One already bound gives ERROR_INVALID_PARAMETER: to
// this port, unless the caller bound it to its own (CONTRACT.md, "IOCP").
static int32_t bind_port(HANDLE h) {
    if (CreateIoCompletionPort(h, shared_port, PORT_IO, 0) || GetLastError() == ERROR_INVALID_PARAMETER) return 0;
    return error_of((int)GetLastError());
}

#define STARTED INT32_MIN

// An NT call's outcome. The port gets a packet for every status but an error's, so all
// others are STARTED, warnings included (kernel32's ReadFile would give FALSE for a
// warning, whose packet comes all the same).
static int32_t started(uint32_t opcode, NTSTATUS status) {
    return NT_ERROR(status) ? failed(opcode, RtlNtStatusToDosError(status)) : STARTED;
}

// A Winsock call's outcome: Winsock queues no packet for a call that fails at once, but
// for a receive's WSAEMSGSIZE, a datagram truncated at once: that is NT's warning
// STATUS_BUFFER_OVERFLOW, and its packet comes as any warning's does. Any receive's: a RECV may
// be on a datagram socket too, and freeing its record would leave the packet a dead one.
static int32_t wsa_started(uint32_t opcode, int ok) {
    int e = ok ? 0 : WSAGetLastError();
    enum data kind = OPCODES[opcode].data;
    int receives = kind == OUT_LEN || kind == OUT_MSG || kind == OUT_META;
    return ok || e == WSA_IO_PENDING || (e == WSAEMSGSIZE && receives) ? STARTED : failed(opcode, (DWORD)e);
}

// Polls socket `s` through AFD for `events` (and its local close), as READABLE, POLL and a Unix
// CONNECT wait: STARTED, or the op's result, or -ENOTSOCK if `s` has no AFD base handle.
// Each poll has a duplicate of the socket to itself. Of several polls pending on one handle, AFD
// completes the first with the others' events, and the others never (driver_test, polls_together).
static int32_t afd_poll(struct io *io, SOCKET s, ULONG events) {
    SOCKET base;
    DWORD n;
    if (WSAIoctl(s, SIO_BASE_HANDLE, NULL, 0, &base, sizeof base, &n, NULL, NULL) != 0) return -RATEV_ENOTSOCK;
    HANDLE device = afd_device();
    if (!device) return -RATEV_ENOSYS;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)base, GetCurrentProcess(), &io->polled, 0, FALSE, DUPLICATE_SAME_ACCESS)) return error_of((int)GetLastError());
    io->afd = 1;
    io->handle = device;
    io->poll = (struct afd_poll){.timeout.QuadPart = INT64_MAX, .handles = 1};
    io->poll.handle[0].handle = io->polled;
    io->poll.handle[0].events = events | AFD_POLL_LOCAL_CLOSE;
    return started(io->opcode, NtDeviceIoControlFile(device, NULL, NULL, &io->ov, (IO_STATUS_BLOCK *)&io->ov.Internal,
                                                     IOCTL_AFD_POLL, &io->poll, sizeof io->poll, &io->poll, sizeof io->poll));
}

// Starts an op as overlapped I/O. Returns STARTED, after which exactly one packet for it
// reaches the shared port, or the op's result, if the OS refused it at once.
static int32_t overlap(struct io *io, int32_t fd, uint64_t offset) {
    HANDLE h = handle_of(fd);
    if (!h) return -RATEV_EBADF;
    io->handle = h;
    SOCKET s = (SOCKET)h;
    int32_t r;
    switch (io->opcode) {
    case RATEV_READABLE:
    case RATEV_POLL: {
        // A socket's readiness comes from AFD; any other handle's from a zero-byte read, which tells
        // of nothing but READ.
        ULONG afd_events = 0;
        for (size_t i = 0; i < AFD_ROWS; i++) if (POLL_ENDS(io->events, AFD_EVENTS[i].events)) afd_events |= AFD_EVENTS[i].afd;
        if ((r = afd_poll(io, s, afd_events)) != -RATEV_ENOTSOCK) return r;
        if (io->events != RATEV_POLL_READ) return -RATEV_EOPNOTSUPP;
    }
    // fall through
    case RATEV_READ:
    case RATEV_WRITE: {
        // axiom: an op on a synchronous handle would block the owner, so it is refused.
        ULONG mode;
        IO_STATUS_BLOCK status;
        NTSTATUS q = NtQueryInformationFile(h, &status, &mode, sizeof mode, (FILE_INFORMATION_CLASS)FILE_MODE_INFORMATION_CLASS);
        if (NT_ERROR(q)) return failed(io->opcode, RtlNtStatusToDosError(q));
        if (mode & SYNCHRONOUS_IO) return -RATEV_EINVAL;
        if ((r = bind_port(h))) return r;
        // -1, the current position: an overlapped file has none, so a WRITE appends
        // (FILE_WRITE_TO_END_OF_FILE) and a READ fails. Pipes and sockets ignore the
        // offset, but Windows refuses a READ at -1 on them too, so it reads at 0.
        int current = offset == UINT64_MAX && io->opcode == RATEV_READ;
        if (current && GetFileType(h) == FILE_TYPE_DISK) return -RATEV_EINVAL;
        LARGE_INTEGER at = {.QuadPart = current ? 0 : (LONGLONG)offset};
        IO_STATUS_BLOCK *iosb = (IO_STATUS_BLOCK *)&io->ov.Internal;
        void *bytes = io->bytes ? (void *)io->bytes : (void *)&io->flags;
        return started(io->opcode, io->opcode == RATEV_WRITE
                                       ? NtWriteFile(h, NULL, NULL, &io->ov, iosb, bytes, (ULONG)io->len, &at, NULL)
                                       : NtReadFile(h, NULL, NULL, &io->ov, iosb, bytes, (ULONG)io->len, &at, NULL));
    }
    // SEND_ZC is SEND: Winsock has no zero-copy send with a notification of its own.
    // RECV_DGRAM is RECV: a datagram it cuts ends with STATUS_BUFFER_OVERFLOW (outcome).
    case RATEV_RECV:
    case RATEV_RECV_DGRAM:
    case RATEV_SEND:
    case RATEV_SEND_ZC:
    case RATEV_SENDV: {
        if ((r = bind_port(h))) return r;
        io->buf = (WSABUF){(ULONG)io->len, (char *)io->bytes};
        struct pieces *p = io->opcode == RATEV_SENDV ? (struct pieces *)io->bytes : NULL;
        int sends = io->opcode != RATEV_RECV && io->opcode != RATEV_RECV_DGRAM;
        return wsa_started(io->opcode, (sends ? WSASend(s, p ? (WSABUF *)p->slices : &io->buf, p ? p->count : 1, NULL, 0, &io->ov, NULL)
                                              : WSARecv(s, &io->buf, 1, NULL, &io->flags, &io->ov, NULL)) == 0);
    }
    // SENDMSG and RECVMSG are SENDTO and RECVFROM: to_control refused any metadata at push, and
    // a SENDMSG to a connected socket's peer names none.
    case RATEV_SENDTO:
    case RATEV_RECVFROM:
    case RATEV_SENDMSG:
    case RATEV_RECVMSG:
    case RATEV_SENDMSG_ZC: {
        // The head's sockaddr and its length stay put until the packet comes.
        struct head *head = (struct head *)io->bytes;
        if ((r = bind_port(h))) return r;
        io->buf = (WSABUF){(ULONG)io->len, (char *)io->bytes + OPCODES[io->opcode].head};
        struct sockaddr *addr = head->addr_len ? (struct sockaddr *)head->addr : NULL;
        struct pieces *p = io->opcode == RATEV_SENDMSG_ZC ? (struct pieces *)(io->bytes + OPCODES[io->opcode].head) : NULL;
        int sends = io->opcode != RATEV_RECVFROM && io->opcode != RATEV_RECVMSG;
        return wsa_started(io->opcode, (sends ? WSASendTo(s, p ? (WSABUF *)p->slices : &io->buf, p ? p->count : 1, NULL, 0, addr, head->addr_len, &io->ov, NULL)
                                              : WSARecvFrom(s, &io->buf, 1, NULL, &io->flags, addr, (INT *)&head->addr_len, &io->ov, NULL)) == 0);
    }
    case RATEV_CONNECT: {
        if ((r = bind_port(h))) return r;
        // ConnectEx is TCP's: a Unix socket connects non-blocking, as mio does, and waits
        // through AFD until it can send (connected) or the connect failed. Only a Unix
        // socket's mode is touched: it ends blocking, as ratev_socket makes it. A Unix
        // address on another socket fails, as connect(2) fails it on Linux.
        if (((struct sockaddr *)io->bytes)->sa_family == AF_UNIX) {
            WSAPROTOCOL_INFOW info;
            int info_len = sizeof info;
            if (getsockopt(s, SOL_SOCKET, SO_PROTOCOL_INFOW, (char *)&info, &info_len) != 0) return error_of(WSAGetLastError());
            if (info.iAddressFamily != AF_UNIX) return -RATEV_EAFNOSUPPORT;
            u_long on = 1, off = 0;
            if (ioctlsocket(s, FIONBIO, &on) != 0) return error_of(WSAGetLastError());
            int e = connect(s, (struct sockaddr *)io->bytes, (int)io->len) == 0 ? 0 : WSAGetLastError();
            ioctlsocket(s, FIONBIO, &off);
            if (e != WSAEWOULDBLOCK) return e ? error_of(e) : 0;
            return afd_poll(io, s, AFD_CONNECTED);
        }
        // ConnectEx wants a bound socket: bind it to any address of the family, unless it is.
        struct sockaddr_storage any = {.ss_family = ((struct sockaddr *)io->bytes)->sa_family};
        int any_len = any.ss_family == AF_INET6 ? (int)sizeof(struct sockaddr_in6) : (int)sizeof(struct sockaddr_in);
        if (bind(s, (struct sockaddr *)&any, any_len) != 0 && WSAGetLastError() != WSAEINVAL) return error_of(WSAGetLastError());
        return wsa_started(io->opcode, connect_ex(s, (struct sockaddr *)io->bytes, (int)io->len, NULL, 0, NULL, &io->ov));
    }
    }
    return -RATEV_EINVAL;
}

// The result of an op whose packet came, from its status and byte count.
static int32_t outcome(struct io *io, DWORD bytes) {
    NTSTATUS status = (NTSTATUS)io->ov.Internal;
    if (NT_ERROR(status)) return io->cut ? -RATEV_ECANCELED : failed(io->opcode, RtlNtStatusToDosError(status));
    switch (io->opcode) {
    case RATEV_READABLE:
    case RATEV_POLL: {
        // A poll that only a local close ended was cut off by it, -ECANCELED like any op a CLOSE
        // cuts off (CONTRACT.md §10).
        if (!io->afd) return RATEV_POLL_READ;
        uint32_t hold = 0;
        for (size_t i = 0; i < AFD_ROWS; i++) if (io->poll.handle[0].events & AFD_EVENTS[i].afd) hold |= POLL_ENDS(io->events, AFD_EVENTS[i].events);
        return hold ? (int32_t)hold : -RATEV_ECANCELED;
    }
    case RATEV_CONNECT: {
        if (!io->afd) {
            setsockopt((SOCKET)io->handle, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0);
            return 0;
        }
        // A Unix connect's poll: connected, failed (the socket's error), or cut off.
        ULONG events = io->poll.handle[0].events;
        int err = 0, len = sizeof err;
        if (events & AFD_POLL_SEND) return 0;
        if (!(events & AFD_CONNECTED)) return -RATEV_ECANCELED;
        getsockopt((SOCKET)handle_of(io->fd), SOL_SOCKET, SO_ERROR, (char *)&err, &len);
        return err ? error_of(err) : -RATEV_ECONNREFUSED;
    }
    case RATEV_RECVFROM:
    case RATEV_RECV_DGRAM:
    case RATEV_RECVMSG:
        // A datagram longer than the buffer ends with NT's warning, its head received.
        io->msg_flags = status == STATUS_BUFFER_OVERFLOW ? RATEV_MSG_TRUNC : 0;
        return (int32_t)bytes;
    default:
        return (int32_t)bytes;
    }
}

// Delivers an op's completion, and those of the CANCELs that waited for it: 0 if it was
// cancelled, -EALREADY if it ran to its own result anyway.
static void finish(struct ratev_driver *d, struct io *io, int32_t result) {
    unlink_io(io);
    complete(d, io->user, result, (io->bytes != NULL) | (int)io->msg_flags << 1);
    while (io->cancels) {
        struct io *next = io->cancels->cancels;
        complete(d, io->cancels->user, result == -RATEV_ECANCELED ? 0 : -RATEV_EALREADY, 0);
        free(io->cancels);
        io->cancels = next;
    }
    free_io(io);
}

// CANCEL: the target is the op with data under `target` if one is in flight, else the
// first op in flight with that user.
static void cancel(struct ratev_driver *d, uint64_t user, uint64_t target) {
    struct io *found = NULL;
    struct link *lists[] = {&d->ios, &d->timers};
    for (int k = 0; k < 2 && !(found && found->bytes); k++) {
        for (struct link *l = lists[k]->next; l != lists[k]; l = l->next) {
            struct io *io = io_of(l);
            if (io->user != target) continue;
            if (!found || io->bytes) found = io;
            if (io->bytes) break;
        }
    }
    struct io *waiter = found && found->opcode != RATEV_TIMEOUT ? calloc(1, sizeof *waiter) : NULL;
    if (!found) {
        complete(d, user, -RATEV_ENOENT, 0);
    } else if (found->opcode == RATEV_TIMEOUT) {
        finish(d, found, -RATEV_ECANCELED);
        complete(d, user, 0, 0);
    } else if (!waiter) {
        complete(d, user, -RATEV_ENOMEM, 0);
    } else if (CancelIoEx(found->handle, &found->ov)) {
        waiter->user = user;
        waiter->cancels = found->cancels;
        found->cancels = waiter;
    } else {
        // Done already: its packet is on its way.
        free(waiter);
        complete(d, user, -RATEV_ENOENT, 0);
    }
}

// Closes a socket or another handle.
static int32_t close_fd(int32_t fd) {
    HANDLE h = handle_of(fd);
    if (!h) return -RATEV_EBADF;
    if (closesocket((SOCKET)h) == 0) return 0;
    if (WSAGetLastError() != WSAENOTSOCK) return error_of(WSAGetLastError());
    return CloseHandle(h) ? 0 : error_of((int)GetLastError());
}

// ACCEPT never waits: the listener is made non-blocking (each time: it is cheap), and the
// new socket blocking, as accept(2) gives it, and not inherited.
static int32_t accept_now(int32_t fd) {
    HANDLE h = handle_of(fd);
    if (!h) return -RATEV_EBADF;
    u_long on = 1, off = 0;
    if (ioctlsocket((SOCKET)h, FIONBIO, &on) != 0) return error_of(WSAGetLastError());
    SOCKET s = accept((SOCKET)h, NULL, NULL);
    if (s == INVALID_SOCKET) return error_of(WSAGetLastError());
    if ((uintptr_t)s > INT32_MAX) {
        closesocket(s);
        return -RATEV_EMFILE;
    }
    ioctlsocket(s, FIONBIO, &off);
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    return (int32_t)s;
}

// Starts one queued op: at once for those the OS doesn't hold, as a timer, or as
// overlapped I/O.
static void start(struct ratev_driver *d, const struct queued *q) {
    const struct ratev_op *op = &q->op;
    int held = q->bytes != NULL;
    switch (op->opcode) {
    case RATEV_NOP:
        complete(d, op->user, 0, held);
        return;
    case RATEV_CLOSE: {
        // A duplicate of the handle would keep its I/O going: this driver's is cancelled first. Then
        // the OS aborts what is left, each op with an error of its own (a socket's recv:
        // STATUS_CONNECTION_ABORTED): it is cut off, -ECANCELED (CONTRACT.md §10). The number is
        // checked again, as push checked it: a driver opened since may have it.
        for (struct link *l = d->ios.next; l != &d->ios; l = l->next) {
            if (io_of(l)->fd != op->fd) continue;
            CancelIoEx(io_of(l)->handle, &io_of(l)->ov);
            close_polled(io_of(l)); // or the socket would stay open until its poll is reaped
        }
        int32_t r = ratev_close(op->fd);
        for (struct link *l = d->ios.next; l != &d->ios && r == 0; l = l->next) io_of(l)->cut |= io_of(l)->fd == op->fd;
        complete(d, op->user, r, held);
        return;
    }
    case RATEV_ACCEPT:
        complete(d, op->user, accept_now(op->fd), held);
        return;
    case RATEV_CANCEL:
        cancel(d, op->user, op->addr);
        return;
    case RATEV_SHUTDOWN: {
        HANDLE h = handle_of(op->fd);
        complete(d, op->user, !h ? -RATEV_EBADF : shutdown((SOCKET)h, SHUT_NATIVE(op->len)) == 0 ? 0 : error_of(WSAGetLastError()), held);
        return;
    }
    // Files (2.5) need handles opened overlapped, which no fd here names yet (CONTRACT.md, "IOCP").
    case RATEV_OPENAT:
    case RATEV_FSYNC:
    case RATEV_STATX:
    case RATEV_FTRUNCATE:
        complete(d, op->user, -RATEV_EOPNOTSUPP, held);
        return;
    }
    struct io *io = malloc(sizeof *io);
    if (!io) {
        complete(d, op->user, -RATEV_ENOMEM, held);
        return;
    }
    *io = (struct io){.index = d->index, .serial = d->serial, .user = op->user, .opcode = op->opcode, .bytes = q->bytes, .block = q->block, .len = q->len, .fd = op->fd, .events = POLL_EVENTS(op)};
    if (op->opcode == RATEV_TIMEOUT) {
        int64_t when[2];
        memcpy(when, q->bytes, sizeof when);
        if (when[0] < 0 || when[1] < 0) {
            free(io);
            complete(d, op->user, -RATEV_EINVAL, held);
            return;
        }
        int64_t now = now_ns(), span = when[0] > (INT64_MAX - when[1]) / 1000000000 ? INT64_MAX : when[0] * 1000000000 + when[1];
        io->deadline = span > INT64_MAX - now ? INT64_MAX : now + span;
        link_tail(&d->timers, &io->link);
        return;
    }
    int32_t r = overlap(io, op->fd, op->opcode == RATEV_READ || op->opcode == RATEV_WRITE ? op->offset : 0);
    if (r == STARTED) {
        link_tail(&d->ios, &io->link);
        return;
    }
    free_io(io);
    complete(d, op->user, r, held);
}

// Fires the timers that are due, and gives the milliseconds until the next, or INFINITE.
static DWORD fire_timers(struct ratev_driver *d) {
    int64_t now = now_ns(), next = INT64_MAX;
    for (struct link *l = d->timers.next, *after; l != &d->timers; l = after) {
        after = l->next;
        struct io *io = io_of(l);
        if (io->deadline <= now) finish(d, io, -RATEV_ETIME);
        else if (io->deadline < next) next = io->deadline;
    }
    if (next == INT64_MAX) return INFINITE;
    int64_t ms = (next - now + 999999) / 1000000;
    return ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
}

// Takes up to 64 packets from the driver's port, waiting up to `timeout` ms for the first,
// then the completions the router couldn't repost. Returns how many packets, or -RATEV_E*.
static int dequeue(struct ratev_driver *d, DWORD timeout) {
    OVERLAPPED_ENTRY got[64];
    ULONG n = 0;
    if (!GetQueuedCompletionStatusEx(d->port, got, 64, &n, timeout, FALSE) && GetLastError() != WAIT_TIMEOUT) {
        return error_of((int)GetLastError());
    }
    for (ULONG i = 0; i < n; i++) {
        struct io *io = (struct io *)got[i].lpOverlapped;
        switch (got[i].lpCompletionKey) {
        case PORT_IO:
            finish(d, io, outcome(io, got[i].dwNumberOfBytesTransferred));
            break;
        case PORT_NOTIFY:
            InterlockedExchange(&d->notified, 0);
            d->woken = 1;
            break;
        }
    }
    // After the packets, so a PORT_PENDING wake finds the records it was posted for.
    for (struct io *io = __atomic_exchange_n(&d->pending, NULL, __ATOMIC_ACQUIRE), *next; io; io = next) {
        next = io->pending;
        finish(d, io, outcome(io, io->moved));
    }
    return (int)n;
}

uint64_t ratev_clock_ns(void) {
    return (uint64_t)now_ns();
}

// Waits are in milliseconds: one that would hold a ready completion for less than a
// millisecond more ends at once, as the contract allows; max_ns is waited out in full, rounded
// up to a millisecond.
int backend_wait(struct shared *s, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct ratev_driver *d = (struct ratev_driver *)s;
    uint32_t started = d->queued;
    d->queued = 0;
    for (uint32_t i = 0; i < started; i++) start(d, &d->queue[i]);
    int64_t begun = now_ns(), gather = begun + (int64_t)min_usec * 1000;
    int64_t end = max_ns >= 0 && max_ns < INT64_MAX - begun ? begun + max_ns : INT64_MAX;
    for (;;) {
        int n;
        while ((n = dequeue(d, 0)) == 64) {}
        if (n < 0) return n;
        DWORD timeout = fire_timers(d);
        size_t ready = d->ready_end - d->ready_head + (size_t)d->woken;
        int64_t now = now_ns();
        if (ready >= min_complete || now >= end) break;
        // A bound past what a DWORD of milliseconds holds (49.7 days) goes in rounds.
        int64_t left = end == INT64_MAX ? INFINITE : (end - now) / 1000000 + ((end - now) % 1000000 != 0);
        if (end != INT64_MAX && left >= INFINITE) left = INFINITE - 1;
        int64_t held = min_usec && ready ? (gather > now ? (gather - now) / 1000000 : 0) : left;
        if (held < left) left = held;
        if (left == 0) break;
        if (left < (int64_t)timeout) timeout = (DWORD)left;
        n = dequeue(d, timeout);
        if (d->shared.timed) d->shared.idle_ns += (uint64_t)(now_ns() - now);
        if (n < 0) return n;
    }
    // A notify counts toward min_complete once, and only a wait that may block uses it up.
    if (min_complete && max_ns) d->woken = 0;
    return (int)started;
}

int backend_reap(struct shared *s, struct ratev_done *out, size_t cap) {
    struct ratev_driver *d = (struct ratev_driver *)s;
    size_t n = 0;
    for (; d->ready_head < d->ready_end && n < cap && n < INT32_MAX; n++) {
        struct ready r = d->ready[d->ready_head++];
        if (r.held & 1) reaped(&d->shared, r.user, r.result, (uint32_t)r.held >> 1);
        out[n] = (struct ratev_done){.user = r.user, .result = r.result, .flags = 0};
    }
    if (d->ready_head == d->ready_end) d->ready_head = d->ready_end = 0;
    d->owed -= n;
    return (int)n;
}

// A close holds `table_lock` here, so none is ever under way beside an open.
uint32_t stop_closes(void) {
    return 0;
}
int is_closing(int fd) {
    (void)fd;
    return 0;
}
void await_closes(const int fds[2]) {
    (void)fds;
}
void let_closes(void) {}

int ratev_close(int32_t fd) {
    if (!winsock()) return -RATEV_ENOSYS;
    lock_table();
    // Under the lock, so no driver opens or closes the handle between check and close.
    int result = any_driver_fd(fd) ? -RATEV_EBADF : close_fd(fd);
    unlock_table();
    return result;
}
