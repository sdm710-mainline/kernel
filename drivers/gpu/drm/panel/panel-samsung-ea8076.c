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
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/sysfs.h>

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

/* Write Control Display (53h) bits */
#define EA8076_WRCTRLD_BCTRL	BIT(5)
#define EA8076_WRCTRLD_HBM	(BIT(7) | BIT(6))

#define EA8076_MAX_BRIGHTNESS	2047

/* Lowest brightness level without PWM dimming, from the vendor device tree */
#define EA8076_DC_THRESHOLD	610

/*
 * Alpha of the black dim layer that compensates a brighter panel: with the
 * alpha of a brightness level, the screen looks like it does at that level
 * while the panel runs brighter, in high brightness mode for the fingerprint
 * sensor or at the DC dimming threshold. The values come from the vendor
 * device tree, the brightness levels are ascending.
 */
struct ea8076_dim_lut {
	u16 brightness;
	u8 alpha;
};

struct ea8076_desc {
	const struct drm_display_mode *mode;
	/* MCS_OFC_CTRL command including the command byte */
	u8 ofc[12];
	/* DDIC internal horizontal front porch, 0 keeps the default */
	u8 hfp;
	/* Dim layer while the fingerprint sensor needs high brightness mode */
	const struct ea8076_dim_lut *fod_dim_lut;
	unsigned int fod_dim_lut_len;
	/* Dim layer of DC dimming, for the panel at EA8076_DC_THRESHOLD */
	const struct ea8076_dim_lut *dc_dim_lut;
	unsigned int dc_dim_lut_len;
};

struct ea8076 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;
	const struct ea8076_desc *desc;

	/* Protects the panel commands and the state below */
	struct mutex lock;
	/* High brightness mode requested by the user */
	bool hbm;
	/* DC dimming requested by the user */
	bool dc_dimming;
	/* Dim layer of the last frame sent and alpha of the DC dimming one */
	enum drm_panel_dim_layer dim_layer;
	u8 dc_dim_alpha;
	/* Brightness level last sent to the panel */
	u16 hw_brightness;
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

static int ea8076_interpolate(int x, int xa, int xb, int ya, int yb)
{
	return ya + mult_frac(x - xa, yb - ya, xb - xa);
}

static u8 ea8076_brightness_to_alpha(const struct ea8076_dim_lut *lut,
				     unsigned int len, u16 brightness)
{
	unsigned int i;

	for (i = 0; i < len; i++)
		if (lut[i].brightness >= brightness)
			break;

	if (!i)
		return lut[0].alpha;
	if (i == len)
		return lut[len - 1].alpha;

	return ea8076_interpolate(brightness,
				  lut[i - 1].brightness, lut[i].brightness,
				  lut[i - 1].alpha, lut[i].alpha);
}

static u16 ea8076_alpha_to_brightness(const struct ea8076_dim_lut *lut,
				      unsigned int len, u8 alpha)
{
	unsigned int i;

	for (i = 0; i < len; i++)
		if (lut[i].alpha <= alpha)
			break;

	if (!i)
		return lut[0].brightness;
	if (i == len)
		return lut[len - 1].brightness;

	return ea8076_interpolate(alpha, lut[i - 1].alpha, lut[i].alpha,
				  lut[i - 1].brightness, lut[i].brightness);
}

/* Brightness level requested by the user, also while the panel is off */
static u16 ea8076_brightness(struct ea8076 *ctx)
{
	return READ_ONCE(ctx->panel.backlight->props.brightness);
}

static int ea8076_write_brightness(struct ea8076 *ctx, u16 brightness)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	if (!ret)
		ctx->hw_brightness = brightness;

	return ret;
}

/*
 * DC dimming keeps the panel at EA8076_DC_THRESHOLD or above, where it does
 * not use PWM, which flickers, and dims the screen with the top dim layer
 * instead.
 *
 * The panel level for a newly requested brightness level while the dim layer
 * of the previous level is still shown: the dim layer for the new level comes
 * with the next frame.
 */
static u16 ea8076_dc_brightness(struct ea8076 *ctx, u16 brightness)
{
	const struct ea8076_desc *desc = ctx->desc;
	u32 hw, shown;

	if (!ctx->dc_dimming || !brightness)
		return brightness;

	/* Brightness level the screen shows now */
	hw = ctx->hw_brightness ?: EA8076_DC_THRESHOLD;
	shown = ea8076_alpha_to_brightness(desc->dc_dim_lut,
					   desc->dc_dim_lut_len,
					   ctx->dc_dim_alpha);
	shown = DIV_ROUND_CLOSEST(shown * hw, EA8076_DC_THRESHOLD);
	if (!shown)
		return max(brightness, EA8076_DC_THRESHOLD);

	return min(DIV_ROUND_CLOSEST(brightness * hw, shown),
		   EA8076_MAX_BRIGHTNESS);
}

