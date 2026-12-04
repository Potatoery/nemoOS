# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# The guest command lines the Debian-family image builders share
# (build_rootfs.sh, build_debian_apps.sh). Sourced after a distribution's
# lock file, which names the suite, the mirror, the packages and the apt
# sources. Each function prints a shell fragment for the Alpine guest that
# runs the build under HVF; `\$` in them is the guest's own variable.
#
#===----------------------------------------------------------------------===#
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"

# Network, a root file system on /dev/vda, and debootstrap of the lock's suite
# into /mnt. dpkg-deb runs zstd for the .deb members Ubuntu compresses with
# it. Alpine carries only the newest suites' debootstrap scripts, so a
# suite it lacks uses the lock's generic one.
rootfs_bootstrap() {
    printf '%s\n' "ip link set eth0 up; udhcpc -i eth0 -q -n -t 5 >/dev/null 2>&1; \
apk add --no-cache debootstrap dpkg perl zstd >/dev/null; \
mke2fs -q -t ext4 -L $ROOTFS_NAME /dev/vda; mount /dev/vda /mnt; \
S=/usr/share/debootstrap/scripts; [ -e \$S/$ROOTFS_SUITE ] && S=\$S/$ROOTFS_SUITE || S=\$S/$ROOTFS_SCRIPT; \
debootstrap --no-check-gpg --variant=minbase --arch=arm64 --include=$ROOTFS_PACKAGES $ROOTFS_SUITE /mnt $ROOTFS_MIRROR \$S > /tmp/deb.log 2>&1 || { tail -20 /tmp/deb.log; echo ROOTFS-FAILED; }"
}

# What makes the image usable on first boot: DHCP on any wired link through
# systemd-networkd and DNS through systemd-resolved (neither waits for the
# network at boot), apt's sources, root logged in on the serial console with
# the prompt the run driver waits for (scripts/run/serial_command.py), and the
# caches emptied.
rootfs_finish() {
    local getty='[Service]\nExecStart=\nExecStart=-/sbin/agetty --autologin root --noclear --keep-baud 115200,38400,9600 %%I $TERM\n'
    printf '%s\n' "chroot /mnt systemctl enable systemd-networkd systemd-resolved >/dev/null 2>&1; \
chroot /mnt systemctl disable systemd-networkd-wait-online >/dev/null 2>&1; \
mkdir -p /mnt/etc/systemd/network; \
printf '[Match]\nName=en* eth*\n\n[Network]\nDHCP=yes\n' > /mnt/etc/systemd/network/20-wired.network; \
rm -f /mnt/etc/resolv.conf; ln -s ../run/systemd/resolve/stub-resolv.conf /mnt/etc/resolv.conf; \
rm -f /mnt/etc/apt/sources.list.d/ubuntu.sources /mnt/etc/apt/sources.list.d/debian.sources; \
printf '$ROOTFS_SOURCES' > /mnt/etc/apt/sources.list; \
echo nemoos > /mnt/etc/hostname; chroot /mnt passwd -d root >/dev/null; \
for t in ttyAMA0 ttyAMA1; do mkdir -p /mnt/etc/systemd/system/serial-getty@\$t.service.d; \
printf '$getty' > /mnt/etc/systemd/system/serial-getty@\$t.service.d/autologin.conf; done; \
printf 'export PS1=\"nemoOS-user# \"\n' >> /mnt/root/.bashrc; \
printf '/dev/root / ext4 rw 0 1\n' > /mnt/etc/fstab; \
rm -rf /mnt/var/cache/apt/archives/*.deb /mnt/var/lib/apt/lists/*"
}

# Runs a guest script under HVF on the native kernel, with the image as
# /dev/vda, the extra -drive options as the disks after it, and the script
# itself as the last disk. The console takes at most 4095 characters of
# typed-ahead input and drops the rest, so the guest is typed one short line
# that reads its script from its disk. Prints the size the script reports
# (ROOTFS-SIZE) and fails when it reports ROOTFS-FAILED or never ROOTFS-WRITTEN.
# Needs ROOT and NATIVE from the caller.
rootfs_run() {
    local label=$1 budget=$2 image=$3 script=$4; shift 4
    local file="$ROOT/build/$label.guest.sh" letters=(a b c d e f g) log="$ROOT/build/debug-runs/$label/serial.log"
    printf '%s\n' "$script" > "$file"
    local bytes=$(wc -c < "$file" | tr -d ' ')
    rm -rf "$ROOT/build/debug-runs/$label"
    RAW_CMD="head -c $bytes /dev/vd${letters[$(( $# + 1 ))]} > /tmp/guest.sh; sh /tmp/guest.sh" \
      KERNEL="$NATIVE" MACHINE="$(nemo_virt_machine)" CPU="$(nemo_virt_cpu)" \
      QEMU_EXTRA="-drive file=$image,if=virtio,format=raw $* -drive file=$file,if=virtio,format=raw,readonly=on" \
      "$ROOT/scripts/run/run_ltp_suite.sh" "$label" "$budget" 4 ROOTFS-WRITTEN >/dev/null 2>&1 || true
    rm -f "$file"
    grep -aq "^ROOTFS-FAILED" "$log" && { echo "the guest's install failed"; tail -25 "$log"; return 1; }
    grep -aq "^ROOTFS-WRITTEN" "$log" || { echo "the guest did not write $image"; tail -25 "$log"; return 1; }
    echo "$image: $(grep -a '^ROOTFS-SIZE' "$log" | cut -d' ' -f2) used ($ROOTFS_SUITE from $ROOTFS_MIRROR)"
}
