#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# The native kernel every result is compared with:
#
#   ./scripts/kernel/build_native_kernel.sh    # linux/.native: Image, modules
#
# Its configuration is nemoOS's own (linux/.cps/.config, from
# scripts/kernel/build_cps_kernel_clean.sh), with Clang's LTO off: the same Linux,
# built as Linux builds itself, with no pass. A comparison is then between
# the two ways of running one kernel and nothing else.
#
# Run it after build_cps_kernel_clean.sh. The other scripts use its output:
#
# - build_alpine_rootfs.sh and build_rootfs.sh boot this kernel to
#   build their media.
# - build_ltp_modules.sh builds LTP's modules against it.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="$(cd "${NEMO_LINUX:-$ROOT/linux}" && pwd)"
CFG="$LINUX/.cps/.config"
[ -f "$CFG" ] || { echo "no $CFG: run scripts/kernel/build_cps_kernel_clean.sh first"; exit 1; }
nemo_find_make
JOBS="${JOBS:-$(nemo_cpus)}"

# The tree nemoOS builds from (scripts/linux-patches); this build directory
# sets no THREAD_SHIFT, so the native kernel keeps arm64's 16 KB.
"$ROOT/scripts/kernel/apply_linux_patches.sh"
cd "$LINUX"
nemo_host_tool_flags
nemo_use_gnu_sed
mkdir -p .native
cp "$CFG" .native/.config
./scripts/config --file .native/.config -d LTO_CLANG_FULL -d LTO_CLANG_THIN \
    -d LTO_CLANG -e LTO_NONE
# The LLVM the CPS kernel is built with, the plugin's, and a matching ld.lld,
# not the clang first on PATH (a Swift toolchain's, older): the two kernels
# compared are compiled alike, and newer trees need a newer clang.
nemo_find_lld
"$MAKE_BIN" ARCH=arm64 LLVM="$LLVM_BIN/" LD="$LLD" O=.native olddefconfig >/dev/null
"$MAKE_BIN" ARCH=arm64 LLVM="$LLVM_BIN/" LD="$LLD" O=.native -j"$JOBS" \
    Image modules
echo "$LINUX/.native/arch/arm64/boot/Image: $(grep -c '^CONFIG_' .native/.config) options"
