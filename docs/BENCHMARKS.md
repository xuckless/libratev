# Benchmarks

libratev against the event loops and drivers a runtime could be built on instead, and against loops written straight on the kernel. Measured 2026-12-22 on ABI 3.2, the
frozen driver. Losses are here with the wins: [where it loses](#where-it-loses) lists them.

**In short.** On io_uring a server on libratev is up to 4% behind the same server on zio or libxev at 64 to 256 connections, 3 to 7% behind at 4,096, ahead of both at opening
connections on one thread, and ahead of libuv nearly everywhere. On epoll it is level with zio's or ahead, but for 8 threads at 4,096 connections and at opening them. What a program gets for those few percent is in [NERFS.md](NERFS.md): memory the kernel can't write after it is freed,
handles that can't go stale, one contract over four kernels.

## What is measured

The same small server, written once on each: `bench/arena/`. All share the HTTP parsing, the replies and the buffers (`app.c`), so what differs is the loop under it.

| Server | What |
|---|---|
| `floor-uring`, `floor-epoll` | No library: the loop straight on io_uring's rings, or on epoll. They check nothing and are the bar, not a rival |
| `ratev-*` | libratev on that backend. `copy`: bytes copied through the driver's buffers. `lent`: RECV and SEND in place in lent buffers |
| `zio-*` | [zio](https://github.com/xuckless/zio)'s event loop, the fork that Anole uses at d7380db, 57 commits ahead of upstream |
| `libxev-*` | [libxev](https://github.com/mitchellh/libxev) at 451a2bc |
| `libuv` | [libuv](https://github.com/libuv/libuv) 1.53.0 (epoll) |
| `compio-driver` | [compio-driver](https://crates.io/crates/compio-driver) 0.12 (io_uring) |
| `anole`, `bun` | Whole HTTP servers, [Anole](https://github.com/xuckless/anole) 0.7.0 and Bun 1.5.0, for context only: they do far more per request, so they say nothing about the loops |

We wrote every server, and Anole and the zio fork are the author's too. Someone who knows zio, libxev, libuv or compio better may get more out of it.

| Load | What |
|---|---|
| `http-N` | N connections, each a GET and its small reply, over and over; "16 pipelined": 16 GETs a write |
| `echo` | 64 connections, each message sent back |
| `churn` | 64 at a time: connect, one GET, its reply, close |
| `idle-N` | 256 busy connections among N in all, the rest silent |

One i7-14700F, Fedora 44, Linux 7.3.10, loopback. The server has CPU 2, or CPUs 0 to 7 (four P cores, two threads each); the load generator has others. A median of three rounds of 2 s each; every
round starts each server afresh, in a rotated order, on a machine already warm. A server's fastest and slowest round differ by up to 8% on one thread and 4% on eight, so **differences of a few percent between two rows are near the noise.**

## One thread

Requests a second.

| server | http-1 | http-64 | http-4096 | http-64, 16 pipelined | echo 1 KB | echo 16 KB | churn |
|---|---:|---:|---:|---:|---:|---:|---:|
| floor-uring | 163.3k | 578.0k | 332.3k | 7.73M | 549.2k | 278.7k | 244.5k |
| floor-epoll | 161.9k | 504.1k | 336.5k | 6.66M | 485.4k | 240.6k | 183.5k |
| ratev-uring-copy | 162.3k | 557.5k | 316.2k | 7.38M | 520.5k | 225.1k | 220.0k |
| ratev-uring-lent | 161.5k | 559.5k | 320.6k | 7.35M | 523.1k | 268.9k | 219.5k |
| ratev-epoll-copy | 159.3k | 521.1k | 302.8k | 6.96M | 490.3k | 219.2k | 211.8k |
| ratev-epoll-lent | 160.6k | 521.1k | 308.7k | 7.07M | 496.7k | 263.2k | 212.8k |
| zio-uring | 163.2k | 568.2k | 337.5k | 7.51M | 541.5k | 278.0k | 205.4k |
| zio-epoll | 161.5k | 518.2k | 309.1k | 6.89M | 494.4k | 265.3k | 173.3k |
| libxev-uring | 158.5k | 571.7k | 345.5k | 7.66M | 541.9k | 278.0k | 186.1k |
| libxev-epoll | 139.7k | 295.9k | 153.8k | 4.22M | 285.9k | 184.3k | 87.7k |
| libuv | 159.7k | 500.7k | 297.9k | 6.70M | 480.7k | 243.7k | 167.0k |
| compio-driver | 162.4k | 544.8k | 310.7k | 7.29M | 520.7k | 264.9k | 192.2k |
| anole | 154.1k | 429.5k | 249.5k | 2.43M | – | – | – |
| bun | 154.5k | 459.5k | 303.9k | 3.16M | – | – | – |

## Eight threads

| server | http-256 | http-4096 | http-256, 16 pipelined | churn |
|---|---:|---:|---:|---:|
| floor-uring | 1.46M | 1.46M | 20.44M | 440.1k |
| floor-epoll | 1.38M | 1.30M | 18.81M | 413.0k |
| ratev-uring-copy | 1.42M | 1.36M | 19.80M | 427.9k |
| ratev-uring-lent | 1.42M | 1.36M | 20.06M | 427.8k |
| ratev-epoll-copy | 1.42M | 1.36M | 19.77M | 411.5k |
| ratev-epoll-lent | 1.42M | 1.35M | 19.95M | 409.1k |
| zio-uring | 1.45M | 1.41M | 20.29M | 441.8k |
| zio-epoll | 1.42M | 1.40M | 19.50M | 427.2k |
| libxev-uring | 1.45M | 1.41M | 19.68M | 442.0k |
| libxev-epoll | 679.6k | 607.9k | 10.19M | 228.3k |
| libuv | 1.36M | 1.31M | 18.73M | 418.0k |
| compio-driver | 1.42M | 1.38M | 19.95M | 445.1k |
| anole | 1.12M | 906.0k | 7.72M | – |
| bun | 1.27M | 1.25M | 10.00M | – |

In this churn the load generator is itself 96 to 99% busy: it caps the servers near 440k, and their true differences may be larger.

## Where it loses

- **To the bare io_uring loop:** 1 to 7%, and 10% at churn on one thread. That is the driver's bookkeeping: handles, held slots, checks.
- **At 4,096 connections:** 7% behind libxev and 5% behind zio on one thread, 3 to 4% on eight. With so many connections each op's records are out of the cache by its completion.
- **Copies at 16 KB:** `copy` is 16% behind `lent`. Small messages cost the same either way; above a few KB, lend.
- **`lent` at 16 KB** is still 3% behind zio and libxev.
- **Churn on eight threads:** 3 to 4% behind zio, libxev and compio-driver, under a load generator at its limit.
- **Idle connections:** one driver holds at most 2^20 ops with data. The server here uses two a connection, so one thread stops at 524,287; the bare loop has no such limit.

## Idle connections

256 busy connections among many silent ones, one thread, one round. Bytes are the server's, for each connection, after one exchange with it. The kernel takes about 4 KB more for each, whoever
the server is (Anole: 6.7 KB).

| Server | requests/s, 16k | requests/s, 256k | bytes, 256k |
|---|---:|---:|---:|
| `floor-uring-ready` | 547k | 520k | 65 |
| `ratev-uring-ready` | 520k | 506k | 513 |
| `ratev-epoll-ready` | 402k | 383k | 586 |
| `bun` | 443k | 418k | 387 |
| `floor-uring` | 567k | 532k | 8,443 |
| `ratev-uring-lent` | 539k | 516k | 8,871 |
| `zio-uring` | 571k | 524k | 8,610 |
| `libxev-uring` | 543k | 560k | 8,703 |
| `libuv` | 466k | 483k | 8,723 |
| `compio-driver` | 513k | 493k | 8,513 |
| `anole` | 397k | closed connections | |

The `ready` servers hold no buffers for a silent connection: they wait with READABLE, and take buffers when bytes come. The others keep two of 4 KB each, which is this server's choice and not their loop's: all of them can wait for readiness too.
On epoll that costs an extra syscall a request.

**A million** (1,000,000 connections, 14 GB for the servers, the load and the kernel's side of both). Every server that keeps its buffers ran out of memory or, on libratev, of slots. On two threads:

| Server | requests/s | bytes a connection |
|---|---:|---:|
| `floor-uring-ready` | 890k | 64 |
| `ratev-uring-ready` | 827k | 358 |
| `bun` | 780k | 387 |
| `ratev-epoll-ready` | 676k | 392 |

On one thread the bare loop held it at 466k, the ones on libratev stopped at their slots, and Bun failed. Anole closed connections at 256k in three tries of three; we didn't look for a setting that prevents it.

## What the server must do

Two choices of the program over the driver matter more than the driver's own cost. Both were measured with the driver just before its last proofs, which changed no speed (`driver_ops`, before and after).

### Completions a wait

With 4,096 busy connections one wait can bring thousands of completions. Handled in one go, what came first has left the cache by its reply. Reap about 128 a wait:

| At most a wait | `http-4096` | `http-64` |
|---|---:|---:|
| all (`ratev-uring-lent` then) | 309.9k | 555.9k |
| 256 | 319.1k | 552.7k |
| 128 | 321.7k | 558.4k |
| 64 | 324.8k | 561.1k |
| 32 | 322.5k | 543.9k |

The bare loop gains more, 333.4k to 352.7k at 128; its rows above take all there are.

### Accepts

After a READABLE on the listener, push as many ACCEPTs as will get a connection: twice the last batch if all of it did, else as many as did, at least one.

| ACCEPTs after each READABLE | churn, 1 thread | churn, 8 threads |
|---|---:|---:|
| one | 183.9k | 436.1k |
| as many as will get one | 219.6k | 426.2k |

Always 16 gave 358k on 8 threads, in an earlier run: an ACCEPT that finds nothing takes an fd and gives it back, under a lock that all threads of the process share.

## What isn't measured

- **A real network card.** All is loopback, where the kernel's TCP is most of every request, the client's half included.
- **macOS, FreeBSD and Windows.** kqueue and IOCP are tested in CI, never timed against anything.
- **Zero-copy sends** on hardware: only to a dummy device ([IO_URING.md](IO_URING.md)).
- **Files, UDP and TLS** against these rivals.
- **`libxev-epoll`** is far behind its io_uring rows. We didn't look into why; it may be our server.

## Running it

```sh
bench/arena/build.sh DIR                                             # each rival from its pinned source; Bun's binary goes at DIR/bun
bench/arena/apart.sh bench/arena/run.py DIR 3 1 http-64,churn-64     # rounds, threads, loads; CSV on stdout
bench/arena/table.py results.csv 1                                   # the tables here
```

`apart.sh` gives it a network namespace and a memory cap of its own. Our runs are in `bench/arena/results/`, with latency, CPU a request, syscalls and memory for each.
