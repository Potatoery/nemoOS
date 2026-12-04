# nemoOS

> Linux run as continuation-passing state machines by a per-core event loop, on
> ARM64.

nemoOS is a hobby project and a way to share an idea, not a product. Nothing
here is supported or stable, and it will change under you. Issues and pull
requests are welcome; replies may be slow.

## The idea

A conventional kernel gives every task a kernel stack. A task that blocks keeps
its call chain on that stack, with its registers saved there, until it is woken,
and only that task's own code can make sense of it. nemoOS tries to make that
state a value the kernel owns:

* **Linux is transformed at build time.** `NemoCPSPass`, an LLVM plugin that
  runs at the kernel's full-LTO link, turns every Linux function (6.18) into a
  state machine with one calling convention, `void f(slots, frame, r0..r6)`.
  Linux's own assembly is left as it is. A call pushes the callee's frame on the
  task's kernel stack and enters it directly, a return enters the parent
  directly, and only where a task waits does control go back to the event loop.
* **A blocked task is a chain of frames,** not a parked thread, so any core can
  resume it.
* **Each core runs one loop** (Embedded Swift and C, bare-metal ARM64): take a
  `TaskFrame` from its queue and dispatch it. Frames are nemoOS's own memory,
  cached per core.
* **nemoOS replaces** execution, scheduling and hardware entry; its run queues
  follow Linux's EEVDF policy. Everything else, such as memory management,
  filesystems, signals and syscalls, is Linux's own code, transformed too.

"Stackless" here means one narrow thing: a blocked task holds no parked native
call stack. It does hold stack memory. Its frames live on its kernel stack, 8 KB
instead of arm64's 16 KB, and a deeper chain continues in another 8 KB segment
or, with none free, on the heap.

## What came of it

Measured against Linux built from the same tree, on QEMU with the host's
hypervisor (HVF, four cores). The conditions and the runs are in
[docs/worklog.md](docs/worklog.md); the numbers are from the build at the time
they were taken.

* **Better:** the kernel stack of a blocked thread (16,384 to 8,192 bytes),
  creating and reaping a thread (22.5-27.9 µs to 8.4-9.2 µs), a cross-core
  wake-up (p50 8 µs to 2 µs, p99 13 µs to 3 µs) and its tail under contention
  (8 pairs, p99.9 1.6 ms to 26 µs).
* **Worse:** Linux executes 1.5 to 1.9 times the kernel instructions per
  operation (a tmpfs write, fork, a pipe round trip, getppid; ADR 038), and a
  switch on one core costs 1.3 to 1.6 times native's.
* **Mixed:** real applications (nginx, Redis, PostgreSQL, SQLite, sysbench) run
  from about 0.6 times native's throughput (file I/O) to 3.7 times (a 64-thread
  sysbench), depending on the workload.
* **Works:** it boots Alpine, Debian and Ubuntu userspace and runs the LTP
  default scenario to the end. A small number of tests still fail; the causes are
  in the work log.
* **Not claimed:** that it is faster, safer or fit for production. It is no
  isolation or security mechanism, and every result is from a few runs on one
  Apple M4.

It runs on QEMU `virt`. Ubuntu (or Debian), a full systemd userspace, is the way
to try it; Alpine, a small initramfs, is where the tests run, the LTP default
scenario among them. A disk image boots it on an arm64 machine
whose firmware is UEFI or U-Boot, such as an Oracle Cloud Ampere A1 instance
(see "A disk for other machines").

## What you need

* **A Mac with Apple Silicon** (Xcode and its command line tools, Homebrew),
  **or Linux** (Ubuntu or Debian; `apt` installs what is missing). Both have
  built the whole of it: a Mac on an M4, and Ubuntu. On either, `./nemo setup`
  checks the tools, headers and LLVM (22 or newer, with clang and a matching
  lld) that are installed, and passes if they are all there; on another Linux
  distribution it lists what is missing. Every difference between the two is in
  `scripts/lib/platform.sh`; if a step fails, report what `./nemo doctor` and
  that step say.
  * The guests that build the images and run Debian and Ubuntu use the host's
    hypervisor: HVF on a Mac, KVM on an aarch64 Linux machine. On an x86_64
    Linux machine they run under QEMU's emulation, several times slower.
