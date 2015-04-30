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

#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/msm_bcl.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define BCL_DRIVER_NAME		"msm_bcl_pmi8950"
#define BCL_VBAT_INT_NAME	"bcl-low-vbat-int"
#define BCL_IBAT_INT_NAME	"bcl-high-ibat-int"

#define BCL_MONITOR_EN		0x46
#define BCL_VBAT_VALUE		0x54
#define BCL_IBAT_VALUE		0x55
#define BCL_VBAT_MIN		0x58
#define BCL_IBAT_MAX		0x59
#define BCL_V_GAIN_BAT		0x60
#define BCL_I_GAIN_RSENSE	0x61
#define BCL_I_OFFSET_RSENSE	0x62
#define BCL_I_GAIN_BATFET	0x63
#define BCL_I_OFFSET_BATFET	0x64
#define BCL_I_SENSE_SRC		0x65
#define BCL_VBAT_MIN_CLR	0x66
#define BCL_IBAT_MAX_CLR	0x67
#define BCL_VBAT_TRIP		0x68
#define BCL_IBAT_TRIP		0x69

#define BCL_CONSTANT_NUM	32
#define BCL_READ_RETRY_LIMIT	3
#define VAL_CP_REG_BUF_LEN	3
#define VAL_REG_BUF_OFFSET	0
#define VAL_CP_REG_BUF_OFFSET	2
#define PON_SPARE_FULL_CURRENT		0x0
#define PON_SPARE_DERATED_CURRENT	0x1

enum bcl_monitor_state {
	BCL_PARAM_INACTIVE,
	BCL_PARAM_MONITOR,
	BCL_PARAM_POLLING,
};

struct bcl_peripheral_data {
	struct bcl_param_data	*param_data;
	struct bcl_driver_ops	ops;
	enum bcl_monitor_state	state;
	struct delayed_work	poll_work;
	int			irq_num;
	int			high_trip;
	int			low_trip;
	int			trip_val;
	int			scaling_factor;
	int			offset_factor_num;
	int			offset_factor_den;
	int			offset;
	int			gain_factor_num;
	int			gain_factor_den;
	int			gain;
	u32			polling_delay_ms;
	int			inhibit_derating_ua;
	int (*read_max)(int *adc_value);
	int (*clear_max)(void);
	struct mutex		state_trans_lock;
};

struct bcl_device {
	bool			enabled;
	struct device		*dev;
	struct regmap		*regmap;
	u16			base_addr;
	u16			pon_spare_addr;
	int			i_src;
	struct bcl_peripheral_data param[BCL_PARAM_MAX];
};

static struct bcl_device *bcl_perph;
static struct power_supply *bcl_psy;
static bool calibration_done;
static DEFINE_MUTEX(bcl_enable_mutex);

static int bcl_read_multi_register(int reg_offset, u8 *data, int len)
{
	int ret;

	ret = regmap_bulk_read(bcl_perph->regmap,
			       bcl_perph->base_addr + reg_offset, data, len);
	if (ret)
		pr_err("Error reading register %d. err:%d\n", reg_offset, ret);

	return ret;
}

static int bcl_read_register(int reg_offset, u8 *data)
{
	return bcl_read_multi_register(reg_offset, data, 1);
}

static int bcl_write_general_register(int reg_offset, u16 base, u8 data)
{
	int ret;

	ret = regmap_write(bcl_perph->regmap, base + reg_offset, data);
	if (ret)
		pr_err("Error writing register %d. err:%d\n", reg_offset, ret);

	return ret;
}

static int bcl_write_register(int reg_offset, u8 data)
{
	return bcl_write_general_register(reg_offset,
					  bcl_perph->base_addr, data);
}

static void convert_vbat_to_adc_val(int *val)
{
	struct bcl_peripheral_data *perph_data =
		&bcl_perph->param[BCL_PARAM_VOLTAGE];

	*val = (*val * 100
		/ (100 + (perph_data->gain_factor_num * perph_data->gain)
		   * BCL_CONSTANT_NUM / perph_data->gain_factor_den))
		/ perph_data->scaling_factor;
}

