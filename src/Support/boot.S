//===----------------------------------------------------------------------===//
//
// This source file is part of the nemoOS open source project
//
// Copyright (c) 2026 Jeongcheol, Kim
// Licensed under the Apache License, Version 2.0
//
// See LICENSE for license information
// SPDX-License-Identifier: Apache-2.0
//
//===----------------------------------------------------------------------===//

#include "nemo_platform_memory.h"
#include "generated/nemo_linux_offsets.h"
#include "nemo_core_ctx.h"

// x\reg = this CPU's per-CPU offset, from the register Linux keeps it in:
// TPIDR_EL1, or TPIDR_EL2 once a CPU with VHE runs the kernel at EL2. The
// alternative is Linux's (get_this_cpu_offset), applied by Linux.
.macro nemo_cpu_offset reg
771:
    mrs     x\reg, tpidr_el1
772:
    .pushsection .altinstructions, "a"
    .word   771b - .
    .word   773f - .
    .hword  NEMO_ARM64_HAS_VIRT_HOST_EXTN
    .byte   772b - 771b
    .byte   774f - 773f
    .popsection
    .subsection 1
773:
    mrs     x\reg, tpidr_el2
774:
    .previous
.endm

// x\reg = this core's state, struct nemo_core, whose context comes first
// (nemo_core_ctx.h), through the per-CPU pointer nemo_this_core_ptr. x\tmp is
// clobbered.
.macro nemo_this_core reg, tmp
    nemo_cpu_offset \reg
    adrp    x\tmp, nemo_this_core_ptr
    add     x\tmp, x\tmp, :lo12:nemo_this_core_ptr
    ldr     x\reg, [x\tmp, x\reg]
.endm
// Support is compiled with -mgeneral-regs-only (Package.swift); the entry
// and exit paths here are where the FP/SIMD registers are saved and loaded.
.arch_extension fp
.arch_extension simd

// The Image header is head.S's .head.text: between _text and _stext, which
// Linux maps as data and makes read-only (mark_rodata_ro). Its first word is
// the "MZ" of a PE file and the second branches to the entry, which is
// ordinary text.
.section ".head.text", "ax"
.global _start

_start:
    // === ARM64 Linux Kernel Image Header (Documentation/arch/arm64/booting.rst) ===
    ccmp    x18, #0, #0xd, pl           // code0: "MZ", the PE signature a UEFI firmware looks for
    b       nemo_primary_start          // code1: branch to the entry
    .quad   0                           // text_offset: 0, as Linux's: the loader places the image
                                        // 2 MB aligned (MIN_KIMG_ALIGN), which setup_arch checks
    // image_size: the effective size, _end - _text, as head.S's
    // _kernel_size_le. With 0 the loader knows only the file size, and QEMU
    // put the initrd at RAM + 128 MB -- inside .bss once the frame heap
    // moved there, where clearing .bss would erase it.
    .quad   __nemo_image_size
    .quad   0                           // flags: Kernel flags (0 = Little-endian / 4KB page) (8 bytes)
    .quad   0                           // res2: Reserved (8 bytes)
    .quad   0                           // res3: Reserved (8 bytes)
    .quad   0                           // res4: Reserved (8 bytes)
    .word   0x644d5241                  // magic: Magic number "ARM\x64" (offset 56, 4 bytes)
    .word   .Lpe_header - _start        // offset of the PE header (offset 60, 4 bytes) -> Total 64 bytes

// The PE/COFF header efi-header.S writes, with the same fields: a firmware
// loads the file as an EFI application whose entry is Linux's own EFI stub
// (linked in with vmlinux.o), which enters the kernel at nemo_primary_start.
// File offsets equal RVAs, as the image is a flat dump of its sections.
// SEGMENT_ALIGN is 64 KB and PECOFF_FILE_ALIGNMENT 0x200 (linker.ld).
.Lpe_header:
    .long   0x00004550                  // "PE\0\0"
    .short  0xaa64                      // Machine: ARM64
    .short  2                           // NumberOfSections
    .long   0                           // TimeDateStamp
    .long   0                           // PointerToSymbolTable
    .long   0                           // NumberOfSymbols
    .short  .Lsection_table - .Loptional_header // SizeOfOptionalHeader
    .short  0x0206                      // EXECUTABLE_IMAGE | LINE_NUMS_STRIPPED | DEBUG_STRIPPED

.Loptional_header:
    .short  0x020b                      // PE32+
    .byte   0x02                        // MajorLinkerVersion
    .byte   0x14                        // MinorLinkerVersion
    .long   __initdata_begin - .Lefi_header_end // SizeOfCode
    .long   __pecoff_data_size          // SizeOfInitializedData
    .long   0                           // SizeOfUninitializedData
    .long   __efistub_efi_pe_entry - _start // AddressOfEntryPoint
    .long   .Lefi_header_end - _start   // BaseOfCode
    .quad   0                           // ImageBase
    .long   0x10000                     // SectionAlignment
    .long   0x200                       // FileAlignment
    .short  0                           // MajorOperatingSystemVersion
    .short  0                           // MinorOperatingSystemVersion
    .short  1                           // MajorImageVersion: LINUX_EFISTUB_MAJOR_VERSION
    .short  0                           // MinorImageVersion
    .short  0                           // MajorSubsystemVersion
    .short  0                           // MinorSubsystemVersion
    .long   0                           // Win32VersionValue
    .long   _end - _start               // SizeOfImage
    .long   .Lefi_header_end - _start   // SizeOfHeaders
    .long   0                           // CheckSum
    .short  10                          // Subsystem: EFI application
    .short  0x0100                      // DllCharacteristics: NX_COMPAT
    .quad   0                           // SizeOfStackReserve
    .quad   0                           // SizeOfStackCommit
    .quad   0                           // SizeOfHeapReserve
    .quad   0                           // SizeOfHeapCommit
    .long   0                           // LoaderFlags
    .long   (.Lsection_table - .) / 8   // NumberOfRvaAndSizes
    .quad   0                           // ExportTable
    .quad   0                           // ImportTable
    .quad   0                           // ResourceTable
    .quad   0                           // ExceptionTable
    .quad   0                           // CertificationTable
    .quad   0                           // BaseRelocationTable

