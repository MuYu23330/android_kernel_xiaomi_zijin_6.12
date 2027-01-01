// SPDX-License-Identifier: GPL-2.0-only
/* Vendor rq-stats ABI, driven by deferrable work instead of every CPU tick. */
#include <linux/cpu.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/workqueue.h>

static struct kobject *rq_dir;
static DEFINE_MUTEX(rq_writer);
static atomic64_t rq_start = ATOMIC64_INIT(0);
static unsigned long rq_period;

static void rq_expire(struct work_struct *work)
{
	sysfs_notify(rq_dir, NULL, "def_timer_ms");
	queue_delayed_work(system_unbound_wq, to_delayed_work(work), rq_period);
}
static DECLARE_DEFERRABLE_WORK(rq_timer, rq_expire);

static ssize_t def_timer_ms_show(struct kobject *kobj,
				 struct kobj_attribute *attr, char *buf)
{
	ktime_t start = atomic64_read(&rq_start);

	return sysfs_emit(buf, "%u\n", (u32)ktime_ms_delta(ktime_get(), start));
}

static ssize_t def_timer_ms_store(struct kobject *kobj,
				  struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned int ms;
	int ret = kstrtouint(buf, 0, &ms);

	if (ret)
		return ret;
	if (ms > INT_MAX)
		return -ERANGE;
	/* The worker never takes rq_writer. Drain self-requeues before rearming. */
	mutex_lock(&rq_writer);
	cancel_delayed_work_sync(&rq_timer);
	atomic64_set(&rq_start, ktime_get());
	rq_period = msecs_to_jiffies(ms);
	if (ms)
		queue_delayed_work(system_unbound_wq, &rq_timer, rq_period);
	mutex_unlock(&rq_writer);
	return count;
}

static struct kobj_attribute rq_attr = __ATTR_RW_MODE(def_timer_ms, 0600);

static int __init zj_rq_init(void)
{
	struct device *cpu = get_cpu_device(0);
	int ret;

	if (!cpu || !of_machine_is_compatible("qcom,yupik-idp"))
		return -ENODEV;
	rq_dir = kobject_create_and_add("rq-stats", &cpu->kobj);
	if (!rq_dir)
		return -ENOMEM;
	ret = sysfs_create_file(rq_dir, &rq_attr.attr);
	if (ret)
		kobject_put(rq_dir);
	else
		kobject_uevent(rq_dir, KOBJ_ADD);
	return ret;
}
late_initcall(zj_rq_init);
