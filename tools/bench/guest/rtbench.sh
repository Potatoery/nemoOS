#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Timer wake-up latency, what embedded and real-time Linux are judged by
# (cyclic, cyclictest's measurement): one SCHED_FIFO thread per CPU waking
# every interval, alone and under loads (EL0 spinners, syscall spinners,
# pipe ping-pong pairs), and the same as SCHED_OTHER.
#
#   rtbench.sh [repetitions] [interval-us]      (default 1, 1000)
B=$(dirname "$0")
N=${1:-1}
I=${2:-1000}
L=$((5000000 / I))
r=1
while [ $r -le $N ]; do
  echo "RT-RUN $r"
  # threads interval-us loops prio load kind
  for c in "4 $I $L 99 0 0" "4 $I $L 99 8 0" "4 $I $L 99 8 1" "4 $I $L 99 4 2" \
           "4 $I $L 0 0 0" "4 $I $L 0 8 0" "4 $I $L 0 4 2"; do
    echo "CYCLIC $c | $($B/cyclic $c 2>&1 | tr '\n' ' ')"
  done
  r=$((r + 1))
done
echo RT-END
