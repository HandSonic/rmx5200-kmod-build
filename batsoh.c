// SPDX-License-Identifier: GPL-2.0-only
/* RMX5200 battery model. No hooks, driver state changes or event injection. */
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/magic.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#include "batsoh_model.h"

#define OP "/sys/devices/virtual/oplus_chg/battery/"
#define PS "/sys/class/power_supply/battery/"

static unsigned int percent;
module_param(percent, uint, 0400);
MODULE_PARM_DESC(percent, "Model health percentage, required (1..100)");

enum source_id { DESIGN, SOC, HEADER, RAW_QMAX, LOG, EVENT, BCC, SOURCE_COUNT };
static const char *const paths[SOURCE_COUNT] = {
	[DESIGN] = OP "design_capacity", [SOC] = PS "capacity",
	[HEADER] = OP "battery_log_head", [RAW_QMAX] = OP "battery_qmax",
	[LOG] = OP "battery_log_content", [EVENT] = PS "uevent",
	[BCC] = OP "bcc_parms",
};
static struct file *source[SOURCE_COUNT];
static struct kobject *root;
static struct bsm_columns columns;
static unsigned int design;
static DEFINE_MUTEX(sample_lock);

/* Pin only the original, fixed sysfs sources. Reset offset on each sample. */
static int read_source(enum source_id id, char *text, size_t cap)
{
	loff_t pos = 0;
	ssize_t n = kernel_read(source[id], text, cap, &pos);

	if (n <= 0)
		return n ? (int)n : -ENODATA;
	if (n >= cap)
		return -EOVERFLOW;
	text[n] = 0;
	return 0;
}

static int read_number(enum source_id id, unsigned int *value)
{
	char text[32];
	int err = read_source(id, text, sizeof(text));

	if (err)
		return err;
	return kstrtouint(text, 10, value);
}

static int render(const char *name, char *buf, char *tmp)
{
	unsigned int soc, raw;
	struct bsm_values v;
	int err;

	err = read_number(SOC, &soc);
	if (err)
		return err;
	err = bsm_calc(design, percent, soc, &v);
	if (err)
		return err;
	if (!strcmp(name, "battery_soh"))
		return sysfs_emit(buf, "%u\n", v.pct);
	if (!strcmp(name, "battery_fcc"))
		return sysfs_emit(buf, "%u\n", v.fcc);
	if (!strcmp(name, "battery_qmax"))
		return sysfs_emit(buf, "%u\n", v.qmax);
	if (!strcmp(name, "battery_rm"))
		return sysfs_emit(buf, "%u\n", v.rm);
	if (!strcmp(name, "charge_counter"))
		return sysfs_emit(buf, "%u\n", v.counter);
	if (!strcmp(name, "charge_full"))
		return sysfs_emit(buf, "%u\n", v.full);
	if (!strcmp(name, "battery_log_content")) {
		err = read_source(LOG, tmp, PAGE_SIZE);
		return err ? err : bsm_csv(tmp, &v, &columns, 0, buf, PAGE_SIZE);
	}
	if (!strcmp(name, "uevent")) {
		err = read_source(EVENT, tmp, PAGE_SIZE);
		return err ? err : bsm_event(tmp, &v, buf, PAGE_SIZE);
	}
	if (!strcmp(name, "bcc_parms")) {
		err = read_number(RAW_QMAX, &raw);
		if (!err)
			err = read_source(BCC, tmp, PAGE_SIZE);
		return err ? err : bsm_csv(tmp, &v, NULL, raw, buf, PAGE_SIZE);
	}
	return -EINVAL;
}

static ssize_t read_model(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	char *tmp;
	int ret;

	tmp = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	mutex_lock(&sample_lock);
	ret = render(attr->attr.name, buf, tmp);
	mutex_unlock(&sample_lock);
	kfree(tmp);
	return ret;
}

#define MODEL_NODE(n) \
	static struct kobj_attribute node_##n = __ATTR(n, 0444, read_model, NULL)
MODEL_NODE(battery_soh);
MODEL_NODE(battery_fcc);
MODEL_NODE(battery_qmax);
MODEL_NODE(battery_rm);
MODEL_NODE(charge_counter);
MODEL_NODE(charge_full);
MODEL_NODE(battery_log_content);
MODEL_NODE(uevent);
MODEL_NODE(bcc_parms);

static struct attribute *nodes[] = {
	&node_battery_soh.attr, &node_battery_fcc.attr, &node_battery_qmax.attr,
	&node_battery_rm.attr, &node_charge_counter.attr, &node_charge_full.attr,
	&node_battery_log_content.attr, &node_uevent.attr, &node_bcc_parms.attr,
	NULL,
};
static const struct attribute_group group = { .attrs = nodes };

static void close_sources(void)
{
	int i;

	for (i = 0; i < SOURCE_COUNT; i++) {
		if (source[i])
			filp_close(source[i], NULL);
		source[i] = NULL;
	}
}

static int __init validate_sources(void)
{
	char *tmp, *output;
	int err = -ENOMEM;
	int i;

	tmp = kmalloc(PAGE_SIZE, GFP_KERNEL);
	output = (char *)get_zeroed_page(GFP_KERNEL);
	if (!tmp || !output)
		goto out;
	err = read_number(DESIGN, &design);
	if (err)
		goto out;
	err = read_source(HEADER, tmp, PAGE_SIZE);
	if (err)
		goto out;
	err = bsm_columns_from_header(strim(tmp), &columns);
	if (err)
		goto out;
	for (i = 0; nodes[i]; i++) {
		err = render(nodes[i]->name, output, tmp);
		if (err <= 0) {
			pr_err("batsoh: %s failed preflight (%d)\n", nodes[i]->name, err);
			if (!err)
				err = -ENODATA;
			goto out;
		}
	}
	err = 0;
out:
	free_page((unsigned long)output);
	kfree(tmp);
	return err;
}

static int __init batsoh_init(void)
{
	int i, err;

	if (!percent || percent > 100)
		return -ERANGE;
	for (i = 0; i < SOURCE_COUNT; ++i) {
		struct file *f = filp_open(paths[i], O_RDONLY, 0);

		if (IS_ERR(f)) {
			err = PTR_ERR(f);
			pr_err("batsoh: source %s unavailable (%d)\n", paths[i], err);
			goto fail;
		}
		source[i] = f;
		if (file_inode(f)->i_sb->s_magic != SYSFS_MAGIC) {
			err = -EBUSY;
			goto fail;
		}
	}
	err = validate_sources();
	if (err)
		goto fail;
	root = kobject_create_and_add("batsoh", kernel_kobj);
	if (!root) {
		err = -ENOMEM;
		goto fail;
	}
	err = sysfs_create_group(root, &group);
	if (err) {
		kobject_put(root);
		goto fail;
	}
	pr_info("batsoh: read-only model ready at /sys/kernel/batsoh\n");
	return 0;
fail:
	close_sources();
	return err;
}

static void __exit batsoh_exit(void)
{
	sysfs_remove_group(root, &group);
	kobject_put(root);
	close_sources();
}
module_init(batsoh_init);
module_exit(batsoh_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Read-only battery telemetry model for RMX5200");
MODULE_VERSION("0.1.0");
