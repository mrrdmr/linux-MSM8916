// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2023, Nikita Travkin <nikita@trvn.ru>
 */

#include <linux/errno.h>
#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/timekeeping.h>

#define PM8916_PERPH_TYPE 0x04
#define PM8916_BMS_VM_TYPE 0x020D

#define PM8916_SEC_ACCESS 0xD0
#define PM8916_SEC_MAGIC 0xA5

#define PM8916_BMS_VM_STATUS1 0x08
#define PM8916_BMS_VM_FSM_STATE(x) (((x) & 0b00111000) >> 3)
#define PM8916_BMS_VM_FSM_STATE_S2 0x2

#define PM8916_BMS_VM_MODE_CTL 0x40
#define PM8916_BMS_VM_MODE_FORCE_S3 (BIT(0) | BIT(1))
#define PM8916_BMS_VM_MODE_NORMAL (BIT(1) | BIT(3))

#define PM8916_BMS_VM_EN_CTL 0x46
#define PM8916_BMS_ENABLED BIT(7)

#define PM8916_BMS_VM_FIFO_LENGTH_CTL 0x47
#define PM8916_BMS_VM_S1_SAMPLE_INTERVAL_CTL 0x55
#define PM8916_BMS_VM_S2_SAMPLE_INTERVAL_CTL 0x56
#define PM8916_BMS_VM_S3_S7_OCV_DATA0 0x6A
#define PM8916_BMS_VM_BMS_FIFO_REG_0_LSB 0xC0
#define PM8916_BMS_VM_DATA_CTL2 0x43
#define PM8916_BMS_VM_FIFO_CNT_SD_CLR BIT(2)

/*
 * Vbat LSB.  The BMS reports the battery through a 1/3 divider at
 * 97656 uV per bit, i.e. 97656 / 1000 * 3 = 292.97 uV per LSB.  The
 * downstream qpnp-vm-bms driver uses exactly that (V_PER_BIT_MUL_FACTOR
 * 97656 / V_PER_BIT_DIV_FACTOR 1000, then VBATT_MUL_FACTOR 3), and the
 * OCV table in the board DTS was measured against it -- so the two have
 * to agree or every capacity point is shifted.  Mainline used 300, which
 * reads 2.4 % high: a full 4.2 V pack showed up as 4.33 V (and tripped
 * the over-voltage health flag).  Measured on mifib-v12: gauge 4.299 V
 * vs 4.184 V at the connector, i.e. ~293 uV/LSB.
 */
#define PM8916_BMS_VM_VBAT_LSB_UV 293

/* Using only 1 fifo is broken in hardware */
#define PM8916_BMS_VM_FIFO_COUNT 2 /* 2 .. 8 */

#define PM8916_BMS_VM_S1_SAMPLE_INTERVAL 10
#define PM8916_BMS_VM_S2_SAMPLE_INTERVAL 10

/*
 * The hardware only captures a true open-circuit voltage while the system
 * is off or suspended.  A sample older than this is no longer
 * representative of the current state of charge.
 */
#define PM8916_BMS_VM_OCV_TIMEOUT_S 180

struct pm8916_bms_vm_battery {
	struct device *dev;
	struct power_supply *battery;
	struct power_supply_battery_info *info;
	struct regmap *regmap;
	unsigned int reg;
	unsigned int last_ocv;
	time64_t last_ocv_time;
	unsigned int vbat_now;
	unsigned int fake_ocv;
	struct iio_channel *batt_therm;
	int temp;
};

/*
 * The pack thermistor is wired to the PMIC VADC rather than to the BMS
 * block, so it has to be sampled separately.  The channel is optional: a
 * board that leaves "batt-therm" out of the BMS node simply does not get
 * a temperature and keeps using the room-temperature OCV table.
 */
static int pm8916_bms_vm_update_temp(struct pm8916_bms_vm_battery *bat)
{
	int temp, ret;

	if (!bat->batt_therm)
		return -ENODATA;

	/*
	 * iio_read_channel_processed() returns the IIO value type on success
	 * (IIO_VAL_INT == 1), not 0 -- testing it for non-zero discarded every
	 * good sample and left bat->temp at the 25000 placeholder.
	 */
	ret = iio_read_channel_processed(bat->batt_therm, &temp);
	if (ret < 0) {
		dev_warn_once(bat->dev, "battery thermistor read failed: %d\n", ret);
		return ret;
	}

	bat->temp = temp;
	return 0;
}

/*
 * The VM-BMS is voltage-only: there is no coulomb counter and no current
 * sense, so the state of charge has to be derived from the voltage.
 *
 * Prefer the OCV captured by the hardware while the system was off or
 * suspended; it is the only sample that is not distorted by the system
 * load.  Once it goes stale, fall back to the running voltage.  That one
 * sits below the true OCV while discharging, so the resulting capacity is
 * a conservative (low) estimate rather than an optimistic one.
 */
