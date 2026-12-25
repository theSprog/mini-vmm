// SPDX-License-Identifier: GPL-2.0
/* 按 mode= 参数故意制造一种内核报告，guest-runner 的验收用它。模块加载都成功返回，
 * 这样“命令成功但内核打了报告”这条路径测得到
 */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>

static char *mode = "none";
module_param(mode, charp, 0);

static DEFINE_MUTEX(first);
static DEFINE_MUTEX(second);

/* 需要 KASAN 才会被发现；越界写落在 kmalloc 的红区里 */
static void overflow(void)
{
	char *p = kmalloc(8, GFP_KERNEL);

	if (!p)
		return;
	OPTIMIZER_HIDE_VAR(p);
	p[8] = 1;
	kfree(p);
}

/* 需要 lockdep 才会被发现：两把锁的顺序前后相反，单线程不会真的死锁 */
static void inversion(void)
{
	mutex_lock(&first);
	mutex_lock(&second);
	mutex_unlock(&second);
	mutex_unlock(&first);
	mutex_lock(&second);
	mutex_lock(&first);
	mutex_unlock(&first);
	mutex_unlock(&second);
}

static int __init bugmod_init(void)
{
	if (!strcmp(mode, "warn"))
		WARN(1, "guest-runner test warning\n");
	else if (!strcmp(mode, "kasan"))
		overflow();
	else if (!strcmp(mode, "lockdep"))
		inversion();
	return 0;
}

static void __exit bugmod_exit(void)
{
}

module_init(bugmod_init);
module_exit(bugmod_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("deliberate kernel reports for the guest-runner tests");
