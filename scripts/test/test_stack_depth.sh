#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots nemoOS (and, with CONTROL=1, a native kernel for comparison) and
# loads tools/modules/stack-depth-test's module at call depths from 100 to 4,000,000:
#
#   ./scripts/test/test_stack_depth.sh          # nemoOS: depths 100..20000, and the starvation case
#   CONTROL=1 ./scripts/test/test_stack_depth.sh   # plus a native kernel at depths 100 and 200
#   KEEP=1 ./scripts/test/test_stack_depth.sh    # keep the temp dir (logs, modules, initramfs)
#
# A stock Linux task has a 16 KB kernel stack, so a recursion a few hundred
# calls deep overflows it (the control shows the panic between 100 and 200).
# nemoOS's call chain is not bound to that stack: the frames go to stack
# segments and the frame heap, so the same module must return the right sum at
# any depth a chain's budget allows -- and one depth past it must kill only the
# task that asked for it, leave the heap whole for the rest, and not the kernel.
#
# The module is built out of tree the way scripts/kernel/build_ltp_modules.sh builds
# LTP's: once against linux/.cps with the pass plugin (CC=clang, LD=cps_lto_ld.sh,
# KCFLAGS=-fpass-plugin=...) and once against linux/.native, plain. One
# initramfs carries both at /opt/cps and /opt/native, so both kernels boot the
# same image. Each case is one boot under scripts/run/console_script.py; the logs
# stay in the temp dir (KEEP=1) and every boot's log is stripped of CRs and
# cursor-position queries and capped at 20 MB before it is grepped.
#
#===----------------------------------------------------------------------===#
set -eu
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
# NEMO_LINUX: the Linux source tree to build from (default linux/).
LINUX="$(cd "${NEMO_LINUX:-$ROOT/linux}" && pwd)"
# KERNEL: the nemoOS image to boot. CONTROL=1 boots the native kernel too.
KERNEL="${KERNEL:-$ROOT/build/nemoOS_qemu.bin}"
NATIVE_KERNEL="$LINUX/.native/arch/arm64/boot/Image"
# QEMU_BIN: the QEMU to run. CONTROL=1 adds the native-kernel boots.
QEMU_BIN="${QEMU_BIN:-qemu-system-aarch64}"
CONTROL="${CONTROL:-0}"
# Per-boot budgets in seconds: enough for a passing boot, and for the
# starvation boot to be killed by the budget while it floods.
BUDGET="${BUDGET:-120}"
KILL_BUDGET="${KILL_BUDGET:-150}"
# Depths a chain's budget holds (half the frame heap), and one far past it.
DEPTHS="${DEPTHS:-100 1000 10000 20000}"
KILL_DEPTH="${KILL_DEPTH:-4000000}"

for f in "$KERNEL" "$ROOT/build/initramfs.base.cpio.gz"; do
    [ -f "$f" ] || nemo_die "no $f (./nemo build)"
done
[ -d "$LINUX/.cps" ] || nemo_die "no $LINUX/.cps (./nemo build)"
if [ "$CONTROL" = 1 ] && [ ! -f "$NATIVE_KERNEL" ]; then
    nemo_die "no $NATIVE_KERNEL (./nemo native)"
fi
command -v "$QEMU_BIN" >/dev/null || nemo_die "$QEMU_BIN not found"
command -v python3 >/dev/null || nemo_die "python3 not found"

# A QEMU from a previous run still spinning perturbs the boot times this
# test judges, so refuse to start beside one (FORCE=1 proceeds anyway).
STALE="$(pgrep -f qemu-system-aarch64 || true)"
if [ -n "$STALE" ]; then
    echo "REFUSING: qemu-system-aarch64 already running (pid(s): $(echo $STALE | tr '\n' ' '))"
    echo "  Kill it, or pass FORCE=1 to proceed with the contention recorded."
    [ "${FORCE:-0}" = "1" ] || exit 1
fi

# clang and ld.lld are the LLVM the pass plugin links, as
# build_ltp_modules.sh finds them; cps_lto_ld.sh links the module's bitcode
# with the real ld.lld named by NEMO_REAL_LD.
nemo_find_lld
nemo_find_make
CLANG="$LLVM_BIN/clang"
PLUGIN="$NEMO_PLUGIN"
export NEMO_REAL_LD="$LLD"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/nemo-stack-test.XXXXXX")"
cleanup() {
    if [ "${KEEP:-0}" = 1 ]; then
        echo "KEEP=1: keeping $WORK (logs, modules, initramfs)"
    else
        rm -r -- "${WORK:?}"
    fi
}
trap cleanup EXIT