static int pm8916_bms_vm_get_ocv(struct pm8916_bms_vm_battery *bat)
{
	if (ktime_get_seconds() - bat->last_ocv_time <= PM8916_BMS_VM_OCV_TIMEOUT_S)
		return bat->last_ocv;

	return bat->vbat_now;
}

static int pm8916_bms_vm_battery_get_property(struct power_supply *psy,
					      enum power_supply_property psp,
					      union power_supply_propval *val)
{
	struct pm8916_bms_vm_battery *bat = power_supply_get_drvdata(psy);
	struct power_supply_battery_info *info = bat->info;
	int supplied;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		supplied = power_supply_am_i_supplied(psy);

		if (supplied < 0 && supplied != -ENODEV)
			return supplied;
		else if (supplied && supplied != -ENODEV) {
			union power_supply_propval charge = { 0 };

			/*
			 * The PM8916 LBC charger exposes a writable
			 * charge_enabled property; when it is off the battery
			 * is being *held* (the system rail is fed from VBUS via
			 * PSTG_EN) rather than actually charged.  Report that as
			 * "Not charging" instead of the misleading "Charging".
			 * If the supplier does not report the property we fall
			 * back to "Charging".
			 */
			if (power_supply_get_property_from_supplier(psy,
					POWER_SUPPLY_PROP_CHARGE_ENABLED,
					&charge) == 0 && !charge.intval)
				val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
			else
				val->intval = POWER_SUPPLY_STATUS_CHARGING;
		} else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;

	case POWER_SUPPLY_PROP_CAPACITY:
		/*
		 * A pack can be described without any OCV tables, in which case
		 * there is no way to map voltage to state of charge.  Report the
		 * value as unavailable instead of failing the read.
		 */
		if (!info->ocv_table[0])
			return -ENODATA;

		val->intval = power_supply_batinfo_ocv2cap(info,
							   pm8916_bms_vm_get_ocv(bat),
							   bat->temp / 1000);
		if (val->intval < 0)
			return val->intval;

		return 0;

	case POWER_SUPPLY_PROP_HEALTH:
		if (bat->vbat_now < info->voltage_min_design_uv)
			val->intval = POWER_SUPPLY_HEALTH_DEAD;
		else if (bat->vbat_now > info->voltage_max_design_uv)
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		return 0;


	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = bat->vbat_now;
		return 0;

	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		/*
		 * Hardware only reliably measures OCV when the system is off or suspended.
		 * We expose the last known OCV value on boot, invalidating it after
		 * PM8916_BMS_VM_OCV_TIMEOUT_S seconds.
		 */
		if (ktime_get_seconds() - bat->last_ocv_time > PM8916_BMS_VM_OCV_TIMEOUT_S)
			return -ENODATA;

		val->intval = bat->last_ocv;
		return 0;

	case POWER_SUPPLY_PROP_TEMP:
		if (!bat->batt_therm)
			return -ENODATA;

		/*
		 * Sample on demand: the VADC read sleeps, so doing it here (process
		 * context) is both safe and always fresh.  The FIFO IRQ still keeps
		 * bat->temp warm for the OCV->capacity conversion.
		 */
		pm8916_bms_vm_update_temp(bat);

		/* power_supply reports tenths of a degree Celsius */
		val->intval = bat->temp / 100;
		return 0;

	default:
		return -EINVAL;
	}
}

static enum power_supply_property pm8916_bms_vm_battery_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_HEALTH,
};

