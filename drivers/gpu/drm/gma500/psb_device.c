// SPDX-License-Identifier: GPL-2.0-only
/**************************************************************************
 * Copyright (c) 2011, Intel Corporation.
 * All Rights Reserved.
 *
 **************************************************************************/

#include <drm/drm.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_print.h>

#include "gma_device.h"
#include "intel_bios.h"
#include "psb_device.h"
#include "psb_drv.h"
#include "psb_intel_reg.h"
#include "psb_reg.h"

static int psb_output_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	psb_intel_lvds_init(dev, &dev_priv->mode_dev);
	psb_intel_sdvo_init(dev, SDVOB);
	return 0;
}

/*
 *	Poulsbo Backlight Interfaces
 */

#define BLC_PWM_PRECISION_FACTOR 100	/* 10000000 */
#define BLC_PWM_FREQ_CALC_CONSTANT 32
#define MHz 1000000

#define PSB_BLC_PWM_PRECISION_FACTOR    10
#define PSB_BLC_MAX_PWM_REG_FREQ        0xFFFE
#define PSB_BLC_MIN_PWM_REG_FREQ        0x2

#define PSB_BACKLIGHT_PWM_POLARITY_BIT_CLEAR (0xFFFE)
#define PSB_BACKLIGHT_PWM_CTL_SHIFT	(16)

static int psb_backlight_setup(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	unsigned long core_clock;
	/* u32 bl_max_freq; */
	/* unsigned long value; */
	u16 bl_max_freq;
	uint32_t value;
	uint32_t blc_pwm_precision_factor;

	/* get bl_max_freq and pol from dev_priv*/
	if (!dev_priv->lvds_bl) {
		dev_err(dev->dev, "Has no valid LVDS backlight info\n");
		return -ENOENT;
	}
	bl_max_freq = dev_priv->lvds_bl->freq;
	blc_pwm_precision_factor = PSB_BLC_PWM_PRECISION_FACTOR;

	core_clock = dev_priv->core_freq;

	value = (core_clock * MHz) / BLC_PWM_FREQ_CALC_CONSTANT;
	value *= blc_pwm_precision_factor;
	value /= bl_max_freq;
	value /= blc_pwm_precision_factor;

	if (value > (unsigned long long)PSB_BLC_MAX_PWM_REG_FREQ ||
		 value < (unsigned long long)PSB_BLC_MIN_PWM_REG_FREQ)
				return -ERANGE;
	else {
		value &= PSB_BACKLIGHT_PWM_POLARITY_BIT_CLEAR;
		REG_WRITE(BLC_PWM_CTL,
			(value << PSB_BACKLIGHT_PWM_CTL_SHIFT) | (value));
	}

	psb_intel_lvds_set_brightness(dev, PSB_MAX_BRIGHTNESS);

	return 0;
}

/*
 *	Display FIFO watermarks
 *
 *	Transcribed from psbCalculateWaterMark() and psbSetWatermarks() in
 *	xserver-xorg-video-psb-0.32.1/src/psb_crtc.c:342-515, with the register
 *	layouts from src/psb_driver.h:1074-1148 and the constants from
 *	src/i810_reg.h:2287-2303. Nothing here programmed them, so every mode
 *	ran on whatever the firmware left behind for the panel it booted with,
 *	and a wider or faster pipe than that underruns the display FIFO.
 */

#define PSB_WM_QUEUE_SIZE		16
#define PSB_WM_SR_EXIT_LATENCY		100
#define PSB_WM_BITS_PER_CACHE_LINE	512
#define PSB_WM_FIFO_A_LATENCY		12
#define PSB_WM_FIFO_B_LATENCY		10
#define PSB_WM_DUAL_A_LATENCY		15
#define PSB_WM_MAX_FIFO_START		128
#define PSB_WM_PRECISION		10000
#define PSB_WM_ROUNDING			5000

/* What one pipe drains from its FIFO while the memory controller is away for
 * @latency of its own clocks, in FIFO entries. */
static u32 psb_wm_drain(struct drm_psb_private *dev_priv, u32 latency,
			u32 dotclock_mhz, u32 bpp)
{
	u32 per_line = PSB_WM_BITS_PER_CACHE_LINE / bpp;
	u32 ratio = (dotclock_mhz * PSB_WM_PRECISION) / dev_priv->mem_freq;

	return ((latency * (ratio / per_line)) + PSB_WM_ROUNDING) /
		PSB_WM_PRECISION;
}

