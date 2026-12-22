#!/bin/sh
# Builds the arena into DIR: libratev's servers and the floors with cc, and each opponent from its own pinned source, fetched into
# DIR or its tool's cache (nothing is vendored). An opponent whose tool or source is missing is skipped, and run.py's rows
# of it fail alone.
#
#   bench/arena/build.sh DIR        needs cc; git and cmake (libuv), zig 0.17 (zio.ev, libxev, Anole), cargo (compio-driver). Bun is a download: put its binary at DIR/bun
set -eu
mkdir -p "$1"
out=$(cd "$1" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
cc="${CC:-cc} -O2 -Wall -Wextra -pthread"
LIBUV=v1.53.0

make -s -C "$root" OUT="$out/driver" "$out/driver/libratev.a"
$cc -fPIC -c "$here/app.c" -o "$out/app.o"
$cc "$here/load.c" -o "$out/load"
$cc "$here/uring.c" "$out/app.o" -o "$out/uring"
$cc "$here/epoll.c" "$out/app.o" -o "$out/epoll"
$cc -I"$root" "$here/ratev.c" "$out/app.o" "$out/driver/libratev.a" -o "$out/ratev"
# The driver's sources compiled with the server, as docs/IO_URING.md says to for the last cycles.
$cc -flto -I"$root" "$here/ratev.c" "$here/app.c" "$root/uring.c" "$root/epoll.c" "$root/common.c" "$root/socket.c" "$root/posix.c" "$root/version.c" -o "$out/ratev_lto"

libuv() {
    [ -d "$out/libuv" ] || git clone -q -c advice.detachedHead=false --depth 1 -b $LIBUV https://github.com/libuv/libuv "$out/libuv" &&
    cmake -S "$out/libuv" -B "$out/libuv/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DLIBUV_BUILD_SHARED=OFF >/dev/null &&
    cmake --build "$out/libuv/build" -j4 >/dev/null &&
    $cc -I"$out/libuv/include" "$here/uv.c" "$out/app.o" "$out/libuv/build/libuv.a" -ldl -o "$out/uv"
}
zig_servers() {
    (cd "$here" && zig build -Doptimize=ReleaseFast -Dcpu=native -Dapp="$out/app.o" --prefix "$out/zig" --cache-dir "$out/zig-cache") &&
    cp "$out"/zig/bin/* "$out/"
}
anole() {
    (cd "$here/anole" && zig build -Doptimize=ReleaseFast -Dcpu=native --prefix "$out/anole-out" --cache-dir "$out/anole-cache") &&
    cp "$out/anole-out/bin/anole" "$out/"
}
compio() {
    # No compiler cache: its daemon would outlive this script, and hold any lock the script runs under.
    (cd "$here/compio" && RUSTC_WRAPPER= APP_O="$out/app.o" RUSTUP_TOOLCHAIN=stable CARGO_TARGET_DIR="$out/compio" cargo build -q --release) &&
    cp "$out/compio/release/compio_server" "$out/"
}
for opponent in libuv zig_servers anole compio; do
    $opponent || echo "build.sh: $opponent didn't build; skipped" >&2
done