static irqreturn_t pm8916_bms_vm_fifo_update_done_irq(int irq, void *data)
{
	struct pm8916_bms_vm_battery *bat = data;
	struct power_supply_battery_info *info = bat->info;
	u16 vbat_data[PM8916_BMS_VM_FIFO_COUNT];
	int i, ret, delta = 0, loc_delta;
	unsigned int tmp = 0;
	int supplied;

	ret = regmap_bulk_read(bat->regmap, bat->reg + PM8916_BMS_VM_BMS_FIFO_REG_0_LSB,
			       &vbat_data, PM8916_BMS_VM_FIFO_COUNT * 2);
	if (ret)
		return IRQ_HANDLED;

	/* We assume that we don't charge if no charger is present */
	supplied = power_supply_am_i_supplied(bat->battery);
	if (supplied == -ENODEV)
		supplied = 0;
	else if (supplied < 0)
		return IRQ_HANDLED;

	for (i = 0; i < PM8916_BMS_VM_FIFO_COUNT; i++) {
		tmp = vbat_data[i] * PM8916_BMS_VM_VBAT_LSB_UV - 100000;

		loc_delta = tmp - bat->vbat_now;
		delta += loc_delta;
		bat->vbat_now = tmp;
	}

	/*
	 * The VM-BMS hardware only collects voltage data and the software
	 * has to process it to calculate the OCV and SoC. Hardware provides
	 * up to 8 averaged measurements for software to take in account.
	 *
	 * NOTE: Since VM-BMS is mostly implemented in software, OCV needs to be estimated.
	 * This driver makes some assumptions to estimate OCV from averaged VBAT measurements
	 * and initial OCV measurements taken on boot or while in suspend:
	 *
	 *  - When charger is online, ocv can only increase.
	 *  - When charger is offline, ocv can only decrease and ocv > vbat.
	 *  - ocv can't change more than 0.025v between the measurements.
	 *  - When charger is in CV mode (vbat = const vbat-max), ocv increases by
	 *    0.004v every measurement until it reaches vbat.
	 *
	 * Those assumptions give somewhat realistic estimation of ocv and capacity, though
	 * in some worst case scenarios it will perform poorly.
	 * Ideally proper BMS algorithm should be implemented in userspace.
	 */

	if ((supplied && delta > 0) || (!supplied && delta < 0))
		if (abs(delta) < 25000) /* 0.025v */
			bat->fake_ocv += delta;

	if (!supplied && bat->fake_ocv < bat->vbat_now)
		bat->fake_ocv = bat->vbat_now;

	regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_STATUS1, 0);
	regmap_read(bat->regmap, bat->reg + PM8916_BMS_VM_STATUS1, &tmp);

	if (PM8916_BMS_VM_FSM_STATE(tmp) == PM8916_BMS_VM_FSM_STATE_S2 &&
	    bat->fake_ocv < bat->vbat_now - 10000 /* 0.01v */) {
		bat->fake_ocv += 4000; /* 0.004v */
	}

	if (supplied && bat->fake_ocv > info->voltage_max_design_uv)
		bat->fake_ocv = info->voltage_max_design_uv;

	/*
	 * Release the FIFO latch.  FIFO_CNT_SD stays set until it is
	 * cleared here, and while it is set the BMS does not signal
	 * another "fifo update done" -- the first sample after probe
	 * would be the only one ever taken, freezing vbat_now (and the
	 * capacity derived from it) for the rest of the boot.
	 */
	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_DATA_CTL2,
		   PM8916_BMS_VM_FIFO_CNT_SD_CLR);
	if (ret)
		dev_warn_once(bat->dev, "failed to clear BMS FIFO: %d\n", ret);

	pm8916_bms_vm_update_temp(bat);

	power_supply_changed(bat->battery);

	return IRQ_HANDLED;
}

static const struct power_supply_desc pm8916_bms_vm_battery_psy_desc = {
	.name = "pm8916-bms-vm",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pm8916_bms_vm_battery_properties,
	.num_properties = ARRAY_SIZE(pm8916_bms_vm_battery_properties),
	.get_property = pm8916_bms_vm_battery_get_property,
};

