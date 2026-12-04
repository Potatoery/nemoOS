#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# A glibc distribution with systemd as PID 1 for nemoOS, as an ext4 disk
# image: Debian arm64 or Ubuntu arm64 (minbase plus systemd and a few command
# line tools), whichever scripts/locks/<distro>-rootfs.lock describes.
#
#   ./scripts/image/build_rootfs.sh [debian|ubuntu]   # build/<distro>-root.img
#   ROOT_DISK=build/debian-root.img RAW_CMD='systemctl is-system-running' \
#       ./scripts/run/run_ltp_suite.sh <label> [budget] [cores]
#
# The Alpine rootfs (scripts/image/build_alpine_rootfs.sh) is musl with nemoOS's
# own /init. These boot as a distribution does: root= a block device,
# init=/lib/systemd/systemd. They are disk images rather than initramfs:
# an initramfs holds the archive and its files in RAM at once.
#
# Built by the Alpine rootfs's own tools, in a virt guest under the host's
# hypervisor running the native kernel, with the image as a virtio-blk disk --
# the host has no ext4 or Debian tools. The guest installs debootstrap with
# apk and debootstraps the lock's suite.
# Alpine carries no Debian or Ubuntu archive keyring, so the packages'
# signatures are not checked (--no-check-gpg): a test image, not one to
# deploy. The image brings up DHCP and DNS by itself (scripts/image/debian_guest_commands.sh)
# and has no modules of the nemoOS kernel until install_rootfs_modules.sh.
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
DISTRO="${1:-debian}"
[ -f "$ROOT/scripts/locks/$DISTRO-rootfs.lock" ] || { echo "usage: $0 [debian|ubuntu]"; exit 2; }
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="${NEMO_LINUX:-$ROOT/linux}"
LINUX="$(cd "$LINUX" 2>/dev/null && pwd || echo "$LINUX")"
source "$ROOT/scripts/locks/$DISTRO-rootfs.lock"
source "$ROOT/scripts/image/debian_guest_commands.sh"
IMAGE="$ROOT/build/$DISTRO-root.img"
NATIVE="${NATIVE:-$LINUX/.native/arch/arm64/boot/Image}"
[ -f "$NATIVE" ] || { echo "no native kernel at $NATIVE (./nemo build, or ./scripts/kernel/build_native_kernel.sh)"; exit 1; }

rm -f "$IMAGE"
nemo_sparse_file "$IMAGE" $((ROOTFS_IMAGE_MB * 1024 * 1024))

rootfs_run "$DISTRO-rootfs" 1800 "$IMAGE" "$(rootfs_bootstrap)"$'\n'"$(rootfs_finish)"$'\n'"du -sh /mnt | sed 's/^/ROOTFS-SIZE /'; umount /mnt; sync; echo ROOTFS-WRITTEN"
