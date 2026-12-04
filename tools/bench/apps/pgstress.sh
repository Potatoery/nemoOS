#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# stress.sh and the PostgreSQL stretch of real_apps.sh in turn, until
# PGSTRESS_S seconds have passed or the kernel complains: a soak crashed twice
# at PostgreSQL's start after rounds of OOM kills and mass process exits, and
# PostgreSQL's start alone (pgcycle.sh) did not reproduce it.
#   SCRIPT=pgstress.sh ./scripts/run/run_apps_bench.sh 1 nemo=<kernel image>
set -u
end=$((SECONDS + ${PGSTRESS_S:-21600}))
round=0
while [ $SECONDS -lt $end ]; do
    round=$((round + 1))
    bash /b/stress.sh 2>/dev/null | grep --line-buffered -E '^STRESS (oom_kills|nemo_bad)' | sed -u "s/^STRESS /PGSTRESS $round /"
    systemctl start postgresql
    sleep 2
    su postgres -c "dropdb --if-exists bench; createdb bench" > /dev/null 2>&1
    su postgres -c "pgbench -q -i -s 10 bench" > /dev/null 2>&1
    tps=$(su postgres -c "pgbench -c 8 -j $(nproc) -T 10 bench" 2>&1 | awk '/^tps/ {print $3}')
    systemctl stop postgresql
    bad=$(dmesg | grep -cE 'NEMO-(BUG|FATAL)|WARNING|Oops|BUG:')
    echo "PGSTRESS $round tps $tps kernel_complaints $bad uptime $(cut -d' ' -f1 /proc/uptime)"
    [ "$bad" = 0 ] || { dmesg | grep -E -A12 'NEMO-(BUG|FATAL)|WARNING|Oops|BUG:' | head -60 | sed 's/^/PGSTRESS dmesg /'; break; }
done
echo PGSTRESS-DONE
