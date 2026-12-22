// Tests of the driver contract (CONTRACT.md), including each promise a binding may take
// as an axiom. Everything above the io_uring section is backend-neutral: kqueue and IOCP
// backends run it unchanged. The io_uring section checks that backend's own choices.

#define _GNU_SOURCE
#include "ratev.h"

#include "test_os.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
static const char *checking = "nothing yet"; // the last check begun

#define CHECK(name, got, want)                                                                    \
    do {                                                                                          \
        __atomic_store_n(&checking, name, __ATOMIC_RELAXED);                                      \
        long long g_ = (long long)(got), w_ = (long long)(want);                                  \
        if (g_ != w_) {                                                                           \
            __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);                                   \
            fprintf(stderr, "FAIL %s: %s = %lld, want %lld\n", name, #got, g_, w_);              \
        }                                                                                         \
    } while (0)

// One op with its data: `in` is copied by push, and `out` receives take's copy, `msg`
// (if not NULL) take_msg's, or `dgram` a RECVMSG's. A `lent` call goes through a lent buffer instead: `in` written
// into it and push_buf, or room for op.len; then take_buf_msg, its bytes copied to `out`.
struct call {
    struct ratev_op op;
    const void *in;
    size_t in_len;
    void *out;
    size_t out_len;
    struct ratev_msg *msg;
    int lent;
    struct ratev_dgram *dgram;
};

// Pushes the calls (users 1 .. n; 0 takes no data), waits until each has completed, takes
// each one's data, and stores results and take's results by call.
static void run(int64_t d, struct call *calls, int n, int32_t *results, int32_t *taken) {
    for (int i = 0; i < n; i++) {
        calls[i].op.user = (uint64_t)i + 1;
        uint64_t id;
        uint8_t *ptr;
        size_t len = calls[i].in ? calls[i].in_len : calls[i].op.len;
        if (calls[i].lent) {
            CHECK("alloc", ratev_buf_alloc(d, len, &id, &ptr), 0);
            if (calls[i].in) memcpy(ptr, calls[i].in, len);
        }
        int r = calls[i].lent ? ratev_driver_push_buf(d, &calls[i].op, id, len) : ratev_driver_push(d, &calls[i].op, calls[i].in, calls[i].in_len);
        CHECK("push", r, 0);
    }
    for (int left = n, idle = 0; left > 0;) {
        // A test waiting on what never comes fails here, naming the op, instead of hanging.
        ratev_driver_wait_min(d, 1, 0, 1000000000);
        struct ratev_done done[16];
        int got = ratev_driver_reap(d, done, 16);
        idle = got ? 0 : idle + 1;
        if (idle == 10) {
            for (int i = 0; i < n; i++) fprintf(stderr, "run: call %d, opcode %u, fd %d, len %llu\n", i, calls[i].op.opcode, calls[i].op.fd, (unsigned long long)calls[i].op.len);
            fprintf(stderr, "FAIL run: %d of %d ops still pending after 10 s\n", left, n);
            abort();
        }
        for (int i = 0; i < got; i++) {
            uint64_t k = done[i].user - 1, id;
            uint8_t *ptr;
            size_t size;
            results[k] = done[i].result;
            if (!calls[k].lent) {
                void *msg = calls[k].dgram ? (void *)calls[k].dgram : (void *)calls[k].msg;
                size_t msg_len = calls[k].dgram ? sizeof *calls[k].dgram : sizeof *calls[k].msg;
                taken[k] = ratev_driver_take_msg(d, done[i].user, calls[k].out, calls[k].out_len, msg, msg_len);
                continue;
            }
            taken[k] = ratev_driver_take_buf_msg(d, done[i].user, &id, &ptr, &size, calls[k].msg, sizeof *calls[k].msg);
            if (taken[k] < 0) continue;
            CHECK("take_buf_msg", (size_t)taken[k] <= size, 1);
            if (calls[k].out) memcpy(calls[k].out, ptr, (size_t)taken[k] < calls[k].out_len ? (size_t)taken[k] : calls[k].out_len);
            CHECK("free", ratev_buf_free(d, id), 0);
        }
        left -= got;
    }
    // A zero-copy send's data stays the OS's until its notification, which ends a wait.
    for (int i = 0; i < n; i++) {
        for (int tries = 0; taken[i] == -RATEV_EBUSY && tries < 100; tries++) {
            struct ratev_done none;
            ratev_driver_wait_min(d, 1, 0, 100000000);
            CHECK("a notification is no completion", ratev_driver_reap(d, &none, 1), 0);
            taken[i] = ratev_driver_take_msg(d, (uint64_t)i + 1, NULL, 0, calls[i].msg, sizeof *calls[i].msg);
        }
    }
}

// Waits and reaps until every user in 1 ..= n has completed, or with `any` one of them,
// storing results by user (results[user]; NOT_YET until then) and taking each one's data
// into `out`.
#define NOT_YET INT32_MIN
static void until(int64_t d, int32_t *results, int n, int any, void *out, size_t out_len) {
    for (int idle = 0;;) {
        int left = 0;
        for (int u = 1; u <= n; u++) left += results[u] == NOT_YET;
        if (left == 0 || (any && left < n)) return;
        // As run: what never comes fails here instead of hanging.
        ratev_driver_wait_min(d, 1, 0, 1000000000);
        struct ratev_done done[8];
        int got = ratev_driver_reap(d, done, 8);
        idle = got ? 0 : idle + 1;
        if (idle == 10) {
            for (int u = 1; u <= n; u++) if (results[u] == NOT_YET) fprintf(stderr, "FAIL until: user %d still pending after 10 s\n", u);
            abort();
        }
        for (int k = 0; k < got; k++) {
            CHECK("completion names a pushed op", done[k].user >= 1 && done[k].user <= (uint64_t)n, 1);
            if (done[k].user < 1 || done[k].user > (uint64_t)n) continue;
            results[done[k].user] = done[k].result;
            ratev_driver_take(d, done[k].user, out, out_len);
        }
    }
}

#ifndef _WIN32
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
// A test that hangs says where and fails, instead of stopping the run for good.
static void hung(int sig) {
    const char *name = __atomic_load_n(&checking, __ATOMIC_RELAXED);
    (void)!write(2, "FAIL hung after: ", 17);
    (void)!write(2, name, strlen(name));
    (void)!write(2, "\n", 1);
    _exit(sig);
}
// fork, for a test: the child counts its own failures and has a minute.
static pid_t fork_test(void) {
    pid_t child = fork();
    if (child == 0) {
        failures = 0;
        alarm(60);
    }
    return child;
}
// Whether `child`, a forked test, ran to its end with no failure.
static void joined(const char *name, pid_t child) {
    int status = 1;
    waitpid(child, &status, 0);
    CHECK(name, WIFSIGNALED(status) ? WTERMSIG(status) : 0, 0);
    CHECK(name, WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
}
#endif

static int pipe_fds[2];
#define MS(n) ((int64_t)(n) * 1000000)
static const int64_t ONE_MS[2] = {0, 1000000};
static const int64_t ONE_S[2] = {1, 0};
// Nanoseconds past a whole second: a time all the same. And a negative one: none.
static const int64_t ONLY_NS[2] = {0, 1001000000};
static const int64_t NEGATIVE[2] = {0, -1};
// Bytes of an earlier op that a reused buffer still holds; filled by single_ops.
static char secret[1000];

// One op each, run in order, so a row may rely on the rows above it. A READ or WRITE
// with fd 0 names the pipe's end. `taken` is take's result after the completion: only
// the bytes that arrived, never what a reused buffer held from an earlier op.
static const struct {
    const char *name;
    struct ratev_op op;
    const char *in;
    size_t in_len;
    int32_t want, taken;
} SINGLE[] = {
    {"nop", {.opcode = RATEV_NOP}, NULL, 0, 0, -RATEV_ENOENT},
    {"write to pipe", {.opcode = RATEV_WRITE, .offset = -1}, "hello", 5, 5, 0},
    {"read from pipe", {.opcode = RATEV_READ, .len = 16, .offset = -1}, NULL, 0, 5, 5},
    {"read bad fd", {.opcode = RATEV_READ, .fd = -1, .len = 1, .offset = -1}, NULL, 0, -RATEV_EBADF, 0},
    // The secret passes through one buffer twice; the small read gets that buffer back.
    {"big write", {.opcode = RATEV_WRITE, .offset = -1}, secret, sizeof secret, sizeof secret, 0},
    {"big read", {.opcode = RATEV_READ, .len = sizeof secret, .offset = -1}, NULL, 0, sizeof secret, sizeof secret},
    {"small write", {.opcode = RATEV_WRITE, .offset = -1}, "abc", 3, 3, 0},
    {"small read in a reused buffer", {.opcode = RATEV_READ, .len = sizeof secret, .offset = -1}, NULL, 0, 3, 3},
    {"failed read in a reused buffer", {.opcode = RATEV_READ, .fd = -1, .len = sizeof secret, .offset = -1}, NULL, 0, -RATEV_EBADF, 0},
    {"close bad fd", {.opcode = RATEV_CLOSE, .fd = 9999}, NULL, 0, -RATEV_EBADF, -RATEV_ENOENT},
    {"timeout fires", {.opcode = RATEV_TIMEOUT}, (const char *)ONE_MS, sizeof ONE_MS, -RATEV_ETIME, 0},
    {"timeout past a second of nanoseconds", {.opcode = RATEV_TIMEOUT}, (const char *)ONLY_NS, sizeof ONLY_NS, -RATEV_ETIME, 0},
    {"negative timeout", {.opcode = RATEV_TIMEOUT}, (const char *)NEGATIVE, sizeof NEGATIVE, -RATEV_EINVAL, 0},
    // The driver's own user: a notify read may be in flight under it.
    {"cancel the driver's user", {.opcode = RATEV_CANCEL, .addr = UINT64_MAX}, NULL, 0, -RATEV_ENOENT, -RATEV_ENOENT},
    {"cancel nothing", {.opcode = RATEV_CANCEL, .addr = 12345}, NULL, 0, -RATEV_ENOENT, -RATEV_ENOENT},
    // The kernel reads off as a sockaddr for SEND; the driver must not pass it through.
    {"send ignores offset", {.opcode = RATEV_SEND, .fd = -1, .offset = 0xdead0000}, "x", 1, -RATEV_EBADF, 0},
    {"shutdown bad fd", {.opcode = RATEV_SHUTDOWN, .fd = -1, .len = RATEV_SHUT_WRITE}, NULL, 0, -RATEV_EBADF, -RATEV_ENOENT},
    {"read ignores addr", {.opcode = RATEV_READ, .addr = 0xdead0000, .len = 1, .fd = -1}, NULL, 0, -RATEV_EBADF, 0},
};

static void single_ops(int64_t d) {
    char buffer[sizeof secret + 24];
    memset(secret, 'S', sizeof secret);
    for (size_t i = 0; i < sizeof SINGLE / sizeof *SINGLE; i++) {
        memset(buffer, 0, sizeof buffer);
        struct call call = {SINGLE[i].op, SINGLE[i].in, SINGLE[i].in_len, buffer, sizeof buffer, NULL, 0, NULL};
        if (call.op.opcode == RATEV_WRITE && call.op.fd == 0) call.op.fd = pipe_fds[1];
        if (call.op.opcode == RATEV_READ && call.op.fd == 0) call.op.fd = pipe_fds[0];
        int32_t result = 1 << 30, taken = 1 << 30;
        run(d, &call, 1, &result, &taken);
        CHECK(SINGLE[i].name, result, SINGLE[i].want);
        CHECK(SINGLE[i].name, taken, SINGLE[i].taken);
        size_t clean = taken > 0 ? (size_t)taken : 0;
        while (clean < sizeof buffer && buffer[clean] == 0) clean++;
        CHECK("take writes nothing past what arrived", clean, sizeof buffer);
        if (call.op.opcode == RATEV_READ && result == 5) CHECK("read gives what was written", memcmp(buffer, "hello", 5), 0);
    }
}

// Pushes that fail before touching the ring.
// Numbers no fd has, for every op that takes one: -EBADF. AT_FDCWD (-100 on Linux) names the
// working directory where the OS takes a directory and a path.
static void bad_numbers(int64_t d) {
    static const int fds[] = {-1, -100, -2, INT32_MIN};
    static uint8_t bytes[sizeof(struct ratev_dgram)];
    struct ratev_addr to = {.family = RATEV_AF_INET, .port = 9, .bytes = {127, 0, 0, 1}};
    memcpy(bytes, &to, sizeof to);
    struct { struct ratev_piece piece; struct ratev_dgram meta; } gathers = {.piece = {.len = 1}, .meta = {.peer = to}};
    uint8_t *ptr;
    CHECK("alloc", ratev_buf_alloc(d, 1, &gathers.piece.id, &ptr), 0);
    for (uint32_t opcode = 0; opcode < RATEV_OPCODES; opcode++) {
        if (opcode == RATEV_NOP || opcode == RATEV_TIMEOUT || opcode == RATEV_CANCEL || opcode == RATEV_OPENAT) continue;
        size_t len = opcode == RATEV_CONNECT || opcode == RATEV_SENDTO ? sizeof to : opcode == RATEV_SENDMSG ? sizeof bytes : 1;
        for (size_t i = 0; i < sizeof fds / sizeof *fds; i++) {
            struct call call = {.op = {.opcode = opcode, .fd = fds[i], .len = 1}, .in = bytes, .in_len = len};
            if (opcode == RATEV_SENDV || opcode == RATEV_SENDMSG_ZC) call.in = &gathers, call.in_len = opcode == RATEV_SENDV ? sizeof gathers.piece : sizeof gathers;
            int32_t result, taken;
            run(d, &call, 1, &result, &taken);
            char name[64];
            snprintf(name, sizeof name, "opcode %u on fd %d", opcode, fds[i]);
            // FSYNC's len is its flags. Windows has no file ops here.
#ifdef _WIN32
            CHECK(name, result, opcode >= RATEV_OPENAT && opcode <= RATEV_FTRUNCATE ? -RATEV_EOPNOTSUPP : -RATEV_EBADF);
#else
            CHECK(name, result, -RATEV_EBADF);
#endif
        }
    }
    CHECK("free", ratev_buf_free(d, gathers.piece.id), 0);
}

// A CANCEL that names a user the driver keeps finds nothing, the op with data whose tagged user it
// is included (user 5's, [uring] in the kernel under 5 | 2^31).
static void cancel_kept_users(int64_t d) {
    struct ratev_op ops[3] = {
        {.user = 1, .opcode = RATEV_READ, .fd = pipe_fds[0], .len = 1, .offset = -1},
        {.user = 2, .opcode = RATEV_CANCEL, .addr = 1ull << 31 | 1},
        {.user = 3, .opcode = RATEV_CANCEL, .addr = 1},
    };
    int32_t results[4] = {0, NOT_YET, NOT_YET, NOT_YET};
    for (int k = 0; k < 3; k++) {
        CHECK("cancel a tagged user", ratev_driver_push(d, &ops[k], NULL, 0), 0);
        ratev_driver_wait(d, 0);
    }
    until(d, results, 3, 0, NULL, 0);
    CHECK("cancel a tagged user", results[2], -RATEV_ENOENT);
    CHECK("then its op", results[3], 0);
    CHECK("the op cancelled", results[1], -RATEV_ECANCELED);
}

static void rejects(int64_t d) {
    static const char sixteen[16];
    struct {
        const char *name;
        struct ratev_op op;
        const void *in;
        size_t in_len;
        int want;
    } rows[] = {
        {"unknown opcode", {.opcode = RATEV_OPCODES}, NULL, 0, -RATEV_EINVAL},
        {"timeout needs 16 bytes", {.user = 1, .opcode = RATEV_TIMEOUT}, sixteen, 8, -RATEV_EINVAL},
        {"data too large", {.user = 1, .opcode = RATEV_RECV, .len = RATEV_MAX_DATA + 1}, NULL, 0, -RATEV_EINVAL},
        {"user out of range", {.opcode = RATEV_RECV, .len = 1, .user = RATEV_MAX_HELD}, NULL, 0, -RATEV_EINVAL},
        {"input without bytes", {.user = 1, .opcode = RATEV_SEND}, NULL, 4, -RATEV_EINVAL},
        // reap would swallow its completion as the driver's own notify read.
        {"notify's user", {.opcode = RATEV_NOP, .user = UINT64_MAX}, NULL, 0, -RATEV_EINVAL},
        // The user the kernel sees for an op with data in slot 3.
        {"tagged user", {.opcode = RATEV_NOP, .user = (1ull << 31) | 3}, NULL, 0, -RATEV_EINVAL},
        // User 0 is the runtime's UNWATCHED: its data would hold slot 0 against the op keyed there.
        {"input on user 0", {.opcode = RATEV_TIMEOUT}, sixteen, 16, -RATEV_EINVAL},
        {"output on user 0", {.opcode = RATEV_RECV, .len = 1}, NULL, 0, -RATEV_EINVAL},
        {"shutdown of neither half", {.opcode = RATEV_SHUTDOWN}, NULL, 0, -RATEV_EINVAL},
        {"shutdown of a third half", {.opcode = RATEV_SHUTDOWN, .len = 4}, NULL, 0, -RATEV_EINVAL},
        {"shutdown past 32 bits", {.opcode = RATEV_SHUTDOWN, .len = 1ull << 32 | RATEV_SHUT_WRITE}, NULL, 0, -RATEV_EINVAL},
        {"poll for nothing", {.opcode = RATEV_POLL}, NULL, 0, -RATEV_EINVAL},
        {"poll for an event no OS has", {.opcode = RATEV_POLL, .len = RATEV_POLL_READ | 2}, NULL, 0, -RATEV_EINVAL},
        {"poll for an error, which wakes it anyway", {.opcode = RATEV_POLL, .len = RATEV_POLL_READ | RATEV_POLL_ERROR}, NULL, 0, -RATEV_EINVAL},
        {"poll for a hang-up, the same", {.opcode = RATEV_POLL, .len = RATEV_POLL_HUP}, NULL, 0, -RATEV_EINVAL},
        {"poll past 32 bits", {.opcode = RATEV_POLL, .len = 1ull << 32 | RATEV_POLL_READ}, NULL, 0, -RATEV_EINVAL},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        CHECK(rows[i].name, ratev_driver_push(d, &rows[i].op, rows[i].in, rows[i].in_len), rows[i].want);
    }

    // Fill the queue without submitting: it holds at least its entries (8), a full one
    // refuses with EBUSY (a backend may also never fill), and all complete after wait.
    struct ratev_op nop = {.opcode = RATEV_NOP};
    int pushed = 0, r;
    while ((r = ratev_driver_push(d, &nop, NULL, 0)) == 0 && pushed < 4096) pushed++;
    CHECK("queue full gives EBUSY", r == -RATEV_EBUSY || pushed == 4096, 1);
    CHECK("queue holds its entries", pushed >= 8, 1);
    struct ratev_done done[16];
    for (int left = pushed; left > 0;) {
        ratev_driver_wait(d, 1);
        int got = ratev_driver_reap(d, done, 16);
        CHECK("all queued ops complete", got >= 0, 1);
        left -= got > 0 ? got : left;
    }
}

// The driver owns all data: input is copied at push, and nothing is freed before its
// completion is reaped.
static void owns_data(int64_t d) {
    char text[] = "abc";
    struct ratev_op write = {.user = 7, .opcode = RATEV_WRITE, .fd = pipe_fds[1], .offset = -1};
    CHECK("push write", ratev_driver_push(d, &write, (const uint8_t *)text, 3), 0);
    text[0] = 'X'; // after push: must not reach the pipe
    CHECK("take before reap", ratev_driver_take(d, 7, NULL, 0), -RATEV_EBUSY);
    CHECK("second op in the slot", ratev_driver_push(d, &write, (const uint8_t *)text, 3), -RATEV_EEXIST);
    ratev_driver_wait(d, 1);
    struct ratev_done done[4];
    CHECK("write completes", ratev_driver_reap(d, done, 4), 1);
    CHECK("take after reap", ratev_driver_take(d, 7, NULL, 0), 0);
    CHECK("take twice", ratev_driver_take(d, 7, NULL, 0), -RATEV_ENOENT);
    char got[4] = {0};
    CHECK("pipe has the bytes", t_read(pipe_fds[0], got, 3), 3);
    CHECK("bytes as pushed", memcmp(got, "abc", 3), 0);

    // An empty pipe's read stays in flight; cancel it, then the slot frees on take.
    struct call calls[2] = {
        {.op = {.opcode = RATEV_READ, .fd = pipe_fds[0], .len = 1, .offset = -1}},
        {.op = {.opcode = RATEV_CANCEL, .addr = 1}},
    };
    int32_t results[2], taken[2];
    run(d, calls, 2, results, taken);
    CHECK("cancelled read", results[0], -RATEV_ECANCELED);
    CHECK("cancel finds it", results[1], 0);
    CHECK("cancelled read frees on take", taken[0], 0);

    // A NOP with the user of a read in flight: its completion must not let take free
    // the read's buffer while the kernel still holds it. Both orders of push.
    struct ratev_op read = {.user = 5, .opcode = RATEV_READ, .fd = pipe_fds[0], .len = 1, .offset = -1};
    struct ratev_op nop = {.user = 5, .opcode = RATEV_NOP};
    struct ratev_op cancel = {.opcode = RATEV_CANCEL, .addr = 5};
    for (int nop_first = 0; nop_first < 2; nop_first++) {
        if (nop_first) CHECK("push nop", ratev_driver_push(d, &nop, NULL, 0), 0);
        CHECK("push read", ratev_driver_push(d, &read, NULL, 0), 0);
        if (!nop_first) CHECK("push nop", ratev_driver_push(d, &nop, NULL, 0), 0);
        ratev_driver_wait(d, 1);
        CHECK("only the nop completes", ratev_driver_reap(d, done, 4), 1);
        CHECK("nop's user", done[0].user, 5);
        CHECK("take after the nop", ratev_driver_take(d, 5, NULL, 0), -RATEV_EBUSY);
        CHECK("cancel the read by its user", ratev_driver_push(d, &cancel, NULL, 0), 0);
        for (int left = 2; left > 0;) {
            ratev_driver_wait(d, 1);
            int got = ratev_driver_reap(d, done, 4);
            for (int i = 0; i < got; i++) {
                if (done[i].user == 5) CHECK("read cancelled", done[i].result, -RATEV_ECANCELED);
                if (done[i].user == 0) CHECK("cancel finds the read", done[i].result, 0);
            }
            left -= got;
        }
        CHECK("take after the read", ratev_driver_take(d, 5, NULL, 0), 0);
    }
}

// Ops in flight together, pushed in order: UNWATCHED ones (user 0) beside a keyed op in
// slot 0 (generation 1, index 0). A READ reads the pipe. Each completion and each take must
// be its own row's: the UNWATCHED timeout, pushed first, must not hold the read's slot.
static void unwatched_beside_slot_zero(int64_t d) {
    static const struct {
        const char *name;
        struct ratev_op op;
        const void *in;
        size_t in_len;
        int32_t push, result, taken;
    } rows[] = {
        {"unwatched timeout", {.opcode = RATEV_TIMEOUT}, ONE_MS, sizeof ONE_MS, -RATEV_EINVAL, 0, 0},
        {"keyed read in slot 0", {.user = 1ull << 32, .opcode = RATEV_READ, .len = 8, .offset = -1}, NULL, 0, 0, 3, 3},
        {"unwatched nop", {.opcode = RATEV_NOP}, NULL, 0, 0, 0, -RATEV_ENOENT},
        {"keyed timeout in slot 1", {.user = 1ull << 32 | 1, .opcode = RATEV_TIMEOUT}, ONE_MS, sizeof ONE_MS, 0, -RATEV_ETIME, 0},
    };
    enum { N = sizeof rows / sizeof *rows };
    int left = 0;
    for (size_t i = 0; i < N; i++) {
        struct ratev_op op = rows[i].op;
        if (op.opcode == RATEV_READ) op.fd = pipe_fds[0];
        int r = ratev_driver_push(d, &op, rows[i].in, rows[i].in_len);
        CHECK(rows[i].name, r, rows[i].push);
        left += r == 0;
    }
    CHECK("feed the read", t_write(pipe_fds[1], "abc", 3), 3);
    int completed[N] = {0};
    char got[8] = {0};
    while (left > 0) {
        ratev_driver_wait(d, 1);
        struct ratev_done done[8];
        int n = ratev_driver_reap(d, done, 8);
        for (int k = 0; k < n; k++) {
            size_t i = 0;
            while (i < N && (rows[i].push != 0 || rows[i].op.user != done[k].user)) i++;
            CHECK("completion names a pushed row", i < N, 1);
            if (i == N) continue;
            completed[i]++;
            CHECK(rows[i].name, done[k].result, rows[i].result);
            CHECK(rows[i].name, ratev_driver_take(d, done[k].user, (uint8_t *)got, sizeof got), rows[i].taken);
        }
        left -= n;
    }
    for (size_t i = 0; i < N; i++) CHECK(rows[i].name, completed[i], rows[i].push == 0);
    CHECK("read gives its own bytes", memcmp(got, "abc", 3), 0);
}

static void tcp_round_trip(int64_t d) {
    int listener = ratev_tcp_listen(0x7f000001, 0, 16);
    int client = ratev_tcp_socket();
    CHECK("listen", listener >= 0, 1);
    CHECK("socket", client >= 0, 1);
    struct ratev_addr addr;
    CHECK("listener's address", ratev_local_addr(listener, &addr, sizeof addr), 0);
    CHECK("listener's port", addr.port, ratev_local_port(listener));

    struct call accept = {.op = {.opcode = RATEV_ACCEPT, .fd = listener}};
    int32_t results[4], taken[4];
    run(d, &accept, 1, results, taken);
    CHECK("accept with no connection", results[0], -RATEV_EAGAIN);

    // The kernel race this layout avoids (ISSUES.md, kernel 1): one waiter (user 9) is
    // cancelled while another waits, and the connection lands in the same submit.
    struct ratev_op first = {.user = 9, .opcode = RATEV_READABLE, .fd = listener};
    CHECK("push waiter", ratev_driver_push(d, &first, NULL, 0), 0);
    ratev_driver_wait(d, 0);
    struct ratev_op rest[3] = {
        {.user = 9, .opcode = RATEV_CANCEL, .addr = 9},
        {.user = 1, .opcode = RATEV_READABLE, .fd = listener},
        {.user = 2, .opcode = RATEV_CONNECT, .fd = client},
    };
    rest[0].user = 3;
    CHECK("push cancel", ratev_driver_push(d, &rest[0], NULL, 0), 0);
    CHECK("push second waiter", ratev_driver_push(d, &rest[1], NULL, 0), 0);
    CHECK("push connect", ratev_driver_push(d, &rest[2], (const uint8_t *)&addr, sizeof addr), 0);
    int32_t raced[10] = {0};
    for (int left = 4; left > 0;) {
        ratev_driver_wait(d, 1);
        struct ratev_done done[8];
        int got = ratev_driver_reap(d, done, 8);
        for (int i = 0; i < got; i++) {
            raced[done[i].user] = done[i].result;
            ratev_driver_take(d, done[i].user, NULL, 0);
        }
        left -= got;
    }
    CHECK("cancelled waiter", raced[9], -RATEV_ECANCELED);
    CHECK("other waiter wakes", raced[1] > 0, 1);
    CHECK("connect", raced[2], 0);
    CHECK("cancel finds the waiter", raced[3], 0);

    run(d, &accept, 1, results, taken);
    int server = results[0];
    CHECK("accept gives fd", server >= 0, 1);

    char got[8] = {0};
    struct call io[2] = {
        {.op = {.opcode = RATEV_SEND, .fd = client}, .in = "hello", .in_len = 5},
        {.op = {.opcode = RATEV_RECV, .fd = server, .len = sizeof got}, .out = got, .out_len = sizeof got},
    };
    run(d, io, 2, results, taken);
    CHECK("send", results[0], 5);
    CHECK("recv", results[1], 5);
    CHECK("recv's arrived bytes taken", taken[1], 5);
    CHECK("recv gives what was sent", memcmp(got, "hello", 5), 0);

    struct call closes[3] = {
        {.op = {.opcode = RATEV_CLOSE, .fd = server}},
        {.op = {.opcode = RATEV_CLOSE, .fd = client}},
        {.op = {.opcode = RATEV_CLOSE, .fd = listener}},
    };
    run(d, closes, 3, results, taken);
    for (int i = 0; i < 3; i++) CHECK("close", results[i], 0);
}

// A CLOSE cuts off the ops in flight on its fd: each completes with -ECANCELED, or with its
// own result if it finished first, on every backend (CONTRACT.md §10). An op that already
// completed completes once, and a CLOSE that fails cuts nothing: a CANCEL (user 3) pushed
// after it still finds the op. A completion the driver keeps for itself ([uring]: the cancel ahead of the CLOSE)
// fails `until`'s check.
static void close_cuts_off(int64_t d) {
    static const struct {
        const char *name;
        struct ratev_op op; // user 1, on a socket
        int ready;          // "hello" waits on the socket before the op starts
        int closes;         // the CLOSE (user 2) names the op's socket, or else fd 9999
        int32_t op_result, close_result;
    } rows[] = {
        {"recv cut off by close", {.user = 1, .opcode = RATEV_RECV, .len = 8}, 0, 1, -RATEV_ECANCELED, 0},
        {"readable cut off by close", {.user = 1, .opcode = RATEV_READABLE}, 0, 1, -RATEV_ECANCELED, 0},
        {"poll cut off by close", {.user = 1, .opcode = RATEV_POLL, .len = RATEV_POLL_READ | RATEV_POLL_PEER_HUP}, 0, 1, -RATEV_ECANCELED, 0},
        {"poll of the hang-up alone cut off by close", {.user = 1, .opcode = RATEV_POLL, .len = RATEV_POLL_PEER_HUP}, 0, 1, -RATEV_ECANCELED, 0},
        {"recv done before close", {.user = 1, .opcode = RATEV_RECV, .len = 8}, 1, 1, 5, 0},
        {"failed close cuts nothing", {.user = 1, .opcode = RATEV_RECV, .len = 8}, 0, 0, -RATEV_ECANCELED, -RATEV_EBADF},
        {"recvfrom cut off by close", {.user = 1, .opcode = RATEV_RECVFROM, .len = 8}, 0, 1, -RATEV_ECANCELED, 0},
        {"recvfrom done before close", {.user = 1, .opcode = RATEV_RECVFROM, .len = 8}, 1, 1, 5, 0},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int pair[2];
        CHECK("socket pair", t_socketpair(pair), 0);
        if (rows[i].ready) CHECK(rows[i].name, t_write(pair[1], "hello", 5), 5);
        struct ratev_op op = rows[i].op, close = {.user = 2, .opcode = RATEV_CLOSE, .fd = rows[i].closes ? pair[0] : 9999};
        struct ratev_op cancel = {.user = 3, .opcode = RATEV_CANCEL, .addr = 1};
        op.fd = pair[0];
        int32_t results[4] = {0, NOT_YET, NOT_YET, rows[i].closes ? 0 : NOT_YET};
        CHECK(rows[i].name, ratev_driver_push(d, &op, NULL, 0), 0);
        if (rows[i].ready) until(d, results, 1, 0, NULL, 0);
        else ratev_driver_wait(d, 0);
        CHECK(rows[i].name, ratev_driver_push(d, &close, NULL, 0), 0);
        // After a failed CLOSE, a CANCEL still finds the op (0, not -ENOENT).
        if (!rows[i].closes) CHECK(rows[i].name, ratev_driver_push(d, &cancel, NULL, 0), 0);
        until(d, results, 3, 0, NULL, 0);
        CHECK(rows[i].name, results[1], rows[i].op_result);
        CHECK(rows[i].name, results[2], rows[i].close_result);
        CHECK(rows[i].name, results[3], 0);
        if (!rows[i].closes) t_close(pair[0]);
        t_close(pair[1]);
    }
}

// A CLOSE cuts off the ops of its fd number, not those of a dup of it: they go on, to their own bytes or
// to a CANCEL (CONTRACT.md §10).
// But on Windows, closesocket itself cancels what is pending on the socket under any handle, all but the
// polls, which AFD has (CONTRACT.md §10): those rows end there with the close.
#ifdef _WIN32
#define OS_CUTS(opcode) ((opcode) == RATEV_RECV)
#else
#define OS_CUTS(opcode) 0
#endif
static void close_spares_dup(int64_t d) {
    static const struct {
        const char *name;
        struct ratev_op op; // on the dup, user 1; user 2 is the same op on the fd that is closed
        int cancelled;      // ended by a CANCEL (user 4), else by a byte
        int32_t result;
    } rows[] = {
        {"recv on a dup outlives close", {.opcode = RATEV_RECV, .len = 8}, 0, 1},
        {"recv on a dup, cancelled", {.opcode = RATEV_RECV, .len = 8}, 1, -RATEV_ECANCELED},
        {"readable on a dup outlives close", {.opcode = RATEV_READABLE}, 0, RATEV_POLL_READ},
        {"readable on a dup, cancelled", {.opcode = RATEV_READABLE}, 1, -RATEV_ECANCELED},
        {"poll on a dup outlives close", {.opcode = RATEV_POLL, .len = RATEV_POLL_READ}, 0, RATEV_POLL_READ},
        {"poll on a dup, cancelled", {.opcode = RATEV_POLL, .len = RATEV_POLL_READ}, 1, -RATEV_ECANCELED},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int pair[2];
        CHECK(rows[i].name, t_socketpair(pair), 0);
        int dup = t_dup(pair[0]);
        struct ratev_op kept = rows[i].op, cut = rows[i].op;
        kept.user = 1, kept.fd = dup;
        cut.user = 2, cut.fd = pair[0];
        struct ratev_op close = {.user = 3, .opcode = RATEV_CLOSE, .fd = pair[0]}, cancel = {.user = 4, .opcode = RATEV_CANCEL, .addr = 1};
        int os_cuts = OS_CUTS(rows[i].op.opcode);
        int32_t results[5] = {0, os_cuts ? NOT_YET : 0, NOT_YET, NOT_YET, 0};
        CHECK(rows[i].name, ratev_driver_push(d, &kept, NULL, 0), 0);
        CHECK(rows[i].name, ratev_driver_push(d, &cut, NULL, 0), 0);
        ratev_driver_wait(d, 0);
        CHECK(rows[i].name, ratev_driver_push(d, &close, NULL, 0), 0);
        until(d, results, 3, 0, NULL, 0);
        CHECK(rows[i].name, results[1], os_cuts ? -RATEV_ECANCELED : 0); // 0: not completed: `until` would have stored it
        CHECK(rows[i].name, results[2], -RATEV_ECANCELED);
        CHECK(rows[i].name, results[3], 0);
        if (os_cuts) {
            t_close(dup);
            t_close(pair[1]);
            continue;
        }
        ratev_driver_wait_min(d, 1, 0, 20000000);
        if (rows[i].cancelled) CHECK(rows[i].name, ratev_driver_push(d, &cancel, NULL, 0), 0);
        else CHECK(rows[i].name, t_write(pair[1], "h", 1), 1);
        results[1] = NOT_YET;
        results[4] = rows[i].cancelled ? NOT_YET : 0;
        until(d, results, 4, 0, NULL, 0);
        CHECK(rows[i].name, rows[i].op.opcode == RATEV_RECV || results[1] < 0 ? results[1] : results[1] & (int32_t)RATEV_POLL_READ, rows[i].result);
        CHECK(rows[i].name, results[4], 0);
        t_close(dup);
        t_close(pair[1]);
    }
}

// More ops wait on one fd than the queue holds, and as many on another: a CLOSE of the first cuts off
// each of its own, and one of the second the rest. Polls and receives by turns, on a driver of four entries.
static void close_cuts_many(void) {
    enum { MANY = 40 };
    int64_t d = ratev_driver_open(4);
    int first[2], second[2];
    CHECK("close cuts many", t_socketpair(first) | t_socketpair(second), 0);
    int32_t results[MANY + 3];
    for (int u = 1; u <= MANY; u++) {
        results[u] = 0;
        struct ratev_op op = {.user = (uint64_t)u, .opcode = u % 4 < 2 ? RATEV_RECV : RATEV_POLL, .fd = u % 2 ? first[0] : second[0], .len = 1};
        while (ratev_driver_push(d, &op, NULL, 0) == -RATEV_EBUSY) ratev_driver_wait(d, 0);
    }
    ratev_driver_wait(d, 0);
    for (int k = 0; k < 2; k++) {
        struct ratev_op close = {.user = (uint64_t)(MANY + 1 + k), .opcode = RATEV_CLOSE, .fd = k ? second[0] : first[0]};
        for (int u = 1; u <= MANY; u++) results[u] = u % 2 == !k ? NOT_YET : results[u];
        results[MANY + 1] = k ? 0 : NOT_YET, results[MANY + 2] = k ? NOT_YET : 0;
        CHECK("close cuts many", ratev_driver_push(d, &close, NULL, 0), 0);
        until(d, results, MANY + 2, 0, NULL, 0);
        for (int u = 1; u <= MANY; u++) CHECK("close cuts many", results[u], u % 2 == !k || k ? -RATEV_ECANCELED : 0);
        CHECK("close cuts many", results[MANY + 1 + k], 0);
        t_close(k ? second[1] : first[1]);
    }
    CHECK("close cuts many", ratev_driver_close(d), 0);
}

// An fd number that ratev_close freed and a new socket took: an op on the new socket waits
// and completes with its own bytes. [kqueue]: a cancel that emptied the old fd's list left
// its filter marked armed, and the close dropped the knote; the new op must register again.
// A one-second TIMEOUT (user 2) ends the wait if the op never wakes.
static void reused_fd(int64_t d) {
    int old[2], fresh[2];
    CHECK("socket pair", t_socketpair(old), 0);
    struct ratev_op recv = {.user = 1, .opcode = RATEV_RECV, .fd = old[0], .len = 8};
    struct ratev_op guard = {.user = 2, .opcode = RATEV_TIMEOUT};
    struct ratev_op cancels[2] = {{.user = 3, .opcode = RATEV_CANCEL, .addr = 1}, {.user = 4, .opcode = RATEV_CANCEL, .addr = 2}};
    CHECK("recv on the old socket", ratev_driver_push(d, &recv, NULL, 0), 0);
    ratev_driver_wait(d, 0);
    CHECK("cancel it", ratev_driver_push(d, &cancels[0], NULL, 0), 0);
    int32_t results[5] = {0, NOT_YET, 0, NOT_YET, 0};
    until(d, results, 3, 0, NULL, 0);
    CHECK("old recv cancelled", results[1], -RATEV_ECANCELED);
    int number = old[0];
    CHECK("ratev_close the old socket", ratev_close(old[0]), 0);
    t_close(old[1]);
    CHECK("socket pair", t_socketpair(fresh), 0);
    fresh[0] = t_renumber(fresh[0], number);
    CHECK("new socket", fresh[0] >= 0, 1);

    recv.fd = fresh[0];
    char got[8] = {0};
    CHECK("recv on the new socket", ratev_driver_push(d, &recv, NULL, 0), 0);
    CHECK("guard", ratev_driver_push(d, &guard, (const uint8_t *)ONE_S, sizeof ONE_S), 0);
    ratev_driver_wait(d, 0);
    CHECK("write to the new socket", t_write(fresh[1], "hello", 5), 5);
    for (int u = 1; u <= 4; u++) results[u] = u <= 2 ? NOT_YET : 0;
    until(d, results, 2, 1, got, sizeof got);
    for (int k = 0; k < 2; k++) CHECK("cancel what is left", ratev_driver_push(d, &cancels[k], NULL, 0), 0);
    results[3] = results[4] = NOT_YET;
    until(d, results, 4, 0, got, sizeof got);
    CHECK("recv on a reused number", results[1], 5);
    CHECK("recv gets the new socket's bytes", memcmp(got, "hello", 5), 0);
    t_close(fresh[0]);
    t_close(fresh[1]);
}

// A closed file that a dup keeps alive: a READABLE (user 1) waited on its number, and ended by a
// CLOSE, or by a CANCEL and then ratev_close. A new socket takes the number, and a READABLE on it
// must not complete for what then happens to the old file ([epoll] keeps that one's registration
// under the number), only for its own bytes.
static void stale_file(int64_t d) {
    static const struct {
        const char *name;
        int closes; // by CLOSE, which cuts the READABLE off; else CANCEL, then ratev_close
    } rows[] = {{"a dup outlives CLOSE", 1}, {"a dup outlives ratev_close", 0}};
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        int old[2], fresh[2];
        CHECK(name, t_socketpair(old), 0);
        int number = old[0], keep = t_dup(number);
        struct ratev_op readable = {.user = 1, .opcode = RATEV_READABLE, .fd = number};
        struct ratev_op end = {.user = 2, .opcode = rows[i].closes ? RATEV_CLOSE : RATEV_CANCEL, .fd = number, .addr = 1};
        CHECK(name, ratev_driver_push(d, &readable, NULL, 0), 0);
        ratev_driver_wait(d, 0);
        CHECK(name, ratev_driver_push(d, &end, NULL, 0), 0);
        int32_t results[3] = {0, NOT_YET, NOT_YET};
        until(d, results, 2, 0, NULL, 0);
        CHECK(name, results[1], -RATEV_ECANCELED);
        CHECK(name, results[2], 0);
        if (!rows[i].closes) CHECK(name, ratev_close(number), 0);
        CHECK(name, t_socketpair(fresh), 0);
        readable.fd = fresh[0] = t_renumber(fresh[0], number);
        CHECK(name, ratev_driver_push(d, &readable, NULL, 0), 0);
        ratev_driver_wait(d, 0);
        CHECK(name, t_write(old[1], "x", 1), 1);
        ratev_driver_wait_min(d, 1, 0, 50000000);
        struct ratev_done done;
        int early = ratev_driver_reap(d, &done, 1);
        CHECK(name, early, 0);
        CHECK(name, t_write(fresh[1], "x", 1), 1);
        results[1] = early ? 1 : NOT_YET;
        until(d, results, 1, 0, NULL, 0);
        CHECK(name, results[1] > 0, 1);
        int fds[4] = {keep, old[1], fresh[0], fresh[1]};
        for (int k = 0; k < 4; k++) t_close(fds[k]);
    }
}