.Lsection_table:
    .ascii  ".text\0\0\0"
    .long   __initdata_begin - .Lefi_header_end // VirtualSize
    .long   .Lefi_header_end - _start   // VirtualAddress
    .long   __initdata_begin - .Lefi_header_end // SizeOfRawData
    .long   .Lefi_header_end - _start   // PointerToRawData
    .long   0                           // PointerToRelocations
    .long   0                           // PointerToLineNumbers
    .short  0                           // NumberOfRelocations
    .short  0                           // NumberOfLineNumbers
    .long   0x60000020                  // CNT_CODE | MEM_READ | MEM_EXECUTE

    .ascii  ".data\0\0\0"
    .long   __pecoff_data_size          // VirtualSize
    .long   __initdata_begin - _start   // VirtualAddress
    .long   __pecoff_data_rawsize       // SizeOfRawData
    .long   __initdata_begin - _start   // PointerToRawData
    .long   0                           // PointerToRelocations
    .long   0                           // PointerToLineNumbers
    .short  0                           // NumberOfRelocations
    .short  0                           // NumberOfLineNumbers
    .long   0xc0000040                  // CNT_INITIALIZED_DATA | MEM_READ | MEM_WRITE

    .balign 0x10000
.Lefi_header_end:

// The boot CPU's entry, from the Image header's branch and from the EFI stub
// (__efistub_primary_entry, linker.ld). A UEFI firmware enters with the MMU
// and caches on, QEMU's -kernel and the Pi firmware with them off, so the
// entry records which (head.S's record_mmu_state) and, with them on, cleans to
// the point of coherency the code that runs once init_kernel_el has turned
// the MMU off: the idmap text and this entry's own section.
.equ NEMO_CURRENTEL_EL2, 8
.equ NEMO_SCTLR_EE_SHIFT, 25
.equ NEMO_SCTLR_C, 1 << 2
.equ NEMO_SCTLR_M, 1 << 0
.section ".text.boot", "ax"
.global nemo_primary_start

nemo_primary_start:
    // Only the boot CPU enters here: the boot protocol has firmware hold the
    // others (PSCI, or a spin table) until Linux asks for them.
    msr     daifset, #0xf

    // The image is linked where Linux's kernel runs -- KIMAGE_VADDR plus the
    // load offset -- and entered the way head.S's primary_entry and
    // __primary_switch enter it, with Linux's own routines. Until
    // the branch to .Lprimary_switched this runs at the load address with
    // the MMU off or on the initial ID map, so it addresses memory
    // PC-relative only.
    //   x19  whether the MMU and caches were on at entry
    //   x20  the CPU boot mode, from init_kernel_el
    //   x21  the FDT, passed in x0
    mov     x21, x0

    mrs     x19, CurrentEL
    cmp     x19, #NEMO_CURRENTEL_EL2
    mrs     x19, sctlr_el1
    b.ne    0f
    mrs     x19, sctlr_el2
0:  tbnz    x19, #NEMO_SCTLR_EE_SHIFT, 1f
    tst     x19, #NEMO_SCTLR_C
    and     x19, x19, #NEMO_SCTLR_M
    csel    x19, xzr, x19, eq
    b       2f
1:  eor     x19, x19, #(1 << NEMO_SCTLR_EE_SHIFT)
    bic     x19, x19, #NEMO_SCTLR_M
    b.ne    3f
    msr     sctlr_el2, x19
    b       4f
3:  msr     sctlr_el1, x19
4:  isb
    mov     x19, xzr
2:  cbz     x19, 5f
    adrp    x0, mmu_enabled_at_boot
    str     x19, [x0, :lo12:mmu_enabled_at_boot]
5:

    adrp    x1, early_init_stack
    mov     sp, x1
    mov     x29, xzr
    adrp    x0, __pi_init_idmap_pg_dir
    mov     x1, xzr
    bl      __pi_create_init_idmap

    cbnz    x19, 6f

    // The tables were written with the MMU off; drop any cache lines
    // speculatively loaded over them.
    dmb     sy
    mov     x1, x0                      // end of the used region
    adrp    x0, __pi_init_idmap_pg_dir
    bl      dcache_inval_poc
    b       7f

6:  adrp    x0, __idmap_text_start
    adrp    x1, __idmap_text_end
    add     x1, x1, :lo12:__idmap_text_end
    bl      dcache_clean_poc
    adrp    x0, __nemo_boot_text_start
    adrp    x1, __nemo_boot_text_end
    add     x1, x1, :lo12:__nemo_boot_text_end
    bl      dcache_clean_poc

