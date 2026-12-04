#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# LTP's test modules, built against the kernels they are loaded into:
#
#   ./scripts/kernel/build_ltp_modules.sh      # build/ltp-modules/{cps,native}
#
# A module is built by kbuild out of tree (M=), once against linux/.cps
# and once against linux/.native.
#
# - The nemoOS kernel (.cps) gets modules transformed by the pass. Its
#   link loads the pass through scripts/kernel/cps_lto_ld.sh, as the kernel's does.
# - The native kernel (.native) gets plain modules.
#
# The two kernels report the same release, so a module built for one would
# load into the other: the run picks the set for its kernel (LTP_MODULES in
# scripts/run/run_ltp_suite.sh).
#
# The sources are copied out of the ltp submodule, so building them writes
# nothing there.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="$(cd "${NEMO_LINUX:-$ROOT/linux}" && pwd)"
# LTP_MODULES_OUT: where they go, one directory per kernel tree.
OUT="${LTP_MODULES_OUT:-$ROOT/build/ltp-modules}"
PLUGIN="$NEMO_PLUGIN"
# clang and ld.lld are the LLVM the pass plugin links, as
# build_cps_kernel.sh finds them: clang refuses another LLVM's plugin
# ("Wrong API version on plugin"), and the clang and ld.lld first on PATH can
# be a Swift toolchain's.
nemo_find_lld
CLANG="$LLVM_BIN/clang"
export NEMO_REAL_LD="$LLD"
nemo_find_make
DIRS=(kernel/syscalls/init_module kernel/syscalls/finit_module
      kernel/syscalls/delete_module commands/insmod commands/lsmod
      kernel/device-drivers/uaccess kernel/firmware/fw_load)

build() {   # $1 cps|native, $2 the kernel's build directory under linux/
    local kind=$1 tree=$2 work="$OUT/src-$1" d m c f
    rm -rf "$work" "$OUT/$kind"
    mkdir -p "$work" "$OUT/$kind"
    for d in "${DIRS[@]}"; do
        m="$work/$(basename "$d")"
        mkdir -p "$m"
        cp "$ROOT/ltp/testcases/$d"/*.c "$m/"
        for f in "$ROOT/ltp/testcases/$d"/*.h; do
            [ -e "$f" ] && cp "$f" "$m/"
        done
        # The modules' sources, as obj-m lists them; the test programs
        # beside them are LTP's own build's.
        grep -h '^obj-m' "$ROOT/ltp/testcases/$d/Makefile" > "$m/Kbuild"
        for c in "$m"/*.c; do
            grep -q "MODULE_LICENSE" "$c" || rm -f "$c"
        done
        if [ $kind = cps ]; then
            ( cd "$LINUX" && "$MAKE_BIN" ARCH=arm64 LLVM=1 O=$tree M="$m" \
                CC="$CLANG" LD="$ROOT/scripts/kernel/cps_lto_ld.sh" \
                KCFLAGS="-fpass-plugin=$PLUGIN" modules ) > "$m/build.log" 2>&1
        else
            ( cd "$LINUX" && "$MAKE_BIN" ARCH=arm64 LLVM=1 O=$tree M="$m" \
                CC="$CLANG" LD="$LLD" modules ) > "$m/build.log" 2>&1
        fi || { echo "$kind $(basename "$d"): build failed"; tail -5 "$m/build.log"; exit 1; }
        cp "$m"/*.ko "$OUT/$kind/"
    done
    echo "$kind: $(ls "$OUT/$kind" | tr '\n' ' ')"
}
build cps .cps
build native .native
