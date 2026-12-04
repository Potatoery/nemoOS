#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Fails if C code in the nemoOS image calls, with a plain `bl`, a function that
# enters a CPS chain by a tail call (the rule is in tools/check_c_calls_into_cps.py).
#
#   ./scripts/kernel/check_cps_entries.sh [image ELF]    # default: the last link's
#
# The disassembly is about 1 GB, so it goes to a temporary file that is removed.
#
#===----------------------------------------------------------------------===#
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
nemo_need python3
IMAGE="${1:-$ROOT/.build/aarch64-none-none-elf/release/nemoOS}"
[ -f "$IMAGE" ] || nemo_die "no $IMAGE (./nemo build)"
OBJDUMP="$(command -v llvm-objdump || true)"
[ -n "$OBJDUMP" ] || OBJDUMP="$(dirname "$(command -v clang)")/llvm-objdump"
[ -x "$OBJDUMP" ] || nemo_die "llvm-objdump not found ($(nemo_install_hint llvm))"
TMP="$(mktemp "${TMPDIR:-/tmp}/nemo-entries.XXXXXX")"
trap 'rm -f "$TMP"' EXIT
"$OBJDUMP" -d "$IMAGE" > "$TMP"
python3 "$ROOT/tools/check_c_calls_into_cps.py" "$TMP"
