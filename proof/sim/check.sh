#!/bin/sh
# The simulated kernel (sim.c), from the repository root:
#   proof/sim/check.sh run OUT PARALLEL [-c]   every scenario must pass (-c: and its states be told apart)
#   proof/sim/check.sh mutants OUT PARALLEL    each row of mutants.tsv must fail its scenario
# CC and SIM_STATES, a cap on the states of one scenario (24 bytes each, in a table twice as large),
# may be set.
set -e
mode=$1; out=$2; par=$3; check=$4
export SIM_STATES=${SIM_STATES:-20000000}
# Uninitialized bytes of the stack end up in cmsg padding: zero, so runs repeat.
build="${CC:-cc} -std=gnu11 -O2 -Wall -Wextra -Wno-unused-variable -Wno-unused-but-set-variable -ftrivial-auto-var-init=zero"
mkdir -p "$out"
if [ "$mode" = run ]; then
    $build -I. proof/sim/sim.c socket.c -o "$out/sim"
    "$out/sim" | xargs -P "$par" -I{} "$out/sim" {} "${check:-$SIM_STATES}"
    exit
fi
rm -rf "$out/mutants"; mkdir -p "$out/mutants"
export build out
grep -v '^#' proof/sim/mutants.tsv | cut -f1 | xargs -P "$par" -I{} sh -c '
    m=$out/mutants/{}; mkdir "$m"
    cp uring.c common.c posix.c closes.h common.h ratev.h "$m"
    row=$(grep "^{}	" proof/sim/mutants.tsv)
    ROW=$row perl -0777 -e "
        (undef, undef, @p) = split /\t/, \$ENV{ROW}, -1;
        for \$f (@ARGV) { open F, q(<), \$f or die; \$t{\$f} = <F> }
        while ((\$o, \$n) = splice @p, 0, 2) {
            s/\\\\n/\n/g for \$o, \$n;
            @in = map { my \$f = \$_; (\$f) x (() = \$t{\$f} =~ /\Q\$o\E/g) } @ARGV;
            die qq({}: a pattern is in ) . @in . qq( places\n) if @in != 1;
            \$t{\$in[0]} =~ s/\Q\$o\E/\$n/;
        }
        for \$f (@ARGV) { open F, q(>), \$f or die; print F \$t{\$f} }" "$m/uring.c" "$m/common.c" "$m/closes.h" || exit 1
    $build -w -I"$m" -Iproof/sim proof/sim/sim.c socket.c -o "$m/sim" || exit 1
    s=$(printf "%s" "$row" | cut -f2)
    "$m/sim" "$s" "$SIM_STATES" > "$m/log" 2>&1 && r=0 || r=$?
    if [ $r = 1 ]; then printf "%-28s killed   %-16s %s\n" {} "$s" "$(sed -n "s/  shortest, /in /p" "$m/log")"
    else printf "%-28s SURVIVED %s\n" {} "$(cat "$m/log")"; exit 1; fi'
