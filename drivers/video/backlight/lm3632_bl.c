// SPDX-License-Identifier: GPL-2.0-only
/*
 * TI LM3632 I2C Backlight driver
 */

#include <linux/backlight.h>
#include <linux/i2c.h>
#include <linux/module.h>

#define LM3632_REG_BRT_LSB	0x04
#define LM3632_REG_BRT_MSB	0x05
#define LM3632_REG_IO_CTRL	0x09
#define LM3632_PWM_MODE		BIT(6)
#define LM3632_REG_ENABLE	0x0a
#define LM3632_BL_EN		BIT(0)

struct lm3632_bl {
	struct i2c_client *client;
	struct backlight_device *bl;
};

static int lm3632_bl_update_status(struct backlight_device *bl)
{
	struct lm3632_bl *data = bl_get_data(bl);
	int brightness = backlight_get_brightness(bl);
	int ret;

	ret = i2c_smbus_read_byte_data(data->client, LM3632_REG_ENABLE);
	if (ret < 0)
		return ret;

	if (brightness <= 0) {
		return i2c_smbus_write_byte_data(data->client,
						 LM3632_REG_ENABLE,
						 ret & ~LM3632_BL_EN);
	}

	/* Ensure I2C brightness control mode (clear PWM bit) */
	i2c_smbus_write_byte_data(data->client, LM3632_REG_IO_CTRL,
				  i2c_smbus_read_byte_data(data->client,
							   LM3632_REG_IO_CTRL) &
				  ~LM3632_PWM_MODE);

	i2c_smbus_write_byte_data(data->client, LM3632_REG_BRT_LSB, 0x07);
	i2c_smbus_write_byte_data(data->client, LM3632_REG_BRT_MSB,
				  brightness & 0xff);

	return i2c_smbus_write_byte_data(data->client, LM3632_REG_ENABLE,
					 ret | LM3632_BL_EN);
}

static const struct backlight_ops lm3632_bl_ops = {
	.update_status = lm3632_bl_update_status,
};

static int lm3632_bl_probe(struct i2c_client *client)
{
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 255,
		.brightness = 100,
	};
	struct lm3632_bl *data;
	int val;

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;

	val = i2c_smbus_read_byte_data(client, LM3632_REG_BRT_MSB);
	if (val < 0) {
		dev_err(&client->dev, "failed to read LM3632: %d\n", val);
		return val;
	}
	dev_info(&client->dev, "LM3632 backlight ready (initial=%d)\n", props.brightness);

	data->bl = devm_backlight_device_register(&client->dev, "lm3632-backlight",
						  &client->dev, data,
						  &lm3632_bl_ops, &props);
	if (IS_ERR(data->bl))
		return PTR_ERR(data->bl);

	i2c_set_clientdata(client, data);
	backlight_update_status(data->bl);
	return 0;
}

static const struct of_device_id lm3632_bl_of_match[] = {
	{ .compatible = "ti,lm3632-bl" },
	{ }
};
MODULE_DEVICE_TABLE(of, lm3632_bl_of_match);

static const struct i2c_device_id lm3632_bl_id[] = {
	{ "lm3632-bl" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, lm3632_bl_id);

static struct i2c_driver lm3632_bl_driver = {
	.driver = {
		.name = "lm3632-bl",
		.of_match_table = lm3632_bl_of_match,
	},
	.probe = lm3632_bl_probe,
	.id_table = lm3632_bl_id,
};
module_i2c_driver(lm3632_bl_driver);

MODULE_DESCRIPTION("TI LM3632 Backlight Driver");
MODULE_LICENSE("GPL");
