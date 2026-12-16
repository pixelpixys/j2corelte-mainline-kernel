// SPDX-License-Identifier: GPL-2.0
/*
 * Fuel gauge of the S2MPU06 PMIC on Exynos 7570 boards (Galaxy J2 Core).
 *
 * Samsung's vendor driver feeds its sec_battery framework with a dozen
 * properties; a desktop only needs the charge level and the current direction,
 * so this reads the gauge registers directly.  Register numbers and scaling
 * come from the vendor driver drivers/power/s2mpu06_fuelgauge.c.
 *
 * The PMIC sits on the Exynos "speedy" bus, where a register is addressed as
 * a 12-bit value: device page in the upper nibble, register in the lower byte
 * (see i2c_master_recv() in Samsung's drivers/i2c/i2c-core.c).  Mainline's
 * SMBus emulation sends the register as a separate write, which the chip does
 * not answer, so the transfer is built here.
 */
#include <linux/bitops.h>
#include <linux/i2c.h>
#include <linux/mfd/samsung/s2mpu06.h>
#include <linux/mfd/samsung/s2mpu06-private.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>

/* All values are two bytes, low byte first. */
#define S2MPU06_FG_REG_RVBAT	0x04
#define S2MPU06_FG_REG_RCUR	0x08
#define S2MPU06_FG_REG_RSOC	0x0c
#define S2MPU06_FG_REG_RTEMP	0x0e

struct s2mpu06_fg {
	struct i2c_client *i2c;
	struct power_supply *psy;
};

static int s2mpu06_fg_read8(struct i2c_client *i2c, u8 reg, u8 *val)
{
	struct i2c_msg msg = {
		.addr = ((i2c->addr & 0xf) << 8) | reg,
		.flags = I2C_M_RD,
		.len = 1,
		.buf = val,
	};

	return i2c_transfer(i2c->adapter, &msg, 1) == 1 ? 0 : -EIO;
}

static int s2mpu06_fg_read16(struct i2c_client *i2c, u8 reg, u16 *val)
{
	u8 lo, hi;

	if (s2mpu06_fg_read8(i2c, reg, &lo) || s2mpu06_fg_read8(i2c, reg + 1, &hi))
		return -EIO;
	*val = (hi << 8) | lo;
	return 0;
}

/* Voltage: 1/8 mV per LSB, reported in millivolts like the vendor driver. */
static int s2mpu06_fg_vbat(struct i2c_client *i2c)
{
	u16 raw;

	if (s2mpu06_fg_read16(i2c, S2MPU06_FG_REG_RVBAT, &raw))
		return -EIO;
	return (raw * 1000) >> 13;
}

/* Current: 12 bits, sign bit set means charging; result in milliamps. */
static int s2mpu06_fg_current(struct i2c_client *i2c)
{
	u16 raw;

	if (s2mpu06_fg_read16(i2c, S2MPU06_FG_REG_RCUR, &raw))
		return -EIO;
	if (raw & BIT(15))
		return ((((~raw) & 0xffff) + 1) * 1000) >> 12;
	return -(((raw & 0x7fff) * 1000) >> 12);
}

static int s2mpu06_fg_temperature(struct i2c_client *i2c)
{
	u8 raw;

	if (s2mpu06_fg_read8(i2c, S2MPU06_FG_REG_RTEMP, &raw))
		return -EIO;
	/* One byte, signed, in 0.1 degrees C. */
	return (s8)raw * 10;
}

static int s2mpu06_fg_get_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct s2mpu06_fg *fg = power_supply_get_drvdata(psy);
	int cur;
	u16 raw;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		cur = s2mpu06_fg_current(fg->i2c);
		if (cur == -EIO)
			return cur;
		val->intval = cur > 0 ? POWER_SUPPLY_STATUS_CHARGING :
			cur < 0 ? POWER_SUPPLY_STATUS_DISCHARGING :
				  POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (s2mpu06_fg_read16(fg->i2c, S2MPU06_FG_REG_RSOC, &raw))
			return -EIO;
		/* 1/4096 of the usable range; 4096 and above is "full". */
		val->intval = min(raw & 0x7fff, 4096) * 100 / 4096;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = s2mpu06_fg_vbat(fg->i2c);
		if (val->intval == -EIO)
			return val->intval;
		val->intval *= 1000;	/* mV -> uV */
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = s2mpu06_fg_current(fg->i2c);
		if (val->intval == -EIO)
			return val->intval;
		val->intval *= 1000;	/* mA -> uA */
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = s2mpu06_fg_temperature(fg->i2c);
		if (val->intval == -EIO)
			return val->intval;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = 2600000;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum power_supply_property s2mpu06_fg_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
};

static const struct power_supply_desc s2mpu06_fg_desc = {
	.name		= "s2mpu06-fuelgauge",
	.type		= POWER_SUPPLY_TYPE_BATTERY,
	.properties	= s2mpu06_fg_props,
	.num_properties	= ARRAY_SIZE(s2mpu06_fg_props),
	.get_property	= s2mpu06_fg_get_property,
};

static int s2mpu06_fg_probe(struct platform_device *pdev)
{
	struct s2mpu06_dev *mfd = dev_get_drvdata(pdev->dev.parent);
	struct power_supply_config cfg = { };
	struct s2mpu06_fg *fg;

	if (!mfd || !mfd->fuelgauge)
		return -ENODEV;

	fg = devm_kzalloc(&pdev->dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;
	fg->i2c = mfd->fuelgauge;
	cfg.drv_data = fg;

	fg->psy = devm_power_supply_register(&pdev->dev, &s2mpu06_fg_desc, &cfg);
	return PTR_ERR_OR_ZERO(fg->psy);
}

static struct platform_driver s2mpu06_fg_driver = {
	.probe = s2mpu06_fg_probe,
	.driver = {
		.name = "s2mpu06-fuelgauge",
	},
};
module_platform_driver(s2mpu06_fg_driver);

MODULE_DESCRIPTION("Samsung S2MPU06 fuel gauge");
MODULE_LICENSE("GPL");
