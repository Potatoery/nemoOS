#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots the cloud image the way an instance is booted, and checks what a
# provider relies on:
#
#   ./scripts/test/test_cloud_image.sh [image]      # default build/boot-gpt-cloud.img
#   BOOT=uboot DISK=nvme ./scripts/test/test_cloud_image.sh
#   RUN="cat /etc/os-release" ./scripts/test/test_cloud_image.sh      # one command, no checks
#
# The image is attached to a disk 1 GiB larger than it is, as a provider
# attaches a bigger volume, with a NoCloud seed (a FAT volume labelled CIDATA
# that holds a user, an SSH key and a host name) beside it. Then, over SSH:
# that cloud-init finished, that the user and the host name are the seed's,
# that sudo works, that root has no password and no login on the console, that
# the machine id and the SSH host keys were made at this boot, that the root
# partition grew to fill the disk, and that the root is the one the kernel
# was told to mount. BOOT, DISK as boot_disk.sh reads them; the log is
# build/boot-tests/<image name without .img>-<BOOT>-<DISK>.log.
#
#===----------------------------------------------------------------------===#
set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
IMAGE="${1:-$ROOT/build/boot-gpt-cloud.img}"
BOOT="${BOOT:-uefi}"
DISK="${DISK:-virtio}"
PORT="${SSH_PORT:-2222}"
BUDGET="${BUDGET:-400}"
[ -f "$IMAGE" ] || nemo_die "no $IMAGE (./nemo disk gpt cloud)"
IMAGE="$(cd "$(dirname "$IMAGE")" && pwd)/$(basename "$IMAGE")"
for tool in ssh ssh-keygen mformat qemu-img; do
    command -v "$tool" >/dev/null || nemo_die "$tool not found"
done

WORK="$(mktemp -d "${TMPDIR:-/tmp}/nemo-cloud-test.XXXXXX")"
LOG="$ROOT/build/boot-tests/$(basename "$IMAGE" .img)-$BOOT-$DISK.log"
mkdir -p "$(dirname "$LOG")"
cleanup() {
    [ -z "${GROUP:-}" ] || kill -KILL -- "-$GROUP" 2>/dev/null
    rm -rf "${WORK:?}"
}
trap cleanup EXIT

ssh-keygen -q -t ed25519 -N '' -f "$WORK/key" -C nemo-test
cat > "$WORK/user-data" <<EOF2
#cloud-config
users:
  - name: nemo
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - $(cat "$WORK/key.pub")
EOF2
printf 'instance-id: nemo-test-1\nlocal-hostname: nemo-cloud-test\n' > "$WORK/meta-data"
nemo_sparse_file "$WORK/seed.img" $(( 4 * 1048576 ))
mformat -i "$WORK/seed.img" -v CIDATA ::
mcopy -i "$WORK/seed.img" "$WORK/user-data" "$WORK/meta-data" ::/

qemu-img create -q -f qcow2 -b "$IMAGE" -F raw "$WORK/disk.qcow2" "$(( $(nemo_file_size "$IMAGE") + 1073741824 ))"
export BOOT DISK SSH_PORT="$PORT" SNAPSHOT=0
export QEMU_EXTRA="-drive file=$WORK/seed.img,format=raw,if=virtio"
set -m
"$ROOT/scripts/run/boot_disk.sh" "$WORK/disk.qcow2" > "$LOG" 2>&1 < /dev/null &
GROUP=$!

SSH=(ssh -p "$PORT" -i "$WORK/key" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
     -o IdentitiesOnly=yes -o ConnectTimeout=5 -o LogLevel=ERROR nemo@127.0.0.1)
deadline=$(( $(date +%s) + BUDGET ))
until "${SSH[@]}" true 2>/dev/null; do
    kill -0 "$GROUP" 2>/dev/null || { echo "FAIL  the VM ended before a login ($LOG)"; exit 1; }
    [ "$(date +%s)" -lt "$deadline" ] || { echo "FAIL  no SSH login within ${BUDGET}s ($LOG)"; exit 1; }
    sleep 5
done

if [ -n "${RUN:-}" ]; then
    "${SSH[@]}" "$RUN"
    "${SSH[@]}" 'sudo poweroff' >/dev/null 2>&1
    exit 0
fi

failed=0
check() {   # $1 what, $2 the command run on the instance, $3 a regex its output must match
    local out
    out="$("${SSH[@]}" "$2" 2>&1)"
    if printf '%s\n' "$out" | grep -Eq "$3"; then echo "pass  $1"; else echo "FAIL  $1: $out"; failed=1; fi
}
check "cloud-init finished"      'cloud-init status --wait'                     'status: done'
check "the host name is the seed's" 'hostname'                                  '^nemo-cloud-test$'
check "sudo works without a password" 'sudo -n true && echo yes'                 '^yes$'
check "root has no password"     'sudo passwd -S root'                          '^root L'
check "the machine id was made at this boot" 'cat /etc/machine-id'              '^[0-9a-f]{32}$'
check "the SSH host keys were made at this boot" 'ls /etc/ssh/ssh_host_ed25519_key' 'ssh_host_ed25519_key'
check "the root is the kernel's PARTUUID" 'findmnt -no SOURCE / && cat /proc/cmdline' 'root=PARTUUID='
check "the root partition filled the disk" 'lsblk -bno SIZE,TYPE,MOUNTPOINT | awk "\$3==\"/\"{print \$1}"' '^[0-9]{10,}$'
check "the system is running"    'systemctl is-system-running --wait'           '^(running|degraded)$'
check "the package sources name this release" 'cat /etc/apt/sources.list /etc/apt/sources.list.d/* 2>/dev/null | grep -E "^(Suites:|deb )" | grep -vc UNAVAILABLE' '^[1-9]'
check "no package source names an unknown release" 'cat /etc/apt/sources.list /etc/apt/sources.list.d/* 2>/dev/null | grep -c UNAVAILABLE' '^0$'
check "apt can update from them" 'sudo apt-get update 2>&1 | grep -cE "^(Err|E:)"' '^0$'
grown="$("${SSH[@]}" 'lsblk -bno SIZE,MOUNTPOINT | awk "\$2==\"/\"{print \$1}"' 2>/dev/null)"
want=$(( $(nemo_file_size "$IMAGE") + 1073741824 ))
if [ -n "$grown" ] && [ "$grown" -gt $(( want - 400 * 1048576 )) ]; then
    echo "pass  the root partition is $(( grown / 1048576 )) MiB of the $(( want / 1048576 )) MiB disk"
else
    echo "FAIL  the root partition is ${grown:-unknown} bytes, the disk $want"
    failed=1
fi
if grep -aq 'automatic login' "$LOG"; then echo "FAIL  the console logged in by itself"; failed=1; else echo "pass  no automatic login on the console"; fi
"${SSH[@]}" 'sudo poweroff' >/dev/null 2>&1
exit $failed
