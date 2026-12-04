#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Application-level multithreaded benchmarks, 3 repetitions.
H=/opt/ltp/testcases/bin/hackbench
R=/tmp/app.out; : > $R
for r in 1 2 3; do
  for m in "" "-pipe"; do for u in thread process; do for g in 1 4 10; do
    echo "HB $m$u g=$g $($H $m $g $u 2000 2>&1 | grep -o 'Time: [0-9.]*')" >> $R
  done; done; done
  for t in "4 1 200000 0" "4 4 200000 0" "16 4 200000 0" "4 4 100000 20" "16 4 100000 20" "64 8 100000 5"; do
    /tpool $t >> $R 2>&1
  done
done
echo APP-BEGIN; cat $R; echo APP-END
