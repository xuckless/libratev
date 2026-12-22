// libFuzzer harness for the driver contract (CONTRACT.md): each input is a sequence of
// calls, with any opcodes, fds, sizes, users and handles, including stale ones, while
// another thread notifies whatever handle is current, with datagram ops and addresses
// good and bad. Backend-neutral C, on POSIX or
// Windows through test_os.h. Run under
// ASan and UBSan, with leak checks off (close leaks the data of ops still in flight, by
// design):
//
//   make -C sys fuzz FUZZ_TIME=600
//
// Not a test target: it runs until stopped. Besides the sanitizers it checks a model:
// a completion names only an op in flight, never the driver's own; take frees only a
// reaped op with data and never refuses one whose every op has completed; and every op
// in flight completes once the input ends and the rest are cancelled; a wait_min or a
// ratev_driver_poll with a max_ns ends by it; a POLL gives only events that ratev.h names; a socket
// nobody sends to gets nothing and wakes no READABLE or POLL, whatever ops its number's last socket
// had (renew); push refuses the
// driver's own fds, and CLOSE pushed on it and ratev_close refuse a second driver's too,
// whose notify still wakes it at the end.

#define _GNU_SOURCE
#include "ratev.h"

#include "test_os.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#include <time.h>

#define EXPECT(cond)                                                                              \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            fprintf(stderr, "driver_fuzz: %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            abort();                                                                              \
        }                                                                                         \
    } while (0)

// Users the fuzzer picks from, and which ops push takes with each: UNWATCHED (0), which takes
// no data, small slots, the same slots in another generation (slot 0's beside UNWATCHED),
// users out of the slots' range, and the driver's own.
enum takes { ANY, DATALESS, NOTHING };
static const struct {
    uint64_t user;
    enum takes takes;
} USERS[] = {
    {0, DATALESS}, {1ull << 32, ANY}, {1, ANY}, {2, ANY}, {3, ANY}, {(1ull << 32) | 1, ANY}, {(1ull << 32) | 2, ANY},
    {RATEV_MAX_HELD - 1, ANY}, {0x7fffffffull << 32, ANY}, {RATEV_MAX_HELD, DATALESS},
    {(1ull << 31) | (RATEV_MAX_HELD + 1), DATALESS}, {UINT64_MAX, NOTHING}, {(1ull << 31) | 1, NOTHING},
    {(7ull << 32) | (1ull << 31) | RATEV_MAX_HELD, NOTHING},
};
#define NUSERS (sizeof USERS / sizeof *USERS)
// The user of the fuzzer's own cancels at the end of an input.
#define CANCEL_USER (5ull << 32 | 77)
// The users of the READABLEs on the mute socket, and of the SEND_ZC on its predecessor (renew).
#define MUTE_USER (5ull << 32 | 78)
#define ZC_USER (5ull << 32 | 79)

static const uint64_t LENS[] = {0, 1, 7, 16, 4096, 65536, RATEV_MAX_DATA, RATEV_MAX_DATA + 1, UINT64_MAX};

// Input bytes for any input op, and room for the largest.
static uint8_t big[RATEV_MAX_DATA + 16];

// Addresses CONNECT and SENDTO carry, and what push gives for each: good ones, then bad.
static struct {
    struct ratev_addr addr;
    int push;
} ADDRS[] = {
    {{.family = RATEV_AF_INET, .port = 9, .bytes = {127, 0, 0, 1}}, 0},
    {{.family = RATEV_AF_INET6, .port = 9, .bytes = {[15] = 1}}, 0},
    {{.family = RATEV_AF_UNIX, .len = 5, .bytes = "/nope"}, 0},
    {{.family = RATEV_AF_INET}, 0}, // the UDP socket's own, filled in at the start
    {{.family = RATEV_AF_UNIX, .len = 200}, -RATEV_EINVAL},
    {{.family = 99}, -RATEV_EAFNOSUPPORT},
    {{.family = RATEV_AF_NONE}, -RATEV_EAFNOSUPPORT},
};
#define NADDRS (sizeof ADDRS / sizeof *ADDRS)
#define UDP_SELF 3

#define NFDS 13

// OPENAT's paths, good and bad, and whether push takes each: a scratch file (t_path, filled in
// at the start), a missing one, a directory; then none ending in its only NUL, and one too long.
static char too_long[RATEV_FILE_PATH_MAX + 1];
static struct {
    char path[128];
    size_t len; // with the NUL; 0: strlen + 1
    int push;
} PATHS[] = {
    {"", 0, 0},
    {"", 0, 0},
    {".", 0, 0},
    {"", 1, 0},
    {"file", 4, -RATEV_EINVAL},
    {"fi\0le", 6, -RATEV_EINVAL},
};
#define NPATHS (sizeof PATHS / sizeof *PATHS)

// Whether push takes OPENAT `flags` (ratev.h): known ones that read or write, making or cutting
// the file only with a write.
static int open_flags_ok(uint64_t flags) {
    uint64_t writes = RATEV_O_WRITE | RATEV_O_APPEND, makes = RATEV_O_CREATE | RATEV_O_TRUNCATE | RATEV_O_EXCL;
    return !(flags & ~(RATEV_O_READ | writes | makes)) && (flags & (RATEV_O_READ | writes)) && (!(flags & makes) || (flags & writes));
}
// Opens a driver and puts the fds it opened for itself, those open after the open that
// weren't before, into fds[at] and fds[at + 1]. A backend with one fd fills both slots
// with it; one with more than two fails here.
static int64_t open_driver(uint32_t entries, int *fds, int at) {
    static char before[T_FD_END / T_FD_STEP];
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) before[fd / T_FD_STEP] = t_open(fd);
    int64_t d = ratev_driver_open(entries);
    EXPECT(d >= 0);
    int n = 0;
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) {
        if (before[fd / T_FD_STEP] || !t_open(fd)) continue;
#ifndef _WIN32
        // A closed driver's OPENAT that a kernel worker still ran may give its fd only now: a file or
        // a directory, which no driver opens for itself.
        struct stat st;
        if (fstat(fd, &st) == 0 && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) continue;
#endif
        EXPECT(n < 2);
        fds[at + n++] = fd;
    }
