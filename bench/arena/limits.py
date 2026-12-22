#!/usr/bin/env python3
"""Where each server gives out: 256 busy connections among ever more silent ones, each server stepped up by itself.

    bench/arena/apart.sh bench/arena/limits.py BIN THREADS SERVER[,SERVER...] >> limits.csv

A server goes through run.py's SIZES until one fails twice, then by halves (geometrically) between the last good size and
the first bad one until they are within 10%. A size is bad when a connection is lost, a stage of the load fails, or the busy
connections' p99 passes COLLAPSE times what it was at the first size. One CSV row a try: `held` is yes or no, `why` says
what stopped it, and the rest are run.py's columns.
"""
import csv, sys
from run import BURN_IN, COLUMNS, FIRST_PORT, LOADS, SIZES, Failed, run, split_cgroup

COLLAPSE, WITHIN = 10, 1.1

bin, threads = sys.argv[1], int(sys.argv[2])
split_cgroup()
out = csv.writer(sys.stdout)
out.writerow(["server", "connections", "held", "why", *COLUMNS[4:]])
ports = iter(range(FIRST_PORT, 29000, 8))
for _ in range(BURN_IN):
    run("floor-epoll", LOADS["http-256"], next(ports), threads, bin)


def holds(name, size, bound):
    """Tries a size, twice if the first fails, and writes both. The p99, or None."""
    for _ in range(2):
        try:
            row = run(name, (256, "http", 1, size - 256, 0), next(ports), threads, bin)
            p99 = row[COLUMNS.index("p99_us") - 4]
            why = "" if p99 <= bound else f"p99 {p99:.0f} us, over {bound:.0f}"
        except Failed as e:
            row, why = [], str(e)
        out.writerow([name, size, "no" if why else "yes", why, *row])
        sys.stdout.flush()
        if not why:
            return p99
    return None


for name in sys.argv[3].split(","):
    good, bad, bound = 0, None, float("inf")
    for size in SIZES.values():
        p99 = holds(name, size, bound)
        if p99 is None:
            bad = size
            break
        good, bound = size, bound if good else COLLAPSE * p99
    while bad and good and bad / good > WITHIN:
        middle = round((good * bad) ** 0.5)
        if holds(name, middle, bound) is None:
            bad = middle
        else:
            good = middle
