// What every arena server shares, whatever its event loop or language: the listener, the threads,
// the connection's buffers and the request parsing. So a difference between two servers is the
// loop's. Zig and Rust link the same object file and declare the same functions.
#ifndef ARENA_APP_H
#define ARENA_APP_H

#include <stddef.h>
#include <stdint.h>

#define CAP 16384 // each of a connection's two buffers

enum app { HTTP, ECHO };

// A connection's bytes. `in` holds `have` bytes not answered yet; the reply is src[off .. len].
struct bytes {
    uint8_t *in, *out;
    size_t have;
    uint8_t *src; // `out`, or `in` where an echo is sent from the bytes that came
    size_t off, len;
};

// Answers what is in `in`: HTTP, one fixed reply in `out` for each whole request (pipelined ones
// together), the rest kept; ECHO, the bytes themselves. 0, or -1 for what is no request.
int app_answer(enum app app, struct bytes *b);

// A listening IPv4 socket on every address: SO_REUSEADDR, TCP_NODELAY (accepted sockets inherit it),
// close-on-exec, and non-blocking if asked. Exits on failure.
int app_listen(int port, int nonblocking);

// argv: PORT WORKERS http|echo [FLAGS]. Runs `serve` on WORKERS threads, worker k pinned to the k-th CPU of
// the affinity mask and listening on PORT + k, so the load can spread its connections evenly. Never returns.
void app_main(int argc, char **argv, void (*serve)(int port, enum app app, const char *flags));

#endif
