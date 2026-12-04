#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Stress for the real-use milestone's second step, in build/debian-apps.img:
# memory exhausted to the OOM killer again and again, thousands of
# processes and of threads made and torn down, with a service answering
# through it. Prints "STRESS <name> <value>" lines and the memory left
# after each round, so a leak shows as a trend.
#   ./scripts/run/run_apps_bench.sh-style: RAW_CMD='bash /b/stress.sh'
set -u
mem() { awk '/MemAvailable|^Slab:|^KernelStack:|^PageTables:/ {printf "%s %s ", $1, $2} END {print ""}' /proc/meminfo; }
echo "STRESS mem_start $(mem)"
sysctl -q -w kernel.pid_max=65536 kernel.threads-max=100000 vm.max_map_count=262144
ulimit -u unlimited 2>/dev/null

# A hog runs in a unit of its own: systemd stops the unit an OOM-killed
# process belongs to, which would otherwise be the login session running this.
hog() {
    systemd-run --wait -q --collect -p OOMPolicy=continue \
        python3 -c "
b = []
while True: b.append(bytearray(16 << 20))" > /dev/null 2>&1
}

systemctl start redis-server
for round in 1 2 3; do
    # Memory: four hogs at once until the OOM killer takes them, five times.
    for i in 1 2 3 4 5; do
        for h in 1 2 3 4; do hog & done
        wait
    done
    echo "STRESS round${round}_oom_alive $(redis-cli ping)"
    # Processes: 4,000 sleepers, killed together.
    for i in $(seq 1 4000); do sleep 600 & done
    echo "STRESS round${round}_procs $(ps -e --no-headers | wc -l) redis $(redis-cli ping)"
    kill $(jobs -p) 2>/dev/null; wait 2>/dev/null
    # Threads: 4,000 blocked on one event, then released.
    python3 -c "
import threading
e = threading.Event()
ts = [threading.Thread(target=e.wait) for _ in range(4000)]
for t in ts: t.start()
print('STRESS round${round}_threads', threading.active_count())
e.set()
for t in ts: t.join()
"
    echo "STRESS round${round}_redis_rps $(redis-benchmark -q -n 20000 -t get 2>/dev/null | tr '\r' '\n' | awk '/requests per second/ {print $2}')"
    sync; echo 3 > /proc/sys/vm/drop_caches
    echo "STRESS mem_round$round $(mem)"
done
systemctl stop redis-server
echo "STRESS oom_kills $(dmesg | grep -c 'Out of memory: Killed')"
echo "STRESS nemo_bad $(dmesg | grep -c 'NEMO-FATAL\|NEMO-BUG\|NEMO-ANOM\|Oops\|BUG:')"
dmesg | grep 'NEMO-FATAL\|NEMO-BUG\|NEMO-ANOM\|Oops\|BUG:\|NEMO-ARENA' | head -20 | sed 's/^/STRESS-DMESG /'
echo STRESS-DONE