/* Set the panel level for the dim layer that comes with the next frame */
static void ea8076_dc_adjust(struct ea8076 *ctx)
{
	u16 brightness = backlight_get_brightness(ctx->panel.backlight);

	if (ctx->dc_dimming && brightness)
		brightness = max(brightness, EA8076_DC_THRESHOLD);

	ea8076_write_brightness(ctx, brightness);
}

static int ea8076_write_hbm(struct ea8076 *ctx, bool enable)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	u8 ctrl = EA8076_WRCTRLD_BCTRL;

	if (enable)
		ctrl |= EA8076_WRCTRLD_HBM;

	mipi_dsi_dcs_write_var_seq_multi(&dsi_ctx,
					 MIPI_DCS_WRITE_CONTROL_DISPLAY, ctrl);
	mipi_dsi_msleep(&dsi_ctx, 16);

	return dsi_ctx.accum_err;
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

	scoped_guard(mutex, &ctx->lock) {
		if (ctx->hbm)
			ea8076_write_hbm(ctx, true);
	}

	return 0;
}

static int ea8076_unprepare(struct drm_panel *panel)
{
	struct ea8076 *ctx = to_ea8076(panel);
	bool fod_ui;

	ea8076_off(ctx);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	ea8076_power_off(ctx);

	scoped_guard(mutex, &ctx->lock) {
		fod_ui = ctx->dim_layer == DRM_PANEL_DIM_LAYER_FOD;
		ctx->dim_layer = DRM_PANEL_DIM_LAYER_NONE;
		ctx->dc_dim_alpha = 0;
		ctx->hw_brightness = 0;
	}

	if (fod_ui)
		sysfs_notify(&ctx->dsi->dev.kobj, NULL, "fod_ui");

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

static int ea8076_dim_get_alpha(struct drm_panel *panel,
				enum drm_panel_dim_layer type, u32 *alpha)
{
	struct ea8076 *ctx = to_ea8076(panel);
	const struct ea8076_desc *desc = ctx->desc;
	u16 brightness;

	guard(mutex)(&ctx->lock);

	switch (type) {
	case DRM_PANEL_DIM_LAYER_FOD:
		/*
		 * Always wanted while the fingerprint icon is pressed, even
		 * without dimming when the user enabled HBM already.
		 */
		if (ctx->hbm)
			*alpha = 0;
		else
			*alpha = ea8076_brightness_to_alpha(desc->fod_dim_lut,
							    desc->fod_dim_lut_len,
							    ea8076_brightness(ctx));
		return 1;
	case DRM_PANEL_DIM_LAYER_TOP:
		if (!ctx->dc_dimming)
			return 0;

		/* No dimming in HBM or with the backlight off */
		brightness = ea8076_brightness(ctx);
		if (ctx->hbm || !brightness)
			*alpha = 0;
		else
			*alpha = ea8076_brightness_to_alpha(desc->dc_dim_lut,
							    desc->dc_dim_lut_len,
							    brightness);
		return 1;
	default:
		return 0;
	}
}

static void ea8076_dim_update(struct drm_panel *panel,
			      enum drm_panel_dim_layer type, u32 alpha)
{
	struct ea8076 *ctx = to_ea8076(panel);
	bool fod_ui = false;

	scoped_guard(mutex, &ctx->lock) {
		bool dc_adjust = false;

		if (!ctx->panel.prepared)
			break;

		if (type != ctx->dim_layer) {
			/* The fingerprint sensor needs the high brightness mode */
			if (type == DRM_PANEL_DIM_LAYER_FOD) {
				if (!ctx->hbm)
					ea8076_write_hbm(ctx, true);
				fod_ui = true;
			} else if (ctx->dim_layer == DRM_PANEL_DIM_LAYER_FOD) {
				if (!ctx->hbm)
					ea8076_write_hbm(ctx, false);
				fod_ui = true;
			} else {
				/* DC dimming is switched on or off */
				dc_adjust = true;
			}

			ctx->dim_layer = type;
		}

		if (ctx->dim_layer == DRM_PANEL_DIM_LAYER_TOP &&
		    ctx->dc_dim_alpha != alpha) {
			ctx->dc_dim_alpha = alpha;
			dc_adjust = true;
		}

		if (dc_adjust)
			ea8076_dc_adjust(ctx);
	}

	/* Tell the fingerprint HAL that the frame with HBM is on its way */
	if (fod_ui)
		sysfs_notify(&ctx->dsi->dev.kobj, NULL, "fod_ui");
}

static const struct drm_panel_dim_funcs ea8076_dim_funcs = {
	.get_alpha = ea8076_dim_get_alpha,
	.update = ea8076_dim_update,
};

static int ea8076_bl_update_status(struct backlight_device *bl)
{
	struct ea8076 *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);

	guard(mutex)(&ctx->lock);

	/* The DSI link is down while the panel is off */
	if (!ctx->panel.prepared)
		return 0;

	return ea8076_write_brightness(ctx,
				       ea8076_dc_brightness(ctx, brightness));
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

/*
 * High brightness mode requested by the user, e.g. for sunlight readability.
 * While the fingerprint dim layer is shown the panel is in HBM anyway.
 */
static ssize_t hbm_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct ea8076 *ctx = dev_get_drvdata(dev);

	guard(mutex)(&ctx->lock);

	return sysfs_emit(buf, "%d\n", ctx->hbm);
}

