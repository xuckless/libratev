// The arena's server on libuv, as its guide has a fast one: reading stays on, the reply goes out with
// uv_try_write, and uv_write takes only what the socket refused (reading pauses for it).
#include "app.h"

#include <stdlib.h>
#include <string.h>
#include <uv.h>

struct conn {
    uv_tcp_t tcp; // first: a handle is its connection
    uv_write_t write;
    enum app app;
    struct bytes b;
    uint8_t buf[2][CAP];
};

static void closed(uv_handle_t *h) {
    free(h);
}

static void room(uv_handle_t *h, size_t hint, uv_buf_t *buf) {
    struct bytes *b = &((struct conn *)h)->b;
    (void)hint;
    *buf = uv_buf_init((char *)b->in + b->have, (unsigned)(CAP - b->have));
}

static void received(uv_stream_t *s, ssize_t n, const uv_buf_t *buf);

static void sent(uv_write_t *w, int status) {
    if (status || uv_read_start(w->handle, room, received)) uv_close((uv_handle_t *)w->handle, closed);
}

static void received(uv_stream_t *s, ssize_t n, const uv_buf_t *buf) {
    struct conn *c = (struct conn *)s;
    (void)buf;
    if (n == 0) return; // EAGAIN
    if (n > 0) c->b.have += (size_t)n;
    if (n < 0 || app_answer(c->app, &c->b)) {
        uv_close((uv_handle_t *)s, closed);
        return;
    }
    if (!c->b.len) return;
    uv_buf_t out = uv_buf_init((char *)c->b.src, (unsigned)c->b.len);
    int w = uv_try_write(s, &out, 1);
    if (w == (int)out.len) return;
    if (w > 0) out.base += w, out.len -= (size_t)w;
    uv_read_stop(s);
    if ((w < 0 && w != UV_EAGAIN) || uv_write(&c->write, s, &out, 1, sent)) uv_close((uv_handle_t *)s, closed);
}

static void accepted(uv_stream_t *listener, int status) {
    if (status) return;
    struct conn *c = malloc(sizeof *c);
    uv_tcp_init(listener->loop, &c->tcp);
    c->app = *(enum app *)listener->data;
    c->b = (struct bytes){.in = c->buf[0], .out = c->buf[1]};
    if (uv_accept(listener, (uv_stream_t *)&c->tcp) || uv_read_start((uv_stream_t *)&c->tcp, room, received)) uv_close((uv_handle_t *)&c->tcp, closed);
}

static void serve(int port, enum app app, const char *flags) {
    uv_loop_t loop;
    uv_tcp_t listener;
    uv_loop_init(&loop);
    // "u": epoll_ctl through io_uring, off by default since 1.49.
    if (strchr(flags, 'u')) uv_loop_configure(&loop, UV_LOOP_USE_IO_URING_SQPOLL);
    uv_tcp_init(&loop, &listener);
    uv_tcp_open(&listener, app_listen(port, 1));
    listener.data = &app;
    if (uv_listen((uv_stream_t *)&listener, 4096, accepted)) exit(1);
    uv_run(&loop, UV_RUN_DEFAULT);
}

int main(int argc, char **argv) {
    app_main(argc, argv, serve);
}