/* The level the plane has to refill from, given the FIFO it starts with. A
 * mode the FIFO cannot cover at all drains past zero; the vendor lets that
 * wrap, which writes a large watermark into a small field. Clamp instead and
 * say so - the mode is beyond what this pipe can feed. */
static u32 psb_wm_level(struct drm_device *dev, u32 start, bool sr_exit,
			u32 latency, u32 dotclock_mhz, u32 bpp)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 drain;

	if (!dotclock_mhz || !bpp || !dev_priv->mem_freq)
		return 0;

	drain = psb_wm_drain(dev_priv, PSB_WM_QUEUE_SIZE * latency,
			     dotclock_mhz, bpp);
	if (sr_exit)
		drain += psb_wm_drain(dev_priv, PSB_WM_SR_EXIT_LATENCY,
				      dotclock_mhz, bpp);

	if (drain >= start) {
		drm_dbg_kms(dev, "display FIFO too small: %u of %u entries drain at %u MHz\n",
			    drain, start, dotclock_mhz);
		return 0;
	}

	return start - drain;
}

/* The pipe's dot clock in MHz and its bits per pixel, or zero for both when
 * the plane is not scanning anything out. */
static void psb_wm_pipe(struct drm_device *dev, int pipe, u32 *mhz, u32 *bpp)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct drm_crtc *crtc = dev_priv->pipe_to_crtc_mapping[pipe];
	const struct psb_offset *map = &dev_priv->regmap[pipe];

	*mhz = 0;
	*bpp = 0;

	if (!crtc || !crtc->primary->fb)
		return;
	if (!(REG_READ(map->cntr) & DISPLAY_PLANE_ENABLE))
		return;

	*mhz = crtc->mode.clock / 1000;
	*bpp = crtc->primary->fb->format->cpp[0] * 8;
}

static void psb_update_wm(struct drm_device *dev, struct drm_crtc *unused)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	u32 mhz_a, bpp_a, mhz_b, bpp_b, b_start, c_start, wm_a1, wm_a2, val;

	if (!dev_priv->mem_freq)
		return;

	psb_wm_pipe(dev, 0, &mhz_a, &bpp_a);
	psb_wm_pipe(dev, 1, &mhz_b, &bpp_b);

	/* Neither plane is on, so there is nothing to feed */
	if (!bpp_a && !bpp_b)
		return;

	if (bpp_a && bpp_b) {
		u32 wm_b1, wm_b2;

		/* Each plane gets the share of the FIFO the arbiter gave it */
		val = REG_READ(DSPARB);
		b_start = val & 0x7f;
		c_start = (val >> 7) & 0x7f;
		if (c_start <= b_start)
			return;

		wm_a1 = psb_wm_level(dev, b_start, true, PSB_WM_DUAL_A_LATENCY,
				     mhz_a, bpp_a);
		wm_a2 = psb_wm_level(dev, b_start, false, PSB_WM_DUAL_A_LATENCY,
				     mhz_a, bpp_a);
		wm_b1 = psb_wm_level(dev, c_start - b_start, true,
				     PSB_WM_FIFO_B_LATENCY, mhz_b, bpp_b);
		wm_b2 = psb_wm_level(dev, c_start - b_start, false,
				     PSB_WM_FIFO_B_LATENCY, mhz_b, bpp_b);

		val = REG_READ(FW_BLC1);
		val &= ~((FW_BLC1_WM1_MASK << FW_BLC1_DISPA_WM1_SHIFT) |
			 (FW_BLC1_WM1_MASK << FW_BLC1_DISPB_WM1_SHIFT));
		val |= (wm_a1 & FW_BLC1_WM1_MASK) << FW_BLC1_DISPA_WM1_SHIFT;
		val |= (wm_b1 & FW_BLC1_WM1_MASK) << FW_BLC1_DISPB_WM1_SHIFT;
		REG_WRITE(FW_BLC1, val);

		/* One field for both planes, so the tighter of the two */
		val = REG_READ(FW_BLC_SELF);
		val &= ~(FW_BLC_SELF_DISPAB_WM2_MASK <<
			 FW_BLC_SELF_DISPAB_WM2_SHIFT);
		val |= (min(wm_a2, wm_b2) & FW_BLC_SELF_DISPAB_WM2_MASK) <<
			FW_BLC_SELF_DISPAB_WM2_SHIFT;
		REG_WRITE(FW_BLC_SELF, val);
	} else {
		/* One plane, so it has the whole FIFO */
		u32 mhz = bpp_a ? mhz_a : mhz_b;
		u32 bpp = bpp_a ? bpp_a : bpp_b;
		u32 latency = bpp_a ? PSB_WM_FIFO_A_LATENCY :
				      PSB_WM_FIFO_B_LATENCY;

		wm_a1 = psb_wm_level(dev, PSB_WM_MAX_FIFO_START, true, latency,
				     mhz, bpp);
		wm_a2 = psb_wm_level(dev, PSB_WM_MAX_FIFO_START, false, latency,
				     mhz, bpp);

		val = REG_READ(FW_BLC3);
		val &= ~((FW_BLC3_WM1_STATUS_MASK << FW_BLC3_WM1_STATUS0_SHIFT) |
			 (FW_BLC3_WM1_STATUS_MASK << FW_BLC3_WM1_STATUS1_SHIFT));
		val |= (wm_a2 & FW_BLC3_WM1_STATUS_MASK) <<
			FW_BLC3_WM1_STATUS0_SHIFT;
		val |= (wm_a1 & FW_BLC3_WM1_STATUS_MASK) <<
			FW_BLC3_WM1_STATUS1_SHIFT;
		REG_WRITE(FW_BLC3, val);
	}
	REG_READ(FW_BLC1);
}

