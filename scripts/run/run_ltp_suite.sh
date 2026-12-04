#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Run the LTP syscalls suite against nemoOS under QEMU and collect the result.
#
#   ./scripts/run/run_ltp_suite.sh <label> [budget-seconds] [cores]
#
# Artifacts land in build/debug-runs/<label>/. The serial log is the record;
# everything else is derived from it.
#
# This exists because the measurement harness had been living in a session
# temp directory, which made it exactly as undocumented as the defects it was
# used to find.
#
#===----------------------------------------------------------------------===#
set -u
LABEL="${1:-run}"; BUDGET="${2:-5400}"; SMP="${3:-4}"; STOP="${4:-}"
# Optional, from the environment: PATTERN restricts kirk to matching tests;
# QEMU_EXTRA adds QEMU arguments (e.g. "-gdb tcp::1234" to inspect a stall;
# two NUMA nodes for LTP's numa suite: "-object memory-backend-ram,id=m0,
# size=1024M -object memory-backend-ram,id=m1,size=1024M -numa node,nodeid=0,
# cpus=0-1,memdev=m0 -numa node,nodeid=1,cpus=2-3,memdev=m1");
# SUITES lists the runtest files kirk runs (default syscalls; "default" is
# LTP's own default scenario, which the rootfs does not carry).
PATTERN="${PATTERN:-}"
SUITES="${SUITES:-syscalls}"
[ "$SUITES" = default ] && SUITES="syscalls fs fs_perms_simple dio mm syscalls-ipc irq sched math nptl pty containers fs_bind controllers fcntl-locktests power_management_tests hugetlb commands hyperthreading can cpuhotplug net.ipv6_lib input cve crypto kernel_misc uevent watchqueue"
source "$(dirname "${BASH_SOURCE[0]}")/../lib/platform.sh"
ROOT="$NEMO_ROOT"
D="$ROOT/build/debug-runs/$LABEL"
# KERNEL: the image to boot; a native Linux Image boots the same way, for
# comparison against the same user space and workload.
KERNEL="${KERNEL:-$ROOT/build/nemoOS_qemu.bin}"
# MEM: the guest's memory.
MEM="${MEM:-2048M}"
# MITIGATIONS: the kernel's mitigation argument, empty for Linux's defaults;
# MITIGATIONS=mitigations=off to compare with runs before 2026-11-01.
MITIGATIONS="${MITIGATIONS-}"

# Assert the apparatus before trusting the measurement.
#
# A QEMU from a previous run, still alive and spinning, was present for an
# entire day of measurements before pgrep found it by accident -- one host
# core at 99.9% for twelve hours. It does not move pass/fail counts, but it
# moves every race window, and this project's open bugs are races. A host
# under memory pressure is the other one: three boots wedged silently at
# "Unpacking initramfs..." on a clean tree with 153 MB free.
#
# Both are cheap to check and neither was being checked.
STALE="$(pgrep -f qemu-system-aarch64 || true)"
if [ -n "$STALE" ]; then
    echo "REFUSING: qemu-system-aarch64 already running (pid(s): $(echo $STALE | tr '\n' ' '))"
    echo "  A concurrent guest perturbs exactly the timing this run measures."
    echo "  Kill it, or pass FORCE=1 to proceed with the contention recorded."
    [ "${FORCE:-0}" = "1" ] || exit 1
fi
# "Pages free" is the wrong number and refusing on it refused a viable run:
# macOS keeps gigabytes in reclaimable inactive pages, so free alone reads as
# starvation on a host with plenty available. kern.memorystatus_level is the
# system's own free percentage and is what the pressure machinery acts on.
LEVEL="$(nemo_free_mem_percent)"
SWAP_USED="$(nemo_swap_used_mb)"
if [ "$LEVEL" -lt 25 ]; then
    echo "REFUSING: memorystatus_level ${LEVEL}% (swap used ${SWAP_USED}M)."
    echo "  A host paging while the guest runs is the silent wedge at"
    echo "  'Unpacking initramfs...' and it also distorts every timing."
    [ "${FORCE:-0}" = "1" ] || exit 1
fi
echo "apparatus: no other qemu, memory ${LEVEL}% free, swap ${SWAP_USED}M used, smp=$SMP, budget=${BUDGET}s"

INITRD="$ROOT/build/initramfs.cpio.gz"

# ROOT_DISK: boot a root file system from a disk image instead of the
# initramfs -- a glibc distribution with systemd as PID 1
# (scripts/image/build_rootfs.sh), on virtio-blk, attached as a snapshot so a
# run leaves it as it was. Its serial console logs in and shows the prompt the
# driver waits for.
if [ -n "${ROOT_DISK:-}" ]; then
    [ -f "$ROOT_DISK" ] || { echo "no $ROOT_DISK"; exit 1; }
    INIT_ARGS="init=${ROOT_INIT:-/lib/systemd/systemd} rw"
    INIT_ARGS="root=/dev/vda $INIT_ARGS"
    BOOT_MEDIA="-drive file=$ROOT_DISK,if=virtio,format=raw,snapshot=on"
