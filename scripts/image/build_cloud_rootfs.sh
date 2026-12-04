#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# The cloud image's root file system: the Ubuntu test image's successor
# (docs/adr/030-efi-boot.md), as an ext4 image:
#
#   ./scripts/image/build_cloud_rootfs.sh        # build/cloud-root.img and build/cloud-initrd.img
#
# Built as build_rootfs.sh builds its image, in a guest under HVF running the
# native kernel: the suite of scripts/locks/ubuntu-rootfs.lock, then CLOUD_PACKAGES
# (scripts/locks/cloud-rootfs.lock) installed with apt inside the new root, which
# checks their signatures. What the test image does for its own use is then
# undone: root's automatic login on the serial console, its empty password and
# the prompt the run driver waits for. The machine id and the SSH host keys are
# left for the first boot to make, and the root is named by file system label,
# not by a device node.
#
# The nemoOS kernel's modules go in next (install_rootfs_modules.sh), and last
# an initramfs is made in the image by initramfs-tools, in a guest that is the
# nemoOS kernel itself: it is the one whose modules the initramfs names.
#
# The packages of the first stage (debootstrap) are not signature-checked, as
# the Alpine guest carries no Ubuntu keyring (ADR 031 pins one).
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="${NEMO_LINUX:-$ROOT/linux}"
LINUX="$(cd "$LINUX" 2>/dev/null && pwd || echo "$LINUX")"
source "$ROOT/scripts/locks/cloud-rootfs.lock"
source "$ROOT/scripts/image/debian_guest_commands.sh"
IMAGE="$ROOT/build/cloud-root.img"
INITRD="$ROOT/build/cloud-initrd.img"
NATIVE="${NATIVE:-$LINUX/.native/arch/arm64/boot/Image}"
KERNEL="${KERNEL:-$ROOT/build/nemoOS_qemu.bin}"
[ -f "$NATIVE" ] || nemo_die "no native kernel at $NATIVE"
[ -f "$KERNEL" ] || nemo_die "no $KERNEL (make build-qemu)"
REL="$(<"$LINUX/${NEMO_CONFIG_OUT:-.cps}/include/config/kernel.release")"

rm -f "$IMAGE" "$INITRD"
nemo_sparse_file "$IMAGE" $((ROOTFS_IMAGE_MB * 1024 * 1024))

script="$(rootfs_bootstrap)"$'\n'"for d in dev proc sys; do mount --bind /\$d /mnt/\$d; done; cp /etc/resolv.conf /mnt/etc/resolv.conf; \
printf '#!/bin/sh\nexit 101\n' > /mnt/usr/sbin/policy-rc.d; chmod +x /mnt/usr/sbin/policy-rc.d; \
printf '$ROOTFS_SOURCES' > /mnt/etc/apt/sources.list; \
chroot /mnt apt-get update > /tmp/apt.log 2>&1; \
chroot /mnt env DEBIAN_FRONTEND=noninteractive apt-get -y --no-install-recommends install $CLOUD_PACKAGES >> /tmp/apt.log 2>&1 || { tail -20 /tmp/apt.log; echo ROOTFS-FAILED; }; \
rm -f /mnt/usr/sbin/policy-rc.d"$'\n'"$(rootfs_finish)"$'\n'"rm -rf /mnt/etc/systemd/system/serial-getty@ttyAMA0.service.d /mnt/etc/systemd/system/serial-getty@ttyAMA1.service.d; \
sed -i '/nemoOS-user#/d' /mnt/root/.bashrc; chroot /mnt passwd -l root >/dev/null; \
echo localhost > /mnt/etc/hostname; \
: > /mnt/etc/machine-id; rm -f /mnt/var/lib/dbus/machine-id /mnt/etc/ssh/ssh_host_*; \
printf 'LABEL=$ROOTFS_NAME / ext4 defaults 0 1\n' > /mnt/etc/fstab; \
chroot /mnt apt-get clean; rm -rf /mnt/var/lib/apt/lists/*; \
for d in sys proc dev; do umount /mnt/\$d; done; \
du -sh /mnt | sed 's/^/ROOTFS-SIZE /'; umount /mnt; sync; echo ROOTFS-WRITTEN"
rootfs_run cloud-rootfs 3600 "$IMAGE" "$script"

NEMO_LINUX="$LINUX" "$ROOT/scripts/image/install_rootfs_modules.sh" cloud

OUTDISK="$ROOT/build/cloud-initrd.raw"
nemo_sparse_file "$OUTDISK" $((256 * 1048576))
RAW_CMD="mount -t ext4 /dev/vda /mnt && for d in dev proc sys; do mount --bind /\$d /mnt/\$d; done; \
chroot /mnt update-initramfs -c -k $REL > /tmp/initramfs.log 2>&1; echo INITRD-MAKE-\$?; \
ls -l /mnt/boot | sed 's/^/INITRD-LS /'; \
stat -c %s /mnt/boot/initrd.img-$REL | sed 's/^/INITRD-SIZE /'; \
dd if=/mnt/boot/initrd.img-$REL of=/dev/vdb bs=1M conv=notrunc 2>/dev/null; \
for d in sys proc dev; do umount /mnt/\$d; done; umount /mnt && sync && echo INITRD-WRITTEN"
rm -rf "$ROOT/build/debug-runs/cloud-initrd"
RAW_CMD="$RAW_CMD" KERNEL="$KERNEL" MACHINE="$(nemo_virt_machine)" CPU="$(nemo_virt_cpu)" \
  QEMU_EXTRA="-drive file=$IMAGE,if=virtio,format=raw -drive file=$OUTDISK,if=virtio,format=raw" \
  "$ROOT/scripts/run/run_ltp_suite.sh" cloud-initrd 900 4 >/dev/null 2>&1 || true
LOG="$ROOT/build/debug-runs/cloud-initrd/serial.log"
grep -aq "^INITRD-WRITTEN" "$LOG" && grep -aq "^INITRD-MAKE-0" "$LOG" ||
    { echo "the guest did not make the initramfs"; tail -25 "$LOG"; rm -f "$OUTDISK"; exit 1; }
SIZE="$(grep -a '^INITRD-SIZE' "$LOG" | cut -d' ' -f2 | tr -d '\r')"
head -c "$SIZE" "$OUTDISK" > "$INITRD"
rm -f "$OUTDISK"
echo "$INITRD: $SIZE bytes for $REL"
