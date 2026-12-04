#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Ubuntu's arm64 kernel configuration, the base of the nemoOS kernel's:
#
#   ./scripts/setup/fetch_ubuntu_kernel_config.sh        # build/ubuntu-kernel/config
#
# The package named in scripts/locks/ubuntu-kernel-config.lock, checked as
# lib/deb.sh does.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
source "$NEMO_ROOT/scripts/lib/deb.sh"
source "$NEMO_ROOT/scripts/locks/ubuntu-kernel-config.lock"
nemo_deb_member "$UBUNTU_KCONFIG_URL" "$UBUNTU_KCONFIG_DEB_SHA256" "$UBUNTU_KCONFIG_MEMBER" "$UBUNTU_KCONFIG_SHA256" "$NEMO_ROOT/build/ubuntu-kernel" config
