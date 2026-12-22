// An IORING_OP_SEND on a connected AF_UNIX datagram socket whose peer's queue is full: once there is room, the peer
// gets an empty datagram, and the completion says 0 bytes.
// Build: cc -O1 -o unix_dgram_empty unix_dgram_empty.c && ./unix_dgram_empty [write]
//   write: IORING_OP_WRITE instead, which sends the bytes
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
    struct io_uring_params p = {0};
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
    int write_op = argc > 1 && !strcmp(argv[1], "write"), results[1] = {NONE};
    if (setup()) return 1;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    socklen_t len = sizeof(sa_family_t) + 1 + (socklen_t)snprintf(addr.sun_path + 1, sizeof addr.sun_path - 1, "uring-dgram-%d", getpid());
    int peer = socket(AF_UNIX, SOCK_DGRAM, 0), sender = socket(AF_UNIX, SOCK_DGRAM, 0), queued = 0;
    if (bind(peer, (struct sockaddr *)&addr, len) || connect(sender, (struct sockaddr *)&addr, len)) return perror("setup"), 1;
    // Others fill the queue, so that the sender's own buffer has room: that is checked before the bytes are copied.
    for (int full = 0; !full;) {
        int other = socket(AF_UNIX, SOCK_DGRAM, 0), sent = 0;
        if (connect(other, (struct sockaddr *)&addr, len)) return perror("connect"), 1;
        while (sent < 100 && send(other, "filler", 6, MSG_DONTWAIT) == 6) sent++;
        queued += sent;
        full = sent < 100;
    }

    struct io_uring_sqe *s = push(write_op ? IORING_OP_WRITE : IORING_OP_SEND, sender, 0);
    s->addr = (uint64_t) "8 bytes!", s->len = 8;
    run(1, 0, 0, results);
    printf("%d datagrams queued; the 8-byte %s waits: %s\n", queued, write_op ? "WRITE" : "SEND", results[0] == NONE ? "yes" : "no");

    char got[64];
    ssize_t n = 0;
    for (int i = 0; i < queued; i++) n = recv(peer, got, sizeof got, MSG_DONTWAIT);
    run(0, 1, 1000, results);
    n = recv(peer, got, sizeof got, MSG_DONTWAIT);
    printf("completion: %d, received: %zd bytes (expected 8 and 8)\n", results[0], n);
    return n != 8;
}
