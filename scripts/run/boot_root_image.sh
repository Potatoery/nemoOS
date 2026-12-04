# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots a disk image of a distribution (build_rootfs.sh, build_debian_apps.sh)
# under QEMU virt with the nemoOS kernel, on the terminal. Sourced by
# boot_debian.sh, boot_ubuntu.sh and boot_debian_apps.sh. The guest's root logs
# in on the serial console; Ctrl-A X quits QEMU. From the environment:
#
#   SNAPSHOT=0   write to the image (default 1: the run leaves it as it was)
#   SSH_PORT=N   forward host port N to the guest's port 22
#   MEM, SMP     guest memory (default 2048M) and cores (default 4)
#   KERNEL       the nemoOS image (default build/nemoOS_qemu.bin)
#   QEMU_EXTRA   more QEMU arguments
#
# The host's own virtualization where it has one (HVF on a Mac, KVM on an
# aarch64 Linux host), QEMU's TCG elsewhere.
#
#===----------------------------------------------------------------------===#
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"

boot_qemu() {
    local image=$1 kernel="${KERNEL:-$ROOT/build/nemoOS_qemu.bin}" base hint
    [ -f "$image" ] || {
        base="$(basename "$image" .img)"
        case "$base" in
            *-root) hint="./nemo rootfs ${base%-root}" ;;
            *-apps) hint="./nemo rootfs apps" ;;
            *)      hint="./nemo rootfs" ;;
        esac
        echo "no $image ($hint)"
        return 1
    }
    [ -f "$kernel" ] || { echo "no $kernel (make build-qemu)"; return 1; }
    command -v qemu-system-aarch64 >/dev/null || { echo "qemu-system-aarch64 is not installed"; return 1; }
    local nic="user,model=virtio-net-pci"
    [ -n "${SSH_PORT:-}" ] && nic="$nic,hostfwd=tcp::$SSH_PORT-:22"
    local snapshot=on
    [ "${SNAPSHOT:-1}" = 0 ] && snapshot=off
    echo "$image: root logs in by itself; Ctrl-A X quits${SSH_PORT:+; ssh on port $SSH_PORT}$([ $snapshot = on ] && echo '; changes are discarded (SNAPSHOT=0 keeps them)')"
    exec qemu-system-aarch64 \
        -machine "$(nemo_virt_machine)" -cpu "$(nemo_virt_cpu)" -m "${MEM:-2048M}" -smp "${SMP:-4}" -nographic \
        -nic "$nic" \
        -kernel "$kernel" \
        -drive "file=$image,if=virtio,format=raw,snapshot=$snapshot" \
        -append "root=/dev/vda init=/lib/systemd/systemd rw rodata=noalias" ${QEMU_EXTRA:-}
}
