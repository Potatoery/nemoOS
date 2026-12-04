// SPDX-License-Identifier: GPL-2.0
/*
 * Offsets into Linux structures that the nemoOS boundary reads or writes,
 * taken from the kernel's own headers and configuration -- the same way
 * arch/arm64/kernel/asm-offsets.c produces the ones the assembly uses.
 * scripts/kernel/gen_linux_offsets.sh compiles this with the kernel's flags and
 * writes include/generated/nemo_linux_offsets.h. Nothing here is measured
 * by hand, so a config or version change cannot silently move a field.
 */
#include <linux/kbuild.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/mm_types.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/thread_info.h>
#include <asm/fpsimd.h>
#include <asm/sysreg.h>
#include <asm/pgtable.h>
#include <asm/stacktrace/frame.h>
#include <linux/cgroup.h>
#include <linux/irq-entry-common.h>
#include <linux/version.h>
/* struct rq is private to the scheduler, which nemoOS replaces.
 * Found through the source tree being built (gen_linux_offsets.sh). */
#include "kernel/sched/sched.h"

int main(void)
{
	/* task_struct */
	OFFSET(NEMO_TASK_STATE_OFFSET,           task_struct, __state);
	OFFSET(NEMO_TASK_FLAGS_OFFSET,           task_struct, flags);
	OFFSET(NEMO_TASK_STACK_OFFSET,           task_struct, stack);
	OFFSET(NEMO_TASK_MM_OFFSET,              task_struct, mm);
	OFFSET(NEMO_TASK_ACTIVE_MM_OFFSET,       task_struct, active_mm);
	OFFSET(NEMO_TASK_PID_OFFSET,             task_struct, pid);
	OFFSET(NEMO_TASK_COMM_OFFSET,            task_struct, comm);
	OFFSET(NEMO_TASK_PENDING_SIGNAL_OFFSET,  task_struct, pending.signal);
	OFFSET(NEMO_TASK_SIGNAL_OFFSET,          task_struct, signal);
	OFFSET(NEMO_TASK_USER_TLS_OFFSET,        task_struct, thread.uw.tp_value);
	OFFSET(NEMO_TASK_FPSIMD_OFFSET,          task_struct, thread.uw.fpsimd_state);
	OFFSET(NEMO_TASK_CPU_CONTEXT_OFFSET,     task_struct, thread.cpu_context);
	OFFSET(NEMO_CPU_CONTEXT_X19_OFFSET,      cpu_context, x19);
	OFFSET(NEMO_CPU_CONTEXT_X20_OFFSET,      cpu_context, x20);
	OFFSET(NEMO_CPU_CONTEXT_X21_OFFSET,      cpu_context, x21);
	OFFSET(NEMO_CPU_CONTEXT_X22_OFFSET,      cpu_context, x22);
	OFFSET(NEMO_CPU_CONTEXT_X23_OFFSET,      cpu_context, x23);
	OFFSET(NEMO_CPU_CONTEXT_X24_OFFSET,      cpu_context, x24);
	DEFINE(NEMO_TICK_NSEC,                   TICK_NSEC);
	DEFINE(NEMO_TASK_PT_REGS_OFFSET,         THREAD_SIZE - sizeof(struct pt_regs));
	DEFINE(NEMO_PT_REGS_SIZE,                sizeof(struct pt_regs));
	DEFINE(NEMO_THREAD_SIZE,                 THREAD_SIZE);
	/* the bound of a CPU's number, which sizes nemoOS's table of cores */
	DEFINE(NEMO_NR_CPUS,                     NR_CPUS);
	/* whether preempt_disable counts (a preemptible kernel, 7.x on arm64) */
	DEFINE(NEMO_PREEMPT_COUNT,               IS_ENABLED(CONFIG_PREEMPT_COUNT));
	OFFSET(NEMO_TASK_SET_CHILD_TID_OFFSET,   task_struct, set_child_tid);
	OFFSET(NEMO_TASK_TI_FLAGS_OFFSET,        task_struct, thread_info.flags);
	OFFSET(NEMO_TASK_TI_PREEMPT_OFFSET,      task_struct, thread_info.preempt_count);
	OFFSET(NEMO_TASK_TI_NEED_RESCHED_OFFSET, task_struct, thread_info.preempt.need_resched);
	DEFINE(NEMO_TIF_FOREIGN_FPSTATE,         TIF_FOREIGN_FPSTATE);
	DEFINE(NEMO_TIF_NEED_RESCHED,            TIF_NEED_RESCHED);
	/* set by resched_curr_lazy (PREEMPT_LAZY); cleared with TIF_NEED_RESCHED */
	DEFINE(NEMO_TIF_NEED_RESCHED_LAZY,       TIF_NEED_RESCHED_LAZY);
	DEFINE(NEMO_TASK_DEAD,                   TASK_DEAD);
	DEFINE(NEMO_PF_NOFREEZE,                 PF_NOFREEZE);
	/* signal_pending_state, which __schedule checks before blocking */
	DEFINE(NEMO_TIF_SIGPENDING,              TIF_SIGPENDING);
	DEFINE(NEMO_TIF_SINGLESTEP,              TIF_SINGLESTEP);
	DEFINE(NEMO_MDSCR_EL1_SS,                MDSCR_EL1_SS);
	/* the alternative kernel_entry sets PSTATE.DIT under */
	DEFINE(NEMO_ARM64_HAS_DIT,               ARM64_HAS_DIT);
	/* the alternative kernel_exit leaves through the KPTI trampoline under */
	DEFINE(NEMO_ARM64_UNMAP_KERNEL_AT_EL0,   ARM64_UNMAP_KERNEL_AT_EL0);
	/* the alternative the per-CPU offset is in TPIDR_EL2 under */
	DEFINE(NEMO_ARM64_HAS_VIRT_HOST_EXTN,    ARM64_HAS_VIRT_HOST_EXTN);
	/* the UART alias block (boot.S): PROT_DEVICE_nGnRE as a block. PTE_WRITE
	 * is part of the permission index where FEAT_S1PIE is in use; nG and
	 * shareability are decided at run time and left out. */
	DEFINE(NEMO_PROT_SECT_DEVICE_NGNRE,      PMD_TYPE_SECT | PMD_SECT_AF |
						 PTE_PXN | PTE_UXN | PTE_WRITE |
						 PTE_ATTRINDX(MT_DEVICE_nGnRE));
	OFFSET(NEMO_RQ_LOCK_OFFSET,              rq, __lock);
	DEFINE(NEMO_RAW_SPINLOCK_SIZE,           sizeof(raw_spinlock_t));
	DEFINE(NEMO_EXIT_TO_USER_MODE_WORK,      EXIT_TO_USER_MODE_WORK);
	DEFINE(NEMO_TASK_INTERRUPTIBLE,          TASK_INTERRUPTIBLE);
	DEFINE(NEMO_TASK_WAKEKILL,               TASK_WAKEKILL);
	DEFINE(NEMO_SIGKILL,                     SIGKILL);
	OFFSET(NEMO_TASK_PENDING_SIGNAL_OFFSET,  task_struct, pending.signal);
	/* where the scheduler may run a task */
	OFFSET(NEMO_TASK_CPUS_PTR_OFFSET,        task_struct, cpus_ptr);
	OFFSET(NEMO_TASK_CPUS_MASK_OFFSET,       task_struct, cpus_mask);
	DEFINE(NEMO_CPU_BIT_BITMAP_ROW_BYTES,    sizeof(cpu_bit_bitmap[0]));
	OFFSET(NEMO_TASK_TI_CPU_OFFSET,          task_struct, thread_info.cpu);
	OFFSET(NEMO_TASK_ON_CPU_OFFSET,          task_struct, on_cpu);
	DEFINE(NEMO_PF_IDLE,                     PF_IDLE);
	/* is_cpu_allowed, for a CPU going down or coming up */
	DEFINE(NEMO_PF_KTHREAD,                  PF_KTHREAD);
	OFFSET(NEMO_TASK_NR_CPUS_ALLOWED_OFFSET,  task_struct, nr_cpus_allowed);
	OFFSET(NEMO_TASK_MIGRATION_DISABLED_OFFSET, task_struct, migration_disabled);
	/* the running task, as context_switch keeps it */
	OFFSET(NEMO_RQ_CURR_OFFSET,              rq, curr);
	OFFSET(NEMO_RQ_DONOR_OFFSET,             rq, donor);
	OFFSET(NEMO_RQ_IDLE_OFFSET,              rq, idle);
	/* the run queue as __schedule and try_to_wake_up leave it */
	OFFSET(NEMO_TASK_ON_RQ_OFFSET,           task_struct, on_rq);
	OFFSET(NEMO_TASK_SCHED_CLASS_OFFSET,     task_struct, sched_class);
	OFFSET(NEMO_RQ_BALANCE_CALLBACK_OFFSET,  rq, balance_callback);
	OFFSET(NEMO_SCHED_CLASS_PUT_PREV_OFFSET, sched_class, put_prev_task);
	OFFSET(NEMO_SCHED_CLASS_SET_NEXT_OFFSET, sched_class, set_next_task);
	/* the event loop schedules; Linux accounts the running task */
	OFFSET(NEMO_SCHED_CLASS_UPDATE_CURR_OFFSET, sched_class, update_curr);
	OFFSET(NEMO_RQ_NR_RUNNING_OFFSET,        rq, nr_running);
	OFFSET(NEMO_RQ_NR_SWITCHES_OFFSET,       rq, nr_switches);
	/* __schedule's switch_count: a switch away, voluntary or not */
	OFFSET(NEMO_TASK_NVCSW_OFFSET,           task_struct, nvcsw);
	OFFSET(NEMO_TASK_NIVCSW_OFFSET,          task_struct, nivcsw);
	/* the event loop's fair order, from Linux's own accounting */
	OFFSET(NEMO_TASK_PRIO_OFFSET,            task_struct, prio);
	OFFSET(NEMO_TASK_SE_VRUNTIME_OFFSET,     task_struct, se.vruntime);
	/* group scheduling: the event loop's queue tree */
	OFFSET(NEMO_TASK_SE_SUM_EXEC_OFFSET,     task_struct, se.sum_exec_runtime);
	OFFSET(NEMO_TASK_TASK_GROUP_OFFSET,      task_struct, sched_task_group);
	OFFSET(NEMO_TG_PARENT_OFFSET,            task_group, parent);
	OFFSET(NEMO_TG_SHARES_OFFSET,            task_group, shares);
	/* CFS bandwidth: whether Linux has a task's cfs_rq throttled */
	OFFSET(NEMO_TASK_SE_CFS_RQ_OFFSET,       task_struct, se.cfs_rq);
	OFFSET(NEMO_CFS_RQ_THROTTLE_COUNT_OFFSET, cfs_rq, throttle_count);
	DEFINE(NEMO_PF_EXITING,                  PF_EXITING);
#ifdef CONFIG_PSI
	/* pressure stall information, kept at the event loop's switch */
	OFFSET(NEMO_TASK_PSI_FLAGS_OFFSET,       task_struct, psi_flags);
	OFFSET(NEMO_TASK_SCHED_THROTTLE_WORK_OFFSET, task_struct, sched_throttle_work);
	DEFINE(NEMO_TSK_IOWAIT,                  TSK_IOWAIT);
	DEFINE(NEMO_TSK_MEMSTALL,                TSK_MEMSTALL);
	DEFINE(NEMO_TSK_RUNNING,                 TSK_RUNNING);
	DEFINE(NEMO_TSK_MEMSTALL_RUNNING,        TSK_MEMSTALL_RUNNING);
#endif
	/* where Linux asks a task's next placement to be */
	OFFSET(NEMO_TASK_WAKE_CPU_OFFSET,        task_struct, wake_cpu);
	/* loadable modules' text: where a handler may carry the pass's stamp */
	DEFINE(NEMO_MODULES_VADDR,               MODULES_VADDR);
	DEFINE(NEMO_MODULES_END,                 MODULES_END);
	OFFSET(NEMO_TASK_SE_OFFSET,              task_struct, se);
	OFFSET(NEMO_SE_PARENT_OFFSET,            sched_entity, parent);
	OFFSET(NEMO_SE_CFS_RQ_OFFSET,            sched_entity, cfs_rq);
	OFFSET(NEMO_CFS_RQ_RUNTIME_ENABLED_OFFSET, cfs_rq, runtime_enabled);
	OFFSET(NEMO_CFS_RQ_RUNTIME_REMAINING_OFFSET, cfs_rq, runtime_remaining);
	/* a wake-up's preemption test, as EEVDF's slice protection */
	OFFSET(NEMO_TASK_SE_DEADLINE_OFFSET,     task_struct, se.deadline);
	OFFSET(NEMO_TASK_SE_WEIGHT_OFFSET,       task_struct, se.load.weight);
	DEFINE(NEMO_MAX_RT_PRIO,                 MAX_RT_PRIO);
	/* the switch's accounting for a fair task, in Support */
	OFFSET(NEMO_SE_EXEC_START_OFFSET,        sched_entity, exec_start);
	OFFSET(NEMO_SE_SUM_EXEC_OFFSET,          sched_entity, sum_exec_runtime);
	OFFSET(NEMO_SE_PREV_SUM_EXEC_OFFSET,     sched_entity, prev_sum_exec_runtime);
	OFFSET(NEMO_SE_VRUNTIME_OFFSET,          sched_entity, vruntime);
	OFFSET(NEMO_SE_DEADLINE_OFFSET,          sched_entity, deadline);
	OFFSET(NEMO_SE_VPROT_OFFSET,             sched_entity, vprot);
	OFFSET(NEMO_SE_SLICE_OFFSET,             sched_entity, slice);
	OFFSET(NEMO_SE_CUSTOM_SLICE_OFFSET,      sched_entity, custom_slice);
	OFFSET(NEMO_SE_ON_RQ_OFFSET,             sched_entity, on_rq);
	OFFSET(NEMO_SE_LOAD_WEIGHT_OFFSET,       sched_entity, load.weight);
	DEFINE(NEMO_NICE_0_LOAD_VALUE,           NICE_0_LOAD);
	OFFSET(NEMO_RQ_CLOCK_TASK_OFFSET,        rq, clock_task);
	OFFSET(NEMO_RQ_CFS_OFFSET,               rq, cfs);
	OFFSET(NEMO_CFS_RQ_CURR_OFFSET,          cfs_rq, curr);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	OFFSET(NEMO_CFS_RQ_H_CURR_OFFSET,        cfs_rq, h_curr);
#endif
	OFFSET(NEMO_CFS_RQ_NEXT_OFFSET,          cfs_rq, next);
	OFFSET(NEMO_CFS_RQ_NR_QUEUED_OFFSET,     cfs_rq, nr_queued);
	OFFSET(NEMO_CFS_RQ_SUM_WEIGHT_OFFSET,    cfs_rq, sum_weight);
	OFFSET(NEMO_RQ_FAIR_SERVER_OFFSET,       rq, fair_server);
	/* the word of sched_dl_entity's flag bits, which follow flags */
	DEFINE(NEMO_DL_BITS_OFFSET,              offsetof(struct sched_dl_entity, flags) + sizeof(unsigned int));
	OFFSET(NEMO_TASK_SIGNAL_OFFSET,          task_struct, signal);
	OFFSET(NEMO_SIGNAL_TIMERS_ACTIVE_OFFSET, signal_struct, posix_cputimers.timers_active);
	OFFSET(NEMO_SIGNAL_CPUTIMER_EXEC_OFFSET, signal_struct, cputimer.cputime_atomic.sum_exec_runtime);
	OFFSET(NEMO_TASK_SIGHAND_OFFSET,         task_struct, sighand);
	OFFSET(NEMO_TASK_CGROUPS_OFFSET,         task_struct, cgroups);
	OFFSET(NEMO_CSS_SET_DFL_CGRP_OFFSET,     css_set, dfl_cgrp);
	DEFINE(NEMO_CSS_SET_CPUACCT_OFFSET,      offsetof(struct css_set, subsys) + cpuacct_cgrp_id * sizeof(void *));
	OFFSET(NEMO_CGROUP_SELF_PARENT_OFFSET,   cgroup, self.parent);
	OFFSET(NEMO_CSS_PARENT_OFFSET,           cgroup_subsys_state, parent);
	/* struct cpuacct (kernel/sched/cpuacct.c) is its css, then cpuusage */
	DEFINE(NEMO_CPUACCT_CPUUSAGE_OFFSET,     sizeof(struct cgroup_subsys_state));
	DEFINE(NEMO_TASK_ON_RQ_QUEUED,           TASK_ON_RQ_QUEUED);
	DEFINE(NEMO_TASK_ON_RQ_MIGRATING,        TASK_ON_RQ_MIGRATING);
	DEFINE(NEMO_DEQUEUE_SLEEP,               DEQUEUE_SLEEP);
	DEFINE(NEMO_DEQUEUE_NOCLOCK,             DEQUEUE_NOCLOCK);
	DEFINE(NEMO_DEQUEUE_SPECIAL,             DEQUEUE_SPECIAL);
	DEFINE(NEMO_ENQUEUE_WAKEUP,              ENQUEUE_WAKEUP);
	DEFINE(NEMO_ENQUEUE_NOCLOCK,             ENQUEUE_NOCLOCK);
	DEFINE(NEMO_ENQUEUE_MIGRATED,            ENQUEUE_MIGRATED);
	DEFINE(NEMO_ENQUEUE_INITIAL,             ENQUEUE_INITIAL);
	/* user_fpsimd_state */
	OFFSET(NEMO_FPSIMD_VREGS_OFFSET,         user_fpsimd_state, vregs);
	OFFSET(NEMO_FPSIMD_FPSR_OFFSET,          user_fpsimd_state, fpsr);
	OFFSET(NEMO_FPSIMD_FPCR_OFFSET,          user_fpsimd_state, fpcr);
	/* pt_regs: the fields kernel_entry fills for an EL0 entry */
	OFFSET(NEMO_PT_REGS_PSTATE_OFFSET,       pt_regs, pstate);
	OFFSET(NEMO_PT_REGS_SYSCALLNO_OFFSET,    pt_regs, syscallno);
	OFFSET(NEMO_PT_REGS_STACKFRAME_OFFSET,   pt_regs, stackframe);
	OFFSET(NEMO_PT_REGS_STACKFRAME_TYPE_OFFSET, pt_regs, stackframe.type);
	DEFINE(NEMO_NO_SYSCALL,                  NO_SYSCALL);
	DEFINE(NEMO_FRAME_META_TYPE_FINAL,       FRAME_META_TYPE_FINAL);
	/* mm_struct */
	OFFSET(NEMO_MM_COUNT_OFFSET,             mm_struct, mm_count);
	return 0;
}
