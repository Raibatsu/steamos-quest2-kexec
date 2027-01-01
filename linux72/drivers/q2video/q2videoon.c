// SPDX-License-Identifier: GPL-2.0
/* Switches on the video decoder's device tree node, with the firmware that comes with the headset (split files, signed by Oculus). */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>

static struct of_changeset cs;

static int __init q2videoon_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "qcom,sm8250-venus");
	int ret;

	if (!np)
		return -ENODEV;
	of_changeset_init(&cs);
	ret = of_changeset_add_prop_string(&cs, np, "firmware-name", "venus.mdt");
	if (!ret)
		ret = of_changeset_update_prop_string(&cs, np, "status", "okay");
	if (!ret)
		ret = of_changeset_apply(&cs);
	pr_info("q2videoon: %pOF: %d, device %s\n", np, ret, of_find_device_by_node(np) ? "there" : "missing");
	of_node_put(np);
	return ret;	/* stays loaded: the node keeps its new state */
}
module_init(q2videoon_init);
MODULE_DESCRIPTION("Quest 2: enable the video decoder");
MODULE_LICENSE("GPL");
