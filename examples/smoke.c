// Smoke test of the echo examples, run by `make test`: each server given on the command line is
// started with "0 CONNS", and CONNS connections, all open at once, send it messages of every size
// in MESSAGES in turn, each checked as it comes back. A server that serves one connection at a
// time stalls on the second, and the alarm fails it. Then all close, and the server must exit 0.
//
//   smoke SERVER...
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CONNS 8
static const size_t MESSAGES[] = {1, 100, 4095, 4096, 4097, 10000, 1};

static int fail(const char *server, const char *what) {
    fprintf(stderr, "smoke: %s: %s\n", server, what);
    return 1;
}

static int check(const char *server) {
    int out[2];
    if (pipe(out)) return fail(server, "pipe");
    char conns[16];
    snprintf(conns, sizeof conns, "%d", CONNS);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out[1], 1);
        alarm(20); // kept across exec: a hung server dies
        execl(server, server, "0", conns, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    FILE *f = fdopen(out[0], "r");
    int port;
    if (fscanf(f, "port %d", &port) != 1) return fail(server, "no port line");

    int fds[CONNS];
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int c = 0; c < CONNS; c++)
        if ((fds[c] = socket(AF_INET, SOCK_STREAM, 0)) < 0 || connect(fds[c], (struct sockaddr *)&a, sizeof a))
            return fail(server, "connect");
    static unsigned char sent[10000], got[10000];
    for (size_t m = 0; m < sizeof MESSAGES / sizeof *MESSAGES; m++) {
        for (int c = 0; c < CONNS; c++) {
            size_t len = MESSAGES[m];
            for (size_t i = 0; i < len; i++) sent[i] = (unsigned char)(i * 7 + m * 13 + (size_t)c);
            for (size_t done = 0; done < len;) {
                ssize_t r = send(fds[c], sent + done, len - done, 0);
                if (r <= 0) return fail(server, "send");
                done += (size_t)r;
            }
            for (size_t done = 0; done < len;) {
                ssize_t r = recv(fds[c], got + done, len - done, 0);
                if (r <= 0) return fail(server, "echo cut short");
                done += (size_t)r;
            }
            if (memcmp(sent, got, len)) return fail(server, "echo differs");
        }
    }
    for (int c = 0; c < CONNS; c++) close(fds[c]);
    int status;
    fclose(f);
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail(server, "server did not exit 0");
    printf("smoke: %s ok\n", server);
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    alarm(60);
    int bad = 0;
    for (int i = 1; i < argc; i++) bad |= check(argv[i]);
    return bad;
}
