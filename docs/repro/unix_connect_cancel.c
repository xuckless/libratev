// IORING_OP_ASYNC_CANCEL right after an IORING_OP_CONNECT to an AF_UNIX listener whose backlog is full: the
// cancel says it found nothing, and the connect stays in flight.
// Build: cc -O1 -o unix_connect_cancel unix_connect_cancel.c && ./unix_connect_cancel [async]
//   async: the connect goes with IOSQE_ASYNC, and every cancel finds it
#include <linux/io_uring.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

static int ring_fd;
static unsigned *sq_tail, *sq_mask, *cq_head, *cq_tail, *cq_mask, local_tail;
static struct io_uring_sqe *sqes;
static struct io_uring_cqe *cqes;

static int setup(void) {
    struct io_uring_params p = {.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN}; // with 0 it works
    ring_fd = (int)syscall(__NR_io_uring_setup, 64, &p);
    if (ring_fd < 0) return perror("io_uring_setup"), 1;
    size_t sq_len = p.sq_off.array + p.sq_entries * sizeof(unsigned), cq_len = p.cq_off.cqes + p.cq_entries * sizeof *cqes;
    char *sq = mmap(0, sq_len > cq_len ? sq_len : cq_len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd, IORING_OFF_SQ_RING);
    sqes = mmap(0, p.sq_entries * sizeof *sqes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring_fd, IORING_OFF_SQES);
    if (sq == MAP_FAILED || sqes == MAP_FAILED) return perror("mmap"), 1;
    sq_tail = (unsigned *)(sq + p.sq_off.tail), sq_mask = (unsigned *)(sq + p.sq_off.ring_mask);
    unsigned *array = (unsigned *)(sq + p.sq_off.array);
    for (unsigned i = 0; i < p.sq_entries; i++) array[i] = i;
    cq_head = (unsigned *)(sq + p.cq_off.head), cq_tail = (unsigned *)(sq + p.cq_off.tail);
    cq_mask = (unsigned *)(sq + p.cq_off.ring_mask), cqes = (struct io_uring_cqe *)(sq + p.cq_off.cqes);
    return 0;
}

static struct io_uring_sqe *push(uint8_t op, int fd, uint64_t user) {
    struct io_uring_sqe *sqe = &sqes[local_tail++ & *sq_mask];
    *sqe = (struct io_uring_sqe){.opcode = op, .fd = fd, .user_data = user};
    return sqe;
}

// Submits what was pushed, waits up to `ms` for `want` completions, and stores each result by its user.
static void run(unsigned count, unsigned want, int ms, int *results) {
    __atomic_store_n(sq_tail, local_tail, __ATOMIC_RELEASE);
    struct __kernel_timespec ts = {ms / 1000, ms % 1000 * 1000000L};
    struct io_uring_getevents_arg arg = {.ts = (uint64_t)&ts};
    syscall(__NR_io_uring_enter, ring_fd, count, want, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, sizeof arg);
    unsigned head = *cq_head;
    for (; head != __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE); head++) results[cqes[head & *cq_mask].user_data] = cqes[head & *cq_mask].res;
    __atomic_store_n(cq_head, head, __ATOMIC_RELEASE);
}

#define NONE 12345 // no completion

int main(int argc, char **argv) {
    int async = argc > 1 && !strcmp(argv[1], "async"), missed = 0, stuck = 0, most = 0;
    if (setup()) return 1;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    socklen_t len = sizeof(sa_family_t) + 1 + (socklen_t)snprintf(addr.sun_path + 1, sizeof addr.sun_path - 1, "uring-cancel-%d", getpid());
    int listener = socket(AF_UNIX, SOCK_STREAM, 0), first = socket(AF_UNIX, SOCK_STREAM, 0);
    if (bind(listener, (struct sockaddr *)&addr, len) || listen(listener, 0) || connect(first, (struct sockaddr *)&addr, len)) return perror("setup"), 1;
    for (int i = 0; i < 100; i++) {
        int results[2] = {NONE, NONE}, client = socket(AF_UNIX, SOCK_STREAM, 0);
        struct io_uring_sqe *c = push(IORING_OP_CONNECT, client, 0);
        c->addr = (uint64_t)&addr, c->off = len, c->flags = async ? IOSQE_ASYNC : 0;
        run(1, 0, 0, results); // the connect: the backlog is full
        push(IORING_OP_ASYNC_CANCEL, -1, 1)->addr = 0;
        run(1, 2, 100, results);
        if (!i) printf("first round: cancel %d, connect %d (%d: no completion within 100 ms)\n", results[1], results[0], NONE);
        missed += results[1] == -2;
        stuck += results[0] == NONE;
        // Again until it ends, so that the next round starts clean.
        for (int tries = 1; results[0] == NONE && tries < 1000; tries++) {
            most = tries > most ? tries : most;
            push(IORING_OP_ASYNC_CANCEL, -1, 1)->addr = 0;
            run(1, 1, 1, results);
        }
        close(client);
    }
    printf("of 100: %d cancels gave -ENOENT, %d connects were still in flight 100 ms later\n", missed, stuck);
    if (stuck) printf("it took up to %d more cancels, one an enter, to end one\n", most);
    return stuck != 0;
}