static void convert_adc_to_vbat_val(int *val)
{
	struct bcl_peripheral_data *perph_data =
		&bcl_perph->param[BCL_PARAM_VOLTAGE];

	*val = ((*val + 2) * perph_data->scaling_factor)
		* (100 + (perph_data->gain_factor_num * perph_data->gain)
		   * BCL_CONSTANT_NUM / perph_data->gain_factor_den)
		/ 100;
}

static void convert_ibat_to_adc_val(int *val)
{
	struct bcl_peripheral_data *perph_data =
		&bcl_perph->param[BCL_PARAM_CURRENT];

	*val = (*val * 100
		/ (100 + (perph_data->gain_factor_num * perph_data->gain)
		   * BCL_CONSTANT_NUM / perph_data->gain_factor_den)
		- (perph_data->offset_factor_num * perph_data->offset)
		/ perph_data->offset_factor_den)
		/ perph_data->scaling_factor;
}

static void convert_adc_to_ibat_val(int *val)
{
	struct bcl_peripheral_data *perph_data =
		&bcl_perph->param[BCL_PARAM_CURRENT];

	*val = (*val * perph_data->scaling_factor
		+ (perph_data->offset_factor_num * perph_data->offset)
		/ perph_data->offset_factor_den)
		* (100 + (perph_data->gain_factor_num * perph_data->gain)
		   * BCL_CONSTANT_NUM / perph_data->gain_factor_den) / 100;
}

static int bcl_set_high_vbat(int thresh_value)
{
	bcl_perph->param[BCL_PARAM_VOLTAGE].high_trip = thresh_value;
	return 0;
}

static int bcl_set_low_ibat(int thresh_value)
{
	bcl_perph->param[BCL_PARAM_CURRENT].low_trip = thresh_value;
	return 0;
}

static int bcl_set_high_ibat(int thresh_value)
{
	int ret = 0, ibat_ua;
	int8_t val = 0;

	ibat_ua = thresh_value;
	convert_ibat_to_adc_val(&thresh_value);
	pr_debug("Setting Ibat high trip:%d. ADC_val:%d\n", ibat_ua,
			thresh_value);
	val = (int8_t)thresh_value;
	ret = bcl_write_register(BCL_IBAT_TRIP, val);
	if (ret)
		return ret;
	bcl_perph->param[BCL_PARAM_CURRENT].high_trip = thresh_value;

	if (bcl_perph->param[BCL_PARAM_CURRENT].inhibit_derating_ua == 0
			|| bcl_perph->pon_spare_addr == 0)
		return ret;

	ret = bcl_write_general_register(PON_SPARE_FULL_CURRENT,
			bcl_perph->pon_spare_addr, val);
	if (ret)
		return ret;
	thresh_value = ibat_ua
		- bcl_perph->param[BCL_PARAM_CURRENT].inhibit_derating_ua;
	convert_ibat_to_adc_val(&thresh_value);
	val = (int8_t)thresh_value;
	return bcl_write_general_register(PON_SPARE_DERATED_CURRENT,
			bcl_perph->pon_spare_addr, val);
}

static int bcl_set_low_vbat(int thresh_value)
{
	int ret = 0, vbat_uv;
	int8_t val = 0;

	vbat_uv = thresh_value;
	convert_vbat_to_adc_val(&thresh_value);
	pr_debug("Setting Vbat low trip:%d. ADC_val:%d\n", vbat_uv,
			thresh_value);
	val = (int8_t)thresh_value;
	ret = bcl_write_register(BCL_VBAT_TRIP, val);
	if (ret)
		return ret;
	bcl_perph->param[BCL_PARAM_VOLTAGE].low_trip = thresh_value;

	return ret;
}

