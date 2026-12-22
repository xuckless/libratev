// Anole, for context: a whole server, its hello example with a port and a thread count.
const std = @import("std");
const anole = @import("anole");

pub const std_options = anole.std_options;

fn plaintext(_: *anole.Request, res: *anole.Response) !void {
    res.body = "Hello, World!";
}

pub fn main(init: std.process.Init) !void {
    var args = init.minimal.args.iterate();
    _ = args.next();
    const port = args.next().?;
    var app = try anole.App.init(init.gpa, .{
        .executors = .exact(try std.fmt.parseInt(u8, args.next().?, 10)),
        // No server here ends a silent connection; by default Anole does, after 10 s without a request.
        .timeouts = .{ .read_header = null, .keepalive = null },
    });
    defer app.deinit();
    app.get("/plaintext", anole.noWait(plaintext));
    try app.listen(try std.fmt.allocPrint(init.arena.allocator(), ":{s}", .{port}));
}