#ifdef _WIN32
    // A closed driver's poll gives its handle back only when the router frees it, maybe while this one
    // opened, on whose number it then is: open before, it seems. So again.
    if (n == 0) {
        EXPECT(ratev_driver_close(d) == 0);
        return open_driver(entries, fds, at);
    }
#endif
    EXPECT(n > 0);
    if (n == 1) fds[at + 1] = fds[at];
    return d;
}

// The handle the notifier thread hammers.
static int64_t current = -1;

static void *notifier(void *unused) {
    (void)unused;
    for (unsigned i = 0;; i++) {
        int r = ratev_driver_notify(__atomic_load_n(&current, __ATOMIC_RELAXED));
        EXPECT(r == 0 || r == -RATEV_EBADF);
        if (i % 8 == 0) nanosleep(&(struct timespec){0, 50000}, NULL);
    }
    return NULL;
}

// Per fuzzer user: ops in flight, and the state of its op with data.
enum held { NONE, IN_FLIGHT, REAPED };
static struct {
    int in_flight;
    enum held data;
    size_t len;
    int plain; // its data is plain bytes: take_buf may lend it
    int zc;    // its op with data is a SEND_ZC: once reaped, take may still refuse it until
               // the OS's notification
    int polls; // how many of its ops in flight are POLLs, for sure
} model[NUSERS];
// What POLL may ask for, good masks then bad; its result has nothing else but ERROR and HUP.
#define POLL_ASKS (RATEV_POLL_READ | RATEV_POLL_WRITE | RATEV_POLL_PEER_HUP)
static const uint64_t MASKS[] = {
    RATEV_POLL_READ, RATEV_POLL_WRITE, RATEV_POLL_PEER_HUP, RATEV_POLL_READ | RATEV_POLL_WRITE, RATEV_POLL_READ | RATEV_POLL_PEER_HUP, POLL_ASKS,
    0, RATEV_POLL_READ | RATEV_POLL_ERROR, RATEV_POLL_HUP, 1ull << 32 | RATEV_POLL_READ,
};
#define NMASKS (sizeof MASKS / sizeof *MASKS)
#define GOOD_MASKS 6

// Lent buffers the fuzzer holds: id 0 is none. `held_by` is the user whose op has it, or -1.
// `dead` is an id freed since, and `foreign` the other driver's: both must give -ENOENT.
#define NBUFS 4
static struct {
    uint64_t id;
    uint8_t *ptr;
    size_t size;
    int held_by;
    uint32_t senders; // the users whose SENDVs have it, a bit each
    size_t at;    // its op's first byte: no op writes outside at .. at + what arrived
    uint8_t fill; // every byte of it, when it was pushed
} bufs[NBUFS];
static uint64_t dead, foreign;

// Fills buffer k, the fuzzer's again, with one byte.
static void fill(int k, uint8_t byte) {
    memset(bufs[k].ptr, byte, bufs[k].size);
    bufs[k].fill = byte;
    bufs[k].held_by = -1;
}

// A take freed user u's data: a lent buffer it held is the fuzzer's again.
static void untake(int u) {
    for (int k = 0; k < NBUFS; k++) {
        int had = bufs[k].held_by == u || bufs[k].senders == 1u << u;
        bufs[k].senders &= ~(1u << u);
        if (bufs[k].id && had) fill(k, 'U');
    }
}

// Close leaves LENT buffers allocated (CONTRACT.md §11): the fuzzer frees its own first, and
// those of reaped ops (a drain made them LENT again); one an op still has goes as held data.
static void free_lent(int64_t d) {
    for (int k = 0; k < NBUFS; k++) {
        int r = bufs[k].id ? ratev_buf_free(d, bufs[k].id) : 0;
        EXPECT(r == 0 || (r == -RATEV_EBUSY && (bufs[k].held_by >= 0 || bufs[k].senders)));
    }
}

// Bytes that closes with data in flight leaked; past a limit, close drains first.
static size_t leaked;

static int user_index(uint64_t user) {
    for (size_t i = 0; i < NUSERS; i++) if (USERS[i].user == user) return (int)i;
    return -1;
}

struct input {
    const uint8_t *at;
    size_t left;
};

static uint64_t next(struct input *in, size_t bytes) {
    uint64_t v = 0;
    for (size_t i = 0; i < bytes && in->left; i++, in->left--) v = v << 8 | *in->at++;
    return v;
}

static int cancels_in_flight, mutes_in_flight, zc_in_flight;
// A UDP socket connected to itself, that nobody sends to: its READABLEs end only by a cancel. And
// a dup of the last socket on its number, which has bytes to read.
static int mute = -1, old_mute = -1;

// Checks `got` completions reaped, of room for `cap`, against the model, and frees the data of each
// reaped op with data when `take_all`.
static int account(int64_t d, const struct ratev_done *done, int got, size_t cap, int take_all) {
    EXPECT(got >= 0 && (size_t)got <= cap);
    for (int i = 0; i < got; i++) {
        EXPECT(done[i].user != UINT64_MAX);
        if (done[i].user == CANCEL_USER) {
            EXPECT(cancels_in_flight > 0);
            cancels_in_flight--;
            continue;
        }
        if (done[i].user == MUTE_USER) {
            EXPECT(mutes_in_flight > 0 && done[i].result == -RATEV_ECANCELED);
            mutes_in_flight--;
            continue;
        }
        if (done[i].user == ZC_USER) {
            EXPECT(zc_in_flight > 0);
            zc_in_flight--;
            continue;
        }
        int u = user_index(done[i].user);
        EXPECT(u >= 0 && model[u].in_flight > 0);
        if (model[u].polls == model[u].in_flight) {
            EXPECT(done[i].result && (done[i].result < 0 || !(done[i].result & ~(int32_t)(POLL_ASKS | RATEV_POLL_ERROR | RATEV_POLL_HUP))));
        }
        model[u].in_flight--;
        // Which of a user's ops it was, the driver doesn't say: a POLL, unless there are others.
        if (model[u].polls) model[u].polls--;
        // Only the last op of a user surely is its op with data.
        if (model[u].in_flight == 0 && model[u].data == IN_FLIGHT) model[u].data = REAPED;
        if (take_all && model[u].data == REAPED) {
            int r = ratev_driver_take(d, done[i].user, NULL, 0);
            EXPECT(r >= 0 || (r == -RATEV_EBUSY && model[u].zc));
            if (r < 0) continue;
            model[u].data = NONE;
            untake(u);
        }
    }
    return got;
}