// Portable addresses: loopback for each IP family, a temp path for Unix.
static struct ratev_addr address(uint16_t family, const char *tag) {
    struct ratev_addr a = {.family = family};
    static const uint8_t V4[4] = {127, 0, 0, 1}, V6[16] = {[15] = 1};
    if (family == RATEV_AF_INET) memcpy(a.bytes, V4, 4);
    if (family == RATEV_AF_INET6) memcpy(a.bytes, V6, 16);
    if (family == RATEV_AF_UNIX) {
        t_path((char *)a.bytes, sizeof a.bytes, tag);
        a.len = (uint32_t)strlen((const char *)a.bytes);
        t_unlink((const char *)a.bytes);
    }
    return a;
}

static int same_addr(const struct ratev_addr *a, const struct ratev_addr *b) {
    return a->family == b->family && a->port == b->port && a->len == b->len && memcmp(a->bytes, b->bytes, sizeof a->bytes) == 0;
}

// Whether a family is missing on this machine (no ::1, say): its rows are skipped, loudly.
static int missing(const char *name, int r) {
    if (r != -RATEV_EADDRNOTAVAIL && r != -RATEV_EAFNOSUPPORT) return 0;
    fprintf(stderr, "skip %s: %d\n", name, r);
    return 1;
}

// A datagram's bytes followed by its destination, as SENDTO takes them.
static size_t datagram(uint8_t *out, const char *bytes, size_t n, const struct ratev_addr *to) {
    memcpy(out, bytes, n);
    memcpy(out + n, to, sizeof *to);
    return n + sizeof *to;
}

// SENDTO on a connected datagram socket is the backend's (CONTRACT.md §8): the BSDs
// refuse it, Linux and Windows send to the address given.
#if defined(__APPLE__) || defined(__FreeBSD__)
#define CONNECTED_SENDTO(sent) (-RATEV_EISCONN)
#else
#define CONNECTED_SENDTO(sent) (sent)
#endif

// Datagram sockets of each family: two bound sockets, `a` sending to `b`. The rows run in
// order on each family: datagram boundaries, a zero-length datagram, truncation, the
// sender's address, a connected socket's SEND and SENDTO, and a RECVFROM cancelled with nothing to
// receive. Windows has no Unix datagrams: binding one gives -EAFNOSUPPORT.
static void datagrams(int64_t d) {
    static const struct {
        const char *name;
        uint16_t family;
        int windows; // what binding gives on Windows: 0 (a socket) or an error
    } families[] = {
        {"udp", RATEV_AF_INET, 0},
        {"udp6", RATEV_AF_INET6, 0},
        {"unix datagram", RATEV_AF_UNIX, -RATEV_EAFNOSUPPORT},
    };
    enum to { TO_B, CONNECTED, RECV_B, DGRAM_B, LENT_DGRAM_B, PLAIN_B };
    static const struct {
        const char *name;
        enum to to;       // TO_B: SENDTO a→b; CONNECTED: SEND on a, connected to b; RECV_B: RECVFROM on b;
                          // DGRAM_B: RECV_DGRAM on b, which names no sender; LENT_DGRAM_B: the same
                          // into a lent buffer, its flags from take_buf_msg; PLAIN_B: RECV on b,
                          // which reports nothing
        const char *bytes; // what a sends
        size_t len;       // the bytes sent, or RECVFROM's len
        int32_t result;   // the op's result, and take's
        uint32_t flags;   // RECVFROM's or RECV_DGRAM's msg flags
    } rows[] = {
        {"first of two datagrams", TO_B, "hello", 5, 5, 0},
        {"second of two datagrams", TO_B, "abc", 3, 3, 0},
        {"a datagram's boundary: the first alone", RECV_B, "hello", 16, 5, 0},
        {"a datagram's boundary: then the second", RECV_B, "abc", 16, 3, 0},
        {"zero-length datagram", TO_B, "", 0, 0, 0},
        {"zero-length datagram arrives", RECV_B, "", 16, 0, 0},
        {"long datagram", TO_B, "0123456789", 10, 10, 0},
        {"truncated: its head, flagged", RECV_B, "0123", 4, 4, RATEV_MSG_TRUNC},
        {"send on a connected socket", CONNECTED, "ping", 4, 4, 0},
        {"its datagram arrives", RECV_B, "ping", 16, 4, 0},
        {"sendto on a connected socket", TO_B, "pong", 4, CONNECTED_SENDTO(4), 0},
        {"sendto's datagram arrives", RECV_B, "pong", 16, CONNECTED_SENDTO(4), 0},
        {"send for recv_dgram", CONNECTED, "hello world", 11, 11, 0},
        {"recv_dgram: a whole datagram", DGRAM_B, "hello world", 16, 11, 0},
        {"send a long one", CONNECTED, "0123456789", 10, 10, 0},
        {"recv_dgram: cut, and flagged", DGRAM_B, "0123", 4, 4, RATEV_MSG_TRUNC},
        {"send an empty one", CONNECTED, "", 0, 0, 0},
        {"recv_dgram: zero-length", DGRAM_B, "", 16, 0, 0},
        {"send for a lent recv_dgram", CONNECTED, "hello world", 11, 11, 0},
        {"lent recv_dgram: a whole datagram", LENT_DGRAM_B, "hello world", 16, 11, 0},
        {"send a long one to a lent buffer", CONNECTED, "0123456789", 10, 10, 0},
        {"lent recv_dgram: cut, and take_buf_msg flags it", LENT_DGRAM_B, "0123", 4, 4, RATEV_MSG_TRUNC},
        // The datagram is there before the RECV starts: [iocp] one cut at once.
        {"send a long one for recv", CONNECTED, "0123456789", 10, 10, 0},
        {"recv: cut, silently", PLAIN_B, "0123", 4, 4, UINT32_MAX},
        {"send another for recv", CONNECTED, "hello world", 11, 11, 0},
        {"recv: a whole datagram", PLAIN_B, "hello world", 16, 11, UINT32_MAX},
    };
    for (size_t f = 0; f < sizeof families / sizeof *families; f++) {
        struct ratev_addr at[2] = {address(families[f].family, "dgram-a"), address(families[f].family, "dgram-b")};
        int fds[2];
        for (int k = 0; k < 2; k++) fds[k] = ratev_bind_datagram(&at[k], sizeof at[k]);
#ifdef _WIN32
        CHECK(families[f].name, fds[0] < 0 ? fds[0] : 0, families[f].windows);
        if (families[f].windows) continue;
#endif
        if (missing(families[f].name, fds[0])) continue;
        CHECK(families[f].name, fds[0] >= 0 && fds[1] >= 0, 1);
        for (int k = 0; k < 2; k++) CHECK("bound address", ratev_local_addr(fds[k], &at[k], sizeof at[k]), 0);
        for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
            int receives = rows[i].to != TO_B && rows[i].to != CONNECTED;
            if (receives && rows[i].result < 0) continue; // nothing was sent
            uint8_t in[256], out[32] = {0};
            struct ratev_msg msg;
            memset(&msg, 0xff, sizeof msg);
            struct call call = {.op = {.fd = fds[receives]}, .out = out, .out_len = sizeof out, .msg = &msg, .lent = rows[i].to == LENT_DGRAM_B};
            if (receives) {
                call.op.opcode = rows[i].to == RECV_B ? RATEV_RECVFROM : rows[i].to == PLAIN_B ? RATEV_RECV : RATEV_RECV_DGRAM;
                call.op.len = rows[i].len;
            } else if (rows[i].to == TO_B) {
                call.op.opcode = RATEV_SENDTO;
                call.in = in;
                call.in_len = datagram(in, rows[i].bytes, rows[i].len, &at[1]);
            } else {
                // Rows after this one run on a connected socket.
                CHECK("connect a datagram socket", ratev_connect_datagram(fds[0], &at[1], sizeof at[1]), 0);
                call.op.opcode = RATEV_SEND;
                call.in = rows[i].bytes;
                call.in_len = rows[i].len;
            }
            int32_t result = 1 << 30, taken = 1 << 30;
            run(d, &call, 1, &result, &taken);
            char name[96];
            snprintf(name, sizeof name, "%s, %s", families[f].name, rows[i].name);
            CHECK(name, result, rows[i].result);
            CHECK(name, taken, receives ? rows[i].result : 0);
            // take_msg writes a msg for a RECVFROM or RECV_DGRAM only.
            CHECK(name, msg.flags, receives ? rows[i].flags : UINT32_MAX);
            if (!receives) continue;
            CHECK(name, memcmp(out, rows[i].bytes, strlen(rows[i].bytes)), 0);
            CHECK(name, out[strlen(rows[i].bytes)], 0);
            if (rows[i].to == RECV_B) CHECK("the sender's address", same_addr(&msg.from, &at[0]), 1);
            else if (rows[i].to != PLAIN_B) CHECK("recv_dgram names no sender", msg.from.family, RATEV_AF_NONE);
        }
        // Nothing to receive: the RECVFROM waits until cancelled, then gives no sender.
        struct ratev_msg msg;
        struct call cancel[2] = {
            {.op = {.opcode = RATEV_RECVFROM, .fd = fds[1], .len = 8}, .msg = &msg},
            {.op = {.opcode = RATEV_CANCEL, .addr = 1}},
        };
        int32_t results[2], taken[2];
        run(d, cancel, 2, results, taken);
        CHECK("cancelled recvfrom", results[0], -RATEV_ECANCELED);
        CHECK("cancel finds the recvfrom", results[1], 0);
        CHECK("a cancelled recvfrom names no sender", msg.from.family, RATEV_AF_NONE);
        for (int k = 0; k < 2; k++) CHECK("close a datagram socket", ratev_close(fds[k]), 0);
        for (int k = 0; k < 2; k++) if (at[k].family == RATEV_AF_UNIX) t_unlink((const char *)at[k].bytes);
    }
}

// What each OS can do with a datagram's metadata (CONTRACT.md §8, "Datagram metadata"): GSO
// and GRO on Linux alone; the TOS and the local address everywhere but Windows, whose SENDMSG
// and RECVMSG carry none. A send the OS can't make is refused at push.
#ifdef __linux__
#define GSO(ok) (ok)
#else
#define GSO(ok) (-RATEV_EOPNOTSUPP)
#endif
#ifdef _WIN32
#define META(ok) (-RATEV_EOPNOTSUPP)
#else
#define META(ok) (ok)
#endif
// FreeBSD takes an IPv4 source address only on a socket bound to the wildcard address; these are
// bound to loopback, so its op fails (ip(4), IP_SENDSRCADDR).
#ifdef __FreeBSD__
#define SOURCE4(ok) (-RATEV_EINVAL)
#else
#define SOURCE4(ok) (ok)
#endif

// The data of a send of `len` bytes with `meta`, into `in`: of a SENDMSG, or with `zc` of a SENDMSG_ZC of
// them as two pieces of a new lent buffer, *id. Gives data_len.
static size_t sends(int64_t d, int zc, const char *bytes, size_t len, const struct ratev_dgram *meta, uint8_t *in, uint64_t *id) {
    size_t n = len;
    uint8_t *ptr;
    if (zc) {
        CHECK("sendmsg_zc's buffer", ratev_buf_alloc(d, len, id, &ptr), 0);
        memcpy(ptr, bytes, len);
        struct ratev_piece pieces[2] = {{*id, 0, len / 3}, {*id, len / 3, len - len / 3}};
        memcpy(in, pieces, n = sizeof pieces);
    } else {
        memcpy(in, bytes, len);
    }
    memcpy(in + n, meta, sizeof *meta);
    return n + sizeof *meta;
}

