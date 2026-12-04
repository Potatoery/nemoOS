# Microbenchmarks

| Folder | What is in it |
|---|---|
| `host/` | Tools that boot a kernel under QEMU on the host and measure it from outside: `tcg_instruction_trace.py`, `hvf_vm_exits.py`, `hvf_profile.py`, `hvf_host_counters.py`, and `bench_initramfs.py`, which stages the initramfs they boot |
| `guest/` | Scripts that run inside the guest: `perf.sh`, `latbench.sh`, `winbench.sh`, `rtbench.sh`, `hackbench_tpool.sh`, `kinstr.py`, `ktrace_guest.py` |
| `programs/` | C sources of the static, libc-free programs those scripts run: `pingpong`, `wakelat`, `tpool`, `sleepers`, `cyclic`, `syscall_cost`, `event_loop_concurrency`, `fpsimd_state_check` |
| `apps/` | Real applications on a Debian image compared across kernels (`real_apps.sh`, `appsum.py`), the stress and soak runs, and the reproduction programs for lost wake-ups (`pollwake`, `freezewake`) |
| `cps_prototypes/` | The CPS call protocol priced on the host, away from the kernel |

`guest/perf.sh` runs `perf.py`, the hackbench matrix, and the boot time,
three times each, inside the guest, and prints `PERF <name> <value>
<unit>` lines. The `MACHINE=virt,accel=hvf CPU=host` values in the commands below are for a Mac (HVF); on an aarch64 Linux machine use `MACHINE=virt,accel=kvm CPU=host`, and elsewhere `MACHINE=virt CPU=max` (what `nemo_virt_machine` and `nemo_virt_cpu` in scripts/lib/platform.sh print). Run it on both kernels with the same rootfs:

```sh
INITRAMFS_EXTRA=tools/bench KERNEL=build/nemoOS_qemu.bin \
    MACHINE=virt,accel=hvf CPU=host RAW_CMD='sh /guest/perf.sh' \
    ./scripts/run/run_ltp_suite.sh perf-nemo 2200 4
INITRAMFS_EXTRA=tools/bench KERNEL=linux/.native/arch/arm64/boot/Image \
    LTP_MODULES=build/ltp-modules/native MACHINE=virt,accel=hvf CPU=host \
    RAW_CMD='sh /guest/perf.sh' ./scripts/run/run_ltp_suite.sh perf-native 2200 4
grep -a '^PERF' build/debug-runs/perf-*/serial.log
```

Some measurements loop in Python (fork, the pipe round trips, page
faults), so they carry the interpreter's cost on both kernels: compare the
two kernels with each other, not with published figures.

## Wake-up latency and blocking throughput

`guest/latbench.sh [repetitions]` runs `wakelat`, `tpool`, `pingpong`
(pipes, sockets, and pinned to CPU 0) and hackbench, and prints one line
per run. The three tools are static and use no libc. Build them beside
the script and stage that directory:

```sh
D=build/latextra/guest; mkdir -p $D; cp tools/bench/guest/latbench.sh $D/
for t in wakelat tpool pingpong sleepers cyclic; do
  clang -O2 -nostdlib -static -fno-builtin --target=aarch64-linux-gnu \
      -fuse-ld=lld -o $D/$t tools/bench/programs/$t.c
done
INITRAMFS_EXTRA=build/latextra KERNEL=build/nemoOS_qemu.bin \
    MACHINE=virt,accel=hvf CPU=host RAW_CMD='sh /guest/latbench.sh 1' \
    ./scripts/run/run_ltp_suite.sh lat-nemo 900 4
grep -aE '^(WAKELAT|TPOOL|PINGPONG|HACKBENCH)' build/debug-runs/lat-nemo/serial.log
```

`guest/winbench.sh [repetitions]` measures where an event-loop
kernel should win: the kernel memory a blocked thread holds and the cost
of a thread's life (`sleepers`), a switch on one core (`pingpong` pinned),
and a wake-up across cores (`wakelat` with one pair). Build `sleepers`
like the other three.

`guest/rtbench.sh [repetitions] [interval-us]` measures timer wake-up
latency as cyclictest does (`cyclic`): one SCHED_FIFO thread per CPU,
alone and under EL0 spinners, syscall spinners and pipe ping-pong pairs,
and the same as SCHED_OTHER. Both kernels are built with
`HIGH_RES_TIMERS` (arm64's defconfig sets it): without it every sleep ends at a
tick, 4 ms at `HZ=250`.
Under HVF an idle vCPU takes 0.3-0.5 ms to wake on either kernel, so only
the loaded cases compare the kernels.

Repetitions inside one boot do not show the variation between boots,
which is larger than the effect of most compiler changes: compare kernels
over several boots, alternating between them.

## Where the kernel's instructions and time go

Each tool boots a kernel and runs `guest/ktrace_guest.py <op> <n>`
(getppid, rw, pipe, sock, fork, fault, tmpfs, sleep: a 200 us timer) pinned to
CPU 1; an operation named with a trailing `ag` (`pipeag`) runs in a session of its own, so in a task group, or hackbench over socket pairs on every CPU (hbsock: 10 groups, 1000
loops; hbsmall: 2, 50; hbtiny: 1, 10 -- under ktrace use hbtiny, whose
execution log stays under a few gigabytes). It measures only
while the operation repeats. Each tool stages its own initramfs, the
rootfs with tools/bench added.

| Tool | Runs under | Measures |
|---|---|---|
| `guest/kinstr.py` (in the guest) | TCG `-icount` | kernel instructions per op, from the PMU |
| `host/tcg_instruction_trace.py <image> <elf> <op> <n> <out>` | TCG `-icount` | kernel instructions per op, by function, from QEMU's execution log |
| `host/hvf_vm_exits.py <image> <op> <n> <out>` | HVF | VM exits per op, by device page or system register |
| `host/hvf_profile.py <image> <elf> <op> <n> <out>` | HVF | CPU 1's PC, sampled through the monitor: time by function |
| `host/hvf_host_counters.py <image> <op> <n> <out.trace>` | HVF | the host's counters for QEMU's threads (xctrace, CPU Bottlenecks) |

Options for `host/tcg_instruction_trace.py`:
* `KTRACE_ICOUNT=0`: no `-icount`. Timer work then follows the host's
  clock, which the execution log slows down, so counts are comparable only
  between runs made the same way.
* `KTRACE_PCS=f,g`: block counts inside those functions.
* `KTRACE_CALLERS=f`: the block each entry to `f` came from.
* `KTRACE_ALL=1`: every block executed.

Compare a native kernel built with the same LTO (`linux/.native-lto`,
booted with `nokaslr`; pass its `vmlinux` as the ELF).

`host/hvf_profile.py`'s samples land where the vCPU stops for the monitor. They
cluster after instructions that serialize, such as `msr DAIF`, on both
kernels. Compare functions across kernels, not single instructions.
