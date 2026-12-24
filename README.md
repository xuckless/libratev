# libratev

<a href="#licence"><img src="https://img.shields.io/badge/license-MIT_OR_Apache--2.0-blue" alt="MIT OR Apache-2.0"></a>

**A universal C I/O driver, formally proven. One completion ABI over io_uring, epoll, kqueue and IOCP, for any
runtime with any async discipline.** Push an op, wait, reap its completion, take its bytes. What sits on top is
yours: state machines, callbacks, stackful coroutines, a readiness loop, a work-stealing runtime in another
language. [ratio](https://github.com/xuckless/ratio), an async runtime in Rattle, is its first user.

## Why

- **The driver owns every byte the kernel touches.** `push` copies the op's bytes in, `take` copies the result out,
  and only after the completion was reaped. A dropped future, a freed buffer or a moved object can never be written by
  the kernel. Lent buffers (`ratev_buf_alloc`, `push_buf`, `take_buf`) give zero copy under the same rule: a buffer is
  the caller's only while it is lent, and the driver never frees one the OS may still use.
- **Generation-checked handles, not pointers.** A driver is an integer handle checked against its slot's generation
  and its owner thread. A stale, made-up or foreign handle gives `-EBADF`, never a crash. Users of ops with data are
  checked keys, so `take` can't free bytes the kernel still holds. A pushed CLOSE can't close another driver's ring.
- **One ABI, four backends.** io_uring on Linux (epoll where io_uring is refused, as in Docker's default seccomp), kqueue
  on macOS and FreeBSD, IOCP on Windows. The same errors (`RATEV_E*`, one number on every OS), the same socket
  addresses (`struct ratev_addr`, no `sockaddr` reaches a binding), and the same behaviour, specified in
  [docs/CONTRACT.md](docs/CONTRACT.md) and run by one test suite on every backend.
- **Safe at any arguments.** Every function is safe on any input, on any thread, at any time, so a binding may take
  the contract as axioms. ratio's Rattle proofs do.

What that costs, and how to take each cost back, is in [docs/NERFS.md](docs/NERFS.md).

## What is proved

**Of the driver at ABI 3.2, frozen.** Every proof and check below ran on it and passed, on 2026-12-22. Since then only `kqueue.c` changed, which no proof covers.

Frama-C/WP with Alt-Ergo 2.6 only (Z3 proved false goals here: [docs/ISSUES.md](docs/ISSUES.md)), no `admit`, no
cache: `make prove` proves every goal again on each run. Each proved function's preconditions must pass a vacuity
probe, each call and branch a smoke test for contradictions, and 184 mutants of the code and the contracts must each fail their proof. Function by function, in
[docs/DRIVER_PROOFS.md](docs/DRIVER_PROOFS.md#status):

| Part | State |
|---|---|
| `common.c`: handles, owner threads, the fd bitmap, push's checks, held data, the buffer pool, take, lent buffers, sends that gather, wait and reap, close | **proved**: 60 functions, contracts and every memory access, overflow and cast (`-wp-rte`) |
| One owner per block (no block of the pool in two places, freed twice, or lost), of the real `common.c` with what WP trusts (`realloc`'s growth, failed allocations, drain, fork) | **checked, not proved**: every sequence of calls, of any length, in a tiny scope: up to 2 drivers, 2 users or 4 lent buffers ([bounds](docs/DRIVER_PROOFS.md#ownership-every-sequence-in-a-small-scope)), 50 mutants caught |
| `socket.c`: addresses and control messages to and from the OS's (glibc's layouts) | **proved**: 7 functions, glibc's `__cmsg_nxthdr` among them |
| `held_slot`, `lent_room` (they `realloc`), `take_returns`' frame | **trusted**, with the reason, and in the Eva run |
| `open`, the `push` wrappers, `drain`, the locks, the socket helpers, `posix.c`, `version.c` | **Eva** only: no contract, every alarm explained |
| The lock-free code: the return stack, notify, the io_uring ring indices and wake, IOCP's router | **GenMC**: every RC11 execution of small harnesses over the real code (a model for IOCP's router), with 20 mutants caught |
| `uring.c`, the io_uring backend | **explored, not proved**: every sequence of a few calls and of a simulated kernel's choices, up to stated bounds, on the real code; 107 bugs put in, all found (`make sim`) |
| `deque.c`: the work-stealing deque, an optional module ([docs/DEQUE.md](docs/DEQUE.md)) | **proved**: its 5 functions' sequential contracts and every access (WP), and its memory orders under **GenMC** (owner and thieves on the real code, 11 mutants caught) |
| The backends' own code (`uring.c`, `epoll.c`, `kqueue.c`, `iocp.c`) | **not proved**: tests, the fuzzer under ASan and UBSan, and TSan |

So the bookkeeping every backend shares is proved, and the code that talks to the kernel is tested, not proved.

## Quick start

```sh
make                          # build/libratev.a and build/libratev.so
make test                     # the contract tests, then the four examples
sudo make install             # ratev.h, both libraries and libratev.pc under PREFIX (/usr/local)
cc app.c $(pkg-config --cflags --libs libratev)
```

```c
#include "ratev.h"

int64_t d = ratev_driver_open(256);                    // one driver per thread
struct ratev_op op = {.user = 1, .fd = fd, .opcode = RATEV_RECV, .len = 4096};
ratev_driver_push(d, &op, NULL, 0);
ratev_driver_wait(d, 1);                               // submit, and block for a completion
struct ratev_done done[16];
int n = ratev_driver_reap(d, done, 16);
uint8_t buf[4096];
int got = ratev_driver_take(d, done[0].user, buf, sizeof buf); // the bytes that arrived, and frees the op's
```

Bazel: `bazel_dep(name = "libratev")` and depend on `@libratev//:ratev`. CMake: `add_subdirectory(libratev)` and link
`ratev` (or `libratev::ratev`). The work-stealing deque, `ratev_deque.h`, is in the same library for make and CMake,
and is `@libratev//:deque` in Bazel; it needs nothing of the driver. Both headers include as they are from C++. Linux needs 6.10 or newer for io_uring; older kernels get the epoll backend.

## Examples

Four echo servers in [examples/](examples/), one per async discipline, each under 120 lines. `make examples` builds
them and `make test` runs each against [examples/smoke.c](examples/smoke.c): eight connections at once, messages of
1 byte to 10 KB.

| Example | Discipline |
|---|---|
| [state_machine.c](examples/state_machine.c) | Stackless: one phase per connection, one transition function, as a compiled `async fn` |
| [callbacks.c](examples/callbacks.c) | Callbacks: each op pushed with the function to call, as libuv |
| [coroutines.c](examples/coroutines.c) | Stackful coroutines on `ucontext`: straight-line code per connection, as Go or Lua |
| [readiness.c](examples/readiness.c) | A readiness loop: POLL, then the program's own non-blocking `recv` and `send`, as epoll, mio, or a library that does its own I/O |

## Docs

- [CONTRACT.md](docs/CONTRACT.md): the ABI, what every backend must do and what every binding may rely on
- [DRIVER_PROOFS.md](docs/DRIVER_PROOFS.md): what is proved, how each proof was checked, what is assumed and left
- [BENCHMARKS.md](docs/BENCHMARKS.md): against zio, libxev, libuv, compio-driver and bare io_uring and epoll, losses included
- [NERFS.md](docs/NERFS.md): every place the driver gives up speed on purpose, with its cost
- [IO_URING.md](docs/IO_URING.md): every io_uring feature, used or not, and why; [C_DRIVERS.md](docs/C_DRIVERS.md): against libuv, liburing, libxev and others
- [ISSUES.md](docs/ISSUES.md): kernel and proof-tool bugs met
- [DEQUE.md](docs/DEQUE.md): the work-stealing deque of ids for a runtime's run queues: API, proofs, numbers

The proofs and checks, all in the Makefile: `make prove`, `make prove-vacuity`, `make mutants` (in the
`framac/frama-c:33.0` image: `proof/box.sh make prove prove-vacuity mutants`), `make eva`, `make scope`, `make sim`, `make genmc`, `make fuzz`.

## Status

ABI 3.2, numbered on from the driver it was inside ratio ([what each version changed](docs/CONTRACT.md#2-version)). CI builds and tests it on Linux (io_uring and epoll), macOS,
FreeBSD and Windows. The ABI is stable within a major version.

**The driver is frozen at 3.2**: it changes for a bug, for a fix of the kernel bugs it works around ([ISSUES.md](docs/ISSUES.md)), or for a new io_uring, epoll or kqueue feature worth having.

## Licence

Copyright 2026 xuckless. MIT OR Apache-2.0, at your choice: [LICENSE-MIT](LICENSE-MIT), or
[LICENSE-APACHE](LICENSE-APACHE) with [NOTICE](NOTICE).

Except five files the proofs use, which hold code from elsewhere and stay under its licence, the GNU LGPL 2.1
([proof/LICENSE-LGPL-2.1](proof/LICENSE-LGPL-2.1)). None is compiled into the library or installed with it:

- `proof/include/sys/socket.h`, `proof/include/netinet/in.h`, `proof/include/sched.h` and `proof/cmsg_align.c`:
  from the GNU C Library, LGPL-2.1-or-later
- `proof/machdep.yaml`: from Frama-C, LGPL-2.1-only
