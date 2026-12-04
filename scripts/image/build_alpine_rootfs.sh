#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# The Alpine rootfs LTP runs in: build/initramfs.base.cpio.gz (and its tree,
# build/alpine-rootfs).
#
#   ./scripts/image/build_alpine_rootfs.sh
#
# Built natively for AArch64, in a virt guest under HVF that runs the native
# kernel (scripts/kernel/build_native_kernel.sh) on Alpine's own minirootfs, as
# build_rootfs.sh builds its media. This used
# to run in a Docker container, and so needed an AArch64 Docker host. On an
# x86 host the container ran under qemu-user, and apk's package scripts
# failed there: apk enters a user namespace (unshare(CLONE_NEWUSER)), which
# the kernel refuses to a multi-threaded process, and qemu-user is one.
#
# The guest takes its input from a raw disk that is one tar stream:
#   - the rootfs skeleton: the minirootfs, its repositories, nemoOS's /init;
#   - LTP at the revision in alpine-rootfs.lock (git archive, not the
#     working tree);
#   - kirk.
# It works on a scratch ext4 disk and writes its output to a third disk, as
# another tar stream. The steps inside are the ones the container ran.
#
#===----------------------------------------------------------------------===#

set -euo pipefail

source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
nemo_need cpio gzip tar curl git clang qemu-system-aarch64
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build"
ROOTFS_DIR="$BUILD_DIR/alpine-rootfs"
source "$ROOT_DIR/scripts/locks/alpine-rootfs.lock"
ALPINE_ARCHIVE="$BUILD_DIR/downloads/alpine-minirootfs-$ALPINE_VERSION-aarch64.tar.gz"
INITRAMFS="$BUILD_DIR/initramfs.cpio.gz"
KIRK_ARCHIVE="$BUILD_DIR/downloads/kirk-v$KIRK_VERSION.tar.gz"
NATIVE="${NATIVE:-${NEMO_LINUX:-$ROOT_DIR/linux}/.native/arch/arm64/boot/Image}"
QEMU="${QEMU:-qemu-system-aarch64}"
WORK="$BUILD_DIR/alpine-builder"

mkdir -p "$BUILD_DIR/downloads"
if [[ ! -f "$ALPINE_ARCHIVE" ]]; then
    curl -fL --retry 3 -o "$ALPINE_ARCHIVE" "$ALPINE_ARCHIVE_URL"
fi
actual_archive_sha="$(nemo_sha256 "$ALPINE_ARCHIVE")"
if [[ "$actual_archive_sha" != "$ALPINE_ARCHIVE_SHA256" ]]; then
    echo "Alpine archive checksum mismatch: $actual_archive_sha (delete $ALPINE_ARCHIVE to download it again)" >&2
    exit 1
fi
if ! git -C "$ROOT_DIR/ltp" cat-file -e "$LTP_REVISION^{commit}" 2>/dev/null; then
    echo "LTP revision $LTP_REVISION (scripts/locks/alpine-rootfs.lock) is not in ltp/" >&2
    exit 1
fi
if [[ "$(git -C "$ROOT_DIR" ls-tree HEAD ltp | awk '{print $3}')" != "$LTP_REVISION" ]]; then
    echo "warning: the ltp submodule pointer is not alpine-rootfs.lock's LTP_REVISION" >&2
fi
[[ -f "$NATIVE" ]] || { echo "no native kernel at $NATIVE (scripts/kernel/build_native_kernel.sh)" >&2; exit 1; }

if [[ ! -f "$KIRK_ARCHIVE" ]]; then
    curl -fL --retry 3 -o "$KIRK_ARCHIVE" \
        "https://github.com/linux-test-project/kirk/archive/refs/tags/v$KIRK_VERSION.tar.gz"
fi
actual_kirk_sha="$(nemo_sha256 "$KIRK_ARCHIVE")"
if [[ "$actual_kirk_sha" != "$KIRK_ARCHIVE_SHA256" ]]; then
    echo "Kirk archive checksum mismatch: $actual_kirk_sha" >&2
    exit 1
fi

rm -rf "$WORK"
mkdir -p "$WORK/in/rootfs" "$WORK/in/ltp-src" "$WORK/in/kirk-src" "$WORK/builder"

# The rootfs skeleton, as the container was given it.
tar -xf "$ALPINE_ARCHIVE" -C "$WORK/in/rootfs"
printf '%s\n%s\n' "$ALPINE_MAIN_REPOSITORY" "$ALPINE_COMMUNITY_REPOSITORY" \
    > "$WORK/in/rootfs/etc/apk/repositories"
for key_spec in \
    "alpine-devel@lists.alpinelinux.org-58199dcc.rsa.pub:$ALPINE_KEY_58199DCC_SHA256" \
    "alpine-devel@lists.alpinelinux.org-616ae350.rsa.pub:$ALPINE_KEY_616AE350_SHA256"
