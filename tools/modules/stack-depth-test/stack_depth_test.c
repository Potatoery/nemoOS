// SPDX-License-Identifier: GPL-2.0
/*
 * Recurses `depth` calls deep inside the kernel, in the context of the task that
 * loads the module, and checks the sum it gets back against the closed form. A
 * kernel with a fixed-size stack per task has no room for more than a few
 * hundred of these frames; one whose call chain is not bound to a stack should
 * return the right sum at any depth the memory allows.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/compiler.h>

static unsigned long depth;
module_param(depth, ulong, 0444);
MODULE_PARM_DESC(depth, "number of nested calls");

/*
 * The volatile array keeps n alive across the call and gives the frame a real
 * size, so the compiler can neither turn the recursion into a loop nor shrink
 * the frame to registers.
 */
static noinline unsigned long stacktest_sum(unsigned long n)
{
	volatile unsigned long pad[8];

	pad[0] = n;
	pad[7] = n;
	if (!n)
		return 0;
	return stacktest_sum(n - 1) + pad[0];
}

static int __init stacktest_init(void)
{
	unsigned long got, want = depth * (depth + 1) / 2;

	pr_info("stack_depth_test: depth=%lu start\n", depth);
	got = stacktest_sum(depth);
	pr_info("stack_depth_test: depth=%lu sum=%lu %s\n", depth, got,
		got == want ? "OK" : "MISMATCH");
	return 0;
}

static void __exit stacktest_exit(void)
{
}

module_init(stacktest_init);
module_exit(stacktest_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("nemoOS kernel call-depth test");