/*
 *	Provide the Poulsbo specific chip logic and low level methods
 *	for power management
 */

static void psb_init_pm(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);

	u32 gating = PSB_RSGX32(PSB_CR_CLKGATECTL);
	gating &= ~3;	/* Disable 2D clock gating */
	gating |= 1;
	PSB_WSGX32(gating, PSB_CR_CLKGATECTL);
	PSB_RSGX32(PSB_CR_CLKGATECTL);
}

/**
 *	psb_save_display_registers	-	save registers lost on suspend
 *	@dev: our DRM device
 *
 *	Save the state we need in order to be able to restore the interface
 *	upon resume from suspend
 */
static int psb_save_display_registers(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct gma_connector *gma_connector;
	struct drm_crtc *crtc;
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;
	struct psb_state *regs = &dev_priv->regs.psb;

	/* Display arbitration control + watermarks */
	regs->saveDSPARB = PSB_RVDC32(DSPARB);
	regs->saveDSPFW1 = PSB_RVDC32(DSPFW1);
	regs->saveDSPFW2 = PSB_RVDC32(DSPFW2);
	regs->saveDSPFW3 = PSB_RVDC32(DSPFW3);
	regs->saveDSPFW4 = PSB_RVDC32(DSPFW4);
	regs->saveDSPFW5 = PSB_RVDC32(DSPFW5);
	regs->saveDSPFW6 = PSB_RVDC32(DSPFW6);
	regs->saveCHICKENBIT = PSB_RVDC32(DSPCHICKENBIT);

	/* Save crtc and output state */
	drm_modeset_lock_all(dev);
	list_for_each_entry(crtc, &dev->mode_config.crtc_list, head) {
		if (drm_helper_crtc_in_use(crtc))
			dev_priv->ops->save_crtc(crtc);
	}

	drm_connector_list_iter_begin(dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		gma_connector = to_gma_connector(connector);
		if (gma_connector->save)
			gma_connector->save(connector);
	}
	drm_connector_list_iter_end(&conn_iter);

	drm_modeset_unlock_all(dev);
	return 0;
}

/**
 *	psb_restore_display_registers	-	restore lost register state
 *	@dev: our DRM device
 *
 *	Restore register state that was lost during suspend and resume.
 */
