// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * TEE driver for goodix fingerprint sensor
 * Copyright (C) 2016 Goodix
 * Copyright (C) 2020 XiaoMi, Inc.
 */
#define pr_fmt(fmt)		KBUILD_MODNAME ": " fmt

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "gf_spi.h"

#define VER_MAJOR	1
#define VER_MINOR	2
#define PATCH_LEVEL 1

#define WAKELOCK_HOLD_TIME 2000	/* in ms */

/* device name after register in character */
#define GF_DEV_NAME			"goodix_fp"
#define GF_INPUT_NAME		"uinput-goodix"	/*"goodix_fp" */

static const struct gf_key_map maps[] = {
	{EV_KEY, GF_KEY_INPUT_HOME},
	{EV_KEY, GF_KEY_INPUT_MENU},
	{EV_KEY, GF_KEY_INPUT_BACK},
	{EV_KEY, GF_KEY_INPUT_POWER},
	{EV_KEY, GF_NAV_INPUT_UP},
	{EV_KEY, GF_NAV_INPUT_DOWN},
	{EV_KEY, GF_NAV_INPUT_RIGHT},
	{EV_KEY, GF_NAV_INPUT_LEFT},
	{EV_KEY, GF_KEY_INPUT_CAMERA},
	{EV_KEY, GF_NAV_INPUT_CLICK},
	{EV_KEY, GF_NAV_INPUT_DOUBLE_CLICK},
	{EV_KEY, GF_NAV_INPUT_LONG_PRESS},
	{EV_KEY, GF_NAV_INPUT_HEAVY},
};

static void gf_enable_irq(struct gf_dev *gf_dev)
{
	if (gf_dev->irq_enabled) {
		dev_dbg(gf_dev->dev, "IRQ has been enabled.\n");
	} else {
		enable_irq(gf_dev->irq);
		gf_dev->irq_enabled = true;
	}
}

static void gf_disable_irq(struct gf_dev *gf_dev)
{
	if (gf_dev->irq_enabled) {
		gf_dev->irq_enabled = false;
		disable_irq(gf_dev->irq);
	} else {
		dev_dbg(gf_dev->dev, "IRQ has been disabled.\n");
	}
}

static void nav_event_input(struct gf_dev *gf_dev, gf_nav_event_t nav_event)
{
	u32 nav_input = 0;

	switch (nav_event) {
	case GF_NAV_FINGER_DOWN:
		dev_dbg(gf_dev->dev, "nav finger down\n");
		return;

	case GF_NAV_FINGER_UP:
		dev_dbg(gf_dev->dev, "nav finger up\n");
		return;

	case GF_NAV_DOWN:
		nav_input = GF_NAV_INPUT_DOWN;
		break;

	case GF_NAV_UP:
		nav_input = GF_NAV_INPUT_UP;
		break;

	case GF_NAV_LEFT:
		nav_input = GF_NAV_INPUT_LEFT;
		break;

	case GF_NAV_RIGHT:
		nav_input = GF_NAV_INPUT_RIGHT;
		break;

	case GF_NAV_CLICK:
		nav_input = GF_NAV_INPUT_CLICK;
		break;

	case GF_NAV_HEAVY:
		nav_input = GF_NAV_INPUT_HEAVY;
		break;

	case GF_NAV_LONG_PRESS:
		nav_input = GF_NAV_INPUT_LONG_PRESS;
		break;

	case GF_NAV_DOUBLE_CLICK:
		nav_input = GF_NAV_INPUT_DOUBLE_CLICK;
		break;

	default:
		dev_warn(gf_dev->dev, "unknown nav event: %d\n", nav_event);
		return;
	}

	dev_dbg(gf_dev->dev, "nav event %d, key %u\n", nav_event, nav_input);

	input_report_key(gf_dev->input, nav_input, 1);
	input_sync(gf_dev->input);
	input_report_key(gf_dev->input, nav_input, 0);
	input_sync(gf_dev->input);
}

