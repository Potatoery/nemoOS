#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# U-Boot for QEMU virt, for testing the boot disk's U-Boot path:
#
#   ./scripts/setup/fetch_uboot_qemu.sh        # build/uboot/u-boot.bin
#
# The package named in scripts/locks/uboot-qemu.lock, checked as lib/deb.sh does.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
source "$NEMO_ROOT/scripts/lib/deb.sh"
source "$NEMO_ROOT/scripts/locks/uboot-qemu.lock"
nemo_deb_member "$UBOOT_DEB_URL" "$UBOOT_DEB_SHA256" "$UBOOT_MEMBER" "$UBOOT_SHA256" "$NEMO_ROOT/build/uboot" u-boot.bin