// SENDMSG and RECVMSG on UDP and UDP over IPv6: two bound sockets, `a` sending to `b`. The rows
// run in order on each family: options set on b, sends with their metadata and what b's
// RECVMSG gets of each, GSO without GRO and with it, truncation, a connected socket. Then
// four receives and four sends in one wait, and a RECVMSG cancelled with nothing to receive. With `zc`,
// every send is a SENDMSG_ZC of its bytes in two pieces; 2: which can't be pinned, so they go as a copy.
static void datagram_meta(int64_t d, int zc) {
    enum act { OPT, SEND, RECV, CONNECT };
    static const struct {
        const char *name;
        enum act act;
        uint32_t option;   // OPT: the option set to 1 on b
        const char *bytes; // SEND: what a sends; RECV: what b gets
        size_t len;        // SEND: its length; RECV: the op's len
        uint32_t segment;  // SEND: the GSO segment; RECV: the GRO segment b gets
        uint32_t tos;      // SEND: the TOS sent; RECV: the TOS b gets, with RATEV_OPT_RECV_TOS on
        int source;        // SEND: from a's own address
        int32_t result;    // OPT: set_option's; SEND: push's if negative, else the op's; RECV: the
                           // op's, the row skipped if negative (nothing was sent)
        uint32_t flags;    // RECV: the dgram's flags
    } rows[] = {
        {"recv_tos on", OPT, RATEV_OPT_RECV_TOS, NULL, 0, 0, 0, 0, META(0), 0},
        {"pktinfo on", OPT, RATEV_OPT_PKTINFO, NULL, 0, 0, 0, 0, META(0), 0},
        {"a plain datagram", SEND, 0, "hello", 5, 0, 0, 0, 5, 0},
        {"arrives with its sender and local address", RECV, 0, "hello", 64, 0, 0, 0, 5, 0},
        {"a datagram with ECT(0)", SEND, 0, "ecn", 3, 0, 2, 0, META(3), 0},
        {"arrives with its TOS", RECV, 0, "ecn", 64, 0, 2, 0, META(3), 0},
        {"a datagram from a source address", SEND, 0, "src", 3, 0, 0, 1, META(3), 0},
        {"arrives from it", RECV, 0, "src", 64, 0, 0, 0, META(3), 0},
        {"one datagram, within its segment", SEND, 0, "whole", 5, 8, 0, 0, 5, 0},
        {"arrives whole", RECV, 0, "whole", 64, 0, 0, 0, 5, 0},
        {"GSO: four datagrams in one send", SEND, 0, "aaaabbbbccccdd", 14, 4, 0, 0, GSO(14), 0},
        {"without GRO: the first alone", RECV, 0, "aaaa", 64, 0, 0, 0, GSO(4), 0},
        {"the second", RECV, 0, "bbbb", 64, 0, 0, 0, GSO(4), 0},
        {"the third", RECV, 0, "cccc", 64, 0, 0, 0, GSO(4), 0},
        {"the short last", RECV, 0, "dd", 64, 0, 0, 0, GSO(2), 0},
        {"gro on", OPT, RATEV_OPT_GRO, NULL, 0, 0, 0, 0, GSO(0), 0},
        {"GSO again", SEND, 0, "aaaabbbbccccdd", 14, 4, 0, 0, GSO(14), 0},
        {"with GRO: one buffer and its segment", RECV, 0, "aaaabbbbccccdd", 64, 4, 0, 0, GSO(14), 0},
        {"a long datagram", SEND, 0, "0123456789", 10, 0, 0, 0, 10, 0},
        {"cut, and flagged", RECV, 0, "0123", 4, 0, 0, 0, 4, RATEV_MSG_TRUNC},
        {"connect a to b", CONNECT, 0, NULL, 0, 0, 0, 0, 0, 0},
        {"to the connected peer, named by none", SEND, 0, "peer", 4, 0, 0, 0, 4, 0},
        {"arrives", RECV, 0, "peer", 64, 0, 0, 0, 4, 0},
    };
    static const struct {
        const char *name;
        uint16_t family;
    } families[] = {{"udp", RATEV_AF_INET}, {"udp6", RATEV_AF_INET6}};
    static const uint8_t ZERO[RATEV_PATH_MAX];
    const uint32_t SENDS = zc ? RATEV_SENDMSG_ZC : RATEV_SENDMSG;
    static uint8_t in[70000 + sizeof(struct ratev_dgram)];
    for (size_t f = 0; f < sizeof families / sizeof *families; f++) {
        struct ratev_addr at[2] = {address(families[f].family, NULL), address(families[f].family, NULL)};
        int fds[2];
        for (int k = 0; k < 2; k++) fds[k] = ratev_bind_datagram(&at[k], sizeof at[k]);
        if (missing(families[f].name, fds[0])) continue;
        for (int k = 0; k < 2; k++) CHECK("bound address", ratev_local_addr(fds[k], &at[k], sizeof at[k]), 0);
        int on[RATEV_OPT_SNDBUF + 1] = {0}, connected = 0, sent = 0;
        for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
            char name[96];
            snprintf(name, sizeof name, "%s, %s", families[f].name, rows[i].name);
            int receives = rows[i].act == RECV;
            if (rows[i].act == OPT) {
                int r = ratev_set_option(fds[1], rows[i].option, 1);
                CHECK(name, r, rows[i].result);
                on[rows[i].option] = r == 0;
                continue;
            }
            if (rows[i].act == CONNECT) {
                CHECK(name, ratev_connect_datagram(fds[0], &at[1], sizeof at[1]), 0);
                connected = 1;
                continue;
            }
            // A receive waits for what its send sent: none if that send failed (and was reported).
            if (receives && (rows[i].result < 0 || !sent)) continue;
            uint8_t out[64] = {0};
            uint64_t id = 0;
            struct ratev_msg sent_msg;
            struct ratev_dgram meta = {.peer = at[1], .segment = rows[i].segment, .tos = rows[i].tos}, got;
            if (connected) meta.peer.family = RATEV_AF_NONE;
            if (rows[i].source) meta.local = at[0];
            size_t in_len = receives ? 0 : sends(d, zc, rows[i].bytes, rows[i].len, &meta, in, &id);
            memset(&got, 0xff, sizeof got);
            struct call call = {.op = {.fd = fds[receives], .opcode = receives ? RATEV_RECVMSG : SENDS, .len = rows[i].len},
                                .in = receives ? NULL : in, .in_len = in_len,
                                .out = out, .out_len = sizeof out, .dgram = receives ? &got : NULL, .msg = &sent_msg};
            if (!receives && rows[i].result < 0) {
                struct ratev_op op = {.user = 1, .opcode = SENDS, .fd = fds[0]};
                CHECK(name, ratev_driver_push(d, &op, call.in, call.in_len), rows[i].result);
                if (zc) CHECK(name, ratev_buf_free(d, id), 0);
                continue;
            }
            int32_t result = 1 << 30, taken = 1 << 30;
            run(d, &call, 1, &result, &taken);
            CHECK(name, result, rows[i].source && families[f].family == RATEV_AF_INET ? SOURCE4(rows[i].result) : rows[i].result);
            sent = !receives ? result >= 0 : sent;
            if (!receives && zc) CHECK(name, taken || (result >= 0 && zc == 2 && sent_msg.flags != RATEV_MSG_COPIED) || (sent_msg.flags & ~RATEV_MSG_COPIED) || sent_msg.from.family || ratev_buf_free(d, id), 0);
            if (!receives) continue;
            CHECK(name, taken, rows[i].result);
            CHECK(name, memcmp(out, rows[i].bytes, strlen(rows[i].bytes)), 0);
            CHECK(name, got.flags, rows[i].flags);
            CHECK(name, got.segment, rows[i].segment);
            CHECK(name, same_addr(&got.peer, &at[0]), 1);
            CHECK(name, got.tos, on[RATEV_OPT_RECV_TOS] ? rows[i].tos : 0);
            // The local address: b's own (with no port), and on Linux the interface it came in on.
            CHECK(name, got.local.family, on[RATEV_OPT_PKTINFO] ? families[f].family : RATEV_AF_NONE);
            CHECK(name, memcmp(got.local.bytes, on[RATEV_OPT_PKTINFO] ? at[1].bytes : ZERO, sizeof ZERO), 0);
#ifdef __linux__
            CHECK(name, got.ifindex != 0, 1);
#endif
        }
        // Four receives, then four sends, pushed together: the receives wait, then each gets one
        // datagram, whole ([epoll] one recvmmsg once the socket is readable, one sendmmsg).
        enum { N = 4 }; // 2N fill the driver's queue of 8
        struct call calls[2 * N];
        uint8_t ins[N][2 * sizeof(struct ratev_piece) + sizeof(struct ratev_dgram)], outs[N][8];
        uint64_t ids[N] = {0};
        // a is connected to b by now: named none, as the BSDs refuse a named peer (-EISCONN).
        struct ratev_dgram metas[N], meta = {.peer = {.family = RATEV_AF_NONE}};
        int32_t results[2 * N], taken[2 * N];
        for (int k = 0; k < N; k++) {
            size_t in_len = sends(d, zc, (const char[]){'d', 'g', (char)('0' + k), '!'}, 4, &meta, ins[k], &ids[k]);
            calls[k] = (struct call){.op = {.opcode = RATEV_RECVMSG, .fd = fds[1], .len = 8}, .out = outs[k], .out_len = 8, .dgram = &metas[k]};
            calls[N + k] = (struct call){.op = {.opcode = SENDS, .fd = fds[0]}, .in = ins[k], .in_len = in_len};
        }
        run(d, calls, 2 * N, results, taken);
        unsigned seen = 0;
        for (int k = 0; k < N; k++) {
            CHECK("a batch of sends", results[N + k], 4);
            CHECK("a batch of receives", results[k], 4);
            CHECK("a batch of receives", memcmp(outs[k], "dg", 2) == 0 && outs[k][3] == '!' && outs[k][2] >= '0' && outs[k][2] < '0' + N, 1);
            CHECK("a batch of receives: the sender", same_addr(&metas[k].peer, &at[0]), 1);
            seen |= 1u << (outs[k][2] - '0');
        }
        CHECK("a batch of receives: each once", seen, (1u << N) - 1);
        for (int k = 0; k < N && zc; k++) CHECK("a batch of sends: its buffers", ratev_buf_free(d, ids[k]), 0);
        // Nothing to receive: the RECVMSG waits until cancelled, then gives no metadata.
        struct ratev_dgram none;
        memset(&none, 0xff, sizeof none);
        struct call cancel[2] = {
            {.op = {.opcode = RATEV_RECVMSG, .fd = fds[1], .len = 8}, .dgram = &none},
            {.op = {.opcode = RATEV_CANCEL, .addr = 1}},
        };
        run(d, cancel, 2, results, taken);
        CHECK("cancelled recvmsg", results[0], -RATEV_ECANCELED);
        CHECK("cancelled recvmsg: all zero", memcmp(&none, &(struct ratev_dgram){0}, sizeof none), 0);
        for (int k = 0; k < 2; k++) CHECK("close a datagram socket", ratev_close(fds[k]), 0);
    }
    // Refused: at push, before any socket; options on what can't take them.
    static const char big[70000];
    uint64_t id = 0;
    static const struct {
        const char *name;
        struct ratev_dgram meta;
        size_t payload;
        int want;
    } bad[] = {
        {"sendmsg to an unknown family", {.peer = {.family = 99}}, 3, -RATEV_EAFNOSUPPORT},
        {"sendmsg from a Unix address", {.peer = {.family = RATEV_AF_INET}, .local = {.family = RATEV_AF_UNIX}}, 3, META(-RATEV_EINVAL)},
        {"sendmsg with a TOS above a byte", {.peer = {.family = RATEV_AF_INET}, .tos = 256}, 3, META(-RATEV_EINVAL)},
        {"sendmsg with a GSO segment above 65535", {.peer = {.family = RATEV_AF_INET}, .segment = 65536}, 70000, GSO(-RATEV_EINVAL)},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        size_t in_len = sends(d, zc, big, bad[i].payload, &bad[i].meta, in, &id);
        struct ratev_op op = {.user = 1, .opcode = SENDS, .fd = pipe_fds[1]};
        CHECK(bad[i].name, ratev_driver_push(d, &op, in, in_len), bad[i].want);
        if (zc) CHECK(bad[i].name, ratev_buf_free(d, id), 0);
    }
    struct ratev_op op = {.user = 1, .opcode = SENDS, .fd = pipe_fds[1]};
    CHECK("sendmsg with no room for its metadata", ratev_driver_push(d, &op, in, sizeof(struct ratev_dgram) - 1), -RATEV_EINVAL);
    if (zc) CHECK("sendmsg_zc of no piece", ratev_driver_push(d, &op, in, sizeof(struct ratev_dgram)), -RATEV_EINVAL);
    op = (struct ratev_op){.user = 1, .opcode = RATEV_RECVMSG, .len = RATEV_MAX_DATAGRAM_MSG + 1};
    CHECK("recvmsg too large", ratev_driver_push(d, &op, NULL, 0), -RATEV_EINVAL);
    CHECK("no option 0", ratev_set_option(pipe_fds[1], 0, 1), -RATEV_EINVAL);
    CHECK("no option past the last", ratev_set_option(pipe_fds[1], RATEV_OPT_INCOMING_CPU + 1, 1), -RATEV_EINVAL);
    CHECK("an option on a pipe", ratev_set_option(pipe_fds[1], RATEV_OPT_RCVBUF, 1 << 16), -RATEV_ENOTSOCK);
}

// ACCEPT once the listener is readable, as CONTRACT.md §8 asks: ACCEPT never waits, and a
// client's CONNECT can end before the listener holds the connection (FreeBSD's loopback
// hands the client's last ACK to the listener later, so an ACCEPT at once gave -EAGAIN).
static int accepted(int64_t d, int listener) {
    struct call steps[2] = {{.op = {.opcode = RATEV_READABLE, .fd = listener}}, {.op = {.opcode = RATEV_ACCEPT, .fd = listener}}};
    int32_t results[1], taken[1];
    for (int k = 0; k < 2; k++) run(d, &steps[k], 1, results, taken);
    return results[0];
}

// Several ACCEPTs in one wait, as CONTRACT.md §8 advises a busy listener: each connection goes to one of
// them, and those left over say -EAGAIN at once.
static void accepts_together(int64_t d) {
    enum { CLIENTS = 3, ACCEPTS = 4 };
    struct ratev_addr at = address(RATEV_AF_INET, NULL);
    int listener = ratev_listen(&at, sizeof at, 16), clients[CLIENTS], fds[CLIENTS], n = 0;
    CHECK("accepts together: address", ratev_local_addr(listener, &at, sizeof at), 0);
    struct call calls[ACCEPTS];
    int32_t results[ACCEPTS], taken[ACCEPTS];
    for (int i = 0; i < CLIENTS; i++) {
        clients[i] = ratev_socket(RATEV_AF_INET);
        calls[i] = (struct call){.op = {.opcode = RATEV_CONNECT, .fd = clients[i]}, .in = &at, .in_len = sizeof at};
    }
    run(d, calls, CLIENTS, results, taken);
    for (int i = 0; i < CLIENTS; i++) CHECK("accepts together: connect", results[i], 0);
    // More rounds than one only where a connection reaches the listener late (accepted's comment).
    while (n < CLIENTS) {
        calls[0] = (struct call){.op = {.opcode = RATEV_READABLE, .fd = listener}};
        run(d, calls, 1, results, taken);
        for (int i = 0; i < ACCEPTS; i++) calls[i] = (struct call){.op = {.opcode = RATEV_ACCEPT, .fd = listener}};
        run(d, calls, ACCEPTS, results, taken);
        int before = n;
        for (int i = 0; i < ACCEPTS; i++) {
            CHECK("accepts together: a connection or none", (results[i] >= 0 && n < CLIENTS) || results[i] == -RATEV_EAGAIN, 1);
            if (results[i] >= 0 && n < CLIENTS) fds[n++] = results[i];
        }
        CHECK("accepts together: one at least", n > before, 1);
        if (n == before) break;
    }
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < i; j++) CHECK("accepts together: each its own", fds[i] != fds[j], 1);
        CHECK("accepts together: close", ratev_close(fds[i]), 0);
    }
    for (int i = 0; i < CLIENTS; i++) CHECK("accepts together: close", ratev_close(clients[i]), 0);
    CHECK("accepts together: close", ratev_close(listener), 0);
}

// Stream sockets of each family: listen, CONNECT, ACCEPT, a round trip, and the addresses.
static void streams(int64_t d) {
    static const struct {
        const char *name;
        uint16_t family;
    } families[] = {{"tcp", RATEV_AF_INET}, {"tcp6", RATEV_AF_INET6}, {"unix stream", RATEV_AF_UNIX}};
    for (size_t f = 0; f < sizeof families / sizeof *families; f++) {
        const char *name = families[f].name;
        struct ratev_addr at = address(families[f].family, "stream");
        int listener = ratev_listen(&at, sizeof at, 16);
        if (missing(name, listener)) continue;
        CHECK(name, listener >= 0, 1);
        CHECK(name, ratev_local_addr(listener, &at, sizeof at), 0);
        CHECK(name, at.family, families[f].family);
        int client = ratev_socket(families[f].family);
        CHECK(name, client >= 0, 1);
        struct call connect = {.op = {.opcode = RATEV_CONNECT, .fd = client}, .in = &at, .in_len = sizeof at};
        int32_t results[2], taken[2];
        run(d, &connect, 1, results, taken);
        CHECK(name, results[0], 0);
        int server = accepted(d, listener);
        CHECK(name, server >= 0, 1);
        char got[8] = {0};
        struct call io[2] = {
            {.op = {.opcode = RATEV_SEND, .fd = client}, .in = "hello", .in_len = 5},
            {.op = {.opcode = RATEV_RECV, .fd = server, .len = sizeof got}, .out = got, .out_len = sizeof got},
        };
        run(d, io, 2, results, taken);
        CHECK(name, results[1], 5);
        CHECK(name, memcmp(got, "hello", 5), 0);
        int fds[3] = {server, client, listener};
        for (int k = 0; k < 3; k++) CHECK(name, ratev_close(fds[k]), 0);
        if (at.family == RATEV_AF_UNIX) t_unlink((const char *)at.bytes);
    }
}

// SHUTDOWN (2.7) on one end of a socket pair and of a TCP connection, with a RECV in flight there:
// after the write half a SEND there fails and the peer reads its end, but the peer still sends and
// that RECV gets it; after the read half the RECV ends, and a SEND still arrives. [iocp]: a RECV in
// flight under the read half is the backend's (CONTRACT.md §8), so none is. Then fds with no
// connection to end.
#ifdef _WIN32
#define READ_HALF_ENDS_RECV 0
#else
#define READ_HALF_ENDS_RECV 1
#endif
static void half_close(int64_t d) {
    static const struct {
        const char *name;
        uint64_t halves;
        int32_t recv, send, peer; // the RECV in flight; then a SEND of 5 bytes there; then the peer's RECV
    } rows[] = {
        {"shutdown of the write half", RATEV_SHUT_WRITE, 2, -RATEV_EPIPE, 0},
        {"shutdown of the read half", RATEV_SHUT_READ, 0, 5, 5},
        {"shutdown of both halves", RATEV_SHUT_READ | RATEV_SHUT_WRITE, 0, -RATEV_EPIPE, 0},
    };
    int listener = ratev_tcp_listen(0x7f000001, 0, 4);
    struct ratev_addr at;
    CHECK("shutdown's listener", ratev_local_addr(listener, &at, sizeof at), 0);
    int32_t result, taken;
    for (size_t i = 0; i < 2 * (sizeof rows / sizeof *rows); i++) {
        size_t k = i / 2;
        const char *name = rows[k].name;
        int ends[2];
        if (i % 2) {
            struct call connect = {.op = {.opcode = RATEV_CONNECT, .fd = ends[0] = ratev_tcp_socket()}, .in = &at, .in_len = sizeof at};
            run(d, &connect, 1, &result, &taken);
            CHECK(name, result, 0);
            ends[1] = accepted(d, listener);
        } else {
            CHECK(name, t_socketpair(ends), 0);
        }
        int reads = !(rows[k].halves & RATEV_SHUT_READ), recv = reads || READ_HALF_ENDS_RECV;
        struct ratev_op ops[2] = {
            {.user = 1, .opcode = RATEV_RECV, .fd = ends[0], .len = 8},
            {.user = 2, .opcode = RATEV_SHUTDOWN, .fd = ends[0], .len = rows[k].halves},
        };
        int32_t results[3] = {0, recv ? NOT_YET : rows[k].recv, NOT_YET};
        char got[8] = {0};
        if (recv) CHECK(name, ratev_driver_push(d, &ops[0], NULL, 0), 0);
        ratev_driver_wait(d, 0);
        CHECK(name, ratev_driver_push(d, &ops[1], NULL, 0), 0);
        // The write half leaves the RECV waiting, for what the peer sends now.
        until(d, results, 2, reads, got, sizeof got);
        CHECK(name, results[2], 0);
        if (reads) CHECK(name, t_write(ends[1], "hi", 2), 2);
        until(d, results, 2, 0, got, sizeof got);
        CHECK(name, results[1], rows[k].recv);
        CHECK(name, memcmp(got, reads ? "hi" : "", 2 * (size_t)reads), 0);
        struct call after[2] = {
            {.op = {.opcode = RATEV_SEND, .fd = ends[0]}, .in = "hello", .in_len = 5},
            {.op = {.opcode = RATEV_RECV, .fd = ends[1], .len = sizeof got}, .out = got, .out_len = sizeof got},
        };
        run(d, &after[0], 1, &result, &taken);
        CHECK(name, result, rows[k].send);
        run(d, &after[1], 1, &result, &taken);
        CHECK(name, result, rows[k].peer);
        for (int e = 0; e < 2; e++) CHECK(name, ratev_close(ends[e]), 0);
    }
    const struct {
        const char *name;
        int fd;
        int32_t want;
    } none[] = {{"shutdown of an unconnected socket", ratev_tcp_socket(), -RATEV_ENOTCONN}, {"shutdown of a pipe", pipe_fds[0], -RATEV_ENOTSOCK}};
    for (size_t i = 0; i < 2; i++) {
        struct call shut = {.op = {.opcode = RATEV_SHUTDOWN, .fd = none[i].fd, .len = RATEV_SHUT_WRITE}};
        run(d, &shut, 1, &result, &taken);
        CHECK(none[i].name, result, none[i].want);
    }
    CHECK("shutdown's sockets", ratev_close(none[0].fd) | ratev_close(listener), 0);
}

// Shared listeners (2.6): two on one TCP port, each taking connections, where the OS
// balances (Linux, FreeBSD); -EOPNOTSUPP elsewhere, and for a Unix path everywhere.
#if defined(__linux__) || defined(__FreeBSD__)
#define SHARES 1
#else
#define SHARES 0
#endif
#ifdef __linux__
#define INCOMING 0
#else
#define INCOMING (-RATEV_EOPNOTSUPP)
#endif
static void shared_listeners(int64_t d) {
    struct ratev_addr at = address(RATEV_AF_INET, "shared");
    int first = ratev_listen_shared(&at, sizeof at, 64);
    if (!SHARES) {
        CHECK("shared: none where the OS doesn't balance", first, -RATEV_EOPNOTSUPP);
        return;
    }
    CHECK("shared: the first", first >= 0, 1);
    CHECK("shared: its port", ratev_local_addr(first, &at, sizeof at), 0);
    int second = ratev_listen_shared(&at, sizeof at, 64);
    CHECK("shared: a second on the same port", second >= 0, 1);
    CHECK("shared: a plain listener can't join", ratev_listen(&at, sizeof at, 16), -RATEV_EADDRINUSE);
    CHECK("shared: the incoming CPU", ratev_set_option(first, RATEV_OPT_INCOMING_CPU, 0), INCOMING);
    // And none again (-1): on Linux 6.1+ a listener whose CPU is the connecting one's takes every
    // connection, so a test thread on CPU 0 would leave the second with none below.
    CHECK("shared: no incoming CPU", ratev_set_option(first, RATEV_OPT_INCOMING_CPU, -1), INCOMING);
    struct ratev_addr path = address(RATEV_AF_UNIX, "shared");
    CHECK("shared: no Unix path", ratev_listen_shared(&path, sizeof path, 16), -RATEV_EOPNOTSUPP);
    // The kernel picks a listener by the connection's hash: 32 connections reach both.
    int clients[32], took[2] = {0, 0}, listeners[2] = {first, second};
    for (int k = 0; k < 32; k++) {
        clients[k] = ratev_socket(RATEV_AF_INET);
        struct call connect = {.op = {.opcode = RATEV_CONNECT, .fd = clients[k]}, .in = &at, .in_len = sizeof at};
        int32_t result, taken;
        run(d, &connect, 1, &result, &taken);
        CHECK("shared: connect", result, 0);
    }
    // ACCEPT never waits, and a connection may reach its listener after CONNECT ends (FreeBSD).
    for (int round = 0; took[0] + took[1] < 32 && round < 100000; round++) {
        struct call accept = {.op = {.opcode = RATEV_ACCEPT, .fd = listeners[round % 2]}};
        int32_t result, taken;
        run(d, &accept, 1, &result, &taken);
        if (result < 0) continue;
        took[round % 2]++;
        ratev_close(result);
    }
    CHECK("shared: every connection accepted once", took[0] + took[1], 32);
    CHECK("shared: both listeners took some", took[0] > 0 && took[1] > 0, 1);
    for (int k = 0; k < 32; k++) ratev_close(clients[k]);
    CHECK("shared: close", ratev_close(first) | ratev_close(second), 0);
}

// Pinning (2.6), on a thread of its own so the rest keep every CPU: the first allowed CPU,
// then all from it, then one past the mask.
static void *pin_rows(void *arg) {
    int *got = arg;
    got[0] = ratev_pin_thread(0, 1);
    got[1] = ratev_pin_thread(0, 0);
    got[2] = ratev_pin_thread(1u << 20, 1);
    return NULL;
}

static void pinning(void) {
    int got[3];
    pthread_t thread;
    pthread_create(&thread, NULL, pin_rows, got);
    pthread_join(thread, NULL);
#ifdef __linux__
    CHECK("pin: one CPU", got[0] >= 0, 1);
    CHECK("pin: from the first on", got[1], got[0]);
    CHECK("pin: past the mask", got[2], -RATEV_EINVAL);
#else
    for (int k = 0; k < 3; k++) CHECK("pin: none here", got[k], -RATEV_EOPNOTSUPP);
#endif
}

// A Unix CONNECT to a listener that doesn't accept yet never stalls the driver: a TIMEOUT
// pushed after it completes meanwhile. The backlog is 0, so the second client finds it
// full: Linux's connect waits for an ACCEPT, the BSDs refuse it, Windows does either. Once
// the timer fires, ACCEPTs run until the connect ends.
static void pending_connect(int64_t d) {
    struct ratev_addr at = address(RATEV_AF_UNIX, "pending");
    int listener = ratev_listen(&at, sizeof at, 0);
    if (missing("pending connect", listener)) return;
    CHECK("pending connect: listen", listener >= 0, 1);
    int clients[2] = {ratev_socket(RATEV_AF_UNIX), ratev_socket(RATEV_AF_UNIX)};
    struct call first = {.op = {.opcode = RATEV_CONNECT, .fd = clients[0]}, .in = &at, .in_len = sizeof at};
    int32_t result, taken;
    run(d, &first, 1, &result, &taken);
    CHECK("pending connect: the first fits", result, 0);
    // results[user]: 1 the second CONNECT, 2 the TIMEOUT, 3 the ACCEPT (none in flight yet).
    int32_t results[4] = {0, NOT_YET, NOT_YET, -RATEV_EAGAIN};
    struct ratev_op ops[2] = {{.user = 1, .opcode = RATEV_CONNECT, .fd = clients[1]}, {.user = 2, .opcode = RATEV_TIMEOUT}};
    CHECK("pending connect: push", ratev_driver_push(d, &ops[0], (const uint8_t *)&at, sizeof at), 0);
    CHECK("pending connect: push the timer", ratev_driver_push(d, &ops[1], (const uint8_t *)ONE_MS, sizeof ONE_MS), 0);
    int rounds = 0;
    for (; (results[1] == NOT_YET || results[2] == NOT_YET || results[3] == NOT_YET) && rounds < 100000; rounds++) {
        if (results[2] != NOT_YET && results[3] != NOT_YET && results[1] == NOT_YET) {
            if (results[3] >= 0) CHECK("pending connect: close the accepted", ratev_close(results[3]), 0);
            results[3] = NOT_YET;
            struct ratev_op accept = {.user = 3, .opcode = RATEV_ACCEPT, .fd = listener};
            CHECK("pending connect: push accept", ratev_driver_push(d, &accept, NULL, 0), 0);
        }
        ratev_driver_wait(d, 1);
        struct ratev_done done[8];
        int got = ratev_driver_reap(d, done, 8);
        for (int k = 0; k < got; k++) {
            results[done[k].user] = done[k].result;
            ratev_driver_take(d, done[k].user, NULL, 0);
        }
    }
    CHECK("pending connect: ends", rounds < 100000, 1);
    CHECK("pending connect: the timer fires meanwhile", results[2], -RATEV_ETIME);
    CHECK("pending connect: connected or refused", results[1] == 0 || results[1] == -RATEV_ECONNREFUSED, 1);
    if (results[3] >= 0) CHECK("pending connect: close the accepted", ratev_close(results[3]), 0);
    int fds[3] = {clients[0], clients[1], listener};
    for (int k = 0; k < 3; k++) CHECK("pending connect: close", ratev_close(fds[k]), 0);
    t_unlink((const char *)at.bytes);
}

// Addresses push and the helpers refuse, before any socket or op.
// A CONNECT to a Unix listener with no room, cut off by a CLOSE or a CANCEL: -ECANCELED, whatever
// the CANCEL says of it ([uring] the kernel blocks a worker in connect, which a signal ends).
static void cut_connect(int64_t d) {
    static const struct {
        const char *name;
        uint32_t opcode;
    } rows[] = {{"a waiting CONNECT, then CLOSE", RATEV_CLOSE}, {"a waiting CONNECT, then CANCEL", RATEV_CANCEL}};
    struct ratev_addr at = address(RATEV_AF_UNIX, "cut");
    int listener = ratev_listen(&at, sizeof at, 0);
    if (missing("cut connect", listener)) return;
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        // Connected until none has room, the last left waiting.
        int clients[8], n = 0;
        int32_t results[3] = {0, 0, 0};
        while (results[1] != NOT_YET && n < 8) {
            clients[n] = ratev_socket(RATEV_AF_UNIX);
            struct ratev_op connect = {.user = 1, .opcode = RATEV_CONNECT, .fd = clients[n++]};
            CHECK(rows[i].name, ratev_driver_push(d, &connect, (const uint8_t *)&at, sizeof at), 0);
            struct ratev_done done;
            ratev_driver_wait_min(d, 1, 0, 50000000);
            results[1] = ratev_driver_reap(d, &done, 1) == 1 ? done.result : NOT_YET;
            if (results[1] != NOT_YET) ratev_driver_take(d, 1, NULL, 0);
            // [iocp]: Windows refuses a full backlog's rather than let it wait.
            if (results[1] < 0 && results[1] != NOT_YET) break;
        }
        if (results[1] == NOT_YET) {
            struct ratev_op cut = {.user = 2, .opcode = rows[i].opcode, .fd = clients[n - 1], .addr = 1};
            results[2] = NOT_YET;
            CHECK(rows[i].name, ratev_driver_push(d, &cut, NULL, 0), 0);
            until(d, results, 2, 0, NULL, 0);
            CHECK(rows[i].name, results[1], -RATEV_ECANCELED);
            CHECK(rows[i].name, results[2] == 0 || (cut.opcode == RATEV_CANCEL && results[2] == -RATEV_EALREADY), 1);
            if (cut.opcode == RATEV_CLOSE) n--;
        }
        for (int k = 0; k < n; k++) CHECK(rows[i].name, ratev_close(clients[k]), 0);
    }
    CHECK("cut connect: close", ratev_close(listener), 0);
    t_unlink((const char *)at.bytes);
}

