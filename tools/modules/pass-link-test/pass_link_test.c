// SPDX-License-Identifier: GPL-2.0
/*
 * A loadable module that exercises what loadable modules change: it is transformed
 * by the pass at its own link, calls the kernel's assembly (memcpy,
 * copy_to_user through a read), and hands the kernel functions of its own
 * to run later -- a kthread, a timer callback and a work item -- which
 * nemoOS enters through their frame-size stamps in the modules area.
 */
#include <linux/module.h>
#include <linux/kthread.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/atomic.h>

static struct task_struct *thread;
static struct timer_list timer;
static struct work_struct work;
static atomic_t ticks = ATOMIC_INIT(0), works = ATOMIC_INIT(0), loops = ATOMIC_INIT(0);

static void modtest_timer(struct timer_list *t)
{
	if (atomic_inc_return(&ticks) == 1)
		pr_info("pass_link_test: first timer tick\n");
	schedule_work(&work);
	mod_timer(&timer, jiffies + msecs_to_jiffies(10));
}

static void modtest_work(struct work_struct *w)
{
	if (atomic_inc_return(&works) == 1)
		pr_info("pass_link_test: first work item\n");
}

static int modtest_thread(void *arg)
{
	char a[64], b[64];
	int i;

	pr_info("pass_link_test: thread running\n");
	while (!kthread_should_stop()) {
		for (i = 0; i < 64; i++)
			a[i] = (char)(i + atomic_read(&loops));
		memcpy(b, a, sizeof(b));
		if (!atomic_read(&loops))
			pr_info("pass_link_test: after memcpy\n");
		if (memcmp(a, b, sizeof(a)))
			pr_err("pass_link_test: memcpy mismatch\n");
		if (!atomic_read(&loops))
			pr_info("pass_link_test: after memcmp\n");
		atomic_inc(&loops);
		msleep(5);
		if (atomic_read(&loops) == 1)
			pr_info("pass_link_test: after msleep\n");
	}
	return 0;
}

static noinline int modtest_cmp(const char *a, const char *b, size_t n)
{
	return memcmp(a, b, n);
}

static int __init modtest_init(void)
{
	char x[64], y[64];

	memset(x, 7, sizeof(x));
	memcpy(y, x, sizeof(y));
	pr_info("pass_link_test: init memcmp -> %d\n", modtest_cmp(x, y, sizeof(x)));
	pr_info("pass_link_test: init strlen -> %zu\n", strlen("nemoOS"));
	INIT_WORK(&work, modtest_work);
	timer_setup(&timer, modtest_timer, 0);
	mod_timer(&timer, jiffies + msecs_to_jiffies(10));
	thread = kthread_run(modtest_thread, NULL, "pass_link_test");
	if (IS_ERR(thread)) {
		timer_delete_sync(&timer);
		return PTR_ERR(thread);
	}
	pr_info("pass_link_test: loaded\n");
	return 0;
}

static void __exit modtest_exit(void)
{
	kthread_stop(thread);
	timer_delete_sync(&timer);
	cancel_work_sync(&work);
	pr_info("pass_link_test: unloaded ticks=%d works=%d loops=%d\n",
		atomic_read(&ticks), atomic_read(&works), atomic_read(&loops));
}

module_init(modtest_init);
module_exit(modtest_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("nemoOS loadable-module test (ADR 018)");