* **On a Mac, a case-sensitive volume.** Linux's source has files whose names
  differ only in case, so the checkout must be on APFS (Case-sensitive); the
  default macOS volume is not, and the build fails on it. Add one in Disk
  Utility (Format: APFS (Case-Sensitive)), or with `diskutil list` to find your
  container and then
  `diskutil apfs addVolume <container> "Case-sensitive APFS" Work`, and clone
  there. `./nemo doctor` checks it.
* **Swift 6.4** with Embedded Swift (`swift --version` says 6.4). Checked with
  the swift.org 6.4 release toolchain, installed with swiftly. `./nemo setup`
  does not install Swift; `./nemo doctor` says whether it is there.
* **25 GB of free disk** and **about 80 minutes** for the build below (an M4;
  50 of them are the kernel), plus the images. The kernel's full-LTO link
  peaks at about 20 GB of memory in use (the linker itself holds 8 to 9 GB;
  macOS compresses the rest), so **RAM plus swap of 24 GB or more**. Linux does
  not compress: a link that needs 20 GB of memory is killed by the OOM killer
  (`Killed`, exit 137) on a machine with less RAM plus swap.
* **A network.** The build downloads from GitHub (the repositories, kirk, and
  `elf.h` from a gist), kernel.org (Linux), Alpine's root filesystem archive and package mirrors, and the
  Debian and Ubuntu mirrors.

## Get the source

The Linux and LTP trees are submodules; without them `linux/` and `ltp/` are
empty directories. Linux is the stable tree at kernel.org, at the tag v6.18.40
(fetched as one commit, `shallow` in `.gitmodules`), with nothing of ours in
it but the one patch the build applies (`scripts/linux-patches`); LTP is
upstream's own commit (github.com/linux-test-project/ltp), and the one change
nemoOS makes to it is applied to the copy the rootfs build extracts
(`scripts/ltp-patches`), never to `ltp/`.

On a Mac, do this on the case-sensitive volume (above).

```sh
git clone --recurse-submodules git@github.com:Potatoery/nemoOS.git
cd nemoOS
```

Over HTTPS, clone, then fetch the submodules:

```sh
git clone https://github.com/Potatoery/nemoOS.git
cd nemoOS
git submodule update --init --recursive      # a few minutes, 2 GB
```

## Build

Run everything from the repository root. `./nemo help` lists the commands, and
`./nemo doctor` says what is installed and built and what each missing piece
needs.

```sh
./nemo setup           # 10 s: the tools, the pass plugin, GRUB's EFI binary
./nemo build           # 80 min: the CPS kernel, the native kernel, the boot image
./nemo rootfs ubuntu   # 4 min: an Ubuntu root image, with the kernel's modules
./nemo run ubuntu      # a few seconds to a root prompt; Ctrl-A, then X, quits
```

These are the scripts behind the first two commands, in this order, each needing
the one before it: `./nemo setup` is step 1, and `./nemo build` runs steps 2 to 4,
skipping a kernel step whose output is there (`--force` redoes them):

| Step | Script | Takes (M4) | What it makes |
|---|---|---|---|
| 1 | `scripts/setup/setup_toolchain.sh` | 10 s | Homebrew or apt tools, `build/bin`, the pass plugin, and GRUB's arm64 EFI binary |
| 2 | `scripts/kernel/build_cps_kernel_clean.sh` | 50 min | the CPS-transformed Linux: `linux/.cps/vmlinux.o` and about 8,350 modules |
| 3 | `scripts/kernel/build_native_kernel.sh` | 25 min | the same Linux built as Linux builds itself (`linux/.native`); the media builds boot it |
| 4 | `make build-qemu` | 4 min | `build/initramfs.cpio.gz` (Alpine, with LTP; built in a guest) and `build/nemoOS_qemu.bin` |

Step 2 deletes `linux/.cps` and builds it again; to rebuild after a change
use `./nemo kernel` (see [docs/building.md](docs/building.md)). To start over
from nothing, `./nemo clean` deletes the kernels, the boot image and LTP's
modules and leaves the toolchain, the downloads and the disk images. A step
that failed partway can leave its main output behind, and `./nemo build` then
skips it: after a failure use `./nemo build --force`, or `./nemo clean`.

## A first run, step by step

Recordings of the real commands on an Apple M4. Waits with nothing on the
screen are cut to two seconds: the Ubuntu image took 4 minutes, and the first
kernel build takes about 80. Each recording is also in `docs/media/` as an
asciinema `.cast` (`asciinema play docs/media/05-run.cast`).

**1. `./nemo doctor`** says what is installed, built and missing. Run it first.
On a fresh checkout each `Built` line reads `missing`, with the command that
makes it.

