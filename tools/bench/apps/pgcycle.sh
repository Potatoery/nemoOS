#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# The stretch of real_apps.sh two soak crashes stopped in, in a loop until
# PGCYCLE_S seconds have passed or the kernel complains: redis under 50
# connections and stopped, then PostgreSQL started, initialised and stopped.
#   SCRIPT=pgcycle.sh ./scripts/run/run_apps_bench.sh 1 nemo=<kernel image>
set -u
end=$((SECONDS + ${PGCYCLE_S:-21600}))
round=0
while [ $SECONDS -lt $end ]; do
    round=$((round + 1))
    systemctl start redis-server
    sleep 1
    redis-benchmark -q -n 100000 -c 50 -t set,get > /dev/null 2>&1
    systemctl stop redis-server
    systemctl start postgresql
    sleep 2
    su postgres -c "dropdb --if-exists bench; createdb bench" > /dev/null 2>&1
    su postgres -c "pgbench -q -i -s 10 bench" > /dev/null 2>&1
    tps=$(su postgres -c "pgbench -c 8 -j $(nproc) -T 5 bench" 2>&1 | awk '/^tps/ {print $3}')
    systemctl stop postgresql
    bad=$(dmesg | grep -cE 'NEMO-(BUG|FATAL)|WARNING|Oops|BUG:')
    echo "PGCYCLE $round tps $tps kernel_complaints $bad uptime $(cut -d' ' -f1 /proc/uptime)"
    [ "$bad" = 0 ] || { dmesg | grep -E -A12 'NEMO-(BUG|FATAL)|WARNING|Oops|BUG:' | head -60 | sed 's/^/PGCYCLE dmesg /'; break; }
done
echo PGCYCLE-DONE
