#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# pollwake.c in rounds until POLLWAKE_S seconds have passed or a pair stalls:
# the lost wake-up a 24-hour soak met once, in pgbench, made to come sooner.
# Rounds alternate between 2 and 4 pairs: with no more threads than CPUs a
# side is mostly asleep when its byte comes, which is when the wake-up races.
#   SCRIPT=pollwake.sh ./scripts/run/run_apps_bench.sh 1 nemo=<kernel image>
set -u -o pipefail
gcc -O2 -pthread -o /tmp/pollwake /b/pollwake.c || { echo POLLWAKE build failed; exit 1; }
end=$((SECONDS + ${POLLWAKE_S:-1800}))
round=0
while [ $SECONDS -lt $end ]; do
    round=$((round + 1))
    /tmp/pollwake $((2 << (round % 2))) 60 | sed -u "s/^POLLWAKE /POLLWAKE $round /" || break
done
echo POLLWAKE-DONE