static ssize_t hbm_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct ea8076 *ctx = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	guard(mutex)(&ctx->lock);

	if (ctx->hbm == enable)
		return count;

	ctx->hbm = enable;

	if (ctx->panel.prepared && ctx->dim_layer != DRM_PANEL_DIM_LAYER_FOD) {
		ret = ea8076_write_hbm(ctx, enable);
		if (ret)
			return ret;
	}

	return count;
}
static DEVICE_ATTR_RW(hbm);

/*
 * Whether the frames are sent with the fingerprint dim layer and in HBM,
 * pollable: the fingerprint HAL waits for it before it captures the finger.
 */
static ssize_t fod_ui_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct ea8076 *ctx = dev_get_drvdata(dev);

	guard(mutex)(&ctx->lock);

	return sysfs_emit(buf, "%d\n",
			  ctx->dim_layer == DRM_PANEL_DIM_LAYER_FOD);
}
static DEVICE_ATTR_RO(fod_ui);

/*
 * DC dimming requested by the user. It takes effect with the next frame, the
 * panel brightness changes together with the dim layer.
 */
static ssize_t dc_dimming_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct ea8076 *ctx = dev_get_drvdata(dev);

	guard(mutex)(&ctx->lock);

	return sysfs_emit(buf, "%d\n", ctx->dc_dimming);
}

static ssize_t dc_dimming_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct ea8076 *ctx = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	guard(mutex)(&ctx->lock);

	ctx->dc_dimming = enable;

	return count;
}
static DEVICE_ATTR_RW(dc_dimming);

static struct attribute *ea8076_attrs[] = {
	&dev_attr_hbm.attr,
	&dev_attr_fod_ui.attr,
	&dev_attr_dc_dimming.attr,
	NULL
};
ATTRIBUTE_GROUPS(ea8076);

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

	ret = devm_mutex_init(dev, &ctx->lock);
	if (ret)
		return ret;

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
	ctx->panel.dim_funcs = &ea8076_dim_funcs;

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

static const struct ea8076_dim_lut ea8076_f2_fod_dim_lut[] = {
	{ 0, 0xff }, { 4, 0xeb }, { 8, 0xea }, { 12, 0xe9 },
	{ 13, 0xe8 }, { 20, 0xe5 }, { 24, 0xe3 }, { 30, 0xe0 },
	{ 68, 0xd0 }, { 133, 0xc0 }, { 218, 0xb0 }, { 328, 0xa0 },
	{ 486, 0x90 }, { 642, 0x80 }, { 832, 0x70 }, { 1043, 0x60 },
	{ 1267, 0x50 }, { 1500, 0x40 }, { 1770, 0x30 }, { 2000, 0x24 },
	{ 2047, 0x21 },
};

static const struct ea8076_dim_lut ea8076_f3b_fod_dim_lut[] = {
	{ 0, 0xff }, { 3, 0xf3 }, { 13, 0xe8 }, { 31, 0xdd },
	{ 58, 0xd2 }, { 96, 0xc6 }, { 143, 0xbb }, { 200, 0xb0 },
	{ 269, 0xa5 }, { 348, 0x9a }, { 439, 0x8f }, { 551, 0x83 },
	{ 667, 0x78 }, { 794, 0x6e }, { 934, 0x63 }, { 1086, 0x58 },
	{ 1250, 0x4d }, { 1427, 0x42 }, { 1618, 0x37 }, { 1821, 0x2c },
	{ 2047, 0x21 },
};

static const struct ea8076_dim_lut ea8076_f3m_fod_dim_lut[] = {
	{ 0, 0xff }, { 3, 0xf4 }, { 13, 0xe9 }, { 31, 0xde },
	{ 58, 0xd3 }, { 96, 0xc8 }, { 143, 0xbd }, { 200, 0xb2 },
	{ 269, 0xa7 }, { 348, 0x9c }, { 439, 0x91 }, { 551, 0x85 },
	{ 667, 0x7a }, { 794, 0x6f }, { 934, 0x64 }, { 1086, 0x59 },
	{ 1250, 0x4e }, { 1427, 0x43 }, { 1618, 0x38 }, { 1821, 0x2d },
	{ 2047, 0x22 },
};