![./nemo doctor](docs/media/01-doctor.gif)

**2. `./nemo setup`** installs the tools, builds the pass plugin and fetches
GRUB's EFI binary.

![./nemo setup](docs/media/02-setup.gif)

**3. `./nemo build`** announces each kernel step and then prints that build's own
log. This run has both kernels already built, so it skips to step 3.

![./nemo build](docs/media/03-build.gif)

**4. `./nemo rootfs ubuntu`** builds the Ubuntu root image in a guest and links
the kernel's modules into it.

![./nemo rootfs ubuntu](docs/media/04-rootfs.gif)

**5. `./nemo run ubuntu`** boots it: first nemoOS's event loop starting each core,
then Linux, systemd, and a root prompt. Ctrl-A, then X, quits QEMU.

![./nemo run ubuntu](docs/media/05-run.gif)

**6. `./nemo ltp smoke`** runs one LTP test in the Alpine initramfs.
`./nemo ltp full` runs the whole default scenario.

![./nemo ltp smoke](docs/media/06-ltp.gif)

## Run

**Ubuntu** (26.04) and **Debian** are a full systemd userspace on a disk image.
They boot the nemoOS kernel in QEMU, on the host's hypervisor; the native
kernel from step 3 is only what the guest that builds the image boots. The
prompt is there within a few seconds:

```sh
./nemo rootfs ubuntu     # 4 min -> build/ubuntu-root.img, with the kernel's 8,351 modules
./nemo run ubuntu        # Ctrl-A, then X, quits

./nemo rootfs debian     # 1 min -> build/debian-root.img
./nemo run debian
```

root logs in by itself on the serial console, and the network comes up by
DHCP (`enp0s1`, 10.0.2.15 under QEMU), so `apt-get update` works at once. What
the guest writes is thrown away when QEMU exits (`SNAPSHOT=0` keeps it;
`SSH_PORT=2222` forwards a port to the guest's 22; `MEM` and `SMP` set the
guest's memory and cores, 2048M and 4 by default; there is no sshd until you
install one; `scripts/run/boot_root_image.sh` lists the rest of the settings). The root
is 2 GiB. These are test images, not ones to deploy:
packages are not signature-checked, and root has no password.

**Alpine** is where the tests run. Its initramfs (step 4) carries LTP and the
other test programs, has no disk, and is what `./nemo ltp` boots. To look at it
by hand, `./nemo run alpine` gets the `nemoOS-user#` prompt in about 10 seconds
under QEMU's emulation; the output is also in `log.log`.

An image with the applications the benchmarks use (nginx, redis, postgresql,
gcc, python3; the services are not started):

```sh
./nemo rootfs apps       # 1.5 min, 6 GB -> build/debian-apps.img
./nemo run apps
```

After rebuilding the kernel, run `./nemo rootfs debian` (or `ubuntu`) again:
modules are linked for the one kernel they were built with.

**A disk for other machines.** Any arm64 machine whose firmware is UEFI (or
U-Boot, through its EFI loader) boots nemoOS from a disk image with GRUB, a
GPT or MBR table and the root named by PARTUUID. The cloud image is the Ubuntu
image plus cloud-init, an SSH server, growing the root partition at first
boot and an initramfs, with the test image's automatic login and empty
password undone:

```sh
./nemo rootfs cloud                 # ~15 min: build/cloud-root.img and its initramfs
./nemo disk gpt cloud               # 1 min: build/boot-gpt-cloud.img (FORMATS="qcow2 vpc" adds those)
./nemo run disk gpt cloud           # boot it under UEFI (BOOT=uboot, DISK=nvme)
./nemo test cloud                   # cloud-init, SSH, a bigger disk: what a provider relies on
./nemo test stack                   # a kernel call chain far deeper than a stock Linux stack allows runs to the right result; one too deep for the frame heap kills only its own task
```

`./nemo disk mbr ...` makes the MBR variant and `./nemo test boot` boots the
test disks every way the host can. Secure Boot is not supported: the image is
unsigned.

**LTP**, the Linux Test Project, is the test suite:

```sh
./nemo ltp smoke         # 15 s: one test
./nemo ltp full          # the whole default scenario, about 1.5 hours (95 min on an M4)
```

The first run also builds LTP's own test modules, for both kernels (1 min).

