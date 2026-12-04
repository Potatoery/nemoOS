/* SPDX-License-Identifier: GPL-2.0 */
// The variants of nemoOS's exception vectors that Linux's Spectre-BHB and KPTI
// mitigations select. Linux picks them per CPU -- spectre_bhb_enable_mitigation
// (whether or not mitigations=off) and the KPTI capability -- and nemoOS
// installs its own in their place. The sequences are Linux's, assembled with
// its headers and linked into vmlinux.o by scripts/kernel/cps_lto_ld.sh, so its
// alternatives patch the loop count and the firmware conduit here as in entry.S.
#include <linux/arm-smccc.h>
#include <linux/linkage.h>
#include <asm/alternative.h>
#include <asm/asm-offsets.h>
#include <asm/assembler.h>
#include <asm/memory.h>
#include <asm/mmu.h>
#include <asm/sysreg.h>
#include <asm/thread_info.h>

#ifndef CONFIG_MITIGATE_SPECTRE_BRANCH_HISTORY
#error "nemoOS's vectors follow Linux's BHB slots, which this configuration lacks"
#endif
#ifndef CONFIG_UNMAP_KERNEL_AT_EL0
#error "nemoOS's trampoline follows Linux's KPTI slots, which this configuration lacks"
#endif

#define NEMO_BHB_LOOP	0
#define NEMO_BHB_FW	1
#define NEMO_BHB_INSN	2
#define NEMO_BHB_NONE	3

// The BHB sequence of a slot. The loop takes x30, which the caller has saved.
	.macro	nemo_bhb_sequence, bhb
	.if	\bhb == NEMO_BHB_LOOP
	__mitigate_spectre_bhb_loop	x30
	.elseif	\bhb == NEMO_BHB_INSN
	clearbhb
	isb
	.elseif	\bhb == NEMO_BHB_FW
	__mitigate_spectre_bhb_fw
	.endif
	.endm

