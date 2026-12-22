// The arena's load generator: closed or open loop, a few connections per thread, epoll each.
//
//   load PORT PORTS CONNS THREADS SECONDS http|echo|churn N [IDLE [RATE]]
//
// CONNS busy connections, the k-th to 127.0.0.1:PORT + k % PORTS, and IDLE silent ones, the same way, spread over
// THREADS threads pinned one per CPU of the affinity mask. More than PER_SOURCE connections to one port come from
// several addresses, 127.0.0.2 and on. An exchange is one write and its whole answer; each connection has one in flight:
//   http N    N pipelined GETs (N requests); echo N  N bytes (1 request)
//   churn N   a new connection for each: connect, one GET, its reply, close with a reset (so no port waits)
// With RATE, exchanges start RATE times a second in all, the connections in turn, whatever the answers' delay: one
// that finds its connection busy waits for it, and its latency runs from when it was due.
//
// Four stages, each ended by a line on stdout, `name seconds exchanges_so_far`, and the next begun by a line on stdin,
// so a harness can measure between them:
//   dial     every connection opened, and accepted
//   talk     one exchange with each, the idle ones too: from here on those are silent
//   measure  0.5 s of warm-up, then SECONDS measured; its line goes on with the results below
//   close    every connection shut down by this side, then the server's close of each awaited
//
// Latency runs from the start of the write (churn: of the connect) to the last byte of the answer. Every answer is
// checked: a server's first in full, later ones for the same length, status and body. A bad answer, a connection the
// server closed, or a busy one that completes nothing in the window (without RATE) exits 1. The results:
//   requests_per_s p50_us p99_us p999_us spread port_spread
// spread: the most requests of one connection over the fewest; port_spread: the same of the ports, so of the server's
// threads where each has its own.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define WARMUP 500000000ull
#define BODY "Hello, World!"
#define GET "GET /plaintext HTTP/1.1\r\nHost: b\r\n\r\n"
// Log-linear histogram of nanoseconds: 1024 buckets per power of two (0.1%).
#define SUB 1024
#define BUCKETS (SUB * 34)
#define PER_SOURCE 16384

enum kind { HTTP, ECHO, CHURN };
// WAITING: with RATE, for its next exchange to be due.
enum phase { CONNECTING, WRITING, READING, WAITING };

struct conn {
    int fd;
    enum phase phase;
    unsigned want; // the epoll events registered
    size_t done;   // bytes of this exchange written, then read
    size_t unit;   // the length of one reply, once the first is known
    uint64_t start, in_window;
    char *buf;
};

struct thread {
    int first, count, idle_first, idle_count, cpu;
    uint64_t requests, all, hist[BUCKETS];
};

static enum kind kind;
static int port, ports, nconns, nidle, nthreads, sources, replies = 1;
static uint64_t t0, seconds;
static double rate;
static char *request;
static size_t request_len, room;
static struct conn *conns;
static pthread_barrier_t stage;

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

static void fail(const char *what, const struct conn *c) {
    fprintf(stderr, "load: connection %td: %s\n", c - conns, what);
    exit(1);
}

static unsigned bucket(uint64_t ns) {
    unsigned shift = ns < 2 * SUB ? 0 : 63 - (unsigned)__builtin_clzll(ns) - 10;
    unsigned b = shift * SUB + (unsigned)(ns >> shift);
    return b < BUCKETS ? b : BUCKETS - 1;
}

static double percentile(const uint64_t *h, uint64_t n, double q) {
    uint64_t seen = 0;
    for (unsigned b = 0; b < BUCKETS; b++) {
        unsigned shift = b < 2 * SUB ? 0 : b / SUB - 1;
        if ((seen += h[b]) > (uint64_t)((double)n * q)) return (double)((uint64_t)(b - shift * SUB) << shift) / 1e3;
    }
    return 0;
}

