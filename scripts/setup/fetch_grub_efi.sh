#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# GRUB's arm64 EFI binary, for the boot disk (build_boot_image.sh):
#
#   ./scripts/setup/fetch_grub_efi.sh        # build/grub/grubaa64.efi
#
# The package named in scripts/locks/grub-efi.lock, checked as lib/deb.sh does.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
source "$NEMO_ROOT/scripts/lib/deb.sh"
source "$NEMO_ROOT/scripts/locks/grub-efi.lock"
nemo_deb_member "$GRUB_DEB_URL" "$GRUB_DEB_SHA256" "$GRUB_EFI_MEMBER" "$GRUB_EFI_SHA256" "$NEMO_ROOT/build/grub" grubaa64.efi
