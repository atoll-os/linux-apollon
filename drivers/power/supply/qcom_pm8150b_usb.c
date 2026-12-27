// SPDX-License-Identifier: GPL-2.0-only
/*
 * What the charger of the PM8150B reports, and nothing else: whether USB
 * gives power, and in which phase the charge is. No charger register is
 * written, so the charge itself stays as the bootloader set it up.
 *
 * For boards on which the charger driver was not tried yet. Without any of
 * the two there is no supply that says "plugged in", and the fuel gauge can
 * only guess from the sign of the current, which flips about zero.
 */
#include <linux/bits.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>

#define BATTERY_CHARGER_STATUS_1	0x06
#define BATTERY_CHARGER_STATUS_MASK	GENMASK(2, 0)
#define USBIN_INT_RT_STS		0x310
#define USBIN_PLUGIN_RT_STS_BIT		BIT(4)

enum charger_phase {
	TRICKLE_CHARGE = 0,
	PRE_CHARGE,
	FAST_CHARGE,
	FULLON_CHARGE,
	TAPER_CHARGE,
	TERMINATE_CHARGE,
	INHIBIT_CHARGE,
	DISABLE_CHARGE,
};

struct pm8150b_usb {
	struct regmap *regmap;
	struct power_supply *psy;
	u32 base;
};

static const enum power_supply_property pm8150b_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
};

static int pm8150b_usb_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct pm8150b_usb *usb = power_supply_get_drvdata(psy);
	unsigned int stat;
	bool online;
	int ret;

	ret = regmap_read(usb->regmap, usb->base + USBIN_INT_RT_STS, &stat);
	if (ret)
		return ret;
	online = stat & USBIN_PLUGIN_RT_STS_BIT;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = online;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		if (!online) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			return 0;
		}
		ret = regmap_read(usb->regmap,
				  usb->base + BATTERY_CHARGER_STATUS_1, &stat);
		if (ret)
			return ret;
		switch (stat & BATTERY_CHARGER_STATUS_MASK) {
		case TERMINATE_CHARGE:
		case INHIBIT_CHARGE:
			val->intval = POWER_SUPPLY_STATUS_FULL;
			break;
		case DISABLE_CHARGE:
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
			break;
		default:
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		}
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc pm8150b_usb_desc = {
	.name = "pm8150b-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = pm8150b_usb_props,
	.num_properties = ARRAY_SIZE(pm8150b_usb_props),
	.get_property = pm8150b_usb_get_property,
};

static irqreturn_t pm8150b_usb_changed(int irq, void *data)
{
	struct pm8150b_usb *usb = data;

	power_supply_changed(usb->psy);
	return IRQ_HANDLED;
}

static int pm8150b_usb_probe(struct platform_device *pdev)
{
	static const char * const irqs[] = { "usbin-plugin", "chg-state-change" };
	struct power_supply_config config = {};
	struct device *dev = &pdev->dev;
	struct pm8150b_usb *usb;
	int i, irq, ret;

	usb = devm_kzalloc(dev, sizeof(*usb), GFP_KERNEL);
	if (!usb)
		return -ENOMEM;

	usb->regmap = dev_get_regmap(dev->parent, NULL);
	if (!usb->regmap)
		return dev_err_probe(dev, -ENODEV, "no regmap\n");

	ret = device_property_read_u32(dev, "reg", &usb->base);
	if (ret)
		return dev_err_probe(dev, ret, "no base address\n");

	config.drv_data = usb;
	config.fwnode = dev_fwnode(dev);
	usb->psy = devm_power_supply_register(dev, &pm8150b_usb_desc, &config);
	if (IS_ERR(usb->psy))
		return dev_err_probe(dev, PTR_ERR(usb->psy),
				     "power supply not registered\n");

	for (i = 0; i < ARRAY_SIZE(irqs); i++) {
		irq = platform_get_irq_byname(pdev, irqs[i]);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL,
						pm8150b_usb_changed,
						IRQF_ONESHOT, irqs[i], usb);
		if (ret)
			return dev_err_probe(dev, ret, "no interrupt %s\n",
					     irqs[i]);
	}

	platform_set_drvdata(pdev, usb);
	return 0;
}

/* The cable may have come or gone meanwhile; its interrupt wakes nobody */
static int pm8150b_usb_resume(struct device *dev)
{
	struct pm8150b_usb *usb = dev_get_drvdata(dev);

	power_supply_changed(usb->psy);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pm8150b_usb_pm_ops, NULL, pm8150b_usb_resume);

static const struct of_device_id pm8150b_usb_of_match[] = {
	{ .compatible = "atoll,pm8150b-usb-monitor" },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8150b_usb_of_match);

static struct platform_driver pm8150b_usb_driver = {
	.probe = pm8150b_usb_probe,
	.driver = {
		.name = "pm8150b-usb",
		.of_match_table = pm8150b_usb_of_match,
		.pm = pm_sleep_ptr(&pm8150b_usb_pm_ops),
	},
};
module_platform_driver(pm8150b_usb_driver);

MODULE_DESCRIPTION("Reads the USB input and charge state of the PM8150B");
MODULE_LICENSE("GPL");