static int reap(int64_t d, size_t cap, int take_all) {
    struct ratev_done done[16];
    return account(d, done, ratev_driver_reap(d, done, cap), cap, take_all);
}

// Pushes a cancel of `user`, if there is room for it.
static void push_cancel(int64_t d, uint64_t user) {
    struct ratev_op cancel = {.user = CANCEL_USER, .opcode = RATEV_CANCEL, .addr = user};
    if (ratev_driver_push(d, &cancel, NULL, 0) == 0) cancels_in_flight++;
}

// Unblocks what the fds can, cancels the rest, and waits until every op has completed.
static void drain(int64_t d, const int *fds) {
    for (int i = 1; i < 4; i++) t_write(fds[i], "x", 1);
    t_write(fds[12], "x", 1);
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int round = 0;; round++) {
        int left = cancels_in_flight + mutes_in_flight + zc_in_flight;
        for (int k = 0; k < mutes_in_flight && round % 4 == 0; k++) push_cancel(d, MUTE_USER);
        for (size_t u = 0; u < NUSERS; u++) {
            left += model[u].in_flight;
            for (int k = 0; k < model[u].in_flight && round % 4 == 0; k++) push_cancel(d, USERS[u].user);
        }
        // A cancel by user finds a held op's other ops only once take has freed it, and
        // the model can't tell which op of a user completed first: so try every one.
        for (size_t u = 0; u < NUSERS; u++) {
            int r = model[u].data == NONE ? 0 : ratev_driver_take(d, USERS[u].user, NULL, 0);
            EXPECT(r >= 0 || (r == -RATEV_EBUSY && (model[u].data == IN_FLIGHT || model[u].zc)));
            if (r >= 0) model[u].data = NONE;
            if (r >= 0) untake((int)u);
        }
        if (!left) return;
        ratev_driver_wait(d, 0);
        reap(d, 16, 1);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec > 5) {
            for (size_t u = 0; u < NUSERS; u++) {
                if (model[u].in_flight) fprintf(stderr, "user %#llx: %d in flight\n", (unsigned long long)USERS[u].user, model[u].in_flight);
            }
            EXPECT(!"every op completes");
        }
        nanosleep(&(struct timespec){0, 100000}, NULL);
    }
}

