#!/usr/bin/env python3
"""Runs the arena: every server under every load, interleaved, and prints one CSV row a run.

    bench/arena/apart.sh bench/arena/run.py BIN ROUNDS THREADS LOAD[,LOAD...] [SERVER,...] >> results.csv

BIN holds what build.sh built. THREADS is 1 (the server on CPU 2), 2 (CPUs 0 and 2), 4 (CPUs 0, 2, 4, 6: four P cores, their other
hyperthreads idle) or 8 (CPUs 0-7: the same four cores, both hyperthreads of each); the load generator has CPUs 8-27, so it shares no core with the server. Each round runs every server once,
freshly started, in an order rotated by the round. A load is a row of LOADS, a server a row of SERVERS: add one there.

Per run: requests/s, p50, p99, p99.9 (µs), the server's user, system and softirq CPU per request (µs, /proc), its syscalls and user
cycles per request (perf stat, user mode: a far branch there is a syscall instruction), the clock its user code ran at, how busy the server's
CPUs were (1: all the time; their mean and the idlest) and the load generator's (their mean and the busiest), the most requests over the
fewest among connections and among the server's threads (1 where it has one port for all), the load average, the seconds
to open and to close every connection (CLOSE_CAP: at least that; nan: the server or the load died of it), and the bytes of memory a connection cost, from the server's cgroup: its own (anon) and
the kernel's for it, with every connection open but silent so far, and after an exchange with each. The load's side of each
socket is as big in the kernel, and is not in these.
"""
import os, select, signal, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
CPUS = {1: (2,), 2: (0, 2), 4: (0, 2, 4, 6), 8: range(8)}
LOAD_CPUS, SECONDS, WARMUP = range(8, 28), 2, 0.5
# Runs thrown away first: for about 35 s an idle machine may draw more than its long-term power limit, and is up to 20% faster than it
# stays; only the first servers would get that.
# So it does after any pause, such as the opening of a million connections: `heaters`, a spinning process per CPU, below every other in
# priority, run whenever nothing is measured, and are stopped while something is.
BURN_IN = 14
heaters = []
DRAINED = 256 << 20  # bytes
CLOSE_CAP = 60  # seconds; a close_s of this much is "at least"
TICK = os.sysconf("SC_CLK_TCK")
FIRST_PORT = 21000  # to 28999: below the ephemeral ports, and past NFS's mountd on 20048
EVENTS = "cpu_core/cycles/u,cpu_core/br_inst_retired.far_branch/u,cpu_core/ref-cycles/u"
TSC_GHZ = 2.112  # what ref-cycles count at on this i7-14700F

