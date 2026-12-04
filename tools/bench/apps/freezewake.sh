#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# freezewake.c in rounds until FREEZEWAKE_S seconds have passed, a worker
# dies or the kernel complains: a cgroup frozen and thawed under fsync, poll
# and signals, the path a 24-hour soak crashed in.
#   SCRIPT=freezewake.sh ./scripts/run/run_apps_bench.sh 1 nemo=<kernel image>
set -u -o pipefail
gcc -O2 -o /tmp/freezewake /b/freezewake.c || { echo FREEZEWAKE build failed; exit 1; }
cg=/sys/fs/cgroup/fw
mkdir -p $cg
end=$((SECONDS + ${FREEZEWAKE_S:-1800}))
round=0
while [ $SECONDS -lt $end ]; do
    round=$((round + 1))
    /tmp/freezewake $cg $((4 << (round % 2))) 60 | sed -u "s/^FREEZEWAKE /FREEZEWAKE $round /" || break
    bad=$(dmesg | grep -cE 'NEMO-(BUG|FATAL)|WARNING|Oops|BUG:')
    echo "FREEZEWAKE $round kernel_complaints $bad"
    [ "$bad" = 0 ] || { dmesg | grep -E -A12 'NEMO-(BUG|FATAL)|WARNING|Oops|BUG:' | head -60 | sed 's/^/FREEZEWAKE dmesg /'; break; }
done
echo FREEZEWAKE-DONE