#ifdef __linux__
#include <linux/errqueue.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/un.h>
#include <time.h>
// A listener or a bound datagram socket at *at, as `type` says, that clients[0..*n) left no room.
#define CLIENTS 64
static int full_peer(const char *name, int type, struct ratev_addr *at, int *clients, int *n) {
    int stream = type == SOCK_STREAM, went = 1;
    *at = address(RATEV_AF_UNIX, "full");
    int peer = stream ? ratev_listen(at, sizeof *at, 0) : ratev_bind_datagram(at, sizeof *at);
    CHECK(name, peer >= 0, 1);
    struct sockaddr_un to = {.sun_family = AF_UNIX};
    memcpy(to.sun_path, at->bytes, at->len);
    // Until it has no room for another client's: one alone may be out of room of its own.
    for (*n = 0; went && *n < CLIENTS - 1; ++*n) {
        clients[*n] = socket(AF_UNIX, type | SOCK_NONBLOCK, 0);
        went = stream ? connect(clients[*n], (struct sockaddr *)&to, sizeof to) == 0 : 0;
        while (!stream && sendto(clients[*n], "x", 1, 0, (struct sockaddr *)&to, sizeof to) == 1) went = 1;
    }
    CHECK(name, went, 0);
    return peer;
}

// An op to a Unix socket with no room, cut off at the wait that starts it, or once it waited, or by a
// drain. There io_uring would try the op again and again, and no cancel finds it between two tries
// (ISSUES.md, kernel 2); and epoll pauses between two (NERFS.md #33).
static void cut_full_peer(int64_t d) {
    static const struct cut_full {
        const char *name;
        uint32_t opcode, cut; // cut: CLOSE, CANCEL, or NOP for a drain
    } rows[] = {
        {"a CONNECT to a full listener, then CLOSE", RATEV_CONNECT, RATEV_CLOSE},
        {"a CONNECT to a full listener, then CANCEL", RATEV_CONNECT, RATEV_CANCEL},
        {"a CONNECT to a full listener, then drain", RATEV_CONNECT, RATEV_NOP},
        {"a SENDTO a full socket, then CLOSE", RATEV_SENDTO, RATEV_CLOSE},
        {"a SENDTO a full socket, then CANCEL", RATEV_SENDTO, RATEV_CANCEL},
        {"a SENDTO a full socket, then drain", RATEV_SENDTO, RATEV_NOP},
        {"a SENDMSG to a full socket, then CLOSE", RATEV_SENDMSG, RATEV_CLOSE},
        {"a SENDMSG to a full socket, then CANCEL", RATEV_SENDMSG, RATEV_CANCEL},
        {"a SENDMSG to a full socket, then drain", RATEV_SENDMSG, RATEV_NOP},
    };
    for (size_t i = 0; i < 2 * (sizeof rows / sizeof *rows); i++) {
        const struct cut_full *row = &rows[i / 2];
        const char *name = row->name;
        int stream = row->opcode == RATEV_CONNECT, type = stream ? SOCK_STREAM : SOCK_DGRAM, clients[CLIENTS], n;
        struct ratev_addr at;
        int peer = full_peer(name, type, &at, clients, &n);
        int fd = clients[n++] = socket(AF_UNIX, type, 0);
        uint8_t in[1 + sizeof(struct ratev_dgram)] = "x";
        size_t payload = stream ? 0 : 1;
        memcpy(in + payload, &at, sizeof at);
        struct ratev_op op = {.user = 1, .opcode = row->opcode, .fd = fd}, cut = {.user = 2, .opcode = row->cut, .fd = fd, .addr = 1};
        CHECK(name, ratev_driver_push(d, &op, in, payload + (row->opcode == RATEV_SENDMSG ? sizeof(struct ratev_dgram) : sizeof at)), 0);
        // Each row twice: at once, and once the op has waited.
        if (i % 2) ratev_driver_wait_min(d, 1, 0, 5000000);
        if (row->cut == RATEV_NOP) {
            CHECK(name, ratev_driver_drain(d, 2000), 0);
        } else {
            int32_t results[3] = {0, NOT_YET, NOT_YET};
            CHECK(name, ratev_driver_push(d, &cut, NULL, 0), 0);
            until(d, results, 2, 0, NULL, 0);
            CHECK(name, results[1], -RATEV_ECANCELED);
            // [uring] A datagram may be between two tries, where the kernel has nothing of it to find.
            CHECK(name, results[2] == 0 || (row->cut == RATEV_CANCEL && results[2] == (stream ? -RATEV_EALREADY : -RATEV_ENOENT)), 1);
            n -= row->cut == RATEV_CLOSE;
        }
        while (n) CHECK(name, ratev_close(clients[--n]), 0);
        CHECK(name, ratev_close(peer), 0);
        t_unlink((const char *)at.bytes);
    }
}

// An fd whose ops come and go: [epoll] it stays registered, edge-triggered, so what an op left unread, or
// came while nobody waited, or on a new file of its number, must still reach the next op.
static void comes_and_goes(int64_t d) {
    enum { MOST = 3 };
    static const struct {
        const char *name;
        int waits;       // RECVs of a byte that wait before anything is sent
        int alone;       // bytes sent one at a time, each after a wait that nobody's op ends, and read by hand
        int reuse;       // the number is closed, and names a new socket
        const char *sent; // then
        int after;       // RECVs pushed after that
    } rows[] = {
        {"one waits", 1, 0, 0, "a", 0},
        {"again", 1, 0, 0, "a", 0},
        {"several wait, one burst", 3, 0, 0, "abc", 0},
        {"one waits, more comes, the rest is asked for later", 1, 0, 0, "abc", 2},
        {"nobody waits, then one asks", 0, 0, 0, "a", 1},
        {"it fired for nobody, a little", 1, 3, 0, "a", 0},
        {"it fired for nobody, often enough to be made quiet", 1, 20, 0, "a", 0},
        {"and once more after that", 1, 0, 0, "a", 0},
        {"the number names a new socket", 1, 0, 1, "a", 0},
        {"a new socket, after it was made quiet", 1, 20, 1, "ab", 1},
    };
    int fds[2];
    CHECK("socket pair", t_socketpair(fds), 0);
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        struct ratev_done none;
        char byte;
        for (int k = 0; k < rows[i].alone; k++) {
            CHECK(name, t_write(fds[1], "x", 1), 1);
            ratev_driver_wait_min(d, 1, 0, 1000000);
            CHECK(name, ratev_driver_reap(d, &none, 1), 0);
            CHECK(name, t_read(fds[0], &byte, 1), 1);
        }
        if (rows[i].reuse) {
            int number = fds[0];
            CHECK(name, ratev_close(fds[0]), 0);
            t_close(fds[1]);
            CHECK(name, t_socketpair(fds), 0);
            fds[0] = t_renumber(fds[0], number);
        }
        char got[MOST + 1] = {0};
        int n = rows[i].waits + rows[i].after;
        for (int k = 1; k <= n; k++) {
            if (k == rows[i].waits + 1) CHECK(name, t_write(fds[1], rows[i].sent, strlen(rows[i].sent)), strlen(rows[i].sent));
            struct ratev_op recv = {.user = (uint64_t)k, .opcode = RATEV_RECV, .fd = fds[0], .len = 1};
            CHECK(name, ratev_driver_push(d, &recv, NULL, 0), 0);
            ratev_driver_wait(d, 0);
        }
        if (!rows[i].after) CHECK(name, t_write(fds[1], rows[i].sent, strlen(rows[i].sent)), strlen(rows[i].sent));
        while (n) {
            struct ratev_done done;
            CHECK(name, ratev_driver_wait_min(d, 1, 0, 5000000000) >= 0, 1);
            if (ratev_driver_reap(d, &done, 1) != 1) break;
            CHECK(name, done.result, 1);
            CHECK(name, ratev_driver_take(d, done.user, (uint8_t *)got + (done.user - 1), 1), 1);
            n--;
        }
        CHECK(name, n, 0);
        if (n) abort(); // its ops still hold their users
        // Each byte once; which op gets which is not said.
        for (const char *c = rows[i].sent; *c; c++) CHECK(name, strchr(got, *c) != NULL, 1);
    }
    for (int k = 0; k < 2; k++) CHECK("close", ratev_close(fds[k]), 0);
}

#ifdef __linux__
// Datagram receives that wait together, and what comes is an ICMP error and then datagrams: the error
// ends one, and the others don't wait on for what is there already.
static void error_then_datagrams(int64_t d) {
    enum { RECVS = 3 };
    struct ratev_addr at = address(RATEV_AF_INET, NULL), peer = at;
    int fd = ratev_bind_datagram(&at, sizeof at), other = ratev_bind_datagram(&peer, sizeof peer);
    CHECK("addresses", ratev_local_addr(fd, &at, sizeof at) || ratev_local_addr(other, &peer, sizeof peer) || ratev_connect_datagram(fd, &peer, sizeof peer), 0);
    for (uint64_t k = 1; k <= RECVS; k++) {
        struct ratev_op recv = {.user = k, .opcode = RATEV_RECV_DGRAM, .fd = fd, .len = 8};
        CHECK("push", ratev_driver_push(d, &recv, NULL, 0), 0);
    }
    ratev_driver_wait(d, 0);
    t_close(other);
    CHECK("to nobody", t_write(fd, "x", 1), 1);
    CHECK("the error", poll(&(struct pollfd){.fd = fd}, 1, 5000), 1);
    other = ratev_bind_datagram(&peer, sizeof peer);
    CHECK("connect", ratev_connect_datagram(other, &at, sizeof at), 0);
    for (int k = 1; k < RECVS; k++) CHECK("send", t_write(other, "hi", 2), 2);
    int refused = 0, whole = 0;
    for (int n = 0; n < RECVS; n++) {
        struct ratev_done done = {0};
        ratev_driver_wait_min(d, 1, 0, 5000000000);
        CHECK("an op ends", ratev_driver_reap(d, &done, 1), 1);
        if (!done.user) abort(); // its data is still the driver's
        refused += done.result == -RATEV_ECONNREFUSED;
        whole += done.result == 2;
        ratev_driver_take(d, done.user, NULL, 0);
    }
    CHECK("one is refused", refused, 1);
    CHECK("the others get theirs", whole, RECVS - 1);
    t_close(fd);
    t_close(other);
}

// Two sends wait for room in their own socket, and once there is some, the second finds its peer full: the
// socket, writable all along, doesn't tell when that ends, and the send goes all the same.
static void left_behind(int64_t d) {
    enum { SIZE = 4096 };
    static uint8_t in[SIZE + sizeof(struct ratev_addr)], out[SIZE];
    struct ratev_addr full = {0}, roomy = address(RATEV_AF_UNIX, "roomy");
    int clients[CLIENTS], n = 0, small = SIZE, taken = 0;
    int other = full_peer("a full peer", SOCK_DGRAM, &full, clients, &n);
    int peer = ratev_bind_datagram(&roomy, sizeof roomy), fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK("a small buffer", setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof small), 0);
    CHECK("connect", ratev_connect_datagram(fd, &roomy, sizeof roomy), 0);
    while (send(fd, out, SIZE / 2, MSG_DONTWAIT) > 0) taken++;
    CHECK("its own buffer is full", taken > 0 && !poll(&(struct pollfd){.fd = fd, .events = POLLOUT}, 1, 0), 1);
    const struct ratev_addr *to[2] = {&roomy, &full};
    for (uint64_t k = 0; k < 2; k++) {
        memcpy(in + 1, to[k], sizeof *to[k]);
        struct ratev_op op = {.user = k + 1, .opcode = RATEV_SENDTO, .fd = fd};
        CHECK("push", ratev_driver_push(d, &op, in, 1 + sizeof *to[k]), 0);
    }
    ratev_driver_wait(d, 0);
    while (recv(peer, out, SIZE, MSG_DONTWAIT) > 0) continue;
    int32_t results[3] = {0, NOT_YET, 0};
    until(d, results, 1, 0, NULL, 0);
    CHECK("the first has room", results[1], 1);
    while (recv(other, out, SIZE, MSG_DONTWAIT) > 0) continue;
    results[2] = NOT_YET;
    until(d, results, 2, 0, NULL, 0);
    CHECK("the one left behind goes too", results[2], 1);
    for (int k = 0; k < n; k++) t_close(clients[k]);
    t_close(fd);
    t_close(peer);
    t_close(other);
    t_unlink((const char *)roomy.bytes);
    t_unlink((const char *)full.bytes);
}
#endif

// An op that can't go on though its fd polls as ready, or as failed, all the while: the wait costs next
// to no CPU, and the op ends once it can go on.
static void quiet_waits(int64_t d) {
    enum what { ERRORS, NOTICE, COUNTER, FULL, FULL_PEER }; // FULL_PEER: the socket's own, connected
    static const struct {
        const char *name;
        enum what what;
        uint32_t opcode;
        int32_t result;
    } rows[] = {
        {"RECV beside an unread ICMP error", ERRORS, RATEV_RECV, 1},
        {"RECVFROM beside an unread ICMP error", ERRORS, RATEV_RECVFROM, 1},
        {"READ beside an unread ICMP error", ERRORS, RATEV_READ, 1},
        {"RECV beside an unread zero-copy notice", NOTICE, RATEV_RECV, 1},
        {"SEND beside an unread zero-copy notice", NOTICE, RATEV_SEND, 8},
        {"WRITE of more than an eventfd has room for", COUNTER, RATEV_WRITE, 8},
        {"SENDTO a full Unix socket", FULL, RATEV_SENDTO, 8},
        {"SENDMSG to a full Unix socket", FULL, RATEV_SENDMSG, 8},
        {"SEND to a full connected Unix socket", FULL_PEER, RATEV_SEND, 8},
        {"SENDMSG to a full connected Unix socket", FULL_PEER, RATEV_SENDMSG, 8},
        {"SENDV to a full connected Unix socket", FULL_PEER, RATEV_SENDV, 8},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        int fd = -1, other = -1, clients[CLIENTS], n = 0, one = 1;
        struct sockaddr_in self = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, nobody = self;
        nobody.sin_port = htons(1);
        socklen_t len = sizeof self;
        struct ratev_addr at = {0};
        char byte;
        uint64_t most = UINT64_MAX - 1, count = 100;
        switch (rows[i].what) {
        case ERRORS:
            fd = socket(AF_INET, SOCK_DGRAM, 0);
            CHECK(name, bind(fd, (struct sockaddr *)&self, len) || getsockname(fd, (struct sockaddr *)&self, &len) || setsockopt(fd, IPPROTO_IP, IP_RECVERR, &one, sizeof one), 0);
            CHECK(name, sendto(fd, "x", 1, 0, (struct sockaddr *)&nobody, sizeof nobody), 1);
            CHECK(name, poll(&(struct pollfd){.fd = fd}, 1, 5000), 1);
            // The error itself, once: its message stays queued.
            CHECK(name, recv(fd, &byte, 1, MSG_DONTWAIT), -1);
            break;
        case NOTICE: {
            int listener = ratev_tcp_listen(0x7f000001, 0, 4);
            CHECK(name, getsockname(listener, (struct sockaddr *)&self, &len), 0);
            fd = ratev_tcp_socket();
            // A set size: one the kernel may grow has room again a while after it was full.
            int size = 65536;
            CHECK(name, setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size) || setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &size, sizeof size), 0);
            CHECK(name, connect(fd, (struct sockaddr *)&self, len) || setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &one, sizeof one), 0);
            other = accept(listener, NULL, NULL);
            CHECK(name, send(fd, "x", 1, MSG_ZEROCOPY), 1);
            CHECK(name, t_read(other, &byte, 1), 1);
            CHECK(name, poll(&(struct pollfd){.fd = fd}, 1, 5000), 1);
            if (rows[i].opcode == RATEV_SEND) t_fill(fd);
            t_close(listener);
            break;
        }
        case COUNTER:
            fd = eventfd(0, 0);
            CHECK(name, t_write(fd, &most, sizeof most), sizeof most);
            break;
        case FULL:
        case FULL_PEER:
            other = full_peer(name, SOCK_DGRAM, &at, clients, &n);
            fd = socket(AF_UNIX, SOCK_DGRAM, 0);
            if (rows[i].what == FULL_PEER) CHECK(name, ratev_connect_datagram(fd, &at, sizeof at), 0);
            break;
        }
        uint8_t in[sizeof count + sizeof(struct ratev_dgram)] = {0};
        memcpy(in, &count, sizeof count);
        if (rows[i].what == FULL) memcpy(in + sizeof count, &at, sizeof at);
        size_t in_len = sizeof count + (rows[i].opcode == RATEV_SENDTO ? sizeof at : rows[i].opcode == RATEV_SENDMSG ? sizeof(struct ratev_dgram) : 0);
        struct ratev_op op = {.user = 1, .opcode = rows[i].opcode, .fd = fd, .len = 1, .offset = -1};
        struct ratev_piece halves[2] = {{.len = 3}, {.at = 3, .len = 5}};
        if (rows[i].opcode == RATEV_SENDV) {
            uint8_t *ptr;
            CHECK(name, ratev_buf_alloc(d, sizeof count, &halves[0].id, &ptr), 0);
            memcpy(ptr, &count, sizeof count);
            halves[1].id = halves[0].id;
            CHECK(name, ratev_driver_push(d, &op, (const uint8_t *)halves, sizeof halves), 0);
        } else {
            CHECK(name, ratev_driver_push(d, &op, in, in_len), 0);
        }
        struct timespec before, after;
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &before);
        struct ratev_done none;
        for (uint64_t end = ratev_clock_ns() + 200000000, now; (now = ratev_clock_ns()) < end;) {
            ratev_driver_wait_min(d, 1, 0, (int64_t)(end - now));
            CHECK(name, ratev_driver_reap(d, &none, 1), 0);
        }
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &after);
        int64_t used = (after.tv_sec - before.tv_sec) * 1000000000 + after.tv_nsec - before.tv_nsec;
        if (used > 60000000) CHECK(name, used, 0);
        // What it waits for comes.
        static char junk[65536];
        switch (rows[i].what) {
        case ERRORS: CHECK(name, sendto(fd, "x", 1, 0, (struct sockaddr *)&self, len), 1); break;
        case NOTICE:
            if (rows[i].opcode == RATEV_RECV) CHECK(name, t_write(other, "x", 1), 1);
            else while (poll(&(struct pollfd){.fd = other, .events = POLLIN}, 1, 100) == 1 && recv(other, junk, sizeof junk, 0) > 0) {}
            break;
        case COUNTER: CHECK(name, t_read(fd, &most, sizeof most), sizeof most); break;
        case FULL:
        case FULL_PEER: CHECK(name, recv(other, &byte, 1, MSG_DONTWAIT), 1); break;
        }
        int32_t results[2] = {0, NOT_YET};
        until(d, results, 1, 0, NULL, 0);
        CHECK(name, results[1], rows[i].result);
        if (rows[i].opcode == RATEV_SENDV) CHECK(name, ratev_buf_free(d, halves[0].id), 0);
        // The datagram comes whole, behind the ones of a byte that filled the queue.
        if (n) {
            long got = 1;
            while (got == 1) got = recv(other, junk, sizeof junk, MSG_DONTWAIT);
            CHECK(name, got == sizeof count && !memcmp(junk, &count, sizeof count), 1);
        }
        while (n) t_close(clients[--n]);
        t_close(fd);
        if (other >= 0) t_close(other);
        if (at.len) t_unlink((const char *)at.bytes);
    }
}
#else
static void cut_full_peer(int64_t d) {
    (void)d;
}
static void quiet_waits(int64_t d) {
    (void)d;
}
#endif

static void bad_addresses(int64_t d) {
    struct ratev_addr none = {.family = RATEV_AF_NONE}, alien = {.family = 99}, long_path = {.family = RATEV_AF_UNIX, .len = 200};
    uint8_t in[256];
    struct {
        const char *name;
        uint32_t opcode;
        const struct ratev_addr *to;
        size_t len; // the data's length: the address's, or a payload's and the address's
        int want;
    } rows[] = {
        {"connect to no family", RATEV_CONNECT, &none, sizeof none, -RATEV_EAFNOSUPPORT},
        {"connect to an unknown family", RATEV_CONNECT, &alien, sizeof alien, -RATEV_EAFNOSUPPORT},
        {"connect to a path too long", RATEV_CONNECT, &long_path, sizeof long_path, -RATEV_EINVAL},
        {"connect to a short address", RATEV_CONNECT, &alien, 16, -RATEV_EINVAL},
        {"sendto an unknown family", RATEV_SENDTO, &alien, 3 + sizeof alien, -RATEV_EAFNOSUPPORT},
        {"sendto with no room for an address", RATEV_SENDTO, &alien, sizeof alien - 1, -RATEV_EINVAL},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        size_t payload = rows[i].len >= sizeof(struct ratev_addr) ? rows[i].len - sizeof(struct ratev_addr) : 0;
        memset(in, 'x', sizeof in);
        memcpy(in + payload, rows[i].to, rows[i].len - payload < sizeof *rows[i].to ? rows[i].len - payload : sizeof *rows[i].to);
        struct ratev_op op = {.user = 1, .opcode = rows[i].opcode, .fd = pipe_fds[1]};
        CHECK(rows[i].name, ratev_driver_push(d, &op, in, rows[i].len), rows[i].want);
    }
    CHECK("recvfrom too large", ratev_driver_push(d, &(struct ratev_op){.user = 1, .opcode = RATEV_RECVFROM, .len = RATEV_MAX_DATAGRAM + 1}, NULL, 0), -RATEV_EINVAL);
    CHECK("bind an unknown family", ratev_bind_datagram(&alien, sizeof alien), -RATEV_EAFNOSUPPORT);
    CHECK("listen on an unknown family", ratev_listen(&alien, sizeof alien, 1), -RATEV_EAFNOSUPPORT);
    CHECK("a socket of an unknown family", ratev_socket(99), -RATEV_EAFNOSUPPORT);
    CHECK("bind a short address", ratev_bind_datagram(&alien, 16), -RATEV_EINVAL);
}

// Lent buffers (CONTRACT.md §6, "Lent buffers"): one walk through every transition, the
// refused ones included, in order. Buffer A goes Free → Lent → InFlight → Reaped → Lent, sends
// and then receives in place, at its start and at an offset, and is freed; C takes A's entry and must never answer to A's id;
// D is a copying READ's buffer, lent out by take_buf; OTHER is another driver's. WRITEs and
// READs go through the pipe; FEED writes `text` to it.
static void lent_buffers(int64_t d) {
    enum call { ALLOC, FREE, PUSH_BUF, PUSH_AT, PUSH, FEED, REAP, TAKE_BUF, TAKE };
    enum buf { A, C, D, OTHER, NO_ID, BUFS };
    static const struct {
        const char *name;
        enum call call;
        enum buf buf;
        struct ratev_op op; // PUSH_BUF, PUSH_AT, PUSH, REAP, TAKE_BUF, TAKE: user 1 but where named
        size_t len;         // ALLOC: the size; PUSH_BUF, PUSH_AT: the bytes
        const char *text;   // ALLOC: written in; FEED: written to the pipe; TAKE_BUF: what the buffer
                            // holds, from its start; TAKE: what it copies out, or NULL to copy nothing
        int want;           // the call's result; REAP: the op's
        size_t at;          // PUSH_AT: the first byte's offset
    } rows[] = {
        {"alloc", ALLOC, A, {0}, 8, "hello", 0, 0},
        {"push a lent write", PUSH_BUF, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, 0, 0},
        {"free an id in flight", FREE, A, {0}, 0, NULL, -RATEV_EBUSY, 0},
        {"push an id in flight", PUSH_BUF, A, {.user = 2, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, -RATEV_EBUSY, 0},
        {"take_buf before reap", TAKE_BUF, A, {.user = 1}, 0, NULL, -RATEV_EBUSY, 0},
        {"the lent write completes", REAP, A, {.user = 1}, 0, NULL, 5, 0},
        {"take_buf gives it back, as it was", TAKE_BUF, A, {.user = 1}, 0, "hello", 0, 0},
        {"take_buf twice", TAKE_BUF, A, {.user = 1}, 0, NULL, -RATEV_ENOENT, 0},
        {"push a lent read", PUSH_BUF, A, {.user = 1, .opcode = RATEV_READ, .offset = -1}, 8, NULL, 0, 0},
        {"the lent read completes", REAP, A, {.user = 1}, 0, NULL, 5, 0},
        {"take_buf gives the bytes in place", TAKE_BUF, A, {.user = 1}, 0, "hello", 5, 0},
        {"push more than the buffer", PUSH_BUF, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 9, NULL, -RATEV_EINVAL, 0},
        {"push_buf an op with an address", PUSH_BUF, A, {.user = 1, .opcode = RATEV_CONNECT}, 8, NULL, -RATEV_EINVAL, 0},
        {"send from an offset", PUSH_AT, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 2, NULL, 0, 3},
        {"push at an offset, in flight", PUSH_AT, A, {.user = 2, .opcode = RATEV_WRITE, .offset = -1}, 2, NULL, -RATEV_EBUSY, 6},
        {"it sends only those bytes", REAP, A, {.user = 1}, 0, NULL, 2, 0},
        {"take_buf gives the whole buffer", TAKE_BUF, A, {.user = 1}, 0, "hello", 0, 0},
        {"receive after the bytes there", PUSH_AT, A, {.user = 1, .opcode = RATEV_READ, .offset = -1}, 3, NULL, 0, 5},
        {"what was sent from the offset", REAP, A, {.user = 1}, 0, NULL, 2, 0},
        {"take_buf counts what arrived there", TAKE_BUF, A, {.user = 1}, 0, "hellolo", 2, 0},
        {"feed another", FEED, A, {0}, 0, "xy", 0, 0},
        {"receive in the middle", PUSH_AT, A, {.user = 1, .opcode = RATEV_READ, .offset = -1}, 2, NULL, 0, 1},
        {"it arrives", REAP, A, {.user = 1}, 0, NULL, 2, 0},
        {"take copies out from the offset", TAKE, A, {.user = 1}, 0, "xy", 2, 0},
        {"no bytes, at the end", PUSH_AT, A, {.user = 1, .opcode = RATEV_WRITE, .fd = -1, .offset = -1}, 0, NULL, 0, 8},
        {"its fd was bad", REAP, A, {.user = 1}, 0, NULL, -RATEV_EBADF, 0},
        {"the rest of the buffer stayed", TAKE_BUF, A, {.user = 1}, 0, "hxylolo", 0, 0},
        {"no bytes, past the end", PUSH_AT, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 0, NULL, -RATEV_EINVAL, 9},
        {"one byte past the end", PUSH_AT, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, -RATEV_EINVAL, 4},
        {"an offset that wraps", PUSH_AT, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 2, NULL, -RATEV_EINVAL, SIZE_MAX},
        {"a length that wraps", PUSH_AT, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, SIZE_MAX, NULL, -RATEV_EINVAL, 1},
        {"push_buf_at an op with an address", PUSH_AT, A, {.user = 1, .opcode = RATEV_CONNECT}, 4, NULL, -RATEV_EINVAL, 4},
        {"push_buf_at id 0", PUSH_AT, NO_ID, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 1, NULL, -RATEV_ENOENT, 1},
        {"push_buf id 0", PUSH_BUF, NO_ID, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, -RATEV_ENOENT, 0},
        {"push another driver's id", PUSH_BUF, OTHER, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, -RATEV_ENOENT, 0},
        {"free another driver's id", FREE, OTHER, {0}, 0, NULL, -RATEV_ENOENT, 0},
        {"free", FREE, A, {0}, 0, NULL, 0, 0},
        {"free twice", FREE, A, {0}, 0, NULL, -RATEV_ENOENT, 0},
        {"push a freed id", PUSH_BUF, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, -RATEV_ENOENT, 0},
        {"a new buffer on the freed entry", ALLOC, C, {0}, 8, "world", 0, 0},
        {"the old id stays dead", PUSH_BUF, A, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, -RATEV_ENOENT, 0},
        {"push the new one", PUSH_BUF, C, {.user = 1, .opcode = RATEV_WRITE, .offset = -1}, 5, NULL, 0, 0},
        {"it completes", REAP, C, {.user = 1}, 0, NULL, 5, 0},
        {"take copies, and lends it back", TAKE, C, {.user = 1}, 0, NULL, 0, 0},
        {"push it to read", PUSH_BUF, C, {.user = 1, .opcode = RATEV_READ, .offset = -1}, 8, NULL, 0, 0},
        {"it reads", REAP, C, {.user = 1}, 0, NULL, 5, 0},
        {"free a reaped buffer, with its op's data", FREE, C, {0}, 0, NULL, 0, 0},
        {"its op's data went with it", TAKE, C, {.user = 1}, 0, NULL, -RATEV_ENOENT, 0},
        {"feed a copying read", FEED, D, {0}, 0, "abc", 0, 0},
        {"a copying read", PUSH, D, {.user = 3, .opcode = RATEV_READ, .len = 8, .offset = -1}, 0, NULL, 0, 0},
        {"it reads too", REAP, D, {.user = 3}, 0, NULL, 3, 0},
        {"take_buf lends its buffer out", TAKE_BUF, D, {.user = 3}, 0, "abc", 3, 0},
        {"which frees like any", FREE, D, {0}, 0, NULL, 0, 0},
    };
    int64_t other = ratev_driver_open(8);
    uint64_t ids[BUFS] = {0};
    uint8_t *ptrs[BUFS] = {0};
    size_t sizes[BUFS] = {0};
    CHECK("another driver's buffer", ratev_buf_alloc(other, 8, &ids[OTHER], &ptrs[OTHER]), 0);
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        enum buf b = rows[i].buf;
        struct ratev_op op = rows[i].op;
        if (!op.fd) op.fd = op.opcode == RATEV_WRITE ? pipe_fds[1] : pipe_fds[0];
        uint64_t id = 0;
        uint8_t *ptr = NULL;
        size_t size = 0;
        switch (rows[i].call) {
        case ALLOC:
            CHECK(name, ratev_buf_alloc(d, rows[i].len, &ids[b], &ptrs[b]), rows[i].want);
            memcpy(ptrs[b], rows[i].text, strlen(rows[i].text));
            sizes[b] = rows[i].len;
            break;
        case FREE: CHECK(name, ratev_buf_free(d, ids[b]), rows[i].want); break;
        case PUSH_BUF: CHECK(name, ratev_driver_push_buf(d, &op, ids[b], rows[i].len), rows[i].want); break;
        case PUSH_AT: CHECK(name, ratev_driver_push_buf_at(d, &op, ids[b], rows[i].at, rows[i].len), rows[i].want); break;
        case PUSH: CHECK(name, ratev_driver_push(d, &op, NULL, 0), rows[i].want); break;
        case FEED: CHECK(name, t_write(pipe_fds[1], rows[i].text, strlen(rows[i].text)), (int)strlen(rows[i].text)); break;
        case REAP:
            // Without take: the op's data stays for the next row.
            for (int32_t result = NOT_YET; result == NOT_YET;) {
                ratev_driver_wait(d, 1);
                struct ratev_done done[4];
                int n = ratev_driver_reap(d, done, 4);
                for (int k = 0; k < n; k++) {
                    CHECK(name, done[k].user, op.user);
                    result = done[k].result;
                }
                if (result != NOT_YET) CHECK(name, result, rows[i].want);
            }
            break;
        case TAKE_BUF: {
            int r = ratev_driver_take_buf(d, op.user, &id, &ptr, &size);
            CHECK(name, r, rows[i].want);
            if (r < 0) break;
            // Its own id and bytes back, or a new id for a copying op's.
            if (ids[b]) CHECK(name, id, ids[b]);
            if (ptrs[b]) CHECK(name, ptr == ptrs[b] && size == sizes[b], 1);
            ids[b] = id;
            ptrs[b] = ptr;
            CHECK(name, memcmp(ptr, rows[i].text, strlen(rows[i].text)), 0);
            break;
        }
        case TAKE: {
            char out[8] = {0};
            CHECK(name, ratev_driver_take(d, op.user, rows[i].text ? (uint8_t *)out : NULL, sizeof out), rows[i].want);
            CHECK(name, strcmp(out, rows[i].text ? rows[i].text : ""), 0);
            break;
        }
        }
    }
    // ratev_buf_bytes is the slice of a binding's record, and a valid empty one for none.
    struct ratev_lent rec = {ptrs[OTHER], 8}, empty = {NULL, 8};
    struct ratev_bytes got = ratev_buf_bytes(&rec), none = ratev_buf_bytes(&empty);
    CHECK("ratev_buf_bytes", got.ptr == ptrs[OTHER] && got.len == 8, 1);
    CHECK("ratev_buf_bytes of none", none.ptr != NULL && none.len == 0, 1);
    CHECK("ratev_buf_bytes of NULL", ratev_buf_bytes(NULL).len, 0);
    // Close leaves a LENT buffer allocated, its pointer valid (CONTRACT.md §11): written and
    // read after, under ASan. Nothing frees it but its owner, here free(3) for LeakSanitizer.
    memcpy(ptrs[OTHER], "kept", 4);
    CHECK("close the other driver", ratev_driver_close(other), 0);
    CHECK("a lent buffer outlives close", memcmp(ptrs[OTHER], "kept", 4), 0);
    CHECK("its id with the driver gone", ratev_buf_free(other, ids[OTHER]), -RATEV_EBADF);
    free(ptrs[OTHER]);
}

