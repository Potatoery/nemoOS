# Architecture Decision Records

Only architectural decisions live here: what was decided, why, what it costs,
and the measurements it rests on. Work logs and investigations do not; they are
in `docs/worklog.md` and in git history. A part that a later record replaced
says so and names the record. A record keeps its number, and a number is never
reused.

| ADR | Decision |
|---|---|
| [001](001-event-loop-kernel.md) | An event-loop kernel |
| [002](002-single-state-machine-cps.md) | (call protocol superseded by 015) Every function becomes one state machine on a TaskFrame |
| [003](003-universal-cps-transformation.md) | Universal CPS transformation, no exceptions |
| [004](004-trampoline-stackless-dispatch.md) | (superseded) Trampoline dispatch, no synchronous wrappers |
| [005](005-taskframe-abi.md) | (call protocol superseded by 015) The TaskFrame ABI and the verifier gate |
| [006](006-integration-surface-and-linux-patch-policy.md) | Where integration goes; zero changes to generic Linux C |
| [007](007-address-space-and-mm-handback.md) | Linux owns memory management; nemoOS moves into TTBR1 |
| [008](008-nemoos-linux-boundary.md) | nemoOS brings in only what it replaces |
| [009](009-each-core-is-a-linux-cpu.md) | Each core is a Linux CPU |
| [010](010-image-in-ttbr1.md) | The image runs where Linux's kernel runs |
| [011](011-per-core-frame-cache.md) | Frames are cached per core |
| [012](012-task-stack-holds-what-linux-reads.md) | (superseded) A task's kernel stack holds only what Linux reads of it |
| [013](013-switch-path-scheduler-work.md) | How much of Linux's scheduler a switch runs |
| [014](014-chain-frame-arena.md) | (superseded) Frames from a per-chain arena, bumped in a register |
| [015](015-cps-call-convention-v3.md) | CPS calls in registers, frames on the task's stack |
| [016](016-el0-boundary.md) | The EL0 boundary keeps Linux's own state where Linux keeps it |
| [017](017-inline-uaccess-fault.md) | Waiting on an inline user-access fault is a CPS call |
| [018](018-loadable-modules.md) | Loadable modules are transformed at their own link |
| [019](019-inline-before-transformation.md) | Linux is inlined before it is transformed |
| [020](020-current-from-sp-el0.md) | `current` is read from sp_el0, as Linux reads it |
| [021](021-result-in-a-register.md) | A return's result is passed in a register only |
| [022](022-fresh-entry-and-resumption.md) | (proposed) A fresh call and a resumption enter at different points |
| [023](023-spill-placement.md) | Fewer values through the frame: rematerialise, and place by frequency |
| [024](024-values-stay-in-registers-across-calls.md) | Values that cross a call stay in registers |
| [025](025-task-stack-as-large-as-its-frames.md) | A task's stack is as large as its frames |
| [026](026-event-loop-keeps-switch-accounting.md) | The event loop keeps the switch's accounting |
| [027](027-switch-hooks-from-a-linked-shim.md) | The replaced switch's Linux hooks run from a linked shim |
| [028](028-entry-mitigations-in-nemoos-vectors.md) | Linux's entry mitigations run in nemoOS's vectors |
| [029](029-core-state-is-per-cpu-memory.md) | A core's state is per-CPU memory, as many cores as Linux finds |
| [030](030-efi-boot.md) | (proposed) nemoOS boots as an EFI application, through Linux's own EFI stub |
| [031](031-installer-and-media.md) | (proposed) The installer is nemoOS booting a live system that installs a distribution |
| [032](032-idle-loop-waits-and-polls.md) | An idle core waits in wfi and polls before it waits |
| [033](033-cpu-cgroups-as-queue-tree.md) | CPU cgroups are the event loop's own queue tree |
| [034](034-pressure-stall-information.md) | The event loop keeps pressure stall information |
| [035](035-numa-placement.md) | NUMA balancing places a task where Linux asks for it |
| [036](036-cpu-hotplug-and-enable-methods.md) | A CPU goes down and comes up again; the two enable methods |
| [037](037-core-index-and-el2-boot.md) | A core's index is Linux's number for its CPU; a CPU that boots at EL2 |
| [038](038-values-kept-in-slots-measured-off.md) | Values kept in registers across calls: stage 1b, measured and left off |
| [039](039-chain-byte-budget.md) | A chain that outgrows its byte budget ends its own task |
