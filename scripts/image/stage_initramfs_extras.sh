#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Append files the guest needs to the initramfs, without rebuilding it.
#
# A cpio initramfs may be several concatenated archives, and gzip members
# concatenate too, so extras can be added with cat. That matters because the
# rootfs is built in a guest (build_alpine_rootfs.sh) and rebuilding it to add one file is out of
# proportion.
#
# It adds the kernel config at a path LTP looks in, /init, LTP's test modules
# (LTP_MODULES) and the contents of an INITRAMFS_EXTRA directory.
# tst_kconfig.c tries /proc/config.gz first, then
# /lib/modules/$(uname -r)/build/.config, /lib/modules/$(uname -r)/config,
# /boot/config-$(uname -r) and /lib/kernel/config-$(uname -r). The kernel is
# built without CONFIG_IKCONFIG_PROC so the first does not exist, and 53 LTP
# tests break on "Cannot parse kernel .config" as a result.
#
# Idempotent: it checks whether the marker file is already in the archive.
#===----------------------------------------------------------------------===#
set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
nemo_need cpio gzip clang find sed cat mktemp
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
# KERNEL_LINUX: the tree the kernel that boots this archive was built from, when
# that is not NEMO_LINUX's: its config and release are what LTP looks for
# under /boot.
LINUX="${KERNEL_LINUX:-${NEMO_LINUX:-$ROOT/linux}}"
LINUX="$(cd "$LINUX" 2>/dev/null && pwd || echo "$LINUX")"
# INITRAMFS_OUT and INITRAMFS_BASE: another archive, from another base; by
# default build/initramfs.cpio.gz from build/initramfs.base.cpio.gz.
IMG="${INITRAMFS_OUT:-$ROOT/build/initramfs.cpio.gz}"
CFG="$LINUX/.cps/.config"
[ -f "$IMG" ] || [ -n "${INITRAMFS_OUT:-}" ] || { echo "no initramfs at $IMG"; exit 1; }
[ -f "$CFG" ] || { echo "no kernel config at $CFG"; exit 1; }

# The build writes the release it stamps into the image here; reading it
# back out of the image with a pattern missed suffixes such as -dirty, and
# every test that parses the kernel config broke with it.
RELEASE="$(cat "$LINUX/.cps/include/config/kernel.release" 2>/dev/null)"
[ -n "$RELEASE" ] || { echo "could not determine kernel release"; exit 1; }

# The image is always the Alpine rootfs archive plus one extras archive,
# rebuilt here: appending to the previous image grew it by one archive per
# kernel release -- the release changes with every Linux commit -- and each
# carried a "." entry with the staging directory's mode and owner (0700, the
# host user), which the kernel's unpacking applies to /. Unprivileged tests
# could then not reach any file (setfsgid03 looped for ever in getgrgid).
BASE="${INITRAMFS_BASE:-$ROOT/build/initramfs.base.cpio.gz}"
[ -f "$BASE" ] || { echo "no rootfs archive at $BASE (scripts/image/build_alpine_rootfs.sh)"; exit 1; }

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/files/boot"
cp "$CFG" "$STAGE/files/boot/config-$RELEASE"
# /init is nemoOS's (src/Support/alpine_init.c), so it is built with the
# image rather than frozen into the rootfs archive.
clang -O2 -nostdlib -static -fno-builtin --target=aarch64-linux-gnu \
    -fuse-ld=lld -o "$STAGE/files/init" "$ROOT/src/Support/alpine_init.c" ||
    { echo "could not build /init"; exit 1; }
# LTP's test modules for the kernel this run boots
# (scripts/kernel/build_ltp_modules.sh). They go beside LTP's tests, where the tests
# look for them, when the run starts (scripts/run/run_ltp_suite.sh).
if [ -n "${LTP_MODULES:-}" ] && [ -d "$LTP_MODULES" ]; then
    mkdir -p "$STAGE/files/opt/ltp-modules"
    cp "$LTP_MODULES"/*.ko "$STAGE/files/opt/ltp-modules/"
fi
# INITRAMFS_EXTRA names a directory whose contents are added as well, for a
# diagnostic run (a stress script, a probe) without touching the rootfs.
if [ -n "${INITRAMFS_EXTRA:-}" ]; then
    [ -d "$INITRAMFS_EXTRA" ] || { echo "INITRAMFS_EXTRA=$INITRAMFS_EXTRA is not a directory"; exit 1; }
    cp -R "$INITRAMFS_EXTRA/." "$STAGE/files/"
fi
# No "." entry, and root's: the archive adds files, it does not redefine /.
( cd "$STAGE/files" && find . -mindepth 1 -print | sed 's|^\./||' |
      cpio -o -H newc -R 0:0 2>/dev/null | gzip -9 ) > "$STAGE/extra.cpio.gz"
cat "$BASE" "$STAGE/extra.cpio.gz" > "$IMG.tmp" && mv "$IMG.tmp" "$IMG"
echo "initramfs: rootfs + boot/config-$RELEASE${INITRAMFS_EXTRA:+ + $INITRAMFS_EXTRA} ($(wc -c < "$STAGE/extra.cpio.gz" | tr -d ' ') bytes)"
