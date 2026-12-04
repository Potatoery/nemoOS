#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots disk images of build_boot_image.sh under every firmware and bus the
# host has, and checks that each reaches a prompt with the root named by
# PARTUUID and powers off:
#
#   ./scripts/test/test_boot_image.sh [image...]      # default build/boot-gpt-ubuntu.img and build/boot-mbr-ubuntu.img
#   DISKS="virtio nvme" FIRMWARES="uefi uboot" ./scripts/test/test_boot_image.sh
#
# An image the test images' root logs in to by itself (the prompt
# scripts/run/console_script.py waits for) is needed; the cloud image's is not,
# and scripts/test/test_cloud_image.sh tests that one. The logs are
# build/boot-tests/<image>-<firmware>-<disk>.log. Exit status 0 only if every
# case passed.
#
#===----------------------------------------------------------------------===#
set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
FIRMWARES="${FIRMWARES:-uefi uboot}"
DISKS="${DISKS:-virtio}"
BUDGET="${BUDGET:-300}"
[ $# -gt 0 ] || set -- "$ROOT/build/boot-gpt-ubuntu.img" "$ROOT/build/boot-mbr-ubuntu.img"
OUT="$ROOT/build/boot-tests"
mkdir -p "$OUT"
COMMANDS="$(mktemp "${TMPDIR:-/tmp}/nemo-boot-test.XXXXXX")"
trap 'rm -f "${COMMANDS:?}"' EXIT
printf '%s\n' 'cat /proc/cmdline' 'ls -l /dev/disk/by-partuuid' 'poweroff -f' > "$COMMANDS"

failed=0
for image in "$@"; do
    [ -f "$image" ] || { echo "no $image"; failed=1; continue; }
    for firmware in $FIRMWARES; do
        for disk in $DISKS; do
            case="$(basename "$image" .img)-$firmware-$disk"
            log="$OUT/$case.log"
            BOOT="$firmware" DISK="$disk" python3 -I "$ROOT/scripts/run/console_script.py" "$log" "$BUDGET" "$COMMANDS" -- \
                "$ROOT/scripts/run/boot_disk.sh" "$image" > /dev/null 2>&1
            status=$?
            if [ $status = 0 ] && grep -aq 'root=PARTUUID=' "$log" && grep -aq 'Power down' "$log"; then
                echo "pass  $case"
            else
                echo "FAIL  $case   ($log)"
                failed=1
            fi
        done
    done
done
exit $failed
