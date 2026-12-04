# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# shellcheck shell=bash
#===----------------------------------------------------------------------===#
#
# What differs between the hosts the scripts run on (macOS, Linux), in one
# place. Source it; it sets variables and defines functions, and runs nothing.
#
#   source "$(dirname "${BASH_SOURCE[0]}")/lib/platform.sh"
#
# A script that branches on `uname` itself, or names Homebrew, a `.dylib`,
# `stat -f` or `hvf`, has put host knowledge in the wrong file: it belongs
# here, so a third host is one change and no script drifts from another.
# Written for bash 3.2, the one macOS ships.
#
#===----------------------------------------------------------------------===#

NEMO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

case "$(uname -s)" in
    Darwin) NEMO_OS=macos; NEMO_DYLIB=dylib ;;
    Linux)  NEMO_OS=linux; NEMO_DYLIB=so ;;
    *)      echo "error: $(uname -s) is not supported (macOS and Linux are)" >&2; exit 1 ;;
esac
NEMO_HOST_ARCH="$(uname -m)"

# The pass plugin is a build product of tools/llvm-cps-pass; its file name
# carries the host's shared-library suffix.
NEMO_PLUGIN="$NEMO_ROOT/tools/llvm-cps-pass/build/NemoCPSPass.$NEMO_DYLIB"

nemo_die() {
    echo "error: $*" >&2
    exit 1
}

nemo_cpus() {
    nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4
}

nemo_file_size() {
    if [ "$NEMO_OS" = macos ]; then stat -f %z "$1"; else stat -c %s "$1"; fi
}

nemo_file_mtime() {
    if [ "$NEMO_OS" = macos ]; then stat -f '%Sm' "$1"; else stat -c '%y' "$1"; fi
}

nemo_sha256() {
    if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1
    else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

nemo_md5() {
    if command -v md5sum >/dev/null; then md5sum "$1" | cut -d' ' -f1
    else md5 -q "$1"; fi
}

# A file of the given size that takes no disk until it is written, made with
# dd because macOS's mkfile and GNU's truncate each exist on one host only.
nemo_sparse_file() {
    : > "$1"
    dd if=/dev/null of="$1" bs=1 count=0 seek="$2" 2>/dev/null
}

# A tar a guest reads, without what macOS adds on its own (resource forks,
# extended attributes). bsdtar and GNU tar spell ownership differently, so
# nemo_tar_as_root also gives every file to root.
nemo_tar() {
    if [ "$NEMO_OS" = macos ]; then
        COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata "$@"
    else
        tar "$@"
    fi
}

nemo_tar_as_root() {
    if [ "$NEMO_OS" = macos ]; then
        nemo_tar --uid 0 --gid 0 --uname root --gname root "$@"
    else
        tar --owner=root --group=root --numeric-owner "$@"
    fi
}

# The kernel's top-level Makefile refuses GNU Make older than 4.0, and macOS
# ships 3.81 as `make`. MAKE_BIN overrides the search.
nemo_find_make() {
    if [ -z "${MAKE_BIN:-}" ]; then
        local candidate version
        for candidate in gmake make; do
            command -v "$candidate" >/dev/null || continue
            version="$("$candidate" --version 2>/dev/null | head -1 | sed -E 's/[^0-9]*([0-9]+)\..*/\1/')"
            if [ -n "$version" ] && [ "$version" -ge 4 ] 2>/dev/null; then
                MAKE_BIN="$candidate"
                break
            fi
        done
    fi
    [ -n "${MAKE_BIN:-}" ] || nemo_die "GNU Make 4 or later not found ($(nemo_install_hint make))"
    export MAKE_BIN
}

# Kbuild's generators use GNU sed syntax (7.x's gen-kernel-hwcaps.sh matches
# with \+) and GNU tar's (kernel/gen_kheaders.sh sorts with --sort=name), which
# macOS's sed and bsdtar do not read; Linux's are GNU's already.
nemo_use_gnu_sed() {
    [ "$NEMO_OS" = macos ] || return 0
    local prefix
    prefix="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
    export PATH="$prefix/opt/gnu-sed/libexec/gnubin:$prefix/opt/gnu-tar/libexec/gnubin:$PATH"
}

# A step's first line: stops naming every command it runs on the host that is
# not installed, and how to install each. A pipeline that hides the shell's
# "command not found" otherwise ends the step with a bare status 127, or, with
# no pipefail, with an archive that is quietly empty.
nemo_need() {
    local c missing=""
    for c in "$@"; do
        command -v "$c" >/dev/null 2>&1 || missing="$missing
  $c   -> $(nemo_install_hint "$c")"
    done
    [ -z "$missing" ] || nemo_die "this step needs commands that are not installed (./nemo setup installs them):$missing"
}

# How to name a missing tool to the person who has to install it.
nemo_install_hint() {
    if [ "$NEMO_OS" = macos ]; then
        case "$1" in
            make) echo "brew install make" ;;
            lld)  echo "brew install lld" ;;
            llvm) echo "brew install llvm" ;;
            clang) echo "brew install llvm" ;;
            qemu-system-aarch64|qemu-img) echo "brew install qemu" ;;
            *)    echo "brew install $1" ;;
        esac
    else
        case "$1" in
            make) echo "apt install make" ;;
            lld)  echo "apt install lld" ;;
            llvm) echo "apt install llvm clang" ;;
            qemu-system-aarch64) echo "apt install qemu-system-arm" ;;
            qemu-img) echo "apt install qemu-utils" ;;
            *)    echo "apt install $1" ;;
        esac
    fi
}