failed=0
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; failed=1; }
show_log() {   # $1 the boot's log: print its tail when a check on it failed
    echo "---- last 40 lines of $1 ----"
    tail -40 "$1"
    echo "-------------------------------"
}

# Build the test module out of tree against one kernel tree, the way
# scripts/kernel/build_ltp_modules.sh builds its modules, and copy it to $3.
build_module() {   # $1 cps|native, $2 the kernel's build dir under linux/, $3 dest dir
    local kind=$1 tree=$2 dest=$3 m="$WORK/src-$1"
    mkdir -p "$m" "$dest"
    cp "$ROOT/tools/modules/stack-depth-test/stack_depth_test.c" "$ROOT/tools/modules/stack-depth-test/Kbuild" "$m/"
    if [ "$kind" = cps ]; then
        ( cd "$LINUX" && "$MAKE_BIN" ARCH=arm64 LLVM=1 O="$tree" M="$m" \
            CC="$CLANG" LD="$ROOT/scripts/kernel/cps_lto_ld.sh" \
            KCFLAGS="-fpass-plugin=$PLUGIN" modules ) > "$m/build.log" 2>&1
    else
        ( cd "$LINUX" && "$MAKE_BIN" ARCH=arm64 LLVM=1 O="$tree" M="$m" \
            CC="$CLANG" LD="$LLD" modules ) > "$m/build.log" 2>&1
    fi || { fail "build the $kind module"; tail -20 "$m/build.log"; return 1; }
    cp "$m/stack_depth_test.ko" "$dest/stack_depth_test.ko"
}

# Boot $2 (a kernel image) once, typing the lines of $4, under
# scripts/run/console_script.py with budget $3; the sanitized log lands in
# $WORK/$1.log. console_script.py kills the whole process group on the way
# out, so a boot that outlives its budget leaves no QEMU behind.
boot() {   # $1 case, $2 kernel image, $3 budget seconds, $4 commands file
    local case=$1 image=$2 budget=$3 cmds=$4
    local launcher="$WORK/run-$case.sh" raw="$WORK/$case.raw.log" log="$WORK/$case.log"
    cat > "$launcher" <<EOF
#!/bin/sh
exec "$QEMU_BIN" -machine "$(nemo_virt_machine)" -cpu "$(nemo_virt_cpu)" -m 2048M -smp 4 \
    -nographic -no-reboot -nic user,model=virtio-net-pci \
    -kernel "$image" -initrd "$WORK/initrd.cpio.gz" \
    -append "rdinit=/init mitigations=off rodata=noalias panic=1"
EOF
    chmod +x "$launcher"
    python3 -I "$ROOT/scripts/run/console_script.py" "$raw" "$budget" "$cmds" -- "$launcher" \
        > "$WORK/$case.drive.out" 2>&1 || true
    # The console writes CRs and cursor-position queries; strip them and cap
    # the log so a flooding boot cannot leave a huge file behind.
    head -c 20000000 "$raw" | sed $'s/\033\\[6n//g' | tr -d '\r' > "$log"
    rm -f -- "$raw"
}

# --- the module, once per kernel, and one initramfs carrying both ---------

mkdir -p "$WORK/extra/opt/cps" "$WORK/extra/opt/native"
build_module cps .cps "$WORK/extra/opt/cps"
build_module native .native "$WORK/extra/opt/native"
INITRAMFS_OUT="$WORK/initrd.cpio.gz" INITRAMFS_EXTRA="$WORK/extra" \
    "$ROOT/scripts/image/stage_initramfs_extras.sh"

# --- case 1: nemoOS, depths the frame heap holds ---------------------------

CMDS="$WORK/cmds-deep"
{
    for n in $DEPTHS; do
        echo "insmod /opt/cps/stack_depth_test.ko depth=$n"
        echo "rmmod stack_depth_test"
    done
    echo 'dmesg | grep -E "stack_depth_test"'
    echo "poweroff -f"
} > "$CMDS"
echo "== case 1: nemoOS, insmod at depths $DEPTHS (budget ${BUDGET}s) =="
boot deep "$KERNEL" "$BUDGET" "$CMDS"
LOG="$WORK/deep.log"
case_failed=0
for n in $DEPTHS; do
    if grep -aqE "stack_depth_test: depth=$n sum=[0-9]+ OK" "$LOG"; then
        pass "nemoOS insmod depth=$n"
    else
        fail "nemoOS insmod depth=$n (no 'depth=$n sum=... OK' in the log)"
        case_failed=1
    fi