static int bcl_access_monitor_enable(bool enable)
{
	int i;
	struct bcl_peripheral_data *perph_data;

	mutex_lock(&bcl_enable_mutex);
	if (enable == bcl_perph->enabled)
		goto access_exit;

	for (i = 0; i < BCL_PARAM_MAX; i++) {
		perph_data = &bcl_perph->param[i];
		mutex_lock(&perph_data->state_trans_lock);
		if (enable) {
			switch (perph_data->state) {
			case BCL_PARAM_INACTIVE:
				enable_irq(perph_data->irq_num);
				break;
			case BCL_PARAM_POLLING:
			case BCL_PARAM_MONITOR:
			default:
				break;
			}
			perph_data->state = BCL_PARAM_MONITOR;
		} else {
			switch (perph_data->state) {
			case BCL_PARAM_MONITOR:
				disable_irq_nosync(perph_data->irq_num);
				/* fall through */
			case BCL_PARAM_INACTIVE:
			case BCL_PARAM_POLLING:
				cancel_delayed_work(&perph_data->poll_work);
				break;
			default:
				break;
			}
			perph_data->state = BCL_PARAM_INACTIVE;
		}
		mutex_unlock(&perph_data->state_trans_lock);
	}
	bcl_perph->enabled = enable;

access_exit:
	mutex_unlock(&bcl_enable_mutex);
	return 0;
}

static int bcl_monitor_enable(void)
{
	return bcl_access_monitor_enable(true);
}

static int bcl_monitor_disable(void)
{
	return bcl_access_monitor_enable(false);
}

static int bcl_read_ibat_high_trip(int *thresh_value)
{
	u8 val = 0;

	if (bcl_read_register(BCL_IBAT_TRIP, &val)) {
		*thresh_value = bcl_perph->param[BCL_PARAM_CURRENT].high_trip;
	} else {
		*thresh_value = val;
		convert_adc_to_ibat_val(thresh_value);
	}

	return 0;
}

static int bcl_read_ibat_low_trip(int *thresh_value)
{
	*thresh_value = bcl_perph->param[BCL_PARAM_CURRENT].low_trip;
	return 0;
}

static int bcl_read_vbat_low_trip(int *thresh_value)
{
	u8 val = 0;

	if (bcl_read_register(BCL_VBAT_TRIP, &val)) {
		*thresh_value = bcl_perph->param[BCL_PARAM_VOLTAGE].low_trip;
	} else {
		*thresh_value = val;
		convert_adc_to_vbat_val(thresh_value);
	}

	return 0;
}

static int bcl_read_vbat_high_trip(int *thresh_value)
{
	*thresh_value = bcl_perph->param[BCL_PARAM_VOLTAGE].high_trip;
	return 0;
}

static int bcl_clear_vbat_min(void)
{
	return bcl_write_register(BCL_VBAT_MIN_CLR, BIT(7));
}

static int bcl_clear_ibat_max(void)
{
	return bcl_write_register(BCL_IBAT_MAX_CLR, BIT(7));
}

/* read a value and its copy until they agree */
static int bcl_read_checked(int reg_offset, int8_t *out)
{
	int ret, timeout = 0;
	u8 val[VAL_CP_REG_BUF_LEN] = {0};

	do {
		ret = bcl_read_multi_register(reg_offset, val,
					      VAL_CP_REG_BUF_LEN);
		if (ret)
			return ret;
	} while (val[VAL_REG_BUF_OFFSET] != val[VAL_CP_REG_BUF_OFFSET]
		 && timeout++ < BCL_READ_RETRY_LIMIT);
	if (val[VAL_REG_BUF_OFFSET] != val[VAL_CP_REG_BUF_OFFSET])
		return -ENODEV;
	*out = (int8_t)val[VAL_REG_BUF_OFFSET];

	return 0;
}

static int bcl_read_current(int reg_offset, int *adc_value)
{
	int8_t val = 0;
	int ret = bcl_read_checked(reg_offset, &val);

	*adc_value = val;
	if (!ret)
		convert_adc_to_ibat_val(adc_value);
	return ret;
}

static int bcl_read_voltage(int reg_offset, int *adc_value)
{
	int8_t val = 0;
	int ret = bcl_read_checked(reg_offset, &val);

	*adc_value = val;
	if (!ret)
		convert_adc_to_vbat_val(adc_value);
	return ret;
}

static int bcl_read_ibat_max(int *adc_value)
{
	return bcl_read_current(BCL_IBAT_MAX, adc_value);
}