// What another thread gives back: `id`, `times` times, each result into `results`; then it
// wakes `driver`'s owner, which waits meanwhile.
struct giver {
    int64_t driver;
    uint64_t id;
    int times;
    int results[2];
};
static void *give_back(void *arg) {
    struct giver *g = arg;
    for (int k = 0; k < g->times; k++) g->results[k] = ratev_buf_return(g->id);
    ratev_driver_notify(g->driver);
    return NULL;
}

#ifdef RATEV_TEST_HOOKS
extern uint64_t ratev_test_dropped_returns;
#define DROPPED() __atomic_load_n(&ratev_test_dropped_returns, __ATOMIC_RELAXED)
#else
#define DROPPED() UINT64_C(0)
#endif

// ratev_buf_return (CONTRACT.md §6, "Giving back from any thread"), from the owner's thread
// and from another while the owner waits, for each kind of id. `want` is the last give-back's
// result; `dropped` how many the owner's next call drops (counted in test builds). After it,
// the id is gone, but an op's: that one's buffer is still the op's, and its take_buf works.
static void returns(int64_t d) {
    enum who { OWNER, OTHER };
    enum kind { LENT_ID, IN_FLIGHT, FREED_ID, ZERO, CLOSED_ID, REOPENED };
    static const struct {
        const char *name;
        enum who who;
        enum kind kind;
        int times;
        int want;
        uint64_t dropped;
    } rows[] = {
        {"the owner gives back", OWNER, LENT_ID, 1, 0, 0},
        {"the owner gives back twice", OWNER, LENT_ID, 2, -RATEV_ENOENT, 0},
        {"the owner gives back an id in flight", OWNER, IN_FLIGHT, 1, -RATEV_EBUSY, 0},
        {"the owner gives back a freed id", OWNER, FREED_ID, 1, -RATEV_ENOENT, 0},
        {"the owner gives back id 0", OWNER, ZERO, 1, -RATEV_ENOENT, 0},
        {"the owner gives back a closed driver's id", OWNER, CLOSED_ID, 1, -RATEV_EBADF, 0},
        {"the owner gives back a stale id after reopen", OWNER, REOPENED, 1, -RATEV_ENOENT, 0},
        {"another thread gives back while the owner waits", OTHER, LENT_ID, 1, 0, 0},
        {"another thread gives back twice", OTHER, LENT_ID, 2, 0, 1},
        {"another thread gives back an id in flight", OTHER, IN_FLIGHT, 1, 0, 1},
        {"another thread gives back a freed id", OTHER, FREED_ID, 1, 0, 1},
        {"another thread gives back id 0", OTHER, ZERO, 1, -RATEV_ENOENT, 0},
        {"another thread gives back a closed driver's id", OTHER, CLOSED_ID, 1, -RATEV_EBADF, 0},
        {"another thread gives back a stale id after reopen", OTHER, REOPENED, 1, 0, 1},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        enum kind kind = rows[i].kind;
        // The driver the id is lent from, and the one on its slot at the give-back.
        int64_t from = kind == CLOSED_ID || kind == REOPENED ? ratev_driver_open(8) : d;
        uint64_t id = 0;
        uint8_t *ptr = NULL;
        if (kind != ZERO) CHECK(name, ratev_buf_alloc(from, 8, &id, &ptr), 0);
        struct ratev_op read = {.user = 1, .opcode = RATEV_READ, .fd = pipe_fds[0], .offset = -1};
        if (kind == IN_FLIGHT) CHECK(name, ratev_driver_push_buf(d, &read, id, 8), 0);
        if (kind == FREED_ID) CHECK(name, ratev_buf_free(d, id), 0);
        if (from != d) CHECK(name, ratev_driver_close(from), 0);
        int64_t on = kind == REOPENED ? ratev_driver_open(8) : d;
        if (kind == REOPENED) CHECK(name, (uint32_t)on, (uint32_t)from);
        uint64_t dropped = DROPPED();
        struct giver g = {.driver = on, .id = id, .times = rows[i].times};
        if (rows[i].who == OWNER) {
            give_back(&g);
        } else {
            pthread_t thread;
            pthread_create(&thread, NULL, give_back, &g);
            ratev_driver_wait(on, 1);
            pthread_join(thread, NULL);
        }
        CHECK(name, g.results[rows[i].times - 1], rows[i].want);
        if (rows[i].who == OTHER && rows[i].times == 2) CHECK(name, g.results[0], 0);
        CHECK(name, ratev_buf_free(on, id), kind == IN_FLIGHT ? -RATEV_EBUSY : -RATEV_ENOENT);
#ifdef RATEV_TEST_HOOKS
        CHECK(name, DROPPED() - dropped, rows[i].dropped);
#endif
        (void)dropped;
        if (kind == IN_FLIGHT) {
            uint64_t back = 0;
            uint8_t *bytes = NULL;
            size_t size = 0;
            CHECK(name, t_write(pipe_fds[1], "x", 1), 1);
            for (int32_t result = NOT_YET; result == NOT_YET;) {
                ratev_driver_wait(d, 1);
                struct ratev_done done[4];
                for (int k = ratev_driver_reap(d, done, 4); k > 0; k--) result = done[k - 1].result;
            }
            CHECK(name, ratev_driver_take_buf(d, 1, &back, &bytes, &size), 1);
            CHECK(name, back, id);
            CHECK(name, ratev_buf_free(d, id), 0);
        }
        // A closed driver's LENT buffer stays allocated, the caller's to free.
        if (from != d) free(ptr);
        if (kind == REOPENED) CHECK(name, ratev_driver_close(on), 0);
    }
}

// A give-back racing close, many times: it is freed (0), or it finds the driver closed
// (-EBADF) and the buffer stays allocated, as a LENT one at close, for the caller to free.
// LeakSanitizer and TSan watch the rest. Nothing is dropped, since no slot reopens meanwhile.
static void *give_back_now(void *arg) {
    struct giver *g = arg;
    g->results[0] = ratev_buf_return(g->id);
    return NULL;
}
static void returns_race_close(void) {
    uint64_t dropped = DROPPED();
    for (int round = 0; round < 500; round++) {
        int64_t d = ratev_driver_open(8);
        uint8_t *ptr = NULL;
        struct giver g = {.driver = d, .times = 1};
        CHECK("give back racing close: alloc", ratev_buf_alloc(d, 8, &g.id, &ptr), 0);
        pthread_t thread;
        pthread_create(&thread, NULL, give_back_now, &g);
        CHECK("give back racing close: close", ratev_driver_close(d), 0);
        pthread_join(thread, NULL);
        int r = g.results[0];
        CHECK("give back racing close", r == 0 || r == -RATEV_EBADF, 1);
        if (r == -RATEV_EBADF) free(ptr);
    }
    CHECK("give back racing close: none dropped", DROPPED() - dropped, 0);
}

#ifdef __linux__
#include <errno.h>
#include <sys/syscall.h>
#include <linux/io_uring.h>
// Whether the Linux driver runs on io_uring, as it chooses at its first open (CONTRACT.md,
// "epoll"): unless RATEV_BACKEND forces epoll, or the OS refuses io_uring.
static int on_uring(void) {
    const char *forced = getenv("RATEV_BACKEND");
    if (forced && strcmp(forced, "uring") == 0) return 1;
    if (forced && strcmp(forced, "epoll") == 0) return 0;
    struct io_uring_params params = {0};
    int ring = (int)syscall(__NR_io_uring_setup, 2, &params);
    if (ring >= 0) close(ring);
    return ring >= 0 || (errno != ENOSYS && errno != EPERM);
}
#endif

// A TCP connection: fds[0] its client, fds[1] its server.
static void tcp_pair(int64_t d, int fds[2]) {
    int listener = ratev_tcp_listen(0x7f000001, 0, 4);
    fds[0] = ratev_tcp_socket();
    struct ratev_addr at;
    CHECK("a pair's listener", ratev_local_addr(listener, &at, sizeof at), 0);
    struct call connect = {.op = {.opcode = RATEV_CONNECT, .fd = fds[0]}, .in = &at, .in_len = sizeof at};
    int32_t result, taken;
    run(d, &connect, 1, &result, &taken);
    CHECK("a pair's connect", result, 0);
    fds[1] = accepted(d, listener);
    CHECK("a pair's connection", fds[1] >= 0, 1);
    CHECK("a pair's listener", ratev_close(listener), 0);
}

// SENDV (CONTRACT.md §6, "Sent together"): what it sends, what it refuses, and who has its buffers
// meanwhile, a step a row. HEAD is "HTTP/1.1 ", BODY "hello", GONE an id freed, OTHER another driver's.
static void gathered(int64_t d) {
    enum call { SENDV, REAP, TAKE, TAKE_BUF, FREE, SEND, READ };
    enum buf { HEAD, BODY, GONE, OTHER, BUFS };
    struct at { enum buf buf; uint64_t at, len; };
    static const struct {
        const char *name;
        enum call call;
        uint64_t user; // or the buffer of FREE
        struct at pieces[3];
        size_t bytes;     // SENDV's data_len, or 0: the pieces named
        const char *text; // READ: what the peer got
        int want;
    } rows[] = {
        {"a head and its body", SENDV, 1, {{HEAD, 0, 9}, {BODY, 0, 5}}, 0, NULL, 0},
        {"free a buffer being sent", FREE, BODY, {{0}}, 0, NULL, -RATEV_EBUSY},
        {"another op on it", SEND, 2, {{BODY, 0, 5}}, 0, NULL, -RATEV_EBUSY},
        {"but another SENDV may send it", SENDV, 2, {{BODY, 1, 3}}, 0, NULL, 0},
        {"over a held user", SENDV, 2, {{BODY, 0, 5}}, 0, NULL, -RATEV_EEXIST},
        {"the first is sent", REAP, 1, {{0}}, 0, NULL, 14},
        {"and the second", REAP, 2, {{0}}, 0, NULL, 3},
        {"in order", READ, 0, {{0}}, 0, "HTTP/1.1 helloell", 0},
        {"sent, not taken: still busy", FREE, HEAD, {{0}}, 0, NULL, -RATEV_EBUSY},
        {"take_buf has no one buffer to give", TAKE_BUF, 1, {{0}}, 0, NULL, -RATEV_EINVAL},
        {"take gives them back", TAKE, 1, {{0}}, 0, NULL, 0},
        {"taken twice", TAKE, 1, {{0}}, 0, NULL, -RATEV_ENOENT},
        {"the other SENDV has the body still", SEND, 1, {{BODY, 0, 5}}, 0, NULL, -RATEV_EBUSY},
        {"take the last", TAKE, 2, {{0}}, 0, NULL, 0},
        {"now it is the caller's: a plain send", SEND, 1, {{BODY, 0, 5}}, 0, NULL, 0},
        {"a SENDV of a buffer an op has", SENDV, 2, {{HEAD, 0, 9}, {BODY, 0, 5}}, 0, NULL, -RATEV_EBUSY},
        {"the send completes", REAP, 1, {{0}}, 0, NULL, 5},
        {"its buffer back", TAKE, 1, {{0}}, 0, NULL, 0},
        {"it was sent", READ, 0, {{0}}, 0, "hello", 0},
        {"one buffer, three times", SENDV, 1, {{HEAD, 0, 4}, {BODY, 4, 1}, {HEAD, 4, 5}}, 0, NULL, 0},
        {"is sent as named", REAP, 1, {{0}}, 0, NULL, 10},
        {"in that order", READ, 0, {{0}}, 0, "HTTPo/1.1 ", 0},
        {"and once taken", TAKE, 1, {{0}}, 0, NULL, 0},
        {"an empty piece, at the end", SENDV, 1, {{HEAD, 9, 0}, {BODY, 0, 5}}, 0, NULL, 0},
        {"adds nothing", REAP, 1, {{0}}, 0, NULL, 5},
        {"to the bytes", READ, 0, {{0}}, 0, "hello", 0},
        {"taken", TAKE, 1, {{0}}, 0, NULL, 0},
        {"no pieces", SENDV, 1, {{0}}, SIZE_MAX, NULL, -RATEV_EINVAL},
        {"half a piece", SENDV, 1, {{HEAD, 0, 9}}, sizeof(struct ratev_piece) / 2, NULL, -RATEV_EINVAL},
        {"too many pieces", SENDV, 1, {{HEAD, 0, 9}}, (RATEV_MAX_PIECES + 1) * sizeof(struct ratev_piece), NULL, -RATEV_EINVAL},
        {"a piece past its buffer", SENDV, 1, {{HEAD, 0, 9}, {BODY, 1, 5}}, 0, NULL, -RATEV_EINVAL},
        {"an offset past it", SENDV, 1, {{BODY, 6, 0}}, 0, NULL, -RATEV_EINVAL},
        {"a length that wraps", SENDV, 1, {{BODY, 1, UINT64_MAX}}, 0, NULL, -RATEV_EINVAL},
        {"a freed buffer", SENDV, 1, {{HEAD, 0, 9}, {GONE, 0, 1}}, 0, NULL, -RATEV_ENOENT},
        {"another driver's", SENDV, 1, {{OTHER, 0, 1}, {HEAD, 0, 9}}, 0, NULL, -RATEV_ENOENT},
        {"on user 0", SENDV, 0, {{HEAD, 0, 9}}, 0, NULL, -RATEV_EINVAL},
        {"what was refused holds nothing", FREE, HEAD, {{0}}, 0, NULL, 0},
        {"nor the body", FREE, BODY, {{0}}, 0, NULL, 0},
    };
    static const char *const TEXTS[BUFS] = {"HTTP/1.1 ", "hello", "x", "x"};
    int64_t other = ratev_driver_open(8);
    int fds[2];
    tcp_pair(d, fds);
    uint64_t ids[BUFS];
    for (int b = 0; b < BUFS; b++) {
        uint8_t *ptr;
        CHECK("gathered's buffers", ratev_buf_alloc(b == OTHER ? other : d, strlen(TEXTS[b]), &ids[b], &ptr), 0);
        memcpy(ptr, TEXTS[b], strlen(TEXTS[b]));
    }
    CHECK("gathered's buffers", ratev_buf_free(d, ids[GONE]), 0);
    int32_t results[3] = {0, NOT_YET, NOT_YET};
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        const struct at *at = rows[i].pieces;
        uint64_t user = rows[i].user, id;
        uint8_t *ptr;
        size_t size;
        switch (rows[i].call) {
        case SENDV: {
            struct ratev_piece pieces[RATEV_MAX_PIECES + 1] = {{0}};
            size_t n = 0;
            for (; n < 3 && (at[n].buf || at[n].at || at[n].len); n++) pieces[n] = (struct ratev_piece){ids[at[n].buf], at[n].at, at[n].len};
            size_t len = rows[i].bytes == SIZE_MAX ? 0 : rows[i].bytes ? rows[i].bytes : n * sizeof *pieces;
            CHECK(name, ratev_driver_push(d, &(struct ratev_op){.user = user, .opcode = RATEV_SENDV, .fd = fds[0]}, (const uint8_t *)pieces, len), rows[i].want);
            break;
        }
        case REAP:
            while (results[user] == NOT_YET) {
                struct ratev_done done[4];
                ratev_driver_wait(d, 1);
                int n = ratev_driver_reap(d, done, 4);
                for (int k = 0; k < n; k++) results[done[k].user] = done[k].result;
            }
            CHECK(name, results[user], rows[i].want);
            results[user] = NOT_YET;
            break;
        case TAKE: CHECK(name, ratev_driver_take(d, user, NULL, 0), rows[i].want); break;
        case TAKE_BUF: CHECK(name, ratev_driver_take_buf(d, user, &id, &ptr, &size), rows[i].want); break;
        case FREE: CHECK(name, ratev_buf_free(d, ids[user]), rows[i].want); break;
        case SEND: CHECK(name, ratev_driver_push_buf(d, &(struct ratev_op){.user = user, .opcode = RATEV_SEND, .fd = fds[0]}, ids[at->buf], at->len), rows[i].want); break;
        case READ: {
            char got[32] = {0};
            for (size_t n = 0; n < strlen(rows[i].text);) {
                int r = (int)t_read(fds[1], got + n, sizeof got - 1 - n);
                CHECK(name, r > 0, 1);
                n += (size_t)r;
            }
            CHECK(name, strcmp(got, rows[i].text), 0);
            break;
        }
        }
    }
    CHECK("gathered's end", ratev_buf_free(other, ids[OTHER]) || ratev_driver_close(other) || ratev_close(fds[0]) || ratev_close(fds[1]), 0);
}

// RATEV_MAX_PIECES pieces of 256 KB, more than the sockets hold: each SENDV may send some, and the next
// goes on where it stopped, maybe inside a piece. The peer gets every byte, in order.
static void gathered_whole(int64_t d) {
    enum { PIECE = 256 << 10, ALL = RATEV_MAX_PIECES * PIECE };
    int fds[2];
    tcp_pair(d, fds);
    uint64_t id;
    uint8_t *ptr;
    static uint8_t got[1 << 16];
    CHECK("a long SENDV", ratev_buf_alloc(d, ALL, &id, &ptr), 0);
    for (uint32_t i = 0; i < ALL; i++) ptr[i] = (uint8_t)(i * 31 >> 7);
    uint32_t sent = 0, received = 0;
    int sending = 0, receiving = 0;
    while (received < ALL) {
        if (!sending && sent < ALL) {
            struct ratev_piece pieces[RATEV_MAX_PIECES];
            size_t n = 0;
            for (uint32_t at = sent; at < ALL; at = (at / PIECE + 1) * PIECE) pieces[n++] = (struct ratev_piece){id, at, PIECE - at % PIECE};
            CHECK("a long SENDV", ratev_driver_push(d, &(struct ratev_op){.user = 1, .opcode = RATEV_SENDV, .fd = fds[0]}, (const uint8_t *)pieces, n * sizeof *pieces), 0);
            sending = 1;
        }
        if (!receiving) CHECK("a long SENDV's peer", ratev_driver_push(d, &(struct ratev_op){.user = 2, .opcode = RATEV_RECV, .fd = fds[1], .len = sizeof got}, NULL, 0), 0);
        receiving = 1;
        struct ratev_done done[2];
        ratev_driver_wait(d, 1);
        int n = ratev_driver_reap(d, done, 2);
        for (int k = 0; k < n; k++) {
            CHECK("a long SENDV", done[k].result > 0, 1);
            CHECK("a long SENDV", ratev_driver_take(d, done[k].user, got, sizeof got), done[k].user == 2 ? done[k].result : 0);
            if (done[k].user == 1) {
                sending = 0;
                sent += (uint32_t)done[k].result;
                continue;
            }
            CHECK("a long SENDV's bytes", received + (uint32_t)done[k].result <= ALL && !memcmp(got, ptr + received, (size_t)done[k].result), 1);
            received += (uint32_t)done[k].result;
            receiving = 0;
        }
    }
    while (sending) {
        struct ratev_done done;
        ratev_driver_wait(d, 1);
        if (ratev_driver_reap(d, &done, 1) == 1) sending = 0, sent += (uint32_t)done.result;
    }
    CHECK("a long SENDV", sent, ALL);
    ratev_driver_take(d, 1, NULL, 0);
    CHECK("a long SENDV's end", ratev_buf_free(d, id) || ratev_close(fds[0]) || ratev_close(fds[1]), 0);
}

// SEND_ZC over TCP (Linux refuses zero copy on Unix sockets): the completion comes first and
// counts the bytes; take_msg, or for a lent buffer take_buf_msg, gives -EBUSY until the OS let
// go of the data ([uring]: the notification), then succeeds, and the peer gets the bytes as
// sent. With RLIMIT_MEMLOCK at 0 the OS can't pin the pages ([uring]: -ENOMEM): the driver
// sends a copy instead, and the result is the same but for RATEV_MSG_COPIED, which a backend
// with no zero copy gives every time.
static void send_zc(int64_t d) {
    static const struct {
        const char *name;
        int lent;    // 1 + the offset: pushed from there in a lent buffer, taken back with take_buf_msg; 0: copied in
        int memlock; // the soft RLIMIT_MEMLOCK is 0 for the send
    } rows[] = {
        {"send_zc, copied in", 0, 0},
        {"send_zc, from a lent buffer", 1, 0},
        {"send_zc that can't pin: a copy, flagged", 0, 1},
        {"send_zc from an offset", 5, 0},
        {"send_zc from an offset that can't pin", 5, 1},
    };
    int pair[2];
    tcp_pair(d, pair);
    int client = pair[0], server = pair[1];
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        // A process that may lock memory (CAP_IPC_LOCK, as root has) pins past the limit.
        if (rows[i].memlock && !t_memlock_zero(1)) {
            fprintf(stderr, "skip %s: memory locking isn't limited here\n", name);
            continue;
        }
        char text[] = "zero copy";
        uint64_t id = 0;
        uint8_t *ptr = (uint8_t *)text;
        size_t size;
        struct ratev_op op = {.user = 1, .opcode = RATEV_SEND_ZC, .fd = client};
        if (rows[i].lent) {
            size_t at = (size_t)rows[i].lent - 1;
            CHECK(name, ratev_buf_alloc(d, at + sizeof text, &id, &ptr), 0);
            memcpy(ptr + at, text, sizeof text);
            CHECK(name, ratev_driver_push_buf_at(d, &op, id, at, sizeof text), 0);
        } else {
            CHECK(name, ratev_driver_push(d, &op, ptr, sizeof text), 0);
        }
        int32_t result = NOT_YET;
        while (result == NOT_YET) {
            ratev_driver_wait(d, 1);
            struct ratev_done done[4];
            int n = ratev_driver_reap(d, done, 4);
            for (int k = 0; k < n; k++) result = done[k].user == 1 ? done[k].result : result;
        }
        if (rows[i].memlock) t_memlock_zero(0);
        CHECK(name, result, (int)sizeof text);
        // Until the OS lets go, only -EBUSY; a wait returns when its notification comes.
        struct ratev_msg msg = {0};
        int r;
        for (int tries = 0; (r = rows[i].lent ? ratev_driver_take_buf_msg(d, 1, &id, &ptr, &size, &msg, sizeof msg) : ratev_driver_take_msg(d, 1, NULL, 0, &msg, sizeof msg)) == -RATEV_EBUSY && tries < 100; tries++) {
            // reap takes the notification in (it is no completion: none comes back).
            struct ratev_done none[4];
            ratev_driver_wait(d, 1);
            CHECK(name, ratev_driver_reap(d, none, 4), 0);
        }
        CHECK(name, r, 0);
#ifdef __linux__
        CHECK(name, msg.flags, rows[i].memlock || !on_uring() ? RATEV_MSG_COPIED : 0);
#else
        CHECK(name, msg.flags, RATEV_MSG_COPIED);
#endif
        if (rows[i].lent) CHECK(name, ratev_buf_free(d, id), 0);
        CHECK(name, ratev_driver_take(d, 1, NULL, 0), -RATEV_ENOENT);
        char got[sizeof text] = {0};
        CHECK(name, t_read(server, got, sizeof got), (int)sizeof got);
        CHECK(name, memcmp(got, "zero copy", sizeof got), 0);
    }
    for (int k = 0; k < 2; k++) CHECK("send_zc's sockets", ratev_close(pair[k]), 0);
}

