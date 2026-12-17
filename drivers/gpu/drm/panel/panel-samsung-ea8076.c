// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung EA8076 based 1080x2340 AMOLED command mode DSI panels used in
 * the Xiaomi Mi 9 SE (grus, "F2"), Mi 9 Lite / CC9 (pyxis, "F3B") and
 * Mi CC9 Meitu (vela, "F3M").
 *
 * The initialization sequences come from the vendor device tree
 * (dsi-panel-samsung-fhd-ea8076-cmd*.dtsi). The driver structure follows
 * panel-samsung-ams639rq08.c, which drives another EA8076 based module.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/* Manufacturer Command Set */
#define MCS_GLOBAL_PARAM	0xb0
#define MCS_DIMMING_CTRL	0xb7
#define MCS_HFP_CTRL		0xd1
#define MCS_ERR_FG_CTRL1	0xe1
#define MCS_ERR_FG_CTRL2	0xe2
#define MCS_OFC_CTRL		0xe9
#define MCS_PASSWD1		0xf0
#define MCS_PASSWD2		0xfc

#define EA8076_MAX_BRIGHTNESS	2047

struct ea8076_desc {
	const struct drm_display_mode *mode;
	/* MCS_OFC_CTRL command including the command byte */
	u8 ofc[12];
	/* DDIC internal horizontal front porch, 0 keeps the default */
	u8 hfp;
};

struct ea8076 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;
	const struct ea8076_desc *desc;
};

/* The vendor kernel votes 62 mA on both rails while the panel is on */
static const struct regulator_bulk_data ea8076_supplies[] = {
	{ .supply = "vddio", .init_load_uA = 62000 },
	{ .supply = "vci", .init_load_uA = 62000 },
};

static inline struct ea8076 *to_ea8076(struct drm_panel *panel)
{
	return container_of(panel, struct ea8076, panel);
}

static void ea8076_reset(struct ea8076 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int ea8076_on(struct ea8076 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	const struct ea8076_desc *desc = ctx->desc;

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 10);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_PASSWD1, 0x5a, 0x5a);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);

	/* DBV smooth transition */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_DIMMING_CTRL, 0x01, 0x4b);

	/* Dimming speed */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_GLOBAL_PARAM, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_DIMMING_CTRL, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_PASSWD1, 0xa5, 0xa5);

	mipi_dsi_dcs_set_page_address_multi(&dsi_ctx, 0x0000,
					    desc->mode->vdisplay - 1);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_PASSWD1, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_PASSWD2, 0x5a, 0x5a);

	if (desc->hfp) {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_GLOBAL_PARAM, 0x23);
		mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx, MCS_HFP_CTRL,
						 desc->hfp);
	}

	/* Oscillator frequency */
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, desc->ofc, sizeof(desc->ofc));

	/* ERR_FG */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_ERR_FG_CTRL1,
				     0x00, 0x00, 0x02, 0x02, 0x42, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_ERR_FG_CTRL2,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_GLOBAL_PARAM, 0x0c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_ERR_FG_CTRL1, 0x19);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_PASSWD1, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MCS_PASSWD2, 0xa5, 0xa5);

	/* Brightness control on, dimming off, HBM off */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
				     0x00, 0x00);

	/* ACL off */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 67);

	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);

	return dsi_ctx.accum_err;
}

static void ea8076_off(struct ea8076 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 35);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);
}

static int ea8076_power_on(struct ea8076 *ctx)
{
	int ret;

	/* VDDIO has to be up before VCI */
	ret = regulator_enable(ctx->supplies[0].consumer);
	if (ret)
		return ret;

	ret = regulator_enable(ctx->supplies[1].consumer);
	if (ret) {
		regulator_disable(ctx->supplies[0].consumer);
		return ret;
	}
	usleep_range(10000, 11000);

	return 0;
}

static void ea8076_power_off(struct ea8076 *ctx)
{
	usleep_range(10000, 11000);
	regulator_disable(ctx->supplies[1].consumer);
	regulator_disable(ctx->supplies[0].consumer);
}

static int ea8076_prepare(struct drm_panel *panel)
{
	struct ea8076 *ctx = to_ea8076(panel);
	int ret;

	ret = ea8076_power_on(ctx);
	if (ret)
		return ret;

	ea8076_reset(ctx);

	ret = ea8076_on(ctx);
	if (ret) {
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		ea8076_power_off(ctx);
		return ret;
	}

	return 0;
}

static int ea8076_unprepare(struct drm_panel *panel)
{
	struct ea8076 *ctx = to_ea8076(panel);

	ea8076_off(ctx);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	ea8076_power_off(ctx);

	return 0;
}

