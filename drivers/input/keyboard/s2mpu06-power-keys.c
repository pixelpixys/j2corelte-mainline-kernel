// SPDX-License-Identifier: GPL-2.0-only
/*
 * Power key driver for Samsung S2MPU06 PMIC.
 *
 * Uses the PMIC nested interrupt controller (PWRONR = press, PWRONF = release)
 * with a polled fallback if the IRQ line is not available.
 */

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/mfd/samsung/s2mpu06.h>
#include <linux/mfd/samsung/s2mpu06-private.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>

#define S2MPU06_INT1_PWRONF	BIT(0)
#define S2MPU06_INT1_PWRONR	BIT(1)

struct s2mpu06_power_keys {
	struct device *dev;
	struct s2mpu06_dev *iodev;
	struct input_dev *input;
	u32 polls;
	u8 last_int1;
	u8 last_st1;
	bool initialized;
	bool use_irq;
	int irq_pwronr;
	int irq_pwronf;
};

static int s2mpu06_speedy_read8(struct i2c_client *i2c, u8 reg, u8 *val)
{
	struct i2c_msg msg = {
		.addr = ((i2c->addr & 0xf) << 8) | reg,
		.flags = I2C_M_RD,
		.len = 1,
		.buf = val,
	};

	return i2c_transfer(i2c->adapter, &msg, 1) == 1 ? 0 : -EIO;
}

static int s2mpu06_speedy_write8(struct i2c_client *i2c, u8 reg, u8 val)
{
	struct i2c_msg msg = {
		.addr = ((i2c->addr & 0xf) << 8) | reg,
		.flags = 0,
		.len = 1,
		.buf = &val,
	};

	return i2c_transfer(i2c->adapter, &msg, 1) == 1 ? 0 : -EIO;
}

static ssize_t regs_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct s2mpu06_power_keys *pk = dev_get_drvdata(dev);
	int len = 0;
	int r;
	u8 v;

	len += sysfs_emit_at(buf, len, "polls=%u last_int1=0x%02x last_st1=0x%02x\npmic:",
			     pk->polls, pk->last_int1, pk->last_st1);
	for (r = 0; r < 16; r++) {
		v = 0xff;
		s2mpu06_speedy_read8(pk->iodev->pmic, r, &v);
		len += sysfs_emit_at(buf, len, " %02x", v);
	}
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}
static DEVICE_ATTR_RO(regs);

static void s2mpu06_power_keys_poll(struct input_dev *input)
{
	struct s2mpu06_power_keys *pk = input_get_drvdata(input);
	u8 int1 = 0, st1 = 0;

	pk->polls++;
	if (s2mpu06_speedy_read8(pk->iodev->pmic, S2MPU06_PMIC_REG_INT1, &int1) < 0)
		return;
	s2mpu06_speedy_read8(pk->iodev->pmic, S2MPU06_PMIC_REG_STATUS1, &st1);
	pk->last_st1 = st1;

	if (!pk->initialized) {
		pk->initialized = true;
		return;
	}

	if (int1)
		pk->last_int1 = int1;

	if (int1 & S2MPU06_INT1_PWRONR) {
		input_report_key(input, KEY_POWER, 1);
		input_sync(input);
	}
	if (int1 & S2MPU06_INT1_PWRONF) {
		input_report_key(input, KEY_POWER, 0);
		input_sync(input);
	}
}

static irqreturn_t s2mpu06_power_keys_press(int irq, void *dev_id)
{
	struct s2mpu06_power_keys *pk = dev_id;

	input_report_key(pk->input, KEY_POWER, 1);
	input_sync(pk->input);
	pm_wakeup_event(pk->dev, 500);
	return IRQ_HANDLED;
}

static irqreturn_t s2mpu06_power_keys_release(int irq, void *dev_id)
{
	struct s2mpu06_power_keys *pk = dev_id;

	input_report_key(pk->input, KEY_POWER, 0);
	input_sync(pk->input);
	return IRQ_HANDLED;
}