// Whether the whole answer is in c->buf, checked.
static int answered(struct conn *c) {
    if (kind == ECHO) {
        if (c->done < request_len) return 0;
        if (c->done > request_len || memcmp(c->buf, request, request_len)) fail("echoed other bytes", c);
        return 1;
    }
    if (!c->unit) {
        char *end = memmem(c->buf, c->done, "\r\n\r\n", 4), *len = memmem(c->buf, c->done, "ength: ", 7);
        if (!end) return 0;
        if (!len || len > end || atoi(len + 7) != sizeof BODY - 1) fail("bad Content-Length", c);
        c->unit = (size_t)(end + 4 - c->buf) + sizeof BODY - 1;
    }
    size_t whole = c->unit * (size_t)replies;
    if (c->done < whole) return 0;
    if (c->done > whole) fail("bytes past the replies", c);
    for (size_t at = c->unit; at <= whole; at += c->unit) {
        if (memcmp(c->buf + at - c->unit, "HTTP/1.1 200", 12) || memcmp(c->buf + at - sizeof BODY + 1, BODY, sizeof BODY - 1)) fail("bad reply", c);
    }
    return 1;
}

static int is_idle(const struct conn *c) {
    return c >= conns + nconns;
}

static int churns(const struct conn *c) {
    return kind == CHURN && !is_idle(c);
}

static void dial(int ep, struct conn *c) {
    int k = (int)(c - conns), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)(port + k % ports)), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in from = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK + 1 + (uint32_t)(k / ports % sources))};
    c->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (c->fd < 0) fail(strerror(errno), c);
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (sources > 1) {
        // connect chooses the port, and can share it between destinations; bind could not.
        setsockopt(c->fd, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &one, sizeof one);
        if (bind(c->fd, (struct sockaddr *)&from, sizeof from) < 0) fail(strerror(errno), c);
    }
    if (churns(c)) setsockopt(c->fd, SOL_SOCKET, SO_LINGER, &(struct linger){1, 0}, sizeof(struct linger));
    if (connect(c->fd, (struct sockaddr *)&a, sizeof a) < 0) fail(strerror(errno), c);
    c->phase = WRITING;
    if (is_idle(c)) return; // it blocks for its one answer
    fcntl(c->fd, F_SETFL, O_NONBLOCK);
    struct epoll_event ev = {.events = c->want = EPOLLIN, .data.ptr = c};
    epoll_ctl(ep, EPOLL_CTL_ADD, c->fd, &ev);
}

// Drives c as far as its socket allows. Returns the epoll events it waits for.
static unsigned step(struct thread *th, int ep, struct conn *c) {
    for (;;) {
        switch (c->phase) {
        case CONNECTING:
            c->start = now();
            dial(ep, c);
            break;
        case WAITING:
            return EPOLLIN;
        case WRITING: {
            if (!c->done && !churns(c) && !rate) c->start = now();
            ssize_t n = write(c->fd, request + c->done, request_len - c->done);
            if (n < 0 && errno == EAGAIN) return EPOLLOUT;
            if (n < 0) fail(strerror(errno), c);
            c->done += (size_t)n;
            if (c->done == request_len) c->phase = READING, c->done = 0;
            break;
        }
        case READING: {
            ssize_t n = read(c->fd, c->buf + c->done, room - c->done);
            if (n < 0 && errno == EAGAIN) return EPOLLIN;
            if (n < 0) fail(strerror(errno), c);
            if (n == 0) fail("closed", c);
            c->done += (size_t)n;
            if (!answered(c)) break;
            uint64_t t = now();
            th->all += (uint64_t)replies;
            if (t >= t0 + WARMUP && t < t0 + WARMUP + seconds) {
                th->hist[bucket(t - c->start)] += (uint64_t)replies;
                c->in_window += (uint64_t)replies;
            }
            c->done = 0;
            c->phase = rate ? WAITING : WRITING;
            if (churns(c)) close(c->fd), c->phase = CONNECTING;
            break;
        }
        }
        if (now() >= t0 + WARMUP + seconds) return c->want;
    }
}

