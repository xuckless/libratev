const std = @import("std");

pub fn build(b: *std.Build) void {
    _ = @import("anole").addApp(b, .{ .name = "anole", .root_source_file = b.path("main.zig") });
}
