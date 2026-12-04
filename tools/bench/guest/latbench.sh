#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Wake-up latency and blocking throughput, for comparing kernels under the
# same rootfs (tools/bench/README.md). Needs wakelat, tpool and pingpong
# beside it (built like /init, static, no libc).
#
#   latbench.sh [repetitions]      (default 3)
#
# "PINGPONG ... p" runs the pair pinned to CPU 0: every round trip is then
# two blocks and two wakes on one core, with no idle exit and no IPI, the
# switch path alone.
B=$(dirname "$0")
H=/opt/ltp/testcases/bin/hackbench
N=${1:-3}
r=1
while [ $r -le $N ]; do
  echo "LAT-RUN $r"
  # pairs wakes-per-pair spinners: alone, many pairs, and under busy CPUs
  for c in "1 4000 0" "4 4000 0" "8 2000 0" "1 4000 4" "4 2000 4" "2 2000 6"; do
    echo "WAKELAT $c | $($B/wakelat $c 2>&1 | tr '\n' ' ')"
  done
  # workers producers jobs work-us
  for c in "4 1 200000 0" "4 4 200000 0" "16 4 200000 0" "4 4 100000 20" "16 4 100000 20" "64 8 100000 5"; do
    echo "TPOOL $c | $($B/tpool $c 2>&1 | tr '\n' ' ')"
  done
  for c in "1 100000" "4 50000" "16 20000" "1 100000 s" "4 50000 s"; do
    echo "PINGPONG $c | $($B/pingpong $c 2>&1 | tr '\n' ' ')"
  done
  for c in "1 100000" "1 100000 s"; do
    echo "PINGPONG $c p | $(taskset 1 $B/pingpong $c 2>&1 | tr '\n' ' ')"
  done
  for m in "" "-pipe"; do for g in 1 4 10; do
    echo "HACKBENCH $m process g$g | $($H $m $g process 1000 2>&1 | grep -o 'Time: [0-9.]*')"
  done; done
  r=$((r + 1))
done
echo LAT-END
