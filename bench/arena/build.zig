// The Zig servers: zio.ev's and libxev's, one binary per backend each.
const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const app = b.option([]const u8, "app", "app.c, compiled").?;
    const Backend = enum { io_uring, epoll };
    for ([_][]const u8{ "zio", "xev" }) |lib| {
        for ([_]Backend{ .io_uring, .epoll }) |backend| {
            const exe = b.addExecutable(.{ .name = b.fmt("{s}_{s}", .{ lib, @tagName(backend) }), .root_module = b.createModule(.{
                .root_source_file = b.path(b.fmt("{s}.zig", .{lib})),
                .target = target,
                .optimize = optimize,
                .link_libc = true,
            }) });
            const m = exe.root_module;
            m.addObjectFile(.{ .cwd_relative = app });
            if (lib[0] == 'z') {
                // One loop a thread, none shared: zio's fastest scheduling mode for its completions.
                const dep = b.dependency("zio", .{ .target = target, .optimize = optimize, .backend = @tagName(backend), .scheduling = @as([]const u8, "single_executor") });
                m.addImport("zio", dep.module("zio"));
            } else {
                m.addImport("xev", b.dependency("libxev", .{ .target = target, .optimize = optimize }).module("xev"));
                const options = b.addOptions();
                options.addOption(Backend, "backend", backend);
                m.addOptions("options", options);
            }
            b.installArtifact(exe);
        }
    }
}
