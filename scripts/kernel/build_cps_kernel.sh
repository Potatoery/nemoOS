#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim

#===----------------------------------------------------------------------===#
#
# Build the CPS-transformed Linux object that nemoOS links against.
#
#   ./scripts/kernel/build_cps_kernel.sh [--clean] [--no-modules] [--jobs N]
#
# The artifact is linux/.cps/vmlinux.o. Package.swift and the Makefile both
# name that path, so anything this script produces elsewhere is not used.
#
# It builds in linux/.cps (the one configured tree), and does not run `make clean`
# unless --clean is given.
#
# The plugin is build configuration, not a change to Linux: clang
# loads it through KCFLAGS, and the full-LTO link through scripts/kernel/cps_lto_ld.sh.
#
#===----------------------------------------------------------------------===#

set -euo pipefail

GREEN='\033[0;32m'; RED='\033[0;31m'; YELLOW='\033[0;33m'; BLUE='\033[0;34m'; NC='\033[0m'

source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="$(cd "${NEMO_LINUX:-$ROOT/linux}" && pwd)"
export NEMO_LINUX="$LINUX"
nemo_use_gnu_sed
BUILD_DIR=".cps"
CLEAN_BUILD=false
BUILD_MODULES=true
JOBS="$(nemo_cpus)"
nemo_find_make

while [ $# -gt 0 ]; do
    case "$1" in
        --clean)  CLEAN_BUILD=true; shift ;;
        --no-modules) BUILD_MODULES=false; shift ;;
        --jobs)   JOBS="$2"; shift 2 ;;
        *) echo -e "${RED}[ERROR] unknown argument: $1${NC}"; exit 2 ;;
    esac
done

echo -e "${BLUE}=========================================================================${NC}"
echo -e "${BLUE}           NemoCPS-Enabled Linux Kernel Compilation Pipeline             ${NC}"
echo -e "${BLUE}=========================================================================${NC}"

# The frame stack's geometry comes from the offsets Support is built with.

PLUGIN_PATH="$NEMO_PLUGIN"
echo -e "${GREEN}[INFO] Plugin: $PLUGIN_PATH${NC}"

# Build the kernel with the LLVM the plugin was linked against, found by
# nemo_find_lld (see scripts/lib/platform.sh): clang refuses a plugin built
# against another LLVM -- "Wrong API version on plugin" -- and the clang first
# on PATH can be a Swift toolchain's, a different major version.
nemo_find_lld
LLVM_ARG="$LLVM_BIN/"
LD_ARG="$LLD"
echo -e "${GREEN}[INFO] LLVM:   $LLVM_BIN/clang ($("$LLVM_BIN/clang" --version | head -1))${NC}"
echo -e "${GREEN}[INFO] LD:     $LLD ($("$LLD" --version | head -1))${NC}"

cd "$LINUX"

# Refuse rather than build something the link will not use.
if [ ! -f "$BUILD_DIR/.config" ]; then
    echo -e "${RED}[ERROR] $PWD/$BUILD_DIR/.config is missing.${NC}"
    echo -e "${YELLOW}That file is the kernel configuration this port depends on;"
    echo -e "a build without it would silently produce a different kernel.${NC}"
    exit 1
fi
echo -e "${GREEN}[INFO] Config: $LINUX/$BUILD_DIR/.config${NC}"

nemo_host_tool_flags

# nemoOS's changes to the tree (scripts/linux-patches), and this build
# directory's THREAD_SHIFT. A task's stack holds only its chain's frames, and
# a chain that does not fit continues in a stack segment (support.c), so it
# is 8 KB; NEMO_THREAD_SHIFT=14 builds arm64's 16 KB. The header lives in the
# build directory, so a module built against it (build_ltp_modules.sh, any
# M= module) is built with the same size, and a native build has none.
"$ROOT/scripts/kernel/apply_linux_patches.sh"
NEMO_THREAD_SHIFT="${NEMO_THREAD_SHIFT:-13}"
SHIFT_HEADER="$BUILD_DIR/include/generated/nemo_thread_shift.h"
SHIFT_LINE="#define NEMO_THREAD_SHIFT $NEMO_THREAD_SHIFT"
mkdir -p "$(dirname "$SHIFT_HEADER")"
[ "$(cat "$SHIFT_HEADER" 2>/dev/null)" = "$SHIFT_LINE" ] || echo "$SHIFT_LINE" > "$SHIFT_HEADER"
echo -e "${GREEN}[INFO] THREAD_SHIFT: $NEMO_THREAD_SHIFT ($SHIFT_HEADER)${NC}"

