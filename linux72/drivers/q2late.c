// SPDX-License-Identifier: GPL-2.0
/*
 * q2late - start some devices of the Quest 2 later than the others.
 *
 * Two things on this headset only work in the right order (reasons unknown): with the sound hardware running at boot, the QCA6390 Wi-Fi
 * chip refuses its firmware, and the compute DSP crashed when Meta's tracker started while Wi-Fi was already up. So the device tree marks
 * these nodes "oculus,start-late" with status = "disabled", and user space starts them: writing a node's path to
 * /sys/kernel/q2late/start sets it to "okay", which makes Linux create the device.
 */
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

static DEFINE_MUTEX(q2late_lock);

static int q2late_enable(struct device_node *np)
{
	struct of_changeset *cs;
	struct property *p;
	int ret;

	if (of_device_is_available(np))
		return 0;
	/* never freed: the live device tree keeps pointing at them */
	cs = kzalloc(sizeof(*cs), GFP_KERNEL);
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!cs || !p)
		return -ENOMEM;
	p->name = "status";
	p->value = "okay";
	p->length = sizeof("okay");
	of_changeset_init(cs);
	ret = of_changeset_action(cs, OF_RECONFIG_UPDATE_PROPERTY, np, p);
	if (!ret)
		ret = of_changeset_apply(cs);
	pr_info("q2late: %pOF: %d\n", np, ret);
	return ret;
}

static ssize_t start_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t count)
{
	struct device_node *np;
	char *path;
	int ret = -EPERM;

	path = kstrndup(buf, count, GFP_KERNEL);
	if (!path)
		return -ENOMEM;
	np = of_find_node_by_path(strim(path));
	kfree(path);
	if (!np)
		return -ENOENT;
	mutex_lock(&q2late_lock);
	if (of_property_present(np, "oculus,start-late"))
		ret = q2late_enable(np);
	mutex_unlock(&q2late_lock);
	of_node_put(np);
	return ret ? : count;
}

static struct kobj_attribute start_attr = __ATTR_WO(start);

static int __init q2late_init(void)
{
	struct kobject *k = kobject_create_and_add("q2late", kernel_kobj);

	return k ? sysfs_create_file(k, &start_attr.attr) : -ENOMEM;
}
late_initcall(q2late_init);
MODULE_DESCRIPTION("Quest 2: start devices after boot");
MODULE_LICENSE("GPL");