done
if grep -aq MISMATCH "$LOG"; then fail "nemoOS printed MISMATCH"; case_failed=1; else pass "no MISMATCH"; fi
if grep -aq "^\[NEMO-FATAL\]" "$LOG"; then fail "nemoOS printed [NEMO-FATAL]"; case_failed=1; else pass "no [NEMO-FATAL]"; fi
[ "$case_failed" = 0 ] || show_log "$LOG"

# --- case 2: nemoOS, one depth past the frame heap -------------------------
# The module cannot be loaded again by that name afterwards: the killed task
# left it half loaded, as an oops in its init would on any Linux. So "the
# kernel still works" is judged by what runs after it -- the console, three
# hundred forks, and a walk of the file tree, which take frames of other sizes
# than the deep chain's. The markers are computed, so the console's echo of
# the typed line cannot satisfy a check. That the deep insmod was ended is read
# from its exit status (137, SIGKILL), not from the kernel's report or the
# shell's "Killed": two cores writing the console at once mix their characters,
# and the kernel's report is not in dmesg.

CMDS="$WORK/cmds-kill"
{
    echo "insmod /opt/cps/stack_depth_test.ko depth=$KILL_DEPTH"
    echo 'echo RC-$?'
    echo 'echo ALIVE-$((40+2))'
    echo 'i=0; while [ $i -lt 300 ]; do /bin/true; i=$((i+1)); done; echo FORKS-$((i+1))'
    echo 'ls -R /usr /lib /etc > /dev/null 2>&1; echo WALKED-$((7*6))'
    echo "poweroff -f"
} > "$CMDS"
echo "== case 2: nemoOS, insmod depth=$KILL_DEPTH must end only its own task (budget ${KILL_BUDGET}s) =="
boot kill "$KERNEL" "$KILL_BUDGET" "$CMDS"
LOG="$WORK/kill.log"
case_failed=0
if grep -aq "^ALIVE-42" "$LOG"; then pass "the console came back"; else fail "no console after the killed insmod"; case_failed=1; fi
if grep -aq "^FORKS-301" "$LOG"; then pass "300 forks ran after it"; else fail "forks did not finish after the killed insmod"; case_failed=1; fi
if grep -aq "^WALKED-42" "$LOG"; then pass "a file tree walk ran after it"; else fail "the file tree walk did not finish after the killed insmod"; case_failed=1; fi
if grep -aq "^RC-137" "$LOG"; then pass "the deep insmod was ended by SIGKILL"; else fail "the deep insmod did not end with status 137"; case_failed=1; fi
if grep -aq "^\[NEMO-FATAL\]" "$LOG"; then fail "[NEMO-FATAL] in the log"; case_failed=1; else pass "no [NEMO-FATAL]"; fi
if grep -aq "Kernel panic" "$LOG"; then fail "the kernel panicked"; case_failed=1; else pass "no panic"; fi
[ "$case_failed" = 0 ] || show_log "$LOG"

# --- case 3 (CONTROL=1): a native kernel's 16 KB stack ---------------------
# Documents the baseline: depth 100 still fits, depth 200 overflows and panics
# (QEMU exits on panic=1 -no-reboot, so console_script.py returns non-zero for
# that boot; the log is what is judged).

if [ "$CONTROL" = 1 ]; then
    for n in 100 200; do
        CMDS="$WORK/cmds-control-$n"
        {
            echo "insmod /opt/native/stack_depth_test.ko depth=$n"
            echo "poweroff -f"
        } > "$CMDS"
        echo "== case 3: native kernel, insmod depth=$n (budget ${BUDGET}s) =="
        boot "control-$n" "$NATIVE_KERNEL" "$BUDGET" "$CMDS"
        LOG="$WORK/control-$n.log"
        if [ "$n" = 100 ]; then
            if grep -aqE "stack_depth_test: depth=100 sum=[0-9]+ OK" "$LOG"; then
                pass "native depth=100 OK"
            else
                fail "native depth=100 (no OK in the log)"; show_log "$LOG"
            fi
        else
            if grep -aq "Kernel panic - not syncing: kernel stack overflow" "$LOG"; then
                pass "native depth=200 panics with kernel stack overflow"
            else
                fail "native depth=200 did not panic with kernel stack overflow"; show_log "$LOG"
            fi
        fi
    done
fi

echo
if [ "$failed" = 0 ]; then
    echo "summary: all checks passed (logs in $WORK)"
else
    echo "summary: FAILURES above (boot logs in $WORK)"
fi
exit "$failed"