// Without KPTI. From a lower EL, the slot's sequence runs before the first
// indirect branch, as in tramp_ventry; every entry then continues at the same
// entry of nemoOS's own table. x30 is kept on the stack the entry is taken on,
// which nemoOS's own entry pushes to next.
	.macro	nemo_bhb_ventry, n, bhb
	.align	7
	.if	\n >= 8
	.if	\bhb == NEMO_BHB_LOOP
	str	x30, [sp, #-16]!
	nemo_bhb_sequence	\bhb
	ldr	x30, [sp], #16
	.else
	nemo_bhb_sequence	\bhb
	.endif
	.endif
	b	exception_vector_table + (\n * 0x80)
	.endm

// A 2 KB table, in the order of enum arm64_bp_harden_el1_vectors.
	.macro	nemo_bhb_table, bhb
.Lnemo_bhb_start\@:
	.irp	n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
	nemo_bhb_ventry	\n, \bhb
	.endr
	.org	.Lnemo_bhb_start\@ + SZ_2K
	.endm

	.pushsection ".text", "ax"
	.align	11
SYM_CODE_START(nemo_bhb_vectors)
	nemo_bhb_table	NEMO_BHB_LOOP
	nemo_bhb_table	NEMO_BHB_FW
	nemo_bhb_table	NEMO_BHB_INSN
SYM_CODE_END(nemo_bhb_vectors)
	.popsection

// entry.S's tramp_map_kernel and tramp_unmap_kernel, which are local to it:
// TTBR1 moves between tramp_pg_dir (user ASID) and swapper_pg_dir.
	.macro	nemo_tramp_map_kernel, tmp
	mrs	\tmp, ttbr1_el1
	add	\tmp, \tmp, #TRAMP_SWAPPER_OFFSET
	bic	\tmp, \tmp, #USER_ASID_FLAG
	msr	ttbr1_el1, \tmp
#ifdef CONFIG_QCOM_FALKOR_ERRATUM_1003
alternative_if ARM64_WORKAROUND_QCOM_FALKOR_E1003
	movk	\tmp, #:abs_g2_nc:(TRAMP_VALIAS >> 12)
	movk	\tmp, #:abs_g1_nc:(TRAMP_VALIAS >> 12)
	movk	\tmp, #:abs_g0_nc:((TRAMP_VALIAS & ~(SZ_2M - 1)) >> 12)
	isb
	tlbi	vae1, \tmp
	dsb	nsh
alternative_else_nop_endif
#endif
	.endm

	.macro	nemo_tramp_unmap_kernel, tmp
	mrs	\tmp, ttbr1_el1
	sub	\tmp, \tmp, #TRAMP_SWAPPER_OFFSET
	orr	\tmp, \tmp, #USER_ASID_FLAG
	msr	ttbr1_el1, \tmp
	.endm

// With KPTI, from a lower EL: the trampoline is all EL0 can reach. As in
// tramp_ventry, x30 waits in TPIDRRO_EL0, the slot's sequence runs, a dummy
// return-stack entry is pushed, and the kernel is mapped; then nemoOS's own
// vectors are installed and the entry continues through its stub, which takes
// x30 back. The constants are read from this page, which both tables map.
	.macro	nemo_tramp_ventry, n, bhb
	.align	7
	msr	tpidrro_el0, x30
	.if	\bhb != NEMO_BHB_FW
	nemo_bhb_sequence	\bhb
	.endif
	bl	2f
	b	.
2:
	nemo_tramp_map_kernel	x30
	.if	\bhb == NEMO_BHB_FW
	nemo_bhb_sequence	\bhb
	.endif
	ldr	x30, .Lnemo_tramp_vbar
	msr	vbar_el1, x30
	isb
	ldr	x30, .Lnemo_tramp_stub_\n
	ret
	.endm

// A 2 KB trampoline table: nothing at EL1, where the kernel is not mapped.
	.macro	nemo_tramp_table, bhb
.Lnemo_tramp_start\@:
	.space	0x400
	.irp	n, 8,9,10,11,12,13,14,15
	nemo_tramp_ventry	\n, \bhb
	.endr
	.org	.Lnemo_tramp_start\@ + SZ_2K
	.endm

// The trampoline, which linker.ld places first in the range Linux maps at
// TRAMP_VALIAS (__entry_tramp_text_start), so that this_cpu_vector --
// TRAMP_VALIAS plus 2 KB per slot -- names nemoOS's table for the slot.
	.pushsection ".nemo.tramp.text", "ax"
	.align	11
SYM_CODE_START(nemo_tramp_vectors)
	nemo_tramp_table	NEMO_BHB_LOOP
	nemo_tramp_table	NEMO_BHB_FW
	nemo_tramp_table	NEMO_BHB_INSN
	nemo_tramp_table	NEMO_BHB_NONE
SYM_CODE_END(nemo_tramp_vectors)

// The return to EL0 (boot.S): x29 is in FAR_EL1, the rest are the user's.
SYM_CODE_START(nemo_tramp_exit)
	nemo_tramp_unmap_kernel	x29
	mrs	x29, far_el1
	eret
	sb
SYM_CODE_END(nemo_tramp_exit)

	.align	3
.Lnemo_tramp_vbar:
	.quad	exception_vector_table
	.irp	n, 8,9,10,11,12,13,14,15
.Lnemo_tramp_stub_\n:
	.quad	nemo_tramp_stub_\n
	.endr
	.popsection

// The stubs: x30 back from TPIDRRO_EL0, which EL0 sees as zero, as
// kernel_ventry leaves it, then nemoOS's own entry.
	.pushsection ".text", "ax"
	.irp	n, 8,9,10,11,12,13,14,15
SYM_CODE_START_LOCAL(nemo_tramp_stub_\n)
	mrs	x30, tpidrro_el0
	msr	tpidrro_el0, xzr
	b	exception_vector_table + (\n * 0x80)
SYM_CODE_END(nemo_tramp_stub_\n)
	.endr
	.popsection

// Where boot.S branches to leave through the trampoline.
	.pushsection ".rodata", "a"
	.align	3
SYM_DATA_START(nemo_tramp_exit_alias)
	.quad	TRAMP_VALIAS + (nemo_tramp_exit - nemo_tramp_vectors)
SYM_DATA_END(nemo_tramp_exit_alias)
	.popsection

// kernel_entry's and kernel_exit's per-task work that entry.S does in macros
// local to it, for nemoOS's EL0 entry and return (src/Support/el0.c), as C
// functions of the task: void f(struct task_struct *). Each is Linux's macro
// with the task in x0, and clobbers x0-x3 only (an SMCCC 1.1 call's).
tsk	.req	x0

// apply_ssbd: the Spectre-v4 firmware call, on CPUs whose firmware is the
// means and for tasks that have not opted out (TIF_SSBD).
	.macro	nemo_apply_ssbd, state
alternative_cb	ARM64_ALWAYS_SYSTEM, spectre_v4_patch_fw_mitigation_enable
	b	.Lnemo_ssbd_skip\@		// Patched to NOP
alternative_cb_end
	ldr_this_cpu	x2, arm64_ssbd_callback_required, x3
	cbz	x2, .Lnemo_ssbd_skip\@
	ldr	x2, [tsk, #TSK_TI_FLAGS]
	tbnz	x2, #TIF_SSBD, .Lnemo_ssbd_skip\@
	mov	w0, #ARM_SMCCC_ARCH_WORKAROUND_2
	mov	w1, #\state
alternative_cb	ARM64_ALWAYS_SYSTEM, smccc_patch_fw_mitigation_conduit
	nop					// Patched to SMC/HVC #0
alternative_cb_end
.Lnemo_ssbd_skip\@:
	.endm

	.pushsection ".text", "ax"
SYM_FUNC_START(nemo_el0_entry_work)
#ifdef CONFIG_ARM64_MTE
	// check_mte_async_tcf: an asynchronous tag check fault EL0 caused
	// becomes TIF_MTE_ASYNC_FAULT, which Linux's exit work signals.
	.arch_extension lse
alternative_if_not ARM64_MTE
	b	1f
alternative_else_nop_endif
	ldr	x1, [tsk, #THREAD_SCTLR_USER]
	tbz	x1, #(SCTLR_EL1_TCF0_SHIFT + 1), 1f
	mrs_s	x1, SYS_TFSRE0_EL1
	tbz	x1, #SYS_TFSR_EL1_TF0_SHIFT, 1f
	mov	x1, #_TIF_MTE_ASYNC_FAULT
	add	x2, tsk, #TSK_TI_FLAGS
	stset	x1, [x2]
1:
#endif
	nemo_apply_ssbd	1
	ret
SYM_FUNC_END(nemo_el0_entry_work)

SYM_FUNC_START(nemo_el0_exit_work)
#ifdef CONFIG_ARM64_MTE
	// clear_mte_async_tcf: faults the kernel's uaccess caused are not EL0's.
alternative_if ARM64_MTE
	ldr	x1, [tsk, #THREAD_SCTLR_USER]
	tbz	x1, #(SCTLR_EL1_TCF0_SHIFT + 1), 1f
	dsb	ish
	msr_s	SYS_TFSRE0_EL1, xzr
1:
alternative_else_nop_endif
#endif
	nemo_apply_ssbd	0
	ret
SYM_FUNC_END(nemo_el0_exit_work)
	.popsection
	.unreq	tsk
