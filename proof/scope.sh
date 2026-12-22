#!/bin/sh
# make scope: the exhaustive small-scope check of common.c (proof/scope.c; docs/DRIVER_PROOFS.md,
# "Ownership: every sequence in a small scope").
#   run      each of SCOPES to its end, at once
#   san      the same, SAN_DEPTH calls deep, under ASan and UBSan: a use after free shows there
#   mutants  each row of proof/scope_mutants.tsv, MUTANT_DEPTH calls deep, in one scope after another
#            until one fails, as one must
# Usage, from the repository root: SCOPES="ops ..." proof/scope.sh OUT run|san|mutants
set -u
out=$1/scope; what=$2
SCOPES=${SCOPES:-ops lent returns table drivers pieces pieces_zc}
SAN='-O1 -fsanitize=address,undefined -fno-sanitize-recover=all'
# Leaks are scope.c's to find: it frees all it was given.
export ASAN_OPTIONS=detect_leaks=0
mkdir -p "$out"

# The checker over the common.c of DIR, into BINARY.
build() {
    ${CC:-cc} -std=c11 -Wall -Wextra -g $3 -I"$1" -I. proof/scope.c socket.c posix.c -pthread -o "$2"
}
# BINARY on each scope at once, DEPTH calls deep (0: to the end), logs in OUT/TAG-scope.log.
search() {
    pids=
    for s in $SCOPES; do
        (ulimit -c 0; exec timeout 1500 "$1" "$s" "$2") > "$out/$3-$s.log" 2>&1 &
        pids="$pids $!"
    done
    bad=0
    for p in $pids; do wait "$p" || bad=1; done
    return $bad
}

case $what in
run)
    build . "$out/run" -O2 && search "$out/run" 0 run; status=$?
    for s in $SCOPES; do cat "$out/run-$s.log"; done
    exit $status ;;
san)
    build . "$out/san" "$SAN" && search "$out/san" "${SAN_DEPTH:-9}" san; status=$?
    for s in $SCOPES; do cat "$out/san-$s.log"; done
    exit $status ;;
mutants)
    status=0
    while IFS='	' read -r name old new; do
        case "$name" in ''|'#'*) continue;; esac
        rm -rf "$out"/mutant*; mkdir -p "$out/mutant"; cp common.c "$out/mutant"
        verdict=
        if ! sh proof/edit.sh "$old" "$new" "$out/mutant/common.c"; then verdict='BAD PATTERN'
        elif ! build "$out/mutant" "$out/mutant/scope" "$SAN -w"; then verdict='DOES NOT COMPILE'
        else
            verdict=SURVIVED
            for s in $SCOPES; do
                (ulimit -c 0; exec timeout 1500 "$out/mutant/scope" "$s" "${MUTANT_DEPTH:-7}") > "$out/mutant.log" 2>&1 || { verdict=; break; }
            done
        fi
        why=$(cat "$out/mutant.log" 2>/dev/null | grep -m1 -E '^scope: |ERROR: |runtime error: ' | cut -c1-110)
        [ -n "$verdict" ] || [ -n "$why" ] || verdict='FAILED FOR NO KNOWN REASON'
        [ -z "$verdict" ] || status=1
        printf '%-16s %s\n' "$name" "${verdict:-caught: $why}"
    done < proof/scope_mutants.tsv
    exit $status ;;
esac