// A SEND_ZC that couldn't pin its pages (RLIMIT_MEMLOCK at 0) and is cut off before it is reaped:
// [uring] its failure waits to be reaped, where no cancel finds it, and it must not be sent again.
// Its number names another socket by then, which gets none of its bytes; and on a full socket it
// would wait past its CANCEL, or a drain, for good. Elsewhere it is a SEND, done at the wait or, on
// the full socket, cancelled.
static void send_zc_cut(int64_t d) {
    enum cut { CLOSED, RATEV_CLOSED, CANCELLED, DRAINED };
    static const struct {
        const char *name;
        enum cut cut;
        int full; // the socket has no room
    } rows[] = {
        {"send_zc, then CLOSE", CLOSED, 0},
        {"send_zc, then ratev_close", RATEV_CLOSED, 0},
        {"send_zc, then CANCEL", CANCELLED, 1},
        {"send_zc, then drain", DRAINED, 1},
    };
    static uint8_t bytes[4096];
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        struct ratev_addr at;
        int listener = ratev_tcp_listen(0x7f000001, 0, 4), client = ratev_tcp_socket(), fresh[2];
        CHECK(name, ratev_local_addr(listener, &at, sizeof at), 0);
        struct call connect = {.op = {.opcode = RATEV_CONNECT, .fd = client}, .in = &at, .in_len = sizeof at};
        int32_t result, taken;
        run(d, &connect, 1, &result, &taken);
        int server = accepted(d, listener);
        if (rows[i].full) t_fill(client);
        int limited = t_memlock_zero(1);
        struct ratev_op send = {.user = 1, .opcode = RATEV_SEND_ZC, .fd = client};
        struct ratev_op cut = {.user = 2, .opcode = rows[i].cut == CLOSED ? RATEV_CLOSE : RATEV_CANCEL, .fd = client, .addr = 1};
        int32_t results[3] = {0, NOT_YET, NOT_YET};
        CHECK(name, ratev_driver_push(d, &send, bytes, sizeof bytes), 0);
        ratev_driver_wait(d, 0);
        if (rows[i].cut == CLOSED || rows[i].cut == CANCELLED) CHECK(name, ratev_driver_push(d, &cut, NULL, 0), 0);
        else results[2] = 0;
        if (rows[i].cut == RATEV_CLOSED) CHECK(name, ratev_close(client), 0);
        ratev_driver_wait(d, 0);
        int gone = rows[i].cut == CLOSED || rows[i].cut == RATEV_CLOSED;
        if (gone) {
            CHECK(name, t_socketpair(fresh), 0);
            fresh[0] = t_renumber(fresh[0], client);
        }
        if (rows[i].cut == DRAINED) CHECK(name, ratev_driver_drain(d, 2000), 0);
        else until(d, results, 2, 0, NULL, 0);
#ifdef __linux__
        int32_t sent = on_uring() && limited ? -RATEV_ECANCELED : (int32_t)sizeof bytes;
#else
        int32_t sent = sizeof bytes;
#endif
        if (rows[i].cut != DRAINED) CHECK(name, results[1], rows[i].full ? -RATEV_ECANCELED : sent);
        // Pinned after all, its notification frees it.
        CHECK(name, ratev_driver_drain(d, 2000), 0);
        if (limited) t_memlock_zero(0);
        if (gone) {
            char got;
            CHECK(name, t_nonblock(fresh[1]), 0);
            CHECK(name, t_read(fresh[1], &got, 1), -1);
            t_close(fresh[0]);
            t_close(fresh[1]);
        } else {
            CHECK(name, ratev_close(client), 0);
        }
        CHECK(name, ratev_close(server), 0);
        CHECK(name, ratev_close(listener), 0);
    }
}

// drain and close (CONTRACT.md §11), each row on a driver of its own, closed after: with ops
// of every kind pending, a read of the empty pipe copied and lent, a write reaped and not taken
// and a one-second TIMEOUT, it cancels and takes them all (0), the lent buffer is the caller's
// again, and nothing is held; on an idle driver it returns 0 at once; with cancels turned off
// (a test hook) the pending read outlives a 20 ms timeout (-ETIME) and stays held, until a drain
// that cancels; with its own TIMEOUT refused (a test hook) it returns that error at once rather
// than wait with no deadline. A close with only reaped data, copied and lent, not taken frees
// it all without a drain. Under ASan, a close that leaked after a 0 would fail the run.
#ifdef RATEV_TEST_HOOKS
extern int ratev_test_drain_cancels, ratev_test_drain_timer_fails;
#endif
static void drains(void) {
    enum pending { IDLE, ALL, REAPED };
    static const struct {
        const char *name;
        enum pending pending; // ALL: the ops above; REAPED: the write, and a lent one, reaped
        int cancels;          // drain cancels (a test hook)
        int timer_fails;      // drain's TIMEOUT is refused (a test hook)
        int drains;           // drain before the close
        int32_t timeout_ms, want;
    } rows[] = {
        {"drain with ops pending", ALL, 1, 0, 1, -1, 0},
        {"drain an idle driver", IDLE, 1, 0, 1, 0, 0},
        {"drain times out", ALL, 0, 0, 1, 20, -RATEV_ETIME},
        {"drain whose timer is refused", ALL, 1, 1, 1, 1000, -RATEV_ENOMEM},
        {"close frees reaped data", REAPED, 1, 0, 0, 0, 0},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
#ifndef RATEV_TEST_HOOKS
        // Bazel's build has no hooks: drain always cancels there.
        if (!rows[i].cancels || rows[i].timer_fails) continue;
#endif
        int64_t d = ratev_driver_open(8);
        uint64_t id = 0, wid = 0;
        uint8_t *ptr;
        if (rows[i].pending != IDLE) {
            CHECK(name, ratev_buf_alloc(d, 8, &id, &ptr), 0);
            struct ratev_op ops[5] = {
                {.user = 1, .opcode = RATEV_READ, .fd = pipe_fds[0], .len = 8, .offset = -1},
                {.user = 2, .opcode = RATEV_READ, .fd = pipe_fds[0], .offset = -1},
                {.user = 3, .opcode = RATEV_WRITE, .fd = pipe_fds[1], .offset = -1},
                {.user = 4, .opcode = RATEV_TIMEOUT},
                {.user = 5, .opcode = RATEV_WRITE, .fd = pipe_fds[1], .offset = -1},
            };
            if (rows[i].pending == ALL) {
                CHECK(name, ratev_driver_push(d, &ops[0], NULL, 0), 0);
                CHECK(name, ratev_driver_push_buf_at(d, &ops[1], id, 3, 5), 0);
                CHECK(name, ratev_driver_push(d, &ops[3], (const uint8_t *)ONE_S, sizeof ONE_S), 0);
            }
            // The writes' bytes would feed a read: they go to a pipe of their own.
            int spare[2];
            CHECK(name, t_pipe(spare), 0);
            ops[2].fd = ops[4].fd = spare[1];
            CHECK(name, ratev_driver_push(d, &ops[2], (const uint8_t *)"x", 1), 0);
            if (rows[i].pending == REAPED) {
                CHECK(name, ratev_buf_alloc(d, 8, &wid, &ptr), 0);
                CHECK(name, ratev_driver_push_buf_at(d, &ops[4], wid, 7, 1), 0);
            }
            // Reaped, and not taken.
            for (int written = 0; written != (rows[i].pending == REAPED ? 3 : 1);) {
                ratev_driver_wait(d, 1);
                struct ratev_done done[4];
                int n = ratev_driver_reap(d, done, 4);
                for (int k = 0; k < n; k++) written |= (done[k].user == 3) | (done[k].user == 5) << 1;
            }
            t_close(spare[0]);
            t_close(spare[1]);
        }
        if (!rows[i].drains) {
            // The unpushed lent buffer is the caller's to free; the reaped data is close's.
            CHECK(name, ratev_buf_free(d, id), 0);
            CHECK(name, ratev_driver_close(d), 0);
            continue;
        }
#ifdef RATEV_TEST_HOOKS
        __atomic_store_n(&ratev_test_drain_cancels, rows[i].cancels, __ATOMIC_RELAXED);
        __atomic_store_n(&ratev_test_drain_timer_fails, rows[i].timer_fails, __ATOMIC_RELAXED);
#endif
        CHECK(name, ratev_driver_drain(d, rows[i].timeout_ms), rows[i].want);
#ifdef RATEV_TEST_HOOKS
        __atomic_store_n(&ratev_test_drain_cancels, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&ratev_test_drain_timer_fails, 0, __ATOMIC_RELAXED);
#endif
        if (rows[i].want < 0) {
            CHECK(name, ratev_driver_take(d, 1, NULL, 0), -RATEV_EBUSY);
            CHECK(name, ratev_driver_drain(d, -1), 0);
        }
        for (uint64_t u = 1; u <= 4; u++) CHECK(name, ratev_driver_take(d, u, NULL, 0), -RATEV_ENOENT);
        if (id) CHECK(name, ratev_buf_free(d, id), 0);
        CHECK(name, ratev_driver_close(d), 0);
    }
}

// Waits and reaps for `ms` ms, storing results by user, and gives the users that completed as bits.
static unsigned completes(int64_t d, int32_t *results, int ms) {
    unsigned bits = 0;
    uint64_t end = ratev_clock_ns() + (uint64_t)ms * 1000000;
    for (int64_t left; (left = (int64_t)(end - ratev_clock_ns())) > 0;) {
        struct ratev_done done[8];
        int n = ratev_driver_poll(d, done, 8, 1, 0, left);
        for (int k = 0; k < n; k++) {
            bits |= 1u << done[k].user;
            results[done[k].user] = done[k].result;
            ratev_driver_take(d, done[k].user, NULL, 0);
        }
    }
    return bits;
}

// What a test does to a connected pair, whose first end the ops are on.
enum act { NOTHING, FEED, FILL, DRAIN, HALF, GONE, CANCELS };
static void act(int64_t d, enum act what, int pair[2]) {
    char bytes[4096];
    struct ratev_op cancel = {.user = 0, .opcode = RATEV_CANCEL, .addr = 1};
    switch (what) {
    case NOTHING: break;
    case FEED: CHECK("a byte", t_write(pair[1], "x", 1), 1); break;
    case FILL: t_fill(pair[0]); break;
    case DRAIN:
        t_nonblock(pair[1]);
        while (t_read(pair[1], bytes, sizeof bytes) > 0) {}
        break;
    case HALF: CHECK("the peer ends its sending", shutdown(pair[1], 1), 0); break;
    case GONE: t_close(pair[1]); break;
    case CANCELS: CHECK("cancel", ratev_driver_push(d, &cancel, NULL, 0), 0); break;
    }
}

// POLL (CONTRACT.md §8), one a row, on one end of a connected pair: `before` is done to the pair, the
// POLL pushed, and it completes at once, or, if there is a `later`, only once that is done. Its result
// has one of `want`, and nothing the row didn't ask for but ERROR, HUP and ([uring]) PEER_HUP.
static void polls(int64_t d) {
    enum { READ = RATEV_POLL_READ, WRITE = RATEV_POLL_WRITE, PEER_HUP = RATEV_POLL_PEER_HUP, OVER = RATEV_POLL_HUP | RATEV_POLL_ERROR };
    static const struct {
        const char *name;
        uint32_t asks;
        enum act before, later;
        int32_t want; // events, or a CANCEL's -ECANCELED
    } rows[] = {
        {"poll: a byte waits", READ, FEED, NOTHING, READ},
        {"poll: a byte comes", READ, NOTHING, FEED, READ},
        {"poll: room to write", WRITE, NOTHING, NOTHING, WRITE},
        {"poll: room to write again", WRITE, FILL, DRAIN, WRITE},
        {"poll: either, with room", READ | WRITE, NOTHING, NOTHING, WRITE},
        {"poll: either, full, a byte comes", READ | WRITE, FILL, FEED, READ},
        {"poll: either, full, room comes", READ | WRITE, FILL, DRAIN, WRITE},
        {"poll: the peer's end is a read's", READ, HALF, NOTHING, READ},
        {"poll: the peer has hung up", PEER_HUP, HALF, NOTHING, PEER_HUP},
        {"poll: the peer hangs up", PEER_HUP, NOTHING, HALF, PEER_HUP},
        {"poll: bytes are no hang-up", PEER_HUP, FEED, HALF, PEER_HUP},
        {"poll: the peer's end is no room", WRITE, FILL, HALF, -RATEV_ECANCELED},
        {"poll: the peer is gone, to read", READ, GONE, NOTHING, READ | OVER},
        {"poll: the peer is gone, to write", READ | WRITE, GONE, NOTHING, WRITE | OVER},
        {"poll: cancelled", READ | PEER_HUP, NOTHING, CANCELS, -RATEV_ECANCELED},
    };
    struct ratev_info info;
    CHECK("poll: the backend", ratev_driver_info(d, &info, sizeof info), sizeof info);
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        int32_t want = rows[i].want;
        int pair[2];
        CHECK(name, t_socketpair(pair), 0);
        act(d, rows[i].before, pair);
        struct ratev_op op = {.user = 1, .opcode = RATEV_POLL, .fd = pair[0], .len = rows[i].asks};
        CHECK(name, ratev_driver_push(d, &op, NULL, 0), 0);
        int32_t results[2] = {0, NOT_YET};
        if (rows[i].later) CHECK(name, completes(d, results, 30), 0);
        act(d, rows[i].later, pair);
        // Still waiting on what it didn't ask for: only a CANCEL ends it, or io_uring's own PEER_HUP (on
        // Linux 7.0, not 7.3.9).
        if (want == -RATEV_ECANCELED && rows[i].later != CANCELS) {
            completes(d, results, 30);
            if (info.backend == RATEV_BACKEND_URING && results[1] == PEER_HUP) want = PEER_HUP;
            else CHECK(name, results[1], NOT_YET);
            act(d, CANCELS, pair);
        }
        for (int tries = 0; results[1] == NOT_YET && tries < 100; tries++) completes(d, results, 20);
        completes(d, results, 1); // and the CANCEL's own
        if (want < 0) {
            CHECK(name, results[1], want);
        } else {
            CHECK(name, results[1] > 0 && (results[1] & want), 1);
            CHECK(name, results[1] & ~(int32_t)(rows[i].asks | OVER | PEER_HUP), 0);
        }
        t_close(pair[0]);
        if (rows[i].before != GONE) t_close(pair[1]);
    }
}

// Ops waiting together on one socket: POLLs with masks of their own, a RECV and a SEND beside them.
// After each step the ops in `ends` have completed, and none in neither `ends` nor `may`: a POLL beside a
// RECV that takes the byte may see it or not.
static void polls_together(void) {
    enum { READ = RATEV_POLL_READ, WRITE = RATEV_POLL_WRITE, PEER_HUP = RATEV_POLL_PEER_HUP };
    static const struct {
        const char *name;
        struct { uint32_t opcode, len; } ops[5]; // users 1 to 5
        int after; // the first op pushed once the first step is over, or 0
        struct { enum act act; unsigned ends, may; } steps[4];
    } rows[] = {
        {"polls with masks of their own",
         {{RATEV_POLL, READ}, {RATEV_POLL, WRITE}, {RATEV_POLL, PEER_HUP}, {RATEV_POLL, READ | PEER_HUP}, {RATEV_READABLE, 0}},
         0,
         {{NOTHING, 1 << 2, 0}, {FEED, 1 << 1 | 1 << 4 | 1 << 5, 0}, {HALF, 1 << 3, 0}}},
        {"a hang-up poll first, then readers",
         {{RATEV_POLL, PEER_HUP}, {RATEV_POLL, READ}, {RATEV_POLL, READ}},
         0,
         {{FEED, 1 << 2 | 1 << 3, 0}, {HALF, 1 << 1, 0}}},
        {"a ready poll, then readers", {{RATEV_POLL, WRITE}, {RATEV_POLL, READ}, {RATEV_POLL, READ}}, 0,
         {{NOTHING, 1 << 1, 0}, {FEED, 1 << 2 | 1 << 3, 0}}},
        {"a reader, a ready poll, a reader", {{RATEV_POLL, READ}, {RATEV_POLL, WRITE}, {RATEV_POLL, READ}}, 0,
         {{NOTHING, 1 << 2, 0}, {FEED, 1 << 1 | 1 << 3, 0}}},
        {"a ready poll, and a reader once it is done", {{RATEV_POLL, WRITE}, {RATEV_POLL, READ}}, 1,
         {{NOTHING, 1 << 1, 0}, {FEED, 1 << 2, 0}}},
        {"a reader and a ready poll, and a reader once it is done", {{RATEV_POLL, READ}, {RATEV_POLL, WRITE}, {RATEV_POLL, READ}}, 2,
         {{NOTHING, 1 << 2, 0}, {FEED, 1 << 1 | 1 << 3, 0}}},
        {"polls beside a recv",
         {{RATEV_RECV, 1}, {RATEV_POLL, READ}, {RATEV_POLL, WRITE}, {RATEV_POLL, PEER_HUP}},
         0,
         {{NOTHING, 1 << 3, 0}, {FEED, 1 << 1, 1 << 2}, {HALF, 1 << 4, 1 << 2}}},
        {"polls beside a send",
         {{RATEV_SEND, 1}, {RATEV_POLL, WRITE}, {RATEV_POLL, READ}},
         0,
         {{FILL, 0, 0}, {FEED, 1 << 3, 0}, {DRAIN, 1 << 1 | 1 << 2, 0}}},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *name = rows[i].name;
        int pair[2];
        int32_t results[6];
        int64_t d = ratev_driver_open(8);
        CHECK(name, t_socketpair(pair), 0);
        if (rows[i].steps[0].act == FILL) act(d, FILL, pair);
        unsigned seen = 0, due = 0, may = 0;
        int pushed = 0;
        for (int s = 0; s < 4 && (rows[i].steps[s].ends || rows[i].steps[s].act); s++) {
            for (int first = s || !rows[i].after ? 5 : rows[i].after; pushed < first && rows[i].ops[pushed].opcode; pushed++) {
                struct ratev_op op = {.user = (uint64_t)pushed + 1, .opcode = rows[i].ops[pushed].opcode, .fd = pair[0], .len = rows[i].ops[pushed].len};
                CHECK(name, ratev_driver_push(d, &op, (const uint8_t *)"y", 1), 0);
            }
            seen |= completes(d, results, 1); // they wait before the step
            if (rows[i].steps[s].act != FILL) act(d, rows[i].steps[s].act, pair);
            due |= rows[i].steps[s].ends;
            may |= rows[i].steps[s].may;
            seen |= completes(d, results, 40);
            for (int tries = 0; (seen & due) != due && tries < 100; tries++) seen |= completes(d, results, 20);
            CHECK(name, seen & ~may, due & ~may);
        }
        for (int k = 0; k < 5; k++) {
            if (seen & 1u << (k + 1)) CHECK(name, results[k + 1] > 0, 1);
            CHECK(name, rows[i].ops[k].opcode && !(seen & 1u << (k + 1)), 0);
        }
        t_close(pair[0]);
        t_close(pair[1]);
        CHECK(name, ratev_driver_close(d), 0);
    }
}

// POLL on a pipe's ends: its other end closed is an end to read or an error to write. [iocp]: a pipe
// tells of nothing but READ, and nothing tells of a hang-up alone everywhere.
static void polls_pipe(int64_t d) {
#ifdef _WIN32
#define PIPE_WRITES (-RATEV_EOPNOTSUPP)
#else
#define PIPE_WRITES RATEV_POLL_WRITE
#endif
    enum { OVER = RATEV_POLL_HUP | RATEV_POLL_ERROR };
    static const struct {
        const char *name;
        int end, closes; // the end polled, and whether the other is closed first
        uint32_t asks;
        int32_t want; // one of these events, or an error
    } rows[] = {
        {"poll: a pipe with room", 1, 0, RATEV_POLL_WRITE, PIPE_WRITES},
        {"poll: a pipe whose writer closed", 0, 1, RATEV_POLL_READ, RATEV_POLL_READ | OVER},
        {"poll: a pipe whose reader closed", 1, 1, RATEV_POLL_WRITE, PIPE_WRITES < 0 ? PIPE_WRITES : PIPE_WRITES | OVER},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int fds[2];
        CHECK(rows[i].name, t_pipe(fds), 0);
        if (rows[i].closes) t_close(fds[!rows[i].end]);
        struct call call = {.op = {.opcode = RATEV_POLL, .fd = fds[rows[i].end], .len = rows[i].asks}};
        int32_t result, taken;
        run(d, &call, 1, &result, &taken);
        CHECK(rows[i].name, rows[i].want < 0 ? result == rows[i].want : result > 0 && (result & rows[i].want), 1);
        t_close(fds[rows[i].end]);
        if (!rows[i].closes) t_close(fds[!rows[i].end]);
    }
}

static void *notify_later(void *driver) {
    usleep(20000);
    ratev_driver_notify(*(int64_t *)driver);
    return NULL;
}

static void notify_wakes_wait(int64_t d) {
    // In order: the second row shows the driver re-arms its wake after one is used, and
    // the third that a wait on a full queue still arms it (it hangs if not).
    static const struct {
        const char *name;
        int fill; // queue reads of the empty pipe until push refuses
    } rows[] = {{"notify wakes wait", 0}, {"and again", 0}, {"with the queue full", 1}};
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int queued = 0;
        while (rows[i].fill && queued < 64) {
            struct ratev_op read = {.user = 100 + (uint64_t)queued, .opcode = RATEV_READ, .fd = pipe_fds[0], .len = 1, .offset = -1};
            if (ratev_driver_push(d, &read, NULL, 0) != 0) break;
            queued++;
        }
        pthread_t thread;
        pthread_create(&thread, NULL, notify_later, &d);
        int r = ratev_driver_wait(d, 1);
        CHECK(rows[i].name, r >= 0 || r == -RATEV_EINTR, 1);
        struct ratev_done done[16];
        CHECK("notify is not a completion", ratev_driver_reap(d, done, 16), 0);
        pthread_join(thread, NULL);
        // Let the reads finish.
        CHECK("feed the reads", t_write(pipe_fds[1], "12345678", (size_t)queued), queued);
        for (int left = queued; left > 0;) {
            ratev_driver_wait(d, 1);
            int got = ratev_driver_reap(d, done, 16);
            for (int k = 0; k < got; k++) CHECK("fed read takes", ratev_driver_take(d, done[k].user, NULL, 0), 0);
            left -= got;
        }
    }
}

// A notify ends the next wait that may block, whatever came between: each row's steps, then such a
// wait, by wait_min and by ratev_driver_poll, which returns at once with nothing. The steps: n a notify;
// 0 a wait with min_complete 0; z one with max_ns 0; r a reap; b a wait that may block, which the notify
// before it ends; o, p and q the polls like 0, z and b; c a poll with room for no completion, like z.
static void wakes_kept(int64_t d) {
    static const char *const rows[] = {"n", "n0r", "n0r0r", "nn0r", "nn0r0", "nzr", "nzrz", "nbn", "nbnr", "nbrnr", "nbnr0rz",
                                       "no", "np", "npp", "nnp", "nopc", "ncr", "nqn", "nqnp", "nqnnpr", "nznp"};
    for (size_t i = 0; i < 2 * sizeof rows / sizeof *rows; i++) {
        const char *row = rows[i / 2];
        struct ratev_done done[4];
        for (const char *step = row; *step; step++) {
            switch (*step) {
            case 'n': CHECK(row, ratev_driver_notify(d), 0); break;
            case '0': CHECK(row, ratev_driver_wait(d, 0) >= 0, 1); break;
            case 'z': CHECK(row, ratev_driver_wait_min(d, 1, 0, 0) >= 0, 1); break;
            case 'r': CHECK(row, ratev_driver_reap(d, done, 4), 0); break;
            case 'b': CHECK(row, ratev_driver_wait_min(d, 1, 0, 5000000000) >= 0, 1); break;
            case 'o': CHECK(row, ratev_driver_poll(d, done, 4, 0, 0, -1), 0); break;
            case 'p': CHECK(row, ratev_driver_poll(d, done, 4, 1, 0, 0), 0); break;
            case 'q': CHECK(row, ratev_driver_poll(d, done, 4, 1, 0, 5000000000), 0); break;
            case 'c': CHECK(row, ratev_driver_poll(d, NULL, 0, 1, 0, 0), 0); break;
            }
        }
        uint64_t start = ratev_clock_ns();
        if (i % 2) CHECK(row, ratev_driver_poll(d, done, 4, 1, 0, 2000000000), 0);
        else CHECK(row, ratev_driver_wait_min(d, 1, 0, 2000000000) >= 0, 1);
        CHECK(row, ratev_clock_ns() - start < 1000000000, 1);
        CHECK(row, ratev_driver_reap(d, done, 4), 0);
    }
}

// ratev_driver_poll's completions: each row pushes `nops` NOPs, then polls with room for `cap`, for
// `min_complete`, and no time bound: a call that blocks for what another left ready would hang.
static void poll_reaps(int64_t d) {
    static const struct {
        const char *name;
        int nops;
        size_t cap;
        uint32_t min_complete;
        int want;
    } rows[] = {
        {"poll submits and reaps", 1, 4, 1, 1},
        {"poll reaps no more than cap", 3, 2, 3, 2},
        {"what is left is ready at once", 0, 4, 1, 1},
        {"no room reaps nothing", 1, 0, 1, 0},
        {"and loses nothing", 0, 4, 1, 1},
        {"it counts what was ready before", 1, 1, 1, 1},
        {"more than was asked for", 4, 8, 1, 4},
        {"nothing in flight, nothing asked", 0, 4, 0, 0},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        struct ratev_op nop = {.user = 7, .opcode = RATEV_NOP};
        struct ratev_done done[8];
        for (int k = 0; k < rows[i].nops; k++) CHECK(rows[i].name, ratev_driver_push(d, &nop, NULL, 0), 0);
        // [epoll], [kqueue], [iocp] a NOP completes as it is submitted; [uring] so does the kernel's.
        int n = ratev_driver_poll(d, done, rows[i].cap, rows[i].min_complete, 0, -1);
        CHECK(rows[i].name, n, rows[i].want);
        for (int k = 0; k < n; k++) CHECK(rows[i].name, done[k].user == 7 && done[k].result == 0, 1);
    }
}

// The backend this process runs on, as ratev_driver_info names it.
#ifdef __linux__
static int on_uring(void);
#define BACKEND (on_uring() ? RATEV_BACKEND_URING : RATEV_BACKEND_EPOLL)
#elif defined(_WIN32)
#define BACKEND RATEV_BACKEND_IOCP
#else
#define BACKEND RATEV_BACKEND_KQUEUE
#endif

// ratev_driver_info: the backend, and the time waits blocked since the first call, on a driver of its own.
static void infos(void) {
    int64_t d = ratev_driver_open(8);
    struct { struct ratev_info info; uint8_t newer[8]; } later = {.newer = "newer"};
    struct ratev_info info = {0};
    struct ratev_done done[8];
    CHECK("info: too small", ratev_driver_info(d, &info, sizeof info - 1), -RATEV_EINVAL);
    CHECK("info: nowhere", ratev_driver_info(d, NULL, sizeof info), -RATEV_EINVAL);
    CHECK("a wait before the count", ratev_driver_poll(d, done, 8, 1, 0, MS(20)), 0);
    CHECK("info", ratev_driver_info(d, &info, sizeof info), sizeof info);
    CHECK("info: the backend", info.backend, BACKEND);
    // Only Linux falls back, and only unforced.
    CHECK("info: the fallback", info.fallback == -RATEV_EPERM || info.fallback == -RATEV_ENOSYS,
          info.backend == RATEV_BACKEND_EPOLL && !getenv("RATEV_BACKEND"));
    CHECK("info: the first call starts the count", info.idle_ns, 0);
    CHECK("info: a newer binding's struct", ratev_driver_info(d, &later.info, sizeof later), sizeof info);
    CHECK("info: past what it filled", memcmp(later.newer, "newer", 6), 0);
    // Blocked 50 ms: by a wait, by a poll. Neither polls with no time nor ops that complete at once block.
    for (int k = 0; k < 2; k++) {
        uint64_t was = info.idle_ns, start = ratev_clock_ns();
        if (k) CHECK("a blocking poll", ratev_driver_poll(d, done, 8, 1, 0, MS(50)), 0);
        else CHECK("a blocking wait", ratev_driver_wait_min(d, 1, 0, MS(50)) >= 0, 1);
        uint64_t took = ratev_clock_ns() - start;
        ratev_driver_info(d, &info, sizeof info);
        CHECK("info: the time blocked", info.idle_ns - was >= 40000000 && info.idle_ns - was <= took, 1);
    }
    uint64_t was = info.idle_ns;
    for (int k = 0; k < 100; k++) {
        struct ratev_op nop = {.opcode = RATEV_NOP};
        CHECK("a poll with no time", ratev_driver_poll(d, done, 8, 1, 0, 0), 0);
        ratev_driver_push(d, &nop, NULL, 0);
        CHECK("a nop at once", ratev_driver_poll(d, done, 8, 1, 0, -1), 1);
    }
    ratev_driver_info(d, &info, sizeof info);
    CHECK("info: work is not idle", info.idle_ns, was);
    CHECK("close", ratev_driver_close(d), 0);
    CHECK("info: a closed driver", ratev_driver_info(d, &info, sizeof info), -RATEV_EBADF);
}

// wait_min (CONTRACT.md §9): one row's arrivals, a byte on each of two socket pairs at so
// many ms (0: none), each for a RECV pushed first (users 1 and 2), and a notify at
// `notify_ms` (0: none), all from another thread; then one wait_min, which must reap
// `reaped` of the RECVs and take between `low` and `high` µs. The rest are then waited out.
// Bytes, not TIMEOUTs: [uring] a TIMEOUT that fires ends any wait. Timings have room for a
// loaded machine.

struct gather {
    const char *name;
    int arrivals[2];
    int notify_ms;
    uint32_t min_complete, min_usec;
    int64_t max_ns;
    int reaped;
    uint64_t low, high;
};

struct feed {
    const struct gather *row;
    int64_t d;
    int fds[2][2];
    uint64_t start;
};