static int bcl_read_vbat_min(int *adc_value)
{
	return bcl_read_voltage(BCL_VBAT_MIN, adc_value);
}

static int bcl_read_ibat(int *adc_value)
{
	return bcl_read_current(BCL_IBAT_VALUE, adc_value);
}

static int bcl_read_vbat(int *adc_value)
{
	return bcl_read_voltage(BCL_VBAT_VALUE, adc_value);
}

static void bcl_poll_ibat_low(struct work_struct *work)
{
	int ret, val = 0;
	struct bcl_peripheral_data *perph_data =
		&bcl_perph->param[BCL_PARAM_CURRENT];

	mutex_lock(&perph_data->state_trans_lock);
	if (perph_data->state != BCL_PARAM_POLLING)
		goto exit_ibat;

	ret = perph_data->read_max(&val);
	if (ret) {
		pr_err("Error in reading ibat. err:%d\n", ret);
		goto reschedule_ibat;
	}
	ret = perph_data->clear_max();
	if (ret)
		pr_err("Error clearing max ibat reg. err:%d\n", ret);
	if (val <= perph_data->low_trip) {
		pr_debug("Ibat reached low clear trip. ibat:%d\n", val);
		perph_data->ops.notify(perph_data->param_data, val,
			BCL_LOW_TRIP);
		perph_data->state = BCL_PARAM_MONITOR;
		enable_irq(perph_data->irq_num);
	} else {
		goto reschedule_ibat;
	}

exit_ibat:
	mutex_unlock(&perph_data->state_trans_lock);
	return;

reschedule_ibat:
	mutex_unlock(&perph_data->state_trans_lock);
	schedule_delayed_work(&perph_data->poll_work,
		msecs_to_jiffies(perph_data->polling_delay_ms));
}

static void bcl_poll_vbat_high(struct work_struct *work)
{
	int ret, val = 0;
	struct bcl_peripheral_data *perph_data =
		&bcl_perph->param[BCL_PARAM_VOLTAGE];

	mutex_lock(&perph_data->state_trans_lock);
	if (perph_data->state != BCL_PARAM_POLLING)
		goto exit_vbat;

	ret = perph_data->read_max(&val);
	if (ret) {
		pr_err("Error in reading vbat. err:%d\n", ret);
		goto reschedule_vbat;
	}
	ret = perph_data->clear_max();
	if (ret)
		pr_err("Error clearing min vbat reg. err:%d\n", ret);
	if (val >= perph_data->high_trip) {
		pr_debug("Vbat reached high clear trip. vbat:%d\n", val);
		perph_data->ops.notify(perph_data->param_data, val,
			BCL_HIGH_TRIP);
		perph_data->state = BCL_PARAM_MONITOR;
		enable_irq(perph_data->irq_num);
	} else {
		goto reschedule_vbat;
	}

exit_vbat:
	mutex_unlock(&perph_data->state_trans_lock);
	return;

reschedule_vbat:
	mutex_unlock(&perph_data->state_trans_lock);
	schedule_delayed_work(&perph_data->poll_work,
		msecs_to_jiffies(perph_data->polling_delay_ms));
}

static irqreturn_t bcl_handle_ibat(int irq, void *data)
{
	int thresh_value, ret;
	struct bcl_peripheral_data *perph_data = data;

	mutex_lock(&perph_data->state_trans_lock);
	if (perph_data->state == BCL_PARAM_MONITOR) {
		ret = perph_data->read_max(&perph_data->trip_val);
		if (ret) {
			pr_err("Error reading max/min reg. err:%d\n", ret);
			goto exit_intr;
		}
		ret = perph_data->clear_max();
		if (ret)
			pr_err("Error clearing max/min reg. err:%d\n", ret);
		thresh_value = perph_data->high_trip;
		convert_adc_to_ibat_val(&thresh_value);
		/* Account threshold trip from PBS threshold for dead time */
		thresh_value -= perph_data->inhibit_derating_ua;
		if (perph_data->trip_val < thresh_value) {
			pr_debug("False Ibat high trip. ibat:%d ibat_thresh_val:%d\n",
				perph_data->trip_val, thresh_value);
			goto exit_intr;
		}
		pr_debug("Ibat reached high trip. ibat:%d\n",
				perph_data->trip_val);
		disable_irq_nosync(perph_data->irq_num);
		perph_data->state = BCL_PARAM_POLLING;
		perph_data->ops.notify(perph_data->param_data,
			perph_data->trip_val, BCL_HIGH_TRIP);
		schedule_delayed_work(&perph_data->poll_work,
			msecs_to_jiffies(perph_data->polling_delay_ms));
	}

exit_intr:
	mutex_unlock(&perph_data->state_trans_lock);
	return IRQ_HANDLED;
}