else
    INIT_ARGS="rdinit=/init"
    # LTP's modules built for the kernel booted: nemoOS's transformed by the
    # pass, by default; a native kernel's run passes
    # LTP_MODULES=build/ltp-modules/native (scripts/kernel/build_ltp_modules.sh).
    export LTP_MODULES="${LTP_MODULES:-$ROOT/build/ltp-modules/cps}"
    BOOT_MEDIA="-initrd $INITRD"
    # Idempotent; adds the kernel config LTP looks for. See the script.
    "$ROOT/scripts/image/stage_initramfs_extras.sh" || true
fi

rm -rf "$D"; mkdir -p "$D"
# Record exactly what is being run. A run was very nearly attributed to a
# build finished one minute after the guest had already loaded the kernel;
# QEMU reads the image once at launch, so "the tree builds X" and "the guest
# is running X" are different claims.
{
    echo "commit:  $(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null) $(git -C "$ROOT" log -1 --format=%s 2>/dev/null)"
    echo "dirty:   $(git -C "$ROOT" status --porcelain 2>/dev/null | wc -l | tr -d ' ') file(s) modified"
    echo "kernel:  $KERNEL $(nemo_file_mtime "$KERNEL") $(nemo_file_size "$KERNEL") bytes"
    echo "started: $(date '+%Y-%m-%d %H:%M:%S')"
    echo "smp=$SMP budget=${BUDGET}s stop=${STOP:-none} suites=${SUITES} pattern=${PATTERN:-all} memory=${LEVEL}% swap=${SWAP_USED}M"
} > "$D/provenance.txt"
cat "$D/provenance.txt"
# Keep the symbols of the image the guest is running. Every address in the
# serial log is only meaningful against this exact build, and the next
# build moves them; a stalled 5,400 s run once could not be read
# because the tree had been rebuilt while it ran.
cp "$ROOT/.build/aarch64-none-none-elf/release/nemoOS" "$D/nemoOS.elf" 2>/dev/null || true
# MITIGATIONS: the mitigations of entry.S -- vector variants (BHB), trampoline
# vectors (KPTI), firmware calls on entry and exit (SSB), the MTE fault check
# -- run in nemoOS's vectors as Linux selects them per CPU. On a CPU with a
# BHB means (e.g. -cpu cortex-a76) Linux selects its variant even with
# mitigations=off.
# rodata=noalias: kernel text and rodata stay read-only; only the linear-map
# alias is not, so map_mem may use block mappings instead of building 2 GB one
# 4 KB PTE at a time (320 s under CPS). This was a direct write to rodata_full
# while boot parameters with '=' were lost (no .init.setup table).
# MACHINE/CPU: what nemo_virt_machine and nemo_virt_cpu print runs the guest
# on the host's own virtualization (HVF on a Mac, KVM on an aarch64 Linux
# host) instead of TCG.
qemu-system-aarch64 -machine "${MACHINE:-virt}" -cpu "${CPU:-cortex-a57}" -m "$MEM" -smp "$SMP" \
  -display none -monitor none -nic user,model=virtio-net-pci \
  -chardev "socket,id=ser0,path=$D/serial.sock,server=on,wait=off" \
  -serial chardev:ser0 \
  -kernel "$KERNEL" $BOOT_MEDIA \
  -append "$INIT_ARGS $MITIGATIONS rodata=noalias ${KARGS:-}" ${QEMU_EXTRA:-} >"$D/qemu.out" 2>&1 &
