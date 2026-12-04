#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Put a nemoOS kernel's modules into a Debian or Ubuntu disk image, where modprobe
# looks, and index them:
#
#   ./scripts/image/install_rootfs_modules.sh [debian|ubuntu]   # build/<distro>-root.img
#   NEMO_LINUX=build/linux-virt IMAGE=... ./scripts/image/install_rootfs_modules.sh
#
# Run it after every kernel build: a module is linked by the pass against the
# kernel it was built with (MODVERSIONS is off, so a stale one still loads),
# and its directory is named by that kernel's release. The image itself is
# kernel-independent, so it stays as build_rootfs.sh made it and gains
# one /usr/lib/modules/<release> per kernel; running again replaces that one.
#
# Both distributions' /lib is /usr/lib, so the archive is rooted at usr/. The host has
# no ext4 and no depmod, so the archive is written and indexed in a guest:
# the nemoOS kernel itself, under HVF, with the image as /dev/vda and the
# archive as /dev/vdb. modules.builtin(.modinfo) come from the .modinfo
# section of vmlinux.o with kbuild's own rule, which lets modprobe tell a
# built-in driver (squashfs, loop, ext4) from a missing one. kbuild's target
# for them would relink vmlinux.o, so it is not used. The modules go in without
# debug info (INSTALL_MOD_STRIP=1's --strip-debug): with it they are several
# times larger and do not fit the image.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree the kernel was built from (default linux/).
LINUX="${NEMO_LINUX:-$ROOT/linux}"
LINUX="$(cd "$LINUX" 2>/dev/null && pwd || echo "$LINUX")"
KBUILD="$LINUX/${NEMO_CONFIG_OUT:-.cps}"
DISTRO="${1:-debian}"
IMAGE="${IMAGE:-$ROOT/build/$DISTRO-root.img}"
[ -f "$IMAGE" ] || { echo "no $IMAGE (./scripts/image/build_rootfs.sh $DISTRO)"; exit 1; }
IMAGE="$(cd "$(dirname "$IMAGE")" && pwd)/$(basename "$IMAGE")"
nemo_need rsync
KERNEL="${KERNEL:-$ROOT/build/nemoOS_qemu.bin}"
[ -f "$KERNEL" ] || { echo "no $KERNEL (make build-qemu)"; exit 1; }
KERNEL="$(cd "$(dirname "$KERNEL")" && pwd)/$(basename "$KERNEL")"
[ -f "$KBUILD/vmlinux.o" ] || { echo "no $KBUILD/vmlinux.o (scripts/kernel/build_cps_kernel.sh)"; exit 1; }
REL="$(<"$KBUILD/include/config/kernel.release")"
nemo_find_llvm
OBJCOPY="$LLVM_BIN/llvm-objcopy"
STRIP="$LLVM_BIN/llvm-strip"
[ -x "$OBJCOPY" ] && [ -x "$STRIP" ] || { echo "no llvm-objcopy or llvm-strip in $LLVM_BIN"; exit 1; }

STAGE="$(mktemp -d "$ROOT/build/rootfs-modules.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT
DEST="$STAGE/root/usr/lib/modules/$REL"
mkdir -p "$DEST/kernel"
rsync -a -m --include='*/' --include='*.ko' --exclude='*' "$KBUILD/" "$DEST/kernel/"
find "$DEST/kernel" -name '*.ko' -print0 | xargs -0 -n 64 -P 8 "$STRIP" --strip-debug
cp "$KBUILD/modules.order" "$DEST/"
"$OBJCOPY" -j .modinfo -O binary "$KBUILD/vmlinux.o" "$STAGE/modinfo.raw"
python3 -I - "$STAGE/modinfo.raw" "$DEST" <<'EOF'
import re, sys
raw, dest = sys.argv[1], sys.argv[2]
blob = re.sub(rb"\x00+$", b"\x00", open(raw, "rb").read())
open(dest + "/modules.builtin.modinfo", "wb").write(blob)
files = []
for entry in blob.split(b"\x00"):
    match = re.match(rb"^[A-Za-z0-9:_]*\.file=(.*)$", entry)
    if match:
        files += match.group(1).decode().split(" ")
unique = [f for i, f in enumerate(files) if i == 0 or files[i - 1] != f]
open(dest + "/modules.builtin", "w").write("".join("kernel/%s.ko\n" % f for f in unique))
EOF
MODULES="$(find "$DEST/kernel" -name '*.ko' | wc -l | tr -d ' ')"
[ "$MODULES" -gt 0 ] || { echo "no .ko under $KBUILD"; exit 1; }
nemo_tar_as_root \
    -cf "$STAGE/modules.tar" -C "$STAGE/root" usr

RAW_CMD="mount -t ext4 /dev/vda /mnt && rm -rf /mnt/usr/lib/modules/$REL && tar -xf /dev/vdb -C /mnt && sync; \
chroot /mnt depmod -a $REL; echo MODINST-DEPMOD-\$?; \
find /mnt/usr/lib/modules/$REL -name '*.ko' | wc -l | sed 's/^/MODINST-COUNT /'; \
umount /mnt && sync && echo MODINST-WRITTEN"
rm -rf "$ROOT/build/debug-runs/$DISTRO-modules"
RAW_CMD="$RAW_CMD" KERNEL="$KERNEL" MACHINE="$(nemo_virt_machine)" CPU="$(nemo_virt_cpu)" \
  QEMU_EXTRA="-drive file=$IMAGE,if=virtio,format=raw -drive file=$STAGE/modules.tar,if=virtio,format=raw,readonly=on" \
  "$ROOT/scripts/run/run_ltp_suite.sh" $DISTRO-modules 900 4 >/dev/null 2>&1 || true
LOG="$ROOT/build/debug-runs/$DISTRO-modules/serial.log"
grep -aq "^MODINST-WRITTEN" "$LOG" && grep -aq "^MODINST-DEPMOD-0" "$LOG" ||
    { echo "the guest did not install the modules into $IMAGE"; tail -25 "$LOG"; exit 1; }
echo "$IMAGE: $(grep -a '^MODINST-COUNT' "$LOG" | cut -d' ' -f2) of $MODULES modules for $REL, depmod done"
