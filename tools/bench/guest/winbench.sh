#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Where an event-loop kernel should win: blocked threads' kernel
# memory, a thread's life, a switch on one core, a wake-up across cores.
B=$(dirname "$0")
echo 4194304 > /proc/sys/kernel/pid_max 2>/dev/null
echo 200000 > /proc/sys/kernel/threads-max 2>/dev/null
r=1
while [ $r -le ${1:-1} ]; do
  echo "WIN-RUN $r"
  for n in 1000 10000; do echo "WIN SLEEPERS $n | $($B/sleepers $n 2000 2>&1 | tr '\n' ' ')"; done
  echo "WIN PINNED pipe | $(taskset 1 $B/pingpong 1 100000 2>&1 | tr '\n' ' ')"
  echo "WIN PINNED sock | $(taskset 1 $B/pingpong 1 100000 s 2>&1 | tr '\n' ' ')"
  echo "WIN PAIR pipe | $($B/pingpong 1 100000 2>&1 | tr "\n" " ")"
  echo "WIN WAKE 1 | $($B/wakelat 1 4000 0 2>&1 | tr '\n' ' ')"
  r=$((r + 1))
done
echo WIN-END
