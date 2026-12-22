#define _GNU_SOURCE
#include "app.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static const char REPLY[] = "HTTP/1.1 200 OK\r\nServer: arena\r\nContent-Type: text/plain\r\nContent-Length: 13\r\n\r\nHello, World!";
#define REPLY_LEN (sizeof REPLY - 1)

int app_answer(enum app app, struct bytes *b) {
    b->off = 0;
    if (app == ECHO) {
        b->src = b->in;
        b->len = b->have;
        b->have = 0;
        return 0;
    }
    b->src = b->out;
    b->len = 0;
    size_t at = 0;
    // A request without a body: a request line that starts with GET, headers, an empty line.
    for (uint8_t *end; b->len + REPLY_LEN <= CAP && (end = memmem(b->in + at, b->have - at, "\r\n\r\n", 4)); at = (size_t)(end + 4 - b->in)) {
        if (memcmp(b->in + at, "GET ", 4)) return -1;
        memcpy(b->out + b->len, REPLY, REPLY_LEN);
        b->len += REPLY_LEN;
    }
    b->have -= at;
    if (at && b->have) memmove(b->in, b->in + at, b->have);
    return b->have == CAP ? -1 : 0;
}

int app_listen(int port, int nonblocking) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | (nonblocking ? SOCK_NONBLOCK : 0), 0), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 4096)) perror("listen"), exit(1);
    return fd;
}

struct worker {
    int cpu, port;
    enum app app;
    const char *flags;
    void (*serve)(int, enum app, const char *);
};

static void *work(void *arg) {
    struct worker *w = arg;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(w->cpu, &set);
    sched_setaffinity(0, sizeof set, &set);
    w->serve(w->port, w->app, w->flags);
    return NULL;
}

void app_main(int argc, char **argv, void (*serve)(int port, enum app app, const char *flags)) {
    if (argc < 4) fprintf(stderr, "usage: %s PORT WORKERS http|echo [FLAGS]\n", argv[0]), exit(2);
    signal(SIGPIPE, SIG_IGN);
    cpu_set_t set;
    sched_getaffinity(0, sizeof set, &set);
    int workers = atoi(argv[2]);
    pthread_t id;
    for (int k = 0, cpu = 0; k < workers; k++, cpu++) {
        while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &set)) cpu++;
        if (cpu == CPU_SETSIZE) fprintf(stderr, "more workers than CPUs\n"), exit(2);
        struct worker *w = malloc(sizeof *w);
        *w = (struct worker){cpu, atoi(argv[1]) + k, strcmp(argv[3], "echo") ? HTTP : ECHO, argc > 4 ? argv[4] : "", serve};
        pthread_create(&id, NULL, work, w);
    }
    pthread_join(id, NULL);
    exit(1);
}
