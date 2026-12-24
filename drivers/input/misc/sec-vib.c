// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos 7570 / S2MPU06 vibrator motor driver.
 *
 * The motor is powered by an S2MPU06 LDO (VDD_MOTOR_3P3).  Android's
 * framework expects the legacy timed_output sysfs interface:
 *
 *   /sys/class/timed_output/vibrator/enable
 *
 * Writing a positive timeout (milliseconds) enables the regulator for that
 * duration; writing 0 cancels an ongoing vibration.  Reading the attribute
 * returns the remaining time in milliseconds.
 */

#include <linux/device.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define SEC_VIB_NAME		"sec_vib"
#define SEC_VIB_MAX_TIMEOUT	10000

struct sec_vib {
	struct device *dev;
	struct device *tdev;
	struct regulator *vdd;
	struct mutex lock;
	struct hrtimer timer;
	struct work_struct off_work;
	ktime_t deadline;
	unsigned int max_timeout;
	bool active;
};

static void sec_vib_off_work(struct work_struct *work)
{
	struct sec_vib *vib = container_of(work, struct sec_vib, off_work);

	mutex_lock(&vib->lock);
	if (vib->active) {
		vib->active = false;
		vib->deadline = 0;
		if (regulator_disable(vib->vdd))
			dev_err(vib->dev, "failed to disable motor regulator\n");
	}
	mutex_unlock(&vib->lock);
}

static enum hrtimer_restart sec_vib_timer(struct hrtimer *timer)
{
	struct sec_vib *vib = container_of(timer, struct sec_vib, timer);

	schedule_work(&vib->off_work);
	return HRTIMER_NORESTART;
}

static int sec_vib_set(struct sec_vib *vib, int timeout_ms)
{
	int ret = 0;

	hrtimer_cancel(&vib->timer);
	cancel_work_sync(&vib->off_work);

	mutex_lock(&vib->lock);

	if (timeout_ms > 0) {
		if (timeout_ms > vib->max_timeout)
			timeout_ms = vib->max_timeout;

		if (!vib->active) {
			ret = regulator_enable(vib->vdd);
			if (ret) {
				dev_err(vib->dev,
					"failed to enable motor regulator: %d\n",
					ret);
				goto out;
			}
			vib->active = true;
		}

		vib->deadline = ktime_add_ms(ktime_get(), timeout_ms);
		hrtimer_start(&vib->timer,
			      ktime_set(timeout_ms / 1000,
					(timeout_ms % 1000) * 1000000ULL),
			      HRTIMER_MODE_REL);
	} else {
		if (vib->active) {
			vib->active = false;
			vib->deadline = 0;
			ret = regulator_disable(vib->vdd);
			if (ret)
				dev_err(vib->dev,
					"failed to disable motor regulator: %d\n",
					ret);
		}
	}

out:
	mutex_unlock(&vib->lock);
	return ret;
}

static int sec_vib_get_remaining(struct sec_vib *vib)
{
	int remaining = 0;

	mutex_lock(&vib->lock);
	if (vib->active) {
		s64 ms = ktime_ms_delta(vib->deadline, ktime_get());

		if (ms > 0)
			remaining = min_t(s64, ms, INT_MAX);
	}
	mutex_unlock(&vib->lock);

	return remaining;
}

static ssize_t enable_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct sec_vib *vib = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", sec_vib_get_remaining(vib));
}

static ssize_t enable_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct sec_vib *vib = dev_get_drvdata(dev);
	int timeout_ms;
	int ret;

	ret = kstrtoint(buf, 0, &timeout_ms);
	if (ret)
		return ret;

	ret = sec_vib_set(vib, timeout_ms);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(enable);

static struct class *sec_vib_class;

static int sec_vib_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sec_vib *vib;
	u32 max_timeout;
	int ret;

	vib = devm_kzalloc(dev, sizeof(*vib), GFP_KERNEL);
	if (!vib)
		return -ENOMEM;

	vib->dev = dev;
	vib->max_timeout = SEC_VIB_MAX_TIMEOUT;
	if (!of_property_read_u32(dev->of_node, "sec_vib,max_timeout",
				  &max_timeout) && max_timeout)
		vib->max_timeout = max_timeout;

	vib->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(vib->vdd))
		return dev_err_probe(dev, PTR_ERR(vib->vdd),
				     "failed to get motor regulator\n");

	ret = regulator_set_voltage(vib->vdd, 3300000, 3300000);
	if (ret)
		dev_warn(dev, "failed to set motor voltage: %d\n", ret);

	mutex_init(&vib->lock);
	hrtimer_init(&vib->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	vib->timer.function = sec_vib_timer;
	INIT_WORK(&vib->off_work, sec_vib_off_work);

	if (!sec_vib_class) {
		sec_vib_class = class_create("timed_output");
		if (IS_ERR(sec_vib_class)) {
			ret = PTR_ERR(sec_vib_class);
			sec_vib_class = NULL;
			return ret;
		}
	}

	vib->tdev = device_create(sec_vib_class, dev, MKDEV(0, 1), vib,
				  "vibrator");
	if (IS_ERR(vib->tdev))
		return PTR_ERR(vib->tdev);

	ret = device_create_file(vib->tdev, &dev_attr_enable);
	if (ret) {
		device_destroy(sec_vib_class, MKDEV(0, 1));
		return ret;
	}

	platform_set_drvdata(pdev, vib);
	dev_info(dev, "vibrator registered (max_timeout=%u ms)\n",
		 vib->max_timeout);
	return 0;
}

static void sec_vib_remove(struct platform_device *pdev)
{
	struct sec_vib *vib = platform_get_drvdata(pdev);

	hrtimer_cancel(&vib->timer);
	cancel_work_sync(&vib->off_work);
	if (vib->active)
		regulator_disable(vib->vdd);

	device_remove_file(vib->tdev, &dev_attr_enable);
	device_destroy(sec_vib_class, MKDEV(0, 1));
	if (sec_vib_class) {
		class_destroy(sec_vib_class);
		sec_vib_class = NULL;
	}
}

static const struct of_device_id sec_vib_of_match[] = {
	{ .compatible = "sec_vib" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_vib_of_match);

static struct platform_driver sec_vib_driver = {
	.driver = {
		.name = SEC_VIB_NAME,
		.of_match_table = sec_vib_of_match,
	},
	.probe = sec_vib_probe,
	.remove = sec_vib_remove,
};
module_platform_driver(sec_vib_driver);

MODULE_AUTHOR("pixys");
MODULE_DESCRIPTION("Samsung Exynos 7570 vibrator driver");
MODULE_LICENSE("GPL");
