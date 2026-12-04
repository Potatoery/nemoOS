/*===----------------------------------------------------------------------===*
 *
 * This source file is part of the nemoOS open source project
 *
 * Copyright (c) 2026 Jeongcheol, Kim
 * Licensed under the Apache License, Version 2.0
 *
 * See LICENSE for license information
* SPDX-License-Identifier: Apache-2.0
 *
 *===----------------------------------------------------------------------===*/

SECTIONS
{
    /* Where Linux's kernel image runs: KIMAGE_VADDR for VA_BITS 39
       plus the load offset modulo 2 MB -- the address early_map_kernel maps
       _text at. The Image header's text_offset is 0, as Linux's, so the
       loader places the image 2 MB aligned and the offset is 0; at 0x80000
       setup_arch reported "Kernel image misaligned at boot". */
    . = 0xffffffc080000000;
    
    /* vmlinux.lds.S: _text is the Image header, _stext the text segment at
       SEGMENT_ALIGN. With the two equal, mark_rodata_ro's "_text to _stext"
       range was empty, and __create_pgd_mapping maps at least one page: it
       made the first page of text -- the entry and the exception vectors --
       read-only and non-executable. */
    .head.text : {
        _text = .;
        KEEP(*(.head.text))
    }
    .text : ALIGN(65536) { 
        /* Bounds for the CPS trampoline's handler sanity check: a TaskFrame
           handler that does not point in here is not a function, and
           dispatching it jumps into data. See ADR 014 section 2.16. */
        __nemo_text_start = .;
        _stext = .;
        __nemo_boot_text_start = .;
        KEEP(*(.text.boot))
        __nemo_boot_text_end = .;
        /* The bounded text sections of include/asm-generic/vmlinux.lds.h.
           Their bounds were undefined and read 0; once the image runs in
           TTBR1 only _stext.._etext is executable, so they belong here. */
        . = ALIGN(8);
        __sched_text_start = .;
        *(.sched.text)
        __sched_text_end = .;
        . = ALIGN(8);
        __cpuidle_text_start = .;
        *(.cpuidle.text)
        __cpuidle_text_end = .;
        . = ALIGN(8);
        __lock_text_start = .;
        *(.spinlock.text)
        __lock_text_end = .;
        . = ALIGN(8);
        __irqentry_text_start = .;
        *(.irqentry.text)
        __irqentry_text_end = .;
        . = ALIGN(8);
        __softirqentry_text_start = .;
        *(.softirqentry.text)
        __softirqentry_text_end = .;
        /* The steps of Support's run-queue operations, which the trampoline
           recognises by their address (support.c, nemo_is_rqop_frame). */
        . = ALIGN(8);
        __nemo_rqop_text_start = .;
        *(.text.nemo_rqop)
        __nemo_rqop_text_end = .;
        /* NOINSTR_TEXT: the code that runs before instrumentation is safe,
           which kprobes and perf test an address against. It is inside
           .text, as Linux places it, so the trampoline's bound covers it. */
        . = ALIGN(8);
        __noinstr_text_start = .;
        *(.noinstr.text)
        __noinstr_text_end = .;
        *(.text .text.* .gnu.linkonce.t*) 
    }

    /* Linux keeps executable code in four more output sections, and the CPS
       trampoline rejects any handler outside __nemo_text_start..__nemo_text_end
       as "not a function". While the port defined __pi_map_range and
       __pi_map_kernel itself that never showed; handing memory management
       back put create_idmap's call to the real __pi_map_range -- which lives
       in .init.text -- through the check, and it was refused.
       The bound has to cover everything executable, not just .text.
       ADR 017 section 11. */
    /* Linux brackets these sections with boundary symbols and uses them as
       real addresses: create_idmap maps __idmap_text_start..__idmap_text_end,
       and free_initmem frees __init_begin..__init_end. They were undefined in
       the image, so every reference read 0 -- create_idmap called
       __pi_map_range with start = end = 0 and wrote a page-table entry through
       a near-null pointer, faulting at 0x3f. Nothing noticed while the port
       defined __pi_map_range itself. ADR 017 section 11. */
    .entry.text  : ALIGN(2048) {
        __entry_text_start = .;
        *(.entry.text)
        __entry_text_end = .;
    }
    .hyp.text    : ALIGN(16)   {
        __hyp_idmap_text_start = .;
        *(.hyp.idmap.text)
        __hyp_idmap_text_end = .;
        __hyp_text_start = .;
        *(.hyp.text)
        __hyp_text_end = .;
    }
    .idmap.text  : ALIGN(4096) {
        __idmap_text_start = .;
        *(.idmap.text)
        __idmap_text_end = .;
    }
    /* Code that hibernate and kexec run with the MMU in a state the rest of
       the image is not mapped for; Linux copies each range by its bounds, so
       they are page aligned and sit with the other special text. */
    .hibernate_exit.text : ALIGN(4096) {
        __hibernate_exit_text_start = .;
        *(.hibernate_exit.text)
        __hibernate_exit_text_end = .;
    }
    .kexec_relocate.text : ALIGN(4096) {
        __relocate_new_kernel_start = .;
        *(.kexec_relocate.text)
        __relocate_new_kernel_end = .;
    }
    /* TRAMP_TEXT (arch/arm64/kernel/vmlinux.lds.S): the KPTI trampoline,
       which Linux maps at TRAMP_VALIAS from __entry_tramp_text_start. The
       vectors are nemoOS's, so the range holds nemoOS's trampoline
       (tools/linux-shim/nemo-vectors.S). Linux's own is entered only from
       its ret_to_user, which nemoOS does not run; it follows, unmapped. */
    .entry.tramp.text : ALIGN(4096) {
        __entry_tramp_text_start = .;
        *(.nemo.tramp.text)
        . = ALIGN(4096);
        __entry_tramp_text_end = .;
        *(.entry.tramp.rodata)
        *(.entry.tramp.text)
    }
    /* Linux maps the kernel image as five page-aligned segments in a fixed
       order -- text, rodata, init text, init data, data -- and map_kernel()
       BUG_ON()s any segment whose start or size is not page aligned. This
       script defined none of the boundary symbols those segments are cut at,
       so _text, _stext, _etext, __start_rodata, _data and __initdata_begin
       all linked as undefined and read 0. map_mem() then computed
       kernel_start = __pa_symbol(_text) = 0 and mapped
       __phys_to_virt(0) = 0xffffffffc0000000 for the whole image size, whose
       sum overflows 64 bits; init_pte walked off the end of its fixmap page.
       The script also placed .init.text ahead of .rodata, which would have
       made the rodata segment (__start_rodata..__inittext_begin) run
       backwards. ADR 017 section 11. */
    . = ALIGN(4096);
    _etext = .;

    .rodata : ALIGN(4096) { 
        __start_rodata = .;
        /* SCHED_DATA (include/asm-generic/vmlinux.lds.h): the scheduling
           classes in priority order, which sched_init checks and
           for_each_class walks from __sched_class_highest down. */
        . = ALIGN(32);
        __sched_class_highest = .;
        KEEP(*(__stop_sched_class))
        KEEP(*(__dl_sched_class))
        KEEP(*(__rt_sched_class))
        KEEP(*(__fair_sched_class))
        KEEP(*(__ext_sched_class))
        KEEP(*(__idle_sched_class))
        __sched_class_lowest = .;
        *(.rodata .rodata.* .gnu.linkonce.r*) 
        /* RO_AFTER_INIT_DATA: made read-only with rodata once init is done. */
        . = ALIGN(8);
        __start_ro_after_init = .;
        *(.data..ro_after_init)
        __end_ro_after_init = .;
    }
    /* The rest of RO_DATA that has users here: built-in module parameters,
       module versions, built-in firmware and the PCI fixup tables. Their
       bounds were undefined and read 0 -- no built-in module parameter was
       ever parsed. */
    __param : ALIGN(8) {
        __start___param = .;
        KEEP(*(__param))
        __stop___param = .;
    }
    __modver : ALIGN(8) {
        __start___modver = .;
        KEEP(*(__modver))
        __stop___modver = .;
    }
    /* The kernel's exported symbols, which a loadable module is linked
       against (EXPORT_SYMBOL; vmlinux.lds.h's RO_DATA). */
    __ksymtab : ALIGN(8) {
        __start___ksymtab = .;
        KEEP(*(SORT(___ksymtab+*)))
        __stop___ksymtab = .;
    }
    __ksymtab_gpl : ALIGN(8) {
        __start___ksymtab_gpl = .;
        KEEP(*(SORT(___ksymtab_gpl+*)))
        __stop___ksymtab_gpl = .;
    }
    __kcrctab : ALIGN(8) {
        __start___kcrctab = .;
        KEEP(*(SORT(___kcrctab+*)))
        __stop___kcrctab = .;
    }
    __kcrctab_gpl : ALIGN(8) {
        __start___kcrctab_gpl = .;
        KEEP(*(SORT(___kcrctab_gpl+*)))
        __stop___kcrctab_gpl = .;
    }
    /* Newer kernels (7.x) mark a symbol GPL-only in a flags table beside the
       one symbol table; an older one has neither section's input. */
    __kflagstab : ALIGN(8) {
        __start___kflagstab = .;
        KEEP(*(SORT(___kflagstab+*)))
        __stop___kflagstab = .;
    }
    __ksymtab_strings : ALIGN(8) {
        *(__ksymtab_strings)
    }
    /* The built-in tracepoints, which the module code walks
       (for_each_tracepoint_range). */
    __tracepoints_ptrs : ALIGN(8) {
        __start___tracepoints_ptrs = .;
        KEEP(*(__tracepoints_ptrs))
        __stop___tracepoints_ptrs = .;
        *(__tracepoints_strings)
    }
    .builtin_fw : ALIGN(8) {
        __start_builtin_fw = .;
        KEEP(*(.builtin_fw))
        __end_builtin_fw = .;
    }
    /* THERMAL_TABLE(governor): the governors thermal_register_governors
       walks, from __governor_thermal_table to its end. */
    .governor_thermal_table : ALIGN(8) {
        __governor_thermal_table = .;
        KEEP(*(__governor_thermal_table))
        __governor_thermal_table_end = .;
    }
    .pci_fixup : ALIGN(16) {
        __start_pci_fixups_early = .;
        KEEP(*(.pci_fixup_early))
        __end_pci_fixups_early = .;
        __start_pci_fixups_header = .;
        KEEP(*(.pci_fixup_header))
        __end_pci_fixups_header = .;
        __start_pci_fixups_final = .;
        KEEP(*(.pci_fixup_final))
        __end_pci_fixups_final = .;
        __start_pci_fixups_enable = .;
        KEEP(*(.pci_fixup_enable))
        __end_pci_fixups_enable = .;
        __start_pci_fixups_resume = .;
        KEEP(*(.pci_fixup_resume))
        __end_pci_fixups_resume = .;
        __start_pci_fixups_resume_early = .;
        KEEP(*(.pci_fixup_resume_early))
        __end_pci_fixups_resume_early = .;
        __start_pci_fixups_suspend = .;
        KEEP(*(.pci_fixup_suspend))
        __end_pci_fixups_suspend = .;
        __start_pci_fixups_suspend_late = .;
        KEEP(*(.pci_fixup_suspend_late))
        __end_pci_fixups_suspend_late = .;
    }
    /* NOTES: the build ID and Linux's ELF notes, /sys/kernel/notes. */
    /DISCARD/ : {
        *(.note.GNU-stack)
        *(.note.gnu.property)
    }
    .notes : ALIGN(4) {
        __start_notes = .;
        KEEP(*(.note.*))
        __stop_notes = .;
    }

    __ex_table : ALIGN(4) {
        __start___ex_table = .;
        KEEP(*(__ex_table))
        __stop___ex_table = .;
    }


    . = ALIGN(4096);
    __end_rodata = .;

    /* arch/arm64/kernel/vmlinux.lds.S: the kernel's own page directories, at
       the end of the rodata segment and in this order -- entry.S and
       uaccess.h find tramp_pg_dir and reserved_pg_dir from TTBR1 by fixed
       offsets (the ASSERTs below). They were zero-filled arrays in
       support.c, in another order. */
    idmap_pg_dir = .;
    . += 4096;
    tramp_pg_dir = .;
    . += 4096;
    reserved_pg_dir = .;
    . += 4096;
    swapper_pg_dir = .;
    . += 4096;

    __init_begin = .;

    .init.text : ALIGN(4096) {
        __inittext_begin = .;
        _sinittext = .;
        *(.init.text .init.text.*)
    }
    . = ALIGN(4096);
    /* .exit.text, kept as Linux keeps it for a built-in kernel. */
    .exit.text : {
        __exittext_begin = .;
        *(.exit.text .exit.text.*)
        __exittext_end = .;
    }
    . = ALIGN(4096);
    __inittext_end = .;
    _einittext = .;
    __nemo_text_end = .;
    __initdata_begin = .;

    /* The initial ID map create_init_idmap builds (vmlinux.lds.S), sized as
       INIT_IDMAP_DIR_SIZE (asm/kernel-pgtable.h) for 4 KB pages, VA_BITS 39
       and a 48-bit ID map: INIT_IDMAP_PGTABLE_LEVELS = 3, so one pgd page,
       one page per level-1 and level-2 entry spanned by
       the image (_text, which is KIMAGE_VADDR plus the load
       offset once the image runs there) .. kimage_limit plus one each, and
       EARLY_IDMAP_EXTRA_PAGES = 3. */
    __pi_init_idmap_pg_dir = .;
    . += 4096 * (1
        + (((__nemo_kimage_limit - 1) >> 39) - (_text >> 39) + 1) + 1
        + (((__nemo_kimage_limit - 1) >> 30) - (_text >> 30) + 1) + 1
        + 3);
    __pi_init_idmap_pg_end = .;

    /* arch/arm64/kernel/vmlinux.lds.S: the CPU alternatives Linux applies
       at boot and when capabilities are finalized. */
    . = ALIGN(4);
    .altinstructions : {
        __alt_instructions = .;
        KEEP(*(.altinstructions))
        __alt_instructions_end = .;
    }

    /* RUNTIME_CONST_VARIABLES (include/asm-generic/vmlinux.lds.h): the
       instruction sites runtime_const_init patches with d_hash_shift and
       dentry_hashtable once the dentry cache exists, and in newer kernels
       (7.x) the file and futex caches' too. An older one has no input for
       the later sections, which stay empty. */
    . = ALIGN(8);
    runtime_shift_d_hash_shift : {
        __start_runtime_shift_d_hash_shift = .;
        KEEP(*(runtime_shift_d_hash_shift))
        __stop_runtime_shift_d_hash_shift = .;
    }
    . = ALIGN(8);
    runtime_ptr_dentry_hashtable : {
        __start_runtime_ptr_dentry_hashtable = .;
        KEEP(*(runtime_ptr_dentry_hashtable))
        __stop_runtime_ptr_dentry_hashtable = .;
    }
    . = ALIGN(8);
    runtime_ptr___dentry_cache : {
        __start_runtime_ptr___dentry_cache = .;
        KEEP(*(runtime_ptr___dentry_cache))
        __stop_runtime_ptr___dentry_cache = .;
    }
    . = ALIGN(8);
    runtime_ptr___names_cache : {
        __start_runtime_ptr___names_cache = .;
        KEEP(*(runtime_ptr___names_cache))
        __stop_runtime_ptr___names_cache = .;
    }
    . = ALIGN(8);
    runtime_ptr___filp_cache : {
        __start_runtime_ptr___filp_cache = .;
        KEEP(*(runtime_ptr___filp_cache))
        __stop_runtime_ptr___filp_cache = .;
    }
    . = ALIGN(8);
    runtime_ptr___bfilp_cache : {
        __start_runtime_ptr___bfilp_cache = .;
        KEEP(*(runtime_ptr___bfilp_cache))
        __stop_runtime_ptr___bfilp_cache = .;
    }
    . = ALIGN(8);
    runtime_shift___futex_shift : {
        __start_runtime_shift___futex_shift = .;
        KEEP(*(runtime_shift___futex_shift))
        __stop_runtime_shift___futex_shift = .;
    }
    . = ALIGN(8);
    runtime_mask___futex_mask : {
        __start_runtime_mask___futex_mask = .;
        KEEP(*(runtime_mask___futex_mask))
        __stop_runtime_mask___futex_mask = .;
    }
    . = ALIGN(8);
    runtime_ptr___futex_queues : {
        __start_runtime_ptr___futex_queues = .;
        KEEP(*(runtime_ptr___futex_queues))
        __stop_runtime_ptr___futex_queues = .;
    }

    .init.rodata : ALIGN(8) {
        /* INIT_SETUP (include/asm-generic/vmlinux.lds.h): the __setup and
           early_param table parse_early_param and obsolete_checksetup walk.
           It used to be an empty stand-in, so no boot parameter was ever
           applied -- every one was reported "obsolete, ignored". */
        . = ALIGN(16);
        __setup_start = .;
        KEEP(*(.init.setup))
        __setup_end = .;
        /* LSM_TABLE and EARLY_LSM_TABLE (INIT_DATA in vmlinux.lds.h): the
           security modules security_init walks, with CONFIG_SECURITY. */
        . = ALIGN(8);
        __start_lsm_info = .;
        KEEP(*(.lsm_info.init))
        __end_lsm_info = .;
        __start_early_lsm_info = .;
        KEEP(*(.early_lsm_info.init))
        __end_early_lsm_info = .;
        /* FTRACE_EVENTS (INIT_DATA): the trace events and their eval maps
           event_trace_enable registers, with CONFIG_EVENT_TRACING. */
        . = ALIGN(8);
        __start_ftrace_events = .;
        KEEP(*(_ftrace_events))
        __stop_ftrace_events = .;
        __start_ftrace_eval_maps = .;
        KEEP(*(_ftrace_eval_map))
        __stop_ftrace_eval_maps = .;
        __irqchip_of_table = .;
        KEEP(*(__irqchip_of_table))
        KEEP(*(__irqchip_of_table_end))
        
        __timer_of_table = .;
        KEEP(*(__timer_of_table))
        KEEP(*(__timer_of_table_end))
        
        __clk_of_table = .;
        KEEP(*(__clk_of_table))
        KEEP(*(__clk_of_table_end))
        
        /* EARLYCON_TABLE */
        . = ALIGN(8);
        __earlycon_table = .;
        KEEP(*(__earlycon_table))
        __earlycon_table_end = .;
        /* from the EFI stub, as vmlinux.lds.S: inside the image, not after
           _end where the linker put it as an orphan. */
        *(.init.bss)
        __reservedmem_of_table = .;
        KEEP(*(__reservedmem_of_table))
        KEEP(*(__reservedmem_of_table_end))
        /* The ACPI counterparts of the interrupt controller and timer tables
           above, walked when the firmware describes the machine by ACPI. */
        . = ALIGN(8);
        __irqchip_acpi_probe_table = .;
        KEEP(*(__irqchip_acpi_probe_table))
        __irqchip_acpi_probe_table_end = .;
        . = ALIGN(8);
        __timer_acpi_probe_table = .;
        KEEP(*(__timer_acpi_probe_table))
        __timer_acpi_probe_table_end = .;
    }

    .init.ramfs : ALIGN(8) {
        __initramfs_start = .;
        KEEP(*(.init.ramfs))
        KEEP(*(.init.ramfs.info))
    }

    .kunit_test_suites : ALIGN(8) {
        __kunit_suites_start = .;
        KEEP(*(.kunit_test_suites))
        __kunit_suites_end = .;
    }

    .kunit_init_test_suites : ALIGN(8) {
        __kunit_init_suites_start = .;
        KEEP(*(.kunit_init_test_suites))
        __kunit_init_suites_end = .;
    }

    .initcalls : ALIGN(4) {
        __initcall_start = .;
        KEEP(*(.initcallearly.init))
        __initcall0_start = .;
        KEEP(*(.initcall0.init))
        KEEP(*(.initcall0s.init))
        __initcall1_start = .;
        KEEP(*(.initcall1.init))
        KEEP(*(.initcall1s.init))
        __initcall2_start = .;
        KEEP(*(.initcall2.init))
        KEEP(*(.initcall2s.init))
        __initcall3_start = .;
        KEEP(*(.initcall3.init))
        KEEP(*(.initcall3s.init))
        __initcall4_start = .;
        KEEP(*(.initcall4.init))
        KEEP(*(.initcall4s.init))
        __initcall5_start = .;
        KEEP(*(.initcall5.init))
        KEEP(*(.initcall5s.init))
        __initcallrootfs_start = .;
        KEEP(*(.initcallrootfs.init))
        KEEP(*(.initcallrootfss.init))
        __initcall6_start = .;
        KEEP(*(.initcall6.init))
        KEEP(*(.initcall6s.init))
        __initcall7_start = .;
        KEEP(*(.initcall7.init))
        KEEP(*(.initcall7s.init))
        __initcall_end = .;

        __con_initcall_start = .;
        KEEP(*(.con_initcall.init))
        __con_initcall_end = .;
    }
    . = ALIGN(4096);
    __initdata_end = .;
    __init_end = .;
    
    . = ALIGN(4096);
    _data = .;
    /* request_standard_resources() claims [__pa_symbol(_sdata),
       __pa_symbol(_end)) as "Kernel data". With _sdata undefined it claimed
       from physical 0, which covers the PL011 at 0x09000000, and every AMBA
       device then failed to register with -EBUSY -- no ttyAMA0, no console
       for the shell. ADR 017 section 12.6. */
    _sdata = .;
    .data..percpu : ALIGN(4096) {
        __per_cpu_start = .;
        KEEP(*(.data..percpu..page_aligned))
        KEEP(*(.data..percpu..hot.*))
        KEEP(*(.data..percpu..read_mostly))
        KEEP(*(.data..percpu))
        KEEP(*(.data..percpu..shared_aligned))
        __per_cpu_end = .;
    }
    
    .data : { 
        /* JUMP_TABLE_DATA (include/asm-generic/vmlinux.lds.h): the static
           key sites jump_label_init sorts and patches, so it is writable. */
        . = ALIGN(8);
        __start___jump_table = .;
        KEEP(*(__jump_table))
        __stop___jump_table = .;
        /* TRACE_PRINTKS, TRACEPOINT_STR and BPF_RAW_TP (DATA_DATA in
           vmlinux.lds.h): trace_printk formats, tracepoint strings and the
           BPF raw tracepoint table, with CONFIG_TRACING and BPF_EVENTS. */
        __start___trace_bprintk_fmt = .;
        KEEP(*(__trace_printk_fmt))
        __stop___trace_bprintk_fmt = .;
        __start___tracepoint_str = .;
        KEEP(*(__tracepoint_str))
        __stop___tracepoint_str = .;
        . = ALIGN(32);
        __start__bpf_raw_tp = .;
        KEEP(*(__bpf_raw_tp_map))
        __stop__bpf_raw_tp = .;
        /* DATA_DATA's once flags (DO_ONCE_LITE, get_random_once), which
           the kernel clears together at the end of init. */
        . = ALIGN(8);
        __start_once = .;
        *(.data..once)
        __end_once = .;
        /* Data hibernation does not save, in whole pages because it skips
           whole pages. */
        . = ALIGN(4096);
        __nosave_begin = .;
        *(.data..nosave)
        . = ALIGN(4096);
        __nosave_end = .;
        *(.data .data.* .gnu.linkonce.d*)
    }
    /* Read and written by code that runs with the MMU off, so the range is
       cleaned and invalidated as a unit: it starts on a 2 KB boundary, the
       largest cache writeback granule the architecture allows. */
    .mmuoff.data.write : ALIGN(2048) {
        __mmuoff_data_start = .;
        *(.mmuoff.data.write)
    }
    .mmuoff.data.read : ALIGN(2048) {
        *(.mmuoff.data.read)
        __mmuoff_data_end = .;
    }
    /* arm64 compiles both BUG() and WARN() to BRK #0x800 and tells them
       apart only by BUGFLAG_WARNING in the __bug_table entry for the
       trapping pc. Without these bounds the table is unreachable, the port
       had to treat every BRK #0x800 as a recoverable warning, and a real
       BUG_ON resumed at the following instruction -- which for a
       BUG_ON-terminated function is the next function's first instruction.
       ADR 014 section 2.106. In RW_DATA, as Linux's BUG_TABLE: the
       handler marks a WARN_ON_ONCE entry done, and rodata becomes read-only. */
    __bug_table : ALIGN(4) {
        __start___bug_table = .;
        KEEP(*(__bug_table))
        __stop___bug_table = .;
    }
    /* lib/dynamic_debug.c reads the table of pr_debug sites and the class
       maps by these bounds (DATA_DATA's BOUNDED_SECTION_BY). Both are written:
       enabling a site changes its flags. The class maps are empty when no
       driver declares one, and the bounds must exist all the same. */
    __dyndbg_classes : ALIGN(8) {
        __start___dyndbg_classes = .;
        KEEP(*(__dyndbg_classes))
        __stop___dyndbg_classes = .;
    }
    __dyndbg : ALIGN(8) {
        __start___dyndbg = .;
        KEEP(*(__dyndbg))
        __stop___dyndbg = .;
    }
    /* The PE/COFF .data section's raw size is a multiple of the file
       alignment (vmlinux.lds.S's PECOFF_EDATA_PADDING). */
    .pecoff_edata_padding : { BYTE(0); . = ALIGN(0x200); }
    _edata = .;

    .bss (NOLOAD) : {
        . = ALIGN(16);
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
        __bss_stop = .;
    }

    /* The early kernel mapping early_map_kernel builds, then the early C
       runtime's stack (vmlinux.lds.S). INIT_DIR_SIZE for 4 KB pages and
       VA_BITS 39: SWAPPER_PGTABLE_LEVELS = 2, so one pgd page, one page per
       1 GB entry spanned by _text .. _end plus one (RELOCATABLE), and
       EARLY_SEGMENT_EXTRA_PAGES = KERNEL_SEGMENT_COUNT + 2 = 7. */
    . = ALIGN(4096);
    __pi_init_pg_dir = .;
    . += 4096 * (1
        + (((_end - 1) >> 30) - (_text >> 30) + 1) + 1
        + 7);
    __pi_init_pg_end = .;
    . += 4096;
    early_init_stack = .;

    . = ALIGN(65536);
    _end = .;
    jiffies = jiffies_64;
    /* arch/arm64/kernel/image-vars.h: what the startup code (pi/) calls the
       image's symbols. They were all set to 0. No relocations are linked in,
       so the relocation tables are empty. */
    __nemo_kimage_limit = ALIGN(ABSOLUTE(_end + 0x10000), 0x200000);
    __nemo_image_size = ABSOLUTE(_end - _text);   /* boot.S Image header */
    /* Linux's own Image and PE/COFF header (head.S, efi-header.S) is linked
       in with vmlinux.o's .head.text, and reads these from the linker
       script: image.h's HEAD_SYMBOLS and vmlinux.lds.S's PE/COFF sizes. The
       flags are little-endian, 4K pages, anywhere in memory (0xa). */
    _kernel_size_le_lo32 = ABSOLUTE(_end - _text) & 0xffffffff;
    _kernel_size_le_hi32 = ABSOLUTE(_end - _text) >> 32;
    _kernel_flags_le_lo32 = 0xa;
    _kernel_flags_le_hi32 = 0;
    PECOFF_FILE_ALIGNMENT = 0x200;
    __pecoff_data_rawsize = ABSOLUTE(_edata - __initdata_begin);
    __pecoff_data_size = ABSOLUTE(_end - __initdata_begin);
    __pi_rela_start = .;
    __pi_rela_end = .;
    __pi_relr_start = .;
    __pi_relr_end = .;
    __pi__ctype = _ctype;
    __pi_id_aa64mmfr0_override = id_aa64mmfr0_override;
    __pi_id_aa64zfr0_override = id_aa64zfr0_override;
    __pi_id_aa64smfr0_override = id_aa64smfr0_override;
    __pi_id_aa64mmfr1_override = id_aa64mmfr1_override;
    __pi_id_aa64mmfr2_override = id_aa64mmfr2_override;
    /* Defined where a kernel has the override (7.x), as image-vars.h's
       PROVIDEs are. */
    PROVIDE(__pi_id_aa64mmfr4_override = id_aa64mmfr4_override);
    /* image-vars.h's names for the EFI stub, which runs before the kernel
       and enters it at primary_entry: here nemoOS's own entry. */
    PROVIDE(__efistub_primary_entry = nemo_primary_start);
    PROVIDE(__efistub_caches_clean_inval_pou = __pi_caches_clean_inval_pou);
    PROVIDE(__efistub__text = _text);
    PROVIDE(__efistub__end = _end);
    PROVIDE(__efistub___inittext_end = __inittext_end);
    PROVIDE(__efistub__edata = _edata);
    PROVIDE(__efistub_screen_info = screen_info);
    PROVIDE(__efistub_sysfb_primary_display = sysfb_primary_display);
    __pi_id_aa64pfr0_override = id_aa64pfr0_override;
    __pi_id_aa64pfr1_override = id_aa64pfr1_override;
    __pi_id_aa64isar1_override = id_aa64isar1_override;
    __pi_id_aa64isar2_override = id_aa64isar2_override;
    __pi_arm64_sw_feature_override = arm64_sw_feature_override;
    __pi_arm64_use_ng_mappings = arm64_use_ng_mappings;
    __pi___bss_start = __bss_start;
    __pi__text = _text;
    __pi__stext = _stext;
    __pi__etext = _etext;
    __pi___start_rodata = __start_rodata;
    __pi___inittext_begin = __inittext_begin;
    __pi___inittext_end = __inittext_end;
    __pi___initdata_begin = __initdata_begin;
    __pi___initdata_end = __initdata_end;
    __pi__data = _data;
    __pi__end = _end;
    __pi_swapper_pg_dir = swapper_pg_dir;

    /DISCARD/ : {
        *(.comment)
        *(.gnu*)
        *(.note*)
        *(.eh_frame*)
        *(.swift_modhash)
    }
}

__bss_size = (__bss_end - __bss_start) >> 3;

ASSERT(swapper_pg_dir - reserved_pg_dir == 4096,
       "RESERVED_SWAPPER_OFFSET is wrong!")
ASSERT(swapper_pg_dir - tramp_pg_dir == 8192,
       "TRAMP_SWAPPER_OFFSET is wrong!")
ASSERT(nemo_tramp_vectors == __entry_tramp_text_start,
       "this_cpu_vector would not name nemoOS's trampoline")
ASSERT(__entry_tramp_text_end - __entry_tramp_text_start <= 3 * 4096,
       "Entry trampoline text too big")
