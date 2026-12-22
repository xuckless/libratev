// The arena's server on zio.ev, zio's callback event loop used by itself (no coroutines): as its
// examples/ev_demo.zig and src/ev/test/stream_server.zig, one completion in flight per connection, its
// buffers the connection's own.
const std = @import("std");
const ev = @import("zio").ev;
const app = @import("app.zig");

// An iovec, of the type zio has for this OS.
fn Element(comptime Buf: type) type {
    return @typeInfo(@FieldType(Buf, "iovecs")).pointer.child;
}

const Conn = struct {
    b: app.Bytes,
    fd: ev.Backend.NetHandle,
    app: c_int,
    op: union { recv: ev.NetRecv, send: ev.NetSend, close: ev.NetClose } = undefined,
    recv_iov: [1]Element(ev.ReadBuf) = undefined,
    send_iov: [1]Element(ev.WriteBuf) = undefined,
    bufs: [2][app.CAP]u8 = undefined,

    fn start(c: *Conn, loop: *ev.Loop, completion: *ev.Completion, comptime done: fn (*ev.Loop, *ev.Completion) void) void {
        completion.userdata = c;
        completion.callback = done;
        loop.add(completion);
    }

    fn recv(c: *Conn, loop: *ev.Loop) void {
        c.op = .{ .recv = .init(c.fd, .fromSlice(c.b.in[c.b.have..app.CAP], &c.recv_iov), .{}) };
        c.start(loop, &c.op.recv.c, received);
    }

    fn send(c: *Conn, loop: *ev.Loop) void {
        c.op = .{ .send = .init(c.fd, .fromSlice(c.b.src[c.b.off..c.b.len], &c.send_iov), .{}) };
        c.start(loop, &c.op.send.c, sent);
    }

    fn close(c: *Conn, loop: *ev.Loop) void {
        c.op = .{ .close = .init(c.fd) };
        c.start(loop, &c.op.close.c, closed);
    }

    fn of(completion: *ev.Completion) *Conn {
        return @ptrCast(@alignCast(completion.userdata.?));
    }

    fn received(loop: *ev.Loop, completion: *ev.Completion) void {
        const c = of(completion);
        const n = c.op.recv.getResult() catch 0;
        c.b.have += n;
        if (n == 0 or app.app_answer(c.app, &c.b) != 0) return c.close(loop);
        if (c.b.len > 0) c.send(loop) else c.recv(loop);
    }

    fn sent(loop: *ev.Loop, completion: *ev.Completion) void {
        const c = of(completion);
        c.b.off += c.op.send.getResult() catch return c.close(loop);
        if (c.b.off < c.b.len) c.send(loop) else c.recv(loop);
    }

    fn closed(_: *ev.Loop, completion: *ev.Completion) void {
        std.heap.c_allocator.destroy(of(completion));
    }
};

const Listener = struct {
    accept: ev.NetAccept,
    app: c_int,

    fn accepted(loop: *ev.Loop, completion: *ev.Completion) void {
        const l: *Listener = @ptrCast(@alignCast(completion.userdata.?));
        if (l.accept.getResult()) |fd| {
            const c = std.heap.c_allocator.create(Conn) catch @panic("out of memory");
            c.* = .{ .b = .{ .in = &c.bufs[0], .out = &c.bufs[1] }, .fd = fd, .app = l.app };
            c.recv(loop);
        } else |_| {}
        loop.add(completion);
    }
};

fn serve(port: c_int, kind: c_int, _: [*:0]const u8) callconv(.c) void {
    var loop: ev.Loop = undefined;
    loop.init(.{ .queue_size = 4096 }) catch |err| std.debug.panic("loop: {}", .{err});
    var l: Listener = .{ .accept = .init(app.app_listen(port, 1), null, null), .app = kind };
    l.accept.c.userdata = &l;
    l.accept.c.callback = Listener.accepted;
    loop.add(&l.accept.c);
    loop.run() catch |err| std.debug.panic("run: {}", .{err});
}

pub export fn main(argc: c_int, argv: [*][*:0]u8) callconv(.c) c_int {
    app.app_main(argc, argv, serve);
}