static irqreturn_t bcl_handle_vbat(int irq, void *data)
{
	int thresh_value, ret;
	struct bcl_peripheral_data *perph_data = data;

	mutex_lock(&perph_data->state_trans_lock);
	if (perph_data->state == BCL_PARAM_MONITOR) {
		ret = perph_data->read_max(&perph_data->trip_val);
		if (ret) {
			pr_err("Error reading max/min reg. err:%d\n", ret);
			goto exit_intr;
		}
		ret = perph_data->clear_max();
		if (ret)
			pr_err("Error clearing max/min reg. err:%d\n", ret);
		thresh_value = perph_data->low_trip;
		convert_adc_to_vbat_val(&thresh_value);
		if (perph_data->trip_val > thresh_value) {
			pr_debug("False vbat min trip. vbat:%d vbat_thresh_val:%d\n",
				perph_data->trip_val, thresh_value);
			goto exit_intr;
		}
		pr_debug("Vbat reached Low trip. vbat:%d\n",
			perph_data->trip_val);
		disable_irq_nosync(perph_data->irq_num);
		perph_data->state = BCL_PARAM_POLLING;
		perph_data->ops.notify(perph_data->param_data,
			perph_data->trip_val, BCL_LOW_TRIP);
		schedule_delayed_work(&perph_data->poll_work,
			msecs_to_jiffies(perph_data->polling_delay_ms));
	}

exit_intr:
	mutex_unlock(&perph_data->state_trans_lock);

	return IRQ_HANDLED;
}

static int bcl_get_reg_addr(struct device_node *node, const char *name,
			    u16 *addr)
{
	u32 val;
	int idx, ret;

	idx = of_property_match_string(node, "reg-names", name);
	if (idx < 0)
		return idx;
	/* each entry is an address and a size */
	ret = of_property_read_u32_index(node, "reg", idx * 2, &val);
	if (!ret)
		*addr = val;
	return ret;
}

static int bcl_get_devicetree_data(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node;
	struct bcl_peripheral_data *v = &bcl_perph->param[BCL_PARAM_VOLTAGE];
	struct bcl_peripheral_data *i = &bcl_perph->param[BCL_PARAM_CURRENT];
	const struct {
		const char *key;
		int *dest;
	} conv[] = {
		{ "qcom,vbat-scaling-factor", &v->scaling_factor },
		{ "qcom,vbat-gain-numerator", &v->gain_factor_num },
		{ "qcom,vbat-gain-denominator", &v->gain_factor_den },
		{ "qcom,ibat-scaling-factor", &i->scaling_factor },
		{ "qcom,ibat-offset-numerator", &i->offset_factor_num },
		{ "qcom,ibat-offset-denominator", &i->offset_factor_den },
		{ "qcom,ibat-gain-numerator", &i->gain_factor_num },
		{ "qcom,ibat-gain-denominator", &i->gain_factor_den },
		{ "qcom,vbat-polling-delay-ms", (int *)&v->polling_delay_ms },
		{ "qcom,ibat-polling-delay-ms", (int *)&i->polling_delay_ms },
	};
	int n, ret;

	ret = bcl_get_reg_addr(node, "fg_user_adc", &bcl_perph->base_addr);
	if (ret) {
		dev_err(&pdev->dev, "No fg_user_adc registers found\n");
		return ret;
	}
	bcl_get_reg_addr(node, "pon_spare", &bcl_perph->pon_spare_addr);

	v->irq_num = platform_get_irq_byname(pdev, BCL_VBAT_INT_NAME);
	if (v->irq_num < 0)
		return v->irq_num;
	i->irq_num = platform_get_irq_byname(pdev, BCL_IBAT_INT_NAME);
	if (i->irq_num < 0)
		return i->irq_num;

	for (n = 0; n < ARRAY_SIZE(conv); n++) {
		ret = of_property_read_u32(node, conv[n].key,
					   (u32 *)conv[n].dest);
		if (ret) {
			dev_err(&pdev->dev, "Error reading key:%s. err:%d\n",
				conv[n].key, ret);
			return ret;
		}
	}
	of_property_read_u32(node, "qcom,inhibit-derating-ua",
			     (u32 *)&i->inhibit_derating_ua);

	return 0;
}

