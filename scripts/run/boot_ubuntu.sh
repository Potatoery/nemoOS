#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots Ubuntu 26.04 under QEMU on this terminal (scripts/run/boot_root_image.sh
# lists the environment it reads).
#
#   ./scripts/run/boot_ubuntu.sh
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
source "$ROOT/scripts/run/boot_root_image.sh"
boot_qemu "$ROOT/build/ubuntu-root.img"