// One exchange with c, whatever its phase between two.
static void exchange(struct thread *th, int ep, struct conn *c) {
    if (c->phase == WAITING) c->phase = WRITING;
    for (uint64_t before = th->all; th->all == before;) step(th, ep, c);
}

// Steps c, and registers what it waits for now.
static void drive(struct thread *th, int ep, struct conn *c) {
    unsigned want = step(th, ep, c);
    if (want == c->want) return;
    struct epoll_event ev = {.events = c->want = want, .data.ptr = c};
    epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &ev);
}

// th's k-th connection that stays open from stage to stage, the busy ones first (a churning one doesn't), or NULL.
static struct conn *lasting(const struct thread *th, int k) {
    int busy = kind == CHURN ? 0 : th->count;
    return k < busy ? &conns[th->first + k] : k - busy < th->idle_count ? &conns[th->idle_first + k - busy] : NULL;
}

static void *run(void *arg) {
    struct thread *th = arg;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(th->cpu, &set);
    sched_setaffinity(0, sizeof set, &set);
    int ep = epoll_create1(0);
    struct epoll_event got[256];
    char *shared = malloc(room); // the idle ones': each blocks for its answer
    for (int i = 0; i < th->count; i++) conns[th->first + i].buf = malloc(room);
    for (int i = 0; i < th->idle_count; i++) conns[th->idle_first + i].buf = shared;
    struct conn *c;

    pthread_barrier_wait(&stage);
    for (int k = 0; (c = lasting(th, k)); k++) {
        dial(ep, c);
        // Every 65th, so each port in turn, waits for an answer, and so for the accept of those before it: connects that
        // outrun the server's accepts overflow the listener's queue, and the kernel's retries, seconds later, would be
        // measured as the server's.
        if (k % 65 == 0 || !lasting(th, k + ports)) exchange(th, ep, c);
    }
    pthread_barrier_wait(&stage);

    pthread_barrier_wait(&stage);
    for (int k = 0; (c = lasting(th, k)); k++) exchange(th, ep, c);
    pthread_barrier_wait(&stage);

    pthread_barrier_wait(&stage);
    uint64_t end = t0 + WARMUP + seconds, turn = 0;
    double gap = rate ? 1e9 * nconns / rate / th->count : 0;
    for (int i = 0; i < th->count; i++) drive(th, ep, &conns[th->first + i]);
    while (now() < end) {
        // A few at a time, so that a late thread still reads its answers.
        for (int k = 0; rate && k < 64; k++, turn++) {
            c = &conns[th->first + (int)(turn % (uint64_t)th->count)];
            uint64_t due = t0 + (uint64_t)((double)turn * gap);
            if (c->phase != WAITING || due > now()) break;
            c->start = due;
            c->phase = WRITING;
            drive(th, ep, c);
        }
        int n = epoll_wait(ep, got, 256, rate ? 0 : 10);
        for (int k = 0; k < n; k++) drive(th, ep, got[k].data.ptr);
    }
    for (int i = 0; i < th->idle_count; i++) {
        c = &conns[th->idle_first + i];
        if (recv(c->fd, shared, 1, MSG_PEEK | MSG_DONTWAIT) >= 0 || errno != EAGAIN) fail("an idle connection was closed", c);
    }
    pthread_barrier_wait(&stage);

    pthread_barrier_wait(&stage);
    for (int k = 0; (c = lasting(th, k)); k++) shutdown(c->fd, SHUT_WR);
    for (int k = 0; (c = lasting(th, k)); k++) {
        fcntl(c->fd, F_SETFL, 0);
        while (read(c->fd, shared, room) > 0) {}
        close(c->fd);
    }
    pthread_barrier_wait(&stage);
    return NULL;
}