# The pass is build configuration, not a change to Linux: clang
# loads it through KCFLAGS, and the full-LTO link loads it through
# scripts/kernel/cps_lto_ld.sh, which wraps the ld.lld chosen above. Exported before
# the first make: its syncconfig records cps_lto_ld.sh's version in the
# configuration (CONFIG_LLD_VERSION), and unset, cps_lto_ld.sh would answer for
# whichever ld.lld is first on PATH.
NEMO_REAL_LD="${LD_ARG:-$(command -v ld.lld)}"
NEMO_PASS_PLUGIN="$PLUGIN_PATH"
export NEMO_REAL_LD NEMO_PASS_PLUGIN

# The offsets Support is built with (include/generated/nemo_linux_offsets.h)
# and the pass's frame-stack geometry come from this configuration, so they
# are made again here, before the build: a header left from another
# configuration gives wrong offsets silently, and a fresh clone has none.
# gen_linux_offsets.sh takes the compile command kbuild recorded for
# kernel/fork.o, so that one object is compiled first, with the build's own
# flags.
echo -e "\n${YELLOW}[0/2] Offsets from this configuration${NC}"
"$MAKE_BIN" ARCH=arm64 LLVM="$LLVM_ARG" LD="$ROOT/scripts/kernel/cps_lto_ld.sh" \
    KCFLAGS="-fpass-plugin=$PLUGIN_PATH" O="$BUILD_DIR" -j"$JOBS" kernel/fork.o >/dev/null
"$ROOT/scripts/kernel/gen_linux_offsets.sh"
OFFSETS="$ROOT/include/generated/nemo_linux_offsets.h"
export NEMO_TASK_STACK_OFFSET="$(awk '$2=="NEMO_TASK_STACK_OFFSET"{print $3}' "$OFFSETS")"
export NEMO_THREAD_SIZE="$(awk '$2=="NEMO_THREAD_SIZE"{print $3}' "$OFFSETS")"
echo "frame stack: task->stack at +$NEMO_TASK_STACK_OFFSET, THREAD_SIZE $NEMO_THREAD_SIZE"
echo -e "${GREEN}[INFO] Jobs:   $JOBS${NC}"
echo -e "${GREEN}[INFO] Make:   $MAKE_BIN ($("$MAKE_BIN" --version | head -1))${NC}"

# Preserve the object currently in the tree: it is what boots today, and a
# failed or divergent rebuild should not leave the tree without one.
if [ -f "$BUILD_DIR/vmlinux.o" ]; then
    BEFORE_MD5="$(nemo_md5 "$BUILD_DIR/vmlinux.o")"
    BACKUP="$ROOT/build/kernel-object-backup/vmlinux.o.$(git rev-parse --short HEAD 2>/dev/null || echo unknown)-$(date +%Y-%m-%d)"
    mkdir -p "$(dirname "$BACKUP")"
    [ -f "$BACKUP" ] || cp "$BUILD_DIR/vmlinux.o" "$BACKUP"
    echo -e "${GREEN}[INFO] Existing object md5 $BEFORE_MD5, backed up${NC}"
else
    BEFORE_MD5=""
fi

if [ "$CLEAN_BUILD" = true ]; then
    echo -e "\n${YELLOW}[1/2] make clean (requested)${NC}"
    "$MAKE_BIN" ARCH=arm64 LLVM="$LLVM_ARG" ${LD_ARG:+LD="$LD_ARG"} O="$BUILD_DIR" clean
else
    echo -e "\n${YELLOW}[1/2] Incremental build (pass --clean to purge first)${NC}"
fi

