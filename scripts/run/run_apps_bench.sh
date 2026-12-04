#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# The real-application comparison (tools/bench/apps/real_apps.sh) on
# build/debian-apps.img (scripts/image/build_debian_apps.sh), booting the kernels
# named in turn, round after round, as kernels are compared here: the
# variation between boots is larger than most differences measured.
#
#   ./scripts/run/run_apps_bench.sh <rounds> <name>=<kernel image> ...
#   e.g. ./scripts/run/run_apps_bench.sh 3 nemo=build/nemoOS_qemu.bin \
#            native=linux/.native/arch/arm64/boot/Image
#
# The benchmark goes to the guest as a tar on a second raw disk, so changing
# it does not mean rebuilding the image. SCRIPT names another script there
# (stress.sh, pollwake.sh); LABEL prefixes the results' names. Results:
# build/apps/<LABEL><name>-<round>.txt.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
[ $# -ge 1 ] || { echo "usage: ./scripts/run/run_apps_bench.sh <rounds> <name>=<kernel image> ..." >&2; exit 2; }
ROUNDS=$1; shift
IMAGE="$ROOT/build/debian-apps.img"
[ -f "$IMAGE" ] || { echo "no $IMAGE (scripts/image/build_debian_apps.sh)"; exit 1; }
OUT="$ROOT/build/apps"; mkdir -p "$OUT"
TAR="$OUT/appbench.tar"
SCRIPT="${SCRIPT:-real_apps.sh}"
LABEL="${LABEL:-}"
tar -c -f "$TAR" -C "$ROOT/tools/bench/apps" .
for k in $(seq 1 "$ROUNDS"); do
    for spec in "$@"; do
        name="${spec%%=*}"; kernel="${spec#*=}"
        FORCE=1 ROOT_DISK="$IMAGE" KERNEL="$kernel" MACHINE="$(nemo_virt_machine)" CPU="$(nemo_virt_cpu)" \
          QEMU_EXTRA="-drive file=$TAR,if=virtio,format=raw,readonly=on" \
          RAW_CMD="mkdir -p /b && tar -x -f /dev/vdb -C /b && bash /b/$SCRIPT" \
          "$ROOT/scripts/run/run_ltp_suite.sh" "apps-$LABEL$name-$k" "${BUDGET:-1800}" 4 > "$OUT/$LABEL$name-$k.out" 2>&1 || true
        grep -aE '^(APP|STRESS|SOAK|POLLWAKE|FREEZEWAKE|PGCYCLE|PGSTRESS)' "$ROOT/build/debug-runs/apps-$LABEL$name-$k/serial.log" | tr -d '\r' > "$OUT/$LABEL$name-$k.txt"
        echo "$LABEL$name $k: $(grep -c . "$OUT/$LABEL$name-$k.txt") lines, done=$(grep -cE '(APP|STRESS|SOAK|POLLWAKE|FREEZEWAKE|PGCYCLE|PGSTRESS)-DONE' "$OUT/$LABEL$name-$k.txt")"
    done
done
