/*
 * Copyright (c) 2014-2017, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpuhotplug.h>
#include <linux/module.h>
#include <linux/msm_bcl.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

#define BCL_RETRY_MS		1000

enum bcl_device_mode {
	BCL_DEVICE_DISABLED = 0,
	BCL_DEVICE_ENABLED,
};

enum bcl_threshold_state {
	BCL_THRESHOLD_DISABLED = 0,
	BCL_HIGH_THRESHOLD,
	BCL_LOW_THRESHOLD,
};

struct bcl_context {
	struct device *dev;
	enum bcl_device_mode mode;
	struct mutex mode_lock;
	u32 freq_max;
	u32 soc_low_threshold;
	/* do not mitigate a low SoC on a turbo charger */
	bool charger_mitigate;
	u32 freq_mask;
	u32 hotplug_mask;
	u32 soc_hotplug_mask;
	struct bcl_threshold ibat_low_thresh;
	struct bcl_threshold ibat_high_thresh;
	struct bcl_threshold vbat_low_thresh;
	struct bcl_threshold vbat_high_thresh;
	struct power_supply *psy;
	struct delayed_work mitigate_work;
	struct notifier_block cpufreq_nb;
};

static struct bcl_context *gbcl;
static enum bcl_threshold_state bcl_vph_state, bcl_ibat_state, bcl_soc_state;
static bool bcl_charger_turbo;
/* written by the mitigation work only */
static u32 bcl_hotplug_request, bcl_offlined;
static u32 bcl_max_freq = UINT_MAX;

static bool bcl_soc_needs_mitigation(void)
{
	return bcl_soc_state == BCL_LOW_THRESHOLD && !bcl_charger_turbo;
}

static void bcl_update_cpu_freq(void)
{
	u32 freq = UINT_MAX;
	int cpu;

	if (bcl_vph_state == BCL_LOW_THRESHOLD
	    || bcl_ibat_state == BCL_HIGH_THRESHOLD
	    || bcl_soc_needs_mitigation())
		freq = gbcl->freq_max;

	if (freq == bcl_max_freq)
		return;
	bcl_max_freq = freq;

	get_online_cpus();
	for_each_online_cpu(cpu)
		if (gbcl->freq_mask & BIT(cpu))
			cpufreq_update_policy(cpu);
	put_online_cpus();
}

static bool bcl_handle_hotplug(void)
{
	u32 request = 0;
	bool retry = false;
	struct device *dev;
	int cpu;

	if (bcl_soc_needs_mitigation() ||
	    bcl_vph_state == BCL_LOW_THRESHOLD)
		request = gbcl->soc_hotplug_mask;
	else if (bcl_ibat_state == BCL_HIGH_THRESHOLD)
		request = gbcl->hotplug_mask;

	lock_device_hotplug();
	/* set first: the prepare callback refuses the requested CPUs */
	WRITE_ONCE(bcl_hotplug_request, request);
	for_each_possible_cpu(cpu) {
		dev = get_cpu_device(cpu);
		if (!dev)
			continue;
		if (request & BIT(cpu)) {
			if (cpu_online(cpu)) {
				if (!device_offline(dev))
					bcl_offlined |= BIT(cpu);
				else
					retry = true;
			}
		} else if (bcl_offlined & BIT(cpu)) {
			/* only bring back what was taken offline here */
			int ret = device_online(dev);

			/*
			 * 1 means already online. A refusal by the thermal
			 * driver is a positive notifier value.
			 */
			if (ret && ret != 1) {
				pr_err_ratelimited("Couldn't online CPU%d. err:%d\n",
						   cpu, ret);
				retry = true;
			} else {
				bcl_offlined &= ~BIT(cpu);
			}
		}
	}
	unlock_device_hotplug();

	return retry;
}

/* the freezable queue keeps the CPU hotplug out of suspend and resume */
static void bcl_queue_mitigation(unsigned long delay)
{
	mod_delayed_work(system_freezable_wq, &gbcl->mitigate_work, delay);
}

static void bcl_mitigate_work(struct work_struct *work)
{
	bcl_update_cpu_freq();
	if (bcl_handle_hotplug())
		bcl_queue_mitigation(msecs_to_jiffies(BCL_RETRY_MS));
}

static int bcl_cpu_prepare(unsigned int cpu)
{
	return (READ_ONCE(bcl_hotplug_request) & BIT(cpu)) ? -EBUSY : 0;
}

static int bcl_cpufreq_callback(struct notifier_block *nb,
				unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;

	if (event == CPUFREQ_ADJUST && (gbcl->freq_mask & BIT(policy->cpu)))
		cpufreq_verify_within_limits(policy, 0, bcl_max_freq);

	return NOTIFY_OK;
}

static bool bcl_read_charger_turbo(void)
{
	static struct power_supply *batt_psy;
	union power_supply_propval ret = {0,};

	if (!batt_psy)
		batt_psy = power_supply_get_by_name("battery");
	if (!batt_psy || power_supply_get_property(batt_psy,
				POWER_SUPPLY_PROP_CHARGE_RATE, &ret))
		return false;

	return ret.intval == POWER_SUPPLY_CHARGE_RATE_TURBO;
}