// Gives the mute socket's number to a new one, once every op has completed: `how` says whether a
// SEND_ZC on the old one is still to be reaped (bit 0), and whether ratev_close or a CLOSE closes it
// (bit 1). A dup keeps the old one, now readable, and a READABLE, or a POLL for what never comes there
// (bits 2 and 3), waits on the new one.
static void renew(int64_t d, const int *fds, unsigned how) {
    drain(d, fds);
    struct ratev_op zc = {.user = ZC_USER, .opcode = RATEV_SEND_ZC, .fd = mute};
    // Not while the last one's bytes are held: the OS may still send from them.
    if (how & 1 && ratev_driver_take(d, ZC_USER, NULL, 0) != -RATEV_EBUSY) {
        EXPECT(ratev_driver_push(d, &zc, big, 64) == 0);
        zc_in_flight++;
        ratev_driver_wait(d, 0);
    }
    if (old_mute >= 0) t_close(old_mute);
    old_mute = t_dup(mute);
    struct ratev_op close = {.user = CANCEL_USER, .opcode = RATEV_CLOSE, .fd = mute};
    if (how & 2) {
        while (ratev_driver_push(d, &close, NULL, 0) == -RATEV_EBUSY) ratev_driver_wait(d, 0);
        cancels_in_flight++;
        ratev_driver_wait(d, 0);
    } else {
        EXPECT(ratev_close(mute) == 0);
    }
    int fresh = t_udp_self();
    // Unless another thread's fd took the number meanwhile.
    mute = t_open(mute) ? fresh : t_renumber(fresh, mute);
    static const uint32_t never[] = {0, RATEV_POLL_READ, RATEV_POLL_PEER_HUP, RATEV_POLL_READ | RATEV_POLL_PEER_HUP};
    struct ratev_op readable = {.user = MUTE_USER, .opcode = how >> 2 & 3 ? RATEV_POLL : RATEV_READABLE, .len = never[how >> 2 & 3], .fd = mute};
    while (ratev_driver_push(d, &readable, NULL, 0) == -RATEV_EBUSY) ratev_driver_wait(d, 0);
    mutes_in_flight++;
    ratev_driver_wait(d, 0);
    t_write(old_mute, "x", 1);
    ratev_driver_wait(d, 0);
    reap(d, 16, 1);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static pthread_t thread;
    if (!thread) {
        t_init();
        t_path(PATHS[0].path, sizeof PATHS[0].path, "fuzz-file");
        t_path(PATHS[1].path, sizeof PATHS[1].path, "fuzz-missing");
        memset(too_long, 'a', sizeof too_long);
        pthread_create(&thread, NULL, notifier, NULL);
        // A backend may make fds for the whole process at its first open (IOCP's shared
        // port, and its router thread's), which aren't a driver's own: make them before any
        // open counts its own.
        EXPECT(ratev_driver_close(ratev_driver_open(1)) == 0);
    }
    struct input in = {data, size};
    memset(model, 0, sizeof model);
#ifndef _WIN32
    // What OPENAT opens is closed at the end: every fd open then that isn't now.
    static char open_before[T_FD_END / T_FD_STEP];
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) open_before[fd / T_FD_STEP] = t_open(fd);
#endif
    cancels_in_flight = mutes_in_flight = zc_in_flight = 0;

    // fds: pipe read, pipe write, socket pair ends, /dev/null, all non-blocking; then bad
    // numbers; then the driver's own, which push must refuse for any op; then the other
    // driver's, which push must refuse for CLOSE; then a UDP socket connected to itself.
    int fds[NFDS] = {-1, -1, -1, -1, -1, -1, 9999, 0x7fffffff, -1, -1, -1, -1, -1};
    EXPECT(t_pipe(fds) == 0);
    EXPECT(t_socketpair(fds + 2) == 0);
    fds[4] = t_null();
    for (int i = 0; i < 5; i++) EXPECT(t_nonblock(fds[i]) == 0);
    fds[12] = t_udp_self();
    EXPECT(fds[12] >= 0);
    mute = t_udp_self();
    EXPECT(mute >= 0);
    // Half the inputs can't pin a SEND_ZC's pages.
    int limited = next(&in, 1) % 2 && t_memlock_zero(1);
    EXPECT(ratev_local_addr(fds[12], &ADDRS[UDP_SELF].addr, sizeof ADDRS[UDP_SELF].addr) == 0);
    int64_t d = open_driver((uint32_t)next(&in, 1) % 64 + 1, fds, 8);
    __atomic_store_n(&current, d, __ATOMIC_RELAXED);
    int64_t stale = d;
    int64_t other = open_driver(4, fds, 10);
    memset(bufs, 0, sizeof bufs);
    uint8_t *foreign_ptr;
    EXPECT(ratev_buf_alloc(other, 16, &foreign, &foreign_ptr) == 0);

    while (in.left) {
        switch (next(&in, 1) % 15) {
        case 0:
        case 1: { // push
            uint32_t opcode = (uint32_t)next(&in, 1) % (RATEV_OPCODES + 1);
            int u = (int)(next(&in, 1) % NUSERS);
            struct ratev_op op = {
                .user = USERS[u].user,
                .addr = USERS[next(&in, 1) % NUSERS].user,
                .len = LENS[next(&in, 1) % (sizeof LENS / sizeof *LENS)],
                .offset = next(&in, 1) % 2 ? UINT64_MAX : next(&in, 1),
                .fd = fds[next(&in, 1) % NFDS],
                .opcode = opcode,
            };
            // SHUTDOWN's halves: 1 to 3 are good.
            if (opcode == RATEV_SHUTDOWN) op.len = next(&in, 1) % 5;
            int bad_halves = opcode == RATEV_SHUTDOWN && (op.len == 0 || op.len == 4);
            size_t mask = (size_t)next(&in, 1) % NMASKS;
            if (opcode == RATEV_POLL) op.len = MASKS[mask];
            int bad_mask = opcode == RATEV_POLL && mask >= GOOD_MASKS;
            size_t data_len = (size_t)LENS[next(&in, 1) % (sizeof LENS / sizeof *LENS)];
            if (opcode == RATEV_TIMEOUT && next(&in, 1) % 4) data_len = 16;
            if (data_len > sizeof big) data_len = sizeof big;
            // A timeout of up to a millisecond, unless the input leaves garbage.
            int64_t when[2] = {0, (int64_t)(next(&in, 2) * 16)};
            // Or one past every clock.
            if (next(&in, 1) % 16 == 0) when[1] = INT64_MAX;
            memcpy(big, when, sizeof when);
            // An address: CONNECT's whole data, the end of SENDTO's, unless the input says not.
            int with_addr = (opcode == RATEV_CONNECT || opcode == RATEV_SENDTO || opcode == RATEV_SENDMSG) && next(&in, 1) % 4;
            size_t a = (size_t)next(&in, 1) % NADDRS;
            // SENDMSG's metadata: the address as its destination, a GSO segment and an ECN mark
            // now and then, which an OS without them refuses (-EOPNOTSUPP).
            struct ratev_dgram meta = {.peer = ADDRS[a].addr, .segment = next(&in, 1) % 4 ? 0 : (uint32_t)next(&in, 1) % 32,
                                       .tos = next(&in, 1) % 4 ? 0 : (uint32_t)next(&in, 1) % 4};
            if (with_addr) {
                size_t payload = opcode == RATEV_CONNECT ? 0 : (size_t)next(&in, 1) % 65;
                data_len = payload + (opcode == RATEV_SENDMSG ? sizeof meta : sizeof(struct ratev_addr));
                if (opcode == RATEV_SENDMSG) memcpy(big + payload, &meta, sizeof meta);
                else memcpy(big + payload, &ADDRS[a].addr, sizeof ADDRS[a].addr);
            }
            // CLOSE closes only a copy of the pipe's read end, or tries a bad fd or a driver's.
            int spare = -1;
            if (opcode == RATEV_CLOSE) op.fd = next(&in, 1) % 4 ? (spare = t_dup(fds[0])) : fds[6 + next(&in, 1) % 6];
            const uint8_t *bytes = next(&in, 1) % 8 ? big : NULL;
            // OPENAT: a path from PATHS, or the too long one, with any flags and mode.
            size_t p = (size_t)next(&in, 1) % (NPATHS + 1);
            if (opcode == RATEV_OPENAT) {
                const char *path = p < NPATHS ? PATHS[p].path : too_long;
                data_len = p == NPATHS ? sizeof too_long : PATHS[p].len ? PATHS[p].len : strlen(path) + 1;
                memcpy(big, path, data_len);
                op.len = next(&in, 1) % 128;
            }
            // SENDV's pieces come in a case of their own: here none names a buffer.
            if (opcode == RATEV_SENDV || opcode == RATEV_SENDMSG_ZC) data_len = 0;
            int r = ratev_driver_push(d, &op, bytes, data_len);
            if (r != 0 && spare >= 0) t_close(spare);
            int input = opcode == RATEV_WRITE || opcode == RATEV_CONNECT || opcode == RATEV_SEND || opcode == RATEV_TIMEOUT ||
                        opcode == RATEV_SENDTO || opcode == RATEV_SEND_ZC || opcode == RATEV_SENDMSG || opcode == RATEV_OPENAT || opcode == RATEV_SENDV || opcode == RATEV_SENDMSG_ZC;
            int output = opcode == RATEV_READ || opcode == RATEV_RECV || opcode == RATEV_RECVFROM || opcode == RATEV_RECV_DGRAM || opcode == RATEV_RECVMSG ||
                         opcode == RATEV_STATX;
            // OPENAT's path and flags, checked after its bytes are known to be there.
            int bad_path = opcode == RATEV_OPENAT && bytes && data_len && ((p < NPATHS ? PATHS[p].push : -RATEV_EINVAL) || !open_flags_ok(op.len));
            int meta_op = opcode == RATEV_SENDMSG || opcode == RATEV_RECVMSG;
            int msg = opcode == RATEV_SENDTO || opcode == RATEV_RECVFROM;
            uint64_t most = meta_op ? RATEV_MAX_DATAGRAM_MSG : msg ? RATEV_MAX_DATAGRAM : RATEV_MAX_DATA;
            size_t addr = sizeof(struct ratev_addr), tail = opcode == RATEV_SENDTO ? addr : opcode == RATEV_SENDMSG || opcode == RATEV_SENDMSG_ZC ? sizeof meta : 0;
            size_t payload = data_len >= tail ? data_len - tail : data_len;
            // In push's order: what it refuses before reading the address, the address, then the rest.
            int early = opcode >= RATEV_OPCODES || USERS[u].takes == NOTHING ||
                        (input && (payload > most || (data_len && !bytes))) ||
                        (opcode == RATEV_TIMEOUT && data_len != 16) || (output && opcode != RATEV_STATX && op.len > most) || bad_path || bad_halves || bad_mask || opcode == RATEV_SENDV ||
                        (opcode == RATEV_CONNECT && data_len != addr) || data_len < tail;
            int addressed = !early && (opcode == RATEV_CONNECT || opcode == RATEV_SENDTO || opcode == RATEV_SENDMSG);
            struct ratev_addr sent;
            if (addressed) memcpy(&sent, bytes + (opcode == RATEV_CONNECT ? 0 : payload), sizeof sent);
            // A SENDMSG to family NONE is to the connected peer.
            int unnamed = opcode == RATEV_SENDMSG && sent.family == RATEV_AF_NONE;
            int addr_error = !addressed || unnamed ? 0 : sent.family == RATEV_AF_NONE || sent.family > RATEV_AF_UNIX ? -RATEV_EAFNOSUPPORT
                                            : sent.family == RATEV_AF_UNIX && sent.len > 104 ? -RATEV_EINVAL : 0;
            // A Unix path of 105 to 108 bytes is too long on the BSDs alone: the fuzzer's are 5 or 200.
            int want = early ? -RATEV_EINVAL : addr_error ? addr_error : (input || output) && USERS[u].takes == DATALESS ? -RATEV_EINVAL : 0;
            int own = op.fd == fds[8] || op.fd == fds[9] ||
                      (opcode == RATEV_CLOSE && (op.fd == fds[10] || op.fd == fds[11]));
            EXPECT((r == -RATEV_EBADF) == own);
            // What the OS can't send is refused after the address, before the users' rules.
            EXPECT(r != -RATEV_EOPNOTSUPP || (!early && !addr_error));
            EXPECT(own || r == -RATEV_EOPNOTSUPP || (r == -RATEV_EINVAL) == (want == -RATEV_EINVAL));
            EXPECT(own || (r == -RATEV_EAFNOSUPPORT) == (want == -RATEV_EAFNOSUPPORT));
            EXPECT(r == 0 || r == -RATEV_EBUSY || r == -RATEV_EEXIST || r == -RATEV_EINVAL || r == -RATEV_EBADF ||
                   r == -RATEV_EAFNOSUPPORT || (r == -RATEV_EOPNOTSUPP && opcode == RATEV_SENDMSG));
            if (r == 0) {
                model[u].in_flight++;
                if (opcode == RATEV_POLL) model[u].polls++;
                if (input || output) {
                    EXPECT(model[u].data == NONE);
                    model[u].data = IN_FLIGHT;
                    model[u].len = input ? data_len : opcode == RATEV_STATX ? 256 : (size_t)op.len;
                    model[u].plain = opcode == RATEV_READ || opcode == RATEV_WRITE || opcode == RATEV_RECV || opcode == RATEV_SEND || opcode == RATEV_SEND_ZC ||
                                     opcode == RATEV_RECV_DGRAM;
                    model[u].zc = opcode == RATEV_SEND_ZC;
                }
            }
            if (r == -RATEV_EEXIST) {
                int held = 0;
                for (size_t v = 0; v < NUSERS; v++) held |= (uint32_t)USERS[v].user == (uint32_t)op.user && model[v].data != NONE;
                EXPECT(held && (input || output));
            }
            break;
        }
        case 2: { // wait: 1 only with the notifier to end it. wait_min: above 1 only with a
                  // min_usec (after which a notify ends it) or a max_ns, which bounds it.
                  // ratev_driver_poll takes the same, and reaps
            uint8_t how = (uint8_t)next(&in, 1);
            uint32_t min = how % 2, usec = 0;
            int64_t max_ns = -1;
            if (how & 2) {
                min = how >> 4;
                usec = (uint32_t)next(&in, 1) * 8;
                // -4 to 19 ms, in 50 µs steps, so sub-millisecond bounds come up too.
                max_ns = ((int64_t)next(&in, 2) % 480 - 80) * 50000;
                if (!usec && max_ns < 0 && min > 1) usec = 1;
            }
            struct ratev_done done[16];
            size_t cap = (size_t)next(&in, 1) % 17;
            uint64_t start = ratev_clock_ns();
            int polls = how & 4, r = polls ? ratev_driver_poll(d, done, cap, min, usec, max_ns) : how & 2 ? ratev_driver_wait_min(d, min, usec, max_ns) : ratev_driver_wait(d, min);
            EXPECT(r >= 0 || r == -RATEV_EINTR || r == -RATEV_EBUSY);
            if (polls && r > 0) account(d, done, r, cap, 0);
            // Generous: sanitizers and a loaded machine are slow, but not by seconds.
            EXPECT(max_ns < 0 || ratev_clock_ns() - start < (uint64_t)max_ns + 2000000000u);
            break;
        }
        case 3:
            reap(d, (size_t)next(&in, 1) % 17, 0);
            break;
        case 4: { // take
            int u = (int)(next(&in, 1) % NUSERS);
            uint8_t out[64];
            size_t out_len = (size_t)next(&in, 1) % (sizeof out + 1);
            // take_msg, now and then, with room for its msg or not.
            // Zero is a valid msg: take_msg leaves it alone but for a RECVFROM.
            struct ratev_msg msg = {0};
            size_t msg_len = next(&in, 1) % 3 ? 0 : next(&in, 1) % 2 ? sizeof msg : sizeof msg - 1;
            int r = ratev_driver_take_msg(d, USERS[u].user, next(&in, 1) % 4 ? out : NULL, out_len, msg_len ? &msg : NULL, msg_len);
            EXPECT(r == -RATEV_ENOENT || r == -RATEV_EBUSY || (r >= 0 && (size_t)r <= out_len));
            EXPECT(r < 0 || msg_len < sizeof msg || (msg.from.family <= RATEV_AF_UNIX && msg.from.len <= RATEV_PATH_MAX && !(msg.flags & ~(RATEV_MSG_TRUNC | RATEV_MSG_COPIED))));
            if (r >= 0) {
                EXPECT(model[u].data != NONE);
                model[u].data = NONE;
                untake(u);
            }
            if (r == -RATEV_ENOENT) EXPECT(model[u].data == NONE);
            if (r == -RATEV_EBUSY) EXPECT(model[u].data == IN_FLIGHT || model[u].zc);
            if (model[u].data == REAPED && !model[u].zc) EXPECT(r >= 0);
            break;
        }
        case 5: // notify, and ratev_close, which must refuse either driver's fds
            EXPECT(ratev_driver_notify(d) == 0);
            EXPECT(ratev_close(fds[8 + next(&in, 1) % 4]) == -RATEV_EBADF);
            break;
        case 6: { // stale and made-up handles
            int64_t handles[] = {stale, -1, (int64_t)next(&in, 8), d + (1ll << 32), d + 1};
            int64_t h = handles[next(&in, 1) % 5];
            struct ratev_op nop = {.opcode = RATEV_NOP};
            struct ratev_done done[1];
            // d + 1 is the other driver when both slots are on the same generation.
            if (h == d || h == other) break;
            EXPECT(ratev_driver_push(h, &nop, NULL, 0) == -RATEV_EBADF);
            EXPECT(ratev_driver_wait(h, 0) == -RATEV_EBADF);
            EXPECT(ratev_driver_reap(h, done, 1) == -RATEV_EBADF);
            EXPECT(ratev_driver_take(h, 0, NULL, 0) == -RATEV_EBADF);
            struct ratev_info info;
            EXPECT(ratev_driver_poll(h, done, 1, 1, 0, -1) == -RATEV_EBADF);
            EXPECT(ratev_driver_info(h, &info, sizeof info) == -RATEV_EBADF);
            int n = ratev_driver_notify(h);
            EXPECT(n == -RATEV_EBADF || n == 0);
            EXPECT(ratev_driver_close(h) == -RATEV_EBADF);
            break;
        }
        case 7: { // feed or empty the fds so ops complete
            uint8_t bytes[64] = {0};
            int k = (int)(next(&in, 1) % 6);
            int fd = fds[k == 5 ? 12 : k];
            if (next(&in, 1) % 2) t_write(fd, bytes, (size_t)next(&in, 1) % 64 + 1);
            else t_read(fd, bytes, sizeof bytes);
            break;
        }
        case 9: { // lend a buffer, or give one back (free or return): the fuzzer's own, a freed one, another driver's
            int k = (int)(next(&in, 1) % NBUFS);
            if (next(&in, 1) % 2 && !bufs[k].id) {
                size_t len = (size_t)LENS[next(&in, 1) % 6];
                EXPECT(ratev_buf_alloc(d, len, &bufs[k].id, &bufs[k].ptr) == 0);
                EXPECT(bufs[k].id != 0 && bufs[k].id != dead && bufs[k].id != foreign);
                bufs[k].size = len;
                fill(k, 'L');
                break;
            }
            uint64_t ids[] = {bufs[k].id, dead, foreign, next(&in, 8)};
            int which = (int)(next(&in, 1) % 4);
            // Its own id goes back by free or, on the owner's thread alike, by ratev_buf_return.
            int r = which == 0 && next(&in, 1) % 2 ? ratev_buf_return(ids[0]) : ratev_buf_free(d, ids[which]);
            if (which != 0) {
                EXPECT(r == -RATEV_ENOENT || (which == 3 && ids[3] == bufs[k].id));
                break;
            }
            // The model knows an op reaped only once its user has nothing else in flight.
            int u = bufs[k].held_by;
            if (bufs[k].id && bufs[k].senders) {
                EXPECT(r == -RATEV_EBUSY);
                break;
            }
            EXPECT(r == (!bufs[k].id ? -RATEV_ENOENT : u < 0 || (model[u].data == REAPED && !model[u].zc) ? 0 : r));
            EXPECT(r != -RATEV_EBUSY || (u >= 0 && (model[u].data == IN_FLIGHT || model[u].zc)));
            EXPECT(r == 0 || r == -RATEV_EBUSY || r == -RATEV_ENOENT);
            if (r == 0) {
                if (u >= 0) model[u].data = NONE;
                dead = bufs[k].id;
                bufs[k].id = 0;
            }
            break;
        }
        case 10: { // push_buf_at: the bytes of a lent buffer, or of an id that names none
            static const uint32_t PLAIN[] = {RATEV_READ, RATEV_WRITE, RATEV_RECV, RATEV_SEND, RATEV_SEND_ZC, RATEV_RECV_DGRAM, RATEV_CONNECT};
            int k = (int)(next(&in, 1) % NBUFS), u = (int)(next(&in, 1) % NUSERS);
            uint32_t opcode = PLAIN[next(&in, 1) % 7];
            struct ratev_op op = {.user = USERS[u].user, .offset = UINT64_MAX, .fd = fds[next(&in, 1) % 5], .opcode = opcode};
            uint64_t ids[] = {bufs[k].id, dead, foreign};
            int which = (int)(next(&in, 1) % 3);
            // From an offset in the buffer, or now and then past it, or one whose sum with len wraps.
            size_t size = bufs[k].size, at = next(&in, 1) % 8 ? (size_t)next(&in, 4) % (size + 1) : next(&in, 1) % 2 ? size + 1 : SIZE_MAX;
            size_t room = at <= size ? size - at : 0, len = next(&in, 1) % 8 ? (size_t)next(&in, 4) % (room + 1) : room + 1;
            int fits = at <= size && len <= room;
            int r = at || next(&in, 1) % 2 ? ratev_driver_push_buf_at(d, &op, ids[which], at, len) : ratev_driver_push_buf(d, &op, ids[which], len);
            EXPECT(r == 0 || r == -RATEV_EINVAL || r == -RATEV_ENOENT || r == -RATEV_EBUSY || r == -RATEV_EEXIST);
            EXPECT(r != 0 || (which == 0 && bufs[k].id && bufs[k].held_by < 0 && !bufs[k].senders && fits && opcode != RATEV_CONNECT &&
                              USERS[u].takes == ANY && model[u].data == NONE));
            EXPECT(r != -RATEV_ENOENT || which != 0 || !bufs[k].id);
            if (r == 0) {
                model[u].in_flight++;
                model[u].data = IN_FLIGHT;
                model[u].len = len;
                model[u].plain = 1;
                model[u].zc = opcode == RATEV_SEND_ZC;
                bufs[k].held_by = u;
                bufs[k].at = at;
            }
            break;
        }
        case 14: { // SENDV: pieces of its own buffers, one maybe twice, or a dead or another driver's, or past the end
            int u = (int)(next(&in, 1) % NUSERS), good = 1;
            struct ratev_op op = {.user = USERS[u].user, .fd = fds[next(&in, 1) % 5], .opcode = RATEV_SENDV};
            struct { struct ratev_piece of[RATEV_MAX_PIECES + 1]; struct ratev_dgram room; } pieces;
            // Or a SENDMSG_ZC of them, to the connected peer or to one of ADDRS.
            int zc = (int)next(&in, 1) % 2, named = zc && next(&in, 1) % 2;
            struct ratev_dgram meta = {.segment = zc && next(&in, 1) % 4 == 0 ? (uint32_t)next(&in, 1) : 0};
            if (named) meta.peer = ADDRS[next(&in, 1) % NADDRS].addr;
            if (zc) op.opcode = RATEV_SENDMSG_ZC;
            size_t n = next(&in, 1) % 8 ? (size_t)next(&in, 1) % 4 + 1 : next(&in, 1) % 2 ? 0 : RATEV_MAX_PIECES + (size_t)next(&in, 1) % 2;
            uint32_t mask = 0;
            for (size_t i = 0; i < n; i++) {
                int k = (int)(next(&in, 1) % NBUFS), odd = (int)next(&in, 1) % 32;
                uint64_t size = bufs[k].id ? bufs[k].size : 0, at = (uint64_t)next(&in, 4) % (size + 1);
                pieces.of[i] = (struct ratev_piece){odd == 1 ? dead : odd == 2 ? foreign : bufs[k].id, at, odd == 3 ? size - at + 1 : odd == 4 ? UINT64_MAX : (uint64_t)next(&in, 4) % (size - at + 1)};
                good &= (odd < 1 || odd > 4) && bufs[k].id && bufs[k].held_by < 0;
                mask |= 1u << k;
            }
            good &= n > 0 && n <= RATEV_MAX_PIECES && USERS[u].takes == ANY && model[u].data == NONE;
            if (zc) memcpy(&pieces.of[n], &meta, sizeof meta);
            int r = ratev_driver_push(d, &op, (const uint8_t *)&pieces, n * sizeof *pieces.of + (zc ? sizeof meta : 0));
            memset(&pieces, 0xee, sizeof pieces);
            EXPECT(r == 0 || r == -RATEV_EINVAL || r == -RATEV_ENOENT || r == -RATEV_EBUSY || r == -RATEV_EEXIST ||
                   (zc && (r == -RATEV_EAFNOSUPPORT || r == -RATEV_EOPNOTSUPP)));
            EXPECT(good || r != 0);
            // Its bytes together may pass RATEV_MAX_DATA, the queue may be full, another user have the
            // slot, and an address or a segment be refused.
            EXPECT(!good || named || meta.segment || r == 0 || r == -RATEV_EINVAL || r == -RATEV_EBUSY || r == -RATEV_EEXIST);
            if (r == 0) {
                model[u].in_flight++;
                model[u].data = IN_FLIGHT;
                model[u].len = model[u].plain = 0;
                model[u].zc = zc;
                for (int k = 0; k < NBUFS; k++) bufs[k].senders |= mask >> k & 1 ? 1u << u : 0;
            }
            break;
        }
        case 13: { // info, which starts the driver's clock of blocked time
            struct ratev_info info, after;
            EXPECT(ratev_driver_info(d, &info, sizeof info) == sizeof info);
            uint64_t start = ratev_clock_ns();
            ratev_driver_wait_min(d, 1, 0, 100000);
            EXPECT(ratev_driver_info(d, &after, sizeof after) == sizeof after);
            EXPECT(after.backend == info.backend && after.idle_ns >= info.idle_ns && after.idle_ns - info.idle_ns <= ratev_clock_ns() - start);
            break;
        }
        case 12:
            renew(d, fds, (unsigned)next(&in, 1));
            break;
        case 11: { // take_buf: lends an op's bytes back, or out under a new id
            int u = (int)(next(&in, 1) % NUSERS);
            uint64_t id;
            uint8_t *ptr;
            size_t size;
            // take_buf_msg now and then: a msg only for an op that reports one, flags it knows.
            struct ratev_msg msg;
            memset(&msg, 0xee, sizeof msg);
            int with_msg = (int)(next(&in, 1) % 2);
            int r = with_msg ? ratev_driver_take_buf_msg(d, USERS[u].user, &id, &ptr, &size, &msg, sizeof msg)
                             : ratev_driver_take_buf(d, USERS[u].user, &id, &ptr, &size);
            EXPECT(r < 0 || !with_msg || msg.reserved == 0xeeeeeeee || (msg.from.family == RATEV_AF_NONE && !(msg.flags & ~(RATEV_MSG_TRUNC | RATEV_MSG_COPIED))));
            EXPECT((r == -RATEV_ENOENT) == (model[u].data == NONE));
            EXPECT(r != -RATEV_EBUSY || model[u].data == IN_FLIGHT || model[u].zc);
            EXPECT(model[u].data == NONE || r == -RATEV_EBUSY || (r == -RATEV_EINVAL) == !model[u].plain);
            if (r < 0) break;
            EXPECT((size_t)r <= size);
            model[u].data = NONE;
            int k = 0;
            while (k < NBUFS && !(bufs[k].id && bufs[k].held_by == u)) k++;
            if (k < NBUFS) {
                EXPECT(id == bufs[k].id && ptr == bufs[k].ptr && size == bufs[k].size && (size_t)r <= size - bufs[k].at);
                for (size_t i = 0; i < size; i++) EXPECT(ptr[i] == bufs[k].fill || (i >= bufs[k].at && i - bufs[k].at < (size_t)r));
                fill(k, 'T');
                break;
            }
            // A copying op's buffer, lent under a new id: kept if there is room, else given back.
            for (k = 0; k < NBUFS && bufs[k].id; k++) {}
            if (k == NBUFS) {
                EXPECT(ratev_buf_free(d, id) == 0);
                break;
            }
            bufs[k].id = id;
            bufs[k].ptr = ptr;
            bufs[k].size = size;
            fill(k, 'T');
            break;
        }
        case 8: // close mid-sequence: in-flight ops are cancelled, and their data leaks
            if (next(&in, 1) % 4) break;
            size_t held = 0;
            for (size_t u = 0; u < NUSERS; u++) held += model[u].data == NONE ? 0 : model[u].len + 1;
            // Now and then ratev_driver_drain, which must end every held op: fed or cancelled,
            // each completes within the 5 s drain() allows.
            if (next(&in, 1) % 2) EXPECT(ratev_driver_drain(d, 5000) == 0);
            else if (leaked + held > (1u << 30)) drain(d, fds);
            else leaked += held;
            free_lent(d);
            EXPECT(ratev_driver_close(d) == 0);
            EXPECT(ratev_driver_close(d) == -RATEV_EBADF);
            stale = d;
            memset(model, 0, sizeof model);
            // The driver's lent buffers went with it: their ids are dead.
            dead = bufs[0].id ? bufs[0].id : dead;
            memset(bufs, 0, sizeof bufs);
            cancels_in_flight = mutes_in_flight = zc_in_flight = 0;
            d = open_driver((uint32_t)next(&in, 1) % 64 + 1, fds, 8);
            EXPECT(d != stale);
            __atomic_store_n(&current, d, __ATOMIC_RELAXED);
            break;
        }
    }
    drain(d, fds);
    free_lent(d);
    EXPECT(ratev_driver_close(d) == 0);
    // Every op on the other driver's fds has completed, so a notify is still there to wake it, after
    // any polls (waits that can't block, and reaps) and more notifies, as `size` has them.
    EXPECT(ratev_driver_notify(other) == 0);
    for (size_t steps = size; steps; steps /= 4) {
        struct ratev_done none[4];
        switch (steps % 5) {
        case 4: EXPECT(ratev_driver_poll(other, none, 4, 1, 0, 0) == 0); break;
        case 0: EXPECT(ratev_driver_wait(other, 0) >= 0); break;
        case 1: EXPECT(ratev_driver_wait_min(other, 1, 0, 0) >= 0); break;
        case 2: EXPECT(ratev_driver_reap(other, none, 4) == 0); break;
        case 3: EXPECT(ratev_driver_notify(other) == 0); break;
        }
    }
    uint64_t start = ratev_clock_ns();
    struct ratev_done none[4];
    EXPECT(size % 2 ? ratev_driver_poll(other, none, 4, 1, 0, 3000000000) == 0 : ratev_driver_wait_min(other, 1, 0, 3000000000) >= 0);
    EXPECT(ratev_clock_ns() - start < 2000000000u);
    EXPECT(ratev_buf_free(other, foreign) == 0);
    EXPECT(ratev_driver_close(other) == 0);
    for (int i = 0; i < 5; i++) t_close(fds[i]);
    t_close(fds[12]);
    char byte;
    EXPECT(t_read(mute, &byte, 1) == -1);
    t_close(mute);
    if (old_mute >= 0) t_close(old_mute);
    mute = old_mute = -1;
    if (limited) t_memlock_zero(0);
#ifndef _WIN32
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) {
        if (!open_before[fd / T_FD_STEP] && t_open(fd)) t_close(fd);
    }
#endif
    // An OPENAT with CREATE may have made the missing one too.
    t_unlink(PATHS[0].path);
    t_unlink(PATHS[1].path);
    return 0;
}
