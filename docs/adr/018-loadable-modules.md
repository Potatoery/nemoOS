# ADR 018: Loadable modules are transformed at their own link

Status: accepted 2026-10-10

## Context

`CONFIG_MODULES` was off, so `init_module`,
`finit_module` and `delete_module` did not exist and nothing that ships as
a module could be loaded: LTP's module tests, a distribution's drivers,
`modprobe` under systemd. A module is Linux code linked separately: ADR 003
transforms it as the kernel is, with the same ABI (ADR 015).

Everything nemoOS had built assumed all Linux code is in one image and one
LTO module.

## Decision

Modules are Linux's. kbuild builds them. The module loader loads them
(`load_module`, the arm64 relocations, `execmem`). The same pass transforms
them at their own LTO link. nemoOS changes only its side of each
assumption, in the pass, Support, the linker script and the build
configuration.

1. **Where a handler may be.** The trampoline's handler check and the
   frame-size stamp reader accept the arm64 modules area
   (`MODULES_VADDR`..`MODULES_END`) as well as the image's text. A
   module's kthread function, timer callback or work item is entered like
   the kernel's own.
2. **The kernel's assembly is native in every link.** The `vmlinux.o`
   link keeps the symbols that its non-bitcode inputs define
   (`llvm-nm --no-llvm-bc`). These are Linux's assembly. Every other link
   adds them to its own list. kbuild links a module to a temporary `.o`,
   not to its `.ko`. Without this, `memcmp` would be entered as a CPS
   function.
3. **nemoOS's symbols are exported.** Transformed code calls nemoOS: the
   trampoline, the heap frames, the boundary adapters, and Support's
   functions that stand in for Linux's. The `vmlinux.o` link emits an
   `.export_symbol` record for each of them, as `EXPORT_SYMBOL` does.
   modpost turns these into the kernel's symbol table
   (`.vmlinux.export.o`), which the image links. `linker.ld` places the
   export tables and `__tracepoints_ptrs`.

   **The name list.** The pass names the runtime symbols it exports. These
   are its own ABI: the functions its rewritten calls enter. The export is
   a name list, but not the name-based rewrite that ADR 008 rules out.
   It changes no Linux function, call or value; it publishes what the
   pass's own output depends on, as a linker script names the sections a
   build produces. The list changes when the pass's code generation does,
   and nowhere else.
4. **One ABI for every link.** The pass's ABI and frame-stack geometry are
   set in `scripts/kernel/cps_lto_ld.sh`, where the pass runs.
5. **What a module only declares.** In the kernel, every callee of
   transformed code is in the same LTO module or is nemoOS's. In a module,
   the kernel's functions are only declared, and four things follow:
   - **Frame size:** a call sizes the callee's frame from the callee's
     stamp at run time, as an indirect call does.
     `nemo_cps_heap_frame` takes the larger of the two.
   - **Variadic calls:** a variadic call (`printk`) places its payload
     after the size the stamp gives. Placed after the prototype's frame,
     the payload would overlap the callee's locals.
   - **dso_local:** the pass marks the declarations it adds `dso_local`,
     as clang does under `-fno-pic`. Without it, a relocatable `.ko` keeps
     GOT relocations, which the loader refuses.
   - **CPS prototype:** a declaration called only as a CPS function takes
     the CPS prototype. Under its C prototype, `bcmp` is a C library
     function to LLVM, inferred to read memory and nothing else, so a later
     LTO pass deletes the CPS call that was to enter it.

Module signing and `MODVERSIONS` stay off. LTP's test modules are built for
each kernel by `scripts/kernel/build_ltp_modules.sh`, because the native and
nemoOS kernels report the same release. A run stages the set for its kernel
(`LTP_MODULES`).

## Measured

- **`tools/modules/pass-link-test`:** a module with a kthread, a timer, a work item,
  and calls into the kernel's C and assembly loads, runs and unloads.
  kbuild's own modules (`rng-core`) load and unload.
- **LTP module tests:** `init_module01/02`, `finit_module01/02`,
  `delete_module01-03`, `insmod01`, `lsmod01`, `uaccess` and
  `fw_load01/02` pass on nemoOS as on native, with no warning.
- **Full default scenario under HVF:** 1972 pass against 1960 without
  modules. No test got worse. The twelve new passes are the module tests.