# The LLVM that built the pass plugin, read from the plugin's own CMake cache
# so the two cannot disagree: clang refuses a plugin built against another
# LLVM ("Wrong API version on plugin"), and the clang first on PATH can be a
# Swift toolchain's. LLVM_PREFIX (a bin directory) overrides it.
nemo_find_llvm() {
    [ -f "$NEMO_PLUGIN" ] || nemo_die "no pass plugin at $NEMO_PLUGIN (run: ./nemo setup)"
    if [ -z "${LLVM_PREFIX:-}" ]; then
        local cache="$NEMO_ROOT/tools/llvm-cps-pass/build/CMakeCache.txt" dir
        dir="$(sed -n 's/^LLVM_DIR:[A-Z]*=//p' "$cache" 2>/dev/null)"
        [ -n "$dir" ] || nemo_die "cannot tell which LLVM built the plugin; set LLVM_PREFIX to its bin directory"
        LLVM_PREFIX="$(cd "$dir/../../../bin" 2>/dev/null && pwd)" ||
            nemo_die "the plugin's LLVM is gone ($dir); rebuild it with ./nemo setup"
    fi
    [ -x "$LLVM_PREFIX/clang" ] || nemo_die "no clang in $LLVM_PREFIX"
    LLVM_BIN="$LLVM_PREFIX"
    export LLVM_PREFIX LLVM_BIN
}

# An ld.lld whose major version is clang's: LTO bitcode and --load-pass-plugin
# both require it. Homebrew ships lld as its own formula, so it is not beside
# clang there.
nemo_find_lld() {
    nemo_find_llvm
    local want cand have
    want="$("$LLVM_BIN/clang" --version | sed -nE '1s/.*version ([0-9]+).*/\1/p')"
    for cand in "$LLVM_BIN/ld.lld" "$(brew --prefix lld 2>/dev/null)/bin/ld.lld" "$(command -v ld.lld || true)"; do
        [ -x "$cand" ] || continue
        have="$("$cand" --version 2>/dev/null | sed -nE 's/.*LLD ([0-9]+).*/\1/p')"
        if [ "$have" = "$want" ]; then
            LLD="$cand"
            export LLD
            return 0
        fi
    done
    nemo_die "no ld.lld of LLVM $want ($(nemo_install_hint lld))"
}