QPID=$!
# Kill the guest however this script ends. Without this a SIGPIPE -- from
# something as ordinary as piping the output into `head` -- leaves a 4-core
# guest spinning, and the next run's apparatus check refuses. That happened
# three times before the trap was added.
trap 'kill -9 $QPID 2>/dev/null' EXIT INT TERM HUP PIPE
echo "qemu pid=$QPID dir=$D"
# The guest shell sees this verbatim, so the pattern needs quotes it will
# honour. An earlier attempt passed backslash-escaped single quotes and the
# guest answered `sh: syntax error: unexpected "("`.
# --json-report carries the per-test reason, which the serial console never
# sees: kirk reads each test's stdout over its own channel, so a log full of
# nemoOS messages says a test was Broken and never why. Dumping the report
# before the done marker puts all 1,527 reasons in the log.
# A bounded suite timeout so kirk reaches its summary. Three full runs died
# before printing one -- the guest outlived kirk's default 3600 s window but
# not the run -- and a run with no summary yields no pass rate at all.
# kirk's own suite limit, independent of BUDGET above. Defaulting it to 1500
# silently stopped every "full suite" run at roughly a third of the
# alphabet -- a 5,400-second budget still ended at fanotify21 with 975 tests
# producing no output. Default it to the harness budget so the two cannot
# disagree, and let the environment override for a deliberately short run.
# keyctl01 is skipped until the rootfs carries the patched test.
#
# Without CONFIG_KEYS, keyctl() is sys_ni_syscall and returns ENOSYS for every
# request. keyctl01's KEYCTL_READ search walks down from INT32_MAX until it
# sees ENOKEY, so on this kernel it runs 4.3 billion iterations -- measured at
# 11,332,770 syscalls in five minutes, roughly twenty-seven days for the whole
# range. It held the suite from minute 56 to the timeout and cost 948 tests
# their turn.
#
# ltp/testcases/kernel/syscalls/keyctl/keyctl01.c now declares
# .needs_kconfigs = CONFIG_KEYS=y, which turns that into a TCONF -- but the
# binary in build/alpine-rootfs predates the patch, so the skip stays until
# the rootfs is rebuilt. Override with SKIP_TESTS= to measure it again.
#
# overcommit_memory02 and 03 (mm) are skipped because kirk runs inside the
# guest it tests. They set strict overcommit with a ratio of 0 and 30, which
# leaves kirk's python no commit room: it dies on MemoryError, the init
# shell cannot fork, and the kernel panics. Native Linux does the same
# (build/debug-runs/oc-native), so a run measures nothing past that point.
#
# sigtimedwait01 and sigwaitinfo01 (syscalls) wait for a signal that does not
# come, here and on native Linux alike (2026-11-30). Run by hand, LTP's own
# 30 s timeout ends them (TBROK); under kirk the run stands still for minutes.
# rt_sigtimedwait01, which shares their header and calls the syscall itself,
# passes: it is the libc wrapper of this rootfs (musl) they differ in.
# memcg_stress (controllers) takes every byte of MemFree/MemAvailable the guest
# has -- 150 processes of an equal share, then one of all of it, for two
# stretches of 15 minutes -- and the guest has no swap. When the last page goes,
# the global OOM killer chooses the largest process, which is kirk itself, and
# the run ends there (2026-12-03: "Out of memory: Killed process 96 (python3)"
# seven seconds into the test; an earlier full run had passed it). The
# memory it takes is what it tests, so it cannot be made smaller; it is skipped.
SKIP_TESTS="${SKIP_TESTS-keyctl01|^overcommit_memory0[23]\$|^sigtimedwait01\$|^sigwaitinfo01\$|^memcg_stress\$}"
CMD="kirk --run-suite $SUITES --no-colors -o /tmp/kirk.json --suite-timeout ${SUITE_TIMEOUT:-$BUDGET}"
[ -n "$SKIP_TESTS" ] && CMD="$CMD --skip-tests \"$SKIP_TESTS\""
[ -n "$PATTERN" ] && CMD="$CMD --run-pattern \"$PATTERN\""
# The marker must not appear in the command's own text. Twice now the console
# wrapped the echoed line immediately before a literal ZZDONE and the driver
# matched its own echo, ending a run seconds after it started. The shell
# computes these, so the text typed contains no ZZ63DONE for the echo to
# collide with.
# POST_CMD runs in the guest before and after the suite, so a run can read
# Linux's own view of itself -- e.g. POST_CMD='grep task_struct /proc/slabinfo'
# to see whether dead tasks are freed -- without a probe in the port.
[ -n "${POST_CMD:-}" ] && CMD="$POST_CMD ; $CMD ; $POST_CMD"
# RAW_CMD replaces the suite with an arbitrary guest command line.
[ -n "${RAW_CMD:-}" ] && CMD="$RAW_CMD"
# LTP's test modules, staged for this kernel, beside the tests.
[ -z "${ROOT_DISK:-}" ] && CMD="cp /opt/ltp-modules/*.ko /opt/ltp/testcases/bin/ 2>/dev/null ; $CMD"
CMD="$CMD ; echo ZZ\$((7*9))JSON ; cat /tmp/kirk.json ; echo ZZ\$((7*9))DONE"
python3 "$ROOT/scripts/run/serial_command.py" "$D/serial.sock" "$D/serial.log" \
  "$CMD" "$BUDGET" "$STOP"
# Waiting for it here keeps the shell from announcing the kill ("Killed: 9 ...").
{ kill -9 $QPID; wait $QPID; } 2>/dev/null || true

echo "=== RESTART LINES ==="
grep -a "NEMO-RESTART" "$D/serial.log" | head -20
echo "=== ANOMALY TOTALS ==="
grep -a "NEMO-ANOM" "$D/serial.log" | tail -6
grep -a "NEMO-SCHED. traffic" "$D/serial.log" | tail -3
echo "=== RESULTS ==="
grep -a -A7 "^Results:" "$D/serial.log" | tail -8
echo "=== APPARATUS AT END ==="
echo "memory $(nemo_free_mem_percent)% free, swap $(nemo_swap_used_mb)M used"
echo "=== COUNTS ==="
echo "restarts=$(grep -ac NEMO-RESTART "$D/serial.log")"
echo "unresolved=$(grep -ac 'Unresolved EL0 fault' "$D/serial.log")"
# RCU prints two different stall messages -- "self-detected stall on CPU" when
# the stalled CPU notices, and "detected stalls on CPUs/tasks" when another
# does. Counting only the first reported stalls=0 on runs that ended on one.
echo "rcu_stalls=$(grep -ac 'rcu:.*stall' "$D/serial.log")"
echo "allocerr=$(grep -ac ALLOC-ERROR "$D/serial.log")"