# name: (command, environment, the kinds of load it serves, processes). {app} is http or echo. One process has a thread per CPU, the
# k-th on PORT + k; a server of several processes (Bun) or its own threads (Anole) has one port.
URING, EPOLL = {"RATEV_BACKEND": "uring"}, {"RATEV_BACKEND": "epoll"}
ALL, WEB = ("http", "echo", "churn"), ("http",)
SERVERS = {
    "floor-uring": ("{bin}/uring {port} {n} {app}", {}, ALL),
    "floor-epoll": ("{bin}/epoll {port} {n} {app}", {}, ALL),
    "ratev-uring-copy": ("{bin}/ratev {port} {n} {app} b", URING, ALL),
    "ratev-uring-lent": ("{bin}/ratev {port} {n} {app} lb", URING, ALL),
    "ratev-epoll-copy": ("{bin}/ratev {port} {n} {app} b", EPOLL, ALL),
    "ratev-epoll-lent": ("{bin}/ratev {port} {n} {app} lb", EPOLL, ALL),
    "zio-uring": ("{bin}/zio_io_uring {port} {n} {app}", {}, ALL),
    "zio-epoll": ("{bin}/zio_epoll {port} {n} {app}", {}, ALL),
    "libxev-uring": ("{bin}/xev_io_uring {port} {n} {app}", {}, ALL),
    "libxev-epoll": ("{bin}/xev_epoll {port} {n} {app}", {}, ALL),
    "libuv": ("{bin}/uv {port} {n} {app}", {}, ALL),
    "compio-driver": ("{bin}/compio_server {port} {n} {app}", {}, ALL),
}
# Whole servers, for context: one port for all threads.
WHOLE = {
    "anole": ("{bin}/anole {port} {n}", {}, WEB),
    "bun": ("{bin}/bun " + HERE + "/bun.ts {port}", {}, WEB),
}
# How a server waits on a connection that says nothing: with its buffers, after a poll, in a small RECV, or in one that takes
# a buffer of the ring's when bytes come (one a RECV, or multishot).
IDLE = {
    "ratev-uring-ready": ("{bin}/ratev {port} {n} {app} lbw", URING, ALL),
    "ratev-uring-small": ("{bin}/ratev {port} {n} {app} lbs", URING, ALL),
    "ratev-epoll-ready": ("{bin}/ratev {port} {n} {app} lbw", EPOLL, ALL),
    "ratev-epoll-small": ("{bin}/ratev {port} {n} {app} lbs", EPOLL, ALL),
    "floor-uring-ready": ("{bin}/uring {port} {n} {app} w", {}, ALL),
    "floor-uring-provided": ("{bin}/uring {port} {n} {app} wp", {}, ALL),
    "floor-uring-multishot": ("{bin}/uring {port} {n} {app} wm", {}, ALL),
}
# What a policy or a feature is worth : run only when named.
VARIANTS = {
    **{f"floor-uring-{f}": ("{bin}/uring {port} {n} {app} " + f, {}, ALL) for f in ("l", "x", "r", "f", "m", "d", "a", "ac")},
    **{f"ratev-uring-{f}": ("{bin}/ratev {port} {n} {app} " + f, URING, ALL) for f in ("l", "lbp", "lbd")},
    # At most this many completions a wait.
    **{f"floor-uring-{b}": ("{bin}/uring {port} {n} {app} " + str(b), {}, ALL) for b in (16, 32, 64, 128, 256)},
    **{f"ratev-uring-{b}": ("{bin}/ratev {port} {n} {app} lb" + str(b), URING, ALL) for b in (32, 64, 256, 9999)},
    "ratev-epoll-lbd": ("{bin}/ratev {port} {n} {app} lbd", EPOLL, ALL),
    "ratev-uring-lto": ("{bin}/ratev_lto {port} {n} {app} lb", URING, ALL),
}
EVERY = {**SERVERS, **WHOLE, **IDLE, **VARIANTS}
# name: (busy connections, kind, N, idle connections, exchanges a second or 0 for a closed loop), load.c's.
SIZES = {"16k": 1 << 14, "64k": 1 << 16, "256k": 1 << 18, "512k": 1 << 19, "1M": 1000000}
LOADS = {
    **{f"http-{c}": (c, "http", 1, 0, 0) for c in (1, 64, 256, 4096)},
    **{f"http-{c}-p16": (c, "http", 16, 0, 0) for c in (64, 256)},
    **{f"echo-64c-{s}": (64, "echo", s, 0, 0) for s in (64, 1024, 16384)},
    "churn-64": (64, "churn", 1, 0, 0),
    # 256 busy ones among many silent; all of them active, at a rate every server here can hold; and churn beside a crowd.
    **{f"idle-{s}": (256, "http", 1, n - 256, 0) for s, n in SIZES.items()},
    **{f"active-{s}": (n, "http", 1, 0, 400000) for s, n in SIZES.items()},
    **{f"churn-64-{s}": (64, "churn", 1, n, 0) for s, n in SIZES.items()},
}
COLUMNS = ["server", "load", "threads", "round", "rps", "p50_us", "p99_us", "p999_us", "user_us", "sys_us", "softirq_us", "cpu_us", "syscalls", "user_cycles",
           "ghz", "server_busy", "server_idlest", "client_busy", "client_busiest", "spread", "thread_spread", "loadavg",
           "open_s", "close_s", "open_user_b", "open_kernel_b", "talked_user_b", "talked_kernel_b"]


class Failed(Exception):
    """A run that didn't finish, and why."""


# This process's cgroup, which apart.sh delegates, and under it one for the server and one for all else.
CGROUP = "/sys/fs/cgroup" + open("/proc/self/cgroup").read().split("::")[1].strip()
SERVER_CGROUP = f"{CGROUP}/server"