# The kernel's host tools (sorttable, kallsyms, ...) include <elf.h> and link
# with the system linker. macOS has neither the header nor an ld.lld that reads
# its libSystem.tbd, so ./nemo setup generates the header under build/include.
nemo_host_tool_flags() {
    [ "$NEMO_OS" = macos ] || return 0
    [ -f "$NEMO_ROOT/build/include/elf.h" ] ||
        nemo_die "no $NEMO_ROOT/build/include/elf.h (run: ./nemo setup)"
    export HOSTCFLAGS="-I$NEMO_ROOT/build/include -Wno-incompatible-pointer-types ${HOSTCFLAGS:-}"
    case "${HOSTLDFLAGS:-}" in
        *--ld-path=*) ;;
        *) export HOSTLDFLAGS="--ld-path=/usr/bin/ld ${HOSTLDFLAGS:-}" ;;
    esac
}

# The fastest accelerator that runs an aarch64 guest on this host: Apple's
# hypervisor on a Mac, KVM on an aarch64 Linux machine, QEMU's own emulation
# (several times slower) anywhere else.
nemo_qemu_accel() {
    if [ "$NEMO_OS" = macos ] && [ "$NEMO_HOST_ARCH" = arm64 ]; then echo hvf
    elif [ "$NEMO_OS" = linux ] && [ "$NEMO_HOST_ARCH" = aarch64 ] && [ -w /dev/kvm ]; then echo kvm
    else echo tcg; fi
}

nemo_virt_machine() {
    echo "virt,accel=$(nemo_qemu_accel)"
}

nemo_virt_cpu() {
    if [ "$(nemo_qemu_accel)" = tcg ]; then echo max; else echo host; fi
}

# The edk2 firmware QEMU's arm64 virt machine starts UEFI from: Homebrew's qemu
# keeps it with its other data, the distributions each in a directory of their
# own. EDK2_CODE names one that is somewhere else.
nemo_edk2_code() {
    local candidate prefix
    if [ -n "${EDK2_CODE:-}" ]; then echo "$EDK2_CODE"; return 0; fi
    prefix="$(brew --prefix qemu 2>/dev/null || true)"
    for candidate in ${prefix:+"$prefix/share/qemu/edk2-aarch64-code.fd"} \
        /usr/share/AAVMF/AAVMF_CODE.fd /usr/share/edk2/aarch64/QEMU_EFI-pflash.raw \
        /usr/share/edk2/aarch64/QEMU_CODE.fd /usr/share/qemu/edk2-aarch64-code.fd; do
        if [ -f "$candidate" ]; then echo "$candidate"; return 0; fi
    done
    return 1
}

# Free memory as a percentage, and swap in use in MB: the long runs refuse to
# start on a host that is already paging.
nemo_free_mem_percent() {
    if [ "$NEMO_OS" = macos ]; then
        sysctl -n kern.memorystatus_level 2>/dev/null || echo 100
    else
        awk '/^MemTotal:/{t=$2} /^MemAvailable:/{a=$2} END{printf "%d\n", t ? a*100/t : 100}' /proc/meminfo
    fi
}

nemo_swap_used_mb() {
    if [ "$NEMO_OS" = macos ]; then
        sysctl -n vm.swapusage | sed -E 's/.*used = ([0-9.]+)M.*/\1/'
    else
        awk '/^SwapTotal:/{t=$2} /^SwapFree:/{f=$2} END{printf "%d\n", (t-f)/1024}' /proc/meminfo
    fi
}

nemo_mem_total_gb() {
    if [ "$NEMO_OS" = macos ]; then
        sysctl -n hw.memsize | awk '{printf "%d\n", $1 / 1073741824}'
    else
        awk '/^MemTotal:/{printf "%d\n", $2 / 1048576}' /proc/meminfo
    fi
}

# Free space, in GB, on the volume that holds the given path.
nemo_free_disk_gb() {
    df -Pk "$1" | awk 'NR==2{printf "%d\n", $4 / 1048576}'
}
