#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim

#===----------------------------------------------------------------------===#
#
# Configure and build the CPS-transformed Linux kernel.
#
#   ./scripts/kernel/build_cps_kernel_clean.sh        # about 50 min on an M4
#
# It deletes linux/.cps and rebuilds it, writing linux/.cps/vmlinux.o
# and the modules.
#
#===----------------------------------------------------------------------===#

set -euo pipefail

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[0;33m'
BLUE='\033[0;34m'
NC='\033[0m'

echo -e "${BLUE}=========================================================================${NC}"
echo -e "${BLUE}           NemoCPS v2-Enabled Linux Kernel Build Pipeline                ${NC}"
echo -e "${BLUE}=========================================================================${NC}"

source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
# The tools the build installs for itself (build/bin) come before the
# system's; the kernel is built with the LLVM the pass is built against, which
# nemo_find_lld picks, not with whatever clang is first on PATH.
export PATH="$NEMO_ROOT/build/bin:$PATH"
nemo_use_gnu_sed

# Rebuild the LLVM CPS Pass Plugin before building the kernel
echo -e "\n${YELLOW}[Step 0/3] Rebuilding LLVM CPS Pass Plugin...${NC}"
make -C "$NEMO_ROOT/tools/llvm-cps-pass/build"

# NEMO_LINUX: the Linux source tree to build from (default linux/).
ROOT="$NEMO_ROOT"
LINUX="$(cd "${NEMO_LINUX:-$ROOT/linux}" && pwd)"
export NEMO_LINUX="$LINUX"

# The build is out-of-tree, so removing its output leaves the source checkout
# clean. `make clean` would also walk Documentation/, where on a
# case-insensitive filesystem (macOS's default) Kbuild aliases kbuild and the
# target fails.
echo -e "\n${YELLOW}[Step 1/3] Removing the previous build output...${NC}"
rm -rf "$LINUX/.cps"

cd "$LINUX"

echo -e "\n${YELLOW}[Step 2/3] Configuring the kernel (.cps/.config)...${NC}"
# Ubuntu's arm64 configuration plus the fragments in scripts/kernel/config.
NEMO_LINUX="$LINUX" "$ROOT/scripts/kernel/configure_linux_kernel.sh"

echo -e "\n${YELLOW}[Step 3/3] CPS transformation build (Full LTO)...${NC}"
# One place builds the kernel, so every object carries the same flags.
"$ROOT/scripts/kernel/build_cps_kernel.sh"