/* the fuel gauge is one of the suppliers of this supply */
static void bcl_power_supply_callback(struct power_supply *psy)
{
	static struct power_supply *bms_psy;
	union power_supply_propval ret = {0,};
	enum bcl_threshold_state soc_state;
	bool turbo;

	if (!gbcl || gbcl->mode != BCL_DEVICE_ENABLED)
		return;

	if (!bms_psy)
		bms_psy = power_supply_get_by_name("bms");
	if (!bms_psy || power_supply_get_property(bms_psy,
					POWER_SUPPLY_PROP_CAPACITY, &ret))
		return;

	soc_state = (ret.intval <= (int)gbcl->soc_low_threshold) ?
				BCL_LOW_THRESHOLD : BCL_HIGH_THRESHOLD;
	turbo = gbcl->charger_mitigate && bcl_read_charger_turbo();
	if (soc_state == bcl_soc_state && turbo == bcl_charger_turbo)
		return;
	bcl_soc_state = soc_state;
	bcl_charger_turbo = turbo;
	bcl_queue_mitigation(0);
}

static void bcl_periph_ibat_notify(enum bcl_trip_type type, int trip_temp,
				   void *data)
{
	bcl_ibat_state = (type == BCL_HIGH_TRIP) ?
				BCL_HIGH_THRESHOLD : BCL_LOW_THRESHOLD;
	bcl_queue_mitigation(0);
}

static void bcl_periph_vbat_notify(enum bcl_trip_type type, int trip_temp,
				   void *data)
{
	bcl_vph_state = (type == BCL_HIGH_TRIP) ?
				BCL_HIGH_THRESHOLD : BCL_LOW_THRESHOLD;
	bcl_queue_mitigation(0);
}

static void bcl_mode_set(enum bcl_device_mode mode)
{
	struct bcl_context *bcl = gbcl;
	int ret;

	mutex_lock(&bcl->mode_lock);
	if (bcl->mode == mode)
		goto unlock;
	bcl->mode = mode;

	if (mode == BCL_DEVICE_ENABLED) {
		/*
		 * The supply only sends a callback when something changes:
		 * read the current SoC now.
		 */
		bcl_power_supply_callback(bcl->psy);
		ret = msm_bcl_set_threshold(BCL_PARAM_CURRENT, BCL_HIGH_TRIP,
					    &bcl->ibat_high_thresh);
		if (!ret)
			ret = msm_bcl_set_threshold(BCL_PARAM_CURRENT,
					BCL_LOW_TRIP, &bcl->ibat_low_thresh);
		if (!ret)
			ret = msm_bcl_set_threshold(BCL_PARAM_VOLTAGE,
					BCL_LOW_TRIP, &bcl->vbat_low_thresh);
		if (!ret)
			ret = msm_bcl_set_threshold(BCL_PARAM_VOLTAGE,
					BCL_HIGH_TRIP, &bcl->vbat_high_thresh);
		if (!ret)
			ret = msm_bcl_enable();
		if (ret)
			pr_err("Error enabling BCL. err:%d\n", ret);
	} else {
		ret = msm_bcl_disable();
		if (ret)
			pr_err("Error disabling BCL. err:%d\n", ret);
		bcl_soc_state = BCL_THRESHOLD_DISABLED;
		bcl_charger_turbo = false;
		bcl_vph_state = BCL_THRESHOLD_DISABLED;
		bcl_ibat_state = BCL_THRESHOLD_DISABLED;
		bcl_queue_mitigation(0);
	}
unlock:
	mutex_unlock(&bcl->mode_lock);
}

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n",
		gbcl->mode == BCL_DEVICE_ENABLED ? "enabled" : "disabled");
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	if (sysfs_streq(buf, "enable"))
		bcl_mode_set(BCL_DEVICE_ENABLED);
	else if (sysfs_streq(buf, "disable"))
		bcl_mode_set(BCL_DEVICE_DISABLED);
	else
		return -EINVAL;

	return count;
}
static DEVICE_ATTR_RW(mode);

static enum power_supply_property bcl_psy_properties[] = {
	POWER_SUPPLY_PROP_PRESENT,
};

static int bcl_psy_get_property(struct power_supply *psy,
				enum power_supply_property prop,
				union power_supply_propval *val)
{
	if (prop != POWER_SUPPLY_PROP_PRESENT)
		return -EINVAL;
	val->intval = 1;
	return 0;
}

static const struct power_supply_desc bcl_psy_desc = {
	.name = "bcl",
	.type = POWER_SUPPLY_TYPE_BMS,
	.properties = bcl_psy_properties,
	.num_properties = ARRAY_SIZE(bcl_psy_properties),
	.get_property = bcl_psy_get_property,
	.external_power_changed = bcl_power_supply_callback,
};