def enter(cgroup):
    with open(f"{cgroup}/cgroup.procs", "w") as f:
        f.write("0")


def split_cgroup():
    os.mkdir(f"{CGROUP}/rest")
    enter(f"{CGROUP}/rest")
    with open(f"{CGROUP}/cgroup.subtree_control", "w") as f:
        f.write("+memory")


def fresh_server_cgroup():
    """An empty one, once the last run's sockets are gone: the kernel frees a million of them after their process has ended, and
    until then they count to the cap."""
    if os.path.exists(SERVER_CGROUP):
        os.rmdir(SERVER_CGROUP)
    for _ in range(600):
        if int(open(f"{CGROUP}/memory.current").read()) < DRAINED:
            break
        time.sleep(0.1)
    else:
        raise Failed("the last run's memory stayed")
    os.mkdir(SERVER_CGROUP)


def table(path):
    return {k: int(v) for k, v in (line.split() for line in open(path))}


def memory():
    """The server's own bytes, and the kernel's for it."""
    stat = table(f"{SERVER_CGROUP}/memory.stat")
    return stat["anon"], stat["kernel"] + stat["sock"]


def cpu_seconds(pids):
    """The server's user and system seconds, then each CPU's softirq and idle seconds: the kernel's TCP receive work runs as a
    softirq inside a send on loopback, and is charged to the CPU, not to the process. A ring's wait counts as iowait: idle."""
    stat = [open(f"/proc/{p}/stat").read().rsplit(")", 1)[1].split() for p in pids]
    cpus = [f.split() for f in open("/proc/stat") if f.startswith("cpu") and f[3].isdigit()]
    return [sum(int(s[k]) for s in stat) / TICK for k in (11, 12)], [int(c[7]) / TICK for c in cpus], [(int(c[4]) + int(c[5])) / TICK for c in cpus]


def heat(sig):
    for h in heaters:
        h.send_signal(sig)


def listening(ports, procs):
    for port in ports:
        for _ in range(200):
            try:
                socket.create_connection(("127.0.0.1", port)).close()
                break
            except OSError:
                if any(p.poll() is not None for p in procs):
                    return False
                time.sleep(0.02)
        else:
            return False
    return True


def said(proc, seconds, server, what):
    """The next line of `proc`, or Failed: it, or a server, ended, or it took too long."""
    if select.select([proc.stdout], [], [], seconds)[0] and (line := proc.stdout.readline()):
        return line.split()
    time.sleep(0.2)  # for an exit code
    raise Failed(f"{what}: " + (f"the server exited ({s.returncode})" if any((s := p).poll() is not None for p in server) else f"took over {seconds} s" if proc.poll() is None else "the load gave up"))


