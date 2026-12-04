// SPDX-License-Identifier: GPL-2.0
// nemoOS's switch (src/Support/support.c, the run-queue operations) replaces
// context_switch, and with it what prepare_task_switch and
// finish_task_switch run. Those are inlines of Linux's headers, so this file
// is compiled with the kernel's own flags and headers and linked into
// vmlinux.o by scripts/kernel/cps_lto_ld.sh: the pass transforms it with the kernel,
// and Support calls it as it calls any Linux function.
#include <linux/version.h>
#include <linux/perf_event.h>
#include <linux/rseq.h>
#include <linux/blkdev.h>
#include <linux/hw_breakpoint.h>
#include <asm/arch_timer.h>
#include <asm/cpufeature.h>
#include <asm/gcs.h>
#include <asm/mte.h>
#include <asm/spectre.h>
#include "kernel/sched/sched.h"

// arm64's __switch_to helpers that process.c keeps static, as it writes
// them, with `prev` where it reads `current`: nemoOS installs a task on a
// core apart from running Linux as it, so current here may be either.

static void nemo_ssbs_thread_switch(struct task_struct *next)
{
	if (unlikely(next->flags & PF_KTHREAD))
		return;
	if (alternative_has_cap_unlikely(ARM64_SSBS))
		return;
	spectre_v4_enable_task_mitigation(next);
}

static void nemo_update_cntkctl_el1(struct task_struct *next)
{
	struct thread_info *ti = task_thread_info(next);

	if (test_ti_thread_flag(ti, TIF_TSC_SIGSEGV) ||
	    has_erratum_handler(read_cntvct_el0) ||
	    (IS_ENABLED(CONFIG_ARM64_ERRATUM_1418040) &&
	     this_cpu_has_cap(ARM64_WORKAROUND_1418040) &&
	     is_compat_thread(ti)))
		sysreg_clear_set(cntkctl_el1, ARCH_TIMER_USR_VCT_ACCESS_EN, 0);
	else
		sysreg_clear_set(cntkctl_el1, 0, ARCH_TIMER_USR_VCT_ACCESS_EN);
}

static void nemo_cntkctl_thread_switch(struct task_struct *prev,
				       struct task_struct *next)
{
	if ((read_ti_thread_flags(task_thread_info(prev)) &
	     (_TIF_32BIT | _TIF_TSC_SIGSEGV)) !=
	    (read_ti_thread_flags(task_thread_info(next)) &
	     (_TIF_32BIT | _TIF_TSC_SIGSEGV)))
		nemo_update_cntkctl_el1(next);
}

static void nemo_permission_overlay_switch(struct task_struct *prev,
					   struct task_struct *next)
{
	if (!system_supports_poe())
		return;
	prev->thread.por_el0 = read_sysreg_s(SYS_POR_EL0);
	if (prev->thread.por_el0 != next->thread.por_el0)
		write_sysreg_s(next->thread.por_el0, SYS_POR_EL0);
}

static void nemo_gcs_thread_switch(struct task_struct *prev,
				   struct task_struct *next)
{
#ifdef CONFIG_ARM64_GCS
	if (!system_supports_gcs())
		return;
	prev->thread.gcspr_el0 = read_sysreg_s(SYS_GCSPR_EL0);
	write_sysreg_s(next->thread.gcspr_el0, SYS_GCSPR_EL0);
	if (prev->thread.gcs_el0_mode != next->thread.gcs_el0_mode)
		gcs_set_el0_mode(next);
	if (task_gcs_el0_enabled(prev) || task_gcs_el0_enabled(next))
		gcsb_dsync();
#endif
}

void nemo_switch_hooks(struct rq *rq, struct task_struct *prev,
		       struct task_struct *next);

// The hooks of a switch from prev to next, under rq's lock with interrupts
// masked: prepare_task_switch's, __switch_to's but the FP/SIMD state (which
// nemoOS saves where a task leaves its core) and the register switch, and
// finish_task_switch's. What is per CPU follows only a switch made on rq's
// own CPU. The membarrier state is synced from next's mm whatever ran
// before: nemoOS keeps no active_mm to compare. Linux clears the block
// plug's time for current after the switch; here next is not current yet.
// After 6.18 rseq is told of the switch-in, after the mm CID switch whose
// TIF flag it reads, rather than of the switch-out.
void nemo_switch_hooks(struct rq *rq, struct task_struct *prev,
		       struct task_struct *next)
{
	bool here = cpu_of(rq) == raw_smp_processor_id();

	if (here)
		perf_event_task_sched_out(prev, next);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)
	rseq_preempt(prev);
#endif
	if (next->mm)
		membarrier_switch_mm(rq, NULL, next->mm);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)
	if (here)
		switch_mm_cid(rq, prev, next);
#else
	if (here)
		mm_cid_switch_to(prev, next);
	rseq_sched_switch_event(next);
#endif
	if (here) {
		if (!is_compat_thread(task_thread_info(next)))
			write_sysreg(0, tpidrro_el0);
		hw_breakpoint_thread_switch(next);
		nemo_ssbs_thread_switch(next);
		nemo_cntkctl_thread_switch(prev, next);
		nemo_permission_overlay_switch(prev, next);
		nemo_gcs_thread_switch(prev, next);
		dsb(ish);
		mte_thread_switch(next);
		if (prev->thread.sctlr_user != next->thread.sctlr_user)
			update_sctlr_el1(next->thread.sctlr_user);
		perf_event_task_sched_in(prev, next);
	}
	if (unlikely(next->flags & PF_BLOCK_TS)) {
		next->plug->cur_ktime = 0;
		next->flags &= ~PF_BLOCK_TS;
	}
}