static int s2mpu06_power_keys_probe(struct platform_device *pdev)
{
	struct s2mpu06_dev *iodev = dev_get_drvdata(pdev->dev.parent);
	struct s2mpu06_power_keys *pk;
	struct input_dev *input;
	u8 int1m = 0xff;
	u8 int1 = 0;
	int ret;

	if (!iodev || !iodev->pmic)
		return -ENODEV;

	pk = devm_kzalloc(&pdev->dev, sizeof(*pk), GFP_KERNEL);
	if (!pk)
		return -ENOMEM;

	pk->dev = &pdev->dev;
	pk->iodev = iodev;
	pk->irq_pwronr = -1;
	pk->irq_pwronf = -1;

	/* Clear any stale latched INT1 before unmasking */
	s2mpu06_speedy_read8(iodev->pmic, S2MPU06_PMIC_REG_INT1, &int1);

	input = devm_input_allocate_device(&pdev->dev);
	if (!input)
		return -ENOMEM;

	input->name = "s2mpu06-power-keys";
	input->phys = "s2mpu06-power-keys/input0";
	input->id.bustype = BUS_I2C;
	input->dev.parent = &pdev->dev;

	input_set_capability(input, EV_KEY, KEY_POWER);
	input_set_drvdata(input, pk);
	pk->input = input;

	/*
	 * Prefer the nested PMIC IRQ controller.  The parent (gpa0-5) IRQ is
	 * the wakeup source; these child IRQs are enabled after input device
	 * registration and their unmask updates INT1M through the irq chip.
	 */
	if (iodev->irq_base > 0 && iodev->irq > 0) {
		int irq_r = iodev->irq_base + S2MPU06_PMIC_IRQ_PWRONR_INT1;
		int irq_f = iodev->irq_base + S2MPU06_PMIC_IRQ_PWRONF_INT1;

		ret = devm_request_threaded_irq(&pdev->dev, irq_r, NULL,
				s2mpu06_power_keys_press,
				IRQF_ONESHOT | IRQF_NO_AUTOEN,
				"s2mpu06-pwronr", pk);
		if (!ret) {
			ret = devm_request_threaded_irq(&pdev->dev, irq_f, NULL,
					s2mpu06_power_keys_release,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"s2mpu06-pwronf", pk);
			if (ret) {
				dev_warn(&pdev->dev,
					 "failed to request PWRONF IRQ (%d), polling\n",
					 ret);
				devm_free_irq(&pdev->dev, irq_r, pk);
			}
		} else {
			dev_warn(&pdev->dev,
				 "failed to request PWRONR IRQ (%d), polling\n",
				 ret);
		}

		if (!ret) {
			pk->use_irq = true;
			pk->irq_pwronr = irq_r;
			pk->irq_pwronf = irq_f;
		}
	}

	if (!pk->use_irq) {
		/* Fallback: unmask PWRONF/PWRONR directly and poll */
		if (s2mpu06_speedy_read8(iodev->pmic,
				S2MPU06_PMIC_REG_INT1M, &int1m) == 0) {
			int1m &= ~(S2MPU06_INT1_PWRONF | S2MPU06_INT1_PWRONR);
			s2mpu06_speedy_write8(iodev->pmic,
					S2MPU06_PMIC_REG_INT1M, int1m);
		}

		ret = input_setup_polling(input, s2mpu06_power_keys_poll);
		if (ret)
			return ret;

		input_set_poll_interval(input, 50);
	}

	ret = input_register_device(input);
	if (ret)
		return ret;

	if (pk->use_irq) {
		enable_irq(pk->irq_pwronr);
		enable_irq(pk->irq_pwronf);
		device_init_wakeup(&pdev->dev, true);
	}

	platform_set_drvdata(pdev, pk);
	device_create_file(&pdev->dev, &dev_attr_regs);
	return 0;
}

static struct platform_driver s2mpu06_power_keys_driver = {
	.probe = s2mpu06_power_keys_probe,
	.driver = {
		.name = "s2mpu06-power-keys",
	},
};
module_platform_driver(s2mpu06_power_keys_driver);

MODULE_DESCRIPTION("Samsung S2MPU06 PMIC Power Key driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:s2mpu06-power-keys");
