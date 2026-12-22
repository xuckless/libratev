#!/usr/bin/env python3
"""Markdown tables of run.py's CSV: medians over the rounds, [min–max] for requests/s and CPU per request.

    bench/arena/table.py results.csv THREADS LOAD [BASE]      # one load; BASE: the server the CPU is compared to
    bench/arena/table.py results.csv THREADS                  # requests/s of every server under every load
"""
import csv, statistics, sys

rows = [r for r in csv.DictReader(open(sys.argv[1])) if r["threads"] == sys.argv[2] and r["server"] != "server"]
servers, loads = (list(dict.fromkeys(r[k] for r in rows)) for k in ("server", "load"))


def values(server, load, column):
    return [float(r[column]) for r in rows if (r["server"], r["load"]) == (server, load)]


def cell(xs, form):
    return f"{form(statistics.median(xs))} [{form(min(xs))}–{form(max(xs))}]"


def kilo(x):
    return f"{x / 1000:.1f}k" if x < 1e6 else f"{x / 1e6:.2f}M"


if len(sys.argv) == 3:
    print("| server |", " | ".join(loads), "|\n|---|" + "---:|" * len(loads))
    for s in servers:
        print(f"| {s} |", " | ".join(kilo(statistics.median(v)) if (v := values(s, l, "rps")) else "–" for l in loads), "|")
    sys.exit()

load, base = sys.argv[3], sys.argv[4] if len(sys.argv) > 4 else None
floor = base and statistics.median(values(base, load, "cpu_us"))
print("| server | requests/s | p50 / p99 / p99.9 µs | CPU µs per request | user / system / softirq |", f"over {base} |" if base else "", "syscalls | user cycles | server CPUs busy, idlest | load CPUs busy, busiest | threads' spread |")
print("|---|---:|---:|---:|---:|" + "---:|" * (6 if base else 5))
for s in servers:
    if not (cpu := values(s, load, "cpu_us")):
        continue
    mid = {c: statistics.median(values(s, load, c)) for c in rows[0] if c not in ("server", "load", "threads", "round")}
    print(f"| {s} | {cell(values(s, load, 'rps'), kilo)} |", " / ".join(f"{mid[c]:.4g}" for c in ("p50_us", "p99_us", "p999_us")), f"| {cell(cpu, lambda x: f'{x:.2f}')} |",
          " / ".join(f"{mid[c]:.2f}" for c in ("user_us", "sys_us", "softirq_us")), "|", f"{mid['cpu_us'] / floor - 1:+.0%} |" if base else "",
          f"{mid['syscalls']:.2f} | {mid['user_cycles']:.0f} | {mid['server_busy']:.0%}, {mid['server_idlest']:.0%} | {mid['client_busy']:.0%}, {mid['client_busiest']:.0%} | {mid['thread_spread']:.2f} |")
