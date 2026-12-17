// SPDX-License-Identifier: GPL-2.0-only
/*
 * platform indepent driver interface
 *
 * Coypritht (c) 2017 Goodix
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

#include "gf_spi.h"

int gf_parse_dts(struct gf_dev *gf_dev)
{
	struct device *dev = gf_dev->dev;

	gf_dev->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(gf_dev->vdd))
		return dev_err_probe(dev, PTR_ERR(gf_dev->vdd),
				     "failed to get the vdd supply\n");

	/* The sensor is unpowered, keep it in reset */
	gf_dev->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(gf_dev->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(gf_dev->reset_gpio),
				     "failed to get the reset GPIO\n");

	gf_dev->irq = platform_get_irq(to_platform_device(dev), 0);
	if (gf_dev->irq < 0)
		return gf_dev->irq;

	return 0;
}

int gf_power_on(struct gf_dev *gf_dev)
{
	int rc;

	rc = regulator_enable(gf_dev->vdd);
	if (rc) {
		dev_err(gf_dev->dev, "failed to power on: %d\n", rc);
		return rc;
	}

	fsleep(10 * USEC_PER_MSEC);
	return 0;
}

int gf_power_off(struct gf_dev *gf_dev)
{
	int rc;

	rc = regulator_disable(gf_dev->vdd);
	if (rc)
		dev_err(gf_dev->dev, "failed to power off: %d\n", rc);

	return rc;
}

void gf_hw_reset(struct gf_dev *gf_dev, unsigned int delay_ms)
{
	gpiod_set_value_cansleep(gf_dev->reset_gpio, 1);
	fsleep(3 * USEC_PER_MSEC);
	gpiod_set_value_cansleep(gf_dev->reset_gpio, 0);
	fsleep(delay_ms * USEC_PER_MSEC);
}
