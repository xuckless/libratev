# The libratev contract

This is what every backend of `ratev.h` must do and what every binding may rely on, in any language. It is derived from `ratev.h`, `uring.c` (the io_uring backend, the first), `driver_test.c`, `driver_fuzz.c` and the history of those files. Where `uring.c` was the only definition, this file says what it does, and every other backend does the same. `common.c` holds what every backend shares (handles, held data, buffers, push's checks, take) and `posix.c` what the POSIX backends share (errors, `ratev_close`, the socket helpers); `kqueue.c` is the macOS and FreeBSD backend, `iocp.c` the Windows one.

Marks used below:

- **[uring]** how the io_uring backend meets a rule, or a detail only it has. A binding must not rely on it.
- **[kqueue]**, **[epoll]**, **[iocp]** how the readiness backends (`kqueue.c`, and `epoll.c` on Linux where io_uring is refused) or the IOCP backend (`iocp.c`) meet the rule.

`driver_test.c` checks this contract and `driver_fuzz.c` checks it at random; both must pass unchanged on every backend (the io_uring and IOCP sections of `driver_test.c` excepted). See [Conformance](#13-conformance).

Contents:

1. [Model](#1-model)
2. [Version](#2-version)
3. [Types](#3-types)
4. [Handles and generations](#4-handles-and-generations)
5. [Threads](#5-threads)
6. [Memory and buffers](#6-memory-and-buffers)
7. [Users](#7-users)
8. [Opcodes and their data](#8-opcodes-and-their-data)
9. [Functions](#9-functions): open, close, push, wait, wait_min, reap, poll, take, notify, info, the clock, the socket helpers
10. [Completion and cancel](#10-completion-and-cancel)
11. [Close](#11-close)
12. [The driver's fds](#12-the-drivers-fds)
13. [Conformance](#13-conformance)
14. [Writing a backend](#14-writing-a-backend)

## 1. Model

Completion-based I/O, one driver per thread. The owner thread `push`es ops (each with its input bytes, copied in), `wait`s, `reap`s completions, and `take`s each op's output bytes (copied out) once its completion was reaped. Any thread may `notify` a driver to end its owner's `wait`. Nothing reaches the OS until a `wait`: `push` only queues.

Every function is safe at any integer arguments, on any thread, at any time, and touches only the memory its pointer arguments name, and only during the call. The driver never keeps a caller pointer, and never writes into caller memory after a call returns. A binding may take these as axioms (a runtime such as [ratio](https://github.com/xuckless/ratio) does, in its Rattle proofs), so they are a contract, not a guideline.

Errors are negative `RATEV_E*` values from `ratev.h`, the same numbers on every OS, so a binding needs no per-OS table. Every backend translates its native errors, op results included. -EBADF in this file means -`RATEV_EBADF`, and so on. See [Errors](#errors).

## 2. Version

`ratev.h` defines `RATEV_DRIVER_VERSION_MAJOR` and `RATEV_DRIVER_VERSION_MINOR`, and `ratev_driver_version()` returns the library's `major << 16 | minor`. A binding compares the library's major with the header's it was built against and refuses a mismatch. The major changes when a call, a struct layout, a reserved value or a stated behaviour changes incompatibly; the minor when something is added (an opcode, a function), so a newer minor runs older bindings. `RATEV_OPCODES` grows with the minor: a binding built against an older header just doesn't use the newer opcodes.

| Version | Change |
|---|---|
| 1.0 | First version. |
| 2.0 | CONNECT's data is a `struct ratev_addr`, not a `sockaddr` ([§3](#3-types)): no OS address layout reaches a binding. New: SENDTO and RECVFROM ([§8](#8-opcodes-and-their-data)), `take_msg`, the socket helpers for every family (IPv4, IPv6, Unix; stream and datagram), `RATEV_MAX_DATAGRAM`. A 1.x binding that never pushes CONNECT runs unchanged. |
| 2.1 | Lent buffers ([§6](#lent-buffers)): `ratev_buf_alloc`, `ratev_buf_free`, `ratev_driver_push_buf`, `ratev_driver_take_buf`, zero copy without giving up the driver's ownership. `RATEV_SEND_ZC` ([§8](#8-opcodes-and-their-data)): a send the OS makes from the driver's buffer, whose data take frees only after the OS's notification. `ratev_driver_drain` ([§11](#11-close)): close without a leak. `RATEV_RECV_DGRAM` ([§8](#8-opcodes-and-their-data)): one datagram with its truncation flag and no sender, for a connected socket. `ratev_driver_take_buf_msg`: take_buf with take_msg's flags. `ratev_buf_bytes`: a binding's record of a lent buffer as a slice. A SEND_ZC the OS can't pin goes as a copy, flagged `RATEV_MSG_COPIED`. Close frees reaped data it held and leaves LENT buffers allocated. Nothing a 2.0 binding calls changes. |
| 2.2 | `ratev_driver_wait_min`: a wait that gathers completions, for up to `min_usec` past the start once one is ready, bounded by `max_ns` ([§9](#9-functions)). `ratev_driver_wait` is `wait_min` with no times. `ratev_clock_ns`: the monotonic clock, for a runtime's own timers. Nothing a 2.1 binding calls changes. |
| 2.3 | Datagrams for QUIC-grade work ([§8](#datagram-metadata)): `RATEV_SENDMSG` and `RATEV_RECVMSG` with a `struct ratev_dgram` of metadata: GSO (one send, many datagrams), GRO (one receive, many coalesced), the TOS and its ECN bits both ways, the local address and interface of each datagram both ways, for multi-homed servers. `ratev_set_option` ([§9](#socket-helpers)) and `enum ratev_option`: GRO, receiving the TOS and the packet info, the TOS sent, the buffer sizes. `RATEV_MAX_DATAGRAM_MSG`. The errors `RATEV_EDESTADDRREQ` and `RATEV_ENOPROTOOPT`. [epoll] neighbouring datagram ops go to the kernel in one `sendmmsg` or `recvmmsg`. Linux falls back to epoll at open when the kernel lacks an opcode the driver needs ([§9](#int64_t-ratev_driver_openuint32_t-entries)), rather than failing ACCEPT later. Nothing a 2.2 binding calls changes. |
| 2.4 | `ratev_buf_return(id)` ([§6](#giving-back-from-any-thread)): `ratev_buf_free` from any thread, even racing close. The owner frees the buffer at its next call into the driver, so the lent table stays one thread's. A binding no longer has to send a buffer home to its owner's thread to free it. Nothing a 2.3 binding calls changes. |
| 2.5 | Files ([§8](#files)): `RATEV_OPENAT` (a NUL-terminated path in the op's data, checked at push, and portable `RATEV_O_*` flags), `RATEV_FSYNC` (with `RATEV_FSYNC_DATA`), `RATEV_STATX` (a portable `struct ratev_stat`) and `RATEV_FTRUNCATE`; `RATEV_FILE_PATH_MAX`. [uring] native ops, all in the opcode probe at open; [epoll], [kqueue] the blocking call inline; [iocp] -EOPNOTSUPP. The errors `RATEV_ENOTDIR`, `RATEV_ENAMETOOLONG` and `RATEV_ELOOP`. Nothing a 2.4 binding calls changes. |
| 2.6 | Thread per core ([§9](#socket-helpers)): `ratev_listen_shared`, a listener others share by `SO_REUSEPORT` so the kernel spreads connections over them (Linux; FreeBSD `SO_REUSEPORT_LB`; -EOPNOTSUPP elsewhere); `RATEV_OPT_INCOMING_CPU` (`SO_INCOMING_CPU`, Linux); `ratev_pin_thread`, which pins the calling thread to CPUs of its affinity mask (Linux). Nothing a 2.5 binding calls changes. |
| 2.7 | `ratev_driver_push_buf_at` ([§6](#lent-buffers)): push_buf from a byte offset of the lent buffer, so a partial SEND goes on where it stopped and a RECV appends to bytes not parsed yet, with no memmove; push_buf is the case at 0. `RATEV_SHUTDOWN` ([§8](#8-opcodes-and-their-data)): half-close, with `RATEV_SHUT_READ` and `RATEV_SHUT_WRITE`. Nothing a 2.6 binding calls changes. |
| 2.8 | `RATEV_POLL` ([§8](#poll)): completes once an fd is readable, writable or hung up by its peer, for code that makes its own calls (OpenSSL, libpq, libcurl). `ratev_driver_poll` ([§9](#9-functions)): wait_min and reap in one call. `ratev_driver_info`: the backend, why Linux fell back to epoll, and the time blocked in waits. No signature changes, and no result this file promised: [iocp] READABLE's mask, never to be relied on, is now `RATEV_POLL_*` bits and not AFD's; [kqueue] READABLE on a regular file completes at once, as on Linux, where at end of file it never did. |
| 3.0 | **Behaviour change:** a CLOSE cuts off the ops of its fd *number*, on every backend ([§10](#10-completion-and-cancel)). Up to 2.8, [uring] cut off every op on the *file*, so also those pushed on a dup of the fd: they now go on until they complete or are cancelled, as they always did on the other backends (but for [iocp], where Windows' `closesocket` itself ends all but the polls). A binding that counted on it cancels them itself. In return a CLOSE with very many ops pending on the ring takes far less time: 0.38 ms where it took 191 with 1,000,000 ([NERFS.md](NERFS.md) #34). push refuses one more kind of user, low 32 bits 2^31 + `RATEV_MAX_HELD` ([§7](#7-users)): no slab key of the form given there is one. No call and no layout changes. |
| 3.1 | `RATEV_SENDV` ([§6](#sent-together)): one send of bytes that lie in up to 16 lent buffers, such as a head and its body; a buffer may be in any number of them at once. |
| 3.2 | `RATEV_SENDMSG_ZC` ([§8](#datagram-metadata)): a datagram, or a GSO batch of them, from lent buffers and without the OS's copy where it can. |
| 1.1 | `take` copies only the bytes that arrived ([§6](#6-memory-and-buffers)), so its count is now at most the op's result. A 1.0 binding that used only the first `result` bytes runs unchanged. A driver's owner is a unique thread id, not an address that a later thread may reuse ([§5](#5-threads)). Errors are the `RATEV_E*` constants, Linux's numbers on every OS ([Errors](#errors)); on Linux nothing changes. |

## 3. Types

All integers are fixed-width, in the host's byte order. Layouts are C's, and bindings declare them field for field (`#[repr(C)]` in Rust, say).

| Type | Field | Size | Meaning |
|---|---|---|---|
| `struct ratev_op` (40 bytes) | `user` | u64 | Comes back unchanged in the op's completion ([Users](#7-users)). |
| | `addr` | u64 | Read only by CANCEL: the target's user. Ignored by every other opcode; never an address. |
| | `len` | u64 | Bytes to read, for output ops; OPENAT's `RATEV_O_*` flags; FSYNC's `RATEV_FSYNC_DATA`; SHUTDOWN's `RATEV_SHUT_*`; POLL's `RATEV_POLL_*`. Ignored by others. |
| | `offset` | u64 | File position for READ and WRITE; `UINT64_MAX` (-1) is the file's current position. FTRUNCATE's new length; OPENAT's mode. Ignored by others. |
| | `fd` | i32 | The fd the op acts on, where the opcode has one. |
| | `opcode` | u32 | An `enum ratev_opcode`. |
| `struct ratev_done` (16 bytes) | `user` | u64 | The op's `user`, as pushed. |
| | `result` | i32 | The op's result: a count, an fd, a mask or 0, or -`RATEV_E*` ([Opcodes](#8-opcodes-and-their-data)). |
| | `flags` | u32 | Backend-specific. [uring]: the CQE's flags. Bindings ignore it; other backends give 0. |

| `struct ratev_addr` (120 bytes) | `family` | u16 | `RATEV_AF_INET` (1), `RATEV_AF_INET6` (2), `RATEV_AF_UNIX` (3), or `RATEV_AF_NONE` (0): no address, as a sender that never bound has. |
| | `port` | u16 | INET, INET6: the port, host byte order. |
| | `scope` | u32 | INET6: the scope id (an interface index). |
| | `len` | u32 | UNIX: the path's length, no NUL; 0 is unnamed. At most 108 (Linux, Windows) or 104 (the BSDs); a longer one gives -EINVAL. Linux's abstract names begin with a 0 byte. |
| | `bytes` | u8[108] | INET: the address in its first 4 bytes, network order as written; INET6: its first 16; UNIX: the path. |
| `struct ratev_msg` (128 bytes) | `from` | `ratev_addr` | A RECVFROM's sender, from `take_msg`; family NONE if unnamed, the op failed, or another op. |
| | `flags` | u32 | `RATEV_MSG_TRUNC` (1): the datagram was longer than the op's `len`; the rest is lost. `RATEV_MSG_COPIED` (2): a SEND_ZC sent from a copy ([§8](#8-opcodes-and-their-data)). |
| | `reserved` | u32 | 0. |
| `struct ratev_dgram` (256 bytes, 2.3) | `peer` | `ratev_addr` | SENDMSG: the destination; family NONE sends to a connected socket's peer. RECVMSG: the sender. |
| | `flags` | u32 | RECVMSG: `RATEV_MSG_TRUNC`. SENDMSG: ignored. The first 128 bytes are laid out as a `ratev_msg`. |
| | `segment` | u32 | SENDMSG: the GSO segment size, the payload being datagrams of `segment` bytes, the last maybe shorter; 0, or at least the payload, is one datagram. RECVMSG: the GRO segment size of a coalesced buffer; 0 is one datagram. |
| | `local` | `ratev_addr` | SENDMSG: the source address (INET or INET6, port ignored); family NONE lets the OS pick. RECVMSG: the address the datagram was sent to, port 0, with `RATEV_OPT_PKTINFO`; else family NONE. |
| | `tos` | u32 | The IPv4 TOS or IPv6 traffic class byte; ECN is its low 2 bits. SENDMSG: 0 sends the socket's own (`RATEV_OPT_TOS`, else 0). RECVMSG: with `RATEV_OPT_RECV_TOS`; else 0. |
| | `ifindex` | u32 | SENDMSG: the interface to send from, 0 any. RECVMSG: the interface it came in on, with `RATEV_OPT_PKTINFO` ([kqueue] FreeBSD IPv4: 0). |
| `struct ratev_stat` (8 bytes, 2.5) | `size` | u64 | STATX: the file's length in bytes. A later minor adds fields after it; `take` copies at most `out_len` bytes, so an older binding's shorter struct still fits. |
| `struct ratev_info` (16 bytes, 2.8) | `backend` | u32 | `RATEV_BACKEND_URING` (1), `EPOLL` (2), `KQUEUE` (3), `IOCP` (4). |
| | `fallback` | i32 | Linux: the error io_uring refused with, for which the driver runs on epoll (-EPERM, -ENOSYS); 0 if it didn't fall back, a forced `RATEV_BACKEND` included. 0 elsewhere. |
| | `idle_ns` | u64 | Nanoseconds the driver's waits have blocked since its first `ratev_driver_info`. A later minor adds fields after it. |

A driver handle is an `int64_t`. An address crosses the ABI as bytes with their length (push's `data`, the helpers' `addr, addr_len`), and is read only if that length is exactly 120 (CONNECT and the helpers) or at least 120 (SENDTO), so a binding can't hand a short one. The driver converts it to and from the OS's `sockaddr` (`socket.c`, every backend's), so a binding never builds one.

## 4. Handles and generations

- A handle is `generation << 32 | slot`, with `slot` below 1024 (`DRIVERS` in `common.c`) and `generation` in 1 ..= 2^31 - 1, so a live handle is at least 2^32 and never negative. A binding may use any negative value, or 0, as "no driver".
- Each open of a slot moves its generation on by one (wrapping from 2^31 - 1 to 1). A handle whose slot was closed, or closed and reopened, is stale: every call on it gives -EBADF, `notify` included. A made-up handle gives -EBADF too. A stale handle becomes valid again only after its slot is reopened 2^31 - 1 more times.
- At most 1024 drivers are open at once, process-wide; open gives -EMFILE past that.
- The handle table, its lock and the fd bitmap ([§12](#12-the-drivers-fds)) are process-wide, shared by all drivers of the library in the process. Two copies of the library in one process (say, a static and a shared one) don't see each other's drivers.

## 5. Threads

| Call | Who may call it | From another thread |
|---|---|---|
| `ratev_driver_open` | any thread; that thread becomes the driver's owner | - |
| `push`, `wait`, `reap`, `ratev_driver_poll`, `take`, `ratev_driver_info`, `close` | the owner only | -EBADF, and nothing changes |
| `notify` | any thread, even racing `close` | 0 on a live handle; -EBADF once closed |
| `ratev_buf_return` (2.4) | any thread, even racing `close` | 0: queued for the owner, who frees it at its next call; -EBADF once closed ([§6](#giving-back-from-any-thread)) |
| `ratev_close` and the socket helpers | any thread | - |

- **Fork.** A forked child has none of its parent's drivers: it would share their rings with the parent, and corrupt them. Every call on an inherited handle gives -EBADF there, `notify` included; the child's copies of the drivers' fds are closed at the fork, and their memory stays allocated. The child opens drivers of its own, and the parent's go on (driver_test's `forks`). `vfork`, `posix_spawn` and a bare `clone` run no fork handlers: call nothing of the driver before their `exec`.
- A driver has one owner for its life. There is no hand-off: to move work between threads, open a driver on each.
- Ownership is a thread id unique for the life of the process, never an address or an OS thread id that may be reused: a thread that starts after the owner exits never passes the owner check (driver_test: "open on a thread that exits"). [uring]: a 64-bit id from a process-wide counter, given to each thread at its first call.
- The owner must close its driver before the thread exits. A driver whose owner exited is never closed: it holds its slot, its fds and its held data until the process exits, and every owner-only call on it gives -EBADF. `notify` on it still gives 0. The driver does not close it at thread exit: a thread-exit hook would run inside a library that may be unloaded, and the binding knows its threads' lifetimes better.
- `notify` racing `close` is safe: both take the process-wide table lock, and `notify` checks the generation under it, so it never writes to a closed or reused fd.

## 6. Memory and buffers

The driver owns all memory the OS reads or writes for an op ("held data"). The caller's buffers are touched only during `push` (input copied in) and `take` (output copied out).

- An op "with data" is an input op (WRITE, CONNECT, SEND, SENDV, SENDTO, SENDMSG, SENDMSG_ZC, TIMEOUT) or an output op (READ, RECV, RECVFROM, RECV_DGRAM, RECVMSG). Its held data is kept by the low 32 bits of its user ([§7](#7-users)) from push until `take`, which may free it only after the op's own completion was reaped. Until then `take` gives -EBUSY.
- Input: `push` copies `data_len` bytes from `data`. The caller may reuse its buffer as soon as push returns; changes after push never reach the OS (driver_test: "bytes as pushed").
- Output: `push` allocates `op->len` bytes. `take` copies only the bytes that arrived, `min(out_len, arrived)`, and never a byte the op's own OS call didn't write. Held buffers are reused (below) and may hold an earlier op's bytes, possibly another connection's, so a backend must never copy past `arrived`. Per opcode:

| Opcode | Arrived bytes |
|---|---|
| `READ`, `RECV`, `RECVFROM`, `RECV_DGRAM`, `RECVMSG` | `min(op->len, max(result, 0))`: the count read; none on an error or a cancel. A RECVFROM's sender is not counted: `take_msg` gives it apart, and only for an op that succeeded |
| every other | none: input ops' data is never copied back, and no other op has output (ACCEPT asks for no peer address, so it writes none) |

  A new output opcode adds its row here; one whose OS call writes a length separately from its result (an ACCEPT that returns the peer's sockaddr, say) counts that length, not the result.
- `RATEV_MAX_DATA` (64 MiB) is the most bytes one op carries in or out; more gives -EINVAL. Zero is allowed. SENDTO and RECVFROM carry at most `RATEV_MAX_DATAGRAM`, 256 bytes fewer: their held data begins with a 256-byte head, the peer as the OS's `sockaddr` and the backend's records of the call (`struct head` in `common.h`), which the OS reads or writes while it has the op. SENDMSG and RECVMSG carry at most `RATEV_MAX_DATAGRAM_MSG`, 512 bytes fewer: their head (`struct mhead`) adds 240 bytes of the OS's control messages.
- Held data of ops still in flight at `close` is leaked, never freed under the OS ([§11](#11-close)).
- Every backend (`common.c`): buffers come in power-of-two size classes from 64 bytes to 64 MiB; `take` keeps up to 4 MiB of freed ones per driver for `push` to reuse, without zeroing them: `take`'s bound on arrived bytes is what keeps their old bytes in. reap records each op's result for `take`.


### Lent buffers

Since 2.1 a caller may skip the copies: the driver lends it one of its own pooled buffers, the caller fills or reads it in place, and the driver takes it back for each op. The driver still owns every byte the OS can touch and frees none the OS may still use; what the caller gains is the two `memcpy`s of push and take ([NERFS.md](NERFS.md) #3). What it takes on is one rule: touch a buffer only while it is LENT. Breaking it is a data race with the OS on memory that stays allocated, never a use-after-free by the OS. A binding may use them for some ops and push and take for the rest ([Leases](#leases)).

A buffer's id is `serial << 30 | slot << 20 | entry`: `slot` is the driver's handle slot, so no other live driver's id matches, and serials run on across a slot's opens, so a closed driver's ids don't match its successor's buffers until 2^34 - 1 more were lent on that slot. Id 0 is never one. At most 2^20 buffers are lent per driver at once (-ENOMEM past that).

Each buffer is in one state ([uring], [kqueue], [iocp] alike: `common.c`, `struct lent`). "Its op" is the op the buffer was pushed with; the op's own state is its held slot's.

| State | The caller's pointer | Who may touch the bytes |
|---|---|---|
| Free | invalid: the bytes are the pool's, or freed | nobody but the driver |
| Lent | valid for `size` bytes, read and write | the caller |
| InFlight (held, its op not yet reaped; a SEND_ZC's until the OS's notification, after its completion) | still points at the bytes, but must not be used | the OS |
| Reaped (held, its op reaped) | must not be used until take or take_buf | nobody: the OS is done |

Every transition, refused ones included (driver_test's `lent_buffers` walks them in order; `driver_fuzz` at random):

| From | Call | To | Result |
|---|---|---|---|
| Free | `ratev_buf_alloc(d, len, &id, &ptr)` | Lent | 0; `ptr` valid for `len` bytes, not zeroed |
| Lent | `ratev_driver_push_buf(d, op, id, n)`, `n` ≤ size, a READ, WRITE, RECV or SEND | InFlight | 0, as push |
| Lent | `ratev_driver_push_buf_at(d, op, id, at, n)` (2.7), `at + n` ≤ size | InFlight | 0, as push; the op's bytes are `at .. at + n`, and no other is read or written |
| Lent | `push_buf` with `n` above the size, `push_buf_at` with `at + n` above it (a sum that wraps too) | Lent | -EINVAL |
| Lent | `push_buf` of another opcode (one with an address or a time) | Lent | -EINVAL |
| Lent | `ratev_buf_free(d, id)` | Free | 0 |
| InFlight | its op's completion reaped ([uring] a SEND_ZC's: its notification too) | Reaped | - |
| InFlight | `ratev_buf_free` | InFlight | -EBUSY |
| InFlight | `push_buf` again | InFlight | -EBUSY |
| InFlight | `ratev_driver_take_buf(d, user, ...)` or `take` | InFlight | -EBUSY |
| Reaped | `take_buf(d, user, &id, &ptr, &size)` | Lent | the bytes that arrived, as take counts them; the same id and `ptr`, and the whole size, wherever in the buffer the op's bytes began ([at an offset](#at-an-offset)) |
| Reaped | `take` or `take_msg` | Lent | as take: arrived bytes copied out (from the op's `at`), the buffer the caller's again |
| Reaped | `ratev_driver_take_buf_msg(d, user, &id, &ptr, &size, &msg, n)` | Lent | as take_buf, and `msg` as take_msg writes it: a RECV_DGRAM's `RATEV_MSG_TRUNC`, a SEND_ZC's `RATEV_MSG_COPIED` (driver_test's `datagrams`, the lent RECV_DGRAM rows; `send_zc`) |
| Reaped | `ratev_buf_free` | Free | 0; its op's held data goes too, so a later take gives -ENOENT |
| Reaped | `push_buf` again | Reaped | -EBUSY: take it first |
| Lent | `take_buf` or `take` again (taken twice) | Lent | -ENOENT: no data held under the user |
| Free | `push_buf`, `ratev_buf_free` (a freed id, a made-up one, id 0) | Free | -ENOENT |
| any | any call with another driver's id | unchanged | -ENOENT |
| (none) | `take_buf` of a reaped READ, WRITE, RECV or SEND pushed with plain `push` | Lent, under a new id | the bytes that arrived; the op's own buffer, its size the op's len: zero copy for receives the driver allocated |
| (none) | `take_buf` of an op whose data isn't plain bytes (CONNECT, TIMEOUT, SENDTO, RECVFROM) | - | -EINVAL; take it with take |
| Lent | `ratev_driver_close(d)` | gone | left allocated: its pointer stays valid for `size` bytes, on any thread, and nothing frees it (2.1; free it first). So a binding may keep a pointer for as long as it holds the buffer, whatever closes the driver meanwhile (a binding's leases rest on this: [Leases](#leases)). driver_test's `lent_buffers`, the other driver's buffer |
| InFlight | `ratev_driver_close(d)` | gone | as held data ([§11](#11-close)): leaked, or [iocp] freed by the router once the OS lets go. `ratev_driver_drain` first leaks nothing |
| Reaped | `ratev_driver_close(d)` | gone | freed with the held data the OS let go of ([§11](#11-close)) |

A lent buffer is held data like any op's while it is InFlight or Reaped: the held slot of its op's user is busy, and §7's rules on users apply unchanged.

### At an offset

`ratev_driver_push_buf_at(d, op, id, at, len)` (2.7) gives the op bytes `at .. at + len` of the lent buffer. A buffer still has one op at a time, and is HELD whole while it does: the bytes outside the range are the caller's again only with the buffer, and the op leaves them as they were.

- **take_buf** gives the buffer back as it always does: the same id, its own start in `*ptr`, its whole size in `*size`. The count it returns is of the bytes that arrived, and they lie at `ptr + at`. The driver doesn't give `at` back: the caller chose it.
- **take** copies the arrived bytes out from `at`.
- `at` may be the buffer's size when `len` is 0.
- A SEND that sent `n` of `len` bytes goes on as `push_buf_at(d, op, id, at + n, len - n)`. A parser that has `k` bytes and needs more receives them with `push_buf_at(d, op, id, k, size - k)`.

driver_test's `lent_buffers` has a row per rule; `send_zc` sends from an offset, also when the OS can't pin the pages and the driver sends the same bytes again; the `IOCP only` section closes over an op at one. `driver_fuzz` checks that no op changes a byte outside its range.

### Sent together

`RATEV_SENDV` (3.1) sends bytes that lie in several lent buffers by one call of the OS, with no copy into one: a response's head from one buffer and its body from another. It is pushed with plain `push`, whose data is an array of `struct ratev_piece` (`{id, at, len}`, 24 bytes each): bytes `at .. at + len` of lent buffer `id`. push copies the array, not the bytes.

While a SENDV has a buffer, from push until its `take`, the buffer is **Sending**: the OS reads it, and so may the caller, but nobody writes it. A Sending buffer may go into further SENDVs, and into one more than once, so one buffer that holds a cached body serves any number of connections at a time. It is Lent again once the last SENDV that has it is taken.

| From | Call | To | Result |
|---|---|---|---|
| Lent, Sending | `push` of a SENDV that names it | Sending | 0, as push |
| Sending | `push_buf`, `push_buf_at`, `ratev_buf_free` | Sending | -EBUSY, also once the SENDV was reaped: take it first |
| Sending | `take` or `take_msg` of a SENDV that has it, reaped | Lent, or Sending if another SENDV has it | 0: there are no bytes to copy out. The caller knows the ids; they and the pointers stay as they were |
| Sending | `take_buf` of the SENDV | Sending | -EINVAL: there is no one buffer to give |
| Sending | `ratev_buf_return` on another thread | Sending | 0, and the owner drops it, as a free would give -EBUSY |
| Sending | `ratev_driver_close` | gone | left allocated, as a Lent one is ([Lent buffers](#lent-buffers)): take and free first, or `ratev_driver_drain`, which takes them |
| InFlight, Reaped | `push` of a SENDV that names it | unchanged | -EBUSY |

push refuses the whole SENDV, and changes nothing, if one piece is wrong: -EINVAL for none, more than 16, half a piece, a piece past its buffer's size or more than `RATEV_MAX_DATA` bytes in all; -ENOENT for an id that names no lent buffer; -EBUSY as above. A piece of no bytes is allowed.

- **A partial send.** As SEND, it may send less than all. The caller goes on from the count: leave out the pieces that went, and move `at` in the one it stopped in.
- **When it pays.** A piece costs a little to describe, a copy costs by the byte. On io_uring over a Unix stream (`bench/driver_ops.c`, one buffer copied in against two pieces): 310 ns and 373 at 64 bytes, 648 and 685 at 4 KB, 1,274 and 1,125 at 16 KB (medians of 5). So copy a short head and a short body into one buffer, and send a body of 16 KB or more as its own piece. Where both can be written into one lent buffer to begin with, one `push_buf` of it costs least: 312, 612 and 1,067.

driver_test's `gathered` has a row per rule, `gathered_whole` goes on after partial sends, `make scope` tries every sequence of its calls in a small scope, `make sim` every order of the kernel's, and `driver_fuzz` pushes them at random.

### A quiet connection without a buffer

A pending RECV holds its buffer for as long as the peer is silent, so many idle connections cost a buffer each. A caller that keeps a connection quiet for long can wait with none (2.8):

1. The connection is Lent its buffer and has nothing to receive: `ratev_buf_free(d, id)`.
2. Push a `RATEV_POLL` for `RATEV_POLL_READ`: an op with no data, so it holds no buffer ([uring] a record of 36 to 72 bytes, [NERFS.md](NERFS.md) #34).
3. When it completes, `ratev_buf_alloc` a buffer and push the RECV into it. The POLL's result is a hint; the RECV gives the bytes, the end or the error.

It costs a POLL per wait, so it is for connections that are quiet, not for each request: a busy one keeps its buffer.

### Giving back from any thread

Since 2.4, `ratev_buf_return(id)` is `ratev_buf_free` for any thread. A buffer's id names its driver's handle slot, so it takes no handle. On the owner's thread it frees at once, with `ratev_buf_free`'s results and states. On another thread it can't check the lent table, which only the owner touches. So it pushes the id onto the slot's return stack, a lock-free stack that other threads push onto and the owner empties whole (`common.c`, `take_returns`), and returns 0. The owner empties it at the start of every call that checks the owner (push, wait, reap, take, alloc, free, drain, close: `owned()`), and frees each id as `ratev_buf_free` would. An id that `ratev_buf_free` would refuse is dropped: stale, freed twice, another driver's, or one an op still has. Nothing else changes, and test builds count it (`ratev_test_dropped_returns`). The checks are the same as `ratev_buf_free`'s and only come later: a stale or double give-back can never free another buffer, since serials don't repeat.

| From | Call | Returns |
|---|---|---|
| the owner | `ratev_buf_return(id)` | as `ratev_buf_free(d, id)`: 0, -ENOENT, -EBUSY |
| another thread | `ratev_buf_return(id)`, the driver live | 0; the owner's next call frees it, or drops it if `ratev_buf_free` would refuse |
| any | id 0 (no serial) | -ENOENT |
| any | the id's slot has no driver, or its driver closed | -EBADF; the buffer stays allocated, as a LENT one at close |
| any | memory out | -ENOMEM; the buffer stays lent |

Racing close: a give-back that lands before the close is freed by it, and one after finds the slot closed (-EBADF). A buffer is freed or left allocated, never both, and never lost silently, as long as no driver opens on the slot between the give-back's two reads of it. If one does, the old id misses the new driver's serials and is dropped, and the buffer stays allocated like any LENT buffer at close. driver_test's `returns` covers the owner and another thread with every kind of id, the other thread giving back while the owner waits. `returns_race_close` runs 500 give-backs against closes, under TSan and LeakSanitizer. `driver_fuzz` gives its own ids back by free or by return at random.

### Leases

`ratev_buf_bytes(const struct ratev_lent *lent)` gives `{lent->ptr, lent->size}` as a `struct ratev_bytes`, or `{a static non-null pointer, 0}` for a NULL `lent` or `ptr`. It reads only `lent`, touches no table and checks nothing, so it works on any thread, even after close. It exists for a binding that can only make a slice of foreign memory through a call: a lease type that begins with a `struct ratev_lent` gets its bytes as a slice from this call, whose result's lifetime is the lease's borrow (ratio's `sys::Lease` does this). That is sound because of the rules above, which make a lent buffer the holder's alone: the driver touches no LENT buffer, frees one only when its id is freed or given back (not at close), and gives each id once. The binding keeps the rest: its lease is linear, made only from `ratev_buf_alloc` or `take_buf_msg`, and spent only by `push_buf` or by its drop's `ratev_buf_return`, on whatever thread drops it (2.4). driver_test's `lent_buffers` checks the call.

## 7. Users

`user` is the caller's name for an op; its completion carries it back. The driver reserves some values and keeps held data by the low 32 bits:

| User | push accepts | Why |
|---|---|---|
| 0 (`UNWATCHED`) | ops without data only; with data, -EINVAL | Callers give user 0 to ops nobody waits for (a runtime's fire-and-forget cancels, say). Its data would hold slot 0 against the op keyed there (cc60141). |
| `UINT64_MAX` | nothing: -EINVAL | The driver's own notify completion. [uring]: the user of the eventfd read and of a MSG_RING notify (result 0); reap swallows both. |
| low 32 bits = 2^31 + n, n < `RATEV_MAX_HELD` | nothing: -EINVAL | [uring]: the user an op with data has in the kernel ("tagged", bit 31 set), so its own completion is told from another op's with the same user. |
| low 32 bits = 2^31 + `RATEV_MAX_HELD` | nothing: -EINVAL (3.0) | [uring]: the user a READABLE or a POLL has in the kernel, the high 32 bits its record's index, so its completion tells its fd. |
| low 32 bits ≥ `RATEV_MAX_HELD` (2^20), otherwise | ops without data only; with data, -EINVAL | Held data is indexed by the low 32 bits. |
| any other | any op | |

- One op with data per slot: a second op with data whose user has the same low 32 bits gives -EEXIST until the first's data is taken, even if the high 32 bits differ.
- Users need not be unique. Several ops may share a user; each gets its own completion. Only the op with data's own completion lets `take` free its data (driver_test: "only the nop completes", "take after the nop").
- Slab keys of the form `generation << 32 | index`, with index below 2^20 and bit 31 clear, meet every rule above (ratio's do).

A backend that needs no tag must still refuse the same users, so that a binding written against one backend runs on all.

## 8. Opcodes and their data

"Data" is push's `data`, `data_len`. Fields not listed are ignored. "Result" is the completion's `result`; every op may also complete with -ECANCELED ([§10](#10-completion-and-cancel)) or with the OS's error for its syscall, translated to -`RATEV_E*` ([Errors](#errors)).

| Opcode | Reads | Data | Result | [uring] | [kqueue] | [iocp] |
|---|---|---|---|---|---|---|
| `NOP` (0) | - | none | 0 | `IORING_OP_NOP` | complete at the next wait | complete at the next wait |
| `READ` (1) | fd, len, offset | output, `len` bytes | bytes read, 0 at end of file | `IORING_OP_READ` | `pread`/`read` into the held buffer at once, with `O_NONBLOCK`; on `EAGAIN`, again at each `EVFILT_READ` | `NtReadFile`, overlapped, into the held buffer |
| `WRITE` (2) | fd, offset | input | bytes written; -EPIPE on a pipe or socket nobody reads ("Signals" below) | `IORING_OP_WRITE`, `RWF_NOSIGNAL` where the kernel has it | `pwrite`/`write` at once, with `O_NONBLOCK`; on `EAGAIN`, again at each `EVFILT_WRITE` | `NtWriteFile`, overlapped |
| `ACCEPT` (3) | fd (a listener) | none | a new fd, close-on-exec, blocking; -EAGAIN at once if no connection waits | `IORING_OP_ACCEPT`, `SOCK_CLOEXEC`, `IORING_ACCEPT_DONTWAIT` (Linux 6.10+) | `accept` on the listener, made `O_NONBLOCK` | `accept` on the listener, made non-blocking; see [below](#iocp) |
| `CONNECT` (4) | fd | input: exactly a `struct ratev_addr` (120 bytes), held as the OS's `sockaddr` | 0 | `IORING_OP_CONNECT`, the length in `off`; to a Unix address in a kernel worker (`IOSQE_ASYNC`), where a cancel finds it ([ISSUES.md](ISSUES.md), kernel 2) | `connect` with `O_NONBLOCK` for the call; on `EINPROGRESS`, `SO_ERROR` at `EVFILT_WRITE` | `ConnectEx`, after binding the socket to any address; a Unix socket's is a non-blocking `connect` and an AFD poll ([below](#iocp)) |
| `RECV` (5) | fd, len | output, `len` bytes | bytes received, 0 at end of stream | `IORING_OP_RECV`, flags 0 | `recv(MSG_DONTWAIT)` at once; on `EAGAIN`, again at each `EVFILT_READ` | `WSARecv`, overlapped |
| `SEND` (6) | fd | input | bytes sent; -EPIPE, never `SIGPIPE`, on a closed peer | `IORING_OP_SEND`, `MSG_NOSIGNAL` | `send(MSG_DONTWAIT)` like RECV; `MSG_NOSIGNAL` on FreeBSD, `SO_NOSIGPIPE` on macOS | `WSASend`, overlapped |
| `CLOSE` (7) | fd | none | 0; -EBADF for any live driver's fd ([§12](#12-the-drivers-fds)) | one `IORING_OP_ASYNC_CANCEL` by user_data for each op waiting on the fd (hard-linked, their completions dropped by reap), then `IORING_OP_CLOSE` | `close` at the next wait; the fd's waiting ops complete with -ECANCELED | `closesocket`, or `CloseHandle` for a handle that is no socket, at the next wait |
| `TIMEOUT` (8) | - | input, exactly 16 bytes: `int64_t seconds, nanoseconds` | -ETIME when it fires | `IORING_OP_TIMEOUT`, relative, `CLOCK_MONOTONIC`, count 0 | `EVFILT_TIMER`, `NOTE_NSECONDS`, one-shot | a timer list, checked by `wait`, which sleeps until the next |
| `CANCEL` (9) | addr | none | 0 found and cancelled; -ENOENT none; -EALREADY found but already running ([§10](#10-completion-and-cancel)) | `IORING_OP_ASYNC_CANCEL` by user_data | take the target off its fd's list or delete its timer; complete it with -ECANCELED | `CancelIoEx` on the target's `OVERLAPPED` |
| `READABLE` (10) | fd | none | > 0 once the fd has data, a connection waiting, or a hang-up | `IORING_OP_POLL_ADD`, `POLLIN`, one-shot; the result is the poll mask | `EVFILT_READ`, `EV_ONESHOT`; the result is `POLLIN`, with `POLLHUP` at end of stream | `IOCTL_AFD_POLL` on a socket, a zero-byte read on another handle; the result is `RATEV_POLL_*` bits; see [below](#iocp) |
| `SENDTO` (11) | fd | input: the datagram's bytes, then a `struct ratev_addr`, its destination (`data_len` ≥ 120) | bytes sent (the whole datagram, or an error) | `IORING_OP_SENDMSG`, `MSG_NOSIGNAL`, a `msghdr` in the head | `sendmsg` like SEND | `WSASendTo`, overlapped |
| `RECVFROM` (12) | fd, len | output, `len` bytes; the sender, for `take_msg` | bytes received, at most `len`; a longer datagram's rest is lost and its `ratev_msg` says `RATEV_MSG_TRUNC` | `IORING_OP_RECVMSG`, flags 0; reap copies the `msghdr`'s `msg_namelen` and `MSG_TRUNC` into the head | `recvmsg(MSG_DONTWAIT)` like RECV, its `msg_flags` read at once | `WSARecvFrom`, overlapped; truncation is the completion's `STATUS_BUFFER_OVERFLOW` |
| `SEND_ZC` (13) | fd | input | bytes sent, as SEND; its completion may come before the OS is done with the data, and take gives -EBUSY until it is | `IORING_OP_SEND_ZC`, `MSG_NOSIGNAL`: a first CQE with the result (`IORING_CQE_F_MORE` when a notification follows) is the completion; the notification CQE (`IORING_CQE_F_NOTIF`), which reap swallows, frees the data for take. On a socket the kernel can't send zero copy from (any but TCP and UDP) the result is -EOPNOTSUPP: use SEND there. Past the process's `RLIMIT_MEMLOCK` (8 MB by default: 32 connections with 128 KB each in flight fit, 512 don't) the kernel can't pin the pages and gives -ENOMEM: reap swallows that CQE and queues the op again as `IORING_OP_SEND` from the same bytes, once, so its completion is that SEND's, and `take_msg` flags it `RATEV_MSG_COPIED`; any notification the failed one announced is still waited for (`held.notifs`). If its fd was closed by a CLOSE or `ratev_close`, or a CANCEL for it was pushed, before that reap, it isn't sent again and gives -ECANCELED (that CANCEL's own result is -ENOENT): no cancel in the kernel can find an op whose failure waits in the ring, and the number may be another file's (driver_test's `send_zc_cut`). A kernel that doesn't take it leaves -ENOMEM as the result. A notification that came before the CQE announcing it is counted too, so the data is freed whichever comes first. driver_test's `send_zc`, with the soft limit at 0 | `send` as SEND; `RATEV_MSG_COPIED` always | `WSASend` as SEND; `RATEV_MSG_COPIED` always |
| `SENDMSG` (15, 2.3) | fd | input: the bytes, then a `struct ratev_dgram` (`data_len` ≥ 256) | bytes sent (all of them, as one or `segment`-sized datagrams) | `IORING_OP_SENDMSG`, `MSG_NOSIGNAL`, a `msghdr` with its control messages in the head | `sendmsg` like SENDTO, with the control messages; FreeBSD has `sendmmsg` but this backend doesn't batch | `WSASendTo`, overlapped, as SENDTO: metadata refused at push ([below](#iocp)) |
| `RECVMSG` (16, 2.3) | fd, len | output, `len` bytes; a `struct ratev_dgram`, for `take_msg` | bytes received, at most `len`: one datagram, or with GRO several coalesced | `IORING_OP_RECVMSG`; reap copies `msg_namelen`, `MSG_TRUNC` and `msg_controllen` into the head | `recvmsg(MSG_DONTWAIT)` with room for control messages | `WSARecvFrom`, overlapped, as RECVFROM: no metadata but the sender |
| `OPENAT` (17, 2.5) | len (flags), offset (mode) | input: a path ending in its only NUL, at most `RATEV_FILE_PATH_MAX` (4096) bytes with it, relative to the working directory | a new fd, close-on-exec, blocking | `IORING_OP_OPENAT`, `AT_FDCWD`, the flags as `open(2)`'s | `open` at the next wait, blocking ([below](#files)) | -EOPNOTSUPP |
| `FSYNC` (18, 2.5) | fd, len (`RATEV_FSYNC_DATA`) | none | 0 | `IORING_OP_FSYNC`, `IORING_FSYNC_DATASYNC` for the data alone | `fsync`/`fdatasync` at the next wait, blocking (macOS: `fsync` for both) | -EOPNOTSUPP |
| `STATX` (19, 2.5) | fd | output: one `struct ratev_stat` (`len` is ignored) | `sizeof(struct ratev_stat)` | `IORING_OP_STATX` of the fd (`AT_EMPTY_PATH`, `STATX_SIZE`) into a 256-byte held room; reap writes the `ratev_stat` over its start | `fstat` at the next wait | -EOPNOTSUPP |
| `FTRUNCATE` (20, 2.5) | fd, offset (the length) | none | 0; -EINVAL for a length past `INT64_MAX` | `IORING_OP_FTRUNCATE` (6.9) | `ftruncate` at the next wait | -EOPNOTSUPP |
| `SHUTDOWN` (21, 2.7) | fd, len (`RATEV_SHUT_READ` 1, `RATEV_SHUT_WRITE` 2, or both) | none | 0; -ENOTCONN on an unconnected socket, -ENOTSOCK on no socket | `IORING_OP_SHUTDOWN` (5.11), which a kernel worker runs | `shutdown` at the next wait; it never blocks | `shutdown` at the next wait |
| `POLL` (22, 2.8) | fd, len (`RATEV_POLL_READ` 0x1, `WRITE` 0x4, `PEER_HUP` 0x2000, one or more) | none | > 0: the `RATEV_POLL_*` events that hold; see [below](#poll) | `IORING_OP_POLL_ADD` with the mask, one-shot | `EVFILT_READ`, `EVFILT_WRITE`, `EV_ONESHOT` | `IOCTL_AFD_POLL` on a socket; a zero-byte read on another handle, for READ alone |
| `SENDV` (23, 3.1) | fd | input: 1 to `RATEV_MAX_PIECES` (16) `struct ratev_piece` (`data_len` a multiple of 24), whose bytes in lent buffers are sent in order ([§6](#sent-together)) | bytes sent, as SEND: maybe fewer than all; on a datagram socket one datagram | `IORING_OP_SENDMSG`, `MSG_NOSIGNAL` | `sendmsg` with an `iovec` a piece | `WSASend` with a `WSABUF` a piece |
| `SENDMSG_ZC` (24, 3.2) | fd | input: pieces as SENDV's, then a `struct ratev_dgram` as SENDMSG's | as SENDMSG; and as SEND_ZC, its completion may come before the OS is done with the bytes, and take gives -EBUSY until it is; `take_msg` gives `RATEV_MSG_COPIED` if they went as a copy | `IORING_OP_SENDMSG_ZC` (6.1), `MSG_NOSIGNAL`; one that can't pin its pages goes again as `IORING_OP_SENDMSG`. A Unix socket refuses it, -EOPNOTSUPP | `sendmsg`, always a copy | `WSASendTo` with a `WSABUF` a piece, always a copy; no metadata |
| `RECV_DGRAM` (14) | fd, len | output, `len` bytes; the flags, for `take_msg` | bytes received, at most `len`, of one datagram; a longer one's rest is lost and its `ratev_msg` says `RATEV_MSG_TRUNC`, with no sender. `take_buf_msg` of a lent one gives its bytes and the flag. On a stream socket: the backend's (Linux drops the bytes it counts), so don't | `IORING_OP_RECV`, `MSG_TRUNC`: the result is the datagram's whole length, which reap cuts to `len` and flags | `recvmsg(MSG_DONTWAIT)` with no name, its `msg_flags` read at once | `WSARecv`, overlapped; truncation as RECVFROM's |

Notes:

- **Every op's syscall is the backend's to run.** A blocking fd given to READ, RECV, WRITE, SEND or CONNECT must never block the owner thread. [uring]: the kernel handles it. [kqueue]: the call is non-blocking (`MSG_DONTWAIT` for sockets; pipes and files have no per-call flag, see [kqueue](#kqueue)), and waits for readiness when it would block.
- **Signals.** The driver raises no SIGPIPE and leaves the program's handling of it alone, with one exception. SEND, SENDV, SEND_ZC, SENDTO, SENDMSG and SENDMSG_ZC never raise it. Nor does a WRITE: [epoll], [kqueue] on FreeBSD block it for the call on the calling thread and take the one the call raised; [kqueue] on macOS sets the file's `F_SETNOSIGPIPE`, for every holder; [uring] passes `RWF_NOSIGNAL`. **The exception:** io_uring before Linux 6.18 has no `RWF_NOSIGNAL`, and there a WRITE to a pipe or socket nobody reads raises SIGPIPE, which ends a program that doesn't ignore it, as `write(2)` would. A program that must run there ignores SIGPIPE itself, or sends to sockets with SEND. driver_test's `broken_pipe`.
<a id="poll"></a>

- **POLL** (2.8) completes once, as soon as one of the events in `op->len` holds, or the fd fails or hangs up. It is for code that makes its own non-blocking calls: a library that says "I want to read" or "I want to write" (OpenSSL, libpq, libcurl) runs on any runtime with it ([examples/readiness.c](../examples/readiness.c)). READABLE is POLL with `RATEV_POLL_READ`, by the same path.
  - *Events.* READ: bytes, a datagram or a connection waits, or the stream has ended, so a read won't block. WRITE: a write has room, or a CONNECT ended. PEER_HUP: the peer ended its sending (its SHUTDOWN, or its close); bytes it sent before may still wait, and don't complete it alone. Push refuses an empty mask and any other bit with -EINVAL: ERROR (0x8) and HUP (0x10) can't be asked for, since they end every POLL.
  - *Result.* At least one event that was asked for, or ERROR or HUP. Not every event that holds need be in it, so test for the bits you want, and don't compare the whole. [uring] The exception: some kernels (seen on 7.0, not on 7.3.9) end any POLL when the peer ends its sending, with PEER_HUP alone if nothing asked for holds. A WRITE there comes back before there is room, and again at once while the socket stays full: after such a result make the call, and if it still finds no room, put a TIMEOUT before the next POLL or hand the bytes to a SEND. After ERROR or HUP make the call you were waiting for: it gives the error, or the end.
  - *A hint.* Level-triggered: an fd ready when the POLL is submitted completes it at once, however long it has been so, and what a last read left behind completes the next. But another op or thread may take what was ready first, so the call that follows must be non-blocking, and may find nothing.
  - *Several on one fd*, READABLEs included, are independent: each completes for its own mask, all that an event satisfies complete for it, and cancelling one leaves the others.
  - *Beside a RECV, SEND or ACCEPT on the same fd.* It takes no bytes and changes no op. Which sees an arrival first is not said: a RECV that takes the byte may leave the POLL waiting, or the POLL may complete and find nothing left.
  - *Regular files and directories* are always ready: READ and WRITE as asked, at once. PEER_HUP alone there, or on a device such as `/dev/null`, gives -EINVAL: it would never come. A pipe has no PEER_HUP either: its closed end is READ or HUP to a reader, ERROR (or HUP) to a writer. [iocp] any handle but a socket takes READ alone, else -EOPNOTSUPP.
  - *CANCEL* ends it with -ECANCELED, and *CLOSE* of the fd too ([§10](#10-completion-and-cancel)). A bad fd gives -EBADF.
  - driver_test's `polls`, `polls_together`, `polls_pipe`, `files` and `close_cuts_off`.
- **Interrupted ops.** A signal may end the OS's call of an op nobody cancelled ([uring] a kernel worker's op too). -ECANCELED always means a cancel, a CLOSE of the fd, or a close of its number by `ratev_close`; an interruption is the driver's to handle, by this table (driver_test's `interrupted_writes`; `proof/sim`'s `interrupted`):

  | Op | An interruption means | What the driver does |
  |---|---|---|
  | READ, WRITE, RECV, SEND, SENDV, SENDTO, RECVFROM, SENDMSG, RECVMSG, RECV_DGRAM, SEND_ZC, ACCEPT | nothing moved: once a byte did, the OS gives the count instead, which is the op's result, a short one | runs it again, from the same bytes and offset. A WRITE cut short is never run again: the caller goes on from the count |
  | CONNECT | an IP connect goes on by itself, and one more non-blocking `connect` would give -EALREADY; a Unix one did nothing | [uring] a blocking `connect` in a worker, which waits for the one in progress, or starts anew; the readiness backends' `connect` never blocks, so nothing interrupts it |
  | OPENAT, STATX; [epoll], [kqueue] FSYNC, FTRUNCATE too | nothing done that doing it again would not do | runs it again |
  | [uring] FSYNC, FTRUNCATE | the same, but the op holds no data, so the driver has no record of it | gives -EINTR: push it again. Also if a CANCEL interrupted it. Only some file systems do that (FUSE, CIFS, 9P) |
  | CLOSE | the fd is closed all the same | gives -EINTR, which like every error but -EBADF means closed: never push it again |
  | the rest | can't happen | |

  An op run again is still in flight: a CANCEL, a CLOSE and a drain end it with -ECANCELED as before. [uring] a cancelled op, or one whose fd was closed meanwhile, isn't run again, as the number may be another file's; and if the kernel is out of memory for it, its result is -ENOMEM. [epoll], [kqueue] it runs again after a pause ([NERFS.md](NERFS.md) #33), since a signal may come each time.
- **A send whose peer has no room.** Where the sending fd can't tell when the peer has room again (a Unix datagram to an address, a netlink message), the driver tries again after pauses of 1/16 to 1 ms, on Linux and, should a system say so with -EAGAIN, the BSDs ([NERFS.md](NERFS.md) #33). [uring] every datagram's send is tried with `MSG_DONTWAIT`, for the kernel's own wait sends an empty datagram in its place ([ISSUES.md](ISSUES.md), kernel 3); one that finds no room waits by a `POLL_ADD` on a connected Unix socket, by an `IORING_OP_TIMEOUT` where the address is the op's, both under the op's user, and in the kernel as ever on IP sockets and streams. A pause that ends may end a `wait` with nothing to reap. driver_test's `quiet_waits`.
- **ACCEPT never waits.** Callers wait with READABLE, then ACCEPT. Every READABLE waiter wakes, so cancelling one can't strand another ([ISSUES.md](ISSUES.md), kernel 1; driver_test: "other waiter wakes"). A busy listener pushes several ACCEPTs at once, which start in one wait: each takes a connection, and those left over give -EAGAIN (driver_test: `accepts_together`). Push as many after each READABLE as will get one: twice the last batch if all of it did, else those that did, at least one. An ACCEPT that gets none takes an fd and gives it back, under a lock that all threads of the process share ([BENCHMARKS.md](BENCHMARKS.md), "Accepts").
- **TIMEOUT** is relative to the time its `wait` submitted it. A pushed TIMEOUT that is never waited on never starts. Negative seconds or nanoseconds give -EINVAL; nanoseconds may pass a whole second, and a sum past every clock never fires.
- **offset** is read only by READ, WRITE, FTRUNCATE (a length) and OPENAT (a mode), and **addr** only by CANCEL: no caller integer becomes an address (driver_test: "send ignores offset", "read ignores addr").
- **Addresses** are converted at push: one whose family is no `RATEV_AF_*` (or NONE) refuses the push with -EAFNOSUPPORT, a Unix path too long or a CONNECT whose data is not exactly 120 bytes with -EINVAL (driver_test's `bad_addresses`). A family the OS lacks fails at the helper that makes the socket.
- **Datagrams** keep their boundaries: one RECVFROM gets one datagram, a zero-length one included (result 0, its sender named). Truncation is never silent: the result is the bytes received and `take_msg`'s flags say `RATEV_MSG_TRUNC`. A RECVFROM on a stream socket works as RECV and names no sender. SENDTO on a connected datagram socket is the backend's: the BSDs give -EISCONN, Linux and Windows send to the address given. A binding sends with SEND there, and a connected-socket type with no `send_to` can't ask. driver_test's `datagrams` checks each backend's outcome. RECV on a datagram socket truncates silently, as the OS does: use RECV_DGRAM to know, which costs no sender (a connected-socket receive, say), or RECVFROM. driver_test's `datagrams`, per family, a whole, a cut and an empty datagram for RECV_DGRAM.
- **SHUTDOWN** (2.7) ends one half of a connected stream socket, or both, and leaves the fd open: close it as before. `RATEV_SHUT_WRITE` is the half-close a proxy, HTTP and TLS need: the peer reads what was sent, then its end (RECV 0), while this side still receives; a later SEND gives -EPIPE, never `SIGPIPE`. `RATEV_SHUT_READ`: nothing more is received, and a SEND still goes. An `op->len` that is neither, nor both, is refused at push (-EINVAL), in OPENAT's flags' place in push's order. No order is promised between ops in flight ([§10](#10-completion-and-cancel)): push SHUTDOWN after the last SEND's completion, not beside it, and a CLOSE after SHUTDOWN's own, or the CLOSE may cut it off. After the read half a RECV, one in flight included, gives 0 ([uring], [epoll], [kqueue]); on [iocp] a later RECV gives -EPIPE, one in flight isn't promised to end, and data that arrives after it may reset the connection: Winsock's rules, so cancel the RECV there. driver_test's `half_close`.
- **SEND_ZC** is for large sends: the OS sends from the driver's buffer instead of copying it into the socket, and keeps the buffer until the peer has acknowledged it. On a bare ring that saved 35–53% of the server's CPU per MB with 64 KB sends, but through the driver on loopback, at 32 connections, it cost 2–11% ([NERFS.md](NERFS.md) #26); the kernel's own notes (6.10) put the break-even near 3 KB on real NICs. Measure on the real network before turning it on. On loopback, a send under one MSS (64 KB) waits for the peer's delayed ACK before its notification: at 16 KB an echo fell to 155 MB/s. Its completion is the send's result; its data is freed for take, buf_free or another push only once the notification came, so a caller that reuses buffers keeps two (driver_test's `send_zc`). [kqueue], [iocp]: plain SEND, whose take succeeds at once.
- A new opcode is one row in `ratev.h`'s enum, one in each backend's table, and one here.

### Files

OPENAT, FSYNC, STATX and FTRUNCATE (2.5), with READ and WRITE at an offset, are what a binding needs for a file. As everywhere, the driver owns every byte the OS reads: OPENAT's path is the op's data, copied in at push, and the OS reads it only up to its NUL, which push checks is its last byte and its only one.

- **Push's checks** (-EINVAL): a path that is empty, has a NUL before its last byte, ends in no NUL, or is longer than `RATEV_FILE_PATH_MAX` with it; flags outside `RATEV_O_*`, none of READ, WRITE or APPEND, or CREATE, TRUNCATE or EXCL without WRITE or APPEND. A path the OS finds too long or wrong gives its error as the result: -ENAMETOOLONG, -ENOENT, -ENOTDIR, -ELOOP, -EACCES, -EISDIR (a directory opened to write), -EEXIST (EXCL). The mode's bits above `07777` are ignored. Lent buffers carry neither OPENAT's path nor STATX's room (push_buf and take_buf: -EINVAL).
- **Flags.** `RATEV_O_READ` and `RATEV_O_WRITE` give the access mode (both: read-write); `RATEV_O_APPEND` writes at the end and implies a write; `RATEV_O_CREATE` makes a missing file, `RATEV_O_EXCL` makes one that must not exist, `RATEV_O_TRUNCATE` cuts it to nothing. The fd is always close-on-exec. `posix.c`'s `open_flags` is the one table from them to `open(2)`'s, for io_uring's OPENAT too.
- **STATX** gives a `struct ratev_stat`, the same on every OS: io_uring's `statx` needs a buffer the kernel writes after push returns, so the op holds 256 bytes of room ([uring] a `struct statx`), and the backend writes the `ratev_stat` over its start once the OS is done (reap on io_uring, the call itself elsewhere). `take` then copies `sizeof(struct ratev_stat)` bytes, the result.
- **Blocking.** [uring] the kernel runs each in its own workers when it can't finish at once: the ring never blocks. [epoll], [kqueue] a regular file is always ready, and readiness APIs have no file ops: `wait` makes the call itself as it starts the op, so a slow disk or NFS server blocks the owner thread for that call, as READ and WRITE on a file already do ([kqueue](#kqueue), "Regular files"; [NERFS.md](NERFS.md) #31). A pool of blocking threads would keep the owner free, at the cost of threads, a queue and a wake per op, all of it outside what this contract can check; on io_uring, the backend that matters, there is nothing to gain.
- **FTRUNCATE** needs Linux 6.9, older than the 6.10 the opcode probe already asks for ([§9](#int64_t-ratev_driver_openuint32_t-entries)): a kernel without it runs on epoll, where it is `ftruncate(2)`.
- [iocp] each gives -EOPNOTSUPP: a file there needs a handle opened overlapped (`FILE_FLAG_OVERLAPPED`) and named by an fd, which this backend has no OPENAT to make yet. `CreateFileW`, `FlushFileBuffers`, `GetFileInformationByHandleEx` and `SetFileInformationByHandle` would do, through a worker thread for the blocking ones; not yet done.
- An OPENAT whose completion nobody takes (its binding gave up waiting) still opened an fd: the binding closes the result, or it leaks, as an ACCEPT's does.

driver_test's `files` runs each op on io_uring and epoll (CI: on kqueue too): open, create, exclusive, missing, a directory, a path too long for the OS; reads and writes at offsets, short reads, end of file, past it; FSYNC both ways; STATX; FTRUNCATE down, up and past `INT64_MAX`; and its `file_rejects` every refusal at push. driver_fuzz pushes all four with good and bad paths and any flags.

### Datagram metadata

SENDMSG and RECVMSG (2.3) are what a QUIC stack needs from UDP, portable: a `struct ratev_dgram` ([§3](#3-types)) rides after a SENDMSG's bytes, and `take_msg` with `msg_len` ≥ 256 writes one for a RECVMSG (all zero if it failed or was cancelled; a shorter `msg_len` leaves `msg` alone). The driver owns every byte the OS touches: push converts the metadata to the OS's `sockaddr` and control messages (`to_control` in `socket.c`) into the op's head, and `take_msg` converts the OS's back (`from_control`). Lent buffers don't take them (push_buf gives -EINVAL, as for SENDTO); the payload is copied in and out.

| What | Send (SENDMSG) | Receive (RECVMSG) | Linux (io_uring, epoll) | macOS, FreeBSD | Windows |
|---|---|---|---|---|---|
| GSO / GRO | `segment` below the payload: one call, many datagrams (`UDP_SEGMENT`; above 65535, -EINVAL; the kernel caps the count at 64 and the total near 64 KB) | `RATEV_OPT_GRO` on: one buffer of coalesced datagrams and their `segment` (`UDP_GRO`). Give a `len` of 64 KB: a shorter buffer cuts the coalesced ones off | yes | -EOPNOTSUPP at push and from `ratev_set_option` | -EOPNOTSUPP |
| ECN | `tos` non-zero (`IP_TOS` and `IPV6_TCLASS` both: the OS reads its socket family's) | `RATEV_OPT_RECV_TOS` on: `tos` (`IP_RECVTOS`, `IPV6_RECVTCLASS`) | yes | yes | -EOPNOTSUPP |
| local address | `local` and/or `ifindex` (`IP_PKTINFO`, FreeBSD `IP_SENDSRCADDR` with no interface, which FreeBSD refuses with -EINVAL on a socket bound to an address other than the wildcard; `IPV6_PKTINFO`) | `RATEV_OPT_PKTINFO` on: `local` and `ifindex` (FreeBSD IPv4: `IP_RECVDSTADDR`, no interface) | yes | yes | -EOPNOTSUPP |
| batches | push N, wait once | push N, wait once | [uring] N SQEs in one `io_uring_enter`; [epoll] one `sendmmsg` or `recvmmsg` for neighbours on one fd | one syscall each | one overlapped call each |

- **Refusals at push**, after the address checks: -EOPNOTSUPP for what the OS can't send (a `segment` below the payload without GSO; [iocp] any `tos`, `local` or `ifindex`), -EINVAL for a `tos` above 255, a GSO `segment` above 65535, a `local` (or with `ifindex` alone, `peer`) of no IP family. A SENDMSG whose `peer` has family NONE names no destination: the socket's connected peer; one with none fails with the OS's error (Linux -EDESTADDRREQ, the BSDs -ENOTCONN).
- **Passed fds.** A Unix socket's peer may send fds along with its bytes (`SCM_RIGHTS`), which the OS opens in this process for a RECVMSG. No binding can see them, so the driver closes them: [epoll], [kqueue] as it receives, [uring] as the completion is reaped, close-on-exec until then (macOS can't ask for that). So [uring] a RECVMSG that completed and was never reaped when its driver closed leaves them open: `ratev_driver_drain` first ([§11](#11-close)). Every other receive has no room for them, and the OS drops them; but macOS opens them all the same, so there every receive, a READ of a socket too, asks for them and closes them. driver_test's `passed_fds`.
- **Zero copy** (3.2). `RATEV_SENDMSG_ZC` is SENDMSG whose bytes are pieces of lent buffers ([Sent together](#sent-together), whose rules on the buffers hold), sent by the network card from where they lie. The buffers are Sending until its `take`, which gives -EBUSY until the OS let go of them: a wait returns when it does. It pays off for large sends: 8,900 bytes cost their sender 578 ns of CPU against SENDMSG's 813, and 60,000 bytes in segments of 1,200 cost 841 against 3,872, but one datagram of 1,200 bytes costs 560 against 505 (`bench/driver_dgram.c`: io_uring, one P core of an i7-14700F, medians of 3, to a dummy device that drops them; not measured with a real card, nor at the receiver). Over loopback the kernel copies them after all. A SENDMSG to family NONE on a connected TCP socket works too: a SENDV without the OS's copy.
- **Batches.** The ABI already batches: push N ops, wait once. On io_uring that is one `io_uring_enter` for N SQEs, which is what a sendmmsg-style op would be anyway, since io_uring has no `sendmmsg`; one op carrying N datagrams would only save N-1 held slots and reaps, and lose per-datagram results and cancels. So there is no batch opcode; instead [epoll] gives the batch to the kernel whole ([§14, "epoll"](#epoll)). Measured in ratio's [`bench/README.md`](https://github.com/xuckless/ratio/blob/main/bench/README.md), "QUIC-sized datagrams". driver_test's `datagram_meta`, every row on io_uring and on epoll; driver_fuzz pushes SENDMSG and RECVMSG with any metadata.

## 9. Functions

Preconditions are only about pointers: every pointer argument is either valid for the bytes stated or as allowed below. Integers may be anything. Errors are listed in the order they are checked, so a call that breaks two rules gets the first.

### `int64_t ratev_driver_open(uint32_t entries)`

Opens a driver owned by the calling thread with room for at least `entries` queued ops. Returns a handle (≥ 2^32) or:

| Error | When |
|---|---|
| -EINVAL | `entries` out of range ([uring]: 0, or above the kernel's 32768; [kqueue]: 0, or above 32768, the same) |
| -EMFILE | 1024 drivers open, or the driver's fds would land at or above 2^20 ([§12](#12-the-drivers-fds)), or out of fds |
| -ENOMEM | out of memory |
| -ENOSYS, -EPERM | the OS has no usable backend ([uring]: no `IORING_FEAT_SINGLE_MMAP`, io_uring compiled out, or disabled by `kernel.io_uring_disabled`, and only when `RATEV_BACKEND=uring` forces it: otherwise Linux falls back to epoll, below; [kqueue], [epoll]: never) |

**Linux backend.** One library holds both Linux backends; the process's first open that settles it picks one, and every later driver of the process uses the same. `RATEV_BACKEND=uring` or `RATEV_BACKEND=epoll` in the environment forces one; unset (or any other value), io_uring is tried, and if the OS refuses it with -ENOSYS (compiled out, too old) or -EPERM (a seccomp filter, as Docker's default profile; `kernel.io_uring_disabled`), epoll is used instead. Another error (-EMFILE, -ENOMEM, -EINVAL) settles nothing and is returned. [uring] open probes the kernel's opcodes (`IORING_REGISTER_PROBE`) for every one the driver uses, and needs `IORING_FEAT_RECVSEND_BUNDLE`, which came in 6.10 with ACCEPT's `IORING_ACCEPT_DONTWAIT`: a kernel short of either gives -ENOSYS, so an older kernel runs on epoll instead of failing ACCEPT later (2.3; driver_test's io_uring section, with a test hook that fails the probe, in a child that chooses its backend anew). A binding sees the same contract either way ([epoll](#epoll)).

### `int ratev_driver_close(int64_t driver)`

Owner only. Closes the driver ([§11](#11-close)) and returns 0, or -EBADF for a stale, made-up or foreign handle.

### `int ratev_driver_push(int64_t driver, const struct ratev_op *op, const uint8_t *data, size_t data_len)`

Owner only. `op` must point to a `ratev_op`. `data` must be valid for `data_len` bytes, or NULL. `data` is read only for input ops; for others it and `data_len` are ignored.

Queues the op; it reaches the OS at the next `wait`. Returns 0 (the op will complete exactly once, [§10](#10-completion-and-cancel)), or:

| Error | When |
|---|---|
| -EBADF | stale, made-up or foreign handle |
| -EBADF | `op->fd` is one of this driver's own fds, for any opcode |
| -EINVAL | unknown opcode (≥ `RATEV_OPCODES`) |
| -EBADF | a CLOSE whose `fd` is any live driver's fd |
| -EINVAL | data above `RATEV_MAX_DATA` (`data_len` for input, `len` for output); TIMEOUT's `data_len` not 16; input with `data_len` > 0 and `data` NULL |
| -EINVAL | CONNECT's data not exactly 120 bytes; SENDTO's under 120, SENDMSG's under 256; SENDTO's or RECVFROM's payload above `RATEV_MAX_DATAGRAM`, SENDMSG's or RECVMSG's above `RATEV_MAX_DATAGRAM_MSG` |
| -EINVAL | OPENAT's path or flags ([Files](#files)); SHUTDOWN's halves (`len` not 1, 2 or 3); POLL's events (`len` 0, or a bit that is not `RATEV_POLL_READ`, `WRITE` or `PEER_HUP`) |
| -EINVAL | SENDV's or SENDMSG_ZC's pieces: none, half a piece or more than 16 |
| -EINVAL | a reserved user ([§7](#7-users)): `UINT64_MAX` or tagged for any op |
| -EAFNOSUPPORT, -EINVAL | CONNECT's, SENDTO's or SENDMSG's address: a family that is no `RATEV_AF_*`, or NONE (SENDMSG: NONE is the connected peer); a Unix path longer than the OS takes |
| -EOPNOTSUPP, -EINVAL | SENDMSG's metadata: what the OS can't send, or out of range ([Datagram metadata](#datagram-metadata)) |
| -EINVAL | a reserved user ([§7](#7-users)): 0 or low 32 bits ≥ `RATEV_MAX_HELD` for an op with data |
| -ENOMEM | out of memory growing the held table |
| -EEXIST | an op with data already holds this user's slot ([§7](#7-users)) |
| -EBUSY | the queue is full: call `wait` (which submits), then push again |
| -ENOMEM | out of memory for the op's buffer |
| -ENOENT, -EBUSY, -EINVAL | a SENDV's or SENDMSG_ZC's piece ([Sent together](#sent-together)) |

A refused push changes nothing. The queue holds at least `entries` ops, counting a CLOSE as two; push gives -EBUSY only once that many are queued and not yet submitted. [uring]: the submission queue's size, `entries` rounded up to a power of two (four at least); a CLOSE needs two places, for a cancel and itself, and gives -EBUSY if it finds one; its other cancels go in as push submits the queue ([§10](#10-completion-and-cancel)). [kqueue]: exactly `entries`.

### `int ratev_driver_wait(int64_t driver, uint32_t min_complete)`

Owner only. Submits every queued op, then blocks until at least `min_complete` completions are ready to reap or a notify arrives. A notify counts as one of the `min_complete` but is never reaped, so with `min_complete` above 1 it ends the wait only alongside `min_complete - 1` others. `min_complete = 0` never blocks. A notify that arrives while no wait runs ends the next wait that may block (`min_complete` above 0, and `max_ns` not 0), whatever polls and reaps come before it: wakes are never lost, and several may coalesce into one (driver_test's `wakes_kept`).

Returns a count ≥ 0 or -`RATEV_E*`. The count's meaning is backend-specific ([uring]: ops handed to the kernel, the driver's own notify read included; [kqueue]: ops started); bindings use only its sign. Errors end the wait early and are harmless: reap what is ready and go on.

| Error | When |
|---|---|
| -EBADF | stale, made-up or foreign handle |
| -EINTR | a signal |
| -EBUSY, -EAGAIN | the OS is short of room for completions or resources ([uring]: `io_uring_enter`'s); reap, then wait again |

A wait may return with nothing to reap (a notify, a signal, or [uring] deferred work). Callers loop.

### `int ratev_driver_wait_min(int64_t driver, uint32_t min_complete, uint32_t min_usec, int64_t max_ns)`

Owner only (2.2). `wait`, gathering completions into fewer, larger batches: fewer wake-ups and context switches under load, and none of a busy-polling loop's CPU. Submits every queued op, then blocks until the first of:

| Ends the wait | When |
|---|---|
| `min_complete` ready | as `wait`: a notify counts as one |
| one ready, and `min_usec` past | at least one completion (or a notify) is ready and `min_usec` µs have passed since the wait began. So no completion, and no notify, waits more than `min_usec` past its arrival |
| `max_ns` past | `max_ns` ≥ 0 ns have passed since the wait began, whatever is ready ([iocp]: rounded up to a millisecond). It is no error |

`min_complete = 0` never blocks. `min_usec = 0` waits for all `min_complete`, as `wait` does: `wait(d, n)` is `wait_min(d, n, 0, -1)`. `max_ns` < 0 sets no bound; 0 never blocks. It may end sooner, as `wait` may (a signal, deferred work): the rows bound how long it holds what is ready, and the caller reaps and loops. Returns as `wait` does, with its errors.

- [uring]: one `io_uring_enter` with `IORING_ENTER_EXT_ARG` and an `io_uring_getevents_arg` of `min_wait_usec` (Linux 6.12, `IORING_FEAT_MIN_TIMEOUT`, checked at open) and `ts` for `max_ns`, whose -ETIME it turns into a count. The kernel applies `ts` only after `min_wait_usec`, so `min_usec` is cut to `max_ns`. Without `IORING_FEAT_MIN_TIMEOUT` a `min_usec` makes the wait end at the first completion. With `max_ns` 0 it asks for no completion, for which the kernel would set a timer and sleep (1190 → 86 ns a call). A TIMEOUT op that fires ends any wait, `wait`'s too: the kernel wakes every waiter on a timeout.
- [kqueue]: `kevent` (`kevent64` on macOS) in a loop, its timeout the time left to the row that comes first, on `ratev_clock_ns`, in nanoseconds.
- [iocp]: `GetQueuedCompletionStatusEx` in a loop, in milliseconds: a wait that would hold a ready completion less than a millisecond more ends at once; `max_ns` is waited out in full, rounded up to a millisecond.
- driver_test's `waits_min`: min reached, a ready one held at most `min_usec`, one alone with `min_complete` 8, `max_ns` with none, `max_ns` before `min_usec`, `max_ns` under a millisecond, `max_ns` 0, a notify, `min_complete` 0; its io_uring section: gathering past the first with `min_wait_usec`, and ending at the first without (a test hook). driver_fuzz calls it with any arguments, with bounds from below a millisecond to 19 ms, and checks that `max_ns` bounds it.

### `int ratev_driver_info(int64_t driver, struct ratev_info *info, size_t size)`

Owner only (2.8). Fills the caller's `struct ratev_info` ([§3](#3-types)), of `size` bytes, and returns how many it filled: 16 today, more when a later minor adds fields, and never more than `size`. A binding passes its own struct's size and trusts only the fields within what was filled, so either side may be the newer. -EBADF; -EINVAL for a `size` under 16 or a NULL `info`.

`idle_ns` is a load gauge: over an interval, its growth divided by the time passed is the share of it the owner had nothing to do. The driver's first `ratev_driver_info` starts it at 0; before that no wait reads a clock, so a driver that never asks pays nothing ([IO_URING.md](IO_URING.md#ratev_driver_poll-and-the-idle-clock) has the cost of one that does). It counts the OS call that a wait blocks in, from `ratev_clock_ns` before to after, and so the wake-up's own latency; not a call that can't block, nor one whose completions were ready. [uring] a wait that would block submits first, with an enter of its own, so that ops that complete as they are submitted count as work.

### `uint64_t ratev_clock_ns(void)`

Any thread (2.2). A monotonic clock, in nanoseconds from some fixed point: [uring], [kqueue] `CLOCK_MONOTONIC`, [iocp] `QueryPerformanceCounter`. For a runtime's own timers, measured on the clock its waits count on.

### `int ratev_driver_reap(int64_t driver, struct ratev_done *out, size_t cap)`

Owner only. `out` must be valid for `cap` entries (NULL is fine when `cap` is 0). Copies up to `cap` ready completions into `out` and returns how many (≤ `cap`, ≤ `INT32_MAX`), or -EBADF. Never blocks, and submits nothing but, [uring], a SEND_ZC sent again as a SEND, with what is queued. Never returns the driver's own notify completion. Completions come in no promised order.

### `int ratev_driver_poll(int64_t driver, struct ratev_done *out, size_t cap, uint32_t min_complete, uint32_t min_usec, int64_t max_ns)`

Owner only (2.8). `wait_min(driver, min_complete, min_usec, max_ns)`, then `reap(driver, out, cap)`: one call across the binding's FFI and one handle check, by the same code. A whole event loop is push, poll and take. `max_ns` 0 (or `min_complete` 0) asks "is anything ready?": it submits what is queued and never blocks. Every rule of both holds. The reap runs whatever the wait gave, so:

| Returns | When |
|---|---|
| n > 0 | n completions are in `out`, at most `cap`. An error the wait gave is not shown: it is harmless, and the next call meets it again if it lasts |
| 0 | nothing was reaped: a notify ended the wait, `max_ns` passed, nothing was asked for, `cap` is 0, or the wait ended early ([uring] deferred work). No way to tell which: loop |
| -EBADF | stale, made-up or foreign handle |
| -EINTR, -EBUSY, -EAGAIN | the wait's error, with nothing to reap. -EINTR: a signal came; call again. No notify is lost by it |

- **Notify.** A call that may block (`min_complete` above 0, and `max_ns` not 0) uses the pending notify up, as `wait` does, whether it returns completions, 0, or both came. So look at what your notifies are for (a mailbox, say) after every call that may block, not only after a 0. A call that can't block leaves the notify to the next that may.
- **`cap` below what is ready.** The rest stay ready, none is lost, and they count for the next call's `min_complete`. With `min_complete` above `cap` the call still waits for all `min_complete`: give a `cap` of at least that.
- driver_test's `poll_reaps`, `signalled`, and every row of `wakes_kept` and `gathers`, which run by `wait_min` and `reap` and again by this call.

### `int ratev_driver_take(int64_t driver, uint64_t user, uint8_t *out, size_t out_len)`

Owner only. `out` must be valid for `out_len` bytes, or NULL. Frees the held data of the op with data under exactly `user`, copying an output op's bytes into `out` first. Returns:

| Result | When |
|---|---|
| bytes copied | output op: `min(out_len, arrived)` ([§6](#6-memory-and-buffers)), so 0 for a failed or cancelled op; 0 when `out` is NULL |
| 0 | input op |
| -EBADF | stale, made-up or foreign handle |
| -ENOENT | no data held under exactly this `user` (an op without data, a NOP, a slot held by another generation, or already taken) |
| -EBUSY | the op's own completion wasn't reaped yet, or (SEND_ZC) the OS hasn't let go of its data: a later wait returns when it does; nothing changes |

### `int ratev_driver_take_msg(int64_t driver, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len)`

`take`, which also gives a RECVFROM's sender and flags: for a RECVFROM, RECV_DGRAM or SEND_ZC, if `msg_len` ≥ 128, it writes one `struct ratev_msg` to `msg` (all zero if the op failed or was cancelled; only a RECVFROM's names a sender); for a RECVMSG, if `msg_len` ≥ 256, one `struct ratev_dgram`. For any other op, or a shorter `msg_len`, `msg` is left alone. `take(d, u, out, n)` is `take_msg(d, u, out, n, NULL, 0)`. `msg` must be valid for `msg_len` bytes, or NULL; it is written only during the call, like `out`.

Taking is how data is freed. A binding takes after every reaped completion whose op had data, including failed and cancelled ones; `take` on a user that holds nothing is a cheap -ENOENT, so a binding may take after any completion it has no op for.

### Lent buffers: `ratev_buf_alloc`, `ratev_buf_free`, `ratev_driver_push_buf`, `ratev_driver_take_buf`

Owner only, all of them (`ratev_buf_return` excepted: any thread); the states are [§6's](#lent-buffers). Pointer arguments (`id`, `ptr`, `size`) must be valid or NULL; NULL gives -EINVAL.

| Call | Returns, in the order checked |
|---|---|
| `int ratev_buf_alloc(int64_t d, size_t len, uint64_t *id, uint8_t **ptr)` | 0; -EBADF; -EINVAL (`len` above `RATEV_MAX_DATA`, a NULL pointer); -ENOMEM |
| `int ratev_buf_free(int64_t d, uint64_t id)` | 0; -EBADF; -ENOENT (no lent buffer of this driver has `id`); -EBUSY (its op isn't reaped, or is a SEND_ZC the OS hasn't let go of) |
| `int ratev_buf_return(uint64_t id)` (2.4) | Any thread. -ENOENT (id 0); -EBADF (no driver has the id's slot); on the owner's thread, `ratev_buf_free`'s; elsewhere -ENOMEM, or 0 with the free to come ([Giving back](#giving-back-from-any-thread)) |
| `int ratev_driver_push_buf(int64_t d, const struct ratev_op *op, uint64_t id, size_t len)` | push's results, in push's order, with -EINVAL also for an opcode whose data isn't plain bytes; then -ENOENT (no such buffer; id 0); -EBUSY (an op has it); -EINVAL (`len` above its size); then push's -EBUSY (queue full) and -ENOMEM. An input op sends the buffer's first `len` bytes, an output op receives up to `len` into it; `op->len` is ignored |
| `int ratev_driver_push_buf_at(int64_t d, const struct ratev_op *op, uint64_t id, size_t at, size_t len)` (2.7) | push_buf's results, in its order, with -EINVAL for `at + len` above the buffer's size, and the op's bytes from `at` ([At an offset](#at-an-offset)). `push_buf(d, op, id, len)` is `push_buf_at(d, op, id, 0, len)` |
| `int ratev_driver_take_buf(int64_t d, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size)` | the bytes that arrived; -EBADF; -EINVAL (a NULL pointer); -ENOENT, -EBUSY as take; -EINVAL (data that isn't plain bytes); -ENOMEM (no room to lend). Writes `*id`, `*ptr`, `*size` only on success |
| `struct ratev_bytes ratev_buf_bytes(const struct ratev_lent *lent)` | `{lent->ptr, lent->size}`, or `{non-null, 0}` for none ([Leases](#leases)). Any thread; never fails |
| `int ratev_driver_take_buf_msg(int64_t d, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size, void *msg, size_t msg_len)` | take_buf's results; on success also writes `msg` as `take_msg` does. `take_buf(d, u, i, p, s)` is `take_buf_msg(d, u, i, p, s, NULL, 0)` |

### `int ratev_driver_notify(int64_t driver)`

Any thread. Ends the owner's current or next `wait` ([`wait`](#int-ratev_driver_waitint64_t-driver-uint32_t-min_complete)). Returns 0 on a live handle (also when a wake is already pending), or -EBADF once closed, stale or made up. Never blocks on the owner. [uring]: under the table lock, a MSG_RING into the driver's ring (`IORING_REGISTER_SEND_MSG_RING`, Linux 6.13): a CQE of the notify's user, result 0, that `reap` swallows. Notifies coalesce: one that finds such a CQE posted and not yet reaped posts none. A reap that takes one makes the next `wait` that may block not block, if the CQE came after the last such wait returned or a notify was skipped for it, so none is lost (`proof/genmc/wake.c`); the eventfd's read, below, likewise. A kernel that refuses MSG_RING gets the eventfd from then on: an 8-byte write, whose one read the driver keeps in the ring, re-armed by `wait` after each wake. `RATEV_URING_OFF=msg_ring` in the environment at open forces the eventfd ([IO_URING.md](IO_URING.md)). [kqueue]: `NOTE_TRIGGER` on the kqueue's `EVFILT_USER`, under the table lock.

### Socket helpers

Blocking setup, on any thread; no backend runs these asynchronously. `addr` is a `struct ratev_addr` of `addr_len` bytes ([§3](#3-types)); `ip` and `port` are host byte order. Sockets are close-on-exec and blocking, IPv6 ones `IPV6_V6ONLY` (an IPv4 peer needs an IPv4 socket, as Windows has it by default). Each returns an fd (≥ 0), 0, or -`RATEV_E*`: -EINVAL for an `addr_len` not 120, -EAFNOSUPPORT for a family that is no `RATEV_AF_*`, or that the OS lacks.

| Function | Does |
|---|---|
| `ratev_listen(addr, addr_len, backlog)` | A stream socket bound to `addr` and listening: TCP (`SO_REUSEADDR`, but on Windows), or Unix on a path, which must not exist (-EADDRINUSE). Port 0 picks one. |
| `ratev_listen_shared(addr, addr_len, backlog)` (2.6) | `ratev_listen` with `SO_REUSEPORT` set before the bind (FreeBSD: `SO_REUSEPORT_LB`), so several sockets listen on one TCP address and the kernel gives each connection to one of them, by a hash of its addresses (Linux 6.1 and later first prefers one whose `RATEV_OPT_INCOMING_CPU` is the CPU handling the connection). A plain `ratev_listen` on the same address then fails with -EADDRINUSE. -EOPNOTSUPP on macOS, whose `SO_REUSEPORT` doesn't balance, on Windows, and for a Unix address. |
| `ratev_socket(family)` | An unbound stream socket of the family, for CONNECT. |
| `ratev_bind_datagram(addr, addr_len)` | A datagram socket bound to `addr`: UDP, or Unix. A Unix address of length 0 binds nothing: the socket can send but not be answered. Windows has no Unix datagrams: -EAFNOSUPPORT. [iocp]: UDP sockets have `SIO_UDP_CONNRESET` off, so an ICMP port-unreachable doesn't fail the next receive of an unconnected socket, as on POSIX. |
| `ratev_connect_datagram(fd, addr, addr_len)` | Sets a datagram socket's peer at once (`connect(2)`, which sends nothing): SEND then goes there, and only its datagrams arrive. Returns 0. |
| `ratev_local_addr(fd, addr, addr_len)` | Writes the address `fd` is bound to, as a `struct ratev_addr`. Returns 0. |
| `ratev_tcp_listen(ip, port, backlog)`, `ratev_tcp_socket()` | IPv4 TCP shorthands for `ratev_listen` and `ratev_socket`. |
| `ratev_local_port(fd)` | The port `fd` is bound to. |
| `ratev_pin_thread(first, count)` (2.6) | Pins the calling thread to the CPUs of its affinity mask numbered `first` to `first + count - 1` in the mask's order (`count` 0: `first` to the last), and returns the first one's CPU number. -EINVAL if `first` is past the mask. Other threads keep their masks; a thread the caller starts later inherits the new one. -EOPNOTSUPP but on Linux. Not a socket helper, but blocking setup like them. |
| `ratev_close(fd)` | `close(2)`, but -EBADF for any live driver's fd ([§12](#12-the-drivers-fds)). Returns 0. A close that blocks (a socket's `SO_LINGER`) blocks the caller alone: on POSIX no other thread's call waits for it, `notify`'s included (driver_test's `lingers`), unless the process is out of fds or the file is on a filesystem whose every close flushes (NFS, FUSE); on Windows they do. |
| `ratev_set_option(fd, option, value)` (2.3) | `setsockopt` of a portable `enum ratev_option` to the int `value`, the IPv4 or the IPv6 option by the socket's family (`getsockname`): `RATEV_OPT_GRO` (`UDP_GRO`, Linux), `RATEV_OPT_RECV_TOS` (`IP_RECVTOS` / `IPV6_RECVTCLASS`), `RATEV_OPT_PKTINFO` (`IP_PKTINFO`, macOS `IP_RECVPKTINFO`, FreeBSD `IP_RECVDSTADDR` / `IPV6_RECVPKTINFO`), `RATEV_OPT_TOS` (`IP_TOS` / `IPV6_TCLASS`), `RATEV_OPT_RCVBUF`, `RATEV_OPT_SNDBUF`, `RATEV_OPT_INCOMING_CPU` (2.6, `SO_INCOMING_CPU`, Linux: a CPU number). Returns 0; -EINVAL for an unknown option; -EOPNOTSUPP where the OS has none ([Datagram metadata](#datagram-metadata); [iocp]: all but the buffer sizes); -ENOTSOCK; the OS's error (an option of another level, -ENOPROTOOPT; Linux gives -EOPNOTSUPP for any IP or UDP option on a Unix socket). |

## 10. Completion and cancel

- **Exactly once.** Every push that returned 0 gives exactly one completion while its driver stays open, carrying the op's user unchanged. No completion is ever invented: every reaped `user` names an op in flight (driver_fuzz's model).
- **When.** An op starts at the `wait` after its push. Its completion is reapable after a later (or the same) `wait` returns. An op that would block stays in flight until its fd is ready, it is cancelled, or the driver closes.
- **Order.** None promised, even among ops on one fd. A caller that needs order pushes the second op after reaping the first.
- **Cancel.** A CANCEL with `addr = u` targets one op of this driver with user `u`: the op with data under `u` if there is one, else the first in flight with user `u`. With several ops without data under `u`, [uring] it is the READABLE or POLL pushed last, one that completed and isn't reaped yet too (-ENOENT then): give them users of their own. An op with data counts until it is taken: once it completed, a CANCEL of `u` finds nothing, whatever else is in flight under `u`, so take first, or give the others users of their own. The CANCEL completes under its own user, with 0 (found; the target completes with -ECANCELED), -ENOENT (no such op in flight) or -EALREADY (the target is running and can't be stopped: it completes with its own result, soon). A target that finished before the cancel reached it completes with its own result and the cancel gives -ENOENT. [uring] a target blocked in a kernel worker (a CONNECT to a full Unix backlog) gives the CANCEL -EALREADY and still completes with -ECANCELED; one that reap would have sent again (a datagram that found no room, an interrupted op, a SEND_ZC) gives it -ENOENT and completes with -ECANCELED too. A target the driver keeps for itself ([§7](#7-users)) is no op's: -ENOENT. Both completions come; the order between them is not promised. A cancel reaches only the driver it is pushed on: A runtime that moves ops between threads sends each cancel to the driver that submitted the op.
- **Held data of a cancelled op** is taken like any other, after its completion.
- **Cut off by CLOSE.** A CLOSE of this driver cuts off the ops in flight on its fd: each completes with -ECANCELED, or with its own result if it finished before the cut (an op already complete keeps its one completion). Every backend: [uring] keeps a list of the ops with data and the polls by fd number, and queues a cancel of each, by its user, ahead of the close, hard-linked so the close runs after them whatever they find, and drops the cancels' own completions (user 0 tagged, which no op holds data under); if they don't fit in the queue, push submits it (an ACCEPT, SHUTDOWN, FSYNC or FTRUNCATE isn't cancelled: it never waits for a peer, and gives its own result); [kqueue] drops the fd's filters at `close` and completes the fd's lists; [iocp] cancels this driver's ops on the fd (`CancelIoEx`: a duplicate of the handle would keep them going), then `closesocket` or `CloseHandle`, which abort what is left, each op with an error of its own, which `iocp.c` reports as -ECANCELED. **Ops pushed on a dup of the fd are not cut off** (3.0): they go on until they complete or are cancelled, though the number they were not pushed on is closed; the dup keeps the file open for them (driver_test's `close_spares_dup`). [iocp] differs: Windows' own `closesocket` ends a RECV pending on another handle of the socket, -ECANCELED, which the driver can't keep from happening; READABLE and POLL there do go on. Two [uring] exceptions, where one cancel by the fd's file takes the place of the list and reaches a dup's ops too: an fd at or above 2^20, and a queue without room that the kernel refuses to take. A CLOSE that fails with -EBADF closed nothing and cuts nothing off ([uring]: except ops pushed on the number while it was open, after a bare `close(2)`, and those on an io_uring fd not the driver's, which `IORING_OP_CLOSE` refuses after the cancels ran); after another error the fd is closed all the same (Linux, macOS, FreeBSD) and its ops are cut off. An op pushed after the CLOSE, on the number it closes, is the caller's mistake: it gives -EBADF, but [uring] one submitted by the same `wait` may still find the old file, and is then not cut off. An fd closed any other way (`ratev_close`, another driver's CLOSE, `close(2)`) cuts nothing: its ops run on ([uring], [iocp] on the open file) or wait ([kqueue], [epoll]) until cancelled, and there a new file on the number may wake them. Some ops don't run on: a [uring] op that must be sent again (a SEND_ZC as a SEND, an interrupted op, a datagram that found no room: [§8](#8-opcodes-and-their-data)) is refused, -ECANCELED, once `ratev_close` or any driver's CLOSE closed its number; after a bare `close(2)`, which the driver can't see, its bytes would go to whatever file has the number. So close an fd after its ops completed, or by a CLOSE on their driver. driver_test's `close_cuts_off`.
- [kqueue]: the backend keeps the in-flight list itself; a cancel finds the target there, takes it off its fd's list or deletes its timer, and posts both completions at once (-ECANCELED and 0). Nothing is ever "running" in kqueue, so -EALREADY doesn't occur. [iocp]: `CancelIoEx` makes the target complete with `ERROR_OPERATION_ABORTED`, reported as -ECANCELED. The CANCEL completes when its target does: 0 if the target was cancelled, -EALREADY if it finished with its own result anyway, and -ENOENT at once if `CancelIoEx` found nothing to cancel (the target's completion is on its way). A TIMEOUT is cancelled at once.

## 11. Close

`ratev_driver_close`:

1. Retires the handle: from now on every call on it, `notify` included, gives -EBADF, and its slot may be reopened under a new generation.
2. Unmarks the driver's fds in the bitmap and closes them.
3. Abandons every op: queued ones never start, and in-flight ones are cancelled by the OS. No completion of them is ever delivered.
4. Frees the driver's own memory and the held data of ops reaped and not taken (no OS has those bytes, and no caller a valid pointer to them, a lent one's included), but **leaks the held data of every op still in flight**: the OS may still read or write it after the close returns, so freeing it would be a use-after-free. [uring] A SEND_ZC reaped but still waiting for its notification counts as in flight. LENT buffers are left allocated ([§6](#lent-buffers)). driver_test's `drains`, "close frees reaped data", under LeakSanitizer. [uring]: closing the ring fd cancels its requests asynchronously; the kernel lets go of the buffers at some later point that userspace can't observe. A caller that wants no leak calls `ratev_driver_drain` first (below).

[kqueue]: a readiness backend has done no syscall into a held buffer while the op waits, so it may free held data at close. It may, not must: a binding can't tell. `kqueue.c` leaks it as io_uring does, since `common.c`'s close is every backend's. [iocp]: closing a port does not cancel overlapped I/O, and the ops are on the shared port anyway ([IOCP](#iocp)). Close calls `CancelIoEx` on every op in flight and leaves its record, `OVERLAPPED` and buffer to the router thread, which frees them when the op's completion comes; so `iocp.c` frees in-flight held data once the OS lets go of it, leaks the held data of ops that were queued and not started, and frees that of ops completed and not taken, as `common.c`'s close does for every backend.

### `int ratev_driver_drain(int64_t driver, int32_t timeout_ms)`

Owner only (2.1). Makes the following `close` leak nothing, for a process that opens and closes drivers for as long as it runs (libuv's `uv_close` gives the same guarantee):

1. Pushes one CANCEL for every op with data the OS still has (user 0; its completion is dropped like the rest).
2. Waits, reaps and takes until no data is held: every op with data has completed, and the OS let go of its data ([uring] a SEND_ZC's notification included). Every completion reaped meanwhile, of any op, is dropped, and every op's data taken: a lent buffer is LENT again ([§6](#lent-buffers)).
3. The deadline is a TIMEOUT of drain's own, keyed by a held slot no op holds data under, cancelled and taken before drain returns 0.

| Result | When |
|---|---|
| 0 | nothing is held: `close` now frees every byte the driver has but LENT buffers, which stay the caller's |
| -ETIME | `timeout_ms` (≥ 0) passed first; what is still held stays held, and close leaks it as above. Call again to go on |
| -EBADF | stale, made-up or foreign handle |
| -ENOMEM | out of memory for a cancel or for drain's own TIMEOUT. A refused TIMEOUT ends drain at once with its error, rather than wait with no deadline; what is held stays held |

`timeout_ms` < 0 waits as long as the OS takes: an op no cancel stops (a file read on [uring], already running) still ends. Ops without data are neither cancelled nor waited for: they hold no driver memory, and `close` abandons them as before. Call it after the last push: an op pushed by another path meanwhile isn't cancelled. driver_test's `drains`: ops pending, an idle driver, a timeout (with a test hook that turns the cancels off), a refused TIMEOUT (a test hook).

## 12. The driver's fds

A driver opens fds for itself ([uring]: the ring and a notify eventfd). Ops on them would break `wait` or `notify`, or let `notify` write into whatever socket reuses a closed number (c2ba72e, 5216a84). So:

- A process-wide bitmap marks every live driver's fds, one bit per fd number below 2^20 (the Linux default `nr_open`). `open` and `close` set and clear the bits together with making and closing the fds, under the table lock.
- `push` gives -EBADF for any op on the pushing driver's own fds (checked without the lock), and for a CLOSE on any live driver's fds (without it too).
- `ratev_close` gives -EBADF for any live driver's fds, and no driver opens on that number or closes it between the check and the close. Closes on several threads run side by side, and one that blocks (a socket's SO_LINGER, a terminal's output) holds up no other close, notify, or open or close of a driver ([NERFS.md](NERFS.md) #10; driver_test's `lingers` and `closes_race_drivers`; `proof/genmc/closes.c`). [iocp] closes run one at a time, under the lock.
- A CLOSE is checked again as `wait` starts it, the same way, on [epoll], [kqueue] and [iocp]: a driver opened since the push may have the number, if the caller closed it meanwhile. [uring] the kernel closes it at that `wait` with only push's check behind it. So closing a number twice, by a queued CLOSE and another way, may there close a driver's fd that took it in between, as it may close any other file of the process's: close each fd once (driver_test's `late_close`).
- Other ops on another driver's fds are allowed: reading another driver's eventfd steals a wake at worst.
- `open` gives -EMFILE if its fds would land at or above 2^20.
- A driver's own fds are close-on-exec.

Bindings close every fd the driver may have seen through `ratev_close` or a pushed CLOSE, never `close(2)` directly, nor by a `dup2` over it: [epoll] would take the number's next file for the old one, and a receive on it may wait forever ([epoll](#epoll)).

[kqueue]: the kqueue is the driver's only fd (notify is `EVFILT_USER`), and goes in the bitmap. [iocp]: fds are handle values ([IOCP](#iocp)), so the bitmap holds them too. A driver's fds are its own port and the shared port; the shared port and the AFD device, which belong to no one driver, are marked for good (`keep_driver_fd`), so CLOSE and `ratev_close` refuse them while the process lives. Ports are not inherited. [epoll]: the epoll fd and a notify eventfd, both in the bitmap and close-on-exec, as io_uring's ring and eventfd.

## 13. Conformance

- `driver_test.c` is the contract as tests. Everything above its `io_uring only` section must pass on every backend; that section runs only on Linux and checks the io_uring backend's own choices (queue rounding, wait's count), and the `IOCP only` section runs only on Windows, through the test hooks (the router's life, failed reposts). `make test` builds it from the sources with `-DRATEV_TEST_HOOKS`.
- `driver_fuzz.c` drives random call sequences with a model of this contract: completions name only ops in flight; take frees only reaped data and never refuses data whose every op completed; every op completes once the rest are cancelled; the driver's fds are refused; notify always wakes; a socket nobody sends to gets nothing, whatever its number's last socket had in flight. Run it under ASan and UBSan with leak checks off (close leaks by design).
- Both build with the `Makefile` (`make test`, `make fuzz`) and with Bazel (`//:driver_test`). CI (`.github/workflows/ci.yml`) runs both on Linux (io_uring, and epoll forced with `RATEV_BACKEND=epoll`), macOS and FreeBSD (kqueue), and Windows (IOCP). On epoll the `io_uring only` section skips itself.
- Both are C with pthreads; `test_os.h` gives their fixtures per OS. On POSIX: `pipe`, `socketpair`, `/dev/null`, `fcntl`. On Windows: an overlapped named pipe, a loopback TCP pair, `NUL`, and reads and writes that never block (overlapped, cancelled if they would wait); fds a driver opened are found among handle values, which step by 4. driver_fuzz opens and closes one driver before it starts, so the process-wide fds a backend makes at its first open (IOCP's shared port) aren't counted as a driver's own.

## 14. Writing a backend

1. Add `iocp.c` (or another) implementing the seven hooks at the bottom of `common.h`: `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`, `backend_wait`, `backend_reap`. `common.c` gives the rest: open, close, notify, push, wait, reap, poll, info and take over the handle table with generations and owner threads, the fd bitmap, the held table keyed by the low 32 bits with the reserved users, and the size-class buffers. They are the contract's memory and thread rules; only the OS code differs. `version.c` gives `ratev_driver_version`, and `posix.c` errors, `ratev_close` and the socket helpers to a POSIX backend.
2. Begin the backend's `struct ratev_driver` with `struct shared`. Its reap calls `reaped` for each op with data's own completion, which lets take free its bytes.
3. Select it by OS: the `select` in `BUILD.bazel` and the `BACKEND_*` line in the `Makefile` already name the files.
4. Make `driver_test` and `driver_fuzz` pass unchanged, then enable the backend's CI job.

### kqueue

`kqueue.c`, on macOS and FreeBSD, emulates completions on a readiness API:

- `push` appends the op to the driver's queue (exactly `entries` long). `wait` starts each queued op in push order: NOP, CLOSE, ACCEPT and CANCEL run at once; an I/O op tries its syscall at once, into or from the held buffer; TIMEOUT adds an `EVFILT_TIMER` (`NOTE_NSECONDS`, one-shot). An op whose try would block (`EAGAIN`; `EINPROGRESS` for CONNECT) and every READABLE or POLL not ready yet joins its fd's list for `EVFILT_READ` or `EVFILT_WRITE`. Then `wait` calls `kevent` (`kevent64` on macOS) with the changes, blocking until `min_complete` completions are ready (counting a notify, `EVFILT_USER`), and on each event tries the list's ops again. `reap` hands out the completions.
- Two ops waiting on one fd and filter share one knote, since kqueue keys filters by ident and filter: the backend keeps a list per fd and filter, in push order, and arms the filter `EV_ONESHOT` whenever the list is not empty. If it fires and none of the ops it tells of can go on, each tries again after a pause ([NERFS.md](NERFS.md) #33). Every READABLE on the list completes when it fires, so cancelling one waiter never strands another. POLLs have a third list, since one may wait on both filters: it arms the filters its masks need, and each filter that fires completes every POLL that asks for what it says. EVFILT_READ gives READ, and at `EV_EOF` PEER_HUP and HUP too (so HUP comes with a half-close, where Linux gives it only once both halves are shut); EVFILT_WRITE gives WRITE, and HUP at `EV_EOF`; `fflags` gives ERROR. A POLL for PEER_HUP alone arms EVFILT_READ with a low-water mark no buffer reaches (`NOTE_LOWAT`), so bytes don't wake it; macOS cuts the mark to the buffer's size, so there a receive buffer left completely full does, and the POLL looks again after pauses until it is read.
- **Blocking fds.** RECV and SEND take `MSG_DONTWAIT`, so a blocking socket stays blocking; but macOS ignores the flag on a send, so every send there sets `O_NONBLOCK` on the socket and leaves it set. READ and WRITE have no per-call flag: they set `O_NONBLOCK` on the fd, which changes the open file for every holder. ACCEPT sets it on the listener. CONNECT sets it for the `connect` call alone and restores the caller's flags.
- **Regular files** (the review's question): kqueue can't wait for a file, and reports one at end of file never readable. READ and WRITE on a file do the `pread`/`pwrite` synchronously at the `wait` that starts them, which never sees `EAGAIN`, and complete at once: a slow disk blocks the owner thread for that call. READABLE and POLL on a file or directory complete at once (`fstat` as the op starts), as on Linux; EVFILT_READ would never fire at end of file. OPENAT, FSYNC, STATX and FTRUNCATE (2.5) are the blocking call at that `wait` too ([Files](#files)).
- **Offsets.** `offset` other than -1 is `pread`/`pwrite`; on a pipe or socket, which has no position, the op falls back to `read`/`write`, as io_uring ignores the offset there.
- **CLOSE** of an fd with ops waiting on it completes them with -ECANCELED ([§10](#10-completion-and-cancel)): kqueue drops the fd's filters at `close`, so they would wait forever or run on whatever file reuses the number. An fd closed any other way (`ratev_close`, another driver's CLOSE, `close(2)`) leaves its ops waiting until cancelled, and a reused number may wake them: close an fd only after its ops completed.
- **Reused numbers.** A list that goes from empty to not empty registers its filter again (`EV_ADD`, which re-arms a live knote), whatever it was before: a cancel that empties a list leaves its one-shot filter armed, and if the fd is then closed the knote goes with it, so a new file on the number would otherwise never be armed (driver_test's `reused_fd`).
- **fds at or above 2^20** can't wait (the lists are indexed by fd, as the bitmap is): an op that would wait on one completes with -EBADF.
- **CANCEL** finds an op with data through its held slot at once; one without data by a scan of the driver's ops in flight.
- macOS has no `MSG_NOSIGNAL`: SEND and SENDTO set `SO_NOSIGPIPE` on the socket first, a syscall per op. A socket already shut down both ways refuses it, and the op gives -EPIPE without a send. FreeBSD uses `MSG_NOSIGNAL`.
- **SENDTO, RECVFROM, RECV_DGRAM, SENDMSG, RECVMSG** are `sendmsg`/`recvmsg` on a `msghdr` built on the stack at each try (SENDMSG's and RECVMSG's with the head's control messages; no GSO or GRO on the BSDs), naming the head's `sockaddr` and the payload after it (RECV_DGRAM: no name, no head); a RECVFROM writes its sender's length into the head as it completes, and either keeps `MSG_TRUNC` with the op for reap. The BSDs give -EISCONN for SENDTO on a connected socket.
- ACCEPT gives a blocking, close-on-exec fd: `accept` then `fcntl(FD_CLOEXEC)` (macOS has no `accept4`), and clears `O_NONBLOCK`, which a BSD `accept` inherits from the listener.
- FreeBSD's `<errno.h>` has no `ETIME`: a fired TIMEOUT gives -`RATEV_ETIME` all the same. Native errors map to `RATEV_E*` by `posix.c`'s table.
- A wake that a `wait` with `min_complete` 0 sees is kept, and ends the next wait that would block.

### epoll

`epoll.c`, on Linux when io_uring is refused or `RATEV_BACKEND=epoll` ([Linux backend](#int64_t-ratev_driver_openuint32_t-entries)), is the kqueue model on epoll; where nothing below says otherwise it does what [kqueue](#kqueue) does (push order, blocking fds, regular files, offsets, CANCEL, fds at or above 2^20, a kept wake).

- **One ABI, chosen at run time.** `uring.c` and `epoll.c` are both in the Linux library; `uring.c` names its hooks `uring_*` and `epoll.c` ends with the table that dispatches `backend_*` to the chosen one. One binary then runs in a container that blocks io_uring, and the same proved runtime runs on either for comparison. A compile-time choice would need two builds of every program and could not fall back.
- **Arming.** Each fd has a list of readers, one of writers and one of POLLs, oldest first. The first op to wait registers the fd, edge-triggered (`EPOLLET`), for `EPOLLIN`, `EPOLLOUT`, `EPOLLRDHUP` or several, as its lists need, and it stays registered as ops come and go: a RECV, READ or other receive that waits on it again costs no `epoll_ctl`. That is safe because an op joins a list only after its own try would block, whatever arrives after that is a new edge, and an event tries its list's ops until one would block. A short read is never taken for an empty socket (TCP's urgent mark, kernel TLS and a Unix socket's credentials all cut one short). A write, a READABLE or a POLL that waits does arm again (`EPOLL_CTL_MOD`), which reports what is so already: a poll didn't look, and an fd may be `EPOLLOUT` and refuse a write all the same; such a write pauses ([NERFS.md](NERFS.md) #33). `EPOLLERR` and `EPOLLHUP` wake every list. An fd that fires for nobody 8 times since an op last waited is made quiet: registered for less, or not at all, until one does. An fd with an unread error queue (`IP_RECVERR`, `MSG_ZEROCOPY`), `EPOLLERR` for good, fires only when something new comes. driver_test's `comes_and_goes`, `error_then_datagrams`, `left_behind`, `quiet_waits`.
- **Reused numbers.** The library counts its closes of each fd number (`ratev_close`, and every driver's CLOSE). An op that waits on a number closed since it was registered registers it again (`MOD`, and `ADD` if the registration went with the file: `ENOENT`), so a new file on the number is never left unarmed (driver_test's `reused_fd`, `comes_and_goes`). **A `close(2)` or a `dup2` over the number is not counted, and a receive on its next file may then wait forever**: hence [§12](#12-the-drivers-fds)'s rule. epoll keeps a closed file's registration while a dup or a forked child has the file, and it fires on, once per arrival, after the number names another: each arm gives its key a new generation, and an event of an older one is ignored (driver_test's `stale_file`); it costs a wake each, so don't leave dups of busy sockets behind.
- **CLOSE** completes the fd's waiting ops with -ECANCELED, and forgets its registration.
- **fds epoll refuses** (`EPERM`: regular files, directories) are always ready: their ops are tried as if the fd fired, so a READABLE on a file gives POLLIN, as io_uring's poll does. An op that would still block there fails with the error, and a POLL for PEER_HUP alone with -EINVAL, as on io_uring.
- **TIMEOUT** is a deadline on `ratev_clock_ns` in an unordered list, scanned each round of `wait` (a runtime that keeps its own timers uses wait_min's `max_ns` instead); the earliest bounds `epoll_pwait2`, in nanoseconds. A kernel before 5.11 or a filter without it gets `epoll_wait`, in milliseconds rounded up.
- **notify** writes the eventfd, which is in the epoll set level-triggered; the wait that sees it reads it back to zero.
- **ACCEPT** sets `O_NONBLOCK` on the listener and calls `accept4(SOCK_CLOEXEC)`: the new fd is blocking, as Linux's accept never inherits the flag.
- **CONNECT**: `EINPROGRESS` waits for writable, then `SO_ERROR`. A Unix listener's full backlog gives `EAGAIN` and leaves the socket unconnected and writable at once, so the CONNECT tries again after a pause ([NERFS.md](NERFS.md) #33), on the deadline list, until it connects or fails (io_uring blocks a kernel worker instead); a CLOSE cuts it off too.
- **SEND, SENDTO** take `MSG_DONTWAIT | MSG_NOSIGNAL`; **SEND_ZC** is a SEND, and `take_msg` flags every one `RATEV_MSG_COPIED` (`MSG_ZEROCOPY`'s notifications come on the error queue, which nothing here waits on).
- **RECVFROM, RECV_DGRAM, RECVMSG** are `recvmsg` as on kqueue; `MSG_TRUNC` in the reply flags the op.
- **Datagram batches** (2.3): neighbouring datagram ops on one fd and side go to the kernel together, up to 64: consecutive queued sends (SENDTO, SENDMSG) in one `sendmmsg` as `wait` starts them, and receives (RECVFROM, RECV_DGRAM, RECVMSG) in one `recvmmsg`, as `wait` starts them and again from the fd's list of readers when it fires. Of the ops a call didn't reach, the first gets its error if the call moved none, or else a send is tried alone, to give the error that stopped it; the rest wait. Each op still completes alone, with its own result. driver_test's `datagram_meta` pushes four receives before four sends, so both paths run.
- `open` takes `entries` 1 to 32768, as io_uring; the queue is exactly `entries` long and `wait` returns the number of ops it started (the io_uring section's rounding and counts don't apply).

### IOCP

`iocp.c`, on Windows (mingw-w64: MSYS2's clang or gcc; it uses GNU C builtins, so not MSVC's `cl`):

- **One port for the process.** Windows binds a handle to one completion port for life (`CreateIoCompletionPort`), and a work-stealing runtime (ratio, say) uses an fd on whichever worker polls it, so a socket meets several drivers. Per-driver ports with "a socket stays with the driver of its first op" would break work stealing; `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` doesn't lift the binding; `ProcessSocketNotifications` (Windows 11 and Server 2022 on) is readiness, not completion, and re-registering moves a socket between ports at a cost per move; the IoRing API (Windows 11 22H2 on) does file reads and writes, not sockets. So every handle an op touches is bound to one shared port (an already-bound handle gives `ERROR_INVALID_PARAMETER`, taken as bound here), each op's record names its driver, and a router thread dequeues the shared port and reposts each completion to its driver's own port. A driver waits only on its own port, which also takes notify (`PostQueuedCompletionStatus`, one packet at a time: notifies coalesce). The cost is a hop per completion: a repost and a second dequeue, and the table lock per batch of up to 64 ([NERFS.md](NERFS.md) #19).
- **The router's life.** It runs while any driver is open: the last close posts it a stop, and it exits unless a driver opened since; the next open starts a new one. Its decisions are under the table lock, with the open and close that count drivers. It holds the module it runs in (`GetModuleHandleEx`) and exits through `FreeLibraryAndExitThread`, so a DLL unloaded once its drivers closed never runs code that is gone. The shared port stays: every handle bound to it is bound for life. Completions of closed drivers' ops that arrive while no router runs wait in the port for the next. A packet that names no driver entry (a caller's own I/O on a bound handle, against the rule below) is left alone.
- **A failed repost** (the driver's port out of memory) loses nothing and frees nothing still linked: the record stays in its driver's list of ops in flight and goes on the driver's pending stack, which `wait` drains after each dequeue; the router then tries to post a wake. Test builds (`-DRATEV_TEST_HOOKS`, `make test`) can make reposts fail (`ratev_test_failed_reposts`) and see the router's thread id (`ratev_test_router`), for driver_test's IOCP section.
- **fds** are `HANDLE` or `SOCKET` values as `int32_t`. Windows keeps handles in 32 bits (sign-extended, so 32- and 64-bit processes can share them) and makes them multiples of 4: an fd below 0 or not a multiple of 4 names nothing and gives -EBADF. The socket helpers give `SOCKET`s; ACCEPT's result is one. A handle given to an op must be overlapped (sockets are; files and pipes need `FILE_FLAG_OVERLAPPED`): READ, WRITE and READABLE on a synchronous handle give -EINVAL, since they would block the owner. The caller must not bind a handle to its own port, nor issue overlapped I/O on it without the low bit of `hEvent` set, or its completions would reach the driver's port.
- **Starting ops.** `wait` starts each queued op in push order. NOP, CLOSE, ACCEPT and CANCEL complete at once. READ and WRITE are `NtReadFile`/`NtWriteFile` (not `ReadFile`, which hides the status): a call that fails with an NT error queues no packet and completes at once; any other status, warnings included, completes through the port. Winsock calls queue none on an immediate failure either. A pipe whose writer closed reads as end of file (0), and READABLE sees it as an end (READ).
- **Offsets.** Pipes and sockets ignore the offset. An overlapped file has no current position, so -1 can't mean it: a WRITE at -1 appends (`FILE_WRITE_TO_END_OF_FILE`), a READ at -1 fails with -EINVAL. Give files explicit offsets.
- **ACCEPT** makes the listener non-blocking (`FIONBIO`) and calls `accept`: -EAGAIN when none waits. The new socket is made blocking and not inherited. `AcceptEx` would wait, which ACCEPT never does.
- **READABLE** on a socket is `IOCTL_AFD_POLL` on an AFD device the backend opens once (`\Device\Afd\Ratev`), as wepoll, mio and libuv do, for data, a connection, a hang-up or a reset; several READABLEs on one listener all complete. Each poll names a duplicate of the socket made for it (`DuplicateHandle`, closed with the poll): of several polls pending on one handle, AFD completes the first with the others' events and never completes the others (driver_test's `polls_together`; Trio met the same). So a socket closed while a poll waits, but by this driver's CLOSE, stays open until that poll ends, as on io_uring. POLL is the same request with the events its mask asks for (`AFD_EVENTS`): READ is data, a connection or the peer's end, WRITE is `AFD_POLL_SEND`, PEER_HUP is `AFD_POLL_DISCONNECT`; a reset or a failed connect ends any of them, with ERROR and HUP. On another handle READABLE, and a POLL for READ alone, is a zero-byte read, which completes with READ when data arrives; any other mask there gives -EOPNOTSUPP, as Windows has no way to ask. A poll ended only by the socket's local close gives -ECANCELED, as any op a CLOSE cuts off ([§10](#10-completion-and-cancel)).
- **CONNECT** binds the socket to the family's any-address if it isn't bound (ConnectEx needs that), then `ConnectEx`, then `SO_UPDATE_CONNECT_CONTEXT`. ConnectEx is TCP's: a Unix socket's CONNECT is a `connect` with the socket non-blocking for the call, then, if it would block, an `IOCTL_AFD_POLL` for `AFD_POLL_SEND` (connected) or `AFD_POLL_CONNECT_FAIL` (the socket's `SO_ERROR`), as mio connects. The socket is left blocking, as `ratev_socket` makes it, so later overlapped ops run as on any socket; the worker never waits in `connect`. driver_test's `pending_connect` connects to a full listener that doesn't accept yet, and a TIMEOUT pushed after it completes meanwhile, on every backend; a Unix address on a socket of another family gives -EAFNOSUPPORT at once, as on Linux, and leaves its mode alone.
- **Unix sockets**: stream only (Windows 10 1803 on, `afunix.h`). `ratev_bind_datagram` on a Unix address gives -EAFNOSUPPORT. ACCEPT, READABLE, POLL, RECV and SEND work on Unix streams as on TCP.
- **SENDMSG, RECVMSG** (2.3) are SENDTO and RECVFROM: no control messages, so push refuses GSO, a `tos`, a `local` or an `ifindex` with -EOPNOTSUPP, a RECVMSG's `ratev_dgram` names the sender, the truncation and nothing else, and `ratev_set_option` sets only the buffer sizes. `WSASendMsg` and `WSARecvMsg` with `IP_PKTINFO`, `IP_ECN` and `UDP_SEND_MSG_SIZE` / `UDP_RECV_MAX_COALESCED_SIZE` would lift this; not yet done.
- **SENDTO, RECVFROM** are `WSASendTo`/`WSARecvFrom`, overlapped, on the head's `sockaddr` and its length, which stay put until the packet comes. A datagram longer than the buffer completes with NT's warning `STATUS_BUFFER_OVERFLOW` (Winsock's `WSAEMSGSIZE`), its head received: RECVFROM gives the count and `RATEV_MSG_TRUNC`; RECV_DGRAM, a plain `WSARecv`, the same with no sender. A warning's packet comes even when the call fails at once with it, so an immediate `WSAEMSGSIZE` counts as started, as any warning does for `NtReadFile`, on every receive: a RECV on a datagram socket is cut silently, as elsewhere.
- **TIMEOUT** is a deadline on `QueryPerformanceCounter` in a per-driver list; `wait` fires the due ones and sleeps at most until the next. Waits are in milliseconds, rounded up.
- **SEND** never raises a signal (Windows has none); a reset or shut-down peer gives -ECONNRESET or -EPIPE.
- `ratev_tcp_listen` sets no `SO_REUSEADDR`: on Windows it lets another socket take the port, and Windows binds over `TIME_WAIT` without it.
- Results are NTSTATUS (through `RtlNtStatusToDosError`), Win32 or WSA errors, mapped by `iocp.c`'s table to `RATEV_E*` ([Errors](#errors)): `ERROR_NETNAME_DELETED` (a reset) to -ECONNRESET, `ERROR_OPERATION_ABORTED` to -ECANCELED, and so on.
- The table lock is an SRW lock on Windows (`common.c`): winpthreads' mutex makes a handle when first contended, which the tests would take for a driver's fd.

### Errors

`ratev.h` defines every error as a `RATEV_E*` constant, in one table, `RATEV_ERRORS`. The values are Linux's (asm-generic) numbers, fixed for every OS: EAGAIN is `RATEV_EAGAIN` = 11 on macOS too, where the native EAGAIN is 35, and FreeBSD, which has no ETIME, still gives `RATEV_ETIME` = 62. Results and errors are always negated: -`RATEV_EBADF`.

- A backend translates every native error it returns, its own and the OS's in op results (a RECV's reset connection is -`RATEV_ECONNRESET` everywhere). A native error with no row in the table becomes -`RATEV_EIO`.
- [uring]: the identity. `uring.c` checks at compile time that each value equals Linux's `<errno.h>`, so kernel results pass through as they are. It does not narrow them: a Linux error outside the table (say -EFAULT) may reach a binding, which treats any unknown negative result as `RATEV_EIO`. On a Linux port whose numbers differ (alpha, MIPS, SPARC, PA-RISC), the check fails the build until the backend translates.
- Adding a row is a minor version; a value never changes.

The set, by who gives it:

| Error | Value | Given by |
|---|---|---|
| `RATEV_EPERM` | 1 | open (the OS forbids the backend). A binding may reuse it for its own refusals (ratio's "submitted off a worker") |
| `RATEV_ENOENT` | 2 | take (no data held); CANCEL's result (no such op) |
| `RATEV_EINTR` | 4 | wait (a signal); a CLOSE, and [uring] FSYNC and FTRUNCATE ([§8](#8-opcodes-and-their-data), "Interrupted ops") |
| `RATEV_EIO` | 5 | any op result or call, for a native error with no row here |
| `RATEV_EBADF` | 9 | every driver call on a bad handle; push on a driver's fd; ops on a bad fd; ratev_close |
| `RATEV_EAGAIN` | 11 | ACCEPT with no connection waiting; wait (OS short of resources); other ops that would block on a non-blocking fd |
| `RATEV_ENOMEM` | 12 | open, push; any op the OS runs out of memory for |
| `RATEV_EBUSY` | 16 | push (queue full), take (not reaped yet), wait (completion queue full) |
| `RATEV_EEXIST` | 17 | push (the user's slot holds data) |
| `RATEV_EINVAL` | 22 | open (entries), push (opcode, sizes, reserved users); ops with bad arguments |
| `RATEV_EMFILE` | 24 | open (1024 drivers, fds at or above 2^20, out of fds); ACCEPT, socket helpers |
| `RATEV_ENOSYS` | 38 | open (no usable backend) |
| `RATEV_ETIME` | 62 | TIMEOUT, when it fires |
| `RATEV_EALREADY` | 114 | CANCEL's result (the target is running) |
| `RATEV_ECANCELED` | 125 | any op's result, once cancelled |
| `RATEV_EACCES`, `RATEV_EISDIR`, `RATEV_ENFILE`, `RATEV_EFBIG`, `RATEV_ENOSPC`, `RATEV_ESPIPE`, `RATEV_EROFS` | 13, 21, 23, 27, 28, 29, 30 | READ, WRITE, CLOSE and file op results, socket helpers |
| `RATEV_ENOTDIR`, `RATEV_ENAMETOOLONG`, `RATEV_ELOOP` | 20, 36, 40 | OPENAT's result (2.5) |
| `RATEV_EPIPE` | 32 | SEND, WRITE on a closed peer or pipe |
| `RATEV_EAFNOSUPPORT` | 97 | push (an address whose family is no `RATEV_AF_*`); socket helpers (that, or a family the OS lacks: Unix datagrams on Windows) |
| `RATEV_EDESTADDRREQ` | 89 | SENDMSG to family NONE on a socket with no peer (Linux, Windows); 2.3 |
| `RATEV_ENOPROTOOPT` | 92 | `ratev_set_option` (an option the socket's protocol lacks); 2.3 |
| `RATEV_ENOTSOCK`, `RATEV_EMSGSIZE`, `RATEV_EOPNOTSUPP`, `RATEV_EADDRINUSE`, `RATEV_EADDRNOTAVAIL`, `RATEV_ENETDOWN`, `RATEV_ENETUNREACH`, `RATEV_ECONNABORTED`, `RATEV_ECONNRESET`, `RATEV_ENOBUFS`, `RATEV_EISCONN`, `RATEV_ENOTCONN`, `RATEV_ETIMEDOUT`, `RATEV_ECONNREFUSED`, `RATEV_EHOSTUNREACH`, `RATEV_EINPROGRESS` | 88, 90, 95, 98 to 101, 103 to 107, 110, 111, 113, 115 | socket op results (ACCEPT, CONNECT, RECV, SEND, SENDTO, RECVFROM, RECV_DGRAM, SEND_ZC, READABLE, SENDMSG, RECVMSG) and socket helpers; -EOPNOTSUPP also push of a SENDMSG and `ratev_set_option` |

The per-call tables in [§9](#9-functions) list each call's own errors; op results may be any row.

A binding that hands a value to the host's error type (Rust's `io::Error::from_raw_os_error`, say) is right on Linux as is; on another OS it translates `RATEV_E*` back to the host's number first.
