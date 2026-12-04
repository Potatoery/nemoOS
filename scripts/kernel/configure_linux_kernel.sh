#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Configure the Linux tree: Ubuntu's arm64 configuration
# (scripts/locks/ubuntu-kernel-config.lock), then the fragments in
# scripts/kernel/config: cps_requirements.config (what nemoOS requires),
# ubuntu_exclusions.config (what Ubuntu turns on that this build cannot take) and
# boot_drivers.config (drivers a boot needs before it has a root filesystem).
#   ./scripts/kernel/configure_linux_kernel.sh
# NEMO_LINUX picks the tree; NEMO_CONFIG_OUT the build directory in it.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
FRAGMENTS=(cps_requirements ubuntu_exclusions boot_drivers)
LINUX="${NEMO_LINUX:-$ROOT/linux}"
OUT="${NEMO_CONFIG_OUT:-.cps}"
LINUX="$(cd "$LINUX" && pwd)"
nemo_find_make
nemo_use_gnu_sed
nemo_host_tool_flags
nemo_find_lld
cd "$LINUX"
mkdir -p "$OUT"
"$ROOT/scripts/setup/fetch_ubuntu_kernel_config.sh" >/dev/null
cp "$ROOT/build/ubuntu-kernel/config" "$OUT/.config"
"$MAKE_BIN" ARCH=arm64 LLVM="$LLVM_BIN/" LD="$LLD" O="$OUT" olddefconfig >/dev/null
for fragment in "${FRAGMENTS[@]}"; do
    while IFS= read -r line; do
        case "$line" in
            CONFIG_*=y)     name="${line%%=*}"; ./scripts/config --file "$OUT/.config" -e "${name#CONFIG_}" ;;
            CONFIG_*=m)     name="${line%%=*}"; ./scripts/config --file "$OUT/.config" -m "${name#CONFIG_}" ;;
            CONFIG_*=\"*\") name="${line%%=*}"; value="${line#*=\"}"
                            ./scripts/config --file "$OUT/.config" --set-str "${name#CONFIG_}" "${value%\"}" ;;
            "# CONFIG_"*" is not set") name="${line#\# CONFIG_}"; ./scripts/config --file "$OUT/.config" -d "${name%% *}" ;;
        esac
    done < "$ROOT/scripts/kernel/config/$fragment.config"
done
"$MAKE_BIN" ARCH=arm64 LLVM="$LLVM_BIN/" LD="$LLD" O="$OUT" olddefconfig >/dev/null

# olddefconfig drops an option whose dependency is off without a word, so a
# fragment line can be lost; every line must read back as it was written.
LOST=0
for fragment in "${FRAGMENTS[@]}"; do
    while IFS= read -r line; do
        case "$line" in
            CONFIG_*=[ym]|CONFIG_*=\"*\") grep -Fxq "$line" "$OUT/.config" || { echo "not applied: $line  ($fragment.config)"; LOST=1; } ;;
            "# CONFIG_"*" is not set") name="${line#\# CONFIG_}"; name="${name%% *}"
                                       grep -q "^CONFIG_$name=[ym]" "$OUT/.config" && { echo "not applied: $line  ($fragment.config)"; LOST=1; } ;;
        esac
    done < "$ROOT/scripts/kernel/config/$fragment.config"
done
echo "$LINUX/$OUT/.config: $(grep -c '^CONFIG_' "$OUT/.config") options (${FRAGMENTS[*]})"
exit $LOST