static int psb_restore_display_registers(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct gma_connector *gma_connector;
	struct drm_crtc *crtc;
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;
	struct psb_state *regs = &dev_priv->regs.psb;

	/* Display arbitration + watermarks */
	PSB_WVDC32(regs->saveDSPARB, DSPARB);
	PSB_WVDC32(regs->saveDSPFW1, DSPFW1);
	PSB_WVDC32(regs->saveDSPFW2, DSPFW2);
	PSB_WVDC32(regs->saveDSPFW3, DSPFW3);
	PSB_WVDC32(regs->saveDSPFW4, DSPFW4);
	PSB_WVDC32(regs->saveDSPFW5, DSPFW5);
	PSB_WVDC32(regs->saveDSPFW6, DSPFW6);
	PSB_WVDC32(regs->saveCHICKENBIT, DSPCHICKENBIT);

	/*make sure VGA plane is off. it initializes to on after reset!*/
	PSB_WVDC32(0x80000000, VGACNTRL);

	drm_modeset_lock_all(dev);
	list_for_each_entry(crtc, &dev->mode_config.crtc_list, head)
		if (drm_helper_crtc_in_use(crtc))
			dev_priv->ops->restore_crtc(crtc);

	drm_connector_list_iter_begin(dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		gma_connector = to_gma_connector(connector);
		if (gma_connector->restore)
			gma_connector->restore(connector);
	}
	drm_connector_list_iter_end(&conn_iter);

	drm_modeset_unlock_all(dev);

	/* The restore above writes the pipe registers straight back rather than
	 * going through DPMS, so nothing recomputed the watermarks. */
	psb_update_wm(dev, NULL);
	return 0;
}

static int psb_power_down(struct drm_device *dev)
{
	return 0;
}

static int psb_power_up(struct drm_device *dev)
{
	return 0;
}

/* Poulsbo */
static const struct psb_offset psb_regmap[2] = {
	{
		.fp0 = FPA0,
		.fp1 = FPA1,
		.cntr = DSPACNTR,
		.conf = PIPEACONF,
		.src = PIPEASRC,
		.dpll = DPLL_A,
		.htotal = HTOTAL_A,
		.hblank = HBLANK_A,
		.hsync = HSYNC_A,
		.vtotal = VTOTAL_A,
		.vblank = VBLANK_A,
		.vsync = VSYNC_A,
		.stride = DSPASTRIDE,
		.size = DSPASIZE,
		.pos = DSPAPOS,
		.base = DSPABASE,
		.surf = DSPASURF,
		.addr = DSPABASE,
		.status = PIPEASTAT,
		.linoff = DSPALINOFF,
		.tileoff = DSPATILEOFF,
		.palette = PALETTE_A,
	},
	{
		.fp0 = FPB0,
		.fp1 = FPB1,
		.cntr = DSPBCNTR,
		.conf = PIPEBCONF,
		.src = PIPEBSRC,
		.dpll = DPLL_B,
		.htotal = HTOTAL_B,
		.hblank = HBLANK_B,
		.hsync = HSYNC_B,
		.vtotal = VTOTAL_B,
		.vblank = VBLANK_B,
		.vsync = VSYNC_B,
		.stride = DSPBSTRIDE,
		.size = DSPBSIZE,
		.pos = DSPBPOS,
		.base = DSPBBASE,
		.surf = DSPBSURF,
		.addr = DSPBBASE,
		.status = PIPEBSTAT,
		.linoff = DSPBLINOFF,
		.tileoff = DSPBTILEOFF,
		.palette = PALETTE_B,
	}
};

static int psb_chip_setup(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	dev_priv->regmap = psb_regmap;
	gma_get_core_freq(dev);
	gma_intel_setup_gmbus(dev);
	psb_intel_opregion_init(dev);
	psb_intel_init_bios(dev);
	return 0;
}

static void psb_chip_teardown(struct drm_device *dev)
{
	gma_intel_teardown_gmbus(dev);
}

const struct psb_ops psb_chip_ops = {
	.name = "Poulsbo",
	.pipes = 2,
	.crtcs = 2,
	.hdmi_mask = (1 << 0),
	.lvds_mask = (1 << 1),
	.sdvo_mask = (1 << 0),
	.cursor_needs_phys = 1,
	.sgx_offset = PSB_SGX_OFFSET,
	.chip_setup = psb_chip_setup,
	.chip_teardown = psb_chip_teardown,

	.crtc_helper = &psb_intel_helper_funcs,
	.clock_funcs = &psb_clock_funcs,

	.output_init = psb_output_init,

	.backlight_init = psb_backlight_setup,
	.backlight_set = psb_intel_lvds_set_brightness,
	.backlight_name = "psb-bl",

	.update_wm = psb_update_wm,

	.init_pm = psb_init_pm,
	.save_regs = psb_save_display_registers,
	.restore_regs = psb_restore_display_registers,
	.save_crtc = gma_crtc_save,
	.restore_crtc = gma_crtc_restore,
	.power_down = psb_power_down,
	.power_up = psb_power_up,
};