static int pm8916_bms_vm_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pm8916_bms_vm_battery *bat;
	struct power_supply_config psy_cfg = {};
	int ret, irq;
	unsigned int tmp;

	bat = devm_kzalloc(dev, sizeof(*bat), GFP_KERNEL);
	if (!bat)
		return -ENOMEM;

	bat->dev = dev;
	bat->temp = 25000; /* assume room temperature until measured */

	bat->batt_therm = devm_iio_channel_get(dev, "batt-therm");
	if (IS_ERR(bat->batt_therm)) {
		if (PTR_ERR(bat->batt_therm) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(bat->batt_therm),
					     "Unable to get battery thermistor\n");
		bat->batt_therm = NULL;
	}

	bat->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!bat->regmap)
		return -ENODEV;

	ret = device_property_read_u32(dev, "reg", &bat->reg);
	if (ret < 0)
		return -EINVAL;

	ret = regmap_bulk_read(bat->regmap, bat->reg + PM8916_PERPH_TYPE, &tmp, 2);
	if (ret)
		goto comm_error;

	if (tmp != PM8916_BMS_VM_TYPE)
		return dev_err_probe(dev, -ENODEV, "Device reported wrong type: 0x%X\n", tmp);

	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_S1_SAMPLE_INTERVAL_CTL,
			   PM8916_BMS_VM_S1_SAMPLE_INTERVAL);
	if (ret)
		goto comm_error;
	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_S2_SAMPLE_INTERVAL_CTL,
			   PM8916_BMS_VM_S2_SAMPLE_INTERVAL);
	if (ret)
		goto comm_error;
	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_FIFO_LENGTH_CTL,
			   PM8916_BMS_VM_FIFO_COUNT << 4 | PM8916_BMS_VM_FIFO_COUNT);
	if (ret)
		goto comm_error;
	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_BMS_VM_EN_CTL, PM8916_BMS_ENABLED);
	if (ret)
		goto comm_error;

	/*
	 * Release a latch inherited from a previous boot.  FIFO_CNT_SD lives
	 * in the PMIC, which keeps running across a Linux reboot, so a unit
	 * that ever ran a kernel without the handler-side clear comes up with
	 * the bit already set -- and while it is set the block raises no
	 * fifo_update_done, so the handler (the only place that clears it)
	 * never runs.  Clear it once here so the next sample can interrupt.
	 */
	ret = regmap_write(bat->regmap, bat->reg + PM8916_BMS_VM_DATA_CTL2,
			   PM8916_BMS_VM_FIFO_CNT_SD_CLR);
	if (ret)
		goto comm_error;

	ret = regmap_bulk_read(bat->regmap,
			       bat->reg + PM8916_BMS_VM_S3_S7_OCV_DATA0, &tmp, 2);
	if (ret)
		goto comm_error;

	bat->last_ocv_time = ktime_get_seconds();
	bat->last_ocv = tmp * PM8916_BMS_VM_VBAT_LSB_UV;
	bat->vbat_now = bat->last_ocv;
	bat->fake_ocv = bat->last_ocv;

	pm8916_bms_vm_update_temp(bat);

	psy_cfg.drv_data = bat;
	psy_cfg.fwnode = dev_fwnode(dev);

	bat->battery = devm_power_supply_register(dev, &pm8916_bms_vm_battery_psy_desc, &psy_cfg);
	if (IS_ERR(bat->battery))
		return dev_err_probe(dev, PTR_ERR(bat->battery), "Unable to register battery\n");

	ret = power_supply_get_battery_info(bat->battery, &bat->info);
	if (ret)
		return dev_err_probe(dev, ret, "Unable to get battery info\n");

	irq = platform_get_irq_byname(pdev, "fifo");
	if (irq < 0)
		return irq;

	ret = devm_request_threaded_irq(dev, irq, NULL, pm8916_bms_vm_fifo_update_done_irq,
					IRQF_ONESHOT, "pm8916_vm_bms", bat);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, bat);

	return 0;

comm_error:
	return dev_err_probe(dev, ret, "Unable to communicate with device\n");
}

static int pm8916_bms_vm_battery_suspend(struct platform_device *pdev, pm_message_t state)
{
	struct pm8916_bms_vm_battery *bat = platform_get_drvdata(pdev);
	int ret;

	/*
	 * Due to a hardware quirk the FSM doesn't switch states normally.
	 * Instead we unlock the debug registers and force S3 (Measure OCV/Sleep)
	 * mode every time we suspend.
	 */

	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_SEC_ACCESS, PM8916_SEC_MAGIC);
	if (ret)
		goto error;
	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_BMS_VM_MODE_CTL, PM8916_BMS_VM_MODE_FORCE_S3);
	if (ret)
		goto error;

	return 0;

error:
	dev_err(bat->dev, "Failed to force S3 mode: %pe\n", ERR_PTR(ret));
	return ret;
}

static int pm8916_bms_vm_battery_resume(struct platform_device *pdev)
{
	struct pm8916_bms_vm_battery *bat = platform_get_drvdata(pdev);
	int ret;
	unsigned int tmp;

	ret = regmap_bulk_read(bat->regmap,
			       bat->reg + PM8916_BMS_VM_S3_S7_OCV_DATA0, &tmp, 2);

	bat->last_ocv_time = ktime_get_seconds();
	bat->last_ocv = tmp * PM8916_BMS_VM_VBAT_LSB_UV;
	bat->fake_ocv = bat->last_ocv;

	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_SEC_ACCESS, PM8916_SEC_MAGIC);
	if (ret)
		goto error;
	ret = regmap_write(bat->regmap,
			   bat->reg + PM8916_BMS_VM_MODE_CTL, PM8916_BMS_VM_MODE_NORMAL);
	if (ret)
		goto error;

	return 0;

error:
	dev_err(bat->dev, "Failed to return normal mode: %pe\n", ERR_PTR(ret));
	return ret;
}

static const struct of_device_id pm8916_bms_vm_battery_of_match[] = {
	{ .compatible = "qcom,pm8916-bms-vm", },
	{}
};
MODULE_DEVICE_TABLE(of, pm8916_bms_vm_battery_of_match);

static struct platform_driver pm8916_bms_vm_battery_driver = {
	.driver = {
		.name = "pm8916-bms-vm",
		.of_match_table = pm8916_bms_vm_battery_of_match,
	},
	.probe = pm8916_bms_vm_battery_probe,
	.suspend = pm8916_bms_vm_battery_suspend,
	.resume = pm8916_bms_vm_battery_resume,
};
module_platform_driver(pm8916_bms_vm_battery_driver);

MODULE_DESCRIPTION("pm8916 BMS-VM driver");
MODULE_AUTHOR("Nikita Travkin <nikita@trvn.ru>");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
