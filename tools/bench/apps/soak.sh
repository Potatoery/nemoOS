#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# The real-use milestone's long run: real_apps.sh and stress.sh in turn until
# SOAK_S seconds (default a day) have passed, in one boot. Each round prints
# its results prefixed "SOAK <round>", the memory left after dropping caches,
# the root file system's use and the kernel's error count so far, so a leak
# or a slowdown shows as a trend across rounds. Each line is passed on as it
# comes, so a round that stops shows how far it got.
set -u
end=$((SECONDS + ${SOAK_S:-86400}))
round=0
while [ $SECONDS -lt $end ]; do
    round=$((round + 1))
    bash /b/real_apps.sh 2>/dev/null | grep --line-buffered '^APP ' | sed -u "s/^APP /SOAK $round /"
    bash /b/stress.sh 2>/dev/null | grep --line-buffered '^STRESS ' | grep --line-buffered -v 'STRESS-DMESG' | sed -u "s/^STRESS /SOAK $round /"
    sync; echo 3 > /proc/sys/vm/drop_caches
    echo "SOAK $round mem $(awk '/MemAvailable|^Slab:|^KernelStack:|^PageTables:|^Percpu:/ {printf "%s %s ", $1, $2}' /proc/meminfo)"
    echo "SOAK $round disk $(df --output=used,avail -k / | tail -1)"
    echo "SOAK $round errors $(dmesg | grep -c 'NEMO-FATAL\|NEMO-BUG\|NEMO-ANOM\|Oops\|BUG:\|WARNING:') arena $(dmesg | grep -c NEMO-ARENA) uptime $(cut -d' ' -f1 /proc/uptime)"
done
dmesg | grep 'NEMO-FATAL\|NEMO-BUG\|NEMO-ANOM\|Oops\|BUG:\|WARNING:\|NEMO-ARENA' | head -40 | sed 's/^/SOAK-DMESG /'
echo SOAK-DONE
