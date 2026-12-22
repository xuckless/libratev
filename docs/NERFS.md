# Throughput nerfs

Every place where the driver gives up speed on purpose, to be memory safe or correct. These are choices, not bugs. Each is listed with what it buys, what it costs and the one change that takes it back, so a binding or a port can reverse any of them knowingly.

The entries and their numbers come from [ratio](https://github.com/xuckless/ratio), a runtime on this driver, whose [full list](https://github.com/xuckless/ratio/blob/main/THROUGHPUT_NERFS.md) also has the runtime's own nerfs; the numbers are kept, so "#3" means the same entry in both. Costs were measured with ratio, or with the driver alone (`bench/driver_echo.c`, `bench/driver_udp.c`), as each entry says. At one worker, 64 connections × 16 KB, about three quarters of ratio's CPU is kernel work that any io_uring server pays; the driver's copies are about 7% (#3), reversible with lent buffers. The driver's epoll backend costs what its io_uring one does, within 1% (#28).

## At a glance

Groups: **M** memory safety, **C** correctness or liveness, **N** an io_uring feature not used. What each group means for reversing it is under [How to read the costs](#how-to-read-the-costs).

| # | | nerf | what it buys | what it costs | how to reverse it |
|---:|:-:|---|---|---|---|
| [3](#3-driver-owned-buffers-copied-in-and-out) | M | The driver owns all kernel-visible memory: one copy per op | The kernel never touches freed or moved memory; makes a binding's axioms ([CONTRACT.md](CONTRACT.md) §1) true | 10–13% of ratio's user cycles (measured); 7% of all its CPU | **Reversed, opt-in: lent buffers** (driver 2.1): −6–7% CPU per MB at 1 worker; −13% at 8 per-core workers (ratio's echo and proxy) |
| [9](#9-accept-never-waits) | C | ACCEPT never waits; READABLE waits instead | A kernel race can't strand a connection in the backlog (liburing#1704) | 3 ops per idle accept; 0 in steady state | A plain waiting ACCEPT, on a fixed kernel |
| [10](#10-fd-bitmap-and-checked-closes) | M | fd bitmap; closes checked against it | `notify` can't write into a stranger's reused fd | two atomic writes and a read per close; 0 in steady state ([iocp] one global lock per close) | Plain `close`, if no caller ever touches a driver's fd |
| [11](#11-integer-driver-handles) | M | Generation-checked integer driver handles, owner thread only | No use after close, made-up handle or second thread on a ring | est. <1% user | Pass a pointer; in Rust, a `!Send` driver |
| [12](#12-tagged-users-and-reserved-users) | M | Tagged users for ops with data; reserved users refused | `take` can't free bytes the kernel holds; the notify read can't be swallowed | est. ~0 | Goes with #3 |
| [13](#13-notify-under-the-table-lock) | M | `notify` under the global `table_lock` | A notify racing a close can't write a reused fd | ±0.5% MB/s (measured) | Not worth it |
| [16](#16-size-caps-and-clamps) | M | Size caps and clamps | No truncated length, huge allocation or out-of-bounds count | ~0 (est.) | Raise the cap; keep the clamps |
| [19](#19-windows-the-iocp-router-under-the-table-lock-reversed) | M | Windows: the IOCP router took the global lock per batch | No repost to a port a close is freeing | one lock per batch (not measured) | **Reversed (driver 2.1):** an epoch that close waits on |
| [20](#20-datagram-ops-carry-their-peer-in-the-drivers-buffer) | M | Datagram ops hold a 256-byte head in the driver's buffer | The kernel never reads a `msghdr` or address from freed memory; no OS `sockaddr` in bindings | a size class up and a conversion per datagram (not measured) | **Reversible for a connected socket** (`RATEV_RECV_DGRAM`) |
| [21](#21-connected-datagram-receives-report-truncation) | C | Connected datagram receives report truncation | No silently cut datagram | a sender written and decoded per datagram | **Reversed (driver 2.1, `RATEV_RECV_DGRAM`)**, truncation still reported: user cycles per MB −10% and −19% |
| [26](#26-no-zero-copy-send) | N | No zero-copy send (`SEND_ZC`) | A buffer is never reused while the kernel holds it | on the bare ring −35–53% CPU per MB with 64 KB sends, but −13% MB/s at 64 connections, unusable at 16 KB (measured) | **Reversible (driver 2.1, `RATEV_SEND_ZC`)**; through the driver on loopback it cost +2–11% CPU per MB |
| [28](#28-epoll-backend-completions-emulated-on-readiness) | C | epoll backend: completions emulated on readiness, an op that would block tried twice | Same contract where io_uring is refused (Docker's seccomp, `io_uring_disabled`); a reused fd number never left unarmed | user cycles per MB ×2 on the driver echo, total CPU per MB within ±1% of io_uring (measured) | Edge-triggered, registered once per fd, if every close is seen |
| [29](#29-datagram-metadata-ops-copy-and-carry-a-512-byte-head) | M | SENDMSG and RECVMSG copy their payload and carry a 512-byte head | The kernel reads its `msghdr`, address and control messages only from driver memory; no OS `cmsg` in bindings | a copy per op and a size class up; at 1200-byte GSO bursts 0.09 ms CPU per MB in all (not split out) | A lent buffer with room for the head, as #3's |
| [31](#31-epoll-and-kqueue-file-ops-block-the-owner-thread) | C | epoll and kqueue: OPENAT, FSYNC, STATX, FTRUNCATE (and file READ, WRITE) are the blocking call, made by the owner thread | One contract for files on every backend, with no thread pool outside what the driver's tests check | 0 with a warm cache (measured: 1 GiB in 1 MiB blocks within 2% of io_uring); a cold read, a disk-bound write or an `fsync` stops the owner thread for its whole latency (not measured) | A blocking pool in the driver: a thread, a queue and a wake per op. io_uring, the Linux default, already runs them in kernel workers |
| [33](#33-an-op-whose-fd-cant-tell-when-it-may-go-on-tries-again-after-a-pause) | C | An op whose fd can't tell when it may go on (a full Unix datagram peer) tries again after pauses of 1/16 to 1 ms | No busy loop, and on io_uring no lost datagram | Up to 1 ms of latency, 1/32 ms more per other op pausing; about 2% of a core while one waits | A probe socket connected to the peer, or a connected socket |
| [34](#34-a-close-cancels-its-fds-ops-one-by-one-from-a-list) | C | [uring] a list per fd number of the ops that a CLOSE cancels, each by its user | A CLOSE that takes time with every op the ring has pending | 8 cycles per recv and send, 25 per POLL; 36 to 72 bytes per poll in flight | A kernel that finds an fd's requests at once |

## How to read the costs

- Numbers come from ratio's [`bench/PROFILE.md`](https://github.com/xuckless/ratio/blob/main/bench/PROFILE.md) (one worker, 64 connections × 16 KB, `perf` on user cycles) and [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md) (MB/s), or from this repository's `bench/` where an entry says so. "% user" is a share of ratio's user-space cycles. At the profiled point user time was about 27% of ratio's total CPU, so multiply by about 0.27 for a share of all CPU; the kernel side is the rest and is not touched by anything here.
- "est." marks an estimate, with how it was made. Nothing labelled est. was measured on its own.
- `uring.c` is cited by function name, since its lines move.

Groups:

- **M, memory safety.** Never reverse lightly: undoing one hands the invariant to the caller, and getting it wrong is use-after-free, a kernel write into freed memory, or a write into someone else's fd.
- **C, correctness or liveness.** Undoing one is memory safe, but can hang an op, lose a wakeup, or lose a connection.
- **N, not used.** An io_uring feature the driver doesn't use by default. Measured on a bare ring (ratio's [`bench/uring_proto.c`](https://github.com/xuckless/ratio/blob/main/bench/uring_proto.c)), and through the driver where it has a switch.

## Memory safety

### 3. Driver-owned buffers, copied in and out

- **What:** `push` copies a send's bytes into a driver buffer and the SQE points there; `take` copies a receive's bytes out after the completion is reaped. One `memcpy` per op with data.
- **Protects against:** the kernel writing into, or reading from, memory that was freed or moved after its future was dropped or its buffer reallocated. Also what makes a binding's proof possible: a prover that takes an FFI call as touching its arguments only during the call ([CONTRACT.md](CONTRACT.md) §1) can't follow io_uring, which writes later.
- **Cost, measured with ratio:** 10–13% user cycles (ratio's `bench/PROFILE.md`, hotspot 3: `__memmove_avx_unaligned_erms` 9.6%, 10.4% after the lock work). The `malloc` per op is gone (the size-class pool: +2–5% at 1 worker). At 1 worker, 64 × 16 KB, about 6% of all CPU, plus 1.3% of all CPU in kernel time for the extra buffers in cache.
- **Where:** `common.c`: `fill` (push's copy in) and `take_held` (take's copy out); each backend points the OS at the held bytes.
- **To reverse:** set `sqe->addr` to the caller's buffer. The caller must then keep that buffer alive and unmoved until the completion is reaped, even if its future is dropped first, and the `held` table goes (#12 with it). The driver's close must then wait for or cancel every op before the caller's memory can go, or leak it, as `ratev_driver_drain` waits today.
- **Reversible since driver 2.1, without giving up the driver's ownership:** lent buffers (`ratev_buf_alloc`, `ratev_driver_push_buf`, `ratev_driver_take_buf`, `ratev_buf_free`; [CONTRACT.md](CONTRACT.md) §6, "Lent buffers"). The driver lends its own pooled buffer; the op runs on it in place; take_buf hands it back. The OS still only ever touches driver memory, and a lent buffer can't be freed or reused while an op has it (-EBUSY), so a dropped future or a close is still safe. The caller's one rule: don't touch a buffer between push_buf and take_buf. Measured on `bench/driver_echo.c` (one thread on the driver, no runtime; `c` copies, `l` lends), server on CPU 2, `echo_load` with 8 threads on 16–27, 5 interleaved rounds, 36 s of every CPU spinning before each, `perf stat` over 2.5 s, medians [min–max], machine loaded by other work:

  | | MB/s | server CPU ms per MB | user Mcycles per MB |
  |---|---|---|---|
  | copy, 64 × 16 KB | 3145 [2661–3195] | 0.318 [0.313–0.376] | 0.211 |
  | lent, 64 × 16 KB | 3556 [2103–3640] | 0.281 [0.275–0.476] | 0.018 |
  | copy, 512 × 200 KB | 1461 [1214–1864] | 0.685 [0.537–0.824] | 0.506 |
  | lent, 512 × 200 KB | 1942 [1535–2097] | 0.515 [0.477–0.652] | 0.023 |

  The copies were 92–96% of the driver's user cycles; CPU per MB falls 12% and 25%, more than the 7% measured in ratio at 64 × 16 KB, since this server has no runtime around the driver.
- **Measured in a runtime:** ratio's `Lease` is an opt-in lent buffer per op (CONTRACT.md §6, "Leases"); its copying ops stay the default. A lease used on another worker than the one that lent it is copied once there. Since driver 2.4 it is freed where it is dropped, on any thread (`ratev_buf_return`), not sent home: at 28 workers in ping-pong that took its p99 from 1017 to 443 µs and its CPU per MB down 18% (ratio's `bench/README.md`, "Leases freed where they drop"). ratio's echo through one lease per connection against its copying echo, 1 worker on CPU 2 and `echo_load` with 8 threads on 16–27, 28 workers unpinned; 5 interleaved rounds per point after 40 s of every CPU spinning, `/proc` CPU time and `perf stat` user cycles over the 2 s window, medians [min–max], machine loaded by other work:

  | point | MB/s copy | MB/s lease | CPU ms per MB copy | CPU ms per MB lease | change per round | user kcycles per MB copy → lease |
  |---|---|---|---|---|---|---|
  | 1 worker, 64 × 16 KB | 3647 [3511–3723] | 3852 [3574–3879] | 0.208 [0.204–0.212] | 0.192 [0.191–0.208] | −7.3% [−9.3–0.0] | 328 → 241 |
  | 1 worker, 512 × 200 KB | 2414 [2408–2425] | 2510 [2507–2521] | 0.325 [0.323–0.326] | 0.306 [0.305–0.309] | −5.7% [−6.2–−4.8] | 438 → 265 |
  | 28 workers, 64 × 16 KB | 8118 [7576–8291] | 8338 [8249–8501] | 0.618 [0.600–0.693] | 0.578 [0.564–0.601] | −5.5% [−16.6–−1.4] | 1470 → 1203 |
  | 28 workers, 512 × 200 KB | 10689 [10406–10898] | 10703 [10494–10849] | 0.445 [0.432–0.452] | 0.465 [0.435–0.487] | +4.6% [−0.7–9.0] | 905 → 854 |
  | 8 per-core shards, 64 × 16 KB, 2026-12-20 | 7288 [7250–7370] | 7332 [7280–7670] | 0.788 [0.736–0.830] | 0.688 [0.654–0.723] | −13% | 742 → 529 |
  | 1 shard, the same | 2475 [2370–2510] | 2624 [2600–2680] | 0.404 [0.398–0.423] | 0.381 [0.373–0.385] | −6% | 377 → 266 |

  A shard's lease never moves, so it keeps the whole gain at 8 workers. HTTP's 40-byte requests gained nothing (10.0 against 10.4 µs per request, within the spread). At 1 worker the copies' user cycles go (−27% and −39% of them) and CPU per MB falls 6–7%, close to the 7% the copies cost. At 28 workers the kernel's share dominates and stolen tasks copy their leases once, so the gain shrinks to nothing at 512 × 200 KB.
- **In other languages:** C and Zig allow passing the caller's buffer with no check; the rule above is on you. Rust can do it soundly only with owned buffers moved into the op (tokio-uring's and monoio's `IoBuf`), not with `&mut [u8]`, since a dropped future ends the borrow while the kernel still writes. A provided-buffer ring (`IORING_REGISTER_PBUF_RING`) removes the receive copy differently: the kernel picks a driver-owned buffer and the driver lends it out.

### 10. fd bitmap and checked closes

- **What:** a bitmap marks every live driver's ring and eventfd. `push` refuses any op on the driver's own fds, a CLOSE on any live driver's fds, and so does `ratev_close` (a binding's every connection close). For no driver to open or close between that check and the close, a close first puts its fd number in a slot of its thread's, then looks whether an open or a close of a driver runs, and waits for it if so. Those hold `table_lock`, say that they run, then read the slots: an open takes no number that one names, a close waits for one that names its own fds (a mistake, refused at once). Closes never wait for each other, and nothing waits for one that lingers.
- **Protects against:** a CLOSE on a driver's eventfd, after which a socket reuses the number and `notify` writes 8 bytes into a stranger's connection (c2ba72e, 5216a84).
- **Cost:** a compare per push; per close two atomic writes to its thread's own cache line and a read of a shared one that only driver opens, driver closes and [uring] ops sent again write. Until 3.0 it was a process-wide mutex and a dup per close. Millions of `socket` and close pairs a second, a driver per thread, at 1 / 2 / 4 / 8 threads: [epoll] 0.61 / 0.88 / 0.79 / 0.61 before, 0.67 / 1.19 / 1.60 / 1.39 now, with a bare `close` 0.70 / 1.22 / 1.94 / 1.49. [uring]'s CLOSE is the same before and after. An open or a close of a driver reads as many slots as threads ever closed at once, 1,024 at most; more closing threads than that wait for each other.
- **Where:** `push` (the `driver_fd` and `any_driver_fd` checks), `closes.h`, `ratev_driver_open` and `ratev_driver_close`. [iocp] `ratev_close` holds the lock.
- **To reverse:** plain `close(fd)` and no fd checks in `push`. Must hold: no caller ever closes or operates on a driver's fd.
- **In other languages:** no language gives this. A C or Zig runtime that never exposes its own fds can drop it.

### 11. Integer driver handles

- **What:** a driver is a `generation << 32 | slot` handle; every call checks the slot, the generation and that the caller is the opening thread (`owned`).
- **Protects against:** use after close, made-up handles, and a second thread touching a ring's SQ, which is single-producer.
- **Cost:** est. <1% user: an atomic load and two compares on each push and take, and each wait and reap; the driver's own C is about 7% of ratio's user cycles in all.
- **Where:** `owned` in `common.c`.
- **To reverse:** pass `struct ratev_driver *`. Must hold: only the owning thread uses it, never after close.
- **In other languages:** Rust can make the driver `!Send` and borrow it, and the check vanishes. In C and Zig it is discipline.

### 12. Tagged users and reserved users

- **What:** ops with data reach the kernel with bit 31 set in `user_data`; `push` refuses `UINT64_MAX` (the notify read), tagged users, and data on user 0; `take` frees only after its own completion was reaped.
- **Protects against:** another op with the same user completing first, letting `take` free bytes the kernel still holds (the fuzzer found it, 1df7585); the notify read's completion being swallowed; an UNWATCHED op holding slot 0 and failing a live read (cc60141).
- **Cost:** est. ~0: a few compares per push and reap.
- **Where:** `TAGGED`, `NOTIFY_USER`, `check_user`, `ratev_driver_reap`, `ratev_driver_take`.
- **To reverse:** goes away with #3; until then, keep it.
- **In other languages:** none.

### 13. `notify` under the table lock

- **What:** `ratev_driver_notify` takes the global `table_lock` and checks the generation before it wakes the driver.
- **Protects against:** a notify racing a close and writing into a closed, then reused, fd.
- **Cost:** measured ~0 in ratio: a lock-free CAS version was within ±0.5% at every point (ratio's `bench/README.md`, "Driver per-op costs").
- **Where:** `ratev_driver_notify`.
- **To reverse:** wake the stored fd with no lock. Must hold: no notifier outlives its driver (close a driver only after every other thread has stopped notifying it).
- **In other languages:** none; not worth reversing.

### 16. Size caps and clamps

- **What:** `RATEV_MAX_DATA` (64 MB) per op; `take` copies at most the smaller length; a binding clamps every count the driver returns to its buffer (ratio's `sys::count`).
- **Protects against:** a truncated `sqe->len` (32 bits), a huge `malloc`, and an out-of-bounds slice from a bad count.
- **Cost:** est. ~0: compares. Larger transfers take several ops.
- **Where:** `ratev.h` (`RATEV_MAX_DATA`), `check_len`.
- **To reverse:** raise the cap up to `UINT32_MAX`; keep the clamps.
- **In other languages:** a slice-checked language does the clamp anyway.

### 19. Windows: the IOCP router under the table lock (reversed)

- **What:** every completion on Windows passes the router thread ([CONTRACT.md](CONTRACT.md), "IOCP"), which took the process-wide `table_lock` for each batch of up to 64 packets it dequeues from the shared port, to look up each op's driver and repost to its port. Every thread's open, close, notify, CLOSE and `ratev_close` contend for the same lock.
- **Protects against:** reposting to a driver's port that a close is freeing, freeing a record its driver still links, and missing a packet at close: `backend_close` runs under the lock, so it sees every packet already reposted to its port and every record on its pending stack, and the router sees the driver gone before it touches it.
- **Cost:** not measured: a lock and unlock per batch, on the single router thread that every driver's completions share, plus waits behind other holders.
- **Where:** `route` in `iocp.c`.
- **Reversed since driver 2.1:** the router takes no lock for a batch. `ports` holds atomic driver pointers, and an io's serial is checked against its driver's; the router makes a counter, `routing`, odd for each batch and even after it (seq_cst). Close stores NULL in its entry, reads `routing`, and if a batch is running waits for that one batch to end; a later batch loads NULL, or a newer driver whose serial isn't the io's, and frees the record. Then it drains its port and `pending` as before. The protocol is a table in `iocp.c` above `routing`, and GenMC checks a model of it ([DRIVER_PROOFS.md](DRIVER_PROOFS.md), `routing.c`). The router takes the lock only for a ROUTER_STOP, between batches, so close's wait, under the lock, can't wait on it. Not measured (Windows only): CI's timing at most; driver_test's `close_races_router` opens and closes drivers on 4 threads while their READABLEs complete.
- **In other languages:** the same with any shared-port design; per-driver ports avoid the router but break moving sockets between threads.

### 20. Datagram ops carry their peer in the driver's buffer

- **What:** SENDTO and RECVFROM hold a 256-byte head before their bytes (`struct head`, `common.h`): the peer as the OS's `sockaddr`, its length, the flags, and the backend's `msghdr` and `iovec`. Push converts SENDTO's `struct ratev_addr` into it; take_msg converts RECVFROM's sender back.
- **Protects against:** the kernel reading a `msghdr` or `sockaddr`, or writing the sender, into memory freed or moved after push returned: io_uring reads the `msghdr` when the op runs, and IOCP writes the sender at completion. The same rule as #3, for the address. Also keeps every OS's `sockaddr` layout out of the bindings.
- **Cost:** not measured: each datagram op's buffer is 256 bytes larger (a size class up for small ones), plus a `sockaddr` conversion at push or take, and a payload limit 256 bytes under `RATEV_MAX_DATA`.
- **Where:** `check_addr` and `fill` (push), `write_msg` (take_msg), `to_sockaddr`/`from_sockaddr` in `socket.c`.
- **To reverse:** point the `msghdr` at the caller's `sockaddr` and buffer, which then must stay put until the completion is reaped, as #3 describes. A connected socket's SEND and RECV need no address at all; since driver 2.1 `RATEV_RECV_DGRAM` receives one there with its truncation flag and no head (#21).
- **In other languages:** C and Zig pass a `msghdr` on the stack of a frame that outlives the op; Rust's io_uring runtimes own it in the op, as here.

### 29. Datagram metadata ops copy and carry a 512-byte head

- **What:** `RATEV_SENDMSG` and `RATEV_RECVMSG` (driver 2.3) copy their payload into and out of a driver buffer, as #3 does without lent buffers, behind a 512-byte head: the OS `sockaddr`, the `msghdr` and `iovec`, and 240 bytes of control messages (GSO segment, TOS, packet info). The caller passes and gets a portable `struct ratev_dgram`, which push and take translate.
- **Protects against:** the kernel reading a `msghdr`, address or control message from memory the caller freed or moved; and every binding building OS `cmsg`s by hand ([CONTRACT.md](CONTRACT.md) §8, "Datagram metadata").
- **Cost:** a copy per op, the head's 512 bytes moving a 1200-byte datagram up a size class, and a translation per op. Not measured apart: at 1200-byte datagrams the whole path costs 0.09 ms CPU per MB with GSO or GRO, 0.9 ms without (ratio's `bench/README.md`, "QUIC-sized datagrams"); the per-datagram UDP path dominates.
- **Where:** `common.c` `push`, `write_msg`; `socket.c` `to_control`, `from_control`.
- **To reverse:** let a lent buffer carry a head in front of its payload, so GSO bursts go out of and GRO buffers land in caller-visible memory with no copy. Must hold: the head stays driver-owned while the kernel holds the op.

## Correctness and liveness

### 9. ACCEPT never waits

- **What:** ACCEPT is sent with `IORING_ACCEPT_DONTWAIT`; on `-EAGAIN` the binding waits on READABLE (a non-exclusive `POLL_ADD`) and tries again.
- **Protects against:** a kernel bug where an accept being cancelled swallows the wakeup of the next one ([ISSUES.md](ISSUES.md), kernel 1; liburing#1704), leaving a connection in the backlog.
- **Cost:** not measured: three ops and three wakes per accept that finds no connection, instead of one, and every READABLE waiter wakes on a connection. Zero for the benchmarks, which accept once.
- **Where:** the ACCEPT row of `OPS` in `uring.c`; a binding's accept loop (ratio's `TcpListener::accept`).
- **To reverse:** a plain waiting ACCEPT. Must hold: never cancel an accept while another on the same socket is in flight, or a kernel with the fix.
- **Re-checked 2026-12-20:** liburing#1704 is still open with no reply, and the running kernel, 7.3.9, is the one it was found on; multishot ACCEPT arms the same exclusive wait. Stays.
- **In other languages:** language-independent.

### 21. Connected datagram receives report truncation

- **What:** a receive on a connected datagram socket that reports truncation. Before driver 2.1 a binding (ratio's `ConnectedDatagram::recv`) used a RECVFROM and dropped the sender, so that a datagram longer than the buffer gave an error instead of a short count that looks whole.
- **Protects against:** silently cut datagrams: a RECV truncates with no sign on every OS (Linux only reports it with `MSG_TRUNC` asked for, which macOS lacks).
- **Cost:** the head (#20), a 128-byte `ratev_msg`, and a sender written and decoded per datagram.
- **Reversed since driver 2.1**, truncation still reported: `RATEV_RECV_DGRAM` ([CONTRACT.md](CONTRACT.md) §8) asks the OS for one datagram and its truncation and for no sender: io_uring's RECV with `MSG_TRUNC`, whose result, the datagram's whole length, reap cuts and flags; `recvmsg` with no name on kqueue; `WSARecv` on IOCP. `take_msg` still gives the flag in a `ratev_msg`. Measured with `bench/driver_udp.c`: one driver thread with 64 receives in flight on a connected UDP socket, taking each with `take_msg`, against two sender threads; 5 interleaved rounds, medians [min–max]:

  | | MB/s | CPU ms per MB | user Mcycles per MB |
  |---|---|---|---|
  | RECVFROM, 1400 B | 371 [317–442] | 2.66 [2.24–3.10] | 0.312 [0.306–0.358] |
  | RECV_DGRAM, 1400 B | 322 [301–371] | 3.05 [2.63–3.25] | 0.281 [0.266–0.285] |
  | RECVFROM, 64 B | 17.3 [16.0–19.8] | 56.9 [49.6–61.8] | 5.65 [5.41–5.73] |
  | RECV_DGRAM, 64 B | 14.8 [11.7–18.8] | 66.4 [52.3–84.1] | 4.58 [4.53–5.05] |

  The user cycles fall as expected (−10%, −19%: no `from_sockaddr`, no head). They are 2–8% of the receiver's time, which is the kernel's per datagram, and the receiver ran saturated, so CPU per MB is 1000 / MB/s: the totals overlap and their medians lean the other way, which this noisy machine can't settle. Read it as: the user-side cost is gone; the kernel cost of a datagram is unchanged.
- **Where:** the RECV_DGRAM row of each backend.
- **To reverse further:** a plain RECV, which drops the `ratev_msg` too. Must hold: the caller's buffer fits every datagram, or it accepts losing tails unseen.
- **In other languages:** Rust's `UdpSocket::recv` truncates silently; Go's `ReadMsgUDP` reports `MSG_TRUNC` in its flags.

### 28. epoll backend: completions emulated on readiness

- **What:** where io_uring is refused, or with `RATEV_BACKEND=epoll`, the driver runs on `epoll.c`: each op is tried at once; one that would block (`EAGAIN`) joins its fd's list, and is tried again when the fd fires. Since 2026-12-22 the fd stays registered, edge-triggered ([CONTRACT.md](CONTRACT.md) §14); before, each op that would block armed it anew, one-shot. So a receive that would block costs one failed syscall beyond the one that succeeds, a send that would block an `epoll_ctl` too, and the driver keeps its own lists and completion queue.
- **Protects against:** a reused fd number: a registration is trusted only until the library closes the number, and what waits then registers again. And an fd that fires for nobody: made quiet after 8 times.
- **Cost:** measured (ratio's `bench/README.md`, "The driver's epoll backend against io_uring"), 1 worker: the driver echo's user cycles per MB 22 → 46k (64 × 16 KB) and 28 → 56k (512 × 200 KB), its CPU per MB +1%; ratio's CPU per MB +1% and −1%, within noise. io_uring's kernel path costs as much as the emulation's extra syscalls. A fair plain epoll loop (`epoll-r4`) is 20–30% cheaper than either backend.
- **Where:** `epoll.c` `watch`, `arm`, `ready`.
- **Reversed in part (2026-12-22):** the `epoll_ctl` per receive is gone. Requests a second of one server thread, one-shot → registered: 180.9k → 184.1k with 1 connection, 584.5k → 609.9k with 64, 475.9k → 505.4k with 512, 7,171k → 7,234k with 64 pipelining 16, and 162.7k → 163.9k connections a second (medians of 3 interleaved rounds of 1.2 s, loopback, one P core, a reply with a 13-byte body, lent buffers; io_uring 185.5k, 653.3k, 529.3k, 7,588k, 173.4k). Tried and left out: not polling when what was asked for is already there (no gain past the noise); taking a short read for an empty socket, which would save the failed syscall too, but hangs where a read is cut short for another reason.
- **In other languages:** mio and tokio register once, edge-triggered, and own every close of a registered fd through their types.

### 31. epoll and kqueue file ops block the owner thread

- **What:** readiness APIs have no file operations and call a regular file always ready, so on epoll and kqueue the driver's `wait` makes OPENAT's `open`, FSYNC's `fsync`/`fdatasync`, STATX's `fstat` and FTRUNCATE's `ftruncate` itself as it starts each op (driver 2.5), as READ and WRITE on a file already did. io_uring runs all of them in its kernel workers.
- **Protects against:** nothing unsafe; it buys simplicity. One contract for files on every backend, with no thread pool in the driver for the tests, the fuzzer and a later Frama-C proof to cover.
- **Cost:** with the file in the page cache, none: 1 GiB written and read in 1 MiB blocks ran within 2% of io_uring, epoll ahead (ratio's `bench/README.md`, "Files"). Where a call blocks, the owner thread stops for its whole latency and its other work waits (a work-stealing runtime's other threads can take it): a cold read, a disk-bound write, an `fsync`, an NFS server. Not measured: tmpfs has no cold case, and dropping the cache needs root.
- **Where:** `epoll.c` and `kqueue.c` `attempt` (the file arms), `posix.c` `plain_op`.
- **To reverse:** a pool of blocking threads in `epoll.c` and `kqueue.c` that runs the call and posts the completion with a notify. Must hold: the op's held buffer stays the driver's until the pool's call returns, and CLOSE and cancel wait for it.
- **In other languages:** tokio runs every file op on its blocking pool on every backend; Go parks the goroutine and blocks an OS thread.

### 32. A CONNECT to a Unix address runs in a kernel worker

- **What:** on io_uring, a CONNECT to a Unix address is submitted with `IOSQE_ASYNC`, so a kernel worker runs it, even when it could end at once. (SENDTO and SENDMSG were too, until #33.)
- **Protects against:** a CONNECT that no cancel, CLOSE or drain can cut off while the listener's backlog is full ([ISSUES.md](ISSUES.md), kernel 2).
- **Cost:** a CONNECT with its socket, accept and closes 3.1 → 6.5 µs (3 interleaved rounds, medians). IP addresses are untouched.
- **Where:** `prepare` in `uring.c`.
- **To reverse:** once the kernel's cancel finds a request between two tries.
- **In other languages:** none does it; a runtime that cancels such an op on io_uring has the hang.

### 33. An op whose fd can't tell when it may go on tries again after a pause

- **What:** a Unix datagram to an address whose queue is full, a Unix CONNECT to a full backlog (epoll), a write to an fd that says it is writable and refuses (an eventfd near its top, netlink), and on epoll and kqueue an interrupted op: no fd tells when to try again, so the op does after a pause (`pause_until` in `posix.c`): 1/16 ms, then twice the last one, up to 1 ms, on a grid all the driver's pauses share, plus 1/32 ms for every other op pausing.
- **Protects against:** a busy loop (epoll: such an fd fires at once, each time it is armed), and on io_uring a lost datagram ([ISSUES.md](ISSUES.md), kernel 3).
- **Cost, bounded:** *latency*: the op goes at most one pause after it could: no longer than it had waited already, and at most 1 ms with one op pausing, 1 ms + 1/32 ms per other op with more (measured: 1000 ops all sent 31 ms after there was room). *CPU*: at most 32 tries a millisecond per driver. Measured over 1 s of a peer that never reads: one op 1.3–2.4% of a core (the thread's wake, once a millisecond), 64 ops 5–14%, 1000 ops 8–16%; before, on epoll, 100%. *Memory*: 24 bytes per held slot, and on io_uring 8 per fd number that SEND met. A datagram that finds room pays nothing for this, and a SENDTO to a Unix address no longer goes through a worker (#32). On io_uring a SEND's first use of an fd costs one `getsockopt`.
- **Where:** `settle` and `ready` in `epoll.c`, `settle` and `dispatch` in `kqueue.c`, `resend` and `enum how` in `uring.c`.
- **To reverse:** for a Unix datagram, a socket of the driver's own connected to the same peer polls writable exactly when the peer has room (`unix_dgram_poll`): no pause, for an fd per op or peer that waits, its place in the driver's fd bitmap, and still the pause for when there is no fd left. A connected socket does that by itself already, on both backends: connect the socket if the latency matters.
- **In other languages:** mio, tokio and Go wait for the sender's own readiness, which is always there: a full Unix datagram peer gives them a busy loop or `EAGAIN` to the caller.

### 34. A CLOSE cancels its fd's ops one by one, from a list

- **What:** on io_uring, the driver keeps a list, per fd number, of the ops with data and the polls in flight, and a CLOSE cancels each by its user. A READABLE or a POLL has a record of its own for that, found by a hash of its user for a CANCEL.
- **Protects against:** a CLOSE whose cost grows with every op the ring has pending: the kernel's cancel by fd goes through all of them. One ring, one RECV per fd, µs a CLOSE at 16,384 / 65,536 / 262,144 / 524,288 / 1,000,000 pending: 506 / 3,217 / 49,346 / 102,208 / 190,694 with the cancel by fd, 5.9 / 25 / 107 / 207 / 375 with the list; POLLs much the same.
- **Cost:** user cycles per op, push to take, 32 a batch: recv 153 → 161, send 167 → 175, a POLL 73 → 97. The path around it was then made leaner ([IO_URING.md](IO_URING.md), "Won back"): a recv costs 146 now, a send 154, a POLL 92. *Memory:* 12 bytes per fd number up to the highest used, 16 more per held slot, 36 to 72 per poll in flight.
- **Still not constant:** the kernel looks a cancel up in a hash of at most 256 buckets, so past some 10,000 pending ops on one ring a CLOSE grows with them, some 500 times slower than before. More rings divide it.
- **Where:** `list`, `unlist`, `cut_off` in `uring.c`.
- **To reverse:** a kernel whose cancel by fd is a lookup.
- **In other languages:** a runtime that closes with no op in flight on the fd needs no cancel at all.

## Not used

### 26. No zero-copy send

- **What:** every SEND copies the caller's bytes into a kernel socket buffer (and, before that, into the driver's buffer, #3). `IORING_OP_SEND_ZC` would let the kernel send from the buffer itself.
- **Protects against:** a buffer reused while the kernel still holds it. A zero-copy send gives two completions: its result, and later a notification once the kernel is done with the pages, which over TCP means once the peer has ACKed them. The buffer must outlive both.
- **Cost:** on a bare ring (ratio's `bench/uring_proto.c`, flag `z`, two buffers per connection so a read never waits for a notification it needn't), 1 worker, interleaved, 5 rounds: with 64 KB reads, server CPU per MB 0.182 → 0.119 ms (−35%) at 64 × 16 KB and 0.310 → 0.146 (−53%) at 512 × 200 KB, but MB/s 3640 → 3160 (−13%) and 2310 → 2790 (+21%). With 16 KB reads it is unusable: 155 MB/s, because a send under one loopback MSS (64 KB) is ACKed late (delayed ACK), and its notification with it; with `TCP_QUICKACK` at the client the same run gives 2400 MB/s. On loopback the copy it saves is the server's; the client still copies out. Registered buffers on top changed nothing measurable.
- **Where:** the SEND and SEND_ZC rows of `OPS` in `uring.c`.
- **To reverse:** in the driver, send from the pooled buffer with SEND_ZC and free that buffer only on the notification, so the contract doesn't change. Must hold: the buffer outlives the notification, and a completion with `IORING_CQE_F_MORE` isn't the end of the op. Worth it only for large sends (64 KB and up) to a peer that ACKs promptly; kqueue and IOCP have no equivalent, so it would be io_uring only.
- **Reversible since driver 2.1:** `RATEV_SEND_ZC`, an opt-in opcode ([CONTRACT.md](CONTRACT.md) §8). io_uring's first CQE completes the op; take, and a lent buffer's free or reuse, give -EBUSY until the notification CQE, so the buffer outlives the kernel's use as above. kqueue and IOCP send it as SEND. It combines with lent buffers (#3), which removes the driver's copy too. Measured on `bench/driver_echo.c` with 64 KB reads (`-DSZ=65536`), 32 connections, same method as #3 (5 interleaved rounds, medians [min–max]):

  | | MB/s | server CPU ms per MB |
  |---|---|---|
  | lent, 32 × 200 KB | 3059 [2800–3380] | 0.327 [0.296–0.357] |
  | lent + SEND_ZC, 32 × 200 KB | 2757 [2498–2867] | 0.363 [0.349–0.400] |
  | copy, 32 × 200 KB | 2449 [2097–2815] | 0.408 [0.355–0.476] |
  | copy + SEND_ZC, 32 × 200 KB | 2405 [1896–2636] | 0.416 [0.380–0.528] |
  | lent, 32 × 16 KB | 3950 [3115–4208] | 0.253 [0.238–0.321] |
  | lent + SEND_ZC, 32 × 16 KB | 3515 [1149–3925] | 0.285 [0.255–0.870] |

  So on loopback it did not pay through the driver: +11% CPU per MB with lent buffers, +2% with copies, and fewer MB/s. With 16 KB reads it stalls as on the bare ring (69–504 MB/s against 4000–4500, three runs each). Two things differ from the bare-ring rows above: 32 connections, not 64 or 512, since io_uring charges the pages a zero-copy send pins to `RLIMIT_MEMLOCK` (8 MB here, hard), and past it SEND_ZC failed with -ENOMEM (512 connections did, and the echo reset them; since then the driver sends such a SEND_ZC again as a plain SEND from the same buffer, flagged `RATEV_MSG_COPIED`, so it costs a copy, not the connection); and the bare ring was measured in a quieter block. The kernel's 6.10 notes put the win above about 3 KB on real NICs, where the receiver isn't this machine copying the pages out again: measure there before turning it on.
- **In other languages:** the same in every language; tokio-uring and monoio expose it as a separate call.
