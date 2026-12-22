// app.h, for the Zig servers.
pub const CAP = 16384;

pub const Bytes = extern struct {
    in: [*]u8,
    out: [*]u8,
    have: usize = 0,
    src: [*]u8 = undefined,
    off: usize = 0,
    len: usize = 0,
};

pub const Serve = *const fn (port: c_int, app: c_int, flags: [*:0]const u8) callconv(.c) void;

pub extern fn app_answer(app: c_int, b: *Bytes) c_int;
pub extern fn app_listen(port: c_int, nonblocking: c_int) c_int;
pub extern fn app_main(argc: c_int, argv: [*][*:0]u8, serve: Serve) noreturn;
