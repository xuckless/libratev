// The arena's server on libxev: callbacks on xev.TCP, one completion each for reads and writes, as its
// examples and HttpArena's libxev entry have it.
const std = @import("std");
const app = @import("app.zig");
const xev = switch (@import("options").backend) {
    .io_uring => @import("xev").IO_Uring,
    .epoll => @import("xev").Epoll,
};

const Conn = struct {
    b: app.Bytes,
    tcp: xev.TCP,
    app: c_int,
    reads: xev.Completion = undefined,
    writes: xev.Completion = undefined,
    bufs: [2][app.CAP]u8 = undefined,

    fn read(c: *Conn, loop: *xev.Loop) xev.CallbackAction {
        c.tcp.read(loop, &c.reads, .{ .slice = c.b.in[c.b.have..app.CAP] }, Conn, c, received);
        return .disarm;
    }

    fn write(c: *Conn, loop: *xev.Loop) xev.CallbackAction {
        c.tcp.write(loop, &c.writes, .{ .slice = c.b.src[c.b.off..c.b.len] }, Conn, c, sent);
        return .disarm;
    }

    fn close(c: *Conn, loop: *xev.Loop) xev.CallbackAction {
        c.tcp.close(loop, &c.reads, Conn, c, closed);
        return .disarm;
    }

    fn received(self: ?*Conn, loop: *xev.Loop, _: *xev.Completion, _: xev.TCP, _: xev.ReadBuffer, r: xev.ReadError!usize) xev.CallbackAction {
        const c = self.?;
        const n = r catch 0;
        c.b.have += n;
        if (n == 0 or app.app_answer(c.app, &c.b) != 0) return c.close(loop);
        return if (c.b.len > 0) c.write(loop) else c.read(loop);
    }

    fn sent(self: ?*Conn, loop: *xev.Loop, _: *xev.Completion, _: xev.TCP, _: xev.WriteBuffer, r: xev.WriteError!usize) xev.CallbackAction {
        const c = self.?;
        c.b.off += r catch return c.close(loop);
        return if (c.b.off < c.b.len) c.write(loop) else c.read(loop);
    }

    fn closed(self: ?*Conn, _: *xev.Loop, _: *xev.Completion, _: xev.TCP, _: xev.CloseError!void) xev.CallbackAction {
        std.heap.c_allocator.destroy(self.?);
        return .disarm;
    }
};

fn accepted(kind: ?*c_int, loop: *xev.Loop, _: *xev.Completion, r: xev.AcceptError!xev.TCP) xev.CallbackAction {
    const tcp = r catch return .rearm;
    const c = std.heap.c_allocator.create(Conn) catch @panic("out of memory");
    c.* = .{ .b = .{ .in = &c.bufs[0], .out = &c.bufs[1] }, .tcp = tcp, .app = kind.?.* };
    _ = c.read(loop);
    return .rearm;
}

fn serve(port: c_int, kind: c_int, _: [*:0]const u8) callconv(.c) void {
    // The epoll loop runs close(2) on a thread pool.
    var pool = @import("xev").ThreadPool.init(.{});
    var loop = xev.Loop.init(.{ .entries = 4096, .thread_pool = &pool }) catch |err| std.debug.panic("loop: {}", .{err});
    const listener = xev.TCP.initFd(app.app_listen(port, @intFromBool(xev.backend == .epoll)));
    var completion: xev.Completion = undefined;
    var app_kind = kind;
    listener.accept(&loop, &completion, c_int, &app_kind, accepted);
    loop.run(.until_done) catch |err| std.debug.panic("run: {}", .{err});
}

pub export fn main(argc: c_int, argv: [*][*:0]u8) callconv(.c) c_int {
    app.app_main(argc, argv, serve);
}
