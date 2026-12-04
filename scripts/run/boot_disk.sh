#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots a disk image of build_boot_image.sh under QEMU virt on this terminal,
# through the firmware it carries: UEFI (edk2) or U-Boot.
#
#   ./scripts/run/boot_disk.sh [image]          # default build/boot-gpt-ubuntu.img
#   BOOT=uboot ./scripts/run/boot_disk.sh       # U-Boot instead of UEFI
#
# From the environment (Ctrl-A X quits QEMU):
#
#   BOOT         uefi (default) or uboot
#   DISK         virtio (default), nvme or scsi (virtio-scsi): the bus the image is on
#   (the image's format follows its name: .qcow2, .vhd, else raw)
#   SNAPSHOT=0   write to the image (default 1: the run leaves it as it was)
#   SSH_PORT=N   forward host port N to the guest's port 22
#   MEM, SMP     guest memory (default 2048M) and cores (default 4)
#   QEMU_EXTRA   more QEMU arguments
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
IMAGE="${1:-$ROOT/build/boot-gpt-ubuntu.img}"
BOOT="${BOOT:-uefi}"
DISK="${DISK:-virtio}"
[ -f "$IMAGE" ] || {
    hint="./nemo disk"
    name="$(basename "$IMAGE")"
    if [[ "$name" == boot-*-*.* ]]; then
        name="${name#boot-}"; name="${name%.*}"
        hint="./nemo disk ${name/-/$' '}"
    fi
    nemo_die "no $IMAGE ($hint)"
}
command -v qemu-system-aarch64 >/dev/null || nemo_die "qemu-system-aarch64 is not installed"

case "$BOOT" in
    uefi)
        CODE="$(nemo_edk2_code)" || nemo_die "no edk2 firmware for QEMU ($(nemo_install_hint qemu-efi-aarch64); EDK2_CODE names one)"
        VARS="$(mktemp "${TMPDIR:-/tmp}/nemo-vars.XXXXXX")"
        trap 'rm -f "${VARS:?}"' EXIT
        nemo_sparse_file "$VARS" $(( 64 * 1048576 ))
        FIRMWARE=(-drive "if=pflash,format=raw,readonly=on,file=$CODE" -drive "if=pflash,format=raw,file=$VARS") ;;
    uboot)
        "$ROOT/scripts/setup/fetch_uboot_qemu.sh" >/dev/null
        FIRMWARE=(-bios "$ROOT/build/uboot/u-boot.bin") ;;
    *) nemo_die "BOOT is uefi or uboot, not $BOOT" ;;
esac

case "$IMAGE" in
    *.qcow2) FORMAT=qcow2 ;;
    *.vhd)   FORMAT=vpc ;;
    *)       FORMAT=raw ;;
esac
SNAPSHOT_ON=on
[ "${SNAPSHOT:-1}" = 0 ] && SNAPSHOT_ON=off
case "$DISK" in
    virtio) DRIVE=(-drive "file=$IMAGE,format=$FORMAT,if=virtio,snapshot=$SNAPSHOT_ON") ;;
    scsi)   DRIVE=(-device virtio-scsi-pci,id=scsi0 -drive "file=$IMAGE,format=$FORMAT,if=none,id=sd0,snapshot=$SNAPSHOT_ON" -device scsi-hd,drive=sd0,bus=scsi0.0) ;;
    nvme)   DRIVE=(-drive "file=$IMAGE,format=$FORMAT,if=none,id=nvm,snapshot=$SNAPSHOT_ON" -device nvme,drive=nvm,serial=nemoos) ;;
    *) nemo_die "DISK is virtio, nvme or scsi, not $DISK" ;;
esac
NIC="user,model=virtio-net-pci"
[ -n "${SSH_PORT:-}" ] && NIC="$NIC,hostfwd=tcp::$SSH_PORT-:22"
echo "$IMAGE via $BOOT${SSH_PORT:+; ssh on port $SSH_PORT}; Ctrl-A X quits"
qemu-system-aarch64 \
    -machine "$(nemo_virt_machine)" -cpu "$(nemo_virt_cpu)" -m "${MEM:-2048M}" -smp "${SMP:-4}" -nographic \
    -nic "$NIC" "${FIRMWARE[@]}" "${DRIVE[@]}" ${QEMU_EXTRA:-}
