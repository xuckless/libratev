# Proving the C driver with Frama-C

A binding may take [CONTRACT.md](CONTRACT.md) as axioms about the driver; [ratio](https://github.com/xuckless/ratio)'s
Rattle proofs do. This page says what Frama-C/WP proves of `common.c`, the bookkeeping every backend shares, and of
`socket.c`'s address and control-message moves, what the proof
assumes, how each proof was checked to mean something, and what is left. It states only results that were run. The
work-stealing deque (`deque.c`, [DEQUE.md](DEQUE.md)), a module apart from the driver, is proved with the same tools:
[The deque](#the-deque).

```sh
make prove           # every goal of the proved functions; fails on any timeout or unknown
make prove-vacuity   # each proved function's requires must be satisfiable
make mutants         # each mutant of proof/mutants.tsv must fail its proof
```

All three run Frama-C 33.0 with Alt-Ergo 2.6.2, as in the `framac/frama-c:33.0` image; the `prove` job of
`.github/workflows/ci.yml` runs the first two in that image, and its `genmc` job `make genmc`, when the workflow is started by hand. WP checks every contract and,
with `-wp-rte`, every memory access, signed overflow, shift and cast: 120 s a goal, six goals at once, 1.5 GB a prover,
no cache, so every run proves every goal again. Locally, `proof/box.sh` runs a command in the same image, with
the repository mounted and the container capped at `BOX_MEM` (10G) in a systemd scope, so a prover that runs away is killed,
not the machine:

```sh
proof/box.sh make prove prove-vacuity mutants
```

`make prove` runs WP seven times, four over `common.c`, each but the last on its own list of functions in
the `Makefile`:
`PROVE_FCT` in WP's Typed model, `PROVE_BYTES_FCT` in its Bytes model (the functions that move structs in and out of
bytes, which the Typed model refuses), and `PROVE_SPLIT_FCT` in the Typed model with `-wp-split`, one goal per path
and conjunct, for a function whose whole goals are too large for Alt-Ergo. The fourth proves the file's lemmas, which
a run limited to some functions leaves out. The fifth, `PROVE_SOCKET_FCT`, is `socket.c`'s, in the Bytes model
([stage 4](#stage-4-socketcs-bounds)). The last two are the deque's ([below](#the-deque)): `PROVE_DEQUE_FCT` over
`deque.c` and `PROVE_DEQUE_SEQ_FCT` over `proof/deque_seq.c`, in the Typed model. `make mutants` (`proof/mutants.sh`)
copies the sources once per row of `proof/mutants.tsv`, applies that row's change to `common.c`, `socket.c`, `deque.c`
or a proof header, and proves that one function, `MUTANTS_PAR` mutants at once; a row's function written `bytes:f`,
`split:f`, `socket:f` or `deque:f` is proved in that run. It
fails if a verdict differs from the row's expected one, or a row's pattern isn't found exactly once.

**No Z3, and only sound provers count.** Z3 4.16 under Why3 1.8.2 proves false goals: an earlier "276 of 276" for
this file leaned on it and was withdrawn. The repro is [proof/z3_unsound_repro.c](../proof/z3_unsound_repro.c),
the account is in [ISSUES.md](ISSUES.md), "Proof tool issues". Alt-Ergo 2.6.2 rejects every false
goal of that repro.

## Proof debt

**None: what is proved of ABI 3.2 is unchanged since.** Only `kqueue.c`, which has no proof, changed after it. `make prove`, `make prove-vacuity`, `make mutants`,
`make eva`, `make genmc`, `make sim` and `make scope` all passed on it on 2026-12-22. A later change to a function that has a
contract, or that a GenMC harness runs, adds a line here, and the next milestone clears the list.

What 2.8 to 3.2 added, and what says so:

| Added | Proved by WP | Not by WP |
|---|---|---|
| SENDV and SENDMSG_ZC (3.1, 3.2) | [Sends that gather](#sends-that-gather): the push, its refusals, the buffers' move to SENDING and back, every memory access | how many sends read a buffer: `make scope`; the backend's half: `make sim` |
| POLL, `ratev_driver_poll`, `ratev_driver_info` (2.8) | [Wait, reap and poll](#wait-reap-and-poll) | |
| The leaner hot path | `reaped`, `let_go`, `check_len` | `uring.c`'s: `make sim`, and GenMC's `ring` and `wake` |
| Closes side by side (3.0) | | GenMC's `closes` |

## Status

Every function of the driver's C files, and what checks it. **Proved**: WP proves its contract and, with `-wp-rte`,
every memory access, overflow and cast in it, for any state its requires allow (the model in brackets: Typed, Bytes,
or Typed split). **Trusted**: its contract is assumed, for the reason given ([What is assumed](#what-is-assumed)).
**Eva**: no contract, but in the Eva run of [stage 5](#stage-5-eva), whose alarms there are each explained. **None**:
not checked by either; tests, the fuzzer under ASan and UBSan, and GenMC where named, are all that check it.

### common.c

| Function | State | Why |
|---|---|---|
| `class_of`, `any_driver_fd`, `keep_driver_fd`, `mark_driver_fds`, `self`, `owned`, `driver_fd`, `held_of`, `lent_of`, `release`, `reaped`, `arrived` | proved (Typed) | Stage 0. |
| `ratev_driver_notify`, `ratev_buf_bytes`, `ratev_driver_take`, `ratev_driver_take_msg`, `take_held` | proved (Typed) | Stages 0 and 2. |
| `check_opcode`, `check_user`, `check_len`, `check_path`, `check_flags`, `push`, `hold` | proved (Typed) | Stage 1. |
| `push_pieces`, `gather`, `send_by`, `give_back`, `vacate`, `let_go` (`common.h`) | proved (Typed) | [Sends that gather](#sends-that-gather). |
| `piece_at`, `write_piece`, `entry_at` | proved (Bytes) | The same: they move structs in and out of bytes. |
| `check_addr`, `fill`, `write_msg` | proved (Bytes) | Stages 1 and 2: they move structs in and out of bytes. |
| `enqueue`, `enqueue_pieces` | proved (split) | Stage 1, and [Sends that gather](#sends-that-gather). |
| `ratev_driver_wait_min`, `ratev_driver_wait`, `ratev_driver_reap`, `ratev_driver_poll`, `write_info`, `ratev_driver_info` | proved (Typed) | [Wait, reap and poll](#wait-reap-and-poll). |
| `pooled`, `unpool`, `lend`, `lend_out`, `unlend`, `ratev_buf_free`, `ratev_driver_take_buf`, `ratev_driver_take_buf_msg`, `free_returns`, `shut`, `destroy`, `ratev_driver_close` | proved (Typed) | Stages 2 and 3. |
| `free_lent`, `ratev_buf_alloc`, `take_buf_held`, `drain_closed` | proved (split) | Stage 3. |
| `held_slot`, `lent_room` | trusted, Eva, checked in a small scope | They grow a table with `realloc`, which WP doesn't follow. [`make scope`](#ownership-every-sequence-in-a-small-scope) runs them, growth and failure. |
| `take_returns` | trusted, Eva, checked in a small scope | Its drain is `free_returns`', proved; what keeps every other driver's invariant is a frame Alt-Ergo couldn't follow in time. Other threads' pushes are GenMC's (`returns.c`). |
| `ratev_buf_return` | Eva, GenMC | Another thread's push onto a driver's return stack: a compare-and-swap loop, which WP's sequential model can't follow. |
| `ratev_driver_open` | Eva | Its table stores were never put under contract: the proved functions assume what open sets up (`table_ok`). |
| `ratev_driver_push`, `ratev_driver_push_buf`, `ratev_driver_push_buf_at` | Eva | `owned`, then `push`: both proved, the wrappers not. |
| `push_now`, `ratev_driver_drain` | Eva | Drain loops over waits and reaps, whose contracts say what was called and not what came. |
| `watch_forks` | Eva | One call to `pthread_atfork`. |
| `forked` | none, checked in a small scope | A fork handler: driver_test's `forks`, and `make scope`. |
| `lock_table`, `unlock_table` | Eva | A pthread mutex (an SRW lock on Windows): threads are TSan's, GenMC's and the tests'. |

### socket.c

| Function | State | Why |
|---|---|---|
| `to_sockaddr`, `from_sockaddr`, `add_control`, `to_control`, `from_control`, `rights` | proved (Bytes) | Stage 4, the Linux build with glibc. |
| `to_control`, `from_control` under `_WIN32` | none | Windows' two stubs: no control messages. |
| `__cmsg_nxthdr` (glibc's, in `proof/include`) | proved (Bytes) | Stage 4, with two trusted facts of arithmetic. |
| `sockets_ready`, `open_socket`, `addr_in`, `kept`, `listen_on`, `ratev_listen`, `ratev_listen_shared`, `ratev_socket`, `ratev_bind_datagram`, `ratev_connect_datagram`, `ratev_local_addr`, `ratev_tcp_listen`, `ratev_tcp_socket`, `ratev_local_port`, `ratev_set_option`, `ratev_pin_thread` | Eva | Blocking calls to the OS, which hand it what the proved functions build; Frama-C's libc specifies the calls. |
| `ratev_pin_thread` on other OSes, `sockets_ready` under `_WIN32` | none | Not the Linux build. |

### deque.c

| Function | State | Why |
|---|---|---|
| `ratev_deque_init`, `ratev_deque_push`, `ratev_deque_pop`, `ratev_deque_steal`, `ratev_deque_len` | proved (Typed); their atomics GenMC's (`deque_last.c`, `deque_steal.c`, `deque_wrap.c`) | [The deque](#the-deque): the sequential contracts by WP, the orders by GenMC. |

### posix.c, version.c

| Function | State | Why |
|---|---|---|
| `write_op` | none | Its signal calls aren't in Frama-C's libc; driver_test's `broken_pipe`. |
| `error_of` (Linux), `closes_of`, `ratev_close`, `close_rights`, `ratev_clock_ns`, `open_flags`, `plain_op`, `ratev_driver_version` | Eva | Thin calls to libc, or arithmetic. |
| `error_of` (the BSDs' table) | none | Not the Linux build. |

### The backends

| File | Functions | State | Why |
|---|---|---|---|
| `uring.c` | `sys_setup`, `sys_enter`, `probe_write_flags`, `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`, `free_sqes`, `next_sqe`, `submit`, `resend`, `backend_wait`, `backend_reap`, `ratev_test_uring_features` | explored to a bound, not proved ([The simulated kernel](#the-simulated-kernel)); the ring's atomics GenMC's (`ring.c`, `wake.c`) | It talks to the kernel through rings the kernel writes into shared memory (`mmap` of `io_uring_setup`'s fd), which neither WP nor Eva can model without a model of io_uring first; `proof/sim` has one, for running, not proving. Its hooks' contracts in `common.c` are trusted. |
| `epoll.c` | `ep`, `finish`, `drop`, `time_op`, `untime`, `arm`, `watch`, `nonblocking`, `result`, `msghdr_of`, `received`, `attempt`, `attempt_run`, `cancel`, `ready`, `ep_open`, `ep_close`, `ep_notify`, `ep_room`, `ep_queue`, `ep_wait`, `ep_reap`, `backend`, `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`, `backend_wait`, `backend_reap`, `ratev_test_unchoose` | none | Frama-C's libc has no `epoll`, `eventfd` or `timerfd`; not attempted. |
| `kqueue.c` | `ask`, `driver`, `kq`, `finish`, `drop`, `flush`, `arm`, `watch`, `nonblocking`, `result`, `receive`, `read_stream`, `attempt`, `cancel`, `dispatch`, `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`, `backend_wait`, `backend_reap` | none | macOS and the BSDs; Frama-C's libc has no `kqueue`. |
| `iocp.c` | every function | none; the router's protocol GenMC's model (`routing.c`) | Windows. |

## Stage 0: what is proved

**268 of 268 goals, Alt-Ergo only, 15 functions.** All still prove at a 20 s timeout, a third of the pinned 60 s,
and none proves `\false` at its entry (below).

| Function | Proved |
|---|---|
| `owned` | A handle names a driver only if it is non-negative, its slot is below 1024, its generation is the slot's and the calling thread owns the slot. The result is that slot's driver or NULL, so a stale, forged or foreign handle gives NULL. |
| `ratev_driver_notify` | A dead handle gives -EBADF; otherwise the result is at most 0. |
| `ratev_driver_take` | What `ratev_driver_take_msg`'s contract gives (trusted, below), with no message: on success the op's completion had been reaped (FREED: the kernel is done with its bytes), its slot is free afterwards, and at most `out_len` bytes were written. |
| `held_of` | The slot of op `user` exactly when one holds it: index in range, bytes present and all 64 bits of the user equal, so a stale user with the same low bits misses. |
| `lent_of` | The lent entry of `id` exactly when the id's index, driver slot and serial are all that entry's: an id of another driver, an old serial or a free entry gives NULL. |
| `release` | Frees a held slot: its lent buffer goes back to LENT, or the driver's own buffer back to the pool (since stage 3, back to its caller). Nothing else changes, and the invariant holds after. |
| `reaped` | Marks the op FREED with its result and flags, touching only those three fields of its own slot. |
| `arrived` | The bytes an op's call wrote: at most its buffer, 0 for an input op or an error. |
| `ratev_buf_bytes` | The pointer is never NULL; a lease with a pointer gives that pointer and its size, anything else length 0. This is the C half of a binding's axiom on lease bytes (ratio's `lent_bytes`). |
| `class_of` | The pool class of `len` is below `CLASSES` and its buffers hold `len` bytes. |
| `any_driver_fd`, `keep_driver_fd`, `mark_driver_fds`, `driver_fd`, `self` | The bitmap of the drivers' own fds and the thread id, as their contracts say. |

Each keeps the invariant, so each is proved for any state the others leave:

- `table_ok`: each of the 1024 handle slots is free or holds a driver whose state is sound, in its own slot, under a
  generation in 1 ..= INT32_MAX; two live drivers share no memory, and none overlaps the table or its lock.
- `SHARED_OK(d)`, a driver's state:
  - **shape**: the held and lent tables are valid, apart from the driver and from each other, within their caps; the
    slot is below 1024, the serial within its range, and the free list's head in the lent table;
  - **each held slot** in use is op `user`'s own (`(uint32_t)user` is its index), with a known opcode, a phase, a
    length at most `RATEV_MAX_DATA` with its opcode's head, and bytes valid for that size outside every table;
  - **each lent entry** in use has a serial in its range, a size at most `RATEV_MAX_DATA` and bytes of its own;
  - **links**: a lent buffer is HELD exactly while the held slot of its op names it, and that slot names it back.
    So no two ops share a lent buffer, and `release` can make one LENT again knowing no other op has it.

So, of the axioms a binding takes from CONTRACT.md, stage 0 proves: a stale handle or lease id is refused, never reaching another
driver's or another serial's buffer; a lent buffer belongs to at most one op; and a lease's bytes are its own.

## Stage 1: push's checks

**25 functions, 1459 goals, Alt-Ergo only**: 423 in the Typed model, 94 in the Bytes model and 942 split (below).
All prove at a 20 s timeout, the slowest in 14.5 s; none proves `\false` at its entry.

`push` is a table and small checkers now. `KINDS` in `common.c` has one row per kind of data (`enum data`, which
`OPCODES` gives each opcode): which way the data goes (none, in, out), the tail an input carries after its payload
(SENDTO's `ratev_addr`, SENDMSG's `ratev_dgram`), the one length an input may have (CONNECT's 120 bytes, TIMEOUT's 16),
the room an output gets whatever `op->len` (STATX's 256), and whether a lent buffer may carry it. `ratev_driver_take_buf`
reads the same `plain` column. Each checker gives 0 or the error that refuses the op, and `push` applies them in
CONTRACT.md's order:

| Function | Proved |
|---|---|
| `check_opcode` | -EBADF for an op on one of the driver's own fds; -EINVAL exactly when the fd is fine and the opcode is unknown; on 0, a CLOSE's fd is no live driver's and none a backend keeps. |
| `check_user` | -EINVAL exactly for `NOTIFY_USER`, a tagged user, or, for an op with data, user 0 or one whose low 32 bits are at least `RATEV_MAX_HELD`. |
| `check_len` | The op's held length exactly when it is valid (`len_ok`): a lent buffer only for plain bytes, data no shorter than its tail, a payload within `RATEV_MAX_DATA` with its head, an exact length where the row has one, no input from NULL. The length is `op_len`, the spec's own: the lent buffer's `data_len`, STATX's room, an output's `op->len`, an input's data less its tail. Otherwise -EINVAL. |
| `check_path` | 0 exactly for OPENAT's path of 1 ..= 4096 bytes whose only NUL is its last (`path_ok`). |
| `check_flags` | 0 exactly for OPENAT's known flags that read or write, making or cutting only with a write (`flags_ok`). |
| `check_addr` (Bytes) | The address, read out of the data into a `struct ratev_addr`, refused with -EAFNOSUPPORT when its family is none of INET, INET6, UNIX (a SENDMSG's NONE excepted: no destination), and with -EINVAL for a Unix path over `UNIX_PATH` (108; 104 on the BSDs); on 0, the sockaddr's length is 1 ..= 128 and the control messages' at most 240. |
| `push` | Keeps `SHARED_OK`; gives only CONTRACT.md's errors (0, -EBADF, -EINVAL, -EAFNOSUPPORT, -EOPNOTSUPP, -ENOMEM, -EEXIST, -ENOENT, -EBUSY); an unknown opcode, a reserved user, a length `check_len` refuses, and a bad OPENAT path or flags each give -EINVAL, or -EBADF from the fd check before; user 0 or an out-of-range user on an op with data gives one of those or the address's error, which comes before it in CONTRACT.md's order; on 0, none of these holds, and an op with data holds its slot, IN_OS. |
| `enqueue` (split) | What `push` does once its checks pass: the held slot (-ENOMEM, -EEXIST), the lent buffer (-ENOENT, -EBUSY, -EINVAL for bytes past its size), the backend's room, then the bytes. Keeps `SHARED_OK`; on 0 the op with data holds its slot, IN_OS, and a lent op's bytes are exactly the buffer's `at .. at + len`, inside its size (`lent_at`). |
| `hold` | Records the op's held bytes in its free slot and its lent buffer as HELD: `release` undone. Keeps `SHARED_OK`, links included. |
| `fill` (Bytes) | Writes the held bytes only: CONNECT's sockaddr, a datagram op's head and an input's payload, within `msg + len` bytes. |

`enqueue`, `hold` and `fill` each have one caller and exist for the proof: as one function `push`'s goals ran out of
memory above 8 GB, and the Typed model can't write a head into bytes. `held_slot` is apart for the same reason (its
contract is trusted, below).

The bad-address clauses are proved over the `struct ratev_addr` that `check_addr` copies out of the caller's bytes. The
copy itself, bytes to struct, is `memcpy`'s: WP proves nothing about which struct a run of bytes is, in either model.

## Stage 2: the typed pool, and take

**30 functions, 1635 goals, Alt-Ergo only**: 568 in the Typed model, 125 in the Bytes model and 942 split. All
prove at a 20 s timeout, the slowest in 17 s; none proves `\false` at its entry.

### The pool

The spare buffers were a list linked through each buffer's first bytes, a cast WP's Typed model refuses, so `pooled`
and `unpool` were trusted. Now each class has a stack of `SPARES` (256) pointers in the driver (class k's from
`spare[k * SPARES]`, `spares[k]` of them),
and every buffer the pool gives out is a whole `malloc` block whose length names its class: `block(p, k)` says
`\offset(p) == 0` and `\block_length(p) == 2^(MIN_SHIFT + k)`. The held slot and the lent entry record the class
(`class`), and the invariant ties it to the bytes:

- a held slot with the driver's own bytes (`lent` 0) holds a block of its `class`, at least its `held_size`, all of it
  the driver's to write (`buf_in` over the whole block);
- a lent entry in use holds a block of its `class`, at least its `size`, likewise;
- each of class k's first `spares[k]` entries is a block of class k, the driver's to write, and `spares[k]` is at most
  `SPARES`.

| Function | Proved |
|---|---|
| `pooled` | Keeps `SHARED_OK`; gives NULL or a block of class k outside the driver's struct and tables. |
| `unpool` | Takes only a block of class k outside the driver's struct and tables, and keeps `SHARED_OK`: kept on the stack while it has room and the pool is under `SPARE_BYTES`, else freed. |

The pool takes a slot's bytes back as the class the slot recorded (`release`, and since stage 3 `take_held`), so the
stage 0 mutant `release_class`, which gave them back as `class_of(len)` without the head, is killed now: that class's
blocks are smaller.

### Take

`ratev_driver_take_msg` is proved now, so a take never leaks an earlier op's bytes. Its work once the owner is known is
`take_held`, apart for the proof: with the handle table out of its goals, the copy and the message write fit Alt-Ergo.

| Function | Proved |
|---|---|
| `take_held` | -ENOENT exactly when no slot holds `user`, -EBUSY exactly when the OS still has its bytes, else at least 0. It writes no more of `out` than `took_of`: `min(out_len, arrived)` of a reaped op, nothing otherwise. The result is that count (0 for a NULL `out`), each byte copied is the op's own, after its head, and the slot is free after. Keeps `SHARED_OK`, and the table's entry for the driver. |
| `ratev_driver_take_msg` | The same for a handle the calling thread owns, -EBADF for a dead one. Its `assigns` names `out[0 .. took - 1]`: the bytes past what the op's call wrote, an earlier op's in a reused buffer, never leave the driver. |
| `arrived` | What the op's call wrote, `arrived_of`: an output op's positive result, at most its held length. |
| `write_msg` (Bytes) | Writes the caller's message only within `msg_len`, and only when it has room for the opcode's whole report. |
| `owned` | Also: the driver it gives keeps `SHARED_OK`, is apart from the handle table and is the slot's; the handle was live at the call, with that driver; and every held slot that still holds is as it was. |

## Stage 3: freeing a lent buffer

**44 functions, 2606 goals, Alt-Ergo only**: 882 in the Typed model, 125 in the Bytes model, 1596 split (`enqueue`,
`free_lent`, `ratev_buf_alloc`, `take_buf_held` and `drain_closed`) and 3 lemmas. Every goal proves at the pinned
60 s, the slowest in 15.5 s (`hold`'s assert that every held slot keeps its invariant); none proves `\false` at its
entry. Row 10 added close (`ratev_driver_close`, `shut`, `drain_closed`, `destroy`).

Alt-Ergo's times vary between runs of one goal, and grow when six hard goals run at once, as in `make prove`: a goal
of about 20 s alone can time out at 60 s in the full run. Stage 3 at row 9 had such a goal, `free_returns`' assert
that no id became lent, 21 s in the run recorded then and a timeout in one run of three since. Row 10 fixed it (two
hints, under "Refactors"), and each goal whose time was near 20 s alone was made smaller until the full runs, three
of them, all passed. Alt-Ergo is also sensitive to the order of clauses: `unpool`'s `SHARED_OK` ensures takes 9 s with
the lent frame stated before it and 24 s after.

A lent buffer's entry moves through UNLENT, LENT and HELD (CONTRACT.md §6). Each row below is one transition, and the
function that makes it; a row is proved when that function's contract is. Stage 3 proves the free rows: a buffer the
OS still has is never freed. It also proves row 1: a new buffer's id names it (`lends`), under the driver's next
serial, whether `ratev_buf_alloc` made it or `take_buf` lent an op's own bytes; and row 4: `take_buf` gives a reaped
op's lent buffer back LENT under the id it had.

| Row | From | Event | To | Function | Proved |
|---|---|---|---|---|---|
| 1 | UNLENT | `ratev_buf_alloc`, or `take_buf` of the driver's own bytes | LENT, under the next serial | `lend`, `lend_out`, `ratev_buf_alloc`, `take_buf_held` | stage 3 |
| 2 | LENT | `push_buf` | HELD by the op | `hold` | stage 1 |
| 3 | HELD, its op reaped | `take` | LENT | `release` | stage 0 |
| 4 | HELD, its op reaped | `take_buf` | LENT, the same id | `take_buf_held` (`release`, `lend_out`) | stage 3 |
| 5 | LENT | `ratev_buf_free` | UNLENT, its block back to the pool | `free_lent`, `unlend`, `unpool` | stage 3 |
| 6 | HELD, its op reaped | `ratev_buf_free` | UNLENT, the op's slot freed first (row 3) | `free_lent` | stage 3 |
| 7 | HELD, the OS has it | `ratev_buf_free` | HELD, -EBUSY, nothing changed | `free_lent` | stage 3 |
| 8 | UNLENT, or an id of another driver or serial | `ratev_buf_free` | -ENOENT, nothing changed | `free_lent` (`lent_of`, stage 0) | stage 3 |
| 9 | any | `ratev_buf_return` off the owner's thread | on the slot's return stack; the owner's next call frees it as rows 5 to 8, dropping it on an error | `ratev_buf_return`, `take_returns`, `free_returns` | GenMC (`returns.c`) for the push; the drain, `free_returns`, in stage 3 ([below](#row-9-the-return-stack)); `take_returns`' table_ok is trusted |
| 10 | any | `ratev_driver_close` | LENT and HELD-in-the-OS bytes leak (CONTRACT.md §11), reaped ones are freed | `ratev_driver_close`, `shut`, `destroy` | stage 3 ([below](#row-10-close)), but not that no block is freed twice ([What is left](#what-is-left), 2) |

| Function | Proved |
|---|---|
| `free_lent` | -ENOENT exactly when `id` names no lent buffer of the driver (`lends`), -EBUSY exactly when it does and its op's slot is not FREED (`busy`), else 0 with the entry UNLENT at the head of the free list. Keeps `SHARED_OK`, and every held slot that still holds is as it was. |
| `unlend` | A LENT entry back on the free list, UNLENT, no other entry changed; keeps `SHARED_OK` (no held slot names a LENT entry, by the links). |
| `ratev_buf_free` | The same through a live handle, -EBADF for a dead one; on -EBUSY the buffer is still HELD by an op the OS has. |
| `lend` | The free list's head, UNLENT before, is LENT after, with the bytes, size and class given and the next serial (`old % LENT_SERIALS + 1`), so `lends` holds of its id; no other entry changes, nor any held slot. Keeps `SHARED_OK`. |
| `lend_out` | Writes a lent entry's id, `lent_id(serial, slot, index)`, its bytes and, unless `size` is NULL (alloc's), its size into the caller's memory, nothing else; keeps `SHARED_OK` and states its frame. |
| `release` | Now also gives the driver's own bytes back to its caller, a whole block of the slot's class that no table holds any more, and NULL for a lent buffer: `take_held` puts them in the pool, `take_buf_held` lends them. |
| `take_buf_held` (split) | -ENOENT exactly when no slot holds `user`, -EBUSY exactly when the OS still has its bytes, -EINVAL exactly when they aren't plain (`plain`, KINDS' column), -ENOMEM only for the driver's own bytes with the lent table full; else what arrived (`arrived_of`, as take counts it), with the slot free and the id naming a LENT entry (`lends`) whose bytes are `*ptr` and size `*size`. A lent buffer keeps its id; the driver's own bytes are lent under the next serial, `*ptr` their old address and `*size` the op's length. Keeps `SHARED_OK`, the table's entry for the driver and every held slot that still holds. |
| `ratev_driver_take_buf_msg` | The same through a live handle, -EBADF for a dead one, -EINVAL (after -EBADF) for a NULL `id`, `ptr` or `size`. The ENOENT, EBUSY, EINVAL and ENOMEM clauses hold of the state before the call; the same-id clause is left to `take_buf_held`, as the returns drained first may change lent entries under `take_returns`' trusted contract. |
| `ratev_driver_take_buf` | `take_buf_msg` with no message: -EBADF for a dead handle, -EINVAL for a NULL out-parameter, and the invariant. |
| `ratev_buf_alloc` (split) | -EBADF for a dead handle; -EINVAL, unless -EBADF, for a length over `RATEV_MAX_DATA` or a NULL `id` or `ptr`; else 0 or -ENOMEM. On 0 the id is new: it names a LENT entry (`lends`) under the next serial, whose bytes are `*ptr` and size `len`. Keeps `SHARED_OK` for a live handle. |

`lend` relies on the free list's head being UNLENT, which `SHARED_OK` now says (`free_head`). The rest of the list is
UNLENT too, but no invariant over the whole list proved: each form tried (a `next` chain with no repeats, back
pointers, a stack of positions) put a quantifier over the list into every goal, and Alt-Ergo then timed out on goals
of functions that never touch it, even at 60 s. So `lend` checks that the next entry is UNLENT before it makes it the
head, and ends the list there if not: a check that never fails, which the proof rests on.

The lent table grows in `lent_room`, trusted as `held_slot` is: `realloc` is outside WP. `ratev_buf_alloc` makes room
before it takes a block from the pool, so a failed growth costs no block.

`take_buf_held` frees the op's slot (`release`) before it lends the slot's own bytes (`lend`): between the two the block
is in no table, only in a local, so no step of take_buf puts one block in two places. The old code lent the bytes
first and cleared the slot after. That ordering matters because `SHARED_OK` couldn't catch a block in two places
([What is left](#what-is-left), 2).

### Row 9: the return stack

A lent buffer given back off its owner's thread goes on its slot's return stack (`ratev_buf_return`), a list of
malloc'd nodes other threads push on; the owner's next call takes the whole stack and frees each id as
`ratev_buf_free` would. The push is GenMC's (`returns.c`). The drain is WP's now:

| Function | Proved |
|---|---|
| `free_returns` | Takes the slot's stack, leaving `then` (NULL, or CLOSED at close), and frees each node's id with `free_lent` and the node with `free_node`. Every id given back is freed after, unless it names no lent buffer or the OS still has it: `!lends(d, id) \|\| busy(d, id)` for each node's id. Keeps `SHARED_OK`, the driver's tables in place, and every held slot that still holds. The loop ends: its variant is the stack's length. |
| `free_lent` | Also: only the freed entry changes, none on an error; an entry still lent after is as it was, and so is a HELD entry the OS still had, with its op's phase. So no id becomes lent, and a busy one stays busy. And the slot's stack is as it was. |
| `owned` | Also requires `returns_live(handle)`, below, which it passes on to the drain; so do the six owner calls proved over it. |

The stack is a list (`returns_ok`, in `common.c`): NULL, or `returned_len(head)` nodes, node i being
`returned_at(head, i)`, each one's `next` the next, the last's NULL. Each node is a whole malloc block, never CLOSED, and
apart from the handle table and from the driver's struct and tables. The two functions are named, not defined (an
`axiomatic` with no axioms): the list's nodes are what `returns_ok` says of them. A list given as indexes needs no
induction: a frame over the driver's writes keeps each node by itself, where an inductive list predicate would need one
per write, which Alt-Ergo can't do. The loop counts nodes in a ghost `i`, so `returned_len` is at most `SIZE_MAX`;
each node is a block of 16 bytes, so there are fewer. The drain reads each node against the memory at its start: the
loop writes only the driver's tables, apart from every node, so no invariant over the rest of the list is needed.

Other threads build the stack, outside WP's sequential world, so the proof takes it as given at each owner call:
`returns_live(handle)` (a live handle's stack is `returns_ok`) is a new `requires` of `owned` and of each proved
function that calls it (`ratev_driver_take`, `take_msg`, `take_buf`, `take_buf_msg`, `ratev_buf_alloc`,
`ratev_buf_free`), beside `table_ok`. GenMC checks that the pushes build such a list.

CLOSED was `(struct returned *)&table`, a cast ACSL refuses; it is a node of its own now, `closed_stack`, which no
give-back's malloc can be. The same comparisons, the same results.

What is still trusted is `take_returns`' `ensures table_ok`. `take_returns` is the fast path (nothing given back,
nothing to do) and a call of `free_returns`, which writes the slot's stack and the driver's tables alone; that keeps
every other driver's `slot_ok` and every pair `apart` is a frame, which WP states and Alt-Ergo couldn't follow in time.
Tried: the frame of the other drivers as ensures of `free_returns` (`\forall struct shared *e; \old(apart(d, e) &&
away(e)) ==> ...`): a single field of their entries proves in about 15 s, a whole entry (13 fields through the loop's
and `free_lent`'s havocs) not in 300 s, nor in 60 s with each table's base address apart from the other driver's; and every asserted
step in `take_returns` itself, whose goals carry `table_ok`, timed out at 90 s. No other proved function keeps
`table_ok` across a write to a driver's tables: the others ensure their own driver's `SHARED_OK`.

### Row 10: close

Close drains the return stack, leaves it CLOSED, and frees what no one else may use: the spare buffers, the bytes of
ops the OS let go of (FREED) and the two tables. It leaks the rest on purpose (CONTRACT.md §11): bytes the OS may
still write, and LENT buffers, whose pointers a binding may keep.

| Function | Proved |
|---|---|
| `ratev_driver_close` | -EBADF for a handle that isn't live, else 0 (or -EBADF from `owned`, for another thread's). On 0 the handle was live and is dead now: the slot is free and sound (`slot_ok`), its owner 0, its stack CLOSED, so every later give-back gets -EBADF, and `lent_serials` carries the driver's last serial to the slot's next driver, so the closed driver's ids miss its buffers. |
| `shut` | Close's work under the lock: the serial is kept, `drain_closed`, the driver's fds leave the bitmap, `destroy` frees, and the slot lets go of the driver (NULL). Owner 0, stack CLOSED, generation as it was. |
| `drain_closed` (split) | The owner first, 0, then `free_returns(d, CLOSED)`: the driver keeps `SHARED_OK`, its tables in place, the stack CLOSED, the owner 0 and the generation as it was. |
| `destroy` | Each pointer it frees is a whole block of a pool class (`free_block`'s `block(p, k)`): a spare (`spare_ok`), or the bytes of a held slot whose op is FREED, never IN_OS or NOTIFYING: the slot's own block (`held_ok`), or, for a lent buffer, the block of its entry, which is then HELD, not LENT (`lent_linked`). The held and lent tables are freed at offset 0. It writes nothing. |

`slot_ok` says two more things of a live driver, for close: its fds are below `DRIVER_FDS`, as open checks, so
clearing their bits stays in the bitmap; and its held and lent tables are at offset 0 of their blocks, `realloc`'s
in `held_slot` and `lent_room` (trusted). Nothing proved writes either: no function assigns a driver's fds, and only
those two trusted ones its tables' addresses.

What row 10 doesn't prove is that each block is freed once. `SHARED_OK` doesn't rule out one block on a spare stack
and in a held slot, or in two held slots ([What is left](#what-is-left), 2), so `destroy` could free one twice as
far as the proof knows. By reading the code no step puts a block in two places (item 2 says why).

`ratev_driver_open` is not proved. Until stage 5 it called `destroy` on a new driver whose fds were out of range, or
when no slot was free, while `lent_free` was still 0, so `shape` didn't hold (`destroy` doesn't read it, so nothing
went wrong). Eva found it ([stage 5](#stage-5-eva)); open now sets `lent_free` first.

Close's drain is checked in two halves. `owned` drains the stack and, by `take_returns`' trusted contract, leaves it
NULL; `drain_closed` then drains it to CLOSED under the proof's sequential model, where it is empty. What other
threads push in between, while close sets the owner to 0 and before the stack is CLOSED, is GenMC's: `returns.c`
races two give-back threads against the owner's call and close.

## Wait, reap and poll

Since 2.8 `common.c` holds `ratev_driver_wait_min`, `ratev_driver_reap` and `ratev_driver_poll`, each `owned` and then the
backend's hooks, `backend_wait` and `backend_reap`. The hooks are trusted ([What is assumed](#what-is-assumed)), so
these contracts say what is called, not what the OS gives:

| Function | Proved |
|---|---|
| `ratev_driver_wait_min`, `ratev_driver_wait` | One wait of the backend with the caller's arguments, whose result it returns; for a dead handle -EBADF and no wait. |
| `ratev_driver_reap` | One reap with the caller's room; at most `cap`. |
| `ratev_driver_poll` | Exactly one wait with the caller's arguments, then exactly one reap with its room, whatever the wait gave; the result is what was reaped, the wait's error only when that is nothing, else 0. So no completion is dropped behind an error, and a poll is the pair `wait_min`, `reap` and nothing else: a notify is kept or used up by the same wait. |
| `write_info`, `ratev_driver_info` | It writes only the caller's 16 bytes, given room for them, and the driver's clock, which starts at 0 at the first call and never again. |

`push` also ensures `events_ok`: it takes no POLL whose mask is empty or names a bit that can't be asked for.

### Sends that gather

SENDV and SENDMSG_ZC (3.1, 3.2) name their bytes by a list of `ratev_piece`s, each a part of a lent buffer that other sends may
read too. Their push is apart from the others' (`push_pieces`, `enqueue_pieces`), which keeps `enqueue`'s proof and every other op's
speed. What the list and the held `struct pieces` say is bytes to the Typed model, so three functions of a line or so
move it (`piece_at`, `write_piece`, `entry_at`), proved in the Bytes model, and the rest is proved for whatever they give.

| Function | Proved |
|---|---|
| `push_pieces` | -EINVAL for a list that is empty, not a whole number of pieces or longer than `RATEV_MAX_PIECES`, for a lent buffer in the list's place and for a reserved user; on 0 the op holds its slot, IN_OS. Keeps `SHARED_OK`. |
| `enqueue_pieces` (split) | The op's block is large enough for its head and pieces, and goes back to the pool when a piece is refused. Keeps `SHARED_OK`. |
| `gather` | Only a LENT or SENDING buffer becomes the op's to read, never a HELD one, whose bytes an op may write; on an error no lent entry has changed. It writes only the op's own block. |
| `send_by` | The move itself, between LENT and SENDING: nothing else changes, and `SHARED_OK` holds (no held slot names such an entry). |
| `give_back` | A take gives each buffer back, touching only SENDING entries. That each is SENDING it checks, though it always is: as with `lend`'s free list, the proof rests on the check, since no contract says what held bytes name. |
| `vacate` | What `take_held` ends with, apart so that its copies stay out of these goals: `give_back`, `release` and `unpool`. |
| `free_lent`, `ratev_buf_free` | A SENDING buffer is `busy` too: -EBUSY, and unchanged. |

The proof found the contract of `ratev_buf_free` behind the code: it said -EBUSY only of a HELD buffer. The code was right.
**Not proved:** that `sends` counts the pieces that read a buffer, a sum over every held slot. `make scope` checks it after each call
(scopes `pieces` and `pieces_zc`, to their ends), and catches `give_back` left out, too early or uncounted.

## Stage 4: socket.c's bounds

**67 functions, 3576 goals, Alt-Ergo only** (3.2; the deque's 6 functions and 251 goals are apart): `common.c`'s 60 functions and
3096 goals, 3 of them the lemmas', and `socket.c`'s 7 and 480, in the Bytes model. A goal gets 120 s, 60 s until 3.2. The slowest,
`ratev_driver_take_msg`'s assigns, takes 40 to 60 s alone; a timeout on a busy machine wants a second run on a quiet one.
None proves `\false`
at its entry.

`socket.c` moves addresses and datagram metadata between the portable structs (`struct ratev_addr`,
`struct ratev_dgram`) and the OS's sockaddrs and control messages: at push for SENDTO, CONNECT and SENDMSG
(`check_addr`), at take for RECVFROM and RECVMSG (`write_msg`). Stage 4 proves those moves stay in their buffers, with
`-wp-rte` as everywhere, in the Bytes model as `check_addr` and `fill` are.

| Function | Proved |
|---|---|
| `to_sockaddr` | The contract `common.h` already gave it, trusted until now: -EAFNOSUPPORT exactly for a family that is none of INET, INET6, UNIX, -EINVAL exactly for a Unix path over `UNIX_PATH`, and on 0 a sockaddr of 1 ..= 128 bytes in the caller's 128. Each copy stays in its struct: a Unix path's at most 108 bytes into `sun_path`. |
| `from_sockaddr` | Reads only the first `len` of the 128 bytes it is given, and none if `len` is out of 2 ..= 128; writes only the `ratev_addr`, whose family is a RATEV_AF_* and whose path is at most `UNIX_PATH` bytes (an ensures new in stage 4). |
| `add_control` | One control message at `control + *used`: its header and `n` bytes of data within `CONTROL`, and `*used` moved by exactly `CMSG_SPACE(n)`, so the next starts aligned. |
| `to_control` | The contract `common.h` gave it, trusted until now: 0, -EOPNOTSUPP or -EINVAL, and on 0 at most 240 bytes. The most it writes is 112: GSO, TOS and traffic class 24 each, IPv6 packet info 40. |
| `from_control` | The walk over a RECVMSG's control messages reads only the first `min(len, 240)` bytes: each header lies wholly in them (`__cmsg_nxthdr`), and each message's data is cut at their end. The walk ends: each step moves forward. |
| `rights` | The same walk, for the fds a Unix peer sent along: it reads only those bytes and writes at most the 60 ints that fit in them, so `close_rights` closes only what the OS wrote. |
| `__cmsg_nxthdr` | glibc's step from one control message to the next, copied: the next header lies wholly in the buffer, past this one, or there is none. |

The proof is of the Linux build with glibc on x86-64: `socket.c`'s `__linux__` branches. The BSDs' and `_WIN32`'s
are not checked, nor `socket.c`'s blocking helpers (`ratev_listen` and the rest), which only pass the proved
functions' results to the OS.

**Proof headers.** Frama-C's own libc can't parse `socket.c`, and where it can, it lays out what matters otherwise
than glibc: it has no `netinet/udp.h`, no `struct in_pktinfo` and no CPU affinity in `sched.h`; its `in6_pktinfo`'s
index is signed; and its `struct cmsghdr` is 12 bytes, a 4-byte length with the data at +12, where glibc's is 16, a
`size_t` length with the data at +16. A bound proved over the first would not hold for the second. So
`proof/include` holds headers for Frama-C only, which the `Makefile` puts ahead of Frama-C's libc (`CPP`): each
includes Frama-C's own and adds or replaces only those names, copied from glibc 2.43: the control message's layout,
`CMSG_FIRSTHDR` and `__cmsg_nxthdr`'s body, the two packet-info structs, and the affinity names. `CMSG_ALIGN`,
`CMSG_SPACE` and `CMSG_LEN` are Frama-C's, the same as glibc's.

**A fix.** `from_control` read each message's data by the message's own length, so a last header near the end of the
buffer with a large length would have made it read past the 240 bytes. The kernel never writes one: it cuts a
message that doesn't fit and says so in its length. But the contract promised to read only those bytes, so each
message's data is now cut at the end of the filled bytes (`uncontrol_clamp` below fails without it).

**Trusted.** Two facts of arithmetic, as axioms beside `__cmsg_nxthdr`: `x & 7 == x % 8`, and glibc's two roundings
agree, `CMSG_ALIGN(x) == x + __CMSG_PADDING(x)`, each for `x` below 2^32. WP has no law linking `&` to `%`, so
Alt-Ergo can't prove either, alone or with WP's bitwise tactics, and the image has no other sound prover.
`proof/cmsg_align.c` checks both for every such `x` with the libc it is compiled with, and `make prove` runs it
first. They are used only in `__cmsg_nxthdr`; the vacuity probes, which would prove `\false` from contradictory
axioms, fail there as everywhere.

**Contracts.** `to_sockaddr`'s two "exactly" clauses now read `ratev`'s fields at entry (`\old`). As written they read
them after the call, and nothing said `ratev` and `addr` are apart, so as far as the proof knew the call's own writes
could change the family they named. Every caller passes memory apart (`check_addr`'s peer and head), where the two
readings agree. `add_control` and `__cmsg_nxthdr` are new contracts; `add_control` requires `n > 0` (each call passes a
`sizeof`; memcpy's contract has an empty case Alt-Ergo couldn't use) and `__cmsg_nxthdr` a buffer below 4 GiB
(`from_control`'s is at most 240 bytes).

## Stage 5: Eva

`make eva` runs Frama-C's Eva over the driver's files that need no kernel ring, `common.c`, `socket.c`, `posix.c` and
`version.c`, as one closed program, `proof/eva.c`. Its backend is a model of the OS: room for every op or
-EBUSY, and at reap any op the OS has completes with any result, an output's bytes, sender and control messages all
unknown within their room, as a backend writes them. Its `main` opens a driver, and one whose fds are past the
bitmap, which open destroys; then calls every entry point in any order, any number of times, with any arguments:
handles live, stale and forged, any user, op, length and lease id, and bytes Eva knows nothing of. Last come
`socket.c`'s blocking helpers and `posix.c`'s file ops on any bytes, the OS answering as Frama-C's libc specs allow.
Eva analyses 123 of the 132 functions, and reaches 2448 of their 2539 statements (`eva.log` lists the
rest by function; `forked`, a fork handler, it sees registered and never run), in about 5 minutes at its default precision. Eva's alarms are every place it can't rule out undefined
behaviour: an access out of bounds, a read of an uninitialized or freed value, an overflow, a misaligned pointer.

**747 alarms, none certain.** Eva marks an alarm invalid when the fault happens on every path that reaches it; none
is. The first run had two such statuses, and each was looked at:

- **A fault, fixed.** `ratev_driver_open` called `destroy`, whose requires is the driver invariant, on a new driver
  whose `lent_free` was still 0, not `LENT_NONE`. Harmless, as both its tables were empty, but a
  call outside its contract. Open now sets `lent_free` first.
- **The harness.** `check_addr`'s copy of the address was invalid where `main` passed NULL or a buffer as one value:
  `check_len` refuses NULL before it, which Eva couldn't see in the joined value. Each now has a call site of its own.

What Eva can't follow is the driver's heap. The held and lent tables grow by `realloc` and the pool's blocks come from
`malloc`; Eva keeps one summary per allocation site, so once a table has been grown or freed more than once it no
longer knows which of its bytes are written, or whether a pointer into it is to the live table or a freed one. Most
alarms are about that summary, not the code. More precision doesn't help: at `-eva-precision 3` the run hadn't ended
after 30 minutes, and four rounds of calls unrolled, with 32 precise allocations a site, still left 622 of the 625 there were then. 2.7 added four: `enqueue`'s bound on a lent
buffer's bytes reads its size twice, so that no sum wraps (three, in a proved function), and the harness's call of
`ratev_driver_push_buf_at` passes the lease id it kept (one). 2.8 added two, the harness's counts of the waits and reaps it
models, which it keeps for the hooks' contracts. Without them those contracts were false of the model, and Eva then left out all that
follows a wait: a falsified contract cuts paths with no alarm, so look for `got status invalid` when a hook changes. 3.0 to 3.2 added 79, every one in a function
WP proves: the gathering sends' own, and `take_held` and what it calls, now also reached with their blocks. A `got status invalid` is left at `push_pieces`' assert and `check_addr`'s two
copies, in the call where `main` passes NULL, which `check_len` refuses before either.

| Where | Alarms | Why none is a fault |
|---|---|---|
| The functions WP proves | the rest | WP proves these same accesses, with `-wp-rte`, for any state the function's requires allow. Eva can't carry those requires (`SHARED_OK`, a quantified invariant) through its summary of the heap. |
| `ratev_driver_drain` (35), `ratev_buf_return` (20), `take_returns` (12), `lent_room` (3), `held_slot` (2) | 72 | The heap summary: a held slot, lent entry, driver field or handle slot read as uninitialized, out of bounds or freed. `held_slot` zeroes the slots it grows and `lent_room` links the entries it grows, so each slot below `held_cap` and entry below `lent_cap` is written; a driver's tables are freed only by `destroy`, after which no handle names it. `ratev_buf_return`'s slot is `id / 2^20 % 1024`, always in the table. |
| `close_rights` (6) | 6 | The same summary: the control messages it reads are a held slot's, which the reap that calls it has just written; `rights`, proved, writes the fds it counts. |
| `proof/eva.c`: the model's reap (62) and wait (1), `main` (6) | 69 | Two are the counts of calls: ghost `int`s, which 2^31 calls overflow. The rest are the same summary, in the harness: the reap reads the held table as `drain` does, and `main` keeps the last lease id and pointer, written through that heap. |
| `listen_on` (3), `ratev_bind_datagram` (3), `ratev_connect_datagram` (1) | 7 | A relation Eva doesn't keep: the address and its length are written when `addr_in` gives 0, and read only then. |
| `ratev_set_option` (1), `plain_op` (1), `ratev_pin_thread` (1) | 3 | The libc specs: Frama-C's `getsockname` and `fstat`, and the proof header's `sched_getaffinity`, don't say they fill the struct they are given on success. |
| `error_of` (1), `ratev_local_port` (1) | 2 | `errno` is any `int` in Frama-C's libc, where POSIX's are positive: `-e` could overflow at INT_MIN, and a failed `ratev_local_addr` give 0 or more, so its address looks read unwritten. |

That is 159 alarm sites outside the proved functions, each with its reason; every other alarm is in proved
functions. `make eva` fails when the count changes, so each new alarm is looked at before it is let in.

**Not covered.** `uring.c` talks to the kernel through rings the kernel writes into shared memory (`mmap` of
`io_uring_setup`'s fd), and `epoll.c` through `epoll`, `eventfd` and `timerfd`, none of which Frama-C's libc has; Eva
would need a model of each first, so neither is in the run. Their hooks into `common.c` are the trusted backend
contracts, the ring's atomics are GenMC's (`ring.c`, `wake.c`), and both run under the tests and the fuzzer with
ASan and UBSan. `kqueue.c` and `iocp.c` are other OSes', as are `socket.c`'s and `posix.c`'s branches for them.

## Ownership: every sequence in a small scope

No proof here says that a block has one owner ([What is left](#what-is-left), 2: open). `make scope` checks it, of the
parts WP trusts too. It is **not a proof**: it says nothing
beyond the scope below. `proof/scope.c` compiles the real `common.c` against a backend that is a list of ops, and runs
**every** sequence of calls, breadth first. After each call it walks the driver's tables and checks that

- every live `malloc` block has exactly one owner: the handle table, a held slot, a lent entry, a spare's place, a
  return stack's node; or, once its driver closed or the process forked, none, if it was the OS's or a caller's then;
- every op the OS has still has its slot, with the same bytes, and an input's bytes are as push left them;
- `SHARED_OK`, but for what only WP can say (validity, separation), and more: the whole free list, the pool's byte
  count, the return stack's ids in order;
- the call's result, the lent ids and the pointers are what the contract says, from a model of it kept beside; no id is
  given out twice.

The calls: open, close and reopen; fork, going on in the child; push, `push_buf` and `push_buf_at` of SEND, RECV,
SEND_ZC and RECVFROM; the OS completing an op, with success or an error, and a SEND_ZC's completion and notification in
either order, with their reap, by a `ratev_driver_poll` whose wait a signal ended; `take`, `take_msg`, `take_buf`, `take_buf_msg`; `buf_alloc` in two pool classes;
`buf_free` and `buf_return` of live, stale and doubled ids, `buf_return` from another thread too (between calls, not
during one: races are GenMC's); drain, while all ops end, one at a time, or none before the deadline. Each call is run
again with each of its allocations failing, and with the queue full. In each new state it also makes the calls that must be
refused, another thread's, a closed handle's, a forged id's, another driver's id, another user of a held slot, a POLL of no events,
and those that must leave everything as it was: a POLL, `ratev_driver_info`, a poll with nothing to give.

**The scope.** Two states that differ only in block addresses and serials are one state, so a search can end. These did:
each covers every sequence of calls **of any length** within its bounds.

| Scope | Drivers | Users | Ops | Buffers lent at once | Returned by another thread, not yet freed | States | Calls |
|---|---|---|---|---|---|---|---|
| `ops` | 1 | 2 | SEND, RECV, SEND_ZC, RECVFROM | 1 | 1 | 85,146 | 5.3 M |
| `lent` | 1 | 2 | SEND, RECV, SEND_ZC | 2 | 1 | 1,677,207 | 127.0 M |
| `returns` | 1 | 1 | SEND, RECV, SEND_ZC | 2 | 3 | 935,652 | 51.5 M |
| `table` | 1 | 1 | RECV, SEND_ZC | 4, a full table, and one refused | 0 | 1,655,079 | 101.0 M |
| `drivers` | 2 | 1 each | RECV | 1 each | 1 each | 1,062,878 | 61.5 M |

That is 5.4 million states and 346 million calls, in two to three minutes on five cores (the ASan
stage and the mutants take one to three more). No state needs more than 24 calls to reach. The tables are smaller than the driver's, so that growth, a full table and a full pool are within a few calls: they start at 1 entry (`FIRST_CAP`, 64),
hold at most 4 (`RATEV_MAX_HELD`, 2^20), and the pool keeps 2 blocks a class (`SPARES`, 256) and 384 bytes
(`SPARE_BYTES`, 4 MiB). One fault a call, never two. `make scope` then runs each scope 9 calls deep under ASan and
UBSan, where a read of a freed block shows even if no table does.

What makes merging states sound: `scrub()` overwrites every field no call may read, so a read of one changes a result;
and each slot's next serial is checked to be above all it gave, so only an id's being live or dead matters.

**Mutants.** 50 changes to `common.c` (`proof/scope_mutants.tsv`), all caught within 7 calls: a slot not cleared, a block
put in the pool twice or in the wrong class, bytes lent without a release, a freed buffer's held slot left, growth that
doesn't zero, a failed growth taken for a slot, a full table grown, nodes lost, close freeing what the OS has. Two
survived the first version, and each was a hole in the checker: it never asked for a buffer past a full table, and did
not notice close freeing the bytes of an op the OS had.

**Found.** One bug, in `forked()` before it landed: it dropped a driver without keeping its last serial, so the child's
next driver on that slot gave out the parent's ids again, and a lease from before the fork could free another's buffer.

## How the proofs were checked

A proof can pass for the wrong reason. Each claim above passed three checks:

1. **Vacuity.** `make prove-vacuity` puts `assert \false` first in each proved function and runs WP on it. All 73 (the deque's 6
   among them) must fail, and do. A proved probe would mean that function's requires are contradictory under
   WP's memory model, and its proofs empty. One was: kept as a plain value, as WP keeps a global whose address C
   never takes, the handle table made every live driver contradictory, and `owned` without its generation check
   still "proved". `-wp-alias-vars=table` fixed it ([ISSUES.md](ISSUES.md), "Proof tool issues", 2).
   Then it runs WP's smoke tests, `\false` after each call and in each branch and loop, since 3.2: a contradiction inside the body, which the
   first probe can't see. **There was one, and 2.8's proofs of wait, reap and poll were empty because of it.** The trusted contracts of
   `backend_wait` and `backend_reap` had no `assigns`; for a function without a body Frama-C then takes what its pointers reach, so the
   ghosts that count the calls could not change, while the ensures said they did. All after such a call proved. Eight mutants
   that survived showed it, at the first run of 2.8's rows. Both contracts have their `assigns` now, the goals prove without the contradiction, and the eight
   are killed. The code was right all along.
   Five goals are proved dead and should be, all in the deque: where `pop` and `steal` lose the CAS on `top` (two each), and where `len`
   reads `bottom` below `top`. Only another thread gets there, and WP has one. They are listed by name in `proof/doomed.tsv`, and the check
   fails on any other, or if one of them stops being dead. So WP says nothing of those branches; GenMC does (`deque_last.c`).
2. **Mutants.** Each row below is one change to `common.c`, proved with the same flags. Every one must fail some
   goal; a mutant that still proves is a hole in the contract.
3. **Behaviour.** No refactor below changes what the driver does: `make test`, the fuzzer (150 s each on
   io_uring and on epoll, ASan and UBSan), `bazel test //:driver_test` and ratio's runtime tests over the driver pass.

184 mutants, all run on 3.2, by `make mutants` over the rows of `proof/mutants.tsv`. All are killed; one is equivalent, explained below.
The tables' goal counts are of the version each was first run on. "Fails" names the goals Alt-Ergo couldn't prove; an `assert` there is a hint that restates the
clause at the point it must hold, so its failing is the clause's.

| Mutant | Function | Change | Fails |
|---|---|---|---|
| `lent_serial` | `lent_of` | drop the serial check | ensures (11/12) |
| `gather_held` | `gather` | take a HELD buffer | a loop invariant (73/74) |
| `gather_entry` | `gather` | keep an id where its entry belongs | a loop invariant (75/76) |
| `give_back_phase` | `give_back` | don't check that an entry is SENDING | `send_by`'s requires, ensures, a loop invariant (34/37) |
| `give_back_bound` | `give_back` | don't check the entry's bound | two memory accesses, `send_by`'s requires, ensures (34/38) |
| `send_by_unlent` | `send_by` | an entry to UNLENT | ensures, an assert (27/29) |
| `pieces_class` | `enqueue_pieces` | a block's class without its head | an assert (81/82) |
| `pieces_len` | `enqueue_pieces` | record no held length | `hold`'s requires (80/82) |
| `pieces_eexist` | `enqueue_pieces` | push onto a slot in use | `hold`'s requires (76/78) |
| `pieces_count` | `push_pieces` | take any number of pieces | an assert (29/30) |
| `pieces_user` | `push_pieces` | take a user that keys no slot | `enqueue_pieces`' requires (28/29) |
| `take_give_back` | `vacate` | count the pieces' head as pieces | `give_back`'s requires (67/68) |
| `entry_bound` | `entry_at` | read the entry after | an index bound (4/5) |
| `piece_past` | `piece_at` | read the piece after | memcpy's source and separation (5/7) |
| `write_piece_past` | `write_piece` | write the piece after's length | an index bound, a memory access, assigns (10/13) |
| `free_sending` | `free_lent` | free a buffer that a send reads | an assert (405/406) |
| `lent_slot` | `lent_of` | drop the driver-slot check | ensures (11/12) |
| `lent_phase` | `lent_of` | accept an UNLENT entry | ensures (11/12) |
| `lent_bound` | `lent_of` | `index > cap` for `index >= cap` | two memory accesses, ensures (11/14) |
| `owned_generation` | `owned` | drop the generation check | the generation assert (30/32) |
| `owned_owner` | `owned` | accept any nonzero owner | the owner assert (28/29) |
| `owned_slot` | `owned` | drop the slot bound | an index bound (31/33) |
| `notify_generation` | `ratev_driver_notify` | drop the generation check | ensures (18/19) |
| `notify_slot` | `ratev_driver_notify` | drop the slot bound | an index bound, an assert (19/21) |
| `held_user` | `held_of` | drop the full-user compare | ensures (9/10) |
| `held_bound` | `held_of` | `index <= cap` | two memory accesses, ensures (10/13) |
| `held_free` | `held_of` | accept a free slot (NULL bytes) | ensures (9/10) |
| `release_phase` | `release` | a lent buffer back to UNLENT, not LENT | ensures, an assert (48/50) |
| `reaped_phase` | `let_go` | mark the op IN_OS, not FREED | ensures (34/35) |
| `reaped_result` | `let_go` | record `result + 1` | ensures, a signed overflow (34/36) |
| `arrived_cap` | `arrived` | don't cap at the buffer's length | ensures (8/10) |
| `arrived_output` | `arrived` | count an input op's result | ensures (11/12) |
| `class_off_by_one` | `class_of` | one class higher | ensures (13/14) |
| `take_len` | `ratev_driver_take` | pass `out_len + 1` | requires, assigns, ensures (8/11) |
| `opcode_own_fd` | `check_opcode` | drop the own-fd check | ensures (17/20) |
| `opcode_bound` | `check_opcode` | `opcode > N` for `opcode >= N` | an index bound (24/25) |
| `opcode_close` | `check_opcode` | let a CLOSE of a driver's fd through | ensures (22/23) |
| `user_notify` | `check_user` | accept `NOTIFY_USER` | ensures (9/10) |
| `user_tagged` | `check_user` | accept a tagged user | ensures (9/10) |
| `user_zero` | `check_user` | accept user 0 with data | ensures (9/10) |
| `user_bound` | `check_user` | `> RATEV_MAX_HELD` for `>=` | ensures (10/11) |
| `len_lent` | `check_len` | let a lent buffer carry any kind | ensures (27/28) |
| `len_tail` | `check_len` | hold the tail as payload | ensures (27/29) |
| `len_head` | `check_len` | leave the head out of the limit | ensures (27/29) |
| `len_exact` | `check_len` | drop the exact length | ensures (27/28) |
| `len_null` | `check_len` | refuse NULL input only when empty | ensures (28/29) |
| `path_last` | `check_path` | accept a path with no NUL | ensures (15/16) |
| `path_max` | `check_path` | allow 4097 bytes | ensures (15/16) |
| `flags_known` | `check_flags` | accept unknown flags | ensures (8/9) |
| `flags_width` | `check_flags` | the known-flag mask 32 bits wide | ensures (9/10): flags above bit 31 would pass |
| `flags_makes` | `check_flags` | CREATE, TRUNCATE or EXCL without a write | ensures (7/8) |
| `addr_msg` | `check_addr` | don't convert SENDTO's address | ensures (49/51) |
| `addr_meta_none` | `check_addr` | treat every SENDMSG as to the connected peer | ensures (55/57) |
| `addr_control` | `check_addr` | convert the metadata even after a bad address | ensures (55/58) |
| `fill_payload` | `fill` | copy one byte past the payload | memmove's requires, assigns (32/35) |
| `fill_control` | `fill` | copy 16 bytes past the control messages | memmove's requires (31/35) |
| `fill_addr` | `fill` | copy 512 bytes past the address | memmove's requires (31/35) |
| `push_reserved` | `push` | drop the reserved-user check | ensures (35/36) |
| `push_slot` | `push` | drop the slot check of a user with data | `enqueue`'s requires (34/35) |
| `push_path` | `push` | drop OPENAT's path check | ensures (34/36) |
| `push_flags` | `push` | drop OPENAT's flag check | ensures (34/36) |
| `push_halves` | `push` | drop SHUTDOWN's check of its halves | both ensures of `halves_ok` (33/35) |
| `push_half_none` | `push` | let SHUTDOWN name no half | both ensures of `halves_ok` (34/36) |
| `push_half_third` | `push` | let SHUTDOWN name a third half, 4 | both ensures of `halves_ok` (35/37) |
| `push_at` | `push` | lend the buffer from 0 whatever `at` | ensures (`lent_at`, 36/37) |
| `enqueue_exists` | `enqueue` | drop -EEXIST | `hold`'s requires (982/986) |
| `enqueue_busy` | `enqueue` | drop -EBUSY for a HELD lent buffer | `hold`'s requires (985/986) |
| `enqueue_size` | `enqueue` | drop the lent buffer's size check | an assert (980/981) |
| `enqueue_at_len` | `enqueue` | bound `len` by the size, not by what is left from `at` | an assert (986/987) |
| `enqueue_at_end` | `enqueue` | drop the check of `at` itself, so the room left wraps | an assert (981/982) |
| `enqueue_at_wrap` | `enqueue` | check `at + len`, whose sum wraps | an assert (981/982) |
| `enqueue_at_drop` | `enqueue` | hold the buffer's start for its byte `at` | ensures (`lent_at`, 986/987) |
| `hold_phase` | `hold` | leave the lent buffer LENT | an assert (33/34) |
| `hold_user` | `hold` | record user 0 on the lent buffer | an assert (33/34) |
| `class_small` | `class_of` | `len < 32` for `len <= 32` | rejected (12/14), but **equivalent**: at 32 the clz path gives class 0 too. WP rejects it only because the clz contract's second special case starts at 64. |
| `release_class` | `take_held` | give a buffer back as `class_of(len)`, without its head, not its recorded class | `unpool`'s requires (57/58) |
| `pooled_class` | `pooled` | pop class k - 1's stack | ensures (28/29) |
| `pooled_size` | `pooled` | `malloc` half the class's size | ensures (26/27) |
| `unpool_full` | `unpool` | drop the stack's `SPARES` check | an index bound, asserts, assigns, ensures (26/30) |
| `unpool_class` | `unpool` | push onto class k - 1's stack | asserts, assigns (31/34) |
| `enqueue_class` | `enqueue` | the class of the payload alone, without the head | an assert, `hold`'s requires restated (986/987) |
| `take_arrived` | `take_held` | copy up to the held length, not what arrived | assigns, ensures (50/53) |
| `take_head` | `take_held` | copy from the head, not the payload | the copy's assert (53/54) |
| `take_release` | `take_held` | keep the slot after the take | ensures (44/45) |
| `take_busy` | `take_held` | take an op the OS still has | assigns, ensures (49/53) |
| `write_msg_room` | `write_msg` | write the report whatever `msg_len` | assigns, `memcpy`'s requires (29/31) |
| `free_busy` | `free_lent` | free a buffer the OS still has | the EBUSY ensures, a frame assert (196/197) |
| `free_stale` | `free_lent` | free an id that names no lent buffer | a null access, asserts (378/380) |
| `free_release` | `free_lent` | leave the reaped op's slot holding | the held-slot frame after `unlend` (222/223) |
| `unlend_phase` | `unlend` | leave the entry LENT | ensures, an assert (22/25) |
| `unlend_head` | `unlend` | leave the entry off the free list | ensures (22/23) |
| `buf_free_id` | `ratev_buf_free` | free the next id | the ENOENT, EBUSY and freed ensures (18/21) |
| `lend_check` | `lend` | take the next free entry without checking it is UNLENT | ensures (36/37) |
| `lend_serial` | `lend` | keep the old serial | an assert, ensures (37/40) |
| `lend_phase` | `lend` | leave the entry UNLENT | ensures (41/43) |
| `lend_out_serial` | `lend_out` | write the id of the next serial | an assert (28/29) |
| `lend_out_ptr` | `lend_out` | write the free list head's bytes | a memory access, ensures (28/30) |
| `buf_alloc_room` | `ratev_buf_alloc` | skip the lent table's growth | an assert (57/58) |
| `buf_alloc_len` | `ratev_buf_alloc` | drop the length check | `class_of`'s requires, the EINVAL ensures (59/61) |
| `release_frame` | `release` | also clear slot 0 | an assert, assigns (51/53) |
| `release_own` | `release` | give a lent buffer's bytes back as the driver's own | ensures (46/47) |
| `lend_out_size` | `lend_out` | write a size one too large | ensures (28/29) |
| `take_buf_busy` | `take_buf_held` | take_buf an op the OS still has | the EBUSY and EINVAL ensures (153/158) |
| `take_buf_plain` | `take_buf_held` | lend any kind of bytes | an assert (`msg` 0), the EINVAL ensures (152/156) |
| `take_buf_room` | `take_buf_held` | skip the lent table's growth | an assert, `lend`'s requires restated (99/100) |
| `take_buf_release` | `take_buf_held` | lend the slot's bytes and keep the slot | asserts (255/257) |
| `take_buf_index` | `take_buf_held` | give a lent buffer's next entry | an assert, the same-id ensures (169/171) |
| `take_buf_arrived` | `take_buf_held` | count the held length, not what arrived | the count's assert (169/171) |
| `take_buf_len` | `take_buf_held` | lend the driver's bytes at half their length | the size ensures (170/171) |
| `take_buf_msg_null` | `ratev_driver_take_buf_msg` | drop the NULL `size` check | `take_buf_held`'s requires (17/19) |
| `returns_skip` | `free_returns` | skip every other node | the loop's place in the list, its end (59/61) |
| `returns_then` | `free_returns` | leave the stack NULL, whatever `then` | the stack's invariant (59/60) |
| `returns_closed` | `free_returns` | free CLOSED for the node | `free_node`'s requires (59/60) |
| `returns_id` | `free_returns` | free the id after the node's | the freed-id assert, a loop invariant (58/60) |
| `free_frame` | `free_lent` | also shrink entry 0's size while it is LENT | the lent table's frame after `unlend`, an assert (928/931) |
| `destroy_phase` | `destroy` | free a held slot's bytes whatever its phase | the reaped assert (51/52) |
| `destroy_null` | `destroy` | free a FREED slot's bytes without checking the slot holds | an assert, a memory access, `free_block`'s requires (49/52) |
| `destroy_slot` | `destroy` | free a lent op's bytes, not their buffer's start | `free_block`'s requires (44/45) |
| `destroy_spares` | `destroy` | free one spare past the stack | an index bound, an assert, the loop invariant (50/53) |
| `destroy_table` | `destroy` | free the lent table one entry in | `free_lents`' requires (52/53) |
| `destroy_entry` | `destroy` | free the next lent entry's bytes | a memory access, `free_block`'s requires (51/53) |
| `drain_owner` | `drain_closed` | leave the owner | ensures (16/17) |
| `drain_open` | `drain_closed` | drain the stack to NULL, not CLOSED | ensures (20/21) |
| `shut_driver` | `shut` | leave the slot's driver | ensures (16/17) |
| `shut_serial` | `shut` | drop the serial | ensures (14/15) |
| `close_owner` | `ratev_driver_close` | go on without a driver from `owned` | an assert, `shut`'s requires (16/19) |
| `sock_unix_len` | `to_sockaddr` | accept a Unix path one byte over `UNIX_PATH` | ensures, a memory read (121/123) |
| `sock_family` | `to_sockaddr` | accept family `NFAMILIES` | an index bound (122/123) |
| `sock_size` | `to_sockaddr` | 20 bytes more for a Unix path | memcpy's source and destination (121/123) |
| `unsock_len` | `from_sockaddr` | accept a sockaddr of 129 bytes | memcpy's source and destination (87/89) |
| `unsock_room` | `from_sockaddr` | drop the path's cap at `sun_path` | an index bound, ensures, assigns, memcpy (83/87) |
| `control_space` | `add_control` | move by `CMSG_LEN`, not `CMSG_SPACE` | ensures (17/18) |
| `control_data` | `add_control` | copy one byte of data more | memcpy, assigns, ensures (10/18) |
| `control_info6` | `to_control` | 200 bytes more of IPv6 packet info | `add_control`'s requires (74/76) |
| `uncontrol_clamp` | `from_control` | drop the cut at the filled bytes' end | a memory access, memcpy's source (106/110) |
| `uncontrol_len` | `from_control` | walk `len` bytes, past 240 | memory accesses, `__cmsg_nxthdr`'s requires (100/108) |
| `uncontrol_info6` | `from_control` | read IPv6 packet info from a shorter message | memcpy's source (111/112) |
| `uncontrol_number` | `from_control` | read an int from a message of 1 byte | memcpy's source (111/112) |
| `rights_clamp` | `rights` | drop the cut at the filled bytes' end | memcpy's source and separation (50/52) |
| `rights_len` | `rights` | walk `len` bytes, past 240 | memory accesses, memcpy, `__cmsg_nxthdr`'s requires (45/50) |
| `rights_room` | `rights` | drop the bound on how many it writes | a loop invariant, memcpy's destination (52/54) |
| `rights_part` | `rights` | copy an fd from 1 byte | a loop invariant, memcpy's source and separation (51/54) |
| `nxthdr_room` | `__cmsg_nxthdr` | check room for a header, not with its padding | the `fits` assert (18/19) |
| `nxthdr_len` | `__cmsg_nxthdr` | drop glibc's check of the length | the `fits` assert (15/16) |

A first `len_tail`, `data_len + 1 < tail` for `data_len < tail`, still proved: the tail check is redundant, as data
shorter than its tail wraps the payload's length past `RATEV_MAX_DATA`, which the next check refuses. The check stays,
as the reason a length is refused, and the row mutates the length itself.

`class_of` is proved to fit `len`, not to give the smallest class that does: a larger class wastes memory but is
safe, so the contract doesn't say more.

## What is assumed

Each assumption is written in the code next to what it covers.

| Assumption | Where | Why |
|---|---|---|
| Threads don't race: atomics are plain reads and writes | `proof/proof.h` | WP has no concurrency model. The table lock, cross-thread notify, the returned-lease stack and IOCP's epochs are checked by TSan and `driver_test`, and model-checked with GenMC ([below](#concurrency-the-lock-free-code-under-genmc)). |
| `take_returns` keeps `table_ok`; and what its assigns leave (`SHARED_OK`, the slot's driver, generation and owner, the driver's tables in place, every held slot that still holds), and the stack it leaves, `then` (since row 10: close needs `owned`'s drain to leave NULL) | contract in `common.c` | Its work is `free_returns`', proved ([row 9](#row-9-the-return-stack)); what is trusted is that writing the slot's stack and one driver's tables keeps every other driver's invariant, a frame Alt-Ergo couldn't follow in time. Before stage 3 the whole drain was trusted: the exchange and the loop over the stack. |
| A live handle's return stack is a list of good nodes (`returns_live`) | `requires` of `owned` and its proved callers | Other threads push on it (`ratev_buf_return`), which WP's sequential model can't follow; GenMC checks the pushes (`returns.c`). |
| The atomic exchange is a read then a write | `proof/proof.h` | As for the other atomics: threads are the model checker's. |
| `memcpy` copies `n` bytes of `uint8_t` | `copy_bytes` in `common.c`, under `__FRAMAC__` | libc's contract is over `char`, which the Typed model keeps apart from `uint8_t`. Only take's copy goes through it. |
| `malloc` gives NULL or a new block of the length asked, at offset 0 and none of the driver's struct or tables; `free` takes a whole block of a pool class (`free_block`), a held or lent table at offset 0 (`free_held`, `free_lents`), and a return stack's node that is not CLOSED (`free_node`) | `new_block`, `free_block`, `free_held`, `free_lents` and `free_node` in `common.c`, under `__FRAMAC__` | WP doesn't model allocation (`\fresh`, `\freeable`), so a freed block stays valid in the proof: what is proved of a free is what it is given, not what happens after. The pool's calls, `destroy`'s frees and the nodes' frees go through them. |
| `held_slot` keeps `SHARED_OK` and gives the slot of the user's low 32 bits, or NULL | contract in `common.c` | It grows the held table with `realloc`, which WP doesn't follow. |
| A live driver's held and lent tables start their blocks (`\offset` 0), and its fds are below `DRIVER_FDS` (`slot_ok`, row 10) | `requires table_ok` of each owner call | `realloc` in `held_slot` and `lent_room` gives a whole block, and open refuses a driver with larger fds; neither is in a proved contract. No proved function writes a driver's fds or its tables' addresses, and, as with the rest of `table_ok` ([row 9](#row-9-the-return-stack)), no owner call proves it again for the next. |
| `lent_room` keeps `SHARED_OK` and gives 0 exactly when the free list has an entry, else -ENOMEM; the cap only grows, the old entries stay as they were, and memory apart from the old table is apart from the new one | contract in `common.c` | It grows the lent table with `realloc`, which WP doesn't follow. The last clauses say the new table is new memory: a caller's pointers (`id`, `ptr`, `size`) and bytes (take_buf's `msg`, added in stage 3) stay apart from it. |
| `backend_room` changes nothing and gives 0, -EBUSY or -ENOMEM; `backend_queue` keeps `SHARED_OK`, writing only the op's `op` field and its held bytes | `common.c`, under `__FRAMAC__` | Each backend's own queue, which common.c doesn't model. |
| glibc 2.43's control-message layout, `CMSG_FIRSTHDR`, `__cmsg_nxthdr` and packet-info structs, and its CPU affinity names, x86-64 | `proof/include`, copied | Frama-C's libc lacks them or lays them out otherwise ([stage 4](#stage-4-socketcs-bounds)). The proof of `socket.c` is of the Linux build with glibc. |
| `x & 7 == x % 8` and `CMSG_ALIGN(x) == x + __CMSG_PADDING(x)`, for `x` below 2^32 | axioms in `proof/include/sys/socket.h` | WP has no law linking `&` to `%`. `proof/cmsg_align.c` checks both for every such `x`, and `make prove` runs it. |
| `memcpy` copies bytes into a struct | Frama-C's libc | Which struct a run of bytes is lies outside both models: `push`'s address checks are proved over the copy. |
| The Bytes model is sound | `-wp-model Bytes` | Frama-C 33 calls it experimental. It proves only the functions that move structs in and out of bytes: `check_addr`, `fill`, `write_msg`, `piece_at`, `write_piece`, `entry_at` and `socket.c`'s six; each is checked by mutants like the rest. |
| WP's memory-model hypotheses: a pointer argument points into none of `common.c`'s globals (the handle table, `OPCODES`, `KINDS`, the fd bitmap) or `socket.c`'s (`FAMILIES`, `CONTROLS`) | stated by WP for each function (`Memory model hypotheses` in the log) | Callers pass the caller's or the driver's heap memory. |
| `backend_wait` and `backend_reap` keep `SHARED_OK`; the reap gives 0 to `cap` | `common.c`, under `__FRAMAC__` (2.8) | Each backend's own code, which no proof reaches (above). Their `assigns` name the held slots and bytes, the clock and the caller's completions ([why they must](#how-the-proofs-were-checked)). Their other clauses record the call in ghost variables (its arguments, its result, how many), which no C code can see or break. Three mutants (`trust_*`) drop the clauses that say something of the driver, each of which must fail a caller. |
| `backend_notify` keeps the driver and gives at most 0 | `common.c` | A write to the backend's own fd or port. |
| `backend_close` writes nothing common.c reads | `common.c`, under `__FRAMAC__` | It closes the backend's fds and frees its records and the driver's struct, which common.c doesn't model. |
| `__builtin_clzll(x)` counts leading zeros | `proof/proof.h` | A compiler builtin. Two of its ensures are special cases of the first (`x < 2^26 ⇒ ≥ 38`, `x ≥ 64 ⇒ ≤ 57`), stated because no prover relates powers of two across a variable shift. |
| `ids_left`: the thread-id counter is below 2^64 - 1 | `common.c` | Each new thread takes the next id; 2^64 threads don't happen. |
| deque.c: to one thread, a fence orders nothing and a CAS compares then writes, or reads into `*e`; its loads and stores are `proof.h`'s | `deque.c`, under `__FRAMAC__` | WP has no threads. The orders are GenMC's ([the deque](#the-deque)). In `deque.c`, not `proof.h`: `common.c`'s CAS keeps Frama-C's builtin, as Eva analyses it (the macro took Eva from 625 alarms to 807); `closes.h`, for `posix.c`, has one of its own. |
| `land_mask`: `0 <= x & m <= m` for `x`, `m` at least 0 | axiom in `deque.c` | AND keeps no bit `m` lacks, true bit by bit. WP's bit theory bounds `x & m` only by the integer type, and Alt-Ergo can't derive it (a lemma times out). It is what keeps a masked slot index in the array. Unlike `low_bits` it can't be checked by a program: its domain is 64 bits wide. |
| `ratev_deque_push`: `bottom < INT64_MAX` | `requires` of its `room` behavior | Each push moves `bottom` by one; 2^63 pushes don't happen (292 years at 10^9 a second). |
| A deque's `slots` hold `cap` ids, apart from the struct, and one thread owns it | `requires` of `ratev_deque_init`'s `good` behavior; [DEQUE.md](DEQUE.md) | The caller's memory, which C can't check. The one-owner rule is the API's contract: WP proves one thread, GenMC one owner and the thieves. |
| Unsigned `char`, LP64 | `proof/machdep.yaml` | WP's typed model would treat `char *` and `uint8_t *` as distinct types; the driver handles bytes only as `uint8_t`. |

## Refactors made for the proof

None changes behaviour (point 3 above).

- **`release` clears a slot by `held->bytes = NULL`**, not by zeroing the struct. A free slot was already defined by
  its NULL bytes, and every reader checks that first.
- **The lent id's fields are written with `%` and `/`** (`ID_INDEX`, `ID_SLOT`, `ID_SERIAL`, `LENT_ID`), not shifts and
  masks. The divisors are powers of two, so compilers emit the same code; Alt-Ergo can't relate the bitwise form to
  the arithmetic one the invariant uses.
- **`owned` and `ratev_driver_notify` read the generation as `handle / 2^32`**, the same value as the shift.
- **`class_of` names its leading-zero count** and asserts the bound it relies on.
- **`DRIVERS` moved to `common.h`**, so the invariant can name it.
- **`push` is a table and checkers** (stage 1, above). `TAGGED` is a range of the low 32 bits instead of a bit and a
  mask, the same users; the OPENAT flag masks are 64 bits wide. `to_sockaddr` takes a typed `struct ratev_addr`, and
  `socket.c`'s three callers share `addr_in`, which copies the caller's bytes and replaced `family_of`. `fill` copies
  the payload with `memmove`, as nothing tells the proof the caller's data is no spare buffer. `enqueue` took the op
  by value and `fill` the head's metadata, so the proof knew the bytes they write aren't either; both go by pointer
  since 2.7 (512 bytes a push, [IO_URING.md](IO_URING.md)), and `enqueue`'s contract speaks of the op as it was. `check_len` negates its error as an `int64_t`:
  Frama-C gives an enum constant the enum's unsigned type, where C gives `int`.
- **take_msg's work is `take_held`**, and `owned` reads the slot's driver once into `d` (stage 2). Take copies with
  `copy_bytes`, `memcpy` outside Frama-C.
- **The pool is a stack per class in the driver**, not a list through the buffers' first bytes, and held slots and
  lent entries record their bytes' class (stage 2). One policy change: besides `SPARE_BYTES` (4 MiB) in all, at most
  `SPARES` (256) buffers of a class are kept. Classes of 16 KiB and up hit `SPARE_BYTES` first, as before; below that, a
  burst of more than 256 freed buffers of one class sends the rest back to `malloc`. CONTRACT.md says nothing of the
  pool, and no result changes. `release` frees its slot before it gives the bytes back, and `hold` marks the lent
  buffer HELD before it writes the slot: the same writes in another order.
- **`free_lent` takes the entry's index from the id** (`ID_INDEX`), the same value as the pointer difference it
  used, and puts the entry back on the free list through `unlend` (stage 3), a helper of one caller kept so the
  prover sees the invariant's frame on its own.
- **`lend` checks that the free list's next entry is UNLENT** before making it the head (stage 3, above). It always
  is; the check is there for the proof, which couldn't keep an invariant over the whole list.
- **`ratev_buf_alloc` is split**: `lent_room` grows the lent table (its `realloc`, trusted), `lend` takes the free
  entry, and `lend_out` writes the id and pointer out, each apart so its goals stay small. `ratev_buf_alloc` makes room
  before it takes a block from the pool, where it took the block first: on -ENOMEM from the growth no block is taken
  and given back. `take_buf` uses `lent_room` and `lend` too.
- **`ID_SERIAL` and `LENT_ID` nest their divisions and products** (`id / RATEV_MAX_HELD / DRIVERS`), the same values:
  three small lemmas over the nested form prove where one over the product timed out.
- **`release` states the lent-link bound first**, before its writes, where the prover finds it in a smaller context,
  and its contract says that every other held slot in use is as it was: `assigns` implied it, but `free_lent`'s
  prover took 20 s to derive it there.
- **take_buf_msg's work is `take_buf_held`** (stage 3), as take_msg's is `take_held`. It frees the op's slot with
  `release` before it lends the bytes, where it lent them first and cleared the slot after, with
  `*held = (struct held){0}`: NULL bytes already mean a free slot, and `hold` writes the whole slot when it is reused.
  The same writes, in another order, and the same results.
- **`release` gives the driver's own bytes back** instead of putting them in the pool: `take_held` calls `unpool`
  on them, `take_buf_held` lends them. `free_lent` only releases lent buffers, so it gets NULL.
- **`lend_out` writes the size too**, to `*size` unless it is NULL (`ratev_buf_alloc`'s caller passed the length
  itself). A store into the caller's memory proves only in a small context; written in `take_buf_held`, it timed out.
- **`SHARED_OK` is a macro of four conjuncts**, and `held_ok` and `lent_ok` are macros over each entry's value: the
  prover then has each part as a hypothesis of its own, and matches a write against the very term the invariant reads.

- **CLOSED is a node of its own** (`closed_stack`), not `(struct returned *)&table`, a cast ACSL refuses (row 9).
- **take_returns' drain is `free_returns`** (row 9), which takes the stack too, so its goals leave the handle table out.
  Nodes are freed through `free_node`, `free` outside Frama-C, in `ratev_buf_return` too.
- **`release` and `unpool` state frames of the lent table** their assigns already gave: `free_lent`'s prover finds
  them as ensures, not through each call's havoc.
- **Close drains with `free_returns(d, CLOSED)`** (row 10), where it called `take_returns(d, CLOSED)`: with a
  non-NULL `then`, `take_returns` always called `free_returns`, so the same code runs, without `table_ok` in the
  call's requires. Close's work under the lock is `shut`, and its first steps `drain_closed`, helpers of one caller
  apart for the proof, as `take_held` is: without the handle table's invariant in their goals, and each with few
  writes before its goals, they fit the prover.
- **Close's steps, reordered under the lock.** It was: owner 0, driver NULL, the fds' bits cleared, the drain, the
  serial kept, destroy. It is: the serial kept, owner 0, the drain, the fds' bits cleared, destroy, driver NULL. The
  owner is still the slot's first field written, so a give-back that reads it after gets -EBADF, and one that read it
  before meets CLOSED, as before. The rest is read only under `table_lock`, which close holds throughout (`notify`,
  open, and close itself), or not at all by other threads (`lent_serials`, the bitmap), so no thread sees the order.
  The proof needs it: a table store before a call left the driver's invariant, or the stored field, to a frame that
  timed out at 60 s; after the reorder each is a store with no call after it, or one store before the drain, in
  `drain_closed`. GenMC's `returns.c` (close racing two give-back threads) passes on the new order.
- **A free of a reaped lent buffer names the entry's bytes** (`destroy`): `d->lent[h->lent - 1].bytes`, where it
  named the slot's `h->bytes`. The same block, and the same pointer but
  for `push_buf_at` (2.7), whose slot points into it: `enqueue` ensures the slot's bytes lie in the
  entry's (`lent_at`), and neither changes while the entry is HELD. Tried as invariants instead, that equality in `lent_linked` and the tables' offsets
  in `shape` put goals of `free_returns`, `unpool` and `take_held` past 60 s in the full run; the offsets are in
  `slot_ok` now, which only owner calls' requires read.
- **`free_lent` states that the held and lent tables' sizes stay**, and `free_returns` asserts, before the busy ids
  stay busy, that each such id's entry and op phase are as they were. At stage 3's end `free_returns`' assert that no
  id became lent was flaky: the same code timed out at 60 s in one run of three, in about 20 s otherwise, as
  Alt-Ergo's times vary between runs of one goal. With both, the drain's slowest goal is 12 s in each of three runs.
- **`destroy` frees the spare stacks by index, from the bottom**, where it popped each (`--d->spares[k]`): the same
  blocks freed, in another order, and nothing written to the driver it is about to free, so its contract writes
  nothing. Its frees go through `free_block`, `free_held` and `free_lents`, `free` outside Frama-C.
- **The backends' hooks' contracts sit before `destroy`**, with the libc shims, so `destroy` sees `backend_close`'s.

## What is left

In the order it will be done:

1. **Row 9's last trusted part**, `take_returns`' `table_ok`: a frame over every other driver that may fit once the
   invariant gives each driver's blocks distinct base addresses, or with the ghost owners of item 2. Tried again in
   row 10: proving every clause of `take_returns` but `table_ok` (`-wp-prop=-`) still times out at 60 s on three
   goals, as `table_ok` is a hypothesis of each; and close keeping `table_ok` across its own two stores into the table
   timed out the same way, so close, like the other owner calls, ensures its own slot's `slot_ok`, not `table_ok`.
2. **One owner per block.** `SHARED_OK` says each held slot's, lent entry's and spare's bytes are the driver's to
   write and apart from its struct and tables (`buf_in`). It doesn't say they are apart from *each other*: nothing in
   the invariant rules out one block in two held slots, in a held slot and a LENT entry, in two lent entries, or on
   a spare stack and in a table. So the proofs show that each function keeps every block valid and every link
   between slots and entries, but not that no block has two owners. That is a gap in every function's proof, not
   take_buf's alone: `unpool` could push a block a lent entry still has, and its contract wouldn't object. By
   reading the code: `pooled` gives a block that is in no table (a new one or a spare it pops), `release` and
   `unlend` take one out of its table before `unpool` or `lend` puts it elsewhere, and `take_buf_held` frees the slot
   before it lends its bytes (above), so no step puts a block in two places. Stating that as an invariant takes a
   pairwise `\separated` over the held table, the lent table and the spare stacks, a quantifier over two indexes in
   every goal; the whole-list invariants of stage 3 (`lend`, above), which quantify over one index, already made
   goals of functions that never touch the list time out at 60 s.
   **Open, with an attempt kept.** [`make scope`](#ownership-every-sequence-in-a-small-scope) checks it up to a bound. A proof
   by a ghost owner per block, written by the few functions that move one, so that each goal reads one owner and not
   every pair, is on the branch `ownership-proof`, unmerged: every goal proved on 2.7, but its mutants were not rerun there.

Not planned for WP: `uring.c`, `epoll.c`, `kqueue.c` and `iocp.c` talk to the kernel through structs that would need
modelling first (`uring.c` is explored instead, [below](#the-simulated-kernel)), and the concurrent parts are a model checker's (GenMC, [below](#concurrency-the-lock-free-code-under-genmc)), not WP's.

## The simulated kernel

`make sim` runs the real `uring.c`, `common.c` and `posix.c` over an io_uring written for it (`proof/sim`), and goes
through **every** sequence of a scenario's calls and of the kernel's choices, up to the scenario's bounds. After each step it
checks what [CONTRACT.md](CONTRACT.md) promises. It is an exhaustive check to a bound, **not a proof**: a bug that
needs one more op, or something the simulated kernel never does, is out of its sight.

```sh
make sim                                   # every scenario, then every mutant: about 3 minutes on 4 cores
make sim-names                             # every scenario, checking the state names too: about 11 minutes on 6 cores
make sim-real                              # the kernel's table against this machine's kernel
build/sim/sim zc_close -r '1 0 1.0.1 5'    # replay a trace that a failure printed
```

### How it works

- **The driver is unchanged.** `sim.c` includes its three files with the system calls, `malloc` and the mutex as macros
  of `kernel.h`'s. The simulated kernel has the rings, a file table where a closed number may name another file, and
  the memory the driver allocates.
- **The kernel's behaviour is a table**, `outcomes.h`: how each opcode may end and in which state of the request, what a
  cancel may find, what an enter may refuse, each row with its source. The explorer takes every row that fits, at
  every point: a completion before or after any call and in any order, short counts, errors, a cancel that comes too
  late, a request that a worker already runs, a SEND_ZC's notification before or after its result, an enter that takes part of
  the queue or none, a signal, a full CQ, a refused MSG_RING. There are no peers and no socket buffers: a
  peer may be anything, so a receive may give any count at any time, which allows more than two
  finite sockets would, in fewer states.
- **The table is checked against Linux.** `make sim-real` (`real.c`) runs random requests, with cancels, closes and
  peers that hang up, and fails on a completion no row allows. Over 100,000 rounds there was none. While it was written it showed eight behaviours that the table lacked or had wrong, and
  one was a bug (below). On Linux 7.3.9 it has seen every row but four: a SEND's -ENOMEM, a SEND_ZC's -ENOMEM with no
  notification, a notification before its result, and a TIMEOUT cancelled as it fires. Those rest on their source. It isn't
  in CI, whose kernels are older.
- **Depth first, over states.** A step is one call or one completion. From a saved state it runs again once for each list of
  choices, so a state is reached once, not once per path. States are known by a 64-bit hash of what the driver, the
  kernel and the caller can still tell apart (`canon`): at 5 million states two different ones share a hash with a chance
  of about 1 in 1.5 million. `make sim-names` checks that states with one name have the same successors.
- **What is left out as equal.** The kernel completes requests only right before a call that looks (a wait, a reap, a
  close, a notify): a push or a take in between doesn't look at the CQ, so the other orders give the same states.
- A failure is searched for again, one step deeper at a time, and printed as a shortest trace to replay.

### What it checks

Between any two calls, and inside them where the kernel sees it: no SQE nobody pushed, none twice, each with the bytes, length and offset
pushed; no op on another file than the one its fd named at push; no memory freed, lent or given to another op while the
kernel has it; `take` gives -EBUSY until then and the arrived bytes, and no others, after; each op completes once, under its
user, with the kernel's result as the contract translates it, and -ECANCELED only if something cut it; a CANCEL reaches its target and no
other op; no op waits on after its CANCEL ran, or after a CLOSE of its fd number; a CLOSE cuts off no op of another number, a dup's, or of the file that had the number before; every notify ends the next wait that may block; a wait never holds
what is ready past its bounds; an fd that came with a message is closed, and none of the caller's; no SIGPIPE; drain
ends whenever the ops left can be cancelled, and leaves nothing; close frees every buffer but those the kernel has and the lent ones.

`ratev_driver_poll` is watched inside: `sim.c` stands between `common.c` and the two hooks, so what a wait owes is checked as it returns, what
a reap must give as it starts, and the call's own result against both: one wait and one reap, and an error only with nothing reaped.

### Bounds

Four SQEs in each. *Pushes* counts CANCELs and CLOSEs too; *faults* are errors, refusals and signals of the kernel's;
*reuse* is another file taking a closed number. Waits and reaps have no bound: a sequence of them ends when it makes no new state.

| Scenario | Calls | Pushes | Notifies | Faults | Reuse | CQ | States | Steps | Depth |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `zc` | SEND_ZC, CANCEL, `ratev_close`, close | 3 | 0 | 1 | 1 | 4 | 1,799,064 | 47,278,661 | 25 |
| `zc_refused` | the same | 2 | 0 | 3 | 1 | 4 | 285,564 | 6,898,656 | 22 |
| `zc_close` | SEND_ZC, CLOSE, close | 3 | 0 | 1 | 1 | 4 | 4,873,746 | 130,775,783 | 25 |
| `zc_close_refused` | SEND_ZC, CLOSE | 2 | 0 | 3 | 1 | 4 | 128,834 | 2,255,206 | 21 |
| `zc_drain` | SEND_ZC, RECV, drain | 2 | 0 | 1 | 0 | 4 | 2,227 | 2,847,885 | 16 |
| `wake` | NOP, notify, polls, `ratev_driver_poll`; the indices wrap past 2^32 | 2 | 3 | 1 | 0 | 4 | 7,919 | 879,860 | 20 |
| `wake_eventfd` | the same with `RATEV_URING_OFF=msg_ring`, close | 2 | 3 | 1 | 0 | 4 | 5,693 | 915,048 | 21 |
| `wake_gauged` | `wake` and POLL, with the clock of blocked time running (`ratev_driver_info`) | 2 | 3 | 1 | 0 | 4 | 26,519 | 3,413,755 | 20 |
| `timed`, `timed_old` | NOP, RECV, `wait_min`'s bounds, `ratev_driver_poll`; the second with no `min_wait_usec` | 2 | 1 | 1 | 0 | 4 | 7,524 each | 436,348 at most | 12 |
| `timed_gauged` | `timed` with the clock running | 2 | 1 | 1 | 0 | 4 | 7,208 | 422,796 | 12 |
| `polls` | POLL, READABLE, RECV, CLOSE, CANCEL, `ratev_driver_poll` with room for one and for all, close; errors unasked | 2 | 1 | 1 | 1 | 2 | 692,138 | 40,219,884 | 21 |
| `overflow` | NOP, SEND_ZC, reaps of one; the indices wrap | 3 | 1 | 1 | 0 | 2 | 2,820,087 | 72,741,985 | 29 |
| `streams` | READ, WRITE, RECV, SEND, CONNECT, READABLE, SHUTDOWN, CANCEL, close; short counts, signals | 2 | 0 | 1 | 0 | 4 | 13,978 | 177,341 | 12 |
| `cuts` | RECV, a Unix CONNECT, READABLE, CLOSE, CANCEL, two files | 3 | 0 | 0 | 1 | 4 | 1,956,359 | 37,057,834 | 20 |
| `reused` | RECV, POLL, CLOSE, `ratev_close`; ops left on a number that another file has now | 3 | 0 | 0 | 1 | 4 | 405,877 | 8,774,233 | 21 |
| `dups` | RECV, POLL, READABLE, CLOSE, CANCEL; one file with two numbers | 3 | 0 | 0 | 1 | 4 | 1,013,199 | 18,322,611 | 20 |
| `close_full` | RECV, CLOSE on a full queue that the kernel may refuse | 4 | 0 | 1 | 0 | 4 | 3,770,727 | 81,669,430 | 23 |
| `datagrams` | SENDTO, RECVFROM, RECV_DGRAM, SENDMSG, RECVMSG, CANCEL; short counts | 2 | 0 | 1 | 0 | 4 | 28,501 | 316,979 | 18 |
| `unix` | CONNECT, SEND, SENDTO, SENDMSG to Unix datagram sockets that may be full, RECVFROM, CANCEL, `ratev_close` | 2 | 0 | 1 | 1 | 4 | 196,165 | 8,592,426 | 60 |
| `unix_reused` | SEND, CANCEL, `ratev_close`; a stream's number names a datagram socket next | 2 | 0 | 0 | 1 | 4 | 15,795 | 873,143 | 54 |
| `unix_drain` | `unix`'s ops, CANCEL, drain | 2 | 0 | 0 | 0 | 4 | 3,267 | 2,671,945 | 31 |
| `interrupted` | WRITE, CONNECT, CLOSE, CANCEL, `ratev_close`, with two signals | 2 | 0 | 2 | 1 | 4 | 89,768 | 1,517,795 | 18 |
| `interrupted_drain` | WRITE, CONNECT, drain, with two signals | 1 | 0 | 2 | 0 | 4 | 96 | 60,092 | 10 |
| `recvmsg` | RECVMSG with fds sent along | 2 | 0 | 1 | 1 | 4 | 27,102 | 323,028 | 15 |
| `files` | OPENAT, FSYNC, STATX, FTRUNCATE, ACCEPT, CLOSE, CANCEL | 2 | 0 | 1 | 0 | 4 | 11,967 | 127,938 | 13 |
| `lent` | SEND_ZC, RECV, SEND, plain and lent, at two offsets, CANCEL, close | 2 | 0 | 1 | 0 | 4 | 309,429 | 7,456,501 | 26 |
| `twins` | RECV, TIMEOUT, ops sharing a user, CANCELs of the driver's users | 3 | 1 | 0 | 0 | 4 | 310,571 | 6,175,605 | 22 |
| `drains` | RECV, SEND, TIMEOUT, CONNECT, READABLE, drain | 2 | 0 | 1 | 0 | 4 | 2,785 | 4,445,137 | 13 |

18.8 million states and 488 million steps in all. A CLOSE may also name an fd with no file. The kernel's CQ is twice its SQ; it is smaller here (4 and 2), so that it overflows sooner.

### What it found

- **An op to a Unix socket with no room was never cut off.** A CONNECT to a full backlog, or a SENDTO or SENDMSG to a
  full datagram socket, outlived the CANCEL or the CLOSE pushed right after it, and a drain never ended. `sim-real` met it (a cancel gave -ENOENT and the
  request stayed), and it reproduced through the driver every time. Fixed in `uring.c`; [ISSUES.md](ISSUES.md), kernel 2;
  driver_test's `cut_full_peer`.
- **What it could not find.** That an interrupted op ended with -ECANCELED or -EINTR though nobody cancelled it, and that a
  datagram arrives empty ([ISSUES.md](ISSUES.md), kernel 3), were found on the real kernel: the table said neither happens. It
  has both now, and the code that handles them is explored like the rest.
- **The notify eventfd's READ wrote into the driver's struct**, which close frees while the kernel still has the request. By the
  kernel's source no write can come that late, so it is a hole in the rule and not a seen failure; it writes to
  static memory now.

### Mutants

Each of the 107 rows of `proof/sim/mutants.tsv` is a bug put into the driver, which its scenario must find. The first 15
undo the fixes made to `uring.c` in 28cf55a, 421b9ce, f186468, 012f10f and 65f1623, all found by hand or by the fuzzer before the simulator existed: a SEND_ZC sent again
to a reused number ("SEND #0, pushed on file 0, reaches file 1", 5 steps), escaping its CANCEL (4 steps) or a drain ("drain waits for good", 2 steps),
a lone notify lost over a poll and a reap (3 steps). Three undo the fixes above, and the rest are seeded.

### Adding an op

`sim` refuses to run while an opcode of `ratev.h` is in no scenario. A new one is a row of `KOPS` and its results in `OUTCOMES`
(`outcomes.h`), a function in `kernel.h`'s `EFFECTS` if it moves bytes or files, its bit in a scenario's `ops`, and a row of `ASKS` in `real.c`.

### What the model leaves out

- **Everything past the bounds**: four or more ops, two drivers, several reused numbers, queues longer than four.
- **Memory orders and threads.** The steps are sequential. Another thread notifies, or closes and reopens the fd of a
  SEND_ZC being sent again, only where the owner is in a system call; the ring's atomics are GenMC's, below.
- **Out of memory and out of fds** in the driver itself, open's fallbacks, fork, `ratev_buf_return` from another thread, and the socket
  helpers: driver_test's, Eva's and the proofs'.
- **Requests the kernel drops**: a CQE lost when the kernel has no memory for an overflowed one (-EBADR).
- **Links but CLOSE's**, SQPOLL, IOPOLL and every feature `uring.c` doesn't use.
- **Which errors.** One error stands for every other the driver treats alike.
- **Mistakes of the caller's**: closing an fd that a queued op names, and an op pushed after a CLOSE on its number.
- **Time.** A bound may pass at any moment, so how long a wait takes isn't checked, only that it may end.
- **epoll.c**, which this simulator doesn't run.

## Concurrency: the lock-free code under GenMC

WP proves sequential code; the driver also has code that other threads, or the kernel, run at the same time. [GenMC](https://github.com/MPI-SWS/genmc) checks that part: a stateless model checker for C11 that runs a small program in every execution its memory model allows, and reports failed asserts, races on plain memory, use after free and double free. It checks small bounded harnesses, not the unbounded driver, so what it shows is: no bug in any interleaving at these bounds.

`make genmc` (`GENMC=` the binary) runs every harness, then every mutant, and fails if a harness finds an error or a mutant survives. About six minutes on one core, most of it the deque's (its harnesses and mutants are in [The deque](#the-deque)).

### Setup

- GenMC **v0.20.0** (commit fab5bba), the latest release, built from source with LLVM 20.1.8 (`cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/usr/lib64/llvm20/lib64/cmake`).
- Memory model **RC11** (`--rc11`, GenMC's default), which is C11's with no out-of-thin-air values.
- Flags pinned in `proof/genmc/check.sh`: `--disable-estimation --disable-function-inliner -- -std=c11 -DRATEV_TEST_HOOKS -include cas.h`. GenMC's inliner never finishes on `uring.c` with `common.c`, so it is off for every harness.
- `cas.h` makes the driver's weak CASes strong. GenMC explores a weak CAS's spurious failures, so a loop around one has endless executions. Making them strong is sound for these loops: each one retries with the value its CAS read, so a spurious failure only means a slower thread, an interleaving GenMC already explores.

### What is checked

The harnesses are in `proof/genmc/`. Four of them `#include` the real `common.c` (and `uring.c`), so GenMC checks the code that ships, not a copy. `harness.h` swaps in an allocator: blocks of 64 bytes or less come from a pool that hands back the last freed block first, so a freed address is reused at once and an ABA would show, and freeing a block that isn't live fails. Larger blocks use GenMC's own malloc, where GenMC catches use after free.

| Harness | Code | Threads and bounds | Checked in every execution | Executions |
|---|---|---|---|---|
| `returns.c` (2.4 lease return stack) | real `common.c`: `ratev_buf_return`, `take_returns`, `owned`, close | owner: two lent buffers, one owner call (drains the stack), close. Two threads give back three ids: buffer 0, buffer 1, then buffer 0 again (a double give-back racing the first) | each give-back gives 0 or -EBADF; a buffer is freed exactly when one of its give-backs gave 0, and never twice; one whose give-backs all gave -EBADF stays allocated (a LENT buffer at close); every stack node is freed (no lost id); `ratev_test_dropped_returns` counts exactly the extra give-backs; no races. Node addresses are reused straight away, so an ABA on the head is possible in the model | 20,100, 43 s |
| `notify.c` (notify from another thread) | real `common.c`: `ratev_driver_notify`, open, close, `owned` | owner: open, look for the wake, close, open again (same slot, next generation). Notifier: write a message, notify the first handle twice | an owner that sees the wake sees the message written before the notify; notify never touches a closed driver (no use after free); a notify on the closed handle gives -EBADF and never wakes the driver that took its slot | 10 |
| `closes.c` (closes side by side) | real `closes.h` + `common.c`: `ratev_close`, `begin_close`, `stop_closes`, `await_closes`, open, close; the file table is a model | a thread closes one fd twice, the second time by mistake. Owner: open a driver, which may get the number, and close it | no close ever hits the fd of a driver that open gave, until its own close, and open gives one though a close hit it halfway; seven mutants, two of them a seq_cst made weaker, caught. That a resend keeps clear of a close by the same means is `make sim`'s (`zc`) | 480 |
| `ring.c` (io_uring ring indices) | real `uring.c` + `common.c`: `free_sqes`, `next_sqe`, `submit`, `reap`, open, wait, close | owner: three NOPs with waits and reaps over two SQEs and one CQE, so both rings wrap while ops are in flight. A kernel thread consumes SQEs (acquire `sq_tail`, release `sq_head`) and posts CQEs (acquire `cq_head`, release `cq_tail`) | no race on any SQE or CQE byte: the driver never fills an SQE the kernel may still read, and never reads a CQE before its tail store; the kernel gets each op once, as pushed; the owner reaps each completion once, with the kernel's result | 606 (+490 blocked) |
| `wake.c` (2.6, notify by MSG_RING) | real `uring.c` + `common.c`: `backend_notify`'s wake states, `reap`'s MSG_RING row, `wait`'s owed wake, open, close | notifier: notify three times or, as a race goes, once (each posts its CQE from its own thread, as `IORING_REGISTER_SEND_MSG_RING` does, by the CQ's protocol). Owner: a wait that may block and a reap meanwhile; once the notifier is done, a wait with `min_complete` 0, a reap, a wait bounded by 0 ns, then the wait that may block. Until the fix of the wake lost to a poll it always sent three, whose skips hid the loss of one alone | no wake is lost: if a notify began after the owner's first wait returned, the last one either finds a CQE or doesn't block (a notify whose CQE a reap took since that wait, or one skipped while a CQE was posted, is owed); notifies coalesce: at most two wake CQEs unreaped (two CQEs, which a third post would overrun) | 44 (+12 blocked) |
| `routing.c` (IOCP router epoch) | **a model** of `iocp.c` (Windows only) | router: two completions of driver d, one batch each, either repost possibly failing onto d's `pending`. Owner: close d (NULL store, wait out an odd `routing`, drain the port and `pending`, free), then open e on the same entry | nothing touches d after it is freed; each record is freed exactly once, by close (posted or pending) or by the router (an orphan); e never gets d's records | 29 |

The io_uring kernel thread runs beside the owner, as with SQPOLL, not only inside `io_uring_enter`: that is the least the driver may assume. The fake syscalls (`setup`, `register`, `enter`, `mmap`) are in `fake_ring.h`, which `ring.c` and `wake.c` share. Its CQ has one entry, smaller than a real kernel's, so the third CQE lands in a slot the owner may still be reading. The protocol is the same at any size.

`routing.c` is a model, not the real code. `iocp.c`'s protocol is woven through Win32 calls (`GetQueuedCompletionStatusEx`, `PostQueuedCompletionStatus`, `SwitchToThread`), and pulling it out would add single-use helpers to a file that only CI's Windows job compiles. Instead each atomic step in the model is `iocp.c`'s, with the same ordering, and the model quotes that line in a `// iocp.c:` comment. `check.sh` fails if any quoted line is missing from `iocp.c`, so the model can't drift from the code without notice. The OS's ports are modelled as seq_cst stacks: a port is a kernel object, and posting and dequeuing are syscalls.

### Mutants

A harness that can't fail proves nothing. Each mutant below is a `sed` on a copy of the sources (`check.sh`, `mutant` lines). GenMC must report it, and an edit that matches nothing fails the run. All 23 are caught:

| Harness | Mutant | GenMC reports |
|---|---|---|
| returns | `ratev_buf_return`'s CAS release → relaxed | race (the owner reads the node's id) |
| returns | `take_returns`'s exchange acquire → relaxed | race |
| returns | the give-back ignores CLOSED | assert (a node lost or followed past close) |
| returns | close leaves the stack NULL instead of CLOSED | assert (a give-back gives 0, then nothing frees it) |
| notify | notify without the table lock | race on the table slot |
| notify | notify skips the generation check | assert (the stale handle wakes the new driver) |
| notify | the model's eventfd add relaxed (the OS side, so the message check is live) | race on the message |
| ring | `submit`'s `sq_tail` store release → relaxed | race on an SQE |
| ring | `free_sqes`'s `sq_head` load acquire → relaxed | race (an SQE reused under the kernel) |
| ring | `reap`'s `cq_tail` load acquire → relaxed | race on a CQE |
| ring | `reap`'s `cq_head` store release → relaxed | race (the kernel overwrites a CQE being read) |
| ring | `free_sqes` counts one SQE more than is free | assert (an unconsumed op overwritten) |
| wake | a notify that finds one posted owes nothing (`NEXT_WAKE[WAKE_POSTED]` stays POSTED) | assert (the last wait blocks on an empty CQ) |
| wake | wait ignores the owed wake | assert (the same) |
| wake | a wait that can't block uses the wake up | assert (the same) |
| wake | a wait bounded by 0 ns uses the wake up | assert (the same) |
| wake | reap owes nothing for a notify that no wait ended for | assert (the same) |
| wake | every notify posts, no coalescing | assert (a third CQE with two unreaped) |
| routing | the batch's odd add seq_cst → relaxed | use after free |
| routing | close's NULL store seq_cst → release | use after free (store buffering: both sides need seq_cst) |
| routing | close doesn't wait out the odd batch | use after free |
| routing | the router skips the serial check | assert (e gets d's record) |
| routing | the batch's even add seq_cst → relaxed | use after free |

The first run caught a weak harness: `ring.c` had two CQEs, and the `cq_head` mutant survived, because the owner's next `sq_tail` store ordered its CQE reads before the kernel's next CQE anyway. With one CQE the kernel posts while the owner is still reaping, and the mutant is caught.

### Results

No bug was found: all five harnesses pass under RC11. Run once by hand under IMM (`--imm`, the hardware-level model), `returns.c`, `notify.c` and `routing.c` pass too (`returns.c` in 9 minutes), and `ring.c` ran out of its 10 minutes. IMM isn't part of `make genmc`.

### What is not covered

- **Bounds.** Two or three threads, two or three ids, two SQEs, one CQE, two router batches. Four give-backs instead of three would take most of an hour.
- **`routing.c` is a model** of `iocp.c`, kept in step with it only through the quoted lines.
- **The OS.** The kernel's side of io_uring, eventfd and IOCP ports are assumed to behave as the harnesses model them (acquire and release on the ring indices, seq_cst syscalls). The real `io_uring_enter` is a full barrier, which only adds ordering.
- **Reopen during a give-back.** The window CONTRACT.md §6 describes, where a driver opens on the slot between a give-back's two reads, isn't in `returns.c`. Its outcome (the old id misses the new serials and is dropped) rests on serials, a sequential argument.
- **The other backends' atomics.** `epoll.c`'s `chosen`, written once under the table lock, and kqueue's code, which has no lock-free part of its own.
- **Liveness.** Executions where the kernel thread falls behind are dropped (`__VERIFIER_assume`), not failed: GenMC checks safety only. `close`'s wait for a batch to end is not shown to terminate.
- **Weak CAS spurious failures** are left out (`cas.h`, see above).

### CI

The `genmc` job in `.github/workflows/ci.yml` builds GenMC v0.20.0 against Ubuntu 26.04's LLVM 20 (26.04 for kernel headers that know io_uring's 6.10 names), caches the build keyed by tag and LLVM, and runs `make genmc`. GenMC's `CMakeLists.txt` unsets `LLVM_DIR`, so `CMAKE_PREFIX_PATH` is what picks the LLVM; without it the build finds the runner's default LLVM.

## The deque

`deque.c` ([DEQUE.md](DEQUE.md)) is Chase and Lev's work-stealing deque in the C11 form of Lê et al. (PPoPP 2013),
with a fixed array. It is proved in two halves, as the driver's lock-free code is: WP proves what one thread sees,
GenMC that the memory orders make that hold for an owner and its thieves.

### WP: the sequential contracts

`make prove` runs `PROVE_DEQUE_FCT` over `deque.c`, in the Typed model with `-wp-rte`: 198 goals, all proved, the
whole run in about 5 s. Each function's contract is a set of complete, disjoint behaviors over `deque_ok(q)`: `q` valid,
its `mask` below `RATEV_DEQUE_MAX_CAP`, `slots[0 .. mask]` valid and apart from `q`, and
`0 <= top <= bottom <= top + mask + 1`.

| Function | Behaviors | What each ensures |
|---|---|---|
| `ratev_deque_init` | `bad` (NULL `q` or `slots`, or `cap` not a power of two in 1 .. 2^24), `good` | `bad`: -EINVAL, nothing written. `good`: 0, `deque_ok`, empty, `mask == cap - 1`, `slots` as given |
| `ratev_deque_push` | `null`, `full` (`bottom - top == mask + 1`), `room` | `full`: -EAGAIN, nothing written. `room`: 0, `deque_ok`, `bottom` one more, `slots[old bottom & mask] == id`, and only that slot and `bottom` written |
| `ratev_deque_pop` | `null` (NULL `q` or `id`), `empty`, `last` (one id), `more` | `empty`: -EAGAIN, `top` and `bottom` as they were. `last`: 0, `*id` the slot below `bottom`, then `top == bottom ==` the old `bottom`. `more`: 0, the same id, `bottom` one less, `top` as it was |
| `ratev_deque_steal` | `null`, `empty`, `some` | `empty`: -EAGAIN, nothing written. `some`: 0, `*id == slots[top & mask]`, `top` one more |
| `ratev_deque_len` | one | NULL: 0; else `bottom - top` |

Every behavior also says what it leaves (`top` unchanged in pop's `empty` and `more`, say): a caller sees the union
of a call's behaviors' `assigns`, so without it a pop that found the deque empty would look to have moved `top`.
`proof/deque_seq.c` checks the contracts are strong enough to use: `round_trip` pushes an id and pops it back, finds
the deque empty, pushes it again, steals it back, and finds it empty again, and WP proves each step's result from the
contracts alone (`PROVE_DEQUE_SEQ_FCT`, 53 goals, all proved).

`make prove-vacuity` puts `assert \false` first in each of the six: none is proved. For the five deque functions the
probe is weak, as their requires allow a NULL `q`; `round_trip`'s requires `deque_ok` outright, so its probe is the
one that shows `deque_ok` is satisfiable, and that `land_mask` (below) contradicts nothing WP knows.
The smoke tests find five statements dead, all behind a race one thread can't lose (`proof/doomed.tsv`).

What WP doesn't show: that the ids in `[top, bottom)` sit in distinct slots, which needs `mask + 1` a power of two and
`x & mask == x % (mask + 1)`, a law over all 64-bit `x` no prover here has. So the contracts state each operation's
slot, not the order of several ids; the order (LIFO pop, FIFO steal, across wrap-around) is `deque_test.c`'s scripts'
and GenMC's `deque_wrap.c`.

Its trusted parts are in [What is assumed](#what-is-assumed): the fence and CAS stand-ins, the axiom `land_mask`,
2^63 pushes, and the caller's memory.

**Mutants.** 22 rows of `proof/mutants.tsv` (`deque_*`), all killed:

| Function | Mutants (each killed) |
|---|---|
| `ratev_deque_init` | accept `cap` 0; accept up to twice the maximum; accept any `cap` (drop the power-of-two test); accept NULL `slots`; start with `bottom` 1; `mask = cap` |
| `ratev_deque_push` | no NULL check; fill one past capacity; refuse one early; write the next slot; move `bottom` by 2 |
| `ratev_deque_pop` | accept a NULL `id`; leave `bottom` lowered when empty; read the slot at `top`; skip the last id's CAS; leave `bottom` lowered after it |
| `ratev_deque_steal` | accept a NULL `id`; read past an empty deque (`t > b`); read the next slot; move `top` by 2 |
| `ratev_deque_len` | report `mask` when full; no NULL check |

Two changes WP can't catch, as they differ only when another thread runs, are GenMC's below: pop keeping a last id
it lost to a thief, and steal reading its slot after its CAS.

### GenMC: the memory orders

Three harnesses in `proof/genmc/`, each including the real `deque.c` through `deque.h`, which holds what they share.
Ids are 1 .. IDS, each with a plain `int` payload the owner writes before pushing it and whoever takes the id reads:
a missing release or acquire shows as a race on it. Each thread logs what it took; once all are joined the owner pops
the rest, and each id must have been taken exactly as often as its push succeeded (once or never), and no other id at
all. Every result code must be one the API lists.

| Harness | Threads and bounds | What it is for | Executions (RC11) |
|---|---|---|---|
| `deque_last.c` | owner: push 1, pop. One thief: one steal, then len. Capacity 2 | the classic race for the last id: the owner's pop against a steal; and `len` amid a pop, which may read `bottom` below `top` | 25 |
| `deque_steal.c` | owner: push 1, push 2, pop, push 3, pop. Two thieves, two steals each. Capacity 4 | steals racing each other on `top`, and the owner's pops racing them for the last id | 64,163, 12 s |
| `deque_wrap.c` | owner: push 1 .. 3, pop, push 4. One thief, two steals. Capacity 2 | wrap-around: `bottom` passes the array twice, a push may find it full (the id is then never taken), and a slot is reused right after a steal frees it, while that steal may still be reading it | 87 |

All three pass. `make genmc` runs them after the driver's, and then their mutants, all 12 caught:

| Harness | Mutant | GenMC reports |
|---|---|---|
| deque_last | push's `bottom` store release → relaxed | assert (a payload or id not yet visible) |
| deque_wrap | pop's claim of `bottom` (its decrement) release → relaxed | assert |
| deque_steal | pop without its seq_cst fence | assert (an id taken twice) |
| deque_wrap | pop's fence seq_cst → acq_rel | assert |
| deque_wrap | pop reads `top` before it claims `bottom` | assert |
| deque_last | pop keeps the last id though its CAS lost | assert (taken twice) |
| deque_steal | steal without its seq_cst fence | assert |
| deque_wrap | steal's fence seq_cst → acq_rel | assert |
| deque_last | steal's `bottom` load acquire → relaxed | assert |
| deque_wrap | steal reads its slot after the CAS | race (the owner reuses the slot) |
| deque_wrap | push fills one past capacity | assert (an id overwritten, lost) |
| deque_last | `len` takes `bottom` below `top` for a full deque | assert |

The second row is why pop's decrement is release. The paper's push ends with a release fence and a relaxed store of
`bottom`, and that fence also covers pop's later relaxed stores of `bottom`; this push stores `bottom` with release
instead (TSan models no fences: [DEQUE.md](DEQUE.md#what-is-proved)), so a thief that reads pop's decrement must
synchronise with it to see the ids below.

**Not caught.** Six weakenings pass every harness under RC11, and are kept as the paper has them: push's `top` load
acquire → relaxed, steal's `top` load acquire → relaxed, and pop's and steal's CAS seq_cst → relaxed or acq_rel.
Run once by hand under IMM (`--imm`, the hardware-level model, which allows load buffering where RC11 doesn't), the
three harnesses pass, steal's CAS relaxed is caught (`deque_wrap.c`, a race), and the other five still pass. A
reading, not a result: in the paper the array can grow, and these orders keep a thief off a buffer the owner
replaced; with a fixed array of atomic slots, CASes on `top` alone settle who takes each id. So they are not shown to
matter here, and not weakened either: the paper's proof covers them, and nothing here covers the weaker form.
They cost nothing on x86 (an acquire load is a plain load; every CAS is `lock cmpxchg`).

### What is not covered

- **Bounds.** One owner, one or two thieves, at most four ids and five owner operations. The deque's state is two
  counters and the slots, so these cover each pair of operations meeting; longer runs are `deque_test.c`'s stress
  test (one owner, seven thieves, 200,000 ids) under TSan.
- **Liveness.** A steal can lose every race (`-EBUSY`) for ever; nothing here shows a thief makes progress.
- **The caller's half of the contract**: one owner, the memory valid. Neither can be checked.