static u32 bcl_get_mask(struct device *dev, const char *key)
{
	struct device_node *phandle, *cpu_node;
	u32 mask = 0;
	int i = 0, cpu;

	while ((phandle = of_parse_phandle(dev->of_node, key, i++))) {
		for_each_possible_cpu(cpu) {
			cpu_node = of_get_cpu_node(cpu, NULL);
			of_node_put(cpu_node);
			if (cpu_node == phandle) {
				mask |= BIT(cpu);
				break;
			}
		}
		of_node_put(phandle);
	}

	return mask;
}

static int bcl_get_devicetree_data(struct bcl_context *bcl)
{
	struct device_node *ibat_node;
	int low_ua, high_ua, high_uv, low_uv;
	int ret;

	bcl->freq_mask = bcl_get_mask(bcl->dev, "qcom,bcl-freq-control-list");
	bcl->hotplug_mask = bcl_get_mask(bcl->dev, "qcom,bcl-hotplug-list");
	bcl->soc_hotplug_mask = bcl_get_mask(bcl->dev,
					     "qcom,bcl-soc-hotplug-list");

	bcl->charger_mitigate = of_property_read_bool(bcl->dev->of_node,
					"qcom,bcl-charger-mitigate-enable");

	ibat_node = of_get_child_by_name(bcl->dev->of_node,
					 "qcom,ibat-monitor");
	if (!ibat_node)
		return -ENODEV;

	ret = of_property_read_u32(ibat_node, "qcom,low-threshold-uamp",
				   (u32 *)&low_ua);
	ret |= of_property_read_u32(ibat_node, "qcom,high-threshold-uamp",
				    (u32 *)&high_ua);
	ret |= of_property_read_u32(ibat_node, "qcom,mitigation-freq-khz",
				    &bcl->freq_max);
	ret |= of_property_read_u32(ibat_node, "qcom,vph-high-threshold-uv",
				    (u32 *)&high_uv);
	ret |= of_property_read_u32(ibat_node, "qcom,vph-low-threshold-uv",
				    (u32 *)&low_uv);
	ret |= of_property_read_u32(ibat_node, "qcom,soc-low-threshold",
				    &bcl->soc_low_threshold);
	of_node_put(ibat_node);
	if (ret)
		return -EINVAL;

	bcl->ibat_low_thresh.trip_value = low_ua;
	bcl->ibat_high_thresh.trip_value = high_ua;
	bcl->vbat_low_thresh.trip_value = low_uv;
	bcl->vbat_high_thresh.trip_value = high_uv;
	bcl->ibat_low_thresh.trip_notify =
		bcl->ibat_high_thresh.trip_notify = bcl_periph_ibat_notify;
	bcl->vbat_low_thresh.trip_notify =
		bcl->vbat_high_thresh.trip_notify = bcl_periph_vbat_notify;

	return 0;
}

static int bcl_probe(struct platform_device *pdev)
{
	struct power_supply_config cfg = {};
	struct bcl_context *bcl;
	int ret, value;

	/* wait for the hardware monitor to register with the framework */
	if (msm_bcl_read(BCL_PARAM_CURRENT, &value) == -ENOSYS)
		return -EPROBE_DEFER;

	bcl = devm_kzalloc(&pdev->dev, sizeof(*bcl), GFP_KERNEL);
	if (!bcl)
		return -ENOMEM;
	bcl->dev = &pdev->dev;
	mutex_init(&bcl->mode_lock);
	INIT_DELAYED_WORK(&bcl->mitigate_work, bcl_mitigate_work);

	ret = bcl_get_devicetree_data(bcl);
	if (ret) {
		dev_err(&pdev->dev, "Device tree data error. err:%d\n", ret);
		return ret;
	}
	gbcl = bcl;

	ret = cpuhp_setup_state_nocalls(CPUHP_BP_PREPARE_DYN,
					"power/bcl:prepare",
					bcl_cpu_prepare, NULL);
	if (ret < 0)
		goto fail;
	bcl->cpufreq_nb.notifier_call = bcl_cpufreq_callback;
	ret = cpufreq_register_notifier(&bcl->cpufreq_nb,
					CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		goto fail;

	bcl->psy = devm_power_supply_register(&pdev->dev, &bcl_psy_desc, &cfg);
	if (IS_ERR(bcl->psy)) {
		ret = PTR_ERR(bcl->psy);
		cpufreq_unregister_notifier(&bcl->cpufreq_nb,
					    CPUFREQ_POLICY_NOTIFIER);
		goto fail;
	}

	ret = device_create_file(&pdev->dev, &dev_attr_mode);
	if (ret)
		dev_err(&pdev->dev, "Couldn't create mode file. err:%d\n", ret);

	if (of_property_read_bool(pdev->dev.of_node, "qcom,bcl-enable"))
		bcl_mode_set(BCL_DEVICE_ENABLED);

	return 0;

fail:
	gbcl = NULL;
	return ret;
}

static const struct of_device_id bcl_match_table[] = {
	{ .compatible = "qcom,bcl" },
	{},
};

static struct platform_driver bcl_driver = {
	.probe = bcl_probe,
	.driver = {
		.name = "battery_current_limit",
		.of_match_table = bcl_match_table,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(bcl_driver);
