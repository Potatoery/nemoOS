# Building nemoOS: what the steps rely on

[README.md](../README.md) has the steps in order, with their times. This is
what they rely on, and what is easy to miss.

The media (Alpine rootfs, Debian and Ubuntu images) are built
natively in guests that run the native kernel, on the host's hypervisor (HVF
on a Mac, KVM on an aarch64 Linux machine, QEMU's emulation elsewhere), so no
container runtime is needed.

- **What differs between macOS and Linux is in one file.**
  - `scripts/lib/platform.sh` finds the LLVM that built the pass plugin (from
    the plugin's own CMake cache), a matching `ld.lld`, GNU make 4, and picks
    the hypervisor, `stat`, `sha256`, `tar` and memory-pressure commands.
  - A script that needs one of these sources it. One that names Homebrew, a
    `.dylib`, `stat -f` or `hvf` itself is wrong.
  - On macOS the kernel's host tools need `<elf.h>` and the system `ld`;
    `./nemo setup` generates the header under `build/include`. Linux has both.

- **The last kbuild (Linux's build system) step fails by design.**
  - `build_cps_kernel.sh` ends with kbuild's own `vmlinux` link, which
    fails: `vmlinux.o` calls nemoOS, and only the image's link supplies
    nemoOS.
  - The script accepts that failure and builds the modules on their own.
  - nemoOS takes `vmlinux.o`, `.vmlinux.export.o` and `Module.symvers`
    from this step (ADR 018).
- **The script regenerates `include/generated/nemo_linux_offsets.h`** from
  the configuration first.
- **The configuration is a profile, not a list of what a test asked for.**
  - `scripts/kernel/configure_linux_kernel.sh` writes the `.config`: Ubuntu's
    arm64 configuration (pinned by hash in
    `scripts/locks/ubuntu-kernel-config.lock`) with the fragments in
    `scripts/kernel/config/` applied over it: `cps_requirements.config` (what
    the event loop and the pass require, one reason per line),
    `ubuntu_exclusions.config` (what Ubuntu turns on that this build cannot
    take, such as module signing) and `boot_drivers.config` (drivers a machine
    needs before it has a root filesystem: NVMe and the RTC).
  - The script fails when olddefconfig drops a fragment line, which it does
    silently when a dependency is off.
  - A feature belongs in a fragment because Linux has it, never because one
    test suite asked for it.
- **The pass's ABI is set where the pass runs**, in `scripts/kernel/cps_lto_ld.sh`.
  - It is set there for the kernel's link and for every module's.
  - The `vmlinux.o` link writes `linux/.cps/.nemo-native-symbols`, the
    kernel's assembly that a module calls natively.
  - Rebuild modules (`build_ltp_modules.sh`, any `M=` module) after
    rebuilding the kernel. `MODVERSIONS` is off, so a stale module still
    loads.
- **Task stacks are 8 KB.**
  - `build_cps_kernel.sh` applies `scripts/linux-patches` (through
    `scripts/kernel/apply_linux_patches.sh`, idempotent) and writes
    `linux/.cps/include/generated/nemo_thread_shift.h`.
  - A chain whose task's stack is full continues in a stack segment, an 8 KB
    block (support.c).
  - `NEMO_THREAD_SHIFT=14` builds arm64's 16 KB. Rebuild the modules after
    changing it: they take the size from the build directory.
  - A native build directory has no such header and keeps 16 KB, on the same
    patched tree.
- **A call chain that outgrows its stack is bounded.**
  - It continues in stack segments, then in heap frames. One chain may take
    half of the frame heap; the one that asks for more is ended with SIGKILL,
    and the heap's last 2 MiB and the depot's last 16 segments stay for
    interrupts (support.c, `NEMO_CHAIN_BUDGET`, `NEMO_HEAP_RESERVE`).
  - The heap and the segment depot (the pool of stack segments) are part of
    the image, so their sizes are fixed at link: `-DNEMO_HEAP_MIB=N`
    (default 16) and `-DNEMO_SEGMENTS=N` (default 256) change them.
  - `./nemo test stack` checks the behaviour: depths up to 20,000 return the
    right sum, and one far past the budget ends only its own task
    (`CONTROL=1` adds a native kernel, which overflows at 200).
- **Native comparisons use `linux/.native`.** It is the same configuration
  with LTO off (`build_native_kernel.sh`). A native run passes
  `LTP_MODULES=build/ltp-modules/native`.
- **Debian and Ubuntu images.**
  - `build_rootfs.sh [debian|ubuntu]` makes `build/<distro>-root.img` from
    `scripts/<distro>-rootfs.lock` (suite, mirror, packages, apt sources):
    minbase plus systemd, DHCP and DNS (networkd, resolved), curl, nano.
    `build_debian_apps.sh` adds the benchmark applications to Debian.
  - The images know nothing of the nemoOS kernel's release.
    `install_rootfs_modules.sh [debian|ubuntu]` writes one
    `/usr/lib/modules/<release>` into an image, stripped, with `depmod` and
    `modules.builtin`, and replaces it on a rerun. Run it after every kernel
    build (`NEMO_LINUX=...` for a non-default tree).
  - `boot_debian.sh`, `boot_ubuntu.sh` and `boot_debian_apps.sh` boot an
    image under QEMU on the terminal (root logs in on the serial console;
    Ctrl-A X quits). The run discards what it writes unless `SNAPSHOT=0`;
    `SSH_PORT=N` forwards a port to the guest's 22 (`boot_root_image.sh` lists the
    rest).
  - Builds run one QEMU at a time: `run_ltp_suite.sh` refuses to start beside
    another guest.
- **The rootfs is reproducible except for Alpine's package versions.**
  - LTP is built from `LTP_REVISION` in `scripts/locks/alpine-rootfs.lock`
    (`git archive`, not the working tree), an upstream commit, with the
    patches in `scripts/ltp-patches` applied to the extracted copy.
  - The packages apk installs are the repository's current ones.
- **LTP figures** are from `SUITES=default` on HVF (`MACHINE=virt,accel=hvf CPU=host`)
  with four cores, unless stated otherwise.
- **Timed waits use high-resolution timers** (`HIGH_RES_TIMERS`, both
  kernels).
  - Under HVF an idle vCPU takes 0.3-1 ms to wake, so LTP's ten sleep
    precision tests fail on both kernels: nanosleep01, clock_nanosleep02,
    futex_wait05, prctl09, poll02, select02, pselect01, pselect01_64,
    epoll_wait02 and epoll_pwait03.
  - Compare them with native, not with a pass.

After changing `tools/llvm-cps-pass`, rebuild it (`cmake --build
tools/llvm-cps-pass/build`) and touch one Linux source file: kbuild does not
notice a changed plugin.
