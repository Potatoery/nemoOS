#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots Debian with the benchmark applications (nginx, redis, postgresql, gcc,
# python3; the services are not started) under QEMU on this terminal.
# scripts/run/boot_root_image.sh lists the environment it reads.
#
#   ./scripts/run/boot_debian_apps.sh
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
source "$ROOT/scripts/run/boot_root_image.sh"
boot_qemu "$ROOT/build/debian-apps.img"
