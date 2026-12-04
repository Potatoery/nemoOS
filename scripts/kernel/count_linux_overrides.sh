#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Count the overrides that are actually compiled, not the ones that are typed.
#
#   ./scripts/kernel/count_linux_overrides.sh [--list]
#
# Counting from the source text means a definition behind `#if 0` or a
# disabled feature switch still counts. Once the 2a work
# started putting control copies behind switches (NEMO_MM_HANDOVER,
# NEMO_HEAP_LINEAR, NEMO_VM_AREA_HANDOVER, ...) that made the number rise
# while the surface was falling -- the opposite of what the number is used for.
#
# This counts from the object files instead: a symbol the port's objects
# define and vmlinux.o also defines is a live shadow, whatever the source
# looks like. Preprocessor-disabled code contributes nothing, which is the
# point.
#
#===----------------------------------------------------------------------===#
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
VM="${NEMO_LINUX:-$ROOT/linux}/.cps/vmlinux.o"
[ -f "$VM" ] || { echo "no $VM" >&2; exit 1; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

llvm-nm --defined-only "$VM" 2>/dev/null | awk '{print $3}' | sort -u > "$tmp/linux.txt"
find .build/aarch64-none-none-elf/release -name '*.o' -print0 \
  | xargs -0 llvm-nm --defined-only 2>/dev/null \
  | awk '$2 ~ /^[TtDdBb]$/ {print $3}' | sort -u > "$tmp/port_all.txt"
find .build/aarch64-none-none-elf/release -name '*.o' -print0 \
  | xargs -0 llvm-nm --defined-only 2>/dev/null \
  | awk '$2 ~ /^[Tt]$/ {print $3}' | sort -u > "$tmp/port_fn.txt"
llvm-nm --defined-only "$VM" 2>/dev/null | awk '$2 ~ /^[Tt]$/ {print $3}' \
  | sort -u > "$tmp/linux_fn.txt"
cp "$tmp/port_all.txt" "$tmp/port.txt"

wraps=$(grep -c '"--wrap=' Package.swift || true)
shadows=$(comm -12 "$tmp/linux.txt" "$tmp/port.txt" | wc -l | tr -d ' ')
fnshadows=$(comm -12 "$tmp/linux_fn.txt" "$tmp/port_fn.txt" | wc -l | tr -d ' ')
echo "--wrap flags:          $wraps"
echo "live shadows (all):    $shadows   (includes data symbols: swapper_pg_dir, mem_map, ...)"
echo "live shadows (funcs):  $fnshadows   (comparable to the text-based inventory)"
echo "total overrides:       $((wraps + fnshadows))   (functions only)"
if [ "${1:-}" = "--list" ]; then
    comm -12 "$tmp/linux.txt" "$tmp/port.txt"
fi
