#!/bin/sh
# make genmc: model-checks the driver's lock-free code and the deque (deque.c) with GenMC (RC11), then
# checks that each harness catches its mutants (docs/DRIVER_PROOFS.md, "Concurrency"). Fails if a
# harness finds an error, a mutant survives or runs out of time, a mutant's edit matches
# nothing, or routing.c's quoted iocp.c lines are gone from iocp.c.
#
#   GENMC=~/.local/src/genmc/Release/bin/genmc make genmc
#   GENMC_TIMEOUT=600 (seconds per run), GENMC_ONLY=ring (one harness and its mutants)
set -u
GENMC=${GENMC:-genmc}
TIMEOUT=${GENMC_TIMEOUT:-600}
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
failed=0

# GenMC's function inliner never finishes on uring.c with common.c: it stays off for all.
# GenMC on harness $1 (genmc dir $2, driver sources $3): "ok", "error" (GenMC found one),
# "timeout" or "broken" (it didn't compile or run), its output in $work/out.
check() {
    out=$work/out
    (cd "$2" && timeout "$TIMEOUT" "$GENMC" --rc11 --disable-estimation --disable-function-inliner -- -std=c11 -DRATEV_TEST_HOOKS -I"$3" -include cas.h "$1.c") >"$out" 2>&1
    status=$?
    if [ $status -eq 124 ]; then echo timeout
    elif grep -q '^No errors were detected' "$out"; then echo ok
    elif grep -q '^Error: ' "$out"; then echo error
    else echo broken
    fi
}

# The model's quoted lines, each still in iocp.c.
grep '// iocp.c: ' "$here/routing.c" | sed 's#^ *// iocp.c: ##' | while IFS= read -r line; do
    grep -qF -- "$line" "$root/iocp.c" || { echo "routing.c quotes a line iocp.c no longer has: $line"; exit 1; }
done || failed=1

only=${GENMC_ONLY:-}
for h in returns notify closes ring wake routing deque_last deque_steal deque_wrap; do
    [ -z "$only" ] || [ "$only" = "$h" ] || continue
    result=$(check $h "$here" "$root")
    printf '%-8s %-40s %s\n' "$h" "$([ $h = routing ] && echo '(the model)' || echo '(the real code)')" "$result"
    [ "$result" = ok ] || { failed=1; cat "$work/out" | tail -n 40; }
done

