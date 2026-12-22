# io_uring: every feature, and what the driver does with it

The inventory of io_uring up to the running kernel (Linux 7.3.9: `last_op` 64, every opcode supported, `features` 0x3ffff, all 20 setup flags known), each with a verdict: **used**, **measured and rejected**, **not tried** (with the bound that makes it not worth it yet) or **not applicable**, and why. So nobody has to redo this. Numbers were measured with [ratio](https://github.com/xuckless/ratio), a runtime on this driver, and its bench servers: from ratio's `bench/decompose.py` (CPU per request or per MB, user, system and softirq split, syscalls) and this repository's `bench/notify_pingpong.c`, interleaved rounds, medians [min–max], on the i7-14700F of ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md) ("Machine"), with another agent's Frama-C job sharing it: compare within a block, not across.

A feature lands only if it wins on the same build switched on and off, or enables something real, and only if it keeps the driver's safety: the kernel never touches freed memory, no op reaches a closed or reused fd, handles stay generation-checked, CLOSE cancels its fd's ops. Every feature the driver takes has a startup fallback, and `RATEV_URING_OFF` (a comma-separated list of names, read at open) turns it off for an A/B. The ABI is untouched by all of them: no binding sees io_uring.

## Where the time goes first (2026-12-20)

Before features: HTTP keep-alive (ratio's `http_load`, 256 connections, one request in flight each), 8 workers on CPUs 0–7, µs of CPU per request (5 rounds, `decompose.py`, idle machine but for the Frama-C job). ratio's servers run on this driver; tpc is thread per core, ws work stealing; the others are Rust runtimes on their own rings or epoll:

| server | req/s | user | system | softirq | total | `io_uring_enter` per request | SQEs per request | user cycles (k) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| ratio tpc | 691k | 1.55 | 5.73 | 4.31 | 11.58 [10.5–13.8] | 2.06 | 2.02 | 9.4 |
| ratio ws | 545k | 2.17 | 6.64 | 4.90 | 13.72 | 2.02 | 1.98 | 12.2 |
| tokio per core | 932k | 0.34 | 4.17 | 3.96 | 8.47 | 0 (2.02 `recv`/`send`, 0.13 `epoll_wait`) | | 2.3 |
| monoio | 983k | 0.18 | 4.04 | 3.92 | 8.11 | 0.19 | 2.06 | 1.5 |
| glommio | 765k | 0.60 | 5.29 | 4.57 | 10.47 | 0.20 | 1.35 (+2.05 `recv`/`send`) | 3.9 |

So ratio's 40% over monoio is 1.4 µs of user time and 1.7 µs of system time, and the system part comes with **ten times the `io_uring_enter` calls**: one per task run that submitted. That is ratio's depth-first submit (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md), "io_uring features and submission order"), which pays when the op just submitted completes in the enter (an echo's receive with bytes already there), and in a request and reply exchange never does: the receive after the reply always waits. No io_uring feature changes that, so the first win was in the runtime, below: when a binding calls `wait` matters more than any feature.

User cycles, ratio tpc (`perf record -e cpu_core/cycles/u`, 2 s): the driver 13.5% (`push`, `owned`, `reap`, `take`, `submit`) and its copies 3% ([NERFS.md](NERFS.md) #3: requests are 40 bytes); the rest is ratio's runtime and its bench's request parsing (its locks 18%, its nerfs #2 and #32 in [THROUGHPUT_NERFS.md](https://github.com/xuckless/ratio/blob/main/THROUGHPUT_NERFS.md)). Kernel time can't be split by symbol here (`perf_event_paranoid` 2; no `sudo`), so the kernel's share is split by experiment, as before.

## A runtime's submit policy: enter at once until it misses

What ratio does now, a policy any binding can copy: after a task run that pushed, it calls `wait` with `min_complete` 0 at once (enters at once), but an enter at once that completes nothing for the task it ran for (a miss) switches to batched: later task runs' ops wait for the next batch (the park's or the fair turn's wait), which switches back. Echo's inline receives keep depth-first; a request and reply exchange pays at most a miss per batch. Measured with ratio:

| block (5 rounds) | enter at once | all batched (no enter at once) | enter at once until it misses |
|---|---:|---:|---:|
| http, 1 worker (CPU 2), µs per request | 7.29 [4.19–7.41] | 5.69 (−22%) | 6.15 (−16%), req/s +16% |
| http, 8 workers, µs per request | 14.47 [13.1–14.6] | 12.0 (−17%) | 12.51 (−14%), req/s +15% |
| echo 64 × 16 KB, 1 worker, ms per MB | 0.305 | 0.353 (+14%, MB/s −13%) | 0.303 (=) |
| echo 64 × 16 KB, 8 workers, ms per MB | 0.896 | 0.878 | 0.885 (=) |

Enters per request fell from 2.1 to under 0.1, user cycles per request by 30–35% (the syscall's own cache and TLB cost lands in user time), system time by 1 µs. The runtime's fairness bound is untouched: batched is FIFO.

**And reap at most about 128 completions a wait** (the `cap` of `ratev_driver_poll`). With thousands of busy connections one wait can bring thousands; handled all at once, the bytes the first of them received have left the cache by the time their replies are sent. At 4,096 busy connections it is worth 5% of the requests to libratev and 6% to a bare ring; at 64, nothing either way ([BENCHMARKS.md](BENCHMARKS.md)).

## The driver's own cost per op

`bench/driver_ops.c`, one thread on one P core: push, wait, reap and take of a batch of ops that complete at once, so what is left of `perf stat`'s user cycles is the driver's code and the syscall's edge. 2026-12-21, gcc 16.2.1 `-O2`, static library, under a machine-wide lock that keeps other jobs out; medians of 5 interleaved rounds [min–max], user cycles per op at 32 ops a wait (RECV and SEND of 64 bytes on a socket pair; lent: `push_buf`, `take_buf`):

| op | before | after | |
|---|---:|---:|---:|
| NOP | 68.3 [67.9–69.7] | 67.1 [67.0–67.6] | −2% |
| RECV, copied | 181.1 [171.8–182.2] | 145.3 [144.7–147.0] | −20% |
| RECV, lent | 175.1 [166.0–177.3] | 151.7 [150.5–154.4] | −13% |
| SEND, copied | 177.2 [176.7–187.8] | 155.2 [154.9–158.2] | −12% |
| SEND, lent | 174.2 [169.9–178.6] | 153.8 [153.2–154.4] | −12% |

Before is main at 9a8b0b7, after is 2.7 on it. 2.6 itself, in the same rounds: 66.5, 169.5, 168.0, 176.9, 174.5. In time the medians fall by 4–11 ns on ops whose syscall takes most of it (RECV 142 → 135 ns, SEND 315 → 304), but their ranges overlap: count it as cycles, not as latency.

**Since then (3.0).** The fixes of d7f1d72 (no busy wait, no result of a signal's, no lost Unix datagram) and the list that makes a CLOSE fast ([NERFS.md](NERFS.md) #33, #34) took some of it back. Same bench and batch, user cycles per op, medians, before those changes and at 3d8dbd8: NOP 66 → 69, RECV 141 → 160, SEND 151 → 174, POLL 66 → 97. Of that, the CLOSE's list is 8 a RECV or SEND and 25 a POLL.

**Won back (2026-12-22).** Growing the tables, and the results that need more than the CQE says, now stand apart from the path that every op takes, and an op's record is written once, in place. Medians of 5 interleaved rounds, user cycles per op at 32 a batch, before d7f1d72 → before this → now:

| | NOP | RECV | RECV, lent | SEND | SEND, lent | POLL |
|---|---|---|---|---|---|---|
| before d7f1d72 (1acb00c) | 63.9 | 138.3 | 142.0 | 149.5 | 145.1 | 64.9 |
| before this (9fa07d2) | 67.9 | 160.1 | 163.0 | 175.8 | 166.4 | 97.6 |
| now | 65.8 | 145.6 | 144.7 | 154.2 | 153.2 | 92.2 |

What is left, 2–6% (a POLL 42%), pays for the fast CLOSE and the correct waits. Tried and dropped: a way past `check_addr` for plain bytes, which gained nothing.

**What it was.** Push handed the datagram head room, `struct mhead` (512 bytes), to `fill` by value: every op with data copied 512 bytes, which only SENDMSG and RECVMSG read. And `enqueue` took the op by value: the copy loads the fd and opcode, two stores of the caller a moment before, as one word, which can't be forwarded from either. Both go by pointer now. The profile is flat after it (`push` 23%, `take` 13%, `owned` 13%, `reap` 11% of a lent RECV). The rounds below this table's were taken on 2.6, before the fixes between it and 2.7.

**Measured and rejected:**

- **Skipping the enter when nothing is pending and the CQ already holds `min_complete`**: a check in `submit`, before the enter. On echo servers (`bench/driver_echo.c`, copied, lent and depth-first `e8`; 64 connections × 16 KB pipelined, and 256 × 64 B) not one of 923,000 enters was skippable: a loop that reaps what it has before it waits again leaves nothing in the CQ, or has something to submit. The check costs 0.4–2% of user cycles (NOP at 2 a wait 129.2 → 129.7, at 32 62.9 → 63.6, RECV at 2 335.8 → 342.3). It would also have to keep the wake read armed and run the deferred task work that an enter runs.
- **`IOSQE_CQE_SKIP_SUCCESS`** on CLOSE's cancel: in the inventory below.
- **`thread_id` as an initial-exec TLS variable** in the shared library: `owned` reads it through `__tls_get_addr` there. −4 to −6% of the `.so`'s user cycles per op (77.7 → 72.7 for a NOP), 1 ns; but a library with initial-exec TLS needs static TLS room, so a late `dlopen` of it can fail (always, on musl), and Python and Node bindings load it so.

**For a user who counts cycles:** link the static library (the shared one costs a NOP 77.7 cycles for 63.3, a RECV 187 for 166) and build it with `-flto` with your program: 63.3 → 61.6 for a NOP, 165.7 → 136.6 for a RECV, 162.1 → 124.6 for a lent one (measured before the `fill` change). `-O3` alone gives 4–7% on ops with data. The default stays `-O2` without LTO, whose objects tie a library to one compiler.

## `ratev_driver_poll` and the idle clock

Driver 2.8, 2026-12-21, on io_uring, `bench/driver_ops.c` as above; medians of 5 interleaved rounds, ns [min–max] per op and user cycles per op. Pair is `wait_min` and `reap`, poll is `ratev_driver_poll`, timed is the pair on a driver that has called `ratev_driver_info`:

| op, ops a wait | 2.7, pair | 2.8, pair | 2.8, poll | 2.8, timed |
|---|---:|---:|---:|---:|
| NOP, 2 | 71.5 [71.2–72.2], 146.1 | 66.3 [66.1–66.7], 136.1 | 66.2 [66.1–66.4], 132.6 | 66.2 [66.1–66.3], 135.9 |
| NOP, 32 | 27.8 [27.7–28.2], 67.1 | 26.5 [26.4–26.6], 63.3 | 26.6 [26.5–26.8], 63.7 | 26.6 [26.5–26.7], 63.3 |
| RECV, 2 | 337 [330–358], 334 | 332 [330–333], 344 | 331 [330–357], 347 | 334 [331–355], 344 |
| RECV, 32 | 131.8 [131.5–133.6], 144.5 | 133.1 [132.8–133.9], 148.2 | 133.4 [133.0–134.0], 149.0 | 133.2 [132.8–135.9], 148.9 |
| SEND, lent, 2 | 427 [416–440], 343 | 424 [422–434], 349 | 436 [428–441], 352 | 428 [419–441], 350 |
| SEND, lent, 32 | 304 [301–311], 152.5 | 304 [300–307], 152.4 | 304 [300–308], 152.0 | 306 [299–308], 152.6 |

**From C the poll saves next to nothing**: one handle check, 3 cycles an op at 2 ops a wait (NOP), and noise on the rest. It is there for bindings, where each call crosses an FFI (cgo, JNI, a Python or Node extension), and for the simpler loop. 2.7 against 2.8 moves by a few per cent either way with no change on those paths but where the code lies: read nothing into it.

**The clock.** None of the ops above blocks, so timed costs nothing there. `bench/notify_pingpong.c`, where every wait blocks (two drivers on CPUs 2 and 4, 200,000 round trips, two blocking waits each, 5 rounds):

| | round trips/s | user + system µs per round trip |
|---|---:|---:|
| io_uring, untimed | 349,000 [342–356] | 2.59 |
| io_uring, timed | 350,000 [342–350] | 2.82 |
| epoll, untimed | 318,000 [317–321] | 3.02 |
| epoll, timed | 319,000 [315–321] | 3.03 |

So about 0.1 µs of CPU per wait that blocks on io_uring, two clock reads and the enter that submits apart from the block, and less than the noise on epoll. That is 9% of an exchange that does nothing else, so the clock is off until a driver's first `ratev_driver_info`: a runtime that never asks pays a test of one field.

## The inventory

### Setup flags

| flag | kernel | verdict | why |
|---|---|---|---|
| `SUBMIT_ALL`, `SINGLE_ISSUER`, `DEFER_TASKRUN` | 5.18, 6.0, 6.1 | **used** | Since driver 1. A worker owns its ring, and completions post only when it enters with GETEVENTS |
| `COOP_TASKRUN`, `TASKRUN_FLAG` | 5.19 | not applicable | `DEFER_TASKRUN` already runs task work only in the owner's enter. Skipping an enter on `IORING_SQ_TASKRUN` fired twice in 40000 enters (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md), "The kernel side") |
| `SQPOLL`, `SQ_AFF`, `ATTACH_WQ` | 5.1+ | **measured, rejected** | Bare ring (ratio's `uring_proto p`, the SQ thread pinned to its own P-core), 1 worker, 64 × 16 KB: CPU per MB 0.244 → 0.256 (+5%), MB/s 4106 → 3996 (−3%), and two cores busy where one was (iou-sqp at 72% of its core). The work only moves to the kernel thread. Excludes `DEFER_TASKRUN`. For thread per core with every core serving, there is no idle core to give it |
| `NO_SQARRAY` | 6.6 | **measured, rejected** | Built and switched (`RATEV_URING_OFF=no_sqarray` during the trial): http 13.04 → 13.27 µs per request off, echo 0.838 → 0.838 ms/MB, both inside a 15% spread; bare ring +0.8% (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md)). One indirection per SQE against ~5 µs of kernel work per request |
| `NO_MMAP`, `REGISTERED_FD_ONLY`, mem regions (huge pages) | 6.5, 6.13 | not tried | The rings are small and `MAP_POPULATE`d; the driver's ring work is 1.1% of all of ratio's CPU (ratio's [THROUGHPUT_NERFS.md](https://github.com/xuckless/ratio/blob/main/THROUGHPUT_NERFS.md), "The account"), so a TLB win there is bounded by it |
| `CQSIZE`, `CLAMP` | 5.5 | not applicable | The CQ is twice the SQ, reaped every loop; past it the kernel queues (`FEAT_NODROP`) |
| `IOPOLL`, `HYBRID_IOPOLL` | 5.1, 6.13 | not applicable | Polled block I/O on O_DIRECT NVMe; refuses sockets |
| `R_DISABLED`, `REGISTER_RESTRICTIONS`, `REGISTER_BPF_FILTER` | 5.10, 7.x | not applicable | Sandboxing a ring handed to code that isn't trusted; the driver hands its ring to no one |
| `SQE128`, `CQE32`, `SQE_MIXED`, `CQE_MIXED` | 5.19, 6.18 | not applicable | Big entries for `URING_CMD` passthrough (NVMe) |
| `REGISTER_RESIZE_RINGS` | 6.13 | not applicable | The queue's size is part of push's contract (-EBUSY when full, `entries` at open) |

### Entering and waiting

| feature | kernel | verdict | why |
|---|---|---|---|
| `IORING_ENTER_EXT_ARG`, min-wait (`min_wait_usec`, `FEAT_MIN_TIMEOUT`) | 5.11, 6.12 | **used** | `wait_min` (driver 2.2): gather completions with a bound |
| Registered ring fd (`REGISTER_RING_FDS`, `ENTER_REGISTERED_RING`) | 5.18 | **measured, rejected** | Built and switched: http 13.04 → 13.12 µs per request off (spread 12–13.6), echo 0.838 → 0.820 ms/MB, the notify ping-pong −4% system time on (within its spread); bare ring −1% (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md)). It saves the ring fd's `fdget` per enter, and with the submit policy above ratio enters under 0.1 times per request. It would also tie the ring to the registering thread, which a close must unregister |
| `ENTER_ABS_TIMER`, `REGISTER_CLOCK` | 6.12 | not applicable | A runtime's own timers give a relative bound (`max_ns`); TIMEOUT and waits count on CLOCK_MONOTONIC, which is `ratev_clock_ns` (BOOTTIME matters only across a suspend) |
| `ENTER_EXT_ARG_REG` (registered wait args) | 6.13 | not applicable | Saves copying 24 bytes per wait |
| `ENTER_NO_IOWAIT` | 6.15 | not tried | Changes iowait accounting, which some CPU governors boost on; no throughput effect expected |
| `SQ_WAIT`, `SQ_WAKEUP` | 5.x | not applicable | SQPOLL only |

### Files and descriptors

| feature | kernel | verdict | why |
|---|---|---|---|
| Registered files (`REGISTER_FILES(_SPARSE)`, `FILES_UPDATE`, `IOSQE_FIXED_FILE`) | 5.1+ | **rejected (measured on the bare ring; unsafe without an ABI change)** | Bare ring +0.5% (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md)). The gain is an `fget`/`fput` pair, two atomics, per op: under 0.5% of a 8–13 µs request. And the driver can't do it behind the ABI: an fd is the caller's integer, not the driver's (`ratev.h`), and a caller may close it with `ratev_close` or `close(2)`. A registered slot keeps the old file alive and open, and the fd number, reused by the next socket, would send ops to the old file. That is use after close, which the driver must never allow |
| Direct descriptors (`FILE_INDEX_ALLOC`, direct ACCEPT, SOCKET, OPENAT, `REGISTER_FILE_ALLOC_RANGE`, `FIXED_FD_INSTALL`, `ASYNC_CANCEL_FD_FIXED`) | 5.15–6.8 | **rejected for now** | They would be safe as a second handle space (a slot and a generation, like driver handles, CLOSE freeing the slot), but every binding would carry two kinds of fd, and every other backend emulate one. For the bound above, not worth an ABI major. Reconsider for an accept-heavy load, where direct ACCEPT also saves the fd table insert |
| `OPENAT`, `FSYNC`, `STATX`, `FTRUNCATE` | 5.6, 6.9 | **used** | Driver 2.5 |
| `OPENAT2`, `RENAMEAT`, `UNLINKAT`, `MKDIRAT`, `SYMLINKAT`, `LINKAT`, xattrs, `FALLOCATE`, `FADVISE`, `MADVISE`, `SYNC_FILE_RANGE`, `SPLICE`, `TEE`, `PIPE` | 5.6–6.16 | not applicable yet | File-system ops a general runtime will want. Each is a row in `OPCODES` and `OPS`, the blocking POSIX call on epoll and kqueue, -EOPNOTSUPP on IOCP |
| `REGISTER_IOWQ_AFF`, `IOWQ_MAX_WORKERS` | 5.14, 5.15 | not tried | The kernel's blocking workers (files) pinned to the shard's CPUs, or capped. Matters only for disk-bound file work on a thread-per-core server |

### Buffers

| feature | kernel | verdict | why |
|---|---|---|---|
| Driver-owned buffers, and lent buffers | — | **used** | [Nerf #3](NERFS.md#3-driver-owned-buffers-copied-in-and-out): the kernel only touches the driver's memory. A lent buffer lends that memory out: no copy either way. Used by ratio's bench servers' echo and proxy (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md), "Leases in the thread-per-core servers") |
| Registered buffers (`REGISTER_BUFFERS(2)`, `BUFFERS_UPDATE`, `READ_FIXED`, `WRITE_FIXED`, `IORING_RECVSEND_FIXED_BUF`, `READV_FIXED`, `CLONE_BUFFERS`) | 5.1–6.15 | **measured, rejected** | Bare ring within noise at 64 × 16 KB and slightly worse at 512 (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md)); with SEND_ZC on loopback no change. The pool would need one registered arena, capped by `RLIMIT_MEMLOCK` (8 MB here). Revisit with SEND_ZC on a real NIC, where pinning per op costs more |
| Provided buffer rings (`REGISTER_PBUF_RING`, `IOSQE_BUFFER_SELECT`, `PROVIDE_BUFFERS`), multishot RECV | 5.19, 6.0 | **measured, rejected** | Bare ring −15–27%; in the driver (an ABI 2.3 branch, not landed) +19–49% CPU per MB at equal fairness (ratio's [`bench/PROFILE.md`](https://github.com/xuckless/ratio/blob/main/bench/PROFILE.md), "Multishot receive"): it reads ahead of the sends, and a ring big enough not to run dry falls out of cache |
| Bundles (`IORING_RECVSEND_BUNDLE`), incremental consumption (`IOU_PBUF_RING_INC`) | 6.10, 6.12 | not tried | Bundles cut CQEs per read-ahead; incremental rings let small messages share a big buffer (HTTP's 40-byte requests). Neither touches why multishot lost (read-ahead, cold buffers), and the copy out of the ring stays (#3). Bound: monoio, with one RECV SQE per request and no multishot, is already 30% cheaper than ratio on this driver at equal SQEs. `FEAT_RECVSEND_BUNDLE` is only the driver's marker for `IORING_ACCEPT_DONTWAIT` (both 6.10) |
| `SEND_ZC`, `SENDMSG_ZC`, `IORING_SEND_ZC_REPORT_USAGE` | 6.0, 6.2 | **used, opt-in** | `RATEV_SEND_ZC` (2.1). On loopback it costs 2–11% more CPU per MB ([nerf #26](NERFS.md#26-no-zero-copy-send)); unchanged here. `REPORT_USAGE` would let `RATEV_MSG_COPIED` say when the kernel copied anyway; not used yet |
| Zero-copy receive (`REGISTER_ZCRX_IFQ`, `RECV_ZC`, `ZCRX_CTRL`) | 6.15 | not testable here | Needs a NIC with header split and flow steering; loopback has neither. The ABI could carry it as it is: a RECV_ZC's completion lends out a buffer of the zcrx area (`take_buf` gives a lent id), and its free returns the buffer to the refill ring, the LENT → UNLENT step of §6. Design only |

### Networking ops

| feature | kernel | verdict | why |
|---|---|---|---|
| `ACCEPT` with `IORING_ACCEPT_DONTWAIT`, READABLE and POLL (`POLL_ADD`) | 6.10 | **used** | [Nerf #9](NERFS.md#9-accept-never-waits): liburing#1704, an ACCEPT armed while another on the socket is cancelled loses its wakeup. Still open, and it reproduces on 7.3.9 ([ISSUES.md](ISSUES.md), kernel 1) |
| Multishot ACCEPT (`IORING_ACCEPT_MULTISHOT`), `ACCEPT_POLL_FIRST` | 5.19, 6.10 | not applicable yet | Same exclusive wait as #9, and the benchmarks accept once per connection lifetime: zero in steady state. For short connections it saves an SQE per accept; it needs an op with several completions in the ABI |
| `RECV`, `SEND`, `CONNECT`, `SENDMSG`, `RECVMSG`, `CLOSE` (with hard-linked cancels of its fd's ops, by user: one by fd goes through every request of the ring, 51 ms at 262,144), `ASYNC_CANCEL`, `TIMEOUT` | 5.1–5.6 | **used** | Since driver 1 |
| `IORING_RECVSEND_POLL_FIRST` | 5.19 | **measured, rejected** | −1 to −4% on RECV, −10% with SEND too: 99.9% of an echo's RECVs complete inline (ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md), "The kernel side") |
| `IORING_CQE_F_SOCK_NONEMPTY` | 5.19 | not tried | Would tell the runtime more bytes wait; the submit policy above already lets the next RECV go in at once when it completes inline |
| `SOCKET`, `BIND`, `LISTEN` | 5.19, 6.11 | not applicable | Socket setup is blocking in the ABI (no I/O wait); one call each |
| `URING_CMD` socket commands (`GETSOCKOPT`, `SETSOCKOPT`, `SIOCINQ`, `SIOCOUTQ`, `GETSOCKNAME`, `TX_TIMESTAMP`) | 6.7–6.18 | not applicable | `ratev_set_option` and `ratev_local_addr` never wait; TX timestamps would be a QUIC feature, a row of `ratev_dgram` when asked for |
| `SHUTDOWN` | 5.11 | **used** | Driver 2.7: half-close, for proxies, HTTP and TLS. The kernel always runs it in a worker (`REQ_F_FORCE_ASYNC`), so it costs a worker wake where `shutdown(2)` costs a syscall; once per connection |
| `POLL_ADD` with any mask | 5.1 | **used** | Driver 2.8's POLL, one-shot. Its CQE doesn't say which op it was and reap keeps no record of ops without data, so `RATEV_POLL_*` are Linux's own poll bits and pass unchanged |
| Multishot poll (`IORING_POLL_ADD_MULTI`), `POLL_REMOVE`'s update | 5.13 | not applicable | An op completes once in this ABI. A POLL costs an SQE each time, usually in an enter the loop makes anyway |
| NAPI busy poll (`REGISTER_NAPI`) | 6.9 | not testable here | Real NICs only; a per-driver setter when one can be measured |

### Waking, timers and the rest

| feature | kernel | verdict | why |
|---|---|---|---|
| **MSG_RING notify** (`REGISTER_SEND_MSG_RING`) | 6.13 | **used (landed)** | `ratev_driver_notify` posts a CQE into the owner's ring from any thread, instead of writing an eventfd whose READ every wait re-arms. Cross-thread wake, `notify_pingpong` (two drivers on CPUs 2 and 4, 200k round trips, 8 rounds each, interleaved): 267k [228k–465k] round trips/s on, 222k [202k–426k] off; CPU (user + system) per round trip 3.3 on, 4.6 off (−27%; in the fastest rounds of each, −10%). In ratio's HTTP servers wakes are rare (0.003 per request in ws) and it measured equal (ws 9.88 / 9.79 µs, hybrid 7.57 / 7.55). Notifies coalesce (a 3-state machine, model-checked: [`proof/genmc/wake.c`](../proof/genmc/wake.c)), so they can't pile up CQEs; a kernel that refuses it falls back to the eventfd at the first notify; `RATEV_URING_OFF=msg_ring` forces that |
| `MSG_RING` between rings (`IORING_MSG_DATA`, `MSG_SEND_FD`) | 5.18 | not applicable yet | A mailbox between drivers: a completion `{user, result}` posted into another driver's ring, one syscall, no lock. The natural ABI is `ratev_driver_post(driver, user, result)` from any thread; epoll and kqueue would emulate it with a locked queue and a notify, IOCP has it natively (`PostQueuedCompletionStatus`). Worth it when a runtime moves work between shards through it; ratio's inbox, for one, is a locked queue plus a notify, which is now the MSG_RING wake above |
| `FUTEX_WAIT`, `FUTEX_WAKE`, `FUTEX_WAITV` | 6.7 | not applicable | A thread parks in its own driver's wait already; a futex op would let it also wait on a user-space lock, which a runtime such as ratio never blocks on |
| `WAITID` | 6.7 | not applicable yet | Child processes; a row when a binding wants them |
| `EPOLL_CTL`, `EPOLL_WAIT` | 5.6, 6.15 | not applicable | Bridging a foreign epoll set; READABLE covers one fd |
| `LINK_TIMEOUT`, `TIMEOUT_REMOVE`, `TIMEOUT_MULTISHOT` | 5.5–6.4 | not applicable | A runtime's timers can live in its own structure bounding the wait (ratio: a wheel per worker, ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md), "Timers"); an op's deadline is a timer and a CANCEL |
| `IOSQE_IO_HARDLINK` | 5.5 | **used** | CLOSE's fd cancel runs first, whatever it finds |
| `IOSQE_CQE_SKIP_SUCCESS` | 5.17 | **measured, rejected** | On the CLOSE cancel, whose CQE reap drops anyway. A churn of connected TCP pairs, each made and then closed by two CLOSEs (`bench/driver_ops.c churn`, 9 rounds): user cycles per close 561 → 552 at 2 closes a wait, 412 → 403 at 32, 401 → 396 at 256 (−1 to −2%, spreads 4%), and ns per close 11692 → 11609, 11555 → 11552, 11916 → 11791, all inside the spread. One CQE is nothing beside a TCP close |
| `IOSQE_ASYNC` | 5.6 | **used** | Only for a CONNECT to a Unix address, which a cancel can't find otherwise ([ISSUES.md](ISSUES.md), kernel 2; [nerf #32](NERFS.md#32-a-connect-to-a-unix-address-runs-in-a-kernel-worker)), and an interrupted CONNECT |
| `IOSQE_IO_DRAIN`, `POLL_ADD_MULTI`, `READ_MULTISHOT`, `REGISTER_EVENTFD`, `PERSONALITY`, `SYNC_CANCEL`, `REGISTER_QUERY` | — | not applicable | Ordering barriers, readiness multishot, CQ notification to another loop, credentials, blocking cancel; `QUERY` (6.18) could replace the version markers in the open probe once the oldest supported kernel has it |

## What is left, by size

1. Above the driver: ratio's runtime spends 0.9 µs of user time per request against monoio's 0.2 after its submit policy. That is the runtime's, not the driver's (its nerfs #2 and #32).
2. System time: 4.8 µs per request against monoio's 4.2 at equal SQEs and fewer enters. Not split further without kernel samples; candidates are the driver's buffers (a 16 KB pool buffer per RECV where monoio reads into the connection's own; lent buffers remove the copy, not the buffer) and cache footprint.
3. The features above marked *not tried*, each bounded below 1–2% by the numbers cited.