static int bcl_calibrate(void)
{
	int ret;
	u8 i_src = 0, val = 0;

	ret = bcl_read_register(BCL_I_SENSE_SRC, &i_src);
	if (ret)
		return ret;

	ret = bcl_read_register((i_src & 0x01) ? BCL_I_GAIN_RSENSE
		: BCL_I_GAIN_BATFET, &val);
	if (ret)
		return ret;
	bcl_perph->param[BCL_PARAM_CURRENT].gain = (int8_t)val;
	ret = bcl_read_register((i_src & 0x01) ? BCL_I_OFFSET_RSENSE
		: BCL_I_OFFSET_BATFET, &val);
	if (ret)
		return ret;
	bcl_perph->param[BCL_PARAM_CURRENT].offset = (int8_t)val;
	ret = bcl_read_register(BCL_V_GAIN_BAT, &val);
	if (ret)
		return ret;
	bcl_perph->param[BCL_PARAM_VOLTAGE].gain = (int8_t)val;

	if (((i_src & 0x01) != bcl_perph->i_src) && bcl_perph->enabled) {
		bcl_set_low_vbat(bcl_perph->param[BCL_PARAM_VOLTAGE].low_trip);
		bcl_set_high_ibat(bcl_perph->param[BCL_PARAM_CURRENT]
				  .high_trip);
		bcl_perph->i_src = i_src;
	}

	return 0;
}

static void bcl_external_power_changed(struct power_supply *psy)
{
	struct power_supply *bms_psy;
	int ret;

	if (calibration_done || !bcl_perph)
		return;

	bms_psy = power_supply_get_by_name("bms");
	if (!bms_psy)
		return;
	power_supply_put(bms_psy);

	calibration_done = true;
	ret = bcl_calibrate();
	if (ret)
		pr_err("Could not read calibration values. err:%d\n", ret);
}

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
	.name = "fg_adc",
	.type = POWER_SUPPLY_TYPE_BMS,
	.properties = bcl_psy_properties,
	.num_properties = ARRAY_SIZE(bcl_psy_properties),
	.get_property = bcl_psy_get_property,
	.external_power_changed = bcl_external_power_changed,
};

static int bcl_update_data(void)
{
	struct bcl_peripheral_data *v = &bcl_perph->param[BCL_PARAM_VOLTAGE];
	struct bcl_peripheral_data *i = &bcl_perph->param[BCL_PARAM_CURRENT];

	mutex_init(&v->state_trans_lock);
	mutex_init(&i->state_trans_lock);
	INIT_DELAYED_WORK(&v->poll_work, bcl_poll_vbat_high);
	INIT_DELAYED_WORK(&i->poll_work, bcl_poll_ibat_low);

	v->ops.read = bcl_read_vbat;
	v->ops.get_high_trip = bcl_read_vbat_high_trip;
	v->ops.get_low_trip = bcl_read_vbat_low_trip;
	v->ops.set_high_trip = bcl_set_high_vbat;
	v->ops.set_low_trip = bcl_set_low_vbat;
	v->ops.enable = bcl_monitor_enable;
	v->ops.disable = bcl_monitor_disable;
	v->read_max = bcl_read_vbat_min;
	v->clear_max = bcl_clear_vbat_min;

	i->ops.read = bcl_read_ibat;
	i->ops.get_high_trip = bcl_read_ibat_high_trip;
	i->ops.get_low_trip = bcl_read_ibat_low_trip;
	i->ops.set_high_trip = bcl_set_high_ibat;
	i->ops.set_low_trip = bcl_set_low_ibat;
	i->ops.enable = bcl_monitor_enable;
	i->ops.disable = bcl_monitor_disable;
	i->read_max = bcl_read_ibat_max;
	i->clear_max = bcl_clear_ibat_max;

	v->param_data = msm_bcl_register_param(BCL_PARAM_VOLTAGE, &v->ops,
					       "vbat");
	if (!v->param_data)
		return -ENODEV;
	i->param_data = msm_bcl_register_param(BCL_PARAM_CURRENT, &i->ops,
					       "ibat");
	if (!i->param_data)
		return -ENODEV;

	return 0;
}

