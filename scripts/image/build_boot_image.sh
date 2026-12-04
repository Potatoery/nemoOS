#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# A disk image any arm64 machine with UEFI or U-Boot can boot nemoOS from
# (docs/adr/030-efi-boot.md):
#
#   ./scripts/image/build_boot_image.sh          # build/boot-gpt-ubuntu.img
#   PARTTABLE=mbr ./scripts/image/build_boot_image.sh
#
#   partition 1  FAT32 EFI system partition: GRUB at EFI/BOOT/BOOTAA64.EFI
#                (the removable-media path, so a firmware with no boot entry
#                finds it) with its configuration at EFI/debian/grub.cfg (the
#                prefix the binary is built with), nemoOS at
#                EFI/nemoos/nemoos.efi, and U-Boot's extlinux.conf
#   partition 2  ext4: a root file system image as it is (ROOTFS), named by
#                PARTUUID, never by a device node
#
# From the environment:
#
#   PARTTABLE    gpt (default) or mbr; mbr types the system partition 0xEF
#   KERNEL       the nemoOS image (default build/nemoOS_qemu.bin)
#   ROOTFS       the root file system image (default build/ubuntu-root.img)
#   GRUB_EFI     GRUB's arm64 EFI binary (default build/grub/grubaa64.efi, from
#                ./nemo setup); empty leaves no loader at the removable-media
#                path, for a shell or U-Boot to start nemoOS
#   INITRD       an initramfs, loaded beside the kernel
#   CMDLINE      what follows root=PARTUUID=... on the kernel command line; the
#                default asks an initramfs with open-iscsi to log in to the boot
#                volume iBFT names, and to leave the network alone where there
#                is no iBFT
#   FORMATS      more formats of the image beside the raw one, as qemu-img names
#                them: qcow2, vpc (the .vhd a cloud imports, fixed size)
#   OUT          the image (default build/boot-$PARTTABLE-<the ROOTFS's name>.img)
#
# The FAT partition is written by the host with mtools, which needs no mount
# and no root and behaves the same on macOS and Linux.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
command -v mformat >/dev/null || nemo_die "mtools not found ($(nemo_install_hint mtools); ./nemo setup installs it)"
PARTTABLE="${PARTTABLE:-gpt}"
case "$PARTTABLE" in gpt|mbr) ;; *) nemo_die "PARTTABLE is gpt or mbr, not $PARTTABLE" ;; esac
KERNEL="${KERNEL:-$ROOT/build/nemoOS_qemu.bin}"
ROOTFS="${ROOTFS:-$ROOT/build/ubuntu-root.img}"
GRUB_EFI="${GRUB_EFI-$ROOT/build/grub/grubaa64.efi}"
INITRD="${INITRD:-}"
CMDLINE="${CMDLINE:-init=/lib/systemd/systemd rw rodata=noalias iscsi_auto iscsi_auto_skip_initramfs_networking}"
OUT="${OUT:-$ROOT/build/boot-$PARTTABLE-$(basename "$ROOTFS" -root.img).img}"
[ -f "$KERNEL" ] || nemo_die "no $KERNEL (make build-qemu)"
[ -f "$ROOTFS" ] || nemo_die "no $ROOTFS (./nemo rootfs ubuntu)"
[ -z "$GRUB_EFI" ] || [ -f "$GRUB_EFI" ] || nemo_die "no $GRUB_EFI (./nemo setup fetches it; GRUB_EFI= builds a disk without a loader)"
[ -z "$INITRD" ] || [ -f "$INITRD" ] || nemo_die "no $INITRD"

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/nemo-boot-image.XXXXXX")"
trap 'rm -rf "${STAGE:?}"' EXIT
MIB=1048576

