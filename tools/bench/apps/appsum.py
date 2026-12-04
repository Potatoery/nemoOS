#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""Medians of tools/bench/apps/real_apps.sh's results, kernels side by side.

  tools/bench/apps/appsum.py build/apps <name> [<name> ...]

Reads build/apps/<name>-<round>.txt and prints, per measurement, each
kernel's median over its rounds and the ratio of each to the first: above 1
is better for rates (req/s, tps, ops/s, ev/s), below 1 for times (s, ms).
"""
import glob, re, statistics, sys

d, names = sys.argv[1], sys.argv[2:]
runs = {}
for n in names:
    for f in sorted(glob.glob(f"{d}/{n}-*.txt")):
        for line in open(f):
            p = line.split()
            if len(p) < 4 or p[0] != "APP": continue
            v = p[2]
            if p[3] == "latency":
                m = re.match(r"([0-9.]+)(us|ms|s)$", v)
                if not m: continue
                x = float(m.group(1)) * {"us": 0.001, "ms": 1, "s": 1000}[m.group(2)]
                unit = "ms"
            else:
                try: x = float(v)
                except ValueError: continue
                unit = p[3]
            runs.setdefault((p[1], unit), {}).setdefault(n, []).append(x)

print(f"{'measurement':34s}" + "".join(f"{n:>14s}" for n in names) + "".join(f"{n + '/' + names[0]:>16s}" for n in names[1:]))
for (k, unit), per in runs.items():
    if k == "kbuild_rc": continue
    med = [statistics.median(per[n]) if n in per else float("nan") for n in names]
    better_low = unit in ("s", "ms")
    ratios = [(m / med[0]) if med[0] else float("nan") for m in med[1:]]
    print(f"{k + ' (' + unit + ')':34s}" + "".join(f"{m:14.3f}" for m in med) +
          "".join(f"{r:16.2f}" for r in ratios) + ("   (lower is better)" if better_low else ""))