do
    key_name="${key_spec%%:*}"
    if [[ "$(nemo_sha256 "$WORK/in/rootfs/etc/apk/keys/$key_name")" != "${key_spec#*:}" ]]; then
        echo "Alpine signing key checksum mismatch: $key_name" >&2
        exit 1
    fi
done
cp /etc/resolv.conf "$WORK/in/rootfs/etc/resolv.conf"
clang -O2 -nostdlib -static -fno-builtin --target=aarch64-linux-gnu -fuse-ld=lld \
    -o "$WORK/in/rootfs/init" "$ROOT_DIR/src/Support/alpine_init.c"
git -C "$ROOT_DIR/ltp" archive "$LTP_REVISION" | tar -x -C "$WORK/in/ltp-src"
# LTP is upstream's own commit; the changes nemoOS makes to it are the patches
# in scripts/ltp-patches, applied to this extracted copy and never to ltp/.
for p in "$ROOT_DIR"/scripts/ltp-patches/*.patch; do
    [[ -f "$p" ]] || continue
    patch -s -p1 -d "$WORK/in/ltp-src" < "$p" || { echo "$(basename "$p") does not apply to LTP $LTP_REVISION" >&2; exit 1; }
done
tar -xzf "$KIRK_ARCHIVE" --strip-components=1 -C "$WORK/in/kirk-src"
# The input disk: one tar stream (a whole number of 512-byte records), with
# no macOS metadata in it.
nemo_tar -c -f "$WORK/input.img" -C "$WORK/in" \
    rootfs ltp-src kirk-src
nemo_sparse_file "$WORK/scratch.img" $((4 * 1024 * 1024 * 1024))
nemo_sparse_file "$WORK/output.img" $((2 * 1024 * 1024 * 1024))

# The builder: Alpine's minirootfs with a /init that builds and powers off.
tar -xf "$ALPINE_ARCHIVE" -C "$WORK/builder"
printf '%s\n%s\n' "$ALPINE_MAIN_REPOSITORY" "$ALPINE_COMMUNITY_REPOSITORY" \
    > "$WORK/builder/etc/apk/repositories"
cat > "$WORK/builder/init" <<'GUEST'
#!/bin/sh
# The kernel gives init no PATH; gcc finds cc1 relative to where PATH finds it.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
mkdir -p /proc /sys /dev /tmp
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
mkdir -p /dev/pts; mount -t devpts devpts /dev/pts
ip link set lo up; ip link set eth0 up
udhcpc -i eth0 -q -n -t 10 >/dev/null 2>&1
if sh -eux /build.sh; then
    echo BUILDER-OK
else
    grep -n -B2 -A12 "checking whether the C compiler works" /w/ltp-build/config.log 2>/dev/null | head -60
    echo BUILDER-FAILED
fi
sync
poweroff -f
GUEST
cat > "$WORK/builder/build.sh" <<'GUEST'
apk add --no-cache \
    acl-dev autoconf automake bison clang cpio e2fsprogs e2fsprogs-extra \
    file flex gcc git keyutils-dev libaio-dev libcap-dev libselinux-dev \
    libsepol-dev libtirpc-dev linux-headers m4 make musl-dev numactl-dev \
    openssl-dev pkgconf sed tar
mke2fs -q -t ext4 /dev/vdb
mkdir -p /w; mount /dev/vdb /w
tar -x -f /dev/vda -C /w
cd /w

apk --root /w/rootfs \
    --repositories-file /w/rootfs/etc/apk/repositories \
    --keys-dir /w/rootfs/etc/apk/keys \
    --update-cache add \
    alpine-base bash bind-tools ca-certificates coreutils curl e2fsprogs \
    e2fsprogs-extra findutils gawk grep iproute2 iputils jq keyutils libaio \
    acl-libs libcap libselinux libsepol libtirpc numactl openssl openrc \
    procps-ng py3-msgpack python3 sed sqlite tar util-linux xz

for source in \
    /w/ltp-src/testcases/kernel/syscalls/fmtmsg/fmtmsg01.c \
    /w/ltp-src/testcases/kernel/syscalls/timer_create/timer_create01.c \
    /w/ltp-src/testcases/kernel/syscalls/timer_create/timer_create03.c
do
    printf "%s\n" \
        "#include \"tst_test.h\"" \
        "static void run(void)" \
        "{" \
        "    tst_brk(TCONF, \"unsupported by Alpine musl libc\");" \
        "}" \
        "static struct tst_test test = {" \
        "    .test_all = run," \
        "};" > "$source"
done
make -C /w/ltp-src autotools
mkdir -p /w/ltp-build
cd /w/ltp-build
/w/ltp-src/configure \
    --build=aarch64-alpine-linux-musl \
    --host=aarch64-alpine-linux-musl \
    --prefix=/opt/ltp \
    CFLAGS="-O2 -g0 -D_GNU_SOURCE" \
    LDFLAGS="-s"
make -f /w/ltp-src/Makefile -C /w/ltp-build top_srcdir=/w/ltp-src \
    top_builddir=/w/ltp-build -j"$(getconf _NPROCESSORS_ONLN)"
make -f /w/ltp-src/Makefile -C /w/ltp-build top_srcdir=/w/ltp-src \
    top_builddir=/w/ltp-build DESTDIR=/w/rootfs install
cp -a /w/kirk-src /w/rootfs/opt/kirk
chmod +x /w/rootfs/opt/kirk/kirk
ln -sf /opt/kirk/kirk /w/rootfs/usr/bin/kirk
find /w/rootfs/opt/ltp -type f -exec /bin/sh -c \
    "for binary do
        if file \"\$binary\" | grep -q ELF; then
            strip --strip-all \"\$binary\"
        fi
    done" sh {} +
printf "%s\n" \
    "fmtmsg01: Alpine musl does not provide addseverity(3)" \
    "timer_create01: excluded by the upstream LTP Alpine build profile" \
    "timer_create03: excluded by the upstream LTP Alpine build profile" \
    > /w/rootfs/opt/ltp/nemo-musl-tconf.txt
install -d /w/rootfs/dev /w/rootfs/proc /w/rootfs/run /w/rootfs/sys /w/rootfs/tmp
chmod 1777 /w/rootfs/tmp
if ! grep -q "^ltp:" /w/rootfs/etc/passwd; then
    chroot /w/rootfs /usr/sbin/adduser -D -g "Unprivileged LTP user" ltp
fi
mkdir -p /w/out
cd /w/rootfs
find . -print0 | cpio --null -o --format=newc --owner=0:0 | gzip -9 > /w/out/initramfs.cpio.gz
tar -c -C /w -f /w/out/rootfs.tar rootfs
tar -c -C /w/out -f /dev/vdc initramfs.cpio.gz rootfs.tar
GUEST
chmod +x "$WORK/builder/init"
( cd "$WORK/builder" && find . -mindepth 1 -print | sed 's|^\./||' |
    cpio -o -H newc 2>/dev/null | gzip -1 ) > "$WORK/builder.cpio.gz"

echo "building in a guest (log: $WORK/console.log)"
"$QEMU" -machine "$(nemo_virt_machine)" -cpu "$(nemo_virt_cpu)" -smp 4 -m 4096 \
    -display none -monitor none -serial "file:$WORK/console.log" \
    -kernel "$NATIVE" -initrd "$WORK/builder.cpio.gz" \
    -append "rdinit=/init console=ttyAMA0 panic=-1" -no-reboot \
    -nic user,model=virtio-net-pci \
    -drive "file=$WORK/input.img,if=virtio,format=raw,readonly=on" \
    -drive "file=$WORK/scratch.img,if=virtio,format=raw" \
    -drive "file=$WORK/output.img,if=virtio,format=raw"
grep -aq BUILDER-OK "$WORK/console.log" ||
    { echo "the guest did not build the rootfs:"; tail -30 "$WORK/console.log"; exit 1; }

mkdir -p "$WORK/out"
tar -x -f "$WORK/output.img" -C "$WORK/out"
cp "$WORK/out/initramfs.cpio.gz" "$INITRAMFS"
# The rootfs archive alone; stage_initramfs_extras.sh composes the image from it.
cp "$INITRAMFS" "$BUILD_DIR/initramfs.base.cpio.gz"
rm -rf "$ROOTFS_DIR"
tar -x -f "$WORK/out/rootfs.tar" -C "$BUILD_DIR" 2>/dev/null || true
mv "$BUILD_DIR/rootfs" "$ROOTFS_DIR"
rm -f "$WORK/scratch.img" "$WORK/output.img" "$WORK/input.img"

test -s "$INITRAMFS"
{
    printf 'alpine_version=%s\n' "$ALPINE_VERSION"
    printf 'alpine_archive_sha256=%s\n' "$ALPINE_ARCHIVE_SHA256"
    printf 'linux_revision=%s\n' "$LINUX_REVISION"
    printf 'ltp_revision=%s\n' "$LTP_REVISION"
    printf 'kirk_version=%s\n' "$KIRK_VERSION"
    printf 'kirk_revision=%s\n' "$KIRK_REVISION"
    printf 'kirk_archive_sha256=%s\n' "$KIRK_ARCHIVE_SHA256"
    printf 'initramfs_sha256=%s\n' "$(nemo_sha256 "$INITRAMFS")"
} > "$BUILD_DIR/alpine-rootfs.manifest"
echo "Built $INITRAMFS"