7:  mov     x0, x19
    bl      init_kernel_el              // w0 = CPU boot mode
    mov     x20, x0
    bl      __cpu_setup                 // MAIR, TCR; x0 = SCTLR with the MMU on

    adrp    x1, reserved_pg_dir
    adrp    x2, __pi_init_idmap_pg_dir
    bl      __enable_mmu

    adrp    x1, early_init_stack
    mov     sp, x1
    mov     x29, xzr
    mov     x0, x20
    mov     x1, x21
    bl      __pi_early_map_kernel       // map the image in TTBR1; clears .bss

    adrp    x0, _text                   // __pa(_text)
    ldr     x8, =.Lprimary_switched
    br      x8

// Now at the image's own address. What __primary_switched records, then
// nemoOS's own per-core setup and main.
.Lprimary_switched:
    adrp    x4, _text                   // kimage_voffset = va - pa
    sub     x4, x4, x0
    adrp    x5, kimage_voffset
    str     x4, [x5, :lo12:kimage_voffset]
    adrp    x5, qemu_dtb_ptr
    str     x21, [x5, :lo12:qemu_dtb_ptr]
    mov     x0, x20
    bl      nemo_set_cpu_boot_mode_flag
    bl      nemo_populate_swapper

    // head.S's init_cpu_task: the per-CPU offset of CPU 0, 0 until
    // setup_per_cpu_areas. get_core_id reads through it from here on.
    adrp    x1, __per_cpu_offset
    ldr     x1, [x1, :lo12:__per_cpu_offset]
    msr     tpidr_el1, x1

    // The boot CPU's event-loop stack; every other CPU's is in its state.
    ldr     x1, =kernel_stacks
    add     x1, x1, #NEMO_CORE_STACK_SIZE
    mov     sp, x1

    // head.S's finalise_el2, at the same point: a CPU that booted at EL2
    // finishes EL2's setup and, where it has VHE, runs the kernel at EL2
    // from here on, taking this stack and per-CPU offset with it.
    mov     x0, x20
    bl      finalise_el2

    // Register ARM64 Exception Vector Table (VBAR_EL1)
    ldr     x0, =exception_vector_table
    msr     vbar_el1, x0

    // Disable EL1 FPU/NEON traps (FPEN=0b11) to guarantee compiler-optimized SIMD/copy execution
    mov     x1, #(3 << 20)
    msr     cpacr_el1, x1
    isb

    // Call Swift @main entry point
    bl      main
    b       .Lsecondary_sleep

// __boot_cpu_mode[0] records a CPU that booted at EL1, [1] one at EL2, as
// head.S's set_cpu_boot_mode_flag does. w0 = the mode init_kernel_el returned.
nemo_set_cpu_boot_mode_flag:
    adrp    x1, __boot_cpu_mode
    add     x1, x1, :lo12:__boot_cpu_mode
    cmp     w0, #0xe12                  // BOOT_CPU_MODE_EL2
    b.ne    1f
    add     x1, x1, #4
1:  str     w0, [x1]
    ret