The log is `build/debug-runs/<smoke|full>/serial.log`. A run refuses to start
while another QEMU guest is running (`pkill qemu-system-aarch64`, or
`FORCE=1`). The check is `pgrep -f qemu-system-aarch64`, which matches any
process whose command line contains that name, a shell or a watcher included.
`scripts/run/run_ltp_suite.sh` takes a label, a time budget in seconds and a core
count, for runs of your own.

## When something fails

Start with `./nemo doctor`. The usual causes:

* `linux/` or `ltp/` is empty: the submodules were not fetched (above).
* `Permission denied (publickey)` while cloning over SSH: use the HTTPS form
  above, or register an SSH key with GitHub.
* `the pass plugin is not built`, `no build/include/elf.h`: `./nemo setup` was
  skipped.
* `no native kernel at ...`: `./nemo build` stopped before step 3.
* `this step needs commands that are not installed`: install what it lists, or
  run `./nemo setup`.
* `REFUSING: qemu-system-aarch64 already running`: see LTP above.

## Layout

```
src/Application/      Swift kernel: event loop, drivers
src/Support/          boot.S (vectors, MMU, SMP bring-up), support.c (the boundary),
                      el0.c (EL0 entry and exit), linker script
include/              the console UART's memory map, shared by Swift and C
Package.swift         the Swift package; swift-toolset.json is its compiler and link options
tools/llvm-cps-pass/  NemoCPSPass
tools/linux-shim/     Linux inlines the replaced switch must run
tools/linux-offsets/  struct offsets read from the Linux build
tools/modules/        loadable test modules: pass-link-test (the pass at a module's own
                      link) and stack-depth-test (`./nemo test stack`)
tools/bench/          benchmarks: host/ (profilers that boot a kernel), guest/ (scripts run
                      inside it), programs/ (the static C programs they run), apps/ (real
                      applications), cps_prototypes/ (the CPS call protocol priced on the host)
tools/check_c_calls_into_cps.py   what `./nemo check` runs on the image
linux/                Linux (submodule)
ltp/                  LTP sources (submodule)
.github/workflows/    the sync between the private and the public repository
nemo                  the command line: setup, build, run, ltp, doctor
scripts/              the steps behind it, by task:
                        setup/   the toolchain and what is fetched
                        kernel/  configure, build, patch and link Linux; config/ fragments
                        image/   rootfs, initramfs and disk images
                        run/     boot a guest; the LTP runner and its serial drivers
                        test/    boot, cloud and stack-depth tests
                        locks/   pinned versions and hashes
                        lib/     platform.sh, where macOS and Linux differ
                        linux-patches/  the one change to the Linux tree
                        ltp-patches/    the one change to LTP, applied to the copy the build extracts
                        sync/    export to and import from the public repository
docs/                 building.md; adr/ (architecture decisions);
                      worklog.md (what was done and measured, in order)
```

Decisions are in [`docs/adr/`](docs/adr/README.md), and the measurements and
investigations in [`docs/worklog.md`](docs/worklog.md).

## How it was made

A large share of this repository was written with AI assistance: code,
scripts, tests, the decision records in `docs/adr/`, the work log and these
documents. The models are Anthropic's Claude (through Claude Code) and models
served by Mistral (through Mistral Vibe). The author set the direction, made the
decisions the records describe and reviewed what went in. The code has been
run through the LTP default scenario, but it is a hobby project: read it before
you rely on it.

## License

nemoOS's own code, scripts and documentation are licensed under the
[Apache License 2.0](LICENSE); see [NOTICE](NOTICE). Copyright (c) 2026
Jeongcheol, Kim.

Apache-2.0 applies to this work only. Other parts keep their own licenses:

* `linux/` is the Linux kernel, **GPL-2.0** (`linux/COPYING`). It is a
  submodule, not part of this repository.
* `ltp/` is the Linux Test Project, **GPL-2.0** (`ltp/COPYING`; each file
  names its own SPDX identifier). It is a submodule too.
* What is written against Linux's headers or changes Linux or LTP is
  **GPL-2.0**, and says so in its `SPDX-License-Identifier`: `tools/linux-shim/`,
  `tools/linux-offsets/`, `tools/modules/`, `scripts/linux-patches/` and
  `scripts/ltp-patches/`.
* The build downloads other software (a Linux distribution's root filesystem,
  U-Boot, GRUB, kirk). Each keeps its own license; none is stored here.

This repository provides the sources and the scripts to build nemoOS, not a
built image. A kernel image built from it contains Linux, so whoever builds and
distributes one distributes a GPL-2.0 work and takes on its obligations.
