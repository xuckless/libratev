#!/bin/sh
# Runs CMD in a network namespace and a cgroup of its own (no root needed), as run.py and limits.py want to be run:
# - thousands of connections a second fill the host firewall's connection table, which then drops everyone's packets; a new
#   namespace has no firewall
# - MEMORY (14G) bounds the servers, the load and the kernel memory of every socket of both; past it the kernel kills there
#
#   [MEMORY=14G] [SLICE=ratio.slice] bench/arena/apart.sh CMD...
exec systemd-run --user --scope -q ${SLICE:+--slice="$SLICE"} -p Delegate=yes -p OOMPolicy=continue -p MemoryMax="${MEMORY:-14G}" -p MemorySwapMax=0 \
    unshare -Urn sh -c '
        ip link set lo up &&
        sysctl -qw net.ipv4.ip_local_port_range="1024 65535" net.ipv4.ip_local_reserved_ports=21000-28999 net.core.somaxconn=65535 \
            net.ipv4.tcp_max_syn_backlog=65535 net.ipv4.tcp_max_tw_buckets=2000000 && exec "$@"' sh "$@"
