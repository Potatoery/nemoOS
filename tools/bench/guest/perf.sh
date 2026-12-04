#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
dmesg | grep -m1 "Run /init" | sed 's/^\[ *\([0-9.]*\)\].*/PERF boot_to_init_s \1 s/'
for r in 1 2 3; do echo "PERF-RUN $r"; python3 /guest/perf.py; done
cd /opt/ltp/testcases/bin
for r in 1 2 3; do for m in "" "-pipe"; do for k in process thread; do for g in 1 4 10; do
  echo "PERF hackbench$m-$k-g$g $(./hackbench $m $g $k 1000 2>&1 | awk '/Time/{print $2}') s"
done; done; done; done
echo PERF-END
