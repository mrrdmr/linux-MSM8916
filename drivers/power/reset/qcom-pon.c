// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2017-18 Linaro Limited

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/reboot-mode.h>
#include <linux/regmap.h>

#include "msm-poweroff.h"

#define PON_SOFT_RB_SPARE		0x8f

#define GEN1_REASON_SHIFT		2
#define GEN2_REASON_SHIFT		1

#define NO_REASON_SHIFT			0

struct pm8916_pon {
	struct device *dev;
	struct regmap *regmap;
	u32 baseaddr;
	struct reboot_mode_driver reboot_mode;
	long reason_shift;
};

#define QPNP_PON_REVISION2_OFF		0x01
#define QPNP_PON_WD_RST_S2_CTL2	0x57
#define QPNP_PON_PS_HOLD_RST_CTL	0x5A
#define QPNP_PON_PS_HOLD_RST_CTL2	0x5B
#define QPNP_PON_RESET_EN		BIT(7)
#define QPNP_PON_POWER_OFF_MASK		0x0F
#define PON_POWER_OFF_WARM_RESET	0x01
#define QPNP_PON_WD_EN			BIT(7)

static int pm8916_pon_configure_warm_reset(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct pm8916_pon *pon;
	u32 rev2 = 0;
	u32 rst_en_reg;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "qcom,pm8916-pon");
	if (!np)
		return -ENODEV;

	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;

	pon = platform_get_drvdata(pdev);
	if (!pon || !pon->regmap) {
		put_device(&pdev->dev);
		return -ENODEV;
	}

	ret = regmap_read(pon->regmap,
			  pon->baseaddr + QPNP_PON_REVISION2_OFF,
			  &rev2);
	if (ret) {
		put_device(&pdev->dev);
		return ret;
	}

	/*
	 * lk2nd pm8x41_reset_configure() sequence:
	 *   PON_PS_HOLD_RESET_CTL2 = 0x0     (disable, addr 0x85B)
	 *   udelay(300)
	 *   PON_PS_HOLD_RESET_CTL  = 0x01    (warm reset, addr 0x85A)
	 *   PON_PS_HOLD_RESET_CTL2 = BIT(7)  (re-enable)
	 * For rev0 PMICs, CTL holds both enable and mode bits.
	 */
	rst_en_reg = (rev2 == 0) ?
		     (pon->baseaddr + QPNP_PON_PS_HOLD_RST_CTL) :
		     (pon->baseaddr + QPNP_PON_PS_HOLD_RST_CTL2);

	ret = regmap_update_bits(pon->regmap, rst_en_reg, QPNP_PON_RESET_EN, 0);
	if (ret) {
		put_device(&pdev->dev);
		return ret;
	}

	udelay(300);

	ret = regmap_update_bits(pon->regmap,
			pon->baseaddr + QPNP_PON_PS_HOLD_RST_CTL,
			QPNP_PON_POWER_OFF_MASK, PON_POWER_OFF_WARM_RESET);
	if (ret) {
		put_device(&pdev->dev);
		return ret;
	}

	ret = regmap_update_bits(pon->regmap, rst_en_reg,
				 QPNP_PON_RESET_EN, QPNP_PON_RESET_EN);
	if (ret) {
		put_device(&pdev->dev);
		return ret;
	}

	/* Clear PON watchdog (lk2nd: pm8x41_clear_pmic_watchdog -> REG_WRITE(0x857,0)) */
	ret = regmap_update_bits(pon->regmap,
			pon->baseaddr + QPNP_PON_WD_RST_S2_CTL2,
			QPNP_PON_WD_EN, 0);

	put_device(&pdev->dev);
	return ret;
}

static int pm8916_reboot_mode_write(struct reboot_mode_driver *reboot,
				    unsigned int magic)
{
	struct pm8916_pon *pon = container_of
			(reboot, struct pm8916_pon, reboot_mode);
	int ret;

	ret = regmap_update_bits(pon->regmap,
				 pon->baseaddr + PON_SOFT_RB_SPARE,
				 GENMASK(7, pon->reason_shift),
				 magic << pon->reason_shift);
	if (ret < 0)
		dev_err(pon->dev, "update reboot mode bits failed\n");

	return ret;
}

static int pm8916_pon_probe(struct platform_device *pdev)
{
	struct pm8916_pon *pon;
	long reason_shift;
	int error;

	pon = devm_kzalloc(&pdev->dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;

	pon->dev = &pdev->dev;

	pon->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!pon->regmap) {
		dev_err(&pdev->dev, "failed to locate regmap\n");
		return -ENODEV;
	}

	error = of_property_read_u32(pdev->dev.of_node, "reg",
				     &pon->baseaddr);
	if (error)
		return error;

	reason_shift = (long)of_device_get_match_data(&pdev->dev);

	if (reason_shift != NO_REASON_SHIFT) {
		pon->reboot_mode.dev = &pdev->dev;
		pon->reason_shift = reason_shift;
		pon->reboot_mode.write = pm8916_reboot_mode_write;
		error = devm_reboot_mode_register(&pdev->dev, &pon->reboot_mode);
		if (error) {
			dev_err(&pdev->dev, "can't register reboot mode\n");
			return error;
		}
	}

	platform_set_drvdata(pdev, pon);

	/* Register warm-reset callback with msm-poweroff for EDL reboot */
	msm_poweroff_register_pon_fn(pm8916_pon_configure_warm_reset);

	return devm_of_platform_populate(&pdev->dev);
}

static const struct of_device_id pm8916_pon_id_table[] = {
	{ .compatible = "qcom,pm8916-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8941-pon", .data = (void *)NO_REASON_SHIFT },
	{ .compatible = "qcom,pms405-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8998-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmk8350-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8916_pon_id_table);

static struct platform_driver pm8916_pon_driver = {
	.probe = pm8916_pon_probe,
	.driver = {
		.name = "pm8916-pon",
		.of_match_table = pm8916_pon_id_table,
	},
};
module_platform_driver(pm8916_pon_driver);

MODULE_DESCRIPTION("pm8916 Power On driver");
MODULE_LICENSE("GPL v2");