// The end of the measure stage's line.
static void results(const struct thread *th) {
    uint64_t requests = 0, most = 0, fewest = UINT64_MAX, port_most = 0, port_fewest = UINT64_MAX;
    static uint64_t hist[BUCKETS];
    for (int i = 0; i < nthreads; i++) {
        for (unsigned b = 0; b < BUCKETS; b++) hist[b] += th[i].hist[b];
    }
    for (int i = 0; i < nconns; i++) {
        uint64_t got = conns[i].in_window;
        if (!got && !rate) fail("completed nothing in the window", &conns[i]);
        requests += got;
        most = got > most ? got : most;
        fewest = got < fewest ? got : fewest;
    }
    for (int p = 0; p < ports && p < nconns; p++) {
        uint64_t sum = 0;
        for (int i = p; i < nconns; i += ports) sum += conns[i].in_window;
        port_most = sum > port_most ? sum : port_most;
        port_fewest = sum < port_fewest ? sum : port_fewest;
    }
    printf(" %.0f %.2f %.2f %.2f %.2f %.2f", (double)requests / ((double)seconds / 1e9), percentile(hist, requests, 0.5), percentile(hist, requests, 0.99),
           percentile(hist, requests, 0.999), (double)most / (double)fewest, (double)port_most / (double)port_fewest);
}

int main(int argc, char **argv) {
    if (argc < 8 || argc > 10) return fprintf(stderr, "usage: load PORT PORTS CONNS THREADS SECONDS http|echo|churn N [IDLE [RATE]]\n"), 2;
    port = atoi(argv[1]), ports = atoi(argv[2]), nconns = atoi(argv[3]);
    int n = atoi(argv[7]);
    nidle = argc > 8 ? atoi(argv[8]) : 0;
    rate = argc > 9 ? atof(argv[9]) : 0;
    sources = 1 + (nconns + nidle) / ports / PER_SOURCE;
    nthreads = atoi(argv[4]) < nconns ? atoi(argv[4]) : nconns;
    seconds = (uint64_t)(atof(argv[5]) * 1e9);
    kind = argv[6][0] == 'e' ? ECHO : argv[6][0] == 'c' ? CHURN : HTTP;
    size_t get = sizeof GET - 1;
    replies = kind == HTTP ? n : 1;
    request_len = kind == ECHO ? (size_t)n : get * (size_t)replies;
    request = malloc(request_len);
    for (size_t i = 0; i < request_len; i++) request[i] = kind == ECHO ? (char)(i % 251) : GET[i % get];
    // Enough for each server's reply here, and little enough for a million busy connections.
    room = kind == ECHO ? request_len + 1 : 256 * (size_t)replies;
    conns = calloc((size_t)(nconns + nidle), sizeof *conns);
    struct thread *th = calloc((size_t)nthreads, sizeof *th);
    pthread_t id;
    pthread_barrier_init(&stage, NULL, (unsigned)nthreads + 1);
    cpu_set_t set;
    sched_getaffinity(0, sizeof set, &set);
    for (int i = 0, first = 0, idle_first = nconns, cpu = -1; i < nthreads; i++) {
        do cpu = (cpu + 1) % CPU_SETSIZE; while (!CPU_ISSET(cpu, &set));
        th[i].first = first, th[i].idle_first = idle_first, th[i].cpu = cpu;
        first += th[i].count = nconns / nthreads + (i < nconns % nthreads);
        idle_first += th[i].idle_count = nidle / nthreads + (i < nidle % nthreads);
        pthread_create(&id, NULL, run, &th[i]);
    }
    static const char *const STAGES[] = {"dial", "talk", "measure", "close"};
    for (int s = 0; s < 4; s++) {
        if (s && getchar() == EOF) return 1;
        uint64_t began = now(), all = 0;
        t0 = s == 2 ? began : 0;
        pthread_barrier_wait(&stage);
        pthread_barrier_wait(&stage);
        for (int i = 0; i < nthreads; i++) all += th[i].all;
        printf("%s %.3f %llu", STAGES[s], (double)(now() - began) / 1e9, (unsigned long long)all);
        if (s == 2) results(th);
        putchar('\n');
        fflush(stdout);
    }
}
