// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S2MPU06 charger driver (minimal mainline port).
 *
 * Register addresses and init sequence taken from the Samsung 3.18 vendor
 * driver (drivers/power/s2mpu06_charger.c) and its s2mpu06_charger.h.
 * Only enables charging with fixed limits and reports the input status;
 * cable-type detection (MUIC) is not ported.
 */
#include <linux/mfd/samsung/s2mpu06.h>
#include <linux/mfd/samsung/s2mpu06-private.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>

#define CHG_REG_STATUS1		0x09
#define CHG_REG_CTRL1		0x0D	/* input current limit (10 mA/step) */
#define CHG_REG_CTRL2		0x0E	/* float voltage 0x60 = 3600 mV, 10 mV/step */
#define CHG_REG_CTRL3		0x0F	/* CHG_MODE in bits 5:4 */
#define CHG_REG_CTRL4		0x10	/* bit0: charge timer enable */
#define CHG_REG_CTRL5		0x11	/* IVR level */
#define CHG_REG_CTRL8		0x14	/* bit7: EN_BST_ST_DN */
#define CHG_REG_CTRL9		0x15	/* topoff current */
#define CHG_REG_CTRL10		0x16	/* fast charge current, (mA-160)/20 */
#define CHG_REG_CTRL16		0x1C	/* bit6: charging protection */

#define STATUS1_CHGVIN		BIT(2)	/* valid charger input */
#define STATUS1_CHARGING	BIT(5)	/* CHG_STS */
#define STATUS1_CHG_DONE	BIT(4)	/* EOC */

#define CHG_MODE_SHIFT		4
#define CHG_MODE_MASK		(3 << CHG_MODE_SHIFT)
#define CHG_MODE_EN		1

#define S2MPU06_IVR_4400MV	0xA8

/* Same defaults as stock j2corelte dtsi: 900 mA in, 1000 mA fast charge, 4.3 V */
#define INPUT_LIMIT_MA		1000
#define FAST_CHARGE_MA		1000
#define FLOAT_VOLTAGE_MV	4300
#define TOPOFF_MA		260

struct s2mpu06_chg {
	struct i2c_client *i2c;
	struct power_supply *psy;
};

/* SPEEDY addresses a register as (block << 8) | reg in a single message,
 * same as the fuelgauge driver does; the MFD's smbus helpers do not work. */
static int chg_read8(struct i2c_client *i2c, u8 reg, u8 *val)
{
	struct i2c_msg msg = {
		.addr = ((i2c->addr & 0xf) << 8) | reg,
		.flags = I2C_M_RD,
		.len = 1,
		.buf = val,
	};

	return i2c_transfer(i2c->adapter, &msg, 1) == 1 ? 0 : -EIO;
}

static int chg_write8(struct i2c_client *i2c, u8 reg, u8 val)
{
	struct i2c_msg msg = {
		.addr = ((i2c->addr & 0xf) << 8) | reg,
		.flags = 0,
		.len = 1,
		.buf = &val,
	};

	return i2c_transfer(i2c->adapter, &msg, 1) == 1 ? 0 : -EIO;
}

static int chg_update(struct s2mpu06_chg *chg, u8 reg, u8 val, u8 mask)
{
	u8 old;
	int ret = chg_read8(chg->i2c, reg, &old);

	if (ret)
		return ret;
	return chg_write8(chg->i2c, reg, (old & ~mask) | (val & mask));
}

static int chg_init_hw(struct s2mpu06_chg *chg)
{
	struct i2c_client *i2c = chg->i2c;
	int ret;

	/* Disable charge timer, boost shutdown, charging protection bit */
	ret = chg_update(chg, CHG_REG_CTRL4, 0x00, 0x01);
	if (ret)
		return ret;
	ret = chg_update(chg, CHG_REG_CTRL8, 0x00, 0x80);
	if (ret)
		return ret;
	ret = chg_update(chg, CHG_REG_CTRL16, 0x00, 0x40);
	if (ret)
		return ret;

	/* Early CV protection, as in vendor init */
	ret = chg_write8(i2c, 0x50, 0x84);
	if (ret)
		return ret;
	ret = chg_write8(i2c, 0x3C, 0x0D);
	if (ret)
		return ret;
	ret = chg_write8(i2c, 0x4B, 0xFA);
	if (ret)
		return ret;

	ret = chg_write8(i2c, CHG_REG_CTRL5, S2MPU06_IVR_4400MV);
	if (ret)
		return ret;
	ret = chg_write8(i2c, CHG_REG_CTRL1, INPUT_LIMIT_MA / 10);
	if (ret)
		return ret;
	ret = chg_write8(i2c, CHG_REG_CTRL2,
				(FLOAT_VOLTAGE_MV - 3600) / 10 + 0x60);
	if (ret)
		return ret;
	ret = chg_update(chg, CHG_REG_CTRL10,
			 (FAST_CHARGE_MA - 160) / 20, 0x7F);
	if (ret)
		return ret;
	ret = chg_update(chg, CHG_REG_CTRL9, (TOPOFF_MA - 90) / 10 + 1, 0x7F);
	if (ret)
		return ret;

	return chg_update(chg, CHG_REG_CTRL3, CHG_MODE_EN << CHG_MODE_SHIFT,
			  CHG_MODE_MASK);
}

static int s2mpu06_chg_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct s2mpu06_chg *chg = power_supply_get_drvdata(psy);
	u8 sts;
	int ret;

	ret = chg_read8(chg->i2c, CHG_REG_STATUS1, &sts);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = !!(sts & STATUS1_CHGVIN);
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (sts & STATUS1_CHARGING)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (sts & STATUS1_CHG_DONE)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (sts & STATUS1_CHGVIN)
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum power_supply_property s2mpu06_chg_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
};

static const struct power_supply_desc s2mpu06_chg_desc = {
	.name		= "usb",
	.type		= POWER_SUPPLY_TYPE_USB,
	.properties	= s2mpu06_chg_props,
	.num_properties	= ARRAY_SIZE(s2mpu06_chg_props),
	.get_property	= s2mpu06_chg_get_property,
};

static int s2mpu06_chg_probe(struct platform_device *pdev)
{
	struct s2mpu06_dev *mfd = dev_get_drvdata(pdev->dev.parent);
	struct power_supply_config cfg = { };
	struct s2mpu06_chg *chg;
	int ret;

	if (!mfd || !mfd->charger)
		return -ENODEV;

	chg = devm_kzalloc(&pdev->dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;
	chg->i2c = mfd->charger;
	cfg.drv_data = chg;

	ret = chg_init_hw(chg);
	if (ret)
		dev_warn(&pdev->dev, "charger init failed: %d\n", ret);

	chg->psy = devm_power_supply_register(&pdev->dev, &s2mpu06_chg_desc,
					      &cfg);
	return PTR_ERR_OR_ZERO(chg->psy);
}

static struct platform_driver s2mpu06_chg_driver = {
	.probe = s2mpu06_chg_probe,
	.driver = {
		.name = "s2mpu06-charger",
	},
};
module_platform_driver(s2mpu06_chg_driver);

MODULE_DESCRIPTION("Samsung S2MPU06 charger driver");
MODULE_LICENSE("GPL");