# The default goal, with no target named.
#
# Naming vmlinux.o on the command line trips kbuild's single-target rule
# ($(single-no-ko): $(build-dir)), which shadows the real recipe and descends
# only into the directory holding the target -- the top level. The result is
# "Nothing to be done for 'vmlinux.o'" with an edited kernel/fork.c sitting
# unbuilt, reported as a successful reproduction.
#
# Naming vmlinux_o instead does rebuild, but produces a different artifact:
# 45,255 symbols and 56,262 sections against the 87,165 and 141,177 in the
# object this port actually links. Whatever that target is, it is not what
# made the object in the tree.
#
# The full build is, and it is what the original script ran.
echo -e "\n${YELLOW}[2/2] Building vmlinux.o with the NemoCPS pass${NC}"
# kbuild's last step, linking vmlinux itself, fails by design: vmlinux.o
# calls nemoOS (the trampoline, the frame heap, Support's stand-ins for
# Linux's scheduler entry points), which only the image's own link supplies
# (make build-qemu). Everything nemoOS takes from this build comes before it:
# vmlinux.o, and modpost's .vmlinux.export.o and Module.symvers.
# So a build whose only error is that link is a success, and the modules,
# which make does not reach after it, are built on their own.
#
# The goal is vmlinux, not the default: the default compiles modules beside
# the kernel, and with LTO kbuild links a single-object module as it compiles
# it (cmd_ld_single_m) -- through cps_lto_ld.sh, which needs the kernel's native
# symbols the vmlinux.o link writes. A tree built before had a list from its
# previous link; a fresh one has none.
KBUILD_LOG="$BUILD_DIR/.nemo-kbuild.log"
MAKE_ARGS=(ARCH=arm64 LLVM="$LLVM_ARG" LD="$ROOT/scripts/kernel/cps_lto_ld.sh"
           KCFLAGS="-fpass-plugin=$PLUGIN_PATH" O="$BUILD_DIR" -j"$JOBS")
if ! "$MAKE_BIN" "${MAKE_ARGS[@]}" vmlinux 2>&1 | tee "$KBUILD_LOG"; then
    FIRST_ERROR="$(grep -m1 -E '\*\*\* \[.*\] Error' "$KBUILD_LOG" || true)"
    if [[ "$FIRST_ERROR" == *"vmlinux.unstripped] Error"* ]] &&
       [ -f "$BUILD_DIR/vmlinux.o" ] && [ -f "$BUILD_DIR/.vmlinux.export.o" ]; then
        echo -e "${GREEN}[INFO] kbuild's own vmlinux link failed, as it does by design:"
        echo -e "       nemoOS links vmlinux.o itself (make build-qemu).${NC}"
        if [ "$BUILD_MODULES" = true ] && ! "$MAKE_BIN" "${MAKE_ARGS[@]}" modules; then
            echo -e "${RED}[ERROR] the modules did not build${NC}"
            exit 1
        fi
    else
        echo -e "\n${RED}=========================================================================${NC}"
        echo -e "${RED}      LINUX KERNEL COMPILATION FAILED UNDER NEMOCPS PASS                 ${NC}"
        echo -e "${RED}      first error: ${FIRST_ERROR:-see $KBUILD_LOG}${NC}"
        echo -e "${RED}=========================================================================${NC}"
        exit 1
    fi
fi

AFTER_MD5="$(nemo_md5 "$BUILD_DIR/vmlinux.o")"
echo -e "\n${GREEN}=========================================================================${NC}"
echo -e "${GREEN}      $LINUX/$BUILD_DIR/vmlinux.o built ($(du -h "$BUILD_DIR/vmlinux.o" | cut -f1))${NC}"
if [ -n "$BEFORE_MD5" ]; then
    if [ "$AFTER_MD5" = "$BEFORE_MD5" ]; then
        echo -e "${GREEN}      Reproduced the object that was already in the tree.${NC}"
    else
        echo -e "${YELLOW}      Object changed: $BEFORE_MD5 -> $AFTER_MD5${NC}"
        echo -e "${YELLOW}      Expected if sources changed; otherwise investigate.${NC}"
    fi
fi
echo -e "${GREEN}      Now run: make build-qemu${NC}"
echo -e "${GREEN}=========================================================================${NC}"