static int bcl_request_irq(struct bcl_peripheral_data *data,
			   irq_handler_t handler, unsigned long trigger,
			   const char *name)
{
	/*
	 * BCL is enabled by default in hardware. Keep the interrupt off
	 * until a valid threshold is set.
	 */
	irq_set_status_flags(data->irq_num, IRQ_NOAUTOEN);
	return devm_request_threaded_irq(bcl_perph->dev, data->irq_num, NULL,
					 handler, trigger | IRQF_ONESHOT,
					 name, data);
}

static int bcl_probe(struct platform_device *pdev)
{
	struct power_supply_config cfg = {};
	int ret, n;

	bcl_perph = devm_kzalloc(&pdev->dev, sizeof(*bcl_perph), GFP_KERNEL);
	if (!bcl_perph)
		return -ENOMEM;
	bcl_perph->dev = &pdev->dev;
	bcl_perph->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!bcl_perph->regmap) {
		ret = -ENODEV;
		goto bcl_probe_exit;
	}

	ret = bcl_get_devicetree_data(pdev);
	if (ret)
		goto bcl_probe_exit;
	ret = bcl_calibrate();
	if (ret)
		goto bcl_probe_exit;

	ret = bcl_update_data();
	if (ret) {
		pr_err("Update data failed. err:%d\n", ret);
		goto bcl_probe_exit;
	}

	ret = bcl_request_irq(&bcl_perph->param[BCL_PARAM_VOLTAGE],
			      bcl_handle_vbat, IRQF_TRIGGER_RISING,
			      "bcl_vbat_interrupt");
	if (ret) {
		dev_err(&pdev->dev, "Error requesting VBAT irq. err:%d\n", ret);
		goto bcl_probe_exit;
	}
	ret = bcl_request_irq(&bcl_perph->param[BCL_PARAM_CURRENT],
			      bcl_handle_ibat, IRQF_TRIGGER_RISING,
			      "bcl_ibat_interrupt");
	if (ret) {
		dev_err(&pdev->dev, "Error requesting IBAT irq. err:%d\n", ret);
		goto bcl_probe_exit;
	}

	ret = bcl_write_register(BCL_MONITOR_EN, BIT(7));
	if (ret)
		goto bcl_probe_exit;

	bcl_psy = devm_power_supply_register(&pdev->dev, &bcl_psy_desc, &cfg);
	if (IS_ERR(bcl_psy)) {
		ret = PTR_ERR(bcl_psy);
		dev_err(&pdev->dev, "Unable to register fg_adc rc = %d\n", ret);
		goto bcl_probe_exit;
	}

	return 0;

bcl_probe_exit:
	for (ret = ret ?: -ENODEV, n = 0; n < BCL_PARAM_MAX; n++)
		if (bcl_perph->param[n].param_data)
			msm_bcl_unregister_param(bcl_perph->param[n].param_data);
	bcl_perph = NULL;
	return ret;
}

static const struct of_device_id bcl_match[] = {
	{ .compatible = "qcom,msm-bcl" },
	{},
};

static struct platform_driver bcl_driver = {
	.probe = bcl_probe,
	.driver = {
		.name = BCL_DRIVER_NAME,
		.of_match_table = bcl_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(bcl_driver);