static const struct ea8076_dim_lut ea8076_f2_f3m_dc_dim_lut[] = {
	{ 0, 0xff }, { 1, 0xf2 }, { 4, 0xe6 }, { 9, 0xd9 },
	{ 18, 0xcc }, { 29, 0xbf }, { 43, 0xb3 }, { 60, 0xa6 },
	{ 81, 0x99 }, { 106, 0x8c }, { 132, 0x80 }, { 163, 0x73 },
	{ 198, 0x66 }, { 237, 0x59 }, { 277, 0x4d }, { 323, 0x40 },
	{ 373, 0x33 }, { 428, 0x26 }, { 481, 0x1a }, { 544, 0x0d },
	{ 610, 0x00 },
};

static const struct ea8076_dim_lut ea8076_f3b_dc_dim_lut[] = {
	{ 0, 0xff }, { 1, 0xf0 }, { 4, 0xe4 }, { 9, 0xd8 },
	{ 18, 0xca }, { 29, 0xbe }, { 43, 0xb1 }, { 60, 0xa4 },
	{ 81, 0x97 }, { 106, 0x8a }, { 132, 0x7e }, { 163, 0x72 },
	{ 198, 0x65 }, { 237, 0x58 }, { 277, 0x4c }, { 323, 0x3f },
	{ 373, 0x32 }, { 428, 0x25 }, { 481, 0x1a }, { 544, 0x0d },
	{ 610, 0x00 },
};

static const struct ea8076_desc ea8076_f2_desc = {
	.mode = &ea8076_f2_mode,
	.ofc = { MCS_OFC_CTRL, 0x11, 0x55, 0xa6, 0x75, 0xa3, 0xb6, 0x85,
		 0x7a, 0x00, 0x1a, 0xb8 },
	.hfp = 0x16,
	.fod_dim_lut = ea8076_f2_fod_dim_lut,
	.fod_dim_lut_len = ARRAY_SIZE(ea8076_f2_fod_dim_lut),
	.dc_dim_lut = ea8076_f2_f3m_dc_dim_lut,
	.dc_dim_lut_len = ARRAY_SIZE(ea8076_f2_f3m_dc_dim_lut),
};

static const struct ea8076_desc ea8076_f3b_desc = {
	.mode = &ea8076_f3_mode,
	.ofc = { MCS_OFC_CTRL, 0x11, 0x75, 0xa6, 0x75, 0xa3, 0xb6, 0x85,
		 0x7a, 0x00, 0x32, 0x32 },
	.fod_dim_lut = ea8076_f3b_fod_dim_lut,
	.fod_dim_lut_len = ARRAY_SIZE(ea8076_f3b_fod_dim_lut),
	.dc_dim_lut = ea8076_f3b_dc_dim_lut,
	.dc_dim_lut_len = ARRAY_SIZE(ea8076_f3b_dc_dim_lut),
};

static const struct ea8076_desc ea8076_f3m_desc = {
	.mode = &ea8076_f3_mode,
	.ofc = { MCS_OFC_CTRL, 0x11, 0x75, 0xa6, 0x75, 0xa3, 0xb6, 0x85,
		 0x7a, 0x00, 0x32, 0x32 },
	.fod_dim_lut = ea8076_f3m_fod_dim_lut,
	.fod_dim_lut_len = ARRAY_SIZE(ea8076_f3m_fod_dim_lut),
	.dc_dim_lut = ea8076_f2_f3m_dc_dim_lut,
	.dc_dim_lut_len = ARRAY_SIZE(ea8076_f2_f3m_dc_dim_lut),
};

static const struct of_device_id ea8076_of_match[] = {
	{ .compatible = "samsung,ea8076-f2", .data = &ea8076_f2_desc },
	{ .compatible = "samsung,ea8076-f3b", .data = &ea8076_f3b_desc },
	{ .compatible = "samsung,ea8076-f3m", .data = &ea8076_f3m_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ea8076_of_match);

static struct mipi_dsi_driver ea8076_driver = {
	.probe = ea8076_probe,
	.remove = ea8076_remove,
	.driver = {
		.name = "panel-samsung-ea8076",
		.of_match_table = ea8076_of_match,
		.dev_groups = ea8076_groups,
	},
};
module_mipi_dsi_driver(ea8076_driver);

MODULE_DESCRIPTION("DRM driver for Samsung EA8076 based Xiaomi command mode DSI panels");
MODULE_LICENSE("GPL");
