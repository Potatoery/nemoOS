#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim

#===----------------------------------------------------------------------===#
#
# Make sure what the build needs is there, and build the pass plugin.
#   macOS: installs what is missing with Homebrew.
#   Linux: checks the tools, headers and LLVM that are installed and passes if
#          they are all there. Where one is missing, apt installs it on Debian
#          and Ubuntu; on any other distribution the missing ones are listed.
#
#   ./scripts/setup/setup_toolchain.sh        # or: ./nemo setup
#
# The plugin is built here, not only configured: the kernel scripts find the
# LLVM they use from the plugin's own CMake cache, so every one of them needs it.
#
#===----------------------------------------------------------------------===#

set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
cd "$NEMO_ROOT"

GREEN='\033[0;32m'; RED='\033[0;31m'; YELLOW='\033[0;33m'; BLUE='\033[0;34m'; NC='\033[0m'

# The pass supports LLVM 22 and newer (NemoCPSPass.cpp keys on
# LLVM_VERSION_MAJOR). LLVM_CONFIG names the llvm-config of the one to use;
# without it the newest found is, since several can be installed side by side.
MIN_LLVM=22
LLVM_TRY="${LLVM_VERSION:-24 23 22}"

step() { echo -e "\n${YELLOW}[$1] $2${NC}"; }

# Commands the build runs on the host, and the headers the kernel's host tools
# include. mformat is for the boot disk, so it only warns.
LINUX_COMMANDS="make cmake flex bison bc perl awk python3 curl git tar rsync ar cpio zstd qemu-system-aarch64 qemu-img"
LINUX_HEADERS="elf.h openssl/evp.h libelf.h"
APT_PACKAGES="make cmake flex bison bc perl gawk python3 curl git rsync cpio zstd ca-certificates libc6-dev libssl-dev libelf-dev mtools binutils xz-utils qemu-utils qemu-system-arm qemu-efi-aarch64"

echo -e "${BLUE}=========================================================================${NC}"
echo -e "${BLUE}    nemoOS toolchain setup ($NEMO_OS, $NEMO_HOST_ARCH)${NC}"
echo -e "${BLUE}=========================================================================${NC}"