# mutant HARNESS FILE SED WHAT: FILE (at the repository root, or the harness dir's) edited by SED must
# make HARNESS fail.
mutant() {
    [ -z "$only" ] || [ "$only" = "$1" ] || return 0
    copy=$work/sys
    rm -rf "$copy" && mkdir -p "$copy/proof" && cp "$root"/*.c "$root"/*.h "$copy" && cp -r "$here" "$copy/proof/genmc"
    target=$copy/$2
    [ -f "$target" ] || target=$copy/proof/genmc/$2
    sed "$3" "$target" >"$work/edited" && mv "$work/edited" "$target.new"
    if cmp -s "$target" "$target.new"; then
        printf '%-8s %-40s %s\n' "$1" "$4" "EDIT MATCHED NOTHING"
        failed=1
        return
    fi
    mv "$target.new" "$target"
    result=$(check "$1" "$copy/proof/genmc" "$copy")
    [ "$result" = error ] && verdict="caught: $(grep -m1 '^Error: ' "$work/out" | cut -c8-)" || { verdict="NOT CAUGHT ($result)"; failed=1; }
    printf '%-8s %-40s %s\n' "$1" "$4" "$verdict"
}

mutant returns common.c 's/r, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;/r, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 0;/' "give-back's CAS relaxed"
mutant returns common.c 's/__atomic_exchange_n(&table\[d->slot\].returns, then, __ATOMIC_ACQUIRE)/__atomic_exchange_n(\&table[d->slot].returns, then, __ATOMIC_RELAXED)/' "owner's exchange relaxed"
mutant returns common.c 's/if (r->next == CLOSED) {/if (0) {/' "give-back ignores CLOSED"
mutant returns common.c 's/free_returns(d, CLOSED);/free_returns(d, NULL);/' "close leaves the stack open"
mutant notify common.c '/^int ratev_driver_notify/,/^}/{/lock_table();/d;}' "notify without the table lock"
mutant notify common.c 's/d \&\& table\[slot\].generation == generation ? backend_notify/d ? backend_notify/' "notify skips the generation"
mutant notify memory_backend.h 's/wakes, 1, __ATOMIC_SEQ_CST/wakes, 1, __ATOMIC_RELAXED/' "the model's wake relaxed (OS side)"
mutant closes common.c 's/    if (!is_closing(d->fds\[0\]) \&\& .*return d;/    return d;/' "open takes a number that is being closed"
mutant closes closes.h 's/if (!__atomic_load_n(&stopped, __ATOMIC_SEQ_CST)) return/if (1) return/' "a close begins while a driver opens"
mutant closes closes.h 's/if (!__atomic_load_n(&stopped, __ATOMIC_SEQ_CST)) return/if (!__atomic_load_n(\&stopped, __ATOMIC_ACQUIRE)) return/' "a close looks for it with acquire only"
mutant closes closes.h 's/__atomic_store_n(&stopped, 1, __ATOMIC_SEQ_CST)/__atomic_store_n(\&stopped, 1, __ATOMIC_RELEASE)/' "stop_closes stores with release only"
mutant closes closes.h 's/any_driver_fd(fd) ? -RATEV_EBADF : close/0 ? -RATEV_EBADF : close/' "ratev_close doesn't ask whose fd it is"
mutant closes common.c 's/while (!d \&\& \*closes)/while (0)/' "an open that a close hit fails"
mutant closes common.c 's/^    await_closes(d->fds);//' "a driver's close doesn't wait"
mutant ring uring.c 's/__atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELEASE)/__atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELAXED)/' "sq_tail store relaxed"
mutant ring uring.c 's/(d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE))/(d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_RELAXED))/' "sq_head load relaxed"
mutant ring uring.c 's/__atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE)/__atomic_load_n(d->cq_tail, __ATOMIC_RELAXED)/' "cq_tail load relaxed"
mutant ring uring.c 's/__atomic_store_n(d->cq_head, head, __ATOMIC_RELEASE)/__atomic_store_n(d->cq_head, head, __ATOMIC_RELAXED)/' "cq_head store relaxed"
mutant ring uring.c 's/return d->sq_entries - (d->sq_local_tail/return d->sq_entries + 1 - (d->sq_local_tail/' "one SQE more than is free"
mutant wake uring.c 's/\[WAKE_POSTED\] = WAKE_OWED,/[WAKE_POSTED] = WAKE_POSTED,/' "a skipped notify owes nothing"
mutant wake uring.c 's/uint32_t want = d->rewake || !max_ns ? 0 : min_complete;/uint32_t want = !max_ns ? 0 : min_complete;/' "wait ignores the owed wake"
mutant wake uring.c 's/if (min_complete \&\& max_ns) {/if (1) {/' "a wait that can't block uses the wake up"
mutant wake uring.c 's/if (min_complete \&\& max_ns) {/if (min_complete) {/' "a wait bounded by 0 ns uses the wake up"
mutant wake uring.c 's/int owed = (int32_t)(head - d->waited) >= 0;/int owed = 0;/' "reap forgets a notify no wait ended for"
mutant wake uring.c 's/if (was != WAKE_NONE) return 0;/if (0) return 0;/' "every notify posts"
mutant routing routing.c '0,/^ *__atomic_add_fetch(&routing/{/^ *__atomic_add_fetch(&routing/s/__ATOMIC_SEQ_CST/__ATOMIC_RELAXED/;}' "odd (batch start) add relaxed"
mutant routing routing.c 's/__atomic_store_n(&ports\[0\], NULL, __ATOMIC_SEQ_CST);/__atomic_store_n(\&ports[0], NULL, __ATOMIC_RELEASE);/' "close's NULL store release"
mutant routing routing.c 's/    while (batch % 2 \&\& /    while (0 \&\& /' "close doesn't wait out the batch"
mutant routing routing.c '/^ *if (d \&\& d->serial != io->serial) d = NULL;/d' "router skips the serial"
mutant routing routing.c '/post(d, io);/,/free_orphan(orphans)/s/^\( *\)__atomic_add_fetch(&routing, 1, __ATOMIC_SEQ_CST)/\1__atomic_add_fetch(\&routing, 1, __ATOMIC_RELAXED)/' "even (batch end) add relaxed"

mutant deque_last deque.c 's/__atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELEASE);/__atomic_store_n(\&q->bottom, b + 1, __ATOMIC_RELAXED);/' "push's bottom store relaxed"
mutant deque_wrap deque.c 's/__atomic_store_n(&q->bottom, b, __ATOMIC_RELEASE);/__atomic_store_n(\&q->bottom, b, __ATOMIC_RELAXED);/' "pop's claim of bottom relaxed"
mutant deque_steal deque.c '/^int ratev_deque_pop/,/^}/{/__atomic_thread_fence(__ATOMIC_SEQ_CST);/d;}' "pop without its seq_cst fence"
mutant deque_wrap deque.c '/^int ratev_deque_pop/,/^}/s/__atomic_thread_fence(__ATOMIC_SEQ_CST)/__atomic_thread_fence(__ATOMIC_ACQ_REL)/' "pop's fence acq_rel"
mutant deque_wrap deque.c '/^int ratev_deque_pop/,/^}/{/__atomic_thread_fence(__ATOMIC_SEQ_CST);/d;s/    int64_t t = __atomic_load_n(&q->top, __ATOMIC_RELAXED);/    __atomic_thread_fence(__ATOMIC_SEQ_CST);/;s/    int64_t b = __atomic_load_n(&q->bottom, __ATOMIC_RELAXED) - 1;/    int64_t t = __atomic_load_n(\&q->top, __ATOMIC_RELAXED);\n    int64_t b = __atomic_load_n(\&q->bottom, __ATOMIC_RELAXED) - 1;/;}' "pop reads top before it claims bottom"
mutant deque_last deque.c '/^int ratev_deque_pop/,/^}/{/if (!won) return -RATEV_DEQUE_EAGAIN;/d;}' "pop keeps the last id it lost"
mutant deque_steal deque.c '/^int ratev_deque_steal/,/^}/{/__atomic_thread_fence(__ATOMIC_SEQ_CST);/d;}' "steal without its seq_cst fence"
mutant deque_wrap deque.c '/^int ratev_deque_steal/,/^}/s/__atomic_thread_fence(__ATOMIC_SEQ_CST)/__atomic_thread_fence(__ATOMIC_ACQ_REL)/' "steal's fence acq_rel"
mutant deque_last deque.c '/^int ratev_deque_steal/,/^}/s/__atomic_load_n(&q->bottom, __ATOMIC_ACQUIRE)/__atomic_load_n(\&q->bottom, __ATOMIC_RELAXED)/' "steal's bottom load relaxed"
mutant deque_wrap deque.c '/^int ratev_deque_steal/,/^}/{/uint64_t x = __atomic_load_n/d;s/    \*id = x;/    *id = __atomic_load_n(\&q->slots[(uint64_t)t \& q->mask], __ATOMIC_RELAXED);/;}' "steal reads its slot after the CAS"
mutant deque_wrap deque.c 's/if ((uint64_t)(b - t) > q->mask) return/if ((uint64_t)(b - t) > (uint64_t)q->mask + 1) return/' "push fills one past capacity"
mutant deque_last deque.c 's/return n < 0 ? 0 : /return /' "len takes bottom below top for full"

exit $failed
