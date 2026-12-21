# ratev_deque: a proved work-stealing deque

`ratev_deque.h` and `deque.c` are libratev's optional second module: a lock-free work-stealing deque of 64-bit ids,
for a runtime's per-worker run queues. It needs nothing of the I/O driver, and the driver nothing of it. It stores
ids, never pointers: a runtime maps an id to its task (a slab key, an index), so any language can bind it.

It is Chase and Lev's deque in the C11 form of Lê, Pop, Cohen and Zappa Nardelli, ["Correct and Efficient
Work-Stealing for Weak Memory Models"](https://doi.org/10.1145/2442516.2442524) (PPoPP 2013), with a fixed
power-of-two capacity and no resizing: a full push fails, and the runtime overflows to its own shared queue. That
keeps it allocator-free and small enough to prove.

## API

```c
#include "ratev_deque.h"

static struct ratev_deque q;            // or inside each worker's struct; aligned to 64 by its type
static uint64_t slots[256];             // the ids, the caller's memory
ratev_deque_init(&q, slots, 256);       // 0, or -EINVAL: NULL q or slots, cap not a power of two in 1..2^24

ratev_deque_push(&q, id);               // owner: 0, or -EAGAIN when full
ratev_deque_pop(&q, &id);               // owner: 0 and the id pushed last (LIFO), or -EAGAIN when empty
ratev_deque_steal(&q, &id);             // any thread: 0 and the id pushed first (FIFO), -EAGAIN when
                                        // empty, or -EBUSY when another thread took it first: try again
ratev_deque_len(&q);                    // any thread: 0..cap, approximate while others push or take
```

- **One owner.** Only one thread at a time may push and pop a deque; any thread may steal. That is the contract,
  and it can't be checked.
- **Safe at any arguments**, but for pointers to memory that isn't what they say: a NULL `q`, `slots` or `id` gives
  `-EINVAL` and changes nothing; any id, 0 and `UINT64_MAX` among them, is stored as given.
- **The errors are `ratev.h`'s numbers** (`RATEV_DEQUE_EAGAIN` 11, `RATEV_DEQUE_EBUSY` 16, `RATEV_DEQUE_EINVAL`
  22, returned negated), so a binding maps them as it maps the driver's. `deque_test.c` checks they match.
- **Publication.** A successful push happens before the pop or steal that takes its id (release and acquire on
  `bottom`), so what the owner wrote for the task before pushing its id is there for whoever takes it.
- **Memory.** `struct ratev_deque` is public so it can be embedded or static with no allocator. `top` and `bottom`
  each have a cache line (thieves write one, the owner the other), so it is 192 bytes, aligned to 64. There is no
  free: both pieces are the caller's, and no thread may use the deque after they are freed.

## What is proved

| Part | How | Result |
|---|---|---|
| Sequential contracts of `init`, `push`, `pop`, `steal`, `len` | Frama-C/WP, Alt-Ergo 2.6.2, with `-wp-rte` (`make prove`, run `Deque`) | 198 / 198 goals |
| The contracts used together: push then pop gives the id back, push then steal too, then both find it empty | WP over `proof/deque_seq.c` (run `DequeSeq`) | 53 / 53 goals |
| No proved requires is contradictory | `make prove-vacuity` | 0 of 6 probes proved |
| Each contract clause matters | 22 mutants in `proof/mutants.tsv` (`deque_*`) | all killed |
| The concurrent algorithm, on the real `deque.c` | GenMC v0.20.0, RC11 (`make genmc`): 3 harnesses | every execution passes |
| Each memory order and fence matters | 11 GenMC mutants in `proof/genmc/check.sh` | all caught |
| Tests | `deque_test.c`: table rows, and a stress run (1 owner, 7 thieves, 200,000 ids, each taken exactly once with its payload) under gcc, ASan + UBSan and TSan, on every CI backend | pass |

The details (contracts, harnesses, mutants, what is assumed) are in
[DRIVER_PROOFS.md](DRIVER_PROOFS.md#the-deque).

**One change from the paper**, for TSan. The paper's push publishes an id with a release fence and a relaxed
store of `bottom`. TSan doesn't model fences, so every runtime using that push would see its task data as raced
under TSan (checked: `deque_test`'s payload rows report a race with it). Here push stores `bottom` with release
instead, and pop's own store of `bottom` is release too, as a thief that reads it may take ids pushed before it
(the paper's fence covered that; GenMC catches the store made relaxed). Same synchronisation, visible to TSan,
free on x86 (a plain store either way).

## Numbers

`bench/deque_bench.c`: one owner pushes 32 ids, then pops until empty, over and over, while 0 to 7 thieves steal
in a tight loop, the worst case for contention. The deque against a mutex-guarded ring with the same semantics
(`pthread_mutex`, pop LIFO, steal FIFO, capacity 256 for both). Millions of operations a second, two runs of 1 s
each [run 1, run 2], gcc -O2, the i7-14700F of ratio's
[bench/README.md](https://github.com/xuckless/ratio/blob/main/bench/README.md) ("Machine"), unpinned, with other
jobs on it (load about 2.7):

| Thieves | Owner push + pop: deque | Owner: mutex ring | Steals: deque | Steals: mutex ring |
|---|---|---|---|---|
| 0 | 192.7, 193.2 | 191.7, 191.9 | | |
| 1 | 47.2, 42.7 | 2.4, 2.5 | 14.1, 15.1 | 2.3, 2.3 |
| 2 | 25.5, 29.5 | 6.8, 7.4 | 8.5, 10.0 | 3.4, 3.5 |
| 3 | 19.6, 19.8 | 3.8, 5.0 | 7.5, 7.6 | 2.7, 2.9 |
| 4 | 16.5, 16.7 | 2.5, 2.3 | 6.6, 7.1 | 2.2, 2.0 |
| 5 | 14.6, 14.7 | 1.5, 1.9 | 6.4, 6.7 | 1.3, 1.7 |
| 6 | 12.2, 13.5 | 1.6, 1.8 | 5.5, 5.9 | 1.5, 1.6 |
| 7 | 10.8, 12.1 | 1.5, 1.6 | 5.0, 5.7 | 1.4, 1.4 |

Alone, the two cost the same, about 5 ns an operation: an uncontended lock and unlock is two atomic
instructions, as is pop's seq_cst fence and the last id's CAS (push has none). Under thieves the owner keeps 5 to 20
times the ring's throughput, as it never waits on a thief: only the last id is contended, and only by a CAS. The
steals that succeed run 2.5 to 6.5 times the ring's.

```sh
make && cc -O2 -I. -pthread -o deque_bench bench/deque_bench.c build/libratev.a && ./deque_bench 1
```

## Binding it

A runtime declares the five functions and takes this page's contract as its axioms: with one owner per deque,
every id whose push gave 0 is given by exactly one pop or steal that gives 0; a pop or steal that gives 0 gives
only such an id; the push happens before that take; each function gives only the results listed above and never
fails otherwise. Ids are the runtime's to map: a slot key, with what the slot holds written before the push.