// x4 = kimage_voffset. The alias of the devices nemoOS drives itself, added
// to swapper_pg_dir after early_map_kernel has installed it. Linux builds the
// rest of its tables -- the vmemmap among them -- itself.
nemo_populate_swapper:
    // The UART nemoOS prints through, at its high alias in TTBR1
    // (nemo_platform_memory.h). Keep MMIO in a separate L1 region from the
    // RAM map.
    ldr     x1, =swapper_pg_dir
    ldr     x2, =L2_table_mmio
    sub     x2, x2, x4
    orr     x2, x2, #3
    str     x2, [x1, #(NEMO_HIGH_MMIO_L1_INDEX * 8)]
    // A Device-nGnRE block, never executable at either level (PXN, UXN):
    // with FEAT_EPAN, PAN also forbids the kernel an EL0-executable page.
    // Linux's own encoding (nemo-offsets.c): with FEAT_S1PIE the permission
    // comes from an index that includes PTE_WRITE, and a block without it
    // reads as read-only once __cpu_setup enables PIE.
    ldr     x1, =L2_table_mmio
    ldr     x2, =(NEMO_PROT_SECT_DEVICE_NGNRE | NEMO_UART_BLOCK_PHYS)
    str     x2, [x1, #(NEMO_UART_L2_INDEX * 8)]

    dsb     ishst
    tlbi    vmalle1
    dsb     nsh
    isb
    ret

// PSCI CPU_ON entry for a CPU Linux brings up: the core starts
// here with the MMU off, at the load address. It is head.S's
// secondary_entry and secondary_startup, with Linux's own routines, and it
// lives in .idmap.text for the same reason theirs does: idmap_pg_dir maps
// only that section, and __enable_mmu returns into it. The Linux half
// (secondary_data.task, tpidr_el1, secondary_start_kernel) is
// nemo_secondary_linux_start, called from main before the event loop.
.pushsection ".idmap.text", "ax"
.global nemo_secondary_boot
nemo_secondary_boot:
    msr     daifset, #0xf
    mov     x0, xzr
    bl      init_kernel_el              // w0 = CPU boot mode
    mov     x20, x0
    bl      __cpu_setup
    adrp    x1, swapper_pg_dir
    adrp    x2, idmap_pg_dir
    bl      __enable_mmu
    ldr     x8, =.Lsecondary_switched
    br      x8
.ltorg
.popsection

.Lsecondary_switched:
    mov     x0, x20
    bl      nemo_set_cpu_boot_mode_flag

    // The core is the CPU of the idle task __cpu_up published, as
    // __secondary_switched finds it: its per-CPU offset goes in TPIDR_EL1
    // and its number in its copy of nemo_core_index (init_cpu_task). Its
    // state, and the stack in it, cpu_boot made ready (nemo_core_prepare).
    adrp    x1, secondary_data
    ldr     x1, [x1, :lo12:secondary_data]
    cbz     x1, .Lsecondary_sleep
    ldr     w1, [x1, #NEMO_TASK_TI_CPU_OFFSET]
    cmp     x1, #NEMO_NR_CPUS
    b.hs    .Lsecondary_sleep
    adrp    x2, __per_cpu_offset
    add     x2, x2, :lo12:__per_cpu_offset
    ldr     x2, [x2, x1, lsl #3]
    msr     tpidr_el1, x2
    adrp    x3, nemo_core_index
    add     x3, x3, :lo12:nemo_core_index
    str     w1, [x3, x2]

    adrp    x3, nemo_cores
    add     x3, x3, :lo12:nemo_cores
    ldr     x3, [x3, x1, lsl #3]
    cbz     x3, .Lsecondary_sleep
    ldr     x3, [x3, #NEMO_CORE_CTX_STACK_TOP]
    mov     sp, x3

    // finalise_el2, as __secondary_switched does (see .Lprimary_switched).
    mov     x0, x20
    bl      finalise_el2

    // Register exception vector table and disable FPU traps on each secondary core
    ldr     x0, =exception_vector_table
    msr     vbar_el1, x0
    mov     x1, #(3 << 20)
    msr     cpacr_el1, x1
    isb

    // Jump to Swift @main entry point
    bl      main
    b       .Lsecondary_sleep

// Low-power standby sleep for unused or exited secondary cores
.Lsecondary_sleep:
    wfe
    b       .Lsecondary_sleep

//===----------------------------------------------------------------------===//
// ARM64 Exception Vector Table Specification (ALIGN 2048 / 11)
//===----------------------------------------------------------------------===//
.align 11
.global exception_vector_table
exception_vector_table:
    // 1. Current EL with SP0 (Unused)
    .align 7
    b       .Ldefault_handler
    .align 7
    b       .Ldefault_handler
    .align 7
    b       .Ldefault_handler
    .align 7
    b       .Ldefault_handler

    // 2. Current EL with SP_ELx (Kernel Mode Normal Exception Vectors)
    .align 7
    b       .Lsync_exception_entry    // Synchronous Trap (SVC, etc.)
    .align 7
    b       .Lirq_exception_entry     // IRQ Interrupt (Timers, etc.)
    .align 7
    b       .Ldefault_handler         // FIQ Interrupt
    .align 7
    b       .Ldefault_handler         // SError

    // 3. Lower EL with AArch64 (User Mode Exception Vectors)
    .align 7
    b       .Llower_el_sync_entry
    .align 7
    b       .Llower_el_irq_entry
    .align 7
    b       .Ldefault_handler
    .align 7
    b       .Ldefault_handler

    // 4. Lower EL with AArch32 (Unused)
    .align 7
    b       .Ldefault_handler
    .align 7
    b       .Ldefault_handler
    .align 7
    b       .Ldefault_handler
    .align 7
    b       .Ldefault_handler

// Default infinite-loop handler for unhandled exceptions
.Ldefault_handler:
    b       .Ldefault_handler

//===----------------------------------------------------------------------===//
// Exception Context Preservation, Register Save/Restore
//===----------------------------------------------------------------------===//

.macro SAVE_ALL_REGISTERS
    sub     sp, sp, #848
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]

    mrs     x9, spsr_el1
    and     x10, x9, #0xf
    cbnz    x10, .Lsave_kernel_sp\@
    mrs     x10, sp_el0
    b       .Lsave_exception_state\@
.Lsave_kernel_sp\@:
    add     x10, sp, #848
.Lsave_exception_state\@:
    str     x10, [sp, #248]
    mrs     x10, elr_el1
    str     x10, [sp, #256]
    str     x9, [sp, #264]
    str     x0, [sp, #272]
    mov     w10, #-1
    str     w10, [sp, #280]
    str     wzr, [sp, #284]
    stp     xzr, xzr, [sp, #288]
    stp     xzr, xzr, [sp, #304]
    stp     q0, q1, [sp, #320]
    stp     q2, q3, [sp, #352]
    stp     q4, q5, [sp, #384]
    stp     q6, q7, [sp, #416]
    stp     q8, q9, [sp, #448]
    stp     q10, q11, [sp, #480]
    stp     q12, q13, [sp, #512]
    stp     q14, q15, [sp, #544]
    stp     q16, q17, [sp, #576]
    stp     q18, q19, [sp, #608]
    stp     q20, q21, [sp, #640]
    stp     q22, q23, [sp, #672]
    stp     q24, q25, [sp, #704]
    stp     q26, q27, [sp, #736]
    stp     q28, q29, [sp, #768]
    stp     q30, q31, [sp, #800]
    mrs     x9, fpsr
    str     x9, [sp, #832]
    mrs     x9, fpcr
    str     x9, [sp, #840]
.endm

.macro RESTORE_ALL_REGISTERS
    ldr     x9, [sp, #832]
    msr     fpsr, x9
    ldr     x9, [sp, #840]
    msr     fpcr, x9
    ldp     q0, q1, [sp, #320]
    ldp     q2, q3, [sp, #352]
    ldp     q4, q5, [sp, #384]
    ldp     q6, q7, [sp, #416]
    ldp     q8, q9, [sp, #448]
    ldp     q10, q11, [sp, #480]
    ldp     q12, q13, [sp, #512]
    ldp     q14, q15, [sp, #544]
    ldp     q16, q17, [sp, #576]
    ldp     q18, q19, [sp, #608]
    ldp     q20, q21, [sp, #640]
    ldp     q22, q23, [sp, #672]
    ldp     q24, q25, [sp, #704]
    ldp     q26, q27, [sp, #736]
    ldp     q28, q29, [sp, #768]
    ldp     q30, q31, [sp, #800]
    ldr     x9, [sp, #264]
    msr     spsr_el1, x9
    and     x10, x9, #0xf
    cbnz    x10, .Lrestore_exception_state\@
    ldr     x10, [sp, #248]
    msr     sp_el0, x10
.Lrestore_exception_state\@:
    ldr     x9, [sp, #256]
    msr     elr_el1, x9
    ldr     x30, [sp, #240]
    ldp     x28, x29, [sp, #224]
    ldp     x26, x27, [sp, #208]
    ldp     x24, x25, [sp, #192]
    ldp     x22, x23, [sp, #176]
    ldp     x20, x21, [sp, #160]
    ldp     x18, x19, [sp, #144]
    ldp     x16, x17, [sp, #128]
    ldp     x14, x15, [sp, #112]
    ldp     x12, x13, [sp, #96]
    ldp     x10, x11, [sp, #80]
    ldp     x8, x9, [sp, #64]
    ldp     x6, x7, [sp, #48]
    ldp     x4, x5, [sp, #32]
    ldp     x2, x3, [sp, #16]
    ldp     x0, x1, [sp, #0]
    add     sp, sp, #848
.endm

// 1. Synchronous Exception Entry (for System Calls inside EL1)
.Lsync_exception_entry:
    SAVE_ALL_REGISTERS
    
    // Read Exception Syndrome Register (ESR_EL1) to identify exception class
    mrs     x0, esr_el1
    lsr     x3, x0, #26     // Extract Exception Class (EC) (Bits 26-31)
    cmp     x3, #0x21       // Instruction abort from current EL
    b.eq    .Lsync_page_fault
    cmp     x3, #0x25       // Data abort from current EL
    b.eq    .Lsync_page_fault
    cmp     x3, #0x3c       // EC == 0x3c indicates BRK from Linux BUG/WARN sites
    b.ne    .Lcheck_current_el_svc
    and     x3, x0, #0xffff
    cmp     x3, #0x800      // ARM64 BUG_BRK_IMM: shared by BUG() and WARN()
    b.ne    .Lskip_svc_increment

    // Only __bug_table says which of the two this is. Skipping both resumed
    // a BUG_ON at the first instruction of the next function, which is how a
    // failing BUG_ON in ptp_classifier_init became a NULL store inside
    // dst_cache_set_ip4.
    mrs     x0, elr_el1
    mov     x1, sp                      // saved registers, for the CPS chain
    bl      nemo_bug_is_warning
    cbz     w0, .Lsync_fatal_stop

    mrs     x3, elr_el1
    add     x3, x3, #4
    msr     elr_el1, x3
    str     x3, [sp, #256]
    RESTORE_ALL_REGISTERS
    eret

.Lcheck_current_el_svc:
    cmp     x3, #0x15       // EC == 0x15 indicates SVC (System Call) instruction trap
    b.ne    .Lskip_svc_increment
    
    // SVC is the only recoverable current-EL synchronous exception. Advance to
    // its following instruction before reporting and returning.
    mrs     x3, elr_el1
    add     x3, x3, #4
    msr     elr_el1, x3
    str     x3, [sp, #256]
    
.Lskip_svc_increment:
    // Prepare arguments for handle_sync_exception(esr, far, elr, regs) (x0, x1, x2, x3)
    mrs     x1, far_el1
    mrs     x2, elr_el1
    mov     x3, sp          // Pass stack pointer containing saved registers
    bl      handle_sync_exception

    // BRK, data abort, and every other unexpected EL1 synchronous exception
    // are fatal. Returning to the faulting stream either repeats the same
    // exception or executes an invalid successor instruction (for example,
    // the instruction after Swift's allocation-failure BRK).
    mrs     x0, esr_el1
    lsr     x0, x0, #26
    cmp     x0, #0x15
    b.ne    .Lsync_fatal_stop

    RESTORE_ALL_REGISTERS
    eret

.Lsync_fatal_stop:
    wfe
    b       .Lsync_fatal_stop

.Lsync_page_fault:
    mrs     x0, far_el1
    mrs     x1, esr_el1
    mov     x2, sp
    bl      nemo_handle_kernel_page_fault
    cbz     x0, .Lsync_fatal_stop
    RESTORE_ALL_REGISTERS
    eret

// 2. Asynchronous hardware interrupt entry (for Timers / IO bridges)
.Lirq_exception_entry:
    SAVE_ALL_REGISTERS
    mov     x0, sp
    bl      dispatch_gic_irq
    RESTORE_ALL_REGISTERS
    eret

// 3. Entries from EL0 (user space): kernel_entry.
// The registers go straight to where Linux keeps them -- the task's pt_regs
// (x0..x30, sp, pc, pstate) and its FP/SIMD state -- found through the task
// this core was running at EL0 (nemo_core_ctx[].el0_task). nemo_el0_trap then starts
// Linux's handler, and this core goes back to its event loop. x0 and x1 are
// parked on this core's stack while the task is looked up; interrupts are
// masked by the exception. The kernel runs with PSTATE.DIT set, which the
// exception keeps as the user left it: a nop that Linux's alternatives turn
// into kernel_entry's `msr DIT, #1` where the CPUs have DIT.
.macro EL0_ENTRY kind
661:
    nop
662:
    .pushsection .altinstructions, "a"
    .word   661b - .
    .word   663f - .
    .hword  NEMO_ARM64_HAS_DIT
    .byte   662b - 661b
    .byte   664f - 663f
    .popsection
    .subsection 1
663:
    .inst   0xd503415f                  // msr DIT, #1
664:
    .previous
    sub     sp, sp, #16
    stp     x0, x1, [sp]
    nemo_this_core 1, 0
    ldr     x1, [x1, #NEMO_CORE_CTX_EL0_TASK]
    cbz     x1, .Lel0_no_task\@
    ldr     x0, [x1, #NEMO_TASK_STACK_OFFSET]
    add     x0, x0, #(NEMO_TASK_PT_REGS_OFFSET & 0xfff)
    add     x0, x0, #(NEMO_TASK_PT_REGS_OFFSET & ~0xfff)
    stp     x2, x3, [x0, #16]
    stp     x4, x5, [x0, #32]
    stp     x6, x7, [x0, #48]
    stp     x8, x9, [x0, #64]
    stp     x10, x11, [x0, #80]
    stp     x12, x13, [x0, #96]
    stp     x14, x15, [x0, #112]
    stp     x16, x17, [x0, #128]
    stp     x18, x19, [x0, #144]
    stp     x20, x21, [x0, #160]
    stp     x22, x23, [x0, #176]
    stp     x24, x25, [x0, #192]
    stp     x26, x27, [x0, #208]
    stp     x28, x29, [x0, #224]
    str     x30, [x0, #240]
    ldp     x2, x3, [sp]
    add     sp, sp, #16
    stp     x2, x3, [x0, #0]
    mrs     x9, sp_el0
    str     x9, [x0, #248]
    mrs     x9, elr_el1
    str     x9, [x0, #256]
    mrs     x9, spsr_el1
    str     x9, [x0, #264]
    // The FP/SIMD registers are the task's. With TIF_FOREIGN_FPSTATE clear
    // Linux already treats them as live in this CPU -- the task went back
    // to EL0 straight from its last trap and has not left the core since
    // (nemo_leave_cpu saves them when it does) -- and they stay there, as
    // they do on Linux's own kernel_entry; otherwise they are saved and the
    // memory copy is what Linux reads.
    ldr     x9, [x1, #NEMO_TASK_TI_FLAGS_OFFSET]
    tbz     x9, #NEMO_TIF_FOREIGN_FPSTATE, .Lel0_fp_live\@
    add     x9, x1, #(NEMO_TASK_FPSIMD_OFFSET & 0xfff)
    add     x9, x9, #(NEMO_TASK_FPSIMD_OFFSET & ~0xfff)
    mrs     x10, fpsr
    str     w10, [x9, #NEMO_FPSIMD_FPSR_OFFSET]
    mrs     x10, fpcr
    str     w10, [x9, #NEMO_FPSIMD_FPCR_OFFSET]
    add     x9, x9, #NEMO_FPSIMD_VREGS_OFFSET
    stp     q0, q1, [x9, #0]
    stp     q2, q3, [x9, #32]
    stp     q4, q5, [x9, #64]
    stp     q6, q7, [x9, #96]
    stp     q8, q9, [x9, #128]
    stp     q10, q11, [x9, #160]
    stp     q12, q13, [x9, #192]
    stp     q14, q15, [x9, #224]
    stp     q16, q17, [x9, #256]
    stp     q18, q19, [x9, #288]
    stp     q20, q21, [x9, #320]
    stp     q22, q23, [x9, #352]
    stp     q24, q25, [x9, #384]
    stp     q26, q27, [x9, #416]
    stp     q28, q29, [x9, #448]
    stp     q30, q31, [x9, #480]
.Lel0_fp_live\@:
    // The user's registers are in pt_regs now: none reaches the kernel's code,
    // where a value the user chose could steer speculation (kernel_entry's
    // clear_gp_regs). x1 holds the task.
    .irp    n, 2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29
    mov     x\n, xzr
    .endr
    mov     x0, x1
    mov     x1, #\kind
    bl      nemo_el0_trap
    cbz     x0, .Llower_exit_to_kernel
    b       .Lel0_return_now
.Lel0_no_task\@:
    ldp     x0, x1, [sp]
    add     sp, sp, #16
    SAVE_ALL_REGISTERS
    bl      nemo_el0_trap_without_task
.endm

.Llower_el_sync_entry:
    // Everything from EL0 -- syscalls, faults, undefined instructions --
    // goes to Linux's el0t_64_sync_handler (src/Support/el0.c).
    EL0_ENTRY 0

.Llower_el_irq_entry:
    // An interrupt that arrives while EL0 runs: the same, through
    // el0t_64_irq_handler, which also runs Linux's return-to-user work.
    EL0_ENTRY 1

// Save the FP/SIMD registers, live for the task whose state x0 points to
// (struct user_fpsimd_state), there: a task leaving its core while Linux
// treats its state as live in the CPU (support.c nemo_leave_cpu).
.global nemo_fpsimd_save_live
.align 3
nemo_fpsimd_save_live:
    mrs     x10, fpsr
    str     w10, [x0, #NEMO_FPSIMD_FPSR_OFFSET]
    mrs     x10, fpcr
    str     w10, [x0, #NEMO_FPSIMD_FPCR_OFFSET]
    add     x9, x0, #NEMO_FPSIMD_VREGS_OFFSET
    stp     q0, q1, [x9, #0]
    stp     q2, q3, [x9, #32]
    stp     q4, q5, [x9, #64]
    stp     q6, q7, [x9, #96]
    stp     q8, q9, [x9, #128]
    stp     q10, q11, [x9, #160]
    stp     q12, q13, [x9, #192]
    stp     q14, q15, [x9, #224]
    stp     q16, q17, [x9, #256]
    stp     q18, q19, [x9, #288]
    stp     q20, q21, [x9, #320]
    stp     q22, q23, [x9, #352]
    stp     q24, q25, [x9, #384]
    stp     q26, q27, [x9, #416]
    stp     q28, q29, [x9, #448]
    stp     q30, q31, [x9, #480]
    ret

// The trap's handler has already reached the return to EL0 (nemo_el0_trap
// returned the task in x0): back to user space from here. The event loop's
// stack is restored first, so the frames of this trap are gone, and what
// jump_to_el0_regs saved there stays for the next trap to return to.
.Lel0_return_now:
    msr     daifset, #0xf
    nemo_this_core 20, 21
    add     x20, x20, #NEMO_CORE_CTX_EL0_SP
    ldr     x19, [x20]
    mov     sp, x19
    ldr     x2, [x0, #NEMO_TASK_USER_TLS_OFFSET]
    msr     tpidr_el0, x2
    add     x1, x0, #(NEMO_TASK_FPSIMD_OFFSET & 0xfff)
    add     x1, x1, #(NEMO_TASK_FPSIMD_OFFSET & ~0xfff)
    ldr     x0, [x0, #NEMO_TASK_STACK_OFFSET]
    add     x0, x0, #(NEMO_TASK_PT_REGS_OFFSET & 0xfff)
    add     x0, x0, #(NEMO_TASK_PT_REGS_OFFSET & ~0xfff)
    b       .Lel0_eret_nofp

.Llower_exit_to_kernel:
    // Back to the event loop, as a return from jump_to_el0_regs. Interrupts
    // are masked before sp moves: the trap's handler may have left them
    // enabled, and an interrupt taken on a stack pointer that is neither the
    // trap's nor the event loop's saves its registers over whatever is there
    // -- which is how the event loop's saved registers were once lost, when
    // this path still dropped an 848-byte frame the entry no longer makes.
    // The saved DAIF is restored below.
    msr     daifset, #0xf

    // Recover the saved kernel stack pointer to return control cleanly from jump_to_el0_regs
    nemo_this_core 20, 21
    add     x20, x20, #NEMO_CORE_CTX_EL0_SP
    ldr     x19, [x20]
    mov     sp, x19

    // Restore kernel's callee-saved registers and return
    ldp     x19, x20, [sp, #0]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    ldr     x9, [sp, #96]
    add     sp, sp, #112
    // All of DAIF is set here. The values it is saved with -- all set, as
    // nemo_el0_return leaves it, only IRQ and FIQ, or none -- go back without
    // a write or in the immediate form: under HVF `msr daif, x9` costs ten
    // times as much (Support.h nemo_irq_restore).
    cmp     x9, #0x3c0
    b.eq    3f
    cbz     x9, 2f
    cmp     x9, #0xc0
    b.ne    1f
    msr     daifclr, #0xc
    ret
1:  msr     daif, x9
    ret
2:  msr     daifclr, #0xf
3:  ret

//===----------------------------------------------------------------------===//
// Privilege Level Demotion & User Context Management
//===----------------------------------------------------------------------===//

.global jump_to_el0_regs
.align 3
jump_to_el0_regs:
    // x0: the task's pt_regs; x1: its FP/SIMD state (struct user_fpsimd_state),
    // or NULL when the registers already hold it; x2: the user TLS pointer.
    // Loaded from where Linux keeps them, with no copy in between.
    // TPIDR_EL0 is written only after interrupts are masked: an interrupt
    // taken before that dispatches other tasks on this core, and the dispatch
    // installs their TLS.
    mrs     x9, daif
    msr     daifset, #0xf
    msr     tpidr_el0, x2
    // x0 points to a durable Linux-compatible struct pt_regs.
    sub     sp, sp, #112
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    str     x9, [sp, #96]

    mov     x19, sp
    nemo_this_core 20, 21
    add     x20, x20, #NEMO_CORE_CTX_EL0_SP
    str     x19, [x20]

.Lel0_eret:
    cbz     x1, .Lel0_eret_nofp
    ldr     w9, [x1, #NEMO_FPSIMD_FPSR_OFFSET]
    msr     fpsr, x9
    ldr     w9, [x1, #NEMO_FPSIMD_FPCR_OFFSET]
    msr     fpcr, x9
    add     x1, x1, #NEMO_FPSIMD_VREGS_OFFSET
    ldp     q0, q1, [x1, #0]
    ldp     q2, q3, [x1, #32]
    ldp     q4, q5, [x1, #64]
    ldp     q6, q7, [x1, #96]
    ldp     q8, q9, [x1, #128]
    ldp     q10, q11, [x1, #160]
    ldp     q12, q13, [x1, #192]
    ldp     q14, q15, [x1, #224]
    ldp     q16, q17, [x1, #256]
    ldp     q18, q19, [x1, #288]
    ldp     q20, q21, [x1, #320]
    ldp     q22, q23, [x1, #352]
    ldp     q24, q25, [x1, #384]
    ldp     q26, q27, [x1, #416]
    ldp     q28, q29, [x1, #448]
    ldp     q30, q31, [x1, #480]
    // The FP/SIMD registers are loaded; a return straight from the trap
    // enters here with them still holding what Linux restored.
.Lel0_eret_nofp:
    mov     x30, x0
    ldr     x9, [x30, #248]
    msr     sp_el0, x9
    ldr     x9, [x30, #256]
    msr     elr_el1, x9
    ldr     x9, [x30, #264]
    msr     spsr_el1, x9

    ldp     x0, x1, [x30, #0]
    ldp     x2, x3, [x30, #16]
    ldp     x4, x5, [x30, #32]
    ldp     x6, x7, [x30, #48]
    ldp     x8, x9, [x30, #64]
    ldp     x10, x11, [x30, #80]
    ldp     x12, x13, [x30, #96]
    ldp     x14, x15, [x30, #112]
    ldp     x16, x17, [x30, #128]
    ldp     x18, x19, [x30, #144]
    ldp     x20, x21, [x30, #160]
    ldp     x22, x23, [x30, #176]
    ldp     x24, x25, [x30, #192]
    ldp     x26, x27, [x30, #208]
    // With KPTI (an alternative of Linux's, as kernel_exit's is) EL0 runs
    // with the kernel unmapped: the vectors become this CPU's trampoline
    // table (this_cpu_vector, which names nemoOS's, linker.ld), x29 waits in
    // FAR_EL1, and the trampoline switches TTBR1 and returns.
661:
    b       .Lel0_eret_mapped
662:
    .pushsection .altinstructions, "a"
    .word   661b - .
    .word   663f - .
    .hword  NEMO_ARM64_UNMAP_KERNEL_AT_EL0
    .byte   662b - 661b
    .byte   664f - 663f
    .popsection
    .subsection 1
663:
    nop
664:
    .previous
    adrp    x28, this_cpu_vector
    add     x28, x28, :lo12:this_cpu_vector
    nemo_cpu_offset 29
    ldr     x28, [x28, x29]
    msr     vbar_el1, x28
    ldp     x28, x29, [x30, #224]
    msr     far_el1, x29
    adrp    x29, nemo_tramp_exit_alias
    ldr     x29, [x29, :lo12:nemo_tramp_exit_alias]
    ldr     x30, [x30, #240]
    br      x29
.Lel0_eret_mapped:
    ldp     x28, x29, [x30, #224]
    ldr     x30, [x30, #240]
    eret

// Preserve the native callback ABI once at the Swift-to-CPS boundary. The
// inner CPS chain remains tail-dispatched and does not add stack frames.
.section ".text", "ax"
.align 4
.global nemo_dispatch_cps_frame
.type nemo_dispatch_cps_frame, %function
nemo_dispatch_cps_frame:
    mov     x10, sp
    nemo_this_core 9, 11
    str     x10, [x9, #NEMO_CORE_CTX_BRIDGE_SP]
    sub     sp, sp, #224
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    stp     q8, q9, [sp, #96]
    stp     q10, q11, [sp, #128]
    stp     q12, q13, [sp, #160]
    stp     q14, q15, [sp, #192]
    bl      nemo_event_dispatch
    nemo_this_core 9, 10
    ldr     x11, [x9, #NEMO_CORE_CTX_BRIDGE_SP]
    // One instruction to the bottom of the save area. The chain may return
    // with interrupts enabled, and an interrupt taken while sp stood at the
    // bridge -- `mov sp, x11` then `sub sp, sp, #224` -- saved its 848 bytes
    // there, its FP/SIMD registers over the 224 about to be restored, and
    // the ret went to 0 (LTP fcntl36, about once in thirty runs).
    sub     sp, x11, #224
    ldp     q14, q15, [sp, #192]
    ldp     q12, q13, [sp, #160]
    ldp     q10, q11, [sp, #128]
    ldp     q8, q9, [sp, #96]
    ldp     x29, x30, [sp, #80]
    ldp     x27, x28, [sp, #64]
    ldp     x25, x26, [sp, #48]
    ldp     x23, x24, [sp, #32]
    ldp     x21, x22, [sp, #16]
    ldp     x19, x20, [sp, #0]
    add     sp, sp, #224
    ret
.size nemo_dispatch_cps_frame, . - nemo_dispatch_cps_frame

//===----------------------------------------------------------------------===//
// Isolated Memory & Stack Allocations (Static & Zero-Allocation)
//===----------------------------------------------------------------------===//
.section ".bss.kernel_stacks", "aw", %nobits
.align 14
kernel_stacks:
    .space NEMO_CORE_STACK_SIZE

.section ".data", "aw"
.align 3

//===----------------------------------------------------------------------===//
// Page Tables (Aligned to 4KB Page Boundaries, 0-allocation static buffers)
//===----------------------------------------------------------------------===//
.section ".bss.pgtbl", "aw", %nobits
.align 12
L2_table_mmio:
    .space 4096