// Writes each arrival's byte and makes the notify, in time order, timed on ratev_clock_ns from
// `start`: the clock wait_min and the check keep. usleep keeps another, which on macOS ran
// 6 ms short of it in 30.
static void *feeder(void *arg) {
    struct feed *f = arg;
    int at[3] = {f->row->arrivals[0], f->row->arrivals[1], f->row->notify_ms};
    for (int done = 0; done < 3; done++) {
        int next = -1;
        for (int k = 0; k < 3; k++) {
            if (at[k] && (next < 0 || at[k] < at[next])) next = k;
        }
        if (next < 0) break;
        uint64_t due = f->start + (uint64_t)at[next] * 1000000;
        for (uint64_t now; (now = ratev_clock_ns()) < due;) usleep((useconds_t)((due - now + 999) / 1000));
        at[next] = 0;
        if (next < 2) t_write(f->fds[next][1], "x", 1);
        else ratev_driver_notify(f->d);
    }
    return NULL;
}

// Each row twice: by wait_min and reap, and by ratev_driver_poll.
static void gathers(int64_t d, const struct gather *rows, size_t n) {
    for (size_t i = 0; i < 2 * n; i++) {
        const struct gather *row = &rows[i / 2];
        struct feed f = {row, d, {{-1, -1}, {-1, -1}}, 0};
        int32_t results[3] = {0, row->arrivals[0] ? NOT_YET : 0, row->arrivals[1] ? NOT_YET : 0};
        for (int k = 0; k < 2; k++) {
            if (!row->arrivals[k]) continue;
            CHECK(row->name, t_socketpair(f.fds[k]), 0);
            struct ratev_op recv = {.user = (uint64_t)k + 1, .opcode = RATEV_RECV, .fd = f.fds[k][0], .len = 1};
            CHECK(row->name, ratev_driver_push(d, &recv, NULL, 0), 0);
        }
        // The RECVs go in before the clock starts.
        ratev_driver_wait(d, 0);
        pthread_t thread;
        f.start = ratev_clock_ns();
        pthread_create(&thread, NULL, feeder, &f);
        struct ratev_done done[4];
        int got = i % 2 ? ratev_driver_poll(d, done, 4, row->min_complete, row->min_usec, row->max_ns)
                        : ratev_driver_wait_min(d, row->min_complete, row->min_usec, row->max_ns);
        uint64_t took = (ratev_clock_ns() - f.start) / 1000;
        CHECK(row->name, got >= 0, 1);
        if (i % 2 == 0) got = ratev_driver_reap(d, done, 4);
        for (int k = 0; k < got; k++) {
            results[done[k].user] = done[k].result;
            ratev_driver_take(d, done[k].user, NULL, 0);
        }
        CHECK(row->name, got, row->reaped);
        if (took < row->low || took > row->high) {
            __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
            fprintf(stderr, "FAIL %s: took %llu us, want %llu to %llu\n", row->name, (unsigned long long)took, (unsigned long long)row->low, (unsigned long long)row->high);
        }
        until(d, results, 2, 0, NULL, 0);
        pthread_join(thread, NULL);
        for (int k = 0; k < 2; k++) {
            if (f.fds[k][0] >= 0) t_close(f.fds[k][0]);
            if (f.fds[k][1] >= 0) t_close(f.fds[k][1]);
        }
    }
}

static void waits_min(int64_t d) {
    static const struct gather rows[] = {
        {"wait_min: min_complete reached", {5, 30}, 0, 2, 0, MS(5000), 2, 25000, 1000000},
        {"wait_min: a ready one waits at most min_usec", {5, 500}, 0, 2, 20000, MS(5000), 1, 4000, 400000},
        {"wait_min: one alone wakes within min_usec", {30}, 0, 8, 5000, MS(5000), 1, 25000, 400000},
        {"wait_min: max_ns ends it with none", {0}, 0, 1, 1000, MS(30), 0, 29000, 400000},
        {"wait_min: max_ns ends it before min_usec", {0}, 0, 8, 500000, MS(30), 0, 29000, 400000},
        {"wait_min: a notify ends it", {0}, 20, 8, 1000, MS(5000), 0, 15000, 1000000},
        // Under a millisecond: [iocp] rounds up to one, so only the floor is exact everywhere.
        {"wait_min: max_ns ends it within a millisecond", {0}, 0, 1, 0, 400000, 0, 400, 150000},
        {"wait_min: max_ns 0 never blocks", {0}, 0, 8, 1000, 0, 0, 0, 150000},
        {"wait_min: min_complete 0 never blocks", {200}, 0, 0, 1000, MS(1000), 0, 0, 150000},
    };
    gathers(d, rows, sizeof rows / sizeof *rows);
    uint64_t before = ratev_clock_ns();
    usleep(10000);
    CHECK("the clock goes on", ratev_clock_ns() - before >= 9000000, 1);
}

// Every owner-only call from another thread, on a live handle: each must refuse.
static void *intrude(void *driver) {
    int64_t d = *(int64_t *)driver;
    struct ratev_op nop = {.opcode = RATEV_NOP};
    struct ratev_done done[1];
    CHECK("push from another thread", ratev_driver_push(d, &nop, NULL, 0), -RATEV_EBADF);
    CHECK("wait from another thread", ratev_driver_wait(d, 0), -RATEV_EBADF);
    CHECK("reap from another thread", ratev_driver_reap(d, done, 1), -RATEV_EBADF);
    CHECK("poll from another thread", ratev_driver_poll(d, done, 1, 0, 0, 0), -RATEV_EBADF);
    struct ratev_info info;
    CHECK("info from another thread", ratev_driver_info(d, &info, sizeof info), -RATEV_EBADF);
    CHECK("take from another thread", ratev_driver_take(d, 0, NULL, 0), -RATEV_EBADF);
    CHECK("close from another thread", ratev_driver_close(d), -RATEV_EBADF);
    CHECK("notify from another thread", ratev_driver_notify(d), 0);
    return NULL;
}

// Opens a driver and exits without closing it.
static void *open_and_exit(void *driver) {
    *(int64_t *)driver = ratev_driver_open(8);
    return NULL;
}

static void handles(int64_t d) {
    pthread_t thread;
    pthread_create(&thread, NULL, intrude, &d);
    pthread_join(thread, NULL);
    // An owner that exited leaves its driver open and owned by nobody: a new thread,
    // likely on the dead one's stack and thread-locals, must not inherit it.
    int64_t orphan = -1;
    pthread_create(&thread, NULL, open_and_exit, &orphan);
    pthread_join(thread, NULL);
    CHECK("open on a thread that exits", orphan >= 0, 1);
    pthread_create(&thread, NULL, intrude, &orphan);
    pthread_join(thread, NULL);
    // The notify above left a wake pending; use it up.
    ratev_driver_wait(d, 1);
    struct ratev_done done[4];
    ratev_driver_reap(d, done, 4);

    struct ratev_op nop = {.opcode = RATEV_NOP};
    int64_t made_up[] = {-1, 0x7fffffff, (int64_t)0xffff << 32};
    for (size_t i = 0; i < sizeof made_up / sizeof *made_up; i++) {
        CHECK("made-up handle push", ratev_driver_push(made_up[i], &nop, NULL, 0), -RATEV_EBADF);
        CHECK("made-up handle notify", ratev_driver_notify(made_up[i]), -RATEV_EBADF);
    }

    int64_t other = ratev_driver_open(8);
    CHECK("open another", other >= 0, 1);
    CHECK("close it", ratev_driver_close(other), 0);
    CHECK("closed handle push", ratev_driver_push(other, &nop, NULL, 0), -RATEV_EBADF);
    CHECK("closed handle wait", ratev_driver_wait(other, 0), -RATEV_EBADF);
    CHECK("closed handle reap", ratev_driver_reap(other, done, 4), -RATEV_EBADF);
    CHECK("closed handle poll", ratev_driver_poll(other, done, 4, 1, 0, -1), -RATEV_EBADF);
    CHECK("closed handle notify", ratev_driver_notify(other), -RATEV_EBADF);
    CHECK("closed twice", ratev_driver_close(other), -RATEV_EBADF);
    int64_t again = ratev_driver_open(8);
    CHECK("reopen", again >= 0, 1);
    CHECK("stale handle after reuse", ratev_driver_push(other, &nop, NULL, 0), -RATEV_EBADF);
    CHECK("close reopened", ratev_driver_close(again), 0);
}

// Opens a driver into `d` and finds the fds it opened for itself: those open after the
// open that weren't before. Returns their count, at most 4.
static int open_with_fds(int64_t *d, int *fds) {
    static char open_before[T_FD_END / T_FD_STEP];
    int n = 0;
    for (int fd = 0; fd < T_FD_END; fd += T_FD_STEP) open_before[fd / T_FD_STEP] = t_open(fd);
    *d = ratev_driver_open(8);
    CHECK("open for driver fds", *d >= 0, 1);
    for (int fd = 0; fd < T_FD_END && n < 4; fd += T_FD_STEP) {
        if (!open_before[fd / T_FD_STEP] && t_open(fd)) fds[n++] = fd;
    }
    CHECK("driver holds fds", n > 0, 1);
    return n;
}

// The fds two drivers open for themselves. An op on its own driver's fd, any op, and a
// CLOSE pushed on the other driver, and ratev_close, must refuse, or notify could write
// into whatever socket reuses the number. (`across` marks the rows the other driver
// refuses too: the rest only read the fd.) Then both drivers still wake and run, and
// closing an fd of the caller's still works.
static void driver_fds(void) {
    static const struct {
        const char *name;
        struct ratev_op op;
        int across;
    } rows[] = {
        {"close driver fd", {.opcode = RATEV_CLOSE}, 1},
        {"read driver fd", {.opcode = RATEV_READ, .len = 8, .offset = -1}, 0},
        {"readable driver fd", {.opcode = RATEV_READABLE}, 0},
        {"nop naming driver fd", {.opcode = RATEV_NOP}, 0},
    };
    int64_t d[2];
    int fds[2][4], n[2];
    for (int k = 0; k < 2; k++) n[k] = open_with_fds(&d[k], fds[k]);
    for (int pusher = 0; pusher < 2; pusher++) {
        for (int k = 0; k < 2; k++) {
            for (int f = 0; f < n[k]; f++) {
                for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
                    if (pusher != k && !rows[i].across) continue;
                    char name[64];
                    snprintf(name, sizeof name, "%s, %s", rows[i].name, pusher == k ? "own" : "other's");
                    struct ratev_op op = rows[i].op;
                    op.fd = fds[k][f];
                    CHECK(name, ratev_driver_push(d[pusher], &op, NULL, 0), -RATEV_EBADF);
                }
            }
        }
    }
    for (int k = 0; k < 2; k++) {
        for (int f = 0; f < n[k]; f++) {
            CHECK("ratev_close driver fd", ratev_close(fds[k][f]), -RATEV_EBADF);
            CHECK("driver fd still open", t_open(fds[k][f]), 1);
        }
        CHECK("notify after", ratev_driver_notify(d[k]), 0);
        int r = ratev_driver_wait(d[k], 1);
        CHECK("notify still wakes", r >= 0 || r == -RATEV_EINTR, 1);
        struct call nop = {.op = {.opcode = RATEV_NOP}};
        int32_t result = 1, taken;
        run(d[k], &nop, 1, &result, &taken);
        CHECK("ring still runs", result, 0);
    }
    int32_t result = 1, taken;
    int spare = t_dup(pipe_fds[0]);
    struct call close_op = {.op = {.opcode = RATEV_CLOSE, .fd = spare}};
    run(d[0], &close_op, 1, &result, &taken);
    CHECK("close op on a caller's fd", result, 0);
    spare = t_dup(pipe_fds[0]);
    CHECK("ratev_close on a caller's fd", ratev_close(spare), 0);
    CHECK("ratev_close twice", ratev_close(spare), -RATEV_EBADF);
    for (int k = 0; k < 2; k++) CHECK("close driver-fd driver", ratev_driver_close(d[k]), 0);
}

// notify racing close, many at once: owner threads each open, use and close drivers in a
// loop, publishing each handle, while hammer threads notify every published handle. Run
// under TSan too: make -C sys test OUT=build/tsan CC=clang CFLAGS='-g -O1 -fsanitize=thread'.
// CLOSEs queued on numbers the caller closes before the wait, and a new driver then takes: each
// fails, and the new driver keeps its fds. [uring] the kernel closes them, checked at push alone.
static void late_close(int64_t d) {
#ifdef __linux__
    if (on_uring()) return;
#endif
    int numbers[4], fds[4];
    int32_t results[5] = {0, NOT_YET, NOT_YET, NOT_YET, NOT_YET};
    for (int k = 0; k < 4; k++) {
        numbers[k] = t_dup(pipe_fds[0]);
        struct ratev_op close = {.user = (uint64_t)k + 1, .opcode = RATEV_CLOSE, .fd = numbers[k]};
        CHECK("late close: push", ratev_driver_push(d, &close, NULL, 0), 0);
    }
    for (int k = 0; k < 4; k++) CHECK("late close: ratev_close", ratev_close(numbers[k]), 0);
    int64_t other;
    int n = open_with_fds(&other, fds);
    until(d, results, 4, 0, NULL, 0);
    for (int k = 0; k < 4; k++) CHECK("late close: refused", results[k + 1], -RATEV_EBADF);
    for (int j = 0; j < n; j++) CHECK("late close: the driver's fd is open", t_open(fds[j]), 1);
    CHECK("late close: notify", ratev_driver_notify(other), 0);
    CHECK("late close: the driver still wakes", ratev_driver_wait(other, 1) >= 0, 1);
    CHECK("late close: close", ratev_driver_close(other), 0);
}

#ifndef _WIN32
// Closes on several threads, each number closed twice, as a caller's mistake would, while drivers open,
// wake themselves and close: no close may hit a driver's fd (CONTRACT.md §12), whose notify would then fail
// or never end the wait. A closer's socket may be hit by another's second close, so what its closes give
// says nothing.
enum { CLOSING = 4, OPENING = 2, OPENS = 300 };
// TSan calls the mistake what it is, a race, and may lose its symbolizer's pipe to it: once each there.
#if defined(__SANITIZE_THREAD__)
#define TIMES 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define TIMES 1
#endif
#endif
#ifndef TIMES
#define TIMES 2
#endif
static int opening;
static void *close_twice(void *unused) {
    while (__atomic_load_n(&opening, __ATOMIC_RELAXED)) {
        int pair[2];
        if (t_socketpair(pair)) continue;
        for (int k = 0; k < 2 * TIMES; k++) ratev_close(pair[k / TIMES]);
    }
    return unused;
}
static void *open_and_wake(void *unused) {
    const char *name = "closes race a driver's fds";
    for (int i = 0; i < OPENS; i++) {
        int64_t d = ratev_driver_open(8);
        CHECK(name, d >= 0, 1);
        if (d < 0) break;
        CHECK(name, ratev_driver_notify(d), 0);
        uint64_t start = ratev_clock_ns();
        CHECK(name, ratev_driver_wait_min(d, 1, 0, 5000000000) >= 0, 1);
        CHECK(name, ratev_clock_ns() - start < 4000000000, 1);
        CHECK(name, ratev_driver_close(d), 0);
    }
    __atomic_sub_fetch(&opening, 1, __ATOMIC_RELAXED);
    return unused;
}
static void closes_race_drivers(void) {
    // In a child: a second close may hit any file of the process's but a driver's.
    pid_t child = fork_test();
    if (child) {
        joined("closes race a driver's fds", child);
        return;
    }
    pthread_t threads[CLOSING + OPENING];
    opening = OPENING;
    for (int i = 0; i < CLOSING + OPENING; i++) pthread_create(&threads[i], NULL, i < OPENING ? open_and_wake : close_twice, NULL);
    for (int i = 0; i < CLOSING + OPENING; i++) pthread_join(threads[i], NULL);
    _exit(failures != 0);
}

// A close that lingers for a second holds up no notify, by ratev_close or a CLOSE.
struct lingering {
    int fd, pushes;
};
static void *close_lingering(void *arg) {
    struct lingering *l = arg;
    if (!l->pushes) {
        ratev_close(l->fd);
        return NULL;
    }
    int64_t d = ratev_driver_open(8);
    struct call close = {.op = {.opcode = RATEV_CLOSE, .fd = l->fd}};
    int32_t result, taken;
    run(d, &close, 1, &result, &taken);
    ratev_driver_close(d);
    return NULL;
}

static void lingers(int64_t d) {
    static const char *const names[] = {"ratev_close lingers", "CLOSE lingers"};
    for (int pushes = 0; pushes < 2; pushes++) {
        const char *name = names[pushes];
        struct ratev_addr at;
        int listener = ratev_tcp_listen(0x7f000001, 0, 4), client = ratev_tcp_socket();
        CHECK(name, ratev_local_addr(listener, &at, sizeof at), 0);
        struct call connect = {.op = {.opcode = RATEV_CONNECT, .fd = client}, .in = &at, .in_len = sizeof at};
        int32_t result, taken;
        run(d, &connect, 1, &result, &taken);
        int server = accepted(d, listener);
        t_fill(client);
        struct linger one = {1, 1};
        CHECK(name, setsockopt(client, SOL_SOCKET, SO_LINGER, &one, sizeof one), 0);
        struct lingering l = {client, pushes};
        pthread_t thread;
        pthread_create(&thread, NULL, close_lingering, &l);
        // Notifies until the close is surely under way, and well before it ends.
        uint64_t start = ratev_clock_ns(), longest = 0;
        for (uint64_t now = start, after; now - start < 400000000; now = after) {
            CHECK(name, ratev_driver_notify(d), 0);
            after = ratev_clock_ns();
            longest = after - now > longest ? after - now : longest;
            usleep(1000);
            after = ratev_clock_ns();
        }
        CHECK(name, longest < 300000000, 1);
        pthread_join(thread, NULL);
        t_close(server);
        t_close(listener);
    }
    // The notifies' wake.
    ratev_driver_wait_min(d, 1, 0, 1000000);
    struct ratev_done done;
    CHECK("lingers: nothing to reap", ratev_driver_reap(d, &done, 1), 0);
}

// The fds a Unix peer sends with its datagrams: RECVMSG closes them, and no other receive gets any.
// Fifty more would stay open per row otherwise.
static void passed_fds(int64_t d) {
    static const struct {
        const char *name;
        uint32_t opcode;
        size_t sent; // fds with each datagram: 80 are more than a RECVMSG has room for
    } rows[] = {
        {"recvmsg with ten fds", RATEV_RECVMSG, 10},
        {"recvmsg with too many", RATEV_RECVMSG, 80},
        {"recvfrom with ten fds", RATEV_RECVFROM, 10},
        {"recv with ten fds", RATEV_RECV, 10},
        {"recv_dgram with ten fds", RATEV_RECV_DGRAM, 10},
        {"read with ten fds", RATEV_READ, 10},
    };
    int pair[2];
    CHECK("passed fds: pair", socketpair(AF_UNIX, SOCK_DGRAM, 0, pair), 0);
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int before = 0, after = 0;
        for (int fd = 0; fd < T_FD_END; fd++) before += t_open(fd);
        for (int round = 0; round < 5; round++) {
            _Alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(80 * sizeof(int))] = {0};
            struct iovec iov = {"x", 1};
            struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = CMSG_SPACE(rows[i].sent * sizeof(int))};
            struct cmsghdr *c = CMSG_FIRSTHDR(&m);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(rows[i].sent * sizeof(int));
            for (size_t k = 0; k < rows[i].sent; k++) memcpy(CMSG_DATA(c) + k * sizeof(int), &pipe_fds[0], sizeof(int));
            CHECK(rows[i].name, (int)sendmsg(pair[1], &m, 0), 1);
            struct call receive = {.op = {.opcode = rows[i].opcode, .fd = pair[0], .len = 8, .offset = -1}};
            int32_t result, taken;
            run(d, &receive, 1, &result, &taken);
            CHECK(rows[i].name, result, 1);
        }
        for (int fd = 0; fd < T_FD_END; fd++) after += t_open(fd);
        CHECK(rows[i].name, after, before);
    }
    t_close(pair[0]);
    t_close(pair[1]);
}

// A write or send to a pipe or socket nobody reads ends in an error and raises no SIGPIPE, in a
// child that leaves it at its default, death; and leaves none pending where the child blocks it.
// [uring] a WRITE needs the kernel's RWF_NOSIGNAL (6.18): without it these rows are skipped.
static void broken_pipe(void) {
    enum end { PIPE, UNIX, TCP };
    static const struct {
        const char *name;
        uint32_t opcode;
        enum end end;
        int blocks;
    } rows[] = {
        {"WRITE to a broken pipe", RATEV_WRITE, PIPE, 0},
        {"WRITE to a broken pipe, SIGPIPE blocked", RATEV_WRITE, PIPE, 1},
        {"WRITE to a closed socket", RATEV_WRITE, UNIX, 0},
        {"WRITE to a reset connection", RATEV_WRITE, TCP, 0},
        {"SEND to a closed socket", RATEV_SEND, UNIX, 0},
        {"SEND to a reset connection", RATEV_SEND, TCP, 0},
        {"SEND_ZC to a reset connection", RATEV_SEND_ZC, TCP, 0},
    };
    int quiet = 1;
#ifdef __linux__
    if (on_uring()) {
        struct iovec iov = {"", 1};
        quiet = syscall(__NR_pwritev2, pipe_fds[1], &iov, 1, -1L, -1L, 0x100) == 1;
        char byte;
        if (quiet) CHECK("the probe's byte", t_read(pipe_fds[0], &byte, 1), 1);
    }
#endif
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        if (rows[i].opcode == RATEV_WRITE && !quiet) {
            fprintf(stderr, "skip %s: this kernel has no RWF_NOSIGNAL\n", rows[i].name);
            continue;
        }
        pid_t child = fork_test();
        if (child) {
            joined(rows[i].name, child);
            continue;
        }
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGPIPE);
        signal(SIGPIPE, SIG_DFL);
        if (rows[i].blocks) sigprocmask(SIG_BLOCK, &set, NULL);
        int64_t d = ratev_driver_open(8);
        int fds[2];
        if (rows[i].end == TCP) {
            struct ratev_addr at;
            int listener = ratev_tcp_listen(0x7f000001, 0, 4);
            fds[1] = ratev_tcp_socket();
            ratev_local_addr(listener, &at, sizeof at);
            struct call connect = {.op = {.opcode = RATEV_CONNECT, .fd = fds[1]}, .in = &at, .in_len = sizeof at};
            int32_t result, taken;
            run(d, &connect, 1, &result, &taken);
            fds[0] = accepted(d, listener);
        } else {
            CHECK(rows[i].name, rows[i].end == PIPE ? t_pipe(fds) : t_socketpair(fds), 0);
        }
        t_close(fds[0]);
        // A connection takes a send or two before its peer's reset comes.
        int32_t result = 1, taken;
        for (int tries = 0; result >= 0 && tries < 100; tries++) {
            struct call put = {.op = {.opcode = rows[i].opcode, .fd = fds[1], .offset = -1}, .in = "x", .in_len = 1};
            run(d, &put, 1, &result, &taken);
            if (result >= 0) usleep(1000);
            if (result == -RATEV_ECONNRESET) result = 0; // the reset once, then EPIPE
        }
        CHECK(rows[i].name, result, -RATEV_EPIPE);
        sigpending(&set);
        CHECK(rows[i].name, sigismember(&set, SIGPIPE), 0);
        CHECK(rows[i].name, ratev_driver_close(d), 0);
        _exit(failures != 0);
    }
}

// A signal ends a ratev_driver_poll with -EINTR, and uses no notify up: one that comes after ends the
// next. With a completion ready it gives that instead.
static void no_op(int sig) {
    (void)sig;
}
static void *signal_later(void *thread) {
    usleep(30000);
    pthread_kill(*(pthread_t *)thread, SIGUSR1);
    return NULL;
}
static void signalled(int64_t d) {
    struct sigaction handler = {.sa_handler = no_op}, was;
    sigaction(SIGUSR1, &handler, &was);
    pthread_t self = pthread_self(), thread;
    struct ratev_done done[4];
    pthread_create(&thread, NULL, signal_later, &self);
    CHECK("a signal ends a poll", ratev_driver_poll(d, done, 4, 1, 0, 5000000000), -RATEV_EINTR);
    pthread_join(thread, NULL);
    CHECK("notify after a signal", ratev_driver_notify(d), 0);
    uint64_t start = ratev_clock_ns();
    CHECK("a notify after a signal", ratev_driver_poll(d, done, 4, 1, 0, 2000000000), 0);
    CHECK("a notify after a signal", ratev_clock_ns() - start < 1000000000, 1);
    struct ratev_op nop = {.user = 7, .opcode = RATEV_NOP};
    CHECK("push", ratev_driver_push(d, &nop, NULL, 0), 0);
    pthread_create(&thread, NULL, signal_later, &self);
    CHECK("a completion beside a signal", ratev_driver_poll(d, done, 4, 2, 0, 5000000000), 1);
    pthread_join(thread, NULL);
    sigaction(SIGUSR1, &was, NULL);
}

static size_t drained;
static void *drain_terminal(void *master) {
    static char bytes[4096];
    // The timer's signals are the other thread's, or they would end these reads.
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, NULL);
    for (long n; (n = t_read(*(int *)master, bytes, sizeof bytes)) > 0;) __atomic_add_fetch(&drained, (size_t)n, __ATOMIC_RELAXED);
    return NULL;
}

// WRITEs to a terminal while signals keep coming, in a child, whose timer they are: a signal ends some
// before they moved a byte, which nobody cancelled. Each gives its count, and each byte goes once.
static void interrupted_writes(void) {
    const char *name = "WRITE under signals";
    pid_t child = fork_test();
    if (child) {
        joined(name, child);
        return;
    }
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(name, master >= 0 && !grantpt(master) && !unlockpt(master), 1);
    int terminal = open(ptsname(master), O_RDWR | O_NOCTTY);
    struct termios raw;
    CHECK(name, tcgetattr(terminal, &raw), 0);
    cfmakeraw(&raw);
    CHECK(name, tcsetattr(terminal, TCSANOW, &raw), 0);
    pthread_t thread;
    pthread_create(&thread, NULL, drain_terminal, &master);
    sigaction(SIGALRM, &(struct sigaction){.sa_handler = no_op}, NULL);
    struct itimerval every = {{0, 50}, {0, 50}};
    setitimer(ITIMER_REAL, &every, NULL);
    int64_t d = ratev_driver_open(8);
    static const uint8_t bytes[8000];
    size_t sent = 0;
    int refused = 0;
    for (int i = 0; i < 4000 && !refused; i++) {
        struct ratev_op op = {.user = 1, .opcode = RATEV_WRITE, .fd = terminal, .offset = -1};
        CHECK(name, ratev_driver_push(d, &op, bytes, sizeof bytes), 0);
        struct ratev_done done;
        while (ratev_driver_reap(d, &done, 1) != 1) ratev_driver_wait_min(d, 1, 0, 1000000000);
        ratev_driver_take(d, 1, NULL, 0);
        if (done.result > 0) sent += (size_t)done.result;
        else refused = done.result ? done.result : 1;
    }
    CHECK(name, refused, 0);
    for (int ms = 0; ms < 5000 && __atomic_load_n(&drained, __ATOMIC_RELAXED) < sent; ms++) usleep(1000);
    CHECK("WRITE under signals: each byte once", __atomic_load_n(&drained, __ATOMIC_RELAXED), sent);
    CHECK(name, ratev_driver_close(d), 0);
    _exit(failures != 0);
}

// A fork: the child has none of the parent's drivers. Every call on the inherited handle gives -EBADF
// there, a driver of its own works, and the parent's queue is as it was. The child's drivers take the
// parent's slots, `lender`'s the second, and lend on from their serials: an inherited id frees nothing.
static void forks(int64_t d) {
    struct ratev_op nop = {.user = 1, .opcode = RATEV_NOP};
    CHECK("fork: the parent's op", ratev_driver_push(d, &nop, NULL, 0), 0);
    int64_t lender = ratev_driver_open(8);
    uint64_t lent;
    static uint8_t *inherited; // the child leaks it, by contract: static, so LeakSanitizer still finds it held
    CHECK("fork: the parent's buffer", ratev_buf_alloc(lender, 64, &lent, &inherited), 0);
    pid_t child = fork_test();
    if (child == 0) {
        struct ratev_done done;
        CHECK("push in the child", ratev_driver_push(d, &nop, NULL, 0), -RATEV_EBADF);
        CHECK("wait in the child", ratev_driver_wait(d, 0), -RATEV_EBADF);
        CHECK("reap in the child", ratev_driver_reap(d, &done, 1), -RATEV_EBADF);
        CHECK("take in the child", ratev_driver_take(d, 1, NULL, 0), -RATEV_EBADF);
        CHECK("notify in the child", ratev_driver_notify(d), -RATEV_EBADF);
        CHECK("close in the child", ratev_driver_close(d), -RATEV_EBADF);
        int64_t own = ratev_driver_open(8);
        struct call call = {.op = {.opcode = RATEV_NOP}};
        int32_t result = 1, taken;
        run(own, &call, 1, &result, &taken);
        CHECK("the child's own driver", result, 0);
        int64_t heir = ratev_driver_open(8);
        uint64_t id;
        uint8_t *bytes;
        CHECK("the child's buffer", ratev_buf_alloc(heir, 64, &id, &bytes), 0);
        CHECK("the slot is the parent's", (uint32_t)heir, (uint32_t)lender);
        CHECK("the parent's id in the child", ratev_buf_free(heir, lent), -RATEV_ENOENT);
        CHECK("the child's own id", ratev_buf_free(heir, id), 0);
        CHECK("its close", ratev_driver_close(own) | ratev_driver_close(heir), 0);
        _exit(failures != 0);
    }
    joined("fork", child);
    CHECK("fork: the lender's close", ratev_driver_close(lender), 0);
    nop.user = 2;
    CHECK("fork: the parent's next op", ratev_driver_push(d, &nop, NULL, 0), 0);
    int32_t results[3] = {0, NOT_YET, NOT_YET};
    until(d, results, 2, 0, NULL, 0);
    CHECK("fork: the parent's ops", results[1] | results[2], 0);
}
#else
static void closes_race_drivers(void) {}
static void lingers(int64_t d) {
    (void)d;
}
static void passed_fds(int64_t d) {
    (void)d;
}
static void broken_pipe(void) {}
static void signalled(int64_t d) {
    (void)d;
}
static void interrupted_writes(void) {}
static void forks(int64_t d) {
    (void)d;
}
#endif

