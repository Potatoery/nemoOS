#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Debian arm64 with the applications the real-use comparison runs (web
# server and load generators, databases, a compiler and a kernel tree to
# build), as an ext4 disk image:
#
#   ./scripts/image/build_debian_apps.sh             # build/debian-apps.img
#   ROOT_DISK=build/debian-apps.img RAW_CMD='...' \
#       ./scripts/run/run_ltp_suite.sh <label> [budget] [cores]
#
# Built as build_rootfs.sh builds its image, in a virt guest under
# HVF running the native kernel: debootstrap of debian-rootfs.lock's suite,
# then DEBIAN_APPS_PACKAGES installed with apt inside the new root. Services
# are neither started during the install nor enabled at boot: a benchmark
# starts what it measures, on both kernels alike. The kernel tree is the
# linux submodule's HEAD, made by git archive on the host and handed to the
# guest as a second raw disk, so nothing beyond Debian's packages is
# downloaded. Packages' signatures are not checked (--no-check-gpg): a test
# image, not one to deploy.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="${NEMO_LINUX:-$ROOT/linux}"
LINUX="$(cd "$LINUX" 2>/dev/null && pwd || echo "$LINUX")"
source "$ROOT/scripts/locks/debian-rootfs.lock"
source "$ROOT/scripts/image/debian_guest_commands.sh"
IMAGE="$ROOT/build/debian-apps.img"
SRC="$ROOT/build/debian-apps-linux.tar"
NATIVE="${NATIVE:-$LINUX/.native/arch/arm64/boot/Image}"
[ -f "$NATIVE" ] || { echo "no native kernel at $NATIVE (./nemo build, or ./scripts/kernel/build_native_kernel.sh)"; exit 1; }

git -C "$LINUX" archive --format=tar --prefix=linux/ HEAD > "$SRC"
rm -f "$IMAGE"
nemo_sparse_file "$IMAGE" $((DEBIAN_APPS_IMAGE_MB * 1024 * 1024))

script="$(rootfs_bootstrap)"$'\n'"for d in dev proc sys; do mount --bind /\$d /mnt/\$d; done; cp /etc/resolv.conf /mnt/etc/resolv.conf; \
printf '#!/bin/sh\nexit 101\n' > /mnt/usr/sbin/policy-rc.d; chmod +x /mnt/usr/sbin/policy-rc.d; \
echo 'deb [trusted=yes] $ROOTFS_MIRROR $ROOTFS_SUITE main' > /mnt/etc/apt/sources.list; \
chroot /mnt apt-get update > /tmp/apt.log 2>&1; \
chroot /mnt env DEBIAN_FRONTEND=noninteractive apt-get -y --no-install-recommends install $DEBIAN_APPS_PACKAGES >> /tmp/apt.log 2>&1 || { tail -20 /tmp/apt.log; echo ROOTFS-FAILED; }; \
rm -f /mnt/usr/sbin/policy-rc.d; \
for s in nginx postgresql redis-server; do chroot /mnt systemctl disable \$s >/dev/null 2>&1; done; \
mkdir -p /mnt/opt/src; tar -x -f /dev/vdb -C /mnt/opt/src"$'\n'"$(rootfs_finish)"$'\n'"for d in sys proc dev; do umount /mnt/\$d; done; \
du -sh /mnt | sed 's/^/ROOTFS-SIZE /'; umount /mnt; sync; echo ROOTFS-WRITTEN"
rootfs_run debian-apps 3600 "$IMAGE" "$script" "-drive file=$SRC,if=virtio,format=raw,readonly=on" || { rm -f "$SRC"; exit 1; }
rm -f "$SRC"