# The identifiers a partition table is made of, chosen first because the boot
# configuration on the system partition names the root by one of them.
IDS="$(python3 - "$PARTTABLE" <<'EOF'
import os, struct, sys, uuid
if sys.argv[1] == 'mbr':
    sig = os.urandom(4)
    print('DISK_ID=' + sig.hex())
    print('ROOT_PARTUUID=%08x-02' % struct.unpack('<I', sig)[0])
else:
    print('DISK_ID=' + str(uuid.uuid4()))
    print('ESP_ID=' + str(uuid.uuid4()))
    root = str(uuid.uuid4())
    print('ROOT_ID=' + root)
    print('ROOT_PARTUUID=' + root)
EOF
)"
eval "$IDS"

mkdir -p "$STAGE/esp/EFI/BOOT" "$STAGE/esp/EFI/debian" "$STAGE/esp/EFI/nemoos" "$STAGE/esp/extlinux"
cp "$KERNEL" "$STAGE/esp/EFI/nemoos/nemoos.efi"
[ -z "$INITRD" ] || cp "$INITRD" "$STAGE/esp/EFI/nemoos/initrd.img"
[ -z "$GRUB_EFI" ] || cp "$GRUB_EFI" "$STAGE/esp/EFI/BOOT/BOOTAA64.EFI"
APPEND="root=PARTUUID=$ROOT_PARTUUID $CMDLINE"
{
    echo "set timeout=1"
    echo "menuentry 'nemoOS' {"
    echo "    linux /EFI/nemoos/nemoos.efi $APPEND"
    [ -z "$INITRD" ] || echo "    initrd /EFI/nemoos/initrd.img"
    echo "}"
} > "$STAGE/esp/EFI/debian/grub.cfg"
{
    echo "default nemoos"
    echo "timeout 10"
    echo "label nemoos"
    echo "    kernel /EFI/nemoos/nemoos.efi"
    [ -z "$INITRD" ] || echo "    initrd /EFI/nemoos/initrd.img"
    echo "    append $APPEND"
} > "$STAGE/esp/extlinux/extlinux.conf"

# Room for what the partition holds, in whole MiB, with 32 MiB over for
# the file system's own tables and for a later kernel.
ESP_BYTES=$(( $(du -sk "$STAGE/esp" | cut -f1) * 1024 + 32 * MIB ))
ESP_MB=$(( (ESP_BYTES + MIB - 1) / MIB ))
ESP_SECTORS=$(( ESP_MB * 2048 ))
nemo_sparse_file "$STAGE/esp.fat" $(( ESP_SECTORS * 512 ))
mformat -i "$STAGE/esp.fat" -F -T "$ESP_SECTORS" -v ESP -c 1 ::
mmd -i "$STAGE/esp.fat" ::/EFI ::/EFI/BOOT ::/EFI/debian ::/EFI/nemoos ::/extlinux
for f in $(cd "$STAGE/esp" && find . -type f | sed 's#^\./##'); do
    mcopy -i "$STAGE/esp.fat" "$STAGE/esp/$f" "::/$f"
    mtype -i "$STAGE/esp.fat" "::/$f" | cmp -s - "$STAGE/esp/$f" ||
        nemo_die "the system partition does not hold $f as it was staged"
done

mkdir -p "$(dirname "$OUT")"
python3 - "$PARTTABLE" "$OUT" "$STAGE/esp.fat" "$ROOTFS" "${DISK_ID:-}" "${ESP_ID:-}" "${ROOT_ID:-}" <<'EOF'
import binascii, os, struct, sys, uuid, zlib
table, out, esp, root, disk_id, esp_id, root_id = sys.argv[1:8]
SECTOR, ALIGN = 512, 2048
esp_sectors = os.path.getsize(esp) // SECTOR
root_sectors = (os.path.getsize(root) + SECTOR - 1) // SECTOR
esp_start = ALIGN
root_start = esp_start + (esp_sectors + ALIGN - 1) // ALIGN * ALIGN
used = root_start + root_sectors
# A GPT keeps a second copy of its table after the last partition.
total = (used + 33 + ALIGN - 1) // ALIGN * ALIGN if table == 'gpt' else used
last = total - 1

