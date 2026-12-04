# ADR 030: nemoOS boots as an EFI application, through Linux's own EFI stub

Status: proposed 2026-11-30, revised 2026-12-01

## Context

* The image is a plain arm64 `Image`: code0 is a branch (boot.S, the header of
  Documentation/arch/arm64/booting.rst), no PE signature. QEMU's -kernel
  loads it and passes a device tree in x0. A UEFI firmware, which is how a
  PC-class arm64 machine starts, cannot load it.
* What differs between boards is only the console UART, a build-time constant
  (nemo_platform_memory.h: QEMU virt). Linux finds everything else in the
  device tree (ADR 008). Servers and laptops hand over ACPI, not a device tree.
* The target is any arm64 machine that speaks the standard firmware interfaces
  (UEFI, ACPI or a device tree, PCI, virtio, NVMe, GPT or MBR), not one cloud
  or one board. Nothing in nemoOS is written for a particular machine; a
  device's driver is a Linux module that loads by its modalias.

## Decision

1. **The image is an EFI application.** code0 becomes the PE "MZ" signature as
   booting.rst specifies, and the PE header points at Linux's own arm64 EFI
   stub (drivers/firmware/efi/libstub), linked into the image. The stub exits
   boot services, builds a device tree carrying the UEFI memory map and the
   ACPI pointer, and enters the kernel at the same entry, with the same x0, as
   a non-EFI boot. nemoOS has one entry protocol; the stub is not rewritten,
   copied or patched (ADR 006, 008).
2. **The stub is not transformed.** It runs before nemoOS and Linux, on the
   firmware's stack, and Linux builds it without LTO, so the pass at the link
   does not see it. Confirmed in step 1 below.
3. **Direct boot keeps working.** QEMU's -kernel takes the same image, as the
   header is valid for both boot paths.
4. **Discovery is Linux's, on either description.** nemoOS reads neither the
   device tree nor ACPI for anything but its own console.
5. **The console UART is found at boot**, from the device tree's stdout-path or
   ACPI's SPCR table, and the TTBR1 alias maps the 1 GiB region holding it.
   The build-time constants stay as the default for a boot with no
   description. A machine with no UART has no console of nemoOS's own; Linux's
   console (EFI framebuffer, DRM) is the user's.
6. **The boot chain is GRUB (grub-efi-arm64)**, installed at the removable-media
   path `EFI/BOOT/BOOTAA64.EFI` so that a firmware with no boot entry in its
   variable store finds it. It is Debian's monolithic image, fetched and
   pinned by hash (scripts/locks/grub-efi.lock), whose prefix is `/EFI/debian`: its
   configuration is `EFI/debian/grub.cfg` on the partition it was loaded from.
   It loads the image as an EFI application and passes the initrd. The
   partition table is GPT, or MBR with the EFI system partition typed 0xEF;
   both are supported and GPT is the default. A U-Boot machine boots the same
   disk through U-Boot's own EFI loader, which runs GRUB. U-Boot's extlinux
   (`extlinux/extlinux.conf`, `booti`) reads the same files too, but needs a
   device tree that the board's environment supplies (`fdt_addr`); it is not
   the path nemoOS relies on. The root file system is named by PARTUUID,
   never by a device node.
7. **A disk image is built for these boots**, by one script
   (scripts/image/build_boot_image.sh), with the table (`gpt`, `mbr`) as an option;
   its system partition carries the configuration of GRUB and of U-Boot, so
   one image serves both. The raw image is the product; qcow2 and vhd are
   conversions of it. Its userspace is Ubuntu 26.04, the same as the test
   image's, in a **cloud profile that is the
   test image's successor**: it holds everything the test image does and then
   undoes the test conveniences (root's automatic login and empty password,
   the `nemoOS-user#` prompt the run driver waits for, unchecked package
   signatures). It adds cloud-init, an SSH server, growing
   the root partition at first boot, and an fstab by UUID. machine-id and host
   keys are made at first boot. It carries no agent or driver of one
   provider.
8. **The root is reachable before any module loads.** The drivers a root needs
   are built in (virtio-blk, SCSI, AHCI, USB storage, NVMe: scripts/kernel/config),
   and the image carries an initramfs made in it by initramfs-tools. The
   modules it names are the nemoOS kernel's, installed before the initramfs is
   made: the native kernel builds the same release name, and its modules do
   not load into nemoOS.

## Not in scope

* Secure Boot: the image is unsigned and the firmware's Secure Boot stays off.
* An installer (ADR 031).
* A driver or an agent for one provider.
* x86: nemoOS is arm64 only.

## Validation, in order

1. QEMU virt with edk2 (AAVMF): firmware, then GRUB, then nemoOS, to the
   shell prompt, once with ACPI and once with a device tree, on a GPT image
   and on an MBR image. Direct boot is re-run alongside (3).
2. The load address: the firmware places the PE anywhere and the stub moves
   the image to its 2 MB aligned base; nemoOS is linked at that base and must
   find itself there.
3. EFI runtime services (efivars, reset, poweroff) under the event loop: they
   run firmware code natively inside a Linux call. Checked in step 1; PSCI is
   the fallback for reset and poweroff.
4. U-Boot on QEMU virt (scripts/locks/uboot-qemu.lock): U-Boot's EFI loader to
   GRUB to nemoOS, on GPT and on MBR.
5. One real machine, chosen afterwards, recorded in the work log. Not decided
   here; its console, drivers and ACPI tables are per machine.

## Alternatives considered

* **An EFI stub of nemoOS's own in boot.S.** Duplicates what Linux has
  (ADR 008) and has to follow its changes.
* **U-Boot `booti` alone.** Works for boards, not for a machine whose
  firmware is UEFI.
* **systemd-boot or the stub alone as BOOTAA64.EFI.** Needs a command line in
  the image or in the firmware's variables; GRUB is what the distributions
  install and what their tools update.

## Consequences

* The header changes (MZ, PE section table), so any tool that read code0 as a
  branch is re-tested.
* nemoOS's UART alias is mapped from a discovered address, not a constant.
* The test image and the cloud image share one userspace lineage; a change to
  the test image reaches the cloud image.