def run(name, load, port, threads, bin):
    """One run's row past the round; raises Failed. `load` is a row of LOADS."""
    command, env, kinds = EVERY[name]
    conns, kind, n, idle, rate = load
    cpus, ports = CPUS[threads], 1 if name in WHOLE else threads
    argv = command.format(bin=bin, port=port, n=threads, app="echo" if kind == "echo" else "http").split()
    fresh_server_cgroup()
    kills, procs = table(f"{CGROUP}/memory.events")["oom_kill"], []
    with tempfile.TemporaryFile("w+") as errors, tempfile.NamedTemporaryFile("r") as perf:
        try:
            server = [subprocess.Popen(["taskset", "-c", ",".join(map(str, cpus)), *argv], env=dict(os.environ, **env), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL if name == "anole" else errors, start_new_session=True,
                                       preexec_fn=lambda: enter(SERVER_CGROUP)) for _ in range(threads if name == "bun" else 1)]
            procs += server
            if not listening(range(port, port + ports), server):
                raise Failed(f"didn't listen on {port}")
            time.sleep(0.2)
            pids, empty = [p.pid for p in server], memory()
            per_conn = lambda: [round((now - was) / (conns + idle)) for now, was in zip(memory(), empty)]
            talk = subprocess.Popen(["taskset", "-c", ",".join(map(str, LOAD_CPUS)), f"{bin}/load", *map(str, (port, ports, conns, len(LOAD_CPUS), SECONDS, kind, n, idle, rate))],
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors, text=True)
            procs.append(talk)
            go = lambda p: (p.stdin.write("\n"), p.stdin.flush())
            open_s, opened = float(said(talk, 120, server, "opening")[1]), per_conn()
            go(talk)
            exchanged, talked = int(said(talk, 120, server, "the first exchange with each")[2]), per_conn()
            # The counters are on once their command runs, and until it ends.
            counting = subprocess.Popen(["perf", "stat", "-x,", "-o", perf.name, "-e", EVENTS, "-p", ",".join(map(str, pids)), "--", "sh", "-c", "echo on; read end"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors, text=True)
            procs.append(counting)
            said(counting, 30, server, "perf stat")
            heat(signal.SIGSTOP)
            before, began = cpu_seconds(pids), time.monotonic()
            go(talk)
            out = said(talk, SECONDS + 30, server, "the load")
            (user, system), softs, idles = ([a - b for a, b in zip(now, was)] for now, was in zip(cpu_seconds(pids), before))
            span, soft = time.monotonic() - began, sum(softs[c] for c in cpus)
            heat(signal.SIGCONT)
            go(counting)
            counting.wait()
            busy, client = ([max(0, 1 - idles[c] / span) for c in on] for on in (cpus, LOAD_CPUS))
            counts = [line.split(",")[0] for line in perf.read().splitlines() if line and line[0].isdigit()]
            go(talk)
            # It held them all: a close that takes for ever, or dies, is a number here and not a failure.
            try:
                close_s = float(said(talk, None, server, "closing")[1]) if select.select([talk.stdout], [], [], CLOSE_CAP)[0] else CLOSE_CAP
            except Failed:
                close_s = float("nan")
        except (Failed, BrokenPipeError) as e:
            errors.seek(0)
            killed = table(f"{CGROUP}/memory.events")["oom_kill"] - kills
            raise Failed("; ".join([str(e), *(["the memory cap (the kernel killed there)"] if killed else []), *errors.read().split("\n")[:2]])) from None
        finally:
            heat(signal.SIGCONT)
            for p in procs:
                p.kill()
                p.wait()
    rps, p50, p99, p999, spread, thread_spread = map(float, out[3:])
    requests = int(out[2]) - exchanged
    per = 1e6 / requests
    return [rps, p50, p99, p999, *(round(x * per, 3) for x in (user, system, soft, user + system + soft)), round(int(counts[1]) / requests, 3), round(int(counts[0]) / requests), round(int(counts[0]) / int(counts[2]) * TSC_GHZ, 2),
            *(round(x, 3) for x in (sum(busy) / threads, min(busy), sum(client) / len(client), max(client))), spread, thread_spread, round(os.getloadavg()[0], 2), open_s, close_s, *opened, *talked]


def main():
    bin, rounds, threads = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    names = sys.argv[5].split(",") if len(sys.argv) > 5 else [*SERVERS, *WHOLE]
    split_cgroup()
    if not sys.stdout.isatty() and os.fstat(1).st_size == 0:
        print(",".join(COLUMNS), flush=True)
    heaters.extend(subprocess.Popen(["taskset", "-c", str(c), "chrt", "-i", "0", "sh", "-c", "while :; do :; done"]) for c in range(os.cpu_count()))
    try:
        port = FIRST_PORT
        for _ in range(BURN_IN):
            port += 8
            run("floor-epoll", LOADS["http-256"], port, threads, bin)
        for load in sys.argv[4].split(","):
            able = [n for n in names if LOADS[load][1] in EVERY[n][2]]
            for r in range(rounds):
                for name in able[r % len(able):] + able[:r % len(able)]:
                    port = FIRST_PORT + (port - FIRST_PORT + 8) % 8000
                    try:
                        print(",".join(map(str, [name, load, threads, r, *run(name, LOADS[load], port, threads, bin)])), flush=True)
                    except Failed as e:
                        print(f"{name} {load}: {e}", file=sys.stderr, flush=True)
    finally:
        heat(signal.SIGKILL)


if __name__ == "__main__":
    main()
