#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# ld.lld with NemoCPSPass loaded into its LTO pipeline.
#
# The pass runs at full-LTO link time, so the linker has to load it. That used
# to be a line in linux/Makefile (KBUILD_LDFLAGS := --load-pass-plugin=...),
# which is a change to the Linux tree for what is only build configuration.
# KBUILD_LDFLAGS cannot be set from the command line instead: make
# would then drop every later `+=` to it, including arm64's -EL -maarch64elf.
# So build_cps_kernel.sh passes this script as LD and it adds the two flags.
#
# It also tells the pass which symbols this link's inputs define. A function
# the LTO module only declares, yet an input defines, is Linux's assembly (or
# arch/arm64/kernel/pi, built without LTO): it keeps the C calling
# convention and is called natively. Everything else the module declares is
# nemoOS's, with the CPS ABI. A hand-kept list of assembly routines used to
# decide this and missed them one at a time -- map_range, then
# crc32_be_arm64_4way, reached only once Linux applied its alternatives.
#
# A loadable module is linked by itself, so the kernel's assembly
# it calls is defined by no input of its link. The vmlinux.o link therefore
# keeps the symbols its native inputs define -- objects that are not
# bitcode -- in KERNEL_NATIVE, and every other link adds them to its own.
#
# The frame stack's geometry comes from here, at the link where the pass
# runs, so a module built by itself is transformed exactly as the kernel it
# loads into: build_cps_kernel.sh exports the same offsets.
ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -z "${NEMO_TASK_STACK_OFFSET:-}" ]; then
    OFFSETS="$ROOT_DIR/include/generated/nemo_linux_offsets.h"
    NEMO_TASK_STACK_OFFSET="$(awk '$2=="NEMO_TASK_STACK_OFFSET"{print $3}' "$OFFSETS")"
    NEMO_THREAD_SIZE="$(awk '$2=="NEMO_THREAD_SIZE"{print $3}' "$OFFSETS")"
    export NEMO_TASK_STACK_OFFSET NEMO_THREAD_SIZE
fi
NEMO_REAL_LD="${NEMO_REAL_LD:-$(command -v ld.lld)}"
if [ -z "${NEMO_PASS_PLUGIN:-}" ]; then
    for ext in dylib so; do
        NEMO_PASS_PLUGIN="$ROOT_DIR/tools/llvm-cps-pass/build/NemoCPSPass.$ext"
        [ -f "$NEMO_PASS_PLUGIN" ] && break
    done
fi
NM="$(dirname "${NEMO_REAL_LD:?}")/llvm-nm"
[ -x "$NM" ] || NM="llvm-nm"
NATIVE="${TMPDIR:-/tmp}/nemo-native-symbols.$$"
KERNEL_NATIVE="${NEMO_KERNEL_NATIVE:-${NEMO_LINUX:-$(dirname "$0")/../../linux}/.cps/.nemo-native-symbols}"
skip=0
out=""
inputs() {
    skip=0
    for a in "$@"; do
        if [ "$skip" = 1 ]; then skip=0; continue; fi
        case "$a" in
            -o) skip=1 ;;
            -*) ;;
            *) [ -f "$a" ] && printf '%s\n' "$a" ;;
        esac
    done
}
prev=""
for a in "$@"; do
    [ "$prev" = "-o" ] && out="$a"
    prev="$a"
done
inputs "$@" | xargs "$NM" --defined-only --format=just-symbols 2>/dev/null \
    | sort -u > "$NATIVE"
case "$out" in
    *vmlinux.o)
        # ...and the pass exports nemoOS's symbols to modules.
        export NEMO_EXPORT_RUNTIME=1
        inputs "$@" | xargs "$NM" --defined-only --no-llvm-bc \
            --format=just-symbols 2>/dev/null | sort -u > "$KERNEL_NATIVE"
        # The hooks of the switch nemoOS replaces (tools/linux-shim), Linux's
        # inlines: compiled to bitcode with the command kbuild recorded for
        # kernel/sched/core.o, as gen_linux_offsets.sh compiles the offsets,
        # and linked in, so the pass transforms them with the kernel.
        SHIM_OBJ="$PWD/.nemo-switch-hooks.o"
        SHIM_CMD="$(sed -n 's/^savedcmd_kernel\/sched\/core.o := //p' kernel/sched/.core.o.cmd \
            | sed -E -e 's/ -Wp,-MMD,[^ ]*//' -e 's/ -c -o kernel\/sched\/core\.o .*$//' \
                -e 's/-DKBUILD_MODFILE=[^ ]* //; s/-DKBUILD_BASENAME=[^ ]* //' \
                -e 's/-DKBUILD_MODNAME=[^ ]* //; s/-D__KBUILD_MODNAME=[^ ]* //')"
        [ -n "$SHIM_CMD" ] || { echo "nemo-ld: no recorded command for kernel/sched/core.o" >&2; exit 1; }
        eval "$SHIM_CMD -I${srctree:-..} -c -o $SHIM_OBJ $ROOT_DIR/tools/linux-shim/nemo-switch-hooks.c" || exit 1
        # nemoOS's Spectre-BHB and KPTI vectors, Linux's sequences:
        # assembled with the command kbuild recorded for entry.S.
        VEC_OBJ="$PWD/.nemo-vectors.o"
        VEC_CMD="$(sed -n 's/^savedcmd_arch\/arm64\/kernel\/entry.o := //p' arch/arm64/kernel/.entry.o.cmd \
            | sed -E -e 's/ -Wp,-MMD,[^ ]*//' -e 's/ -c -o arch\/arm64\/kernel\/entry\.o .*$//' \
                -e 's/-DKBUILD_MODFILE=[^ ]* //; s/-DKBUILD_BASENAME=[^ ]* //' \
                -e 's/-DKBUILD_MODNAME=[^ ]* //; s/-D__KBUILD_MODNAME=[^ ]* //')"
        [ -n "$VEC_CMD" ] || { echo "nemo-ld: no recorded command for arch/arm64/kernel/entry.o" >&2; exit 1; }
        eval "$VEC_CMD -c -o $VEC_OBJ $ROOT_DIR/tools/linux-shim/nemo-vectors.S" || exit 1
        set -- "$@" "$SHIM_OBJ" "$VEC_OBJ" ;;
    */.tmp_*.o)
        # A module's LTO link (kbuild links it to a temporary .o, renamed to
        # the module's object after): without the kernel's list, memcmp and
        # the rest would be entered as CPS functions, silently.
        [ -f "$KERNEL_NATIVE" ] || {
            echo "nemo-ld: $KERNEL_NATIVE is missing; build vmlinux.o first" \
                 "(scripts/kernel/build_cps_kernel.sh)" >&2
            exit 1
        }
        sort -u -o "$NATIVE" "$NATIVE" "$KERNEL_NATIVE" ;;
    *)
        # Any other link, for which Linux's assembly is native as it is for
        # every link.
        [ -f "$KERNEL_NATIVE" ] && sort -u -o "$NATIVE" "$NATIVE" "$KERNEL_NATIVE" ;;
esac
NEMO_NATIVE_SYMBOLS="$NATIVE" "${NEMO_REAL_LD:?}" \
    --load-pass-plugin="${NEMO_PASS_PLUGIN:?}" --fat-lto-objects "$@"
status=$?
rm -f "$NATIVE"
exit $status
