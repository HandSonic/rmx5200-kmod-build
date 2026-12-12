// SPDX-License-Identifier: GPL-2.0-only
/* Independent telemetry model. No driver hooks or writes to charging controls. */
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>

#include "batsoh_model.h"

static unsigned int percent;
module_param(percent, uint, 0400);
MODULE_PARM_DESC(percent, "Battery health percentage for the model (1..100)");

struct snapshot {
	struct bsm_columns cols;
	unsigned int design, raw_qmax;
	unsigned long updated;
	char *log, *bcc, *event;
	char text[];
};

static struct snapshot *sample;
static struct kobject *root;
static struct power_supply *battery;
static DEFINE_MUTEX(sample_lock);

static int values(const struct snapshot *s, struct bsm_values *v)
{
	union power_supply_propval soc;
	int err = power_supply_get_property(battery, POWER_SUPPLY_PROP_CAPACITY, &soc);

	if (err)
		return err;
	return bsm_calc(s->design, percent, soc.intval, v);
}

/* Parse a complete candidate before publishing it. Only root can send a frame. */
static ssize_t set_sample(struct kobject *k, struct kobj_attribute *attr,
			  const char *buf, size_t len)
{
	struct snapshot *s, *prev;
	struct bsm_values v;
	char *p, *heading, *work, *out;
	int err = -EINVAL;

	if (!len || len >= PAGE_SIZE || memchr(buf, 0, len))
		return -EINVAL;
	s = kmalloc(sizeof(*s) + len + 1, GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	memcpy(s->text, buf, len);
	s->text[len] = 0;
	p = s->text;
	if (bsm_number(strsep(&p, "\n"), &s->design) ||
	    bsm_number(strsep(&p, "\n"), &s->raw_qmax))
		goto fail;
	heading = strsep(&p, "\n");
	s->log = strsep(&p, "\n");
	s->bcc = strsep(&p, "\n");
	s->event = p;
	if (!heading || !s->log || !s->bcc || !p || !*p ||
	    bsm_columns_from_header(heading, &s->cols))
		goto fail;
	err = values(s, &v);
	if (err)
		goto fail;
	work = kmalloc(PAGE_SIZE * 2, GFP_KERNEL);
	if (!work) {
		err = -ENOMEM;
		goto fail;
	}
	out = work + PAGE_SIZE;
	err = bsm_csv(strcpy(work, s->log), &v, &s->cols, 0, out, PAGE_SIZE);
	if (err > 0)
		err = bsm_csv(strcpy(work, s->bcc), &v, NULL, s->raw_qmax, out, PAGE_SIZE);
	if (err > 0)
		err = bsm_event(strcpy(work, s->event), &v, out, PAGE_SIZE);
	kfree(work);
	if (err <= 0)
		goto fail;

	mutex_lock(&sample_lock);
	s->updated = ktime_get_seconds();
	prev = sample;
	sample = s;
	mutex_unlock(&sample_lock);
	kfree(prev);
	return len;
fail:
	kfree(s);
	return err ? err : -EINVAL;
}

static int render(const struct snapshot *s, const char *name, char *buf)
{
	struct bsm_values v;
	const char *src;
	char *tmp;
	int ret;

	if (!s)
		return -ENODATA;
	if (ktime_get_seconds() - s->updated > 15)
		return -ESTALE;
	ret = values(s, &v);
	if (ret)
		return ret;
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
	if (!strcmp(name, "battery_log_content"))
		src = s->log;
	else if (!strcmp(name, "uevent"))
		src = s->event;
	else if (!strcmp(name, "bcc_parms"))
		src = s->bcc;
	else
		return -EINVAL;
	tmp = kmemdup_nul(src, strlen(src), GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	if (src == s->event)
		ret = bsm_event(tmp, &v, buf, PAGE_SIZE);
	else
		ret = bsm_csv(tmp, &v, src == s->log ? &s->cols : NULL,
			      s->raw_qmax, buf, PAGE_SIZE);
	kfree(tmp);
	if (src == s->log && ret > 0 && ret < PAGE_SIZE - 1)
		buf[ret++] = '\n';
	return ret;
}

static ssize_t read_model(struct kobject *k, struct kobj_attribute *attr, char *buf)
{
	int ret;

	mutex_lock(&sample_lock);
	ret = render(sample, attr->attr.name, buf);
	mutex_unlock(&sample_lock);
	return ret;
}

static struct kobj_attribute ingest = __ATTR(sample, 0200, NULL, set_sample);
#define MODEL_NODE(n) \
	static struct kobj_attribute node_##n = __ATTR(n, 0400, read_model, NULL)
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
	&ingest.attr, &node_battery_soh.attr, &node_battery_fcc.attr,
	&node_battery_qmax.attr, &node_battery_rm.attr, &node_charge_counter.attr,
	&node_charge_full.attr, &node_battery_log_content.attr,
	&node_uevent.attr, &node_bcc_parms.attr, NULL,
};
static const struct attribute_group group = { .attrs = nodes };

static int __init batsoh_init(void)
{
	int err;

	if (!percent || percent > 100)
		return -ERANGE;
	battery = power_supply_get_by_name("battery");
	if (IS_ERR_OR_NULL(battery))
		return battery ? PTR_ERR(battery) : -ENODEV;
	root = kobject_create_and_add("batsoh", kernel_kobj);
	if (!root) {
		err = -ENOMEM;
		goto put_battery;
	}
	err = sysfs_create_group(root, &group);
	if (!err)
		return 0;
	kobject_put(root);
put_battery:
	power_supply_put(battery);
	return err;
}

static void __exit batsoh_exit(void)
{
	sysfs_remove_group(root, &group);
	kobject_put(root);
	power_supply_put(battery);
	kfree(sample);
}
module_init(batsoh_init);
module_exit(batsoh_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Battery telemetry test model for RMX5200");
MODULE_VERSION("0.2.0");