static void gf_kernel_key_input(struct gf_dev *gf_dev, struct gf_key *gf_key)
{
	u32 key_input = 0;

	if (gf_key->key == GF_KEY_HOME) {
		key_input = GF_KEY_INPUT_HOME;
	} else if (gf_key->key == GF_KEY_POWER) {
		key_input = GF_KEY_INPUT_POWER;
	} else if (gf_key->key == GF_KEY_CAMERA) {
		key_input = GF_KEY_INPUT_CAMERA;
	} else {
		/* add special key define */
		key_input = gf_key->key;
	}
	dev_dbg(gf_dev->dev, "received key event[%u], key=%d, value=%u\n",
		key_input, gf_key->key, gf_key->value);

	if ((gf_key->key == GF_KEY_POWER || gf_key->key == GF_KEY_CAMERA) &&
	    gf_key->value == 1) {
		input_report_key(gf_dev->input, key_input, 1);
		input_sync(gf_dev->input);
		input_report_key(gf_dev->input, key_input, 0);
		input_sync(gf_dev->input);
	}

	if (gf_key->key == GF_KEY_HOME) {
		input_report_key(gf_dev->input, key_input, gf_key->value);
		input_sync(gf_dev->input);
	}
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gf_dev *gf_dev = container_of(filp->private_data,
					     struct gf_dev, misc);
	void __user *argp = (void __user *)arg;
	u8 netlink_route = NETLINK_TEST;
	struct gf_ioc_chip_info info;
	gf_nav_event_t nav_event;
	struct gf_key gf_key;
	int retval = 0;

	if (_IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -ENODEV;

	guard(mutex)(&gf_dev->lock);

	if (!gf_dev->device_available &&
	    cmd != GF_IOC_ENABLE_POWER && cmd != GF_IOC_DISABLE_POWER) {
		dev_dbg(gf_dev->dev,
			"get cmd %d, but sensor is power off currently.\n",
			_IOC_NR(cmd));
		return -ENODEV;
	}

	switch (cmd) {
	case GF_IOC_INIT:
		if (copy_to_user(argp, &netlink_route, sizeof(netlink_route)))
			retval = -EFAULT;
		break;
	case GF_IOC_EXIT:
		break;
	case GF_IOC_DISABLE_IRQ:
		gf_disable_irq(gf_dev);
		break;
	case GF_IOC_ENABLE_IRQ:
		gf_enable_irq(gf_dev);
		break;
	case GF_IOC_RESET:
		gf_hw_reset(gf_dev, 3);
		break;
	case GF_IOC_INPUT_KEY_EVENT:
		if (copy_from_user(&gf_key, argp, sizeof(gf_key))) {
			retval = -EFAULT;
			break;
		}

		gf_kernel_key_input(gf_dev, &gf_key);
		break;
	case GF_IOC_NAV_EVENT:
		if (copy_from_user(&nav_event, argp, sizeof(nav_event))) {
			retval = -EFAULT;
			break;
		}

		nav_event_input(gf_dev, nav_event);
		break;
	case GF_IOC_ENABLE_SPI_CLK:
	case GF_IOC_DISABLE_SPI_CLK:
		/* The SPI controller belongs to the secure world */
		break;
	case GF_IOC_ENABLE_POWER:
		if (gf_dev->device_available) {
			dev_dbg(gf_dev->dev, "Sensor has already powered-on.\n");
			break;
		}

		retval = gf_power_on(gf_dev);
		if (!retval)
			gf_dev->device_available = true;
		break;
	case GF_IOC_DISABLE_POWER:
		if (!gf_dev->device_available) {
			dev_dbg(gf_dev->dev, "Sensor has already powered-off.\n");
			break;
		}

		gf_power_off(gf_dev);
		gf_dev->device_available = false;
		break;
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_GET_FW_INFO:
	case GF_IOC_REMOVE:
		break;
	case GF_IOC_CHIP_INFO:
		if (copy_from_user(&info, argp, sizeof(info))) {
			retval = -EFAULT;
			break;
		}
		dev_dbg(gf_dev->dev, "vendor_id 0x%x, mode 0x%x, operation 0x%x\n",
			info.vendor_id, info.mode, info.operation);
		break;
	default:
		dev_warn(gf_dev->dev, "unsupported cmd: 0x%x\n", cmd);
		break;
	}

	return retval;
}

static irqreturn_t gf_irq(int irq, void *handle)
{
	struct gf_dev *gf_dev = handle;

	__pm_wakeup_event(gf_dev->wakelock, WAKELOCK_HOLD_TIME);
	gf_netlink_send(GF_NET_EVENT_IRQ);

	return IRQ_HANDLED;
}

static int gf_open(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev = container_of(filp->private_data,
					     struct gf_dev, misc);

	guard(mutex)(&gf_dev->lock);

	/* The HAL resets the sensor before it uses it */
	if (!gf_dev->users++)
		gpiod_set_value_cansleep(gf_dev->reset_gpio, 1);

	return nonseekable_open(inode, filp);
}

static int gf_release(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev = container_of(filp->private_data,
					     struct gf_dev, misc);

	guard(mutex)(&gf_dev->lock);

	/*last close?? */
	if (--gf_dev->users)
		return 0;

	gf_disable_irq(gf_dev);
	/*power off the sensor */
	if (gf_dev->device_available)
		gf_power_off(gf_dev);
	gf_dev->device_available = false;

	return 0;
}

static const struct file_operations gf_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = gf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.open = gf_open,
	.release = gf_release,
};