static int ea8076_get_modes(struct drm_panel *panel,
			    struct drm_connector *connector)
{
	struct ea8076 *ctx = to_ea8076(panel);

	return drm_connector_helper_get_modes_fixed(connector, ctx->desc->mode);
}

static const struct drm_panel_funcs ea8076_panel_funcs = {
	.prepare = ea8076_prepare,
	.unprepare = ea8076_unprepare,
	.get_modes = ea8076_get_modes,
};

static int ea8076_bl_update_status(struct backlight_device *bl)
{
	struct ea8076 *ctx = bl_get_data(bl);
	struct mipi_dsi_device *dsi = ctx->dsi;
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	/* The DSI link is down while the panel is off */
	if (!ctx->panel.prepared)
		return 0;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return ret;
}

static const struct backlight_ops ea8076_bl_ops = {
	.update_status = ea8076_bl_update_status,
};

static struct backlight_device *ea8076_create_backlight(struct ea8076 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = EA8076_MAX_BRIGHTNESS / 2,
		.max_brightness = EA8076_MAX_BRIGHTNESS,
	};

	/*
	 * Keep the backlight device name of the vendor kernel, the Android
	 * userspace of these devices refers to it.
	 */
	return devm_backlight_device_register(dev, "panel0-backlight", dev, ctx,
					      &ea8076_bl_ops, &props);
}

static int ea8076_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct ea8076 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct ea8076, panel,
				   &ea8076_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = of_device_get_match_data(dev);
	if (!ctx->desc)
		return -ENODEV;

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(ea8076_supplies),
					    ea8076_supplies, &ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	/*
	 * Keep the panel out of reset, it may still show the boot splash
	 * set up by the bootloader. It is reset in prepare() anyway.
	 */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = ea8076_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	return 0;
}

static void ea8076_remove(struct mipi_dsi_device *dsi)
{
	struct ea8076 *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

#define EA8076_MODE(w_mm, h_mm) {					\
	.clock = (1080 + 64 + 20 + 64) * (2340 + 64 + 20 + 64) * 60 / 1000, \
	.hdisplay = 1080,						\
	.hsync_start = 1080 + 64,					\
	.hsync_end = 1080 + 64 + 20,					\
	.htotal = 1080 + 64 + 20 + 64,					\
	.vdisplay = 2340,						\
	.vsync_start = 2340 + 64,					\
	.vsync_end = 2340 + 64 + 20,					\
	.vtotal = 2340 + 64 + 20 + 64,					\
	.width_mm = (w_mm),						\
	.height_mm = (h_mm),						\
	.type = DRM_MODE_TYPE_DRIVER,					\
}

/* 5.97" panel of the Mi 9 SE */
static const struct drm_display_mode ea8076_f2_mode = EA8076_MODE(63, 138);

/* 6.39" panel of the Mi 9 Lite / CC9 and the Mi CC9 Meitu */
static const struct drm_display_mode ea8076_f3_mode = EA8076_MODE(69, 147);

static const struct ea8076_desc ea8076_f2_desc = {
	.mode = &ea8076_f2_mode,
	.ofc = { MCS_OFC_CTRL, 0x11, 0x55, 0xa6, 0x75, 0xa3, 0xb6, 0x85,
		 0x7a, 0x00, 0x1a, 0xb8 },
	.hfp = 0x16,
};

static const struct ea8076_desc ea8076_f3_desc = {
	.mode = &ea8076_f3_mode,
	.ofc = { MCS_OFC_CTRL, 0x11, 0x75, 0xa6, 0x75, 0xa3, 0xb6, 0x85,
		 0x7a, 0x00, 0x32, 0x32 },
};

static const struct of_device_id ea8076_of_match[] = {
	{ .compatible = "samsung,ea8076-f2", .data = &ea8076_f2_desc },
	{ .compatible = "samsung,ea8076-f3b", .data = &ea8076_f3_desc },
	{ .compatible = "samsung,ea8076-f3m", .data = &ea8076_f3_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ea8076_of_match);

static struct mipi_dsi_driver ea8076_driver = {
	.probe = ea8076_probe,
	.remove = ea8076_remove,
	.driver = {
		.name = "panel-samsung-ea8076",
		.of_match_table = ea8076_of_match,
	},
};
module_mipi_dsi_driver(ea8076_driver);

MODULE_DESCRIPTION("DRM driver for Samsung EA8076 based Xiaomi command mode DSI panels");
MODULE_LICENSE("GPL");
