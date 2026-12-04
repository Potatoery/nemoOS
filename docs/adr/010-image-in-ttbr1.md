# ADR 010: The image runs where Linux's kernel runs

Status: accepted and executed 2026-09-25. The mechanism of D1 (ADR 007).

## 1. Context

nemoOS and the CPS-transformed Linux are one image, linked at `0x40080000`
and run through a TTBR0 identity map: two 1 GB blocks, VA `0x40000000` to
`0xBFFFFFFF`, plus device blocks below. TTBR0 is the user's. Linux gives a
process all of `0 .. TASK_SIZE`, so any user mapping in that 2 GB range sits
where nemoOS's image and heap are. The pass keeps nemoOS alive by copying
its two L1 entries into every root written to `ttbr0_el1`, which also puts
them into the user's page table.

Measured 2026-09-25:

* `remap_file_pages01` maps at `0x48000000`. `__mm_populate` walks the
  user's pgd, finds L1 index 1 a 1 GB block (`0x40000701`, nemoOS's), and
  either loops in `__get_user_pages` or computes a PTE pointer from the
  block (`__va(0x12000)` = `0xffffffffc0012000`) and oopses in
  `handle_mm_fault`. Any process that maps in that range meets the same.

Other results of the image not being where Linux's kernel is:

* `free_initmem` cannot run: `vunmap_range(__init_begin, __init_end)` walks
  `swapper_pg_dir` at identity addresses, which index the linear map.
* `mark_rodata_ro` prints `BUG: not updating mapping ... outside kernel
  range` for the image.
* The linker script sets Linux's `__pi_*` image symbols (`__pi__text`,
  `__pi_init_pg_dir`, `__pi___bss_start`, ...) to 0, where Linux's
  `image-vars.h` aliases them to the real ones.

## 2. Decision

**The image is linked and runs at Linux's kernel image address, and Linux
maps it.** VMA `KIMAGE_VADDR + (load PA mod 2 MB)` -- `0xffffffc080000000`
for VA_BITS 39 on QEMU. The Image header's `text_offset` is 0, as Linux's,
so the boot loader places the image 2 MB aligned as it places Linux's.

1. **Entry.** nemoOS's boot runs position-independent (PC-relative
   addressing only) until the MMU is on, then does what `head.S`'s
   `__primary_switch` does, with Linux's own code: `__pi_create_init_idmap`,
   enable the MMU on the init idmap, `__pi_early_map_kernel` (which maps the
   image's five segments into `init_pg_dir`, copies it into
   `swapper_pg_dir` and installs it in TTBR1), then branch to the image's
   high address. Secondary cores enter the same way, onto `swapper_pg_dir`,
   as `secondary_startup` does.
2. **The linker script is Linux's contract for the image.** `init_pg_dir`,
   `init_idmap_pg_dir` and `reserved_pg_dir` are sized and placed as in
   `vmlinux.lds.S`, and the `__pi_*` aliases are those of `image-vars.h`.
3. **nemoOS's frame heap is part of the image.** It is the image's `.bss`,
   so `map_kernel` maps it and `arm64_memblock_init`, which reserves
   `_text .. _end`, reserves it.
4. **TTBR0 is the user's alone.** It holds the init idmap during entry, then
   `reserved_pg_dir` or a process's pgd, and nothing of nemoOS. nemoOS's
   device access goes through TTBR1.

## 3. Consequences

* `switch_mm`, `cpu_replace_ttbr1`, `free_initmem` and `mark_rodata_ro` run
  as written.
* Any nemoOS code that treats a pointer as a physical address (page-table
  descriptors, device addresses) converts it explicitly.
* Early boot costs one memset of the heap (`early_map_kernel` clears `.bss`).
* The linker script is where the image meets Linux's expectations of it.
  `_text` and `_stext` must differ: `mark_rodata_ro` makes the range
  between them read-only, and an empty range still maps one page.

## 4. Amendment (2026-10-09): the frame heap is sized by what nemoOS uses

The heap was 256 MiB of the image's `.bss`, so 256 MiB of every board's RAM
was reserved from Linux whatever nemoOS used. Frames live on their tasks'
kernel stacks (ADR 015) and the heap holds only those with no room there,
recycled through the per-core caches (ADR 011), so its use follows nothing
that grows with RAM.

Measured with a debugger on the bump arena's top (`dynamic_heap_ptr`, which
only grows, and the page bitmap below it):

* 1.0 MiB after LTP's whole default scenario on four cores.
* 0.3 MiB after hackbench at 40 groups of 40 (1,600 tasks), thread and
  process, pipe and socket, and half an hour of fork.

**Decision.** The heap stays in the image (§2.3) at a fixed 32 MiB, 32
times the largest use measured. Running out stays fail-stop.