static void gf_wakeup_source_unregister(void *data)
{
	wakeup_source_unregister(data);
}

static void gf_disable_irq_wake(void *data)
{
	struct gf_dev *gf_dev = data;

	disable_irq_wake(gf_dev->irq);
}

static int gf_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gf_dev *gf_dev;
	int status;
	int i;

	gf_dev = devm_kzalloc(dev, sizeof(*gf_dev), GFP_KERNEL);
	if (!gf_dev)
		return -ENOMEM;

	gf_dev->dev = dev;
	platform_set_drvdata(pdev, gf_dev);

	status = devm_mutex_init(dev, &gf_dev->lock);
	if (status)
		return status;

	status = gf_parse_dts(gf_dev);
	if (status)
		return status;

	/*input device subsystem */
	gf_dev->input = devm_input_allocate_device(dev);
	if (!gf_dev->input)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(maps); i++)
		input_set_capability(gf_dev->input, maps[i].type,
				     maps[i].code);

	gf_dev->input->name = GF_INPUT_NAME;
	status = input_register_device(gf_dev->input);
	if (status)
		return dev_err_probe(dev, status,
				     "failed to register input device\n");

	gf_dev->wakelock = wakeup_source_register(dev, "fp_wakelock");
	if (!gf_dev->wakelock)
		return -ENOMEM;

	status = devm_add_action_or_reset(dev, gf_wakeup_source_unregister,
					  gf_dev->wakelock);
	if (status)
		return status;

	/* The HAL enables the interrupt when it waits for it */
	status = devm_request_threaded_irq(dev, gf_dev->irq, NULL, gf_irq,
					   IRQF_ONESHOT | IRQF_NO_AUTOEN,
					   "gf", gf_dev);
	if (status)
		return dev_err_probe(dev, status, "failed to request IRQ\n");

	status = enable_irq_wake(gf_dev->irq);
	if (status) {
		dev_warn(dev, "failed to enable IRQ wake: %d\n", status);
	} else {
		status = devm_add_action_or_reset(dev, gf_disable_irq_wake,
						  gf_dev);
		if (status)
			return status;
	}

	gf_dev->misc.minor = MISC_DYNAMIC_MINOR;
	gf_dev->misc.name = GF_DEV_NAME;
	gf_dev->misc.fops = &gf_fops;
	gf_dev->misc.parent = dev;
	status = misc_register(&gf_dev->misc);
	if (status)
		return dev_err_probe(dev, status,
				     "failed to register the device\n");

	dev_dbg(dev, "version V%d.%d.%02d\n", VER_MAJOR, VER_MINOR, PATCH_LEVEL);

	return 0;
}

static void gf_remove(struct platform_device *pdev)
{
	struct gf_dev *gf_dev = platform_get_drvdata(pdev);

	misc_deregister(&gf_dev->misc);

	if (gf_dev->device_available)
		gf_power_off(gf_dev);
}

static const struct of_device_id gx_match_table[] = {
	{ .compatible = "goodix,fingerprint" },
	{},
};
MODULE_DEVICE_TABLE(of, gx_match_table);

static struct platform_driver gf_driver = {
	.driver = {
		.name = GF_DEV_NAME,
		.of_match_table = gx_match_table,
		/* Open files of the HAL keep using the device */
		.suppress_bind_attrs = true,
	},
	.probe = gf_probe,
	.remove = gf_remove,
};

static int __init gf_init(void)
{
	int status;

	/* The netlink socket belongs to the module, not to a device */
	status = gf_netlink_init();
	if (status)
		return status;

	status = platform_driver_register(&gf_driver);
	if (status)
		gf_netlink_exit();

	return status;
}
module_init(gf_init);

static void __exit gf_exit(void)
{
	platform_driver_unregister(&gf_driver);
	gf_netlink_exit();
}
module_exit(gf_exit);

MODULE_AUTHOR("Jiangtao Yi, <yijiangtao@goodix.com>");
MODULE_AUTHOR("Jandy Gou, <gouqingsong@goodix.com>");
MODULE_DESCRIPTION("goodix fingerprint sensor device driver");
MODULE_LICENSE("GPL");
