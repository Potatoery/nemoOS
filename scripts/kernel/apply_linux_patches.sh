#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# The changes nemoOS makes to the Linux tree, applied from
# scripts/linux-patches in name order:
#
#   ./scripts/kernel/apply_linux_patches.sh
#
# Idempotent: a patch already applied is left as it is, and one that applies
# neither way stops the build rather than let it run on another tree. The
# kernel and native builds both run it, so the two compare one source tree.
#
# 0001: THREAD_SHIFT from the build directory. A nemoOS build directory sets
# it (include/generated/nemo_thread_shift.h, written by build_cps_kernel.sh);
# a native one does not, and keeps arm64's 16 KB.
#
#===----------------------------------------------------------------------===#
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="$(cd "${NEMO_LINUX:-$ROOT/linux}" && pwd)"
for p in "$ROOT"/scripts/linux-patches/*.patch; do
    [ -f "$p" ] || continue
    if git -C "$LINUX" apply --reverse --check "$p" 2>/dev/null; then
        continue
    fi
    if ! git -C "$LINUX" apply --check "$p" 2>/dev/null; then
        echo "apply_linux_patches: $(basename "$p") does not apply to $LINUX" >&2
        exit 1
    fi
    git -C "$LINUX" apply "$p"
    echo "apply_linux_patches: applied $(basename "$p")"
done
