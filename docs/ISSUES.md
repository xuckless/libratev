# Kernel and proof tool issues

Problems met in the kernel and in the tools that prove the driver. Each entry has what happened, a repro or a pointer, and whether it was filed upstream. They were met while building [ratio](https://github.com/xuckless/ratio), a runtime on this driver, whose own [ISSUES.md](https://github.com/xuckless/ratio/blob/main/ISSUES.md) also lists its Rattle issues.

## Kernel issues

1. **An accept submitted while another accept on the same socket is being cancelled can miss its wakeup** (Linux 7.3.9, with or without `DEFER_TASKRUN`/`SINGLE_ISSUER`). Repro: push ACCEPT(a1) and submit; then in one submit push CANCEL(a1), ACCEPT(a2) and a loopback CONNECT to the socket. a1 ends with -ECANCELED, the connect succeeds, and a2 never completes; the connection waits in the backlog until another arrives. If the connect comes after the cancel's completion, a2 works, and so does arming a2 during the cancel. So the connection's wakeup reaches a1 before its teardown, and a1 dies without passing it on: io_uring waits for accept exclusively. Making the listener O_NONBLOCK doesn't help: io_uring arms the wait anyway.

   **Worked around:** ACCEPT is sent with `IORING_ACCEPT_DONTWAIT` (Linux 6.10+) and returns -EAGAIN at once, and a binding's accept (ratio's `TcpListener::accept`) then waits on READABLE, a non-exclusive `POLL_ADD`. Every waiter wakes, so a cancelled one can't swallow the wakeup. `driver_test` runs the race as a regression row. Reported as [axboe/liburing#1704](https://github.com/axboe/liburing/issues/1704).

## Proof tool issues

Problems met in the tools that prove the C driver (Frama-C WP, `make prove`, [DRIVER_PROOFS.md](DRIVER_PROOFS.md)). None is reported yet: the Why3 tracker is on Inria's GitLab, which needs an account.

1. **Z3 4.16.0 through Why3 1.8.2 proves false goals.** Why3 1.8.2 doesn't know Z3 4.16, so `why3 config detect` gives it the `z3_487` driver ("unrecognized version"). In that setup Z3 proves `(uint32_t)id == 5 ⇒ \false` and `(id & 1023) == 5 ⇒ \false`, and it "proves" that a loop with no variant terminates. Alt-Ergo 2.4.3 and CVC5 1.3.4 reject all three. Found when a mutation check passed that shouldn't have: a claimed 276/276 result for `common.c` leaned on Z3 for 80 goals and was withdrawn. Found with Frama-C 33.0 on Fedora 44, whose packages ship this Z3 and Why3 pair. Repro: [proof/z3_unsound_repro.c](../proof/z3_unsound_repro.c).

   **Worked around:** `make prove` and CI use Alt-Ergo and CVC5 only. Every claimed proof must also pass a vacuity probe (an `assert \false` at entry must fail) and per-clause mutants. To report: to Why3 (`gitlab.inria.fr/why3/why3`), that an unrecognized newer Z3 gets a driver under which it is unsound, rather than being refused or warned about loudly.
2. **WP made contracts that need a live driver vacuous.** With the global `table` kept as a plain value (WP's default for a global whose address is never taken), the invariant's "this slot holds a live driver" became contradictory, so a contract assuming it proved anything: `owned` without its generation or owner check still "proved". `-wp-alias-vars=table` and dropping the `\separated(p, &global)` clauses fixed it; the vacuity probe now guards against it coming back. Likely a modelling interaction rather than a bug, so the thing to report, if anything, is that WP gives no warning when a function's hypotheses are inconsistent.
