# ADR 031: The installer is nemoOS booting a live system that installs a distribution

Status: proposed 2026-11-30

## Context

* ADR 030 makes the image bootable by UEFI. A machine still needs a way to put
  a distribution and the kernel on its disk.
* The distributions' own installers (debian-installer, subiquity) carry their
  own kernel and its modules; nemoOS's modules are linked by the pass against
  one kernel build and cannot be mixed with another's.

## Decision

1. **The medium is a UEFI-bootable disk image**: an EFI system partition with
   GRUB and the nemoOS image, and a root file system holding the installer's
   live system (Debian).
2. **The installer is a script in that live system**, not a distribution
   installer. It asks for the target disk, user name and password or SSH key,
   host name, locale and time zone; partitions the disk (EFI system partition
   and root); debootstraps Debian trixie or Ubuntu 26.04 with the
   distribution's archive keyring and with signatures checked; installs the
   nemoOS image and its modules under /boot and /usr/lib/modules/<release>;
   installs GRUB to the EFI partition and creates the boot entry; and adds
   the user, the host name and sshd.
3. **Signatures are checked.** The keyring package is fetched and its
   fingerprint compared with one pinned in the repository (as
   scripts/locks/alpine-rootfs.lock pins what it builds from). --no-check-gpg is
   not used for an installed system.
4. **The installed system has no test conveniences:** no automatic root
   login, no empty password, no serial autologin. machine-id and host keys
   are made on first boot. An administrator account has sudo.
5. **The medium is built by a script in this repository** from the same locks
   as the test images, reproducibly except for what the mirrors serve.

## Not decided

* Updates. nemoOS's image and modules are one release unit, since modules do
  not load into another kernel build, and the distribution's updater must not
  replace either. Whether a package or a script installs a new release is open.
* Secure Boot (the image is unsigned), disk encryption, a graphical or guided
  installer, and installing from the network.

## Consequences

* One installer path for Debian and Ubuntu.
* The release unit is (image, modules, GRUB entry); nothing in the
  distribution knows it.