def chs_entry(boot, kind, start, count):
    return struct.pack('<B3sB3sII', boot, b'\xfe\xff\xff', kind, b'\xfe\xff\xff', start, count)

# U-Boot's distro boot reads extlinux.conf only from a bootable partition:
# the MBR's active flag, or the GPT's legacy-BIOS-bootable attribute.
def gpt_entry(kind, unique, first, final, name, attrs=0):
    return (uuid.UUID(kind).bytes_le + uuid.UUID(unique).bytes_le +
            struct.pack('<QQQ', first, final, attrs) + name.encode('utf-16-le').ljust(72, b'\0'))

def gpt_header(current, backup, entries_lba, entries_crc):
    h = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x00010000, 92, 0, 0, current, backup,
                    ALIGN, total - 34, uuid.UUID(disk_id).bytes_le, entries_lba, 128, 128, entries_crc)
    h = h[:16] + struct.pack('<I', zlib.crc32(h[:16] + b'\0\0\0\0' + h[20:]) & 0xffffffff) + h[20:]
    return h.ljust(SECTOR, b'\0')

with open(out, 'wb') as o:
    if table == 'mbr':
        mbr = bytearray(SECTOR)
        mbr[440:444] = bytes.fromhex(disk_id)
        mbr[446:462] = chs_entry(0x80, 0xef, esp_start, esp_sectors)
        mbr[462:478] = chs_entry(0x00, 0x83, root_start, root_sectors)
        mbr[510:512] = b'\x55\xaa'
        o.write(mbr)
    else:
        protective = bytearray(SECTOR)
        protective[446:462] = chs_entry(0x00, 0xee, 1, min(last, 0xffffffff))
        protective[510:512] = b'\x55\xaa'
        o.write(protective)
        entries = (gpt_entry('c12a7328-f81f-11d2-ba4b-00a0c93ec93b', esp_id, esp_start,
                             esp_start + esp_sectors - 1, 'EFI system partition', 4) +
                   gpt_entry('0fc63daf-8483-4772-8e79-3d69d8477de4', root_id, root_start,
                             root_start + root_sectors - 1, 'root')).ljust(128 * 128, b'\0')
        crc = zlib.crc32(entries) & 0xffffffff
        o.seek(1 * SECTOR); o.write(gpt_header(1, last, 2, crc))
        o.seek(2 * SECTOR); o.write(entries)
        o.seek((total - 33) * SECTOR); o.write(entries)
        o.seek(last * SECTOR); o.write(gpt_header(last, 1, total - 33, crc))
    # An all-zero chunk is left as a hole, so the image stays as small as its data.
    for path, at in ((esp, esp_start), (root, root_start)):
        o.seek(at * SECTOR)
        with open(path, 'rb') as f:
            while chunk := f.read(1 << 20):
                if chunk.count(0) == len(chunk):
                    o.seek(len(chunk), 1)
                else:
                    o.write(chunk)
    o.truncate(total * SECTOR)
print(f'{out}: {total * SECTOR >> 20} MiB, {table}, system partition at sector {esp_start}, root at sector {root_start}')
EOF
for format in ${FORMATS:-}; do
    case "$format" in
        vpc)   extension=vhd; options=(-o subformat=fixed,force_size=on) ;;
        qcow2) extension=qcow2; options=(-c) ;;
        *)     nemo_die "FORMATS names qcow2 or vpc, not $format" ;;
    esac
    command -v qemu-img >/dev/null || nemo_die "qemu-img not found ($(nemo_install_hint qemu))"
    qemu-img convert -f raw -O "$format" ${options[@]+"${options[@]}"} "$OUT" "${OUT%.img}.$extension"
    echo "${OUT%.img}.$extension: $(nemo_file_size "${OUT%.img}.$extension") bytes ($format)"
done
echo "root=PARTUUID=$ROOT_PARTUUID"
