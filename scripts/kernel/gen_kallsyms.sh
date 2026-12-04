#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Build the kallsyms tables for the nemoOS image, as Linux's
# scripts/link-vmlinux.sh does for vmlinux.
#
#   ./scripts/kernel/gen_kallsyms.sh <image|-> <out.o>
#
# With an image, its symbols (nm -n, filtered by Linux's scripts/mksysmap) go
# through Linux's scripts/kallsyms; with "-", the table is empty -- the first
# link, which only has to reserve the section. The .S is assembled with the
# flags kbuild recorded for arch/arm64/kernel/head.S.
#
# kallsyms_* were undefined in this link and resolved to 0, which nothing
# noticed while nemoOS replaced printk: the first %pS Linux's own printk
# formatted read kallsyms at address 0 (build configuration).
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="$(cd "${NEMO_LINUX:-$ROOT/linux}" && pwd)"
KB="$LINUX/.cps"
IMAGE="$1"; OUT="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT

if [ "$IMAGE" = "-" ]; then
    : > "$TMP/syms"
else
    llvm-nm -n "$IMAGE" | sed -f "$LINUX/scripts/mksysmap" > "$TMP/syms"
fi
OPT=""
grep -q '^CONFIG_KALLSYMS_ALL=y' "$KB/.config" && OPT="--all-symbols"
# The tree's own link-vmlinux.sh says how its table is laid out: newer ones
# (7.x) store each address relative to its entry (--pc-relative).
grep -q -- '--pc-relative' "$LINUX/scripts/link-vmlinux.sh" && OPT="$OPT --pc-relative"
"$KB/scripts/kallsyms" $OPT "$TMP/syms" > "$TMP/kallsyms.S"

CMD="$(sed -n 's/^savedcmd_arch\/arm64\/kernel\/head.o := //p' \
           "$KB/arch/arm64/kernel/.head.o.cmd")"
[ -n "$CMD" ] || { echo "no recorded assemble command for head.S"; exit 1; }
CMD="$(printf '%s\n' "$CMD" | sed -E \
    -e 's/ -Wp,-MMD,[^ ]*//' -e 's/ -c -o arch\/arm64\/kernel\/head\.o .*$//')"
( cd "$KB" && eval "$CMD -c -o \"$OUT\" \"$TMP/kallsyms.S\"" )