#define OWNERS 8
#define HAMMERS 4
static int64_t published[OWNERS];
static int stop;

static void *own(void *index) {
    int64_t *slot = &published[(intptr_t)index];
    struct ratev_op nop = {.opcode = RATEV_NOP};
    struct ratev_done done[4];
    for (int round = 0; round < 200; round++) {
        int64_t d = ratev_driver_open(4);
        CHECK("open under notify", d >= 0, 1);
        __atomic_store_n(slot, d, __ATOMIC_RELAXED);
        CHECK("push under notify", ratev_driver_push(d, &nop, NULL, 0), 0);
        ratev_driver_wait(d, 1);
        ratev_driver_reap(d, done, 4);
        CHECK("close under notify", ratev_driver_close(d), 0);
    }
    return NULL;
}

static void *hammer(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        for (int i = 0; i < OWNERS; i++) {
            int r = ratev_driver_notify(__atomic_load_n(&published[i], __ATOMIC_RELAXED));
            if (r != 0 && r != -RATEV_EBADF) CHECK("notify during close", r, 0);
        }
    }
    return NULL;
}

static void notify_races_close(void) {
    for (int i = 0; i < OWNERS; i++) published[i] = -1;
    pthread_t owners[OWNERS], hammers[HAMMERS];
    for (int i = 0; i < HAMMERS; i++) pthread_create(&hammers[i], NULL, hammer, NULL);
    for (intptr_t i = 0; i < OWNERS; i++) pthread_create(&owners[i], NULL, own, (void *)i);
    for (int i = 0; i < OWNERS; i++) pthread_join(owners[i], NULL);
    __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < HAMMERS; i++) pthread_join(hammers[i], NULL);
}

// Drivers opened and closed on several threads while their ops complete: [iocp] the
// router hands each completion to a driver that may be closing, so a close must not free
// one a batch still uses (THROUGHPUT_NERFS.md #19). READABLEs hold no data, so the closes
// leak nothing; on odd turns a byte makes one complete as its driver closes.
#define CHURNERS 4
static void *churn(void *unused) {
    (void)unused;
    for (int turn = 0; turn < 200; turn++) {
        int fds[2];
        int64_t d = ratev_driver_open(8);
        if (d < 0 || t_socketpair(fds) < 0) {
            CHECK("churn: open", 0, 1);
            return NULL;
        }
        for (int k = 0; k < 2; k++) {
            struct ratev_op ready = {.user = (uint64_t)k + 1, .fd = fds[k], .opcode = RATEV_READABLE};
            ratev_driver_push(d, &ready, NULL, 0);
        }
        ratev_driver_wait(d, 0);
        if (turn % 2) t_write(fds[1], "x", 1);
        CHECK("churn: close with ops in flight", ratev_driver_close(d), 0);
        for (int k = 0; k < 2; k++) t_close(fds[k]);
    }
    return NULL;
}

static void close_races_router(void) {
    pthread_t churners[CHURNERS];
    for (int i = 0; i < CHURNERS; i++) pthread_create(&churners[i], NULL, churn, NULL);
    for (int i = 0; i < CHURNERS; i++) pthread_join(churners[i], NULL);
}

// Files (2.5): OPENAT, READ and WRITE at offsets, FSYNC, STATX, FTRUNCATE, CLOSE, one op a row in
// order on the file the last OPENAT that succeeded opened. `on` names the path an OPENAT opens, or
// the fd another op takes; `size` is what a STATX says. [iocp]: each file op completes with -EOPNOTSUPP.
#define OPENED INT32_MAX
static void files(int64_t d) {
    enum on { FILE_, MISSING, DIR_, LONG, BAD_FD };
    static char paths[4][RATEV_FILE_PATH_MAX];
    t_path(paths[FILE_], sizeof paths[FILE_], "file");
    t_path(paths[MISSING], sizeof paths[MISSING], "no-such-file");
    strcpy(paths[DIR_], ".");
    // One byte under the limit with its NUL: the driver takes it, the OS refuses it.
    memset(paths[LONG], 'a', RATEV_FILE_PATH_MAX - 1);
    t_unlink(paths[FILE_]);
    enum { RW = RATEV_O_READ | RATEV_O_WRITE };
    static const struct {
        const char *name;
        uint32_t opcode;
        enum on on;
        uint64_t len, offset;
        const char *in;
        size_t in_len;
        int32_t want;
        const char *out; // READ: the bytes that arrived
        uint64_t size;   // STATX: the file's
    } rows[] = {
        {"open a missing file", RATEV_OPENAT, MISSING, RATEV_O_READ, 0, NULL, 0, -RATEV_ENOENT, NULL, 0},
        {"create it, exclusive", RATEV_OPENAT, FILE_, RW | RATEV_O_EXCL, 0600, NULL, 0, OPENED, NULL, 0},
        {"exclusive again: it exists", RATEV_OPENAT, FILE_, RW | RATEV_O_EXCL, 0600, NULL, 0, -RATEV_EEXIST, NULL, 0},
        {"a new file is empty", RATEV_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratev_stat), NULL, 0},
        {"read an empty file: end of file", RATEV_READ, FILE_, 64, 0, NULL, 0, 0, "", 0},
        {"write at 0", RATEV_WRITE, FILE_, 0, 0, "hello world", 11, 11, NULL, 0},
        {"write at 6, over it", RATEV_WRITE, FILE_, 0, 6, "there", 5, 5, NULL, 0},
        {"write past the end leaves a hole", RATEV_WRITE, FILE_, 0, 16, "!", 1, 1, NULL, 0},
        {"read at 0", RATEV_READ, FILE_, 64, 0, NULL, 0, 17, "hello there\0\0\0\0\0!", 0},
        {"read at 6, short", RATEV_READ, FILE_, 5, 6, NULL, 0, 5, "there", 0},
        {"read near the end: what is left", RATEV_READ, FILE_, 64, 14, NULL, 0, 3, "\0\0!", 0},
        {"read at the end", RATEV_READ, FILE_, 64, 17, NULL, 0, 0, "", 0},
        {"read past the end", RATEV_READ, FILE_, 64, 1u << 30, NULL, 0, 0, "", 0},
        {"its length", RATEV_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratev_stat), NULL, 17},
        {"fsync", RATEV_FSYNC, FILE_, 0, 0, NULL, 0, 0, NULL, 0},
        {"fsync, the data alone", RATEV_FSYNC, FILE_, RATEV_FSYNC_DATA, 0, NULL, 0, 0, NULL, 0},
        {"truncate to 5", RATEV_FTRUNCATE, FILE_, 0, 5, NULL, 0, 0, NULL, 0},
        {"its length after", RATEV_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratev_stat), NULL, 5},
        {"what is left of it", RATEV_READ, FILE_, 64, 0, NULL, 0, 5, "hello", 0},
        {"a file is always ready", RATEV_POLL, FILE_, RATEV_POLL_READ | RATEV_POLL_WRITE, 0, NULL, 0, RATEV_POLL_READ | RATEV_POLL_WRITE, NULL, 0},
        {"and at its end", RATEV_READABLE, FILE_, 0, 0, NULL, 0, RATEV_POLL_READ, NULL, 0},
        {"but has no peer", RATEV_POLL, FILE_, RATEV_POLL_PEER_HUP, 0, NULL, 0, -RATEV_EINVAL, NULL, 0},
        {"truncate to grow it", RATEV_FTRUNCATE, FILE_, 0, 4096, NULL, 0, 0, NULL, 0},
        {"its length grown", RATEV_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratev_stat), NULL, 4096},
        {"truncate to a length past off_t's", RATEV_FTRUNCATE, FILE_, 0, UINT64_MAX, NULL, 0, -RATEV_EINVAL, NULL, 0},
        {"close it", RATEV_CLOSE, FILE_, 0, 0, NULL, 0, 0, NULL, 0},
        {"poll it closed", RATEV_POLL, FILE_, RATEV_POLL_WRITE, 0, NULL, 0, -RATEV_EBADF, NULL, 0},
        {"open it to read", RATEV_OPENAT, FILE_, RATEV_O_READ, 0, NULL, 0, OPENED, NULL, 0},
        {"its bytes are kept", RATEV_READ, FILE_, 5, 0, NULL, 0, 5, "hello", 0},
        {"no write to a file opened to read", RATEV_WRITE, FILE_, 0, 0, "x", 1, -RATEV_EBADF, NULL, 0},
        {"open it truncated", RATEV_OPENAT, FILE_, RATEV_O_WRITE | RATEV_O_TRUNCATE, 0, NULL, 0, OPENED, NULL, 0},
        {"truncated to nothing", RATEV_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratev_stat), NULL, 0},
        {"open it to append", RATEV_OPENAT, FILE_, RATEV_O_APPEND, 0, NULL, 0, OPENED, NULL, 0},
        {"an append at 0 goes at the end", RATEV_WRITE, FILE_, 0, UINT64_MAX, "ab", 2, 2, NULL, 0},
        {"and another after it", RATEV_WRITE, FILE_, 0, UINT64_MAX, "cd", 2, 2, NULL, 0},
        {"the appends' length", RATEV_STATX, FILE_, 0, 0, NULL, 0, sizeof(struct ratev_stat), NULL, 4},
        {"create an existing one keeps it", RATEV_OPENAT, FILE_, RW | RATEV_O_CREATE, 0600, NULL, 0, OPENED, NULL, 0},
        {"its bytes, by the cursor", RATEV_READ, FILE_, 64, UINT64_MAX, NULL, 0, 4, "abcd", 0},
        {"a directory, to write", RATEV_OPENAT, DIR_, RATEV_O_WRITE, 0, NULL, 0, -RATEV_EISDIR, NULL, 0},
        {"a path the OS finds too long", RATEV_OPENAT, LONG, RATEV_O_READ, 0, NULL, 0, -RATEV_ENAMETOOLONG, NULL, 0},
        {"statx a bad fd", RATEV_STATX, BAD_FD, 0, 0, NULL, 0, -RATEV_EBADF, NULL, 0},
        {"fsync a bad fd", RATEV_FSYNC, BAD_FD, 0, 0, NULL, 0, -RATEV_EBADF, NULL, 0},
        {"truncate a bad fd", RATEV_FTRUNCATE, BAD_FD, 0, 0, NULL, 0, -RATEV_EBADF, NULL, 0},
    };
    int fd = -1;
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        char out[64] = {0};
        struct ratev_stat stat = {UINT64_MAX};
        int opens = rows[i].opcode == RATEV_OPENAT;
        const char *path = paths[rows[i].on];
        struct call call = {{.opcode = rows[i].opcode, .fd = rows[i].on == BAD_FD ? -1 : fd, .len = rows[i].len, .offset = rows[i].offset},
                            opens ? path : rows[i].in, opens ? strlen(path) + 1 : rows[i].in_len,
                            rows[i].opcode == RATEV_STATX ? (void *)&stat : out, rows[i].opcode == RATEV_STATX ? sizeof stat : sizeof out, NULL, 0, NULL};
        int32_t result, taken;
        run(d, &call, 1, &result, &taken);
#ifdef _WIN32
        // No OPENAT opened a file, so the other ops meet fd -1.
        CHECK(rows[i].name, result, rows[i].opcode >= RATEV_OPENAT && rows[i].opcode <= RATEV_FTRUNCATE ? -RATEV_EOPNOTSUPP : -RATEV_EBADF);
        continue;
#endif
        CHECK(rows[i].name, rows[i].want == OPENED ? result >= 0 : result == rows[i].want, 1);
        if (rows[i].want == OPENED && result >= 0) {
            if (fd >= 0) ratev_close(fd);
            fd = result;
        }
        if (rows[i].opcode == RATEV_CLOSE && result == 0) fd = -1;
        if (rows[i].out) CHECK(rows[i].name, memcmp(out, rows[i].out, (size_t)rows[i].want), 0);
        if (rows[i].opcode == RATEV_STATX && result > 0) CHECK(rows[i].name, stat.size, rows[i].size);
    }
    if (fd >= 0) ratev_close(fd);
    t_unlink(paths[FILE_]);
}

// OPENAT's data and flags, refused at push, and the file ops no lent buffer carries.
static void file_rejects(int64_t d) {
    static char at_limit[RATEV_FILE_PATH_MAX + 1];
    memset(at_limit, 'a', RATEV_FILE_PATH_MAX);
    struct {
        const char *name;
        uint32_t opcode;
        uint64_t len;
        const void *in;
        size_t in_len;
    } rows[] = {
        {"a path without its NUL", RATEV_OPENAT, RATEV_O_READ, "file", 4},
        {"a path with a NUL inside", RATEV_OPENAT, RATEV_O_READ, "fi\0le", 6},
        {"an empty path", RATEV_OPENAT, RATEV_O_READ, "", 0},
        {"a path past RATEV_FILE_PATH_MAX", RATEV_OPENAT, RATEV_O_READ, at_limit, sizeof at_limit},
        {"no path at all", RATEV_OPENAT, RATEV_O_READ, NULL, 5},
        {"an unknown flag", RATEV_OPENAT, RATEV_O_READ | 64, "file", 5},
        {"neither read nor write", RATEV_OPENAT, 0, "file", 5},
        {"create, to read", RATEV_OPENAT, RATEV_O_READ | RATEV_O_CREATE, "file", 5},
        {"truncate, to read", RATEV_OPENAT, RATEV_O_READ | RATEV_O_TRUNCATE, "file", 5},
        {"exclusive, to read", RATEV_OPENAT, RATEV_O_READ | RATEV_O_EXCL, "file", 5},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        struct ratev_op op = {.user = 1, .opcode = rows[i].opcode, .len = rows[i].len};
        CHECK(rows[i].name, ratev_driver_push(d, &op, rows[i].in, rows[i].in_len), -RATEV_EINVAL);
    }
    uint64_t id;
    uint8_t *ptr;
    CHECK("alloc", ratev_buf_alloc(d, 8, &id, &ptr), 0);
    memcpy(ptr, "file", 5);
    static const uint32_t unlent[] = {RATEV_OPENAT, RATEV_STATX};
    for (size_t i = 0; i < sizeof unlent / sizeof *unlent; i++) {
        struct ratev_op op = {.user = 1, .opcode = unlent[i], .len = RATEV_O_READ};
        CHECK("a file op on a lent buffer", ratev_driver_push_buf(d, &op, id, 5), -RATEV_EINVAL);
    }
    CHECK("free", ratev_buf_free(d, id), 0);
}

// ---- io_uring only -------------------------------------------------------------------
// How the Linux backend meets the contract, not the contract itself: a binding may not
// rely on these, and other backends skip them, epoll too.
#ifdef __linux__
#ifdef RATEV_TEST_HOOKS
extern int ratev_test_no_min_wait, ratev_test_probe_fails;
int64_t ratev_test_uring_features(int64_t handle);
void ratev_test_unchoose(void);

// A kernel short of an opcode the driver needs (the probe at open, made to fail by a test hook):
// with io_uring forced, open gives -ENOSYS; unforced, the driver falls back to epoll, whose
// eventpoll fd it opens, and runs. In a child, which chooses its backend anew.
static void probe_falls_back(void) {
    pid_t child = fork_test();
    if (child == 0) {
        __atomic_store_n(&ratev_test_probe_fails, 1, __ATOMIC_RELAXED);
        setenv("RATEV_BACKEND", "uring", 1);
        ratev_test_unchoose();
        CHECK("forced io_uring without its opcodes", ratev_driver_open(8), -RATEV_ENOSYS);
        unsetenv("RATEV_BACKEND");
        ratev_test_unchoose();
        int64_t d;
        int fds[4], n = open_with_fds(&d, fds), epoll = 0;
        for (int k = 0; k < n; k++) {
            char path[64], link[64] = {0};
            snprintf(path, sizeof path, "/proc/self/fd/%d", fds[k]);
            epoll |= readlink(path, link, sizeof link - 1) > 0 && strstr(link, "eventpoll") != NULL;
        }
        CHECK("falls back to epoll", epoll, 1);
        struct ratev_info info;
        CHECK("info after the fallback", ratev_driver_info(d, &info, sizeof info), sizeof info);
        CHECK("the backend after the fallback", info.backend, RATEV_BACKEND_EPOLL);
        CHECK("why it fell back", info.fallback, -RATEV_ENOSYS);
        struct call nop = {.op = {.opcode = RATEV_NOP}};
        int32_t result = 1, taken;
        run(d, &nop, 1, &result, &taken);
        CHECK("epoll runs after the fallback", result, 0);
        CHECK("close after the fallback", ratev_driver_close(d), 0);
        _exit(failures != 0);
    }
    joined("the fallback child", child);
}
#endif
// Each row opens a driver with `entries`, fills its queue until push refuses, and waits
// once with nothing to wait for: the queue is the submission ring, `entries` rounded up to
// a power of two (four at least), and wait counts the ops it handed the kernel, the notify
// read included. A CLOSE takes two SQEs: with one free it gives -EBUSY.
static void uring_only(void) {
    if (!on_uring()) return;
    static const struct {
        const char *name;
        uint32_t entries;
        int queued, submitted;
    } rows[] = {
        {"one entry rounds up to four, for a CLOSE", 1, 4, 5},
        {"five round up to eight", 5, 8, 9},
        {"eight", 8, 8, 9},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        int64_t d = ratev_driver_open(rows[i].entries);
        struct ratev_op nop = {.opcode = RATEV_NOP};
        int queued = 0;
        while (queued < 64 && ratev_driver_push(d, &nop, NULL, 0) == 0) queued++;
        CHECK(rows[i].name, queued, rows[i].queued);
        CHECK(rows[i].name, ratev_driver_wait(d, 0), rows[i].submitted);
        struct ratev_done done[64];
        for (int left = queued; left > 0;) {
            ratev_driver_wait(d, 1);
            left -= ratev_driver_reap(d, done, 64);
        }
        // One SQE free: a CLOSE waits for the next wait to make room.
        struct ratev_op close = {.opcode = RATEV_CLOSE, .fd = 9999};
        for (int k = 1; k < queued; k++) CHECK(rows[i].name, ratev_driver_push(d, &nop, NULL, 0), 0);
        CHECK(rows[i].name, ratev_driver_push(d, &close, NULL, 0), -RATEV_EBUSY);
        ratev_driver_wait(d, 0);
        CHECK(rows[i].name, ratev_driver_push(d, &close, NULL, 0), 0);
        for (int left = queued; left > 0;) {
            ratev_driver_wait(d, 1);
            left -= ratev_driver_reap(d, done, 64);
        }
        CHECK(rows[i].name, ratev_driver_close(d), 0);
    }
    // wait_min waits for more past the first with the kernel's min_wait_usec (6.12), and ends
    // at the first without it (the test hook, or an older kernel).
    struct io_uring_params params = {0};
    int ring = (int)syscall(__NR_io_uring_setup, 2, &params);
    int min_wait = ring >= 0 && (params.features & IORING_FEAT_MIN_TIMEOUT);
    int msg_ring = ring >= 0 && (params.features & IORING_FEAT_RW_ATTR);
    if (ring >= 0) close(ring);
    static const struct gather kernel[] = {
        {"wait_min gathers past the first", {2, 10}, 0, 8, 30000, MS(5000), 2, 25000, 400000},
    };
    static const struct gather fallback[] = {
        {"wait_min without min_wait_usec ends at the first", {2, 10}, 0, 8, 30000, MS(5000), 1, 1000, 25000},
    };
    int64_t d = ratev_driver_open(8);
    if (min_wait) gathers(d, kernel, 1);
    ratev_driver_close(d);
#ifdef RATEV_TEST_HOOKS
    __atomic_store_n(&ratev_test_no_min_wait, 1, __ATOMIC_RELAXED);
    d = ratev_driver_open(8);
    __atomic_store_n(&ratev_test_no_min_wait, 0, __ATOMIC_RELAXED);
    gathers(d, fallback, 1);
    ratev_driver_close(d);
    probe_falls_back();
    // RATEV_URING_OFF's whole names turn features off (bits: msg_ring 1), each at open; a
    // notify the kernel refuses turns msg_ring off then. In a child, whose env this can change.
    static const struct {
        const char *name, *off;
        int64_t features;
    } features[] = {
        {"every feature by default", NULL, 1},
        {"msg_ring off", "msg_ring", 0},
        {"in a list", "x,msg_ring,y", 0},
        {"only whole names", "msg_ringx,msg,xmsg_ring", 1},
        {"an empty list", "", 1},
    };
    for (size_t i = 0; i < sizeof features / sizeof *features; i++) {
        pid_t child = fork_test();
        if (child == 0) {
            if (features[i].off) setenv("RATEV_URING_OFF", features[i].off, 1);
            else unsetenv("RATEV_URING_OFF");
            int64_t f = ratev_driver_open(8);
            CHECK(features[i].name, ratev_test_uring_features(f), features[i].features);
            struct call nop = {.op = {.opcode = RATEV_NOP}};
            int32_t result = 1, taken;
            run(f, &nop, 1, &result, &taken);
            CHECK(features[i].name, result, 0);
            // A notify ends a wait either way, and keeps msg_ring where the kernel sends it
            // (6.13; IORING_FEAT_RW_ATTR, 6.14, marks it).
            CHECK(features[i].name, ratev_driver_notify(f), 0);
            CHECK(features[i].name, ratev_driver_wait(f, 1) >= 0, 1);
            struct ratev_done none[4];
            CHECK(features[i].name, ratev_driver_reap(f, none, 4), 0);
            CHECK(features[i].name, ratev_test_uring_features(f), features[i].features & (msg_ring ? 1 : 0));
            CHECK(features[i].name, ratev_driver_close(f), 0);
            _exit(failures != 0);
        }
        joined(features[i].name, child);
    }
#else
    (void)fallback;
#endif
}
#else
static void uring_only(void) {}
#endif

// ---- IOCP only -----------------------------------------------------------------------
// Through the hooks iocp.c has in test builds (RATEV_TEST_HOOKS, sys/Makefile). Runs before
// main opens any other driver, so each row's driver is the only one: its open starts the
// router and its close stops it, so a DLL can unload. A WRITE of one byte to the pipe goes
// through the router; a row may make its repost fail, then reap it, cancel it (once the
// router had it) or close the driver over it. Each would read a freed record if the router
// freed one still in the driver's list.
#ifdef _WIN32
extern long ratev_test_failed_reposts;
extern DWORD ratev_test_router;

static void iocp_only(void) {
    enum then { REAP, CANCEL, CLOSE };
    static const struct {
        const char *name;
        long failed_reposts;
        enum then then;
        int32_t cancel; // the CANCEL's result, for CANCEL
        size_t at;      // the WRITE's byte is at this offset of a lent buffer; 0: copied in
    } rows[] = {
        {"router starts and stops", 0, REAP, 0, 0},
        {"a failed repost still completes", 1, REAP, 0, 0},
        {"cancel after a failed repost", 1, CANCEL, -RATEV_ENOENT, 0},
        {"close after a failed repost", 1, CLOSE, 0, 0},
        {"close frees a lent buffer from its start", 1, CLOSE, 0, 5},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        __atomic_store_n(&ratev_test_router, 0, __ATOMIC_RELAXED);
        int64_t d = ratev_driver_open(8);
        DWORD router = __atomic_load_n(&ratev_test_router, __ATOMIC_RELAXED);
        CHECK(rows[i].name, router != 0, 1);
        __atomic_store_n(&ratev_test_failed_reposts, rows[i].failed_reposts, __ATOMIC_RELAXED);
        struct ratev_op ops[2] = {
            {.user = 1, .opcode = RATEV_WRITE, .fd = pipe_fds[1], .offset = -1},
            {.user = 2, .opcode = RATEV_CANCEL, .addr = 1},
        };
        uint64_t id;
        uint8_t *ptr;
        if (rows[i].at) {
            CHECK(rows[i].name, ratev_buf_alloc(d, 8, &id, &ptr), 0);
            ptr[rows[i].at] = 'x';
        }
        CHECK(rows[i].name, rows[i].at ? ratev_driver_push_buf_at(d, &ops[0], id, rows[i].at, 1) : ratev_driver_push(d, &ops[0], (const uint8_t *)"x", 1), 0);
        ratev_driver_wait(d, 0);
        Sleep(100); // the write's completion reaches the router
        if (rows[i].then == CANCEL) CHECK(rows[i].name, ratev_driver_push(d, &ops[1], NULL, 0), 0);
        int32_t results[3] = {0, NOT_YET, rows[i].then == CANCEL ? NOT_YET : 0};
        if (rows[i].then != CLOSE) until(d, results, 2, 0, NULL, 0);
        if (rows[i].then != CLOSE) CHECK(rows[i].name, results[1], 1);
        if (rows[i].then == CANCEL) CHECK(rows[i].name, results[2], rows[i].cancel);
        CHECK("the failed reposts were made", __atomic_load_n(&ratev_test_failed_reposts, __ATOMIC_RELAXED), 0);
        CHECK(rows[i].name, ratev_driver_close(d), 0);
        char byte;
        CHECK("the write reached the pipe", t_read(pipe_fds[0], &byte, 1), 1);
        // The last close stops the router: its thread exits (or has, and its id names none).
        HANDLE thread = OpenThread(SYNCHRONIZE, FALSE, router);
        CHECK(rows[i].name, !thread || WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0, 1);
        if (thread) CloseHandle(thread);
    }
}
#else
static void iocp_only(void) {}
#endif

int main(void) {
    t_init();
#ifndef _WIN32
    signal(SIGALRM, hung);
    alarm(300);
#endif
    CHECK("version", ratev_driver_version(), RATEV_DRIVER_VERSION_MAJOR << 16 | RATEV_DRIVER_VERSION_MINOR);
    CHECK("pipe", t_pipe(pipe_fds), 0);
    iocp_only();
    int64_t d = ratev_driver_open(8);
    CHECK("open", d >= 0, 1);
    single_ops(d);
    bad_numbers(d);
    cancel_kept_users(d);
    rejects(d);
    owns_data(d);
    unwatched_beside_slot_zero(d);
    tcp_round_trip(d);
    accepts_together(d);
    streams(d);
    half_close(d);
    shared_listeners(d);
    pinning();
    pending_connect(d);
    cut_connect(d);
    cut_full_peer(d);
    quiet_waits(d);
    datagrams(d);
    datagram_meta(d, 0);
    datagram_meta(d, 1);
    if (t_memlock_zero(1)) {
        datagram_meta(d, 2);
        t_memlock_zero(0);
    }
    bad_addresses(d);
    files(d);
    file_rejects(d);
    close_cuts_off(d);
    close_spares_dup(d);
    close_cuts_many();
    lent_buffers(d);
    returns(d);
    gathered(d);
    gathered_whole(d);
    send_zc(d);
    send_zc_cut(d);
    reused_fd(d);
    comes_and_goes(d);
#ifdef __linux__
    error_then_datagrams(d);
    left_behind(d);
#endif
    stale_file(d);
    polls(d);
    polls_together();
    polls_pipe(d);
    notify_wakes_wait(d);
    wakes_kept(d);
    poll_reaps(d);
    waits_min(d);
    signalled(d);
    infos();
    late_close(d);
    lingers(d);
    closes_race_drivers();
    passed_fds(d);
    broken_pipe();
    interrupted_writes();
    forks(d);
    handles(d);
    driver_fds();
    notify_races_close();
    returns_race_close();
    close_races_router();
    drains();
    uring_only();
    CHECK("close", ratev_driver_close(d), 0);
    puts(failures ? "driver_test: FAILED" : "driver_test: ok");
    return failures != 0;
}