install_macos() {
    command -v brew >/dev/null || nemo_die "Homebrew not found: https://brew.sh/"
    echo -e "${GREEN}Homebrew: $(brew --version | head -n 1)${NC}"
    local formulae=(llvm lld libelf gnu-sed gnu-tar cmake qemu make coreutils mtools zstd rsync) missing=() f
    for f in "${formulae[@]}"; do
        brew list "$f" &>/dev/null || missing+=("$f")
    done
    if [ ${#missing[@]} -gt 0 ]; then
        echo -e "${YELLOW}Installing: ${missing[*]}${NC}"
        brew install "${missing[@]}"
    else
        echo -e "${GREEN}All required tools are already installed.${NC}"
    fi
    PREFIX="$(brew --prefix)"
    LLVM_BINDIR="$PREFIX/opt/llvm/bin"
    LLVM_CMAKEDIR="$PREFIX/opt/llvm/lib/cmake/llvm"
    LLD_PATH="$PREFIX/opt/lld/bin/ld.lld"
    GMAKE="$PREFIX/bin/gmake"
}

# The newest llvm-config of LLVM 22 or later, whatever the distribution calls
# it (llvm-config-23, llvm-config23, llvm-config), unless LLVM_CONFIG names one.
find_llvm_config() {
    local v c major
    LLVM_CONFIG_FOUND=""
    for c in ${LLVM_CONFIG:-} $(for v in $LLVM_TRY; do echo "llvm-config-$v llvm-config$v"; done) llvm-config; do
        command -v "$c" >/dev/null 2>&1 || continue
        major="$("$c" --version 2>/dev/null | sed -E 's/^([0-9]+)\..*/\1/')"
        if [ -n "$major" ] && [ "$major" -ge "$MIN_LLVM" ] 2>/dev/null; then
            LLVM_CONFIG_FOUND="$(command -v "$c")"
            return 0
        fi
    done
    return 1
}

# An ld.lld of the LLVM's major version, which LTO bitcode and the pass plugin
# require; the one first on PATH can be a Swift toolchain's, another major.
find_matching_lld() {
    local bindir="$1" want have c
    LLD_FOUND=""
    want="$("$bindir/clang" --version 2>/dev/null | sed -nE '1s/.*version ([0-9]+).*/\1/p')"
    for c in "$bindir/ld.lld" "$(command -v "ld.lld-$want" || true)" "$(command -v ld.lld || true)"; do
        [ -x "$c" ] || continue
        have="$("$c" --version 2>/dev/null | sed -nE 's/.*LLD ([0-9]+).*/\1/p')"
        if [ -n "$want" ] && [ "$have" = "$want" ]; then
            LLD_FOUND="$c"
            return 0
        fi
    done
    return 1
}

# What is missing, one name per word: commands, headers (compiled with the
# LLVM's own clang, as the kernel's host tools are), and the LLVM itself.
linux_missing() {
    local c h clang
    MISSING=""
    for c in $LINUX_COMMANDS; do
        command -v "$c" >/dev/null 2>&1 || MISSING="$MISSING $c"
    done
    if find_llvm_config; then
        clang="$("$LLVM_CONFIG_FOUND" --bindir)/clang"
        [ -x "$clang" ] || MISSING="$MISSING clang"
        if [ -x "$clang" ]; then find_matching_lld "$("$LLVM_CONFIG_FOUND" --bindir)" || MISSING="$MISSING lld(same-version-as-clang)"; fi
        [ -f "$("$LLVM_CONFIG_FOUND" --cmakedir)/LLVMConfig.cmake" ] || MISSING="$MISSING llvm-development-files"
        if [ -x "$clang" ]; then
            for h in $LINUX_HEADERS; do
                printf '#include <%s>\n' "$h" | "$clang" -x c -fsyntax-only - >/dev/null 2>&1 || MISSING="$MISSING <$h>"
            done
        fi
    else
        MISSING="$MISSING llvm>=$MIN_LLVM"
    fi
}

# Installs only on apt systems, and only what is missing, so a machine that
# already has everything needs no root. Debian and Ubuntu ship LLVM as
# versioned packages (llvm-23, clang-23, lld-23); a release too old to have one
# needs apt.llvm.org's repository.
install_linux() {
    local sudo="" v pick="" m
    linux_missing
    if [ -z "$MISSING" ]; then
        echo -e "${GREEN}Everything the build needs is installed (LLVM $("$LLVM_CONFIG_FOUND" --version)).${NC}"
    else
        echo -e "${YELLOW}Missing:${MISSING}${NC}"
        if ! command -v apt-get >/dev/null; then
            echo -e "${RED}This setup installs packages only on Debian and Ubuntu. Install the above,${NC}"
            echo "then run it again. On Debian and Ubuntu these packages cover it:"
            echo "  $APT_PACKAGES clang-N lld-N llvm-N llvm-N-dev   (N: $LLVM_TRY)"
            exit 1
        fi
        [ "$(id -u)" -eq 0 ] || sudo=sudo
        for v in $LLVM_TRY; do
            if apt-cache show "llvm-$v-dev" >/dev/null 2>&1; then pick="$v"; break; fi
        done
        if [ -z "$pick" ]; then
            echo -e "${RED}No llvm-dev package of LLVM $MIN_LLVM or later in this distribution's apt.${NC}"
            echo "Add the repository from https://apt.llvm.org for this release, then run this again."
            exit 1
        fi
        echo -e "${YELLOW}apt-get install (LLVM $pick)${NC}"
        $sudo apt-get update -qq
        # shellcheck disable=SC2086
        $sudo apt-get install -y $APT_PACKAGES "clang-$pick" "lld-$pick" "llvm-$pick" "llvm-$pick-dev"
        LLVM_CONFIG="llvm-config-$pick"
        linux_missing
        [ -z "$MISSING" ] || nemo_die "still missing after installing:$MISSING"
    fi
    command -v mformat >/dev/null 2>&1 ||
        echo -e "${YELLOW}mformat (mtools) is not installed; only ./nemo disk needs it.${NC}"
    LLVM_BINDIR="$("$LLVM_CONFIG_FOUND" --bindir)"
    LLVM_CMAKEDIR="$("$LLVM_CONFIG_FOUND" --cmakedir)"
    find_matching_lld "$LLVM_BINDIR"
    LLD_PATH="$LLD_FOUND"
    GMAKE="$(command -v gmake || command -v make)"
}

step 1/5 "Installing the tools"
if [ "$NEMO_OS" = macos ]; then install_macos; else install_linux; fi
[ -x "$LLD_PATH" ] || nemo_die "ld.lld not found at $LLD_PATH"

step 2/5 "Mapping aarch64-linux-gnu-* to LLVM in build/bin"
BIN_DIR="$NEMO_ROOT/build/bin"
mkdir -p "$BIN_DIR"
ln -sf "$GMAKE" "$BIN_DIR/make"
ln -sf "$LLD_PATH" "$BIN_DIR/ld.lld"
ln -sf "$LLD_PATH" "$BIN_DIR/aarch64-linux-gnu-ld"
ln -sf "$LLVM_BINDIR/clang" "$BIN_DIR/aarch64-linux-gnu-gcc"
for tool in objcopy objdump strip nm ar readelf; do
    ln -sf "$LLVM_BINDIR/llvm-$tool" "$BIN_DIR/aarch64-linux-gnu-$tool"
done
echo -e "${GREEN}LLVM: $LLVM_BINDIR, ld.lld: $LLD_PATH${NC}"

# macOS has no <elf.h>, <byteswap.h> or <copy_file_range>, which the kernel's
# host tools include; Linux has them, and a header here would hide glibc's.
step 3/5 "Host compatibility headers"
if [ "$NEMO_OS" = macos ]; then
    mkdir -p "$NEMO_ROOT/build/include"
# Download the complete glibc-compatible elf.h from Gist to resolve all structure and relocation constants
curl -fsSL https://gist.githubusercontent.com/mlafeldt/3885346/raw/elf.h -o "$NEMO_ROOT/build/include/elf.h"

# Append uuid_t and ARM relocation overrides to elf.h
cat <<EOF >> "$NEMO_ROOT/build/include/elf.h"

#ifdef __APPLE__
#include <sys/types.h>
#define uuid_t linux_uuid_t
#endif

#ifndef R_ARM_CALL
#define R_ARM_CALL 28
#endif
#ifndef R_ARM_JUMP24
#define R_ARM_JUMP24 29
#endif
#ifndef R_ARM_MOVW_ABS_NC
#define R_ARM_MOVW_ABS_NC 43
#endif
#ifndef R_ARM_MOVT_ABS
#define R_ARM_MOVT_ABS 44
#endif
#ifndef R_ARM_THM_MOVW_ABS_NC
#define R_ARM_THM_MOVW_ABS_NC 47
#endif
#ifndef R_ARM_THM_MOVT_ABS
#define R_ARM_THM_MOVT_ABS 48
#endif
#ifndef R_ARM_THM_JUMP19
#define R_ARM_THM_JUMP19 51
#endif
#ifndef R_ARM_THM_JUMP24
#define R_ARM_THM_JUMP24 42
#endif
#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif
#ifndef R_AARCH64_PREL64
#define R_AARCH64_PREL64 260
#endif

EOF

cat <<EOF > "$NEMO_ROOT/build/include/byteswap.h"
#ifndef _BYTESWAP_H
#define _BYTESWAP_H

#ifdef __APPLE__
#include <libkern/OSByteOrder.h>

#define bswap_16(x) OSSwapInt16(x)
#define bswap_32(x) OSSwapInt32(x)
#define bswap_64(x) OSSwapInt64(x)

#else
#include_next <byteswap.h>
#endif

#endif /* _BYTESWAP_H */
EOF

cat <<EOF > "$NEMO_ROOT/build/include/fcntl.h"
#ifndef _NEMO_COMPAT_FCNTL_H
#define _NEMO_COMPAT_FCNTL_H

#ifdef __APPLE__
#include_next <fcntl.h>
#include <unistd.h>
#include <sys/types.h>

#ifndef O_LARGEFILE
#define O_LARGEFILE 0
#endif

// loff_t is not defined by default on macOS/Darwin
typedef long long loff_t;

static inline ssize_t copy_file_range(int fd_in, loff_t *off_in, int fd_out, loff_t *off_out, size_t len, unsigned int flags) {
    char buf[65536];
    size_t total = 0;
    while (total < len) {
        size_t to_read = len - total;
        if (to_read > sizeof(buf)) to_read = sizeof(buf);
        
        ssize_t n_read;
        if (off_in) {
            n_read = pread(fd_in, buf, to_read, *off_in);
            if (n_read > 0) *off_in += n_read;
        } else {
            n_read = read(fd_in, buf, to_read);
        }
        
        if (n_read < 0) return -1;
        if (n_read == 0) break;
        
        ssize_t n_written;
        if (off_out) {
            n_written = pwrite(fd_out, buf, n_read, *off_out);
            if (n_written > 0) *off_out += n_written;
        } else {
            n_written = write(fd_out, buf, n_read);
        }
        
        if (n_written < 0) return -1;
        if (n_written != n_read) return -1;
        total += n_read;
    }
    return total;
}
#else
#include_next <fcntl.h>
#endif

#endif /* _NEMO_COMPAT_FCNTL_H */
EOF

    echo -e "${GREEN}Generated build/include/elf.h, byteswap.h and fcntl.h${NC}"
else
    echo "Not needed on Linux."
fi

step 4/5 "Building the LLVM CPS pass plugin"
mkdir -p tools/llvm-cps-pass/build
cmake -S tools/llvm-cps-pass -B tools/llvm-cps-pass/build -DLLVM_DIR="$LLVM_CMAKEDIR"
cmake --build tools/llvm-cps-pass/build

step 5/5 "GRUB's arm64 EFI binary for the boot disk"
"$NEMO_ROOT/scripts/setup/fetch_grub_efi.sh"

echo -e "${YELLOW}Swift: $(swift --version 2>&1 | head -1 || true)${NC}"
swift --version 2>&1 | grep -q 'Swift version 6\.4' ||
    echo -e "${YELLOW}Swift 6.4 with Embedded Swift is needed for 'make build-qemu' and is not installed by this script (swiftly: https://www.swift.org/install/).${NC}"

echo -e "\n${GREEN}Done. Next: ./nemo build${NC}"
