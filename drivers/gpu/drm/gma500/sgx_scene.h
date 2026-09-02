/* SGX scene binding and fire - the register work that has to precede a kick.
 *
 * A transcription of emit_scene_setup(), scene_fire_common(),
 * xpsb_oom_partial() and xpsb_scene_switch_fire() in
 * tools/xpsb-open/xpsb_hw.c, which come in turn from Xpsb_scene_switch_fire at
 * 0x4550 and the unnamed helper at 0x4030. That code renders frames on real
 * hardware today, so it is the tested article; this file must not diverge from
 * it, and test/sgx_scene_test.c compares the two write for write across every
 * reachable path rather than trusting the transcription.
 *
 * As in sgx_kick.h, register access and the clock are injected so the same
 * sequence serves readl/writel in the module and a recording harness on the
 * host. The debug printing in the bare-metal version is left out: it touches no
 * register and so cannot change what the hardware sees, which the trace
 * comparison also demonstrates rather than assumes.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_SCENE_H_
#define _SGX_SCENE_H_

#include "sgx_kick.h"

#define SGX_S_TA_MTILE_X	0x0208
#define SGX_S_TA_MTILE_Y	0x020c
#define SGX_S_TA_MTILE_SIZE	0x0210
#define SGX_S_TA_MTILE_STRIDE	0x0214
#define SGX_S_TA_REGION_BASE	0x021c
#define SGX_S_TA_PARAM_BASE	0x0220
#define SGX_S_TA_START		0x0224
#define SGX_S_TA_ZLS_BASE	0x0234
#define SGX_S_TA_PIXEL_EXTENT	0x0248
#define SGX_S_TA_CTRL2		0x024c
#define SGX_S_TA_STATE		0x0274

#define SGX_S_3D_STATUS		0x0404
#define SGX_S_3D_PARAM_BASE	0x0408
#define SGX_S_ISP_CTRL		0x0414
#define SGX_S_DPM_STATE		0x0480

#define SGX_S_DPM_TA_LOCAL_B	0x0624
#define SGX_S_DPM_PAGE_TABLE	0x062c
#define SGX_S_DPM_ALLOC_MODE	0x0630
#define SGX_S_DPM_STATE_TABLE	0x0634
#define SGX_S_DPM_CONTEXT	0x063c
#define SGX_S_DPM_PARTIAL	0x0658
#define SGX_S_DPM_ZLS_ENABLE	0x065c
#define SGX_S_DPM_STATUS	0x0720
#define SGX_S_DPM_FREE		0x0724
#define SGX_S_DPM_REQUEST	0x0694
#define SGX_S_DPM_REQUEST2	0x0698
#define SGX_S_DPM_MODE		0x069c
/* EUR_CR_BIF_ZLS_REQ_BASE, from the vendor's sgx535defs.h - a requestor base,
 * not a flush. The render kick pulses no BIF flush at all. */
#define SGX_S_BIF_ZLS_REQ_BASE	0x0cb0

/* EUR_CR_ISP_ZLSCTL (0x0480) load and store enables, from the vendor's
 * sgx535defs.h:1281-1323. Bits 21 and 22 are the mask plane - the ISP's
 * per-pixel record of which pixels a partial render has already written, the
 * one piece of the vendor's SPM the driver does not do. */
#define SGX_S_ZLS_SLOADEN	0x00000002u
#define SGX_S_ZLS_ZLOADEN	0x00000004u
#define SGX_S_ZLS_ZSTOREEN	0x00000010u
#define SGX_S_ZLS_SSTOREEN	0x00000080u
#define SGX_S_ZLS_LOADMASK	0x00200000u
#define SGX_S_ZLS_STOREMASK	0x00400000u

/* sgx_spm, per bit. Store and load are separate because the vendor's two
 * halves run on different renders and either alone is a measurable change. */
#define SGX_S_SPM_STORE		1u
#define SGX_S_SPM_LOAD		2u
#define SGX_S_SPM_PROCESS_EMPTY	4u

#define SGX_S_EV_DPM_A		0x00000010u
#define SGX_S_EV_DPM_B		0x00000020u
#define SGX_S_EV_DPM_C		0x00000040u
#define SGX_S_EV_DPM_D		0x00000200u
#define SGX_S_EV_TA_SETUP	0x00100a40u

#define SGX_S_SCENE_FLAG_DIRTY		(1u << 0)
#define SGX_S_SCENE_FLAG_COMPLETE	(1u << 1)
#define SGX_S_SCENE_FLAG_SETUP		(1u << 2)
#define SGX_S_SCENE_FLAG_SETUP_ONLY	(1u << 3)
/* The raster pass hands the parameter memory back when this is set. Without it
 * the DPM keeps every page a frame binned into, and an animation walks off the
 * end of the heap after a fixed number of frames. */
#define SGX_S_FIRE_FLAG_RASTER_DEALLOC	(1u << 0)
#define SGX_S_FIRE_FLAG_XHW_OOM		(1u << 24)
#define SGX_S_SCENE_ENGINE_TA		0
#define SGX_S_SCENE_ENGINE_RASTER	1

/* scheduler completion actions, from psb_reg.h */
#define SGX_S_RASTER_BLOCK	0
#define SGX_S_RASTER	1
#define SGX_S_RETURN	2
#define SGX_S_TA	3

/* Everything the scene work needs beyond register access. alloc_mode mirrors
 * SGX_DPM_ALLOC_MODE so a redundant write can be skipped, which is not an
 * optimisation - the DPM acts on the write, not the value. */
struct sgx_scene_env {
	struct sgx_kick_env k;
	unsigned int alloc_mode;
	int isp_reset;		/* reset the ISP before each render */
	int zls;			/* keep the DPM's Z load/store on for an
					 * ordinary fire, not only a recovery */
	unsigned int oom_page_table;	/* GPU address of the private DPM table */
	unsigned int (*regions)[2];	/* its CPU mapping, 17 records, or NULL */
	unsigned int spm;		/* mask-plane accumulation, SGX_S_SPM_* */
};

/* The mask plane rides with the depth store and the depth load rather than
 * being enabled on its own: the vendor's partial render stores it whenever it
 * stores depth (spm.asm:2620-2628) and loads it only on a macro tile a partial
 * render has already touched (spm.asm:2634-2643), which is the condition the
 * caller here already has in cookie[13]. Neither is ever invented - if the
 * client's ZLSCTL carries no depth store or no depth load there is no plane to
 * write or nothing to read, and asking for one addresses memory the client
 * never sized. */
static inline unsigned int sgx_spm_store(const struct sgx_scene_env *s,
					 unsigned int zls)
{
	if ((s->spm & SGX_S_SPM_STORE) && (zls & SGX_S_ZLS_ZSTOREEN))
		zls |= SGX_S_ZLS_STOREMASK;
	return zls;
}

static inline unsigned int sgx_spm_load(const struct sgx_scene_env *s,
					unsigned int zls)
{
	if ((s->spm & SGX_S_SPM_LOAD) && (zls & SGX_S_ZLS_ZLOADEN))
		zls |= SGX_S_ZLS_LOADMASK;
	return zls;
}

static inline void sgx_set_alloc_mode(struct sgx_scene_env *s, unsigned int v)
{
	if (v == s->alloc_mode)
		return;
	s->alloc_mode = v;
	s->k.wr(s->k.priv, SGX_S_DPM_ALLOC_MODE, v);
}

/* The DPM's Z load and store, which the vendor only ever turns on for an
 * out-of-memory recovery. With it set the DPM marks the region headers the
 * tiler writes with EURASIA_REGIONHEADER0_ZLOAD/ZSTOREENABLE, which is the
 * hardware's only per-region depth load switch - the ISP's own 0x0480 carries
 * the ZLS formats and nothing that enables a load. cookie[9] is the ZLS area's
 * offset inside the scene. Off unless sgx_zls says otherwise. */
static inline void sgx_zls_arm(struct sgx_scene_env *s,
			       const unsigned int *cookie, unsigned int offset)
{
	const struct sgx_kick_env *e = &s->k;

	if (!s->zls)
		return;
	e->wr(e->priv, SGX_S_TA_ZLS_BASE, offset + cookie[9]);
	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 1);
}

/* Program the macro-tile geometry from a scene cookie. Shared by the clean TA
 * setup and by the fire helper. Returns the region base it consumed. */
static inline unsigned int sgx_emit_scene_setup(const struct sgx_kick_env *e,
						const unsigned int *cookie,
						unsigned int offset)
{
	e->wr(e->priv, SGX_S_TA_MTILE_X, cookie[2]);
	e->wr(e->priv, SGX_S_TA_MTILE_Y, cookie[3]);
	e->wr(e->priv, SGX_S_TA_MTILE_STRIDE, cookie[4]);
	e->wr(e->priv, SGX_S_TA_MTILE_SIZE, cookie[5]);
	e->wr(e->priv, SGX_S_TA_PIXEL_EXTENT, cookie[6]);
	offset += cookie[7];
	e->wr(e->priv, SGX_S_TA_REGION_BASE, offset);
	return offset;
}

/* The unnamed helper at 0x4030, reached from both fire paths. It binds the
 * scene, and on a raster fire decides whether this is a normal render or the
 * second half of an out-of-memory partial render. */
static inline int sgx_scene_fire_common(struct sgx_scene_env *s,
					unsigned int *cookie, int is_raster,
					unsigned int offset, unsigned int flags,
					const unsigned int *oom_cmds,
					unsigned int num_oom_cmds,
					unsigned int *rca)
{
	const struct sgx_kick_env *e = &s->k;
	unsigned int wait_ev = 0, dpm_state = 0, extra = 0, mask, ctx_val;
	unsigned int i, n;

	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 0);

	if ((flags & (SGX_S_SCENE_FLAG_DIRTY | SGX_S_SCENE_FLAG_SETUP_ONLY)) ==
	    SGX_S_SCENE_FLAG_DIRTY) {
		e->wr(e->priv, SGX_S_DPM_PAGE_TABLE, offset + cookie[10]);
		e->wr(e->priv, SGX_S_DPM_STATE_TABLE, offset + cookie[11]);
		e->wr(e->priv, SGX_S_DPM_REQUEST, 4);
		e->wr(e->priv, SGX_S_DPM_REQUEST2, 4);
		wait_ev = 0x120;
		if (!(flags & SGX_S_SCENE_FLAG_COMPLETE)) {
			e->wr(e->priv, SGX_S_TA_PARAM_BASE, offset + cookie[8]);
			e->wr(e->priv, SGX_S_TA_ZLS_BASE, offset + cookie[9]);
			e->wr(e->priv, SGX_S_TA_CTRL2, 2);
			sgx_wrb(e, SGX_S_TA_START, 0x80000000);
			wait_ev = 0x200920;
		}
	}

	if (!(flags & SGX_S_SCENE_FLAG_SETUP))
		goto out;

	if (!is_raster) {
		sgx_emit_scene_setup(e, cookie, offset);
		goto out;
	}
	if (is_raster != 1)
		goto out;

	*rca = SGX_S_RETURN;
	if (cookie[14] == 0)
		goto fire;

	if (!(cookie[13] & 0x80000000u) && num_oom_cmds != 0) {
		/* First pass of an OOM recovery: render what the tile arrays
		 * already hold, then come back for the rest. */
		cookie[13] |= 0x80000000u;
		e->wr(e->priv, SGX_S_DPM_PARTIAL, 0);
		e->wr(e->priv, SGX_S_DPM_CONTEXT, 0);
		*rca = SGX_S_RASTER;
		e->wr(e->priv, SGX_S_3D_STATUS, 3);
		goto tail;
	}

	cookie[13] |= 0x80000000u;
	dpm_state = e->rd(e->priv, SGX_S_DPM_STATE);
	if ((dpm_state & 0x30000) == 0x30000)
		e->wr(e->priv, SGX_S_BIF_ZLS_REQ_BASE, 0x30000000);
	/* PROCESSEMPTY. The vendor sets it for every SPM render (spm.asm:2653,
	 * unconditional once BRN 23870 is preprocessed for this core), because
	 * a region with no objects in this pass still has to run its Z/S and
	 * mask store or the tile is left stale for the next one. Cleared here
	 * otherwise, which is what the bare-metal recovery was transcribed
	 * from. */
	if (s->spm & SGX_S_SPM_PROCESS_EMPTY)
		e->wr(e->priv, SGX_S_ISP_CTRL,
		      e->rd(e->priv, SGX_S_ISP_CTRL) | 0x100u);
	else
		e->wr(e->priv, SGX_S_ISP_CTRL,
		      e->rd(e->priv, SGX_S_ISP_CTRL) & ~0x100u);

	if (cookie[14] == 2) {
		if ((cookie[13] & 0xffff) != 0) {
			/* The resume, and the vendor's render that finishes
			 * the scene: load what the partial renders stored,
			 * mask included, and add no store of its own
			 * (3d.asm:3255-3268). */
			dpm_state = sgx_spm_load(s, dpm_state | 6);
			e->wr(e->priv, SGX_S_DPM_STATE, dpm_state);
			n = num_oom_cmds >> 1;
			for (i = 0; i < n; i++)
				e->wr(e->priv, oom_cmds[2 * i],
				      oom_cmds[2 * i + 1]);
		}
		cookie[14] = 0;
		cookie[13] = 0;
		*rca = SGX_S_RETURN;
		goto fire;
	}

	/* Drain the three DPM phases, swapping the allocation context in the
	 * middle, so the partially built scene can be rasterised on its own. */
	ctx_val = (s->alloc_mode & ~3u) | ((s->alloc_mode & 4) ? 1u : 2u);
	sgx_set_alloc_mode(s, ctx_val);
	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, ((cookie[15] >> 4) ^ 1u) & 1u);
	e->wr(e->priv, SGX_S_DPM_PAGE_TABLE, offset + cookie[10]);

	e->wr(e->priv, SGX_S_DPM_REQUEST, 1);
	if (sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_DPM_A,
				SGX_S_EV_DPM_A, SGX_K_EVENT_HOST_CLEAR,
				SGX_S_EV_DPM_A))
		goto fail;
	e->wr(e->priv, SGX_S_DPM_REQUEST, 2);
	if (sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_DPM_C,
				SGX_S_EV_DPM_C, SGX_K_EVENT_HOST_CLEAR,
				SGX_S_EV_DPM_C))
		goto fail;

	sgx_set_alloc_mode(s, ctx_val ^ 1u);
	e->wr(e->priv, SGX_S_DPM_REQUEST, 4);
	if (sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_DPM_B,
				SGX_S_EV_DPM_B, SGX_K_EVENT_HOST_CLEAR,
				SGX_S_EV_DPM_B)) {
		e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 0);
		return -22;	/* -EINVAL */
	}
	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 0);

	*rca = SGX_S_TA;
	cookie[14] = 2;
	if (cookie[15] & 0x10) {
		dpm_state |= 6;
		mask = 0xffff;
		extra = 0;
		ctx_val = 3;
	} else {
		unsigned int slot = cookie[15] & 0xf;

		mask = 1u << slot;
		extra = slot * cookie[1] * 12u;
		ctx_val = 2;
	}
	if (cookie[13] & mask) {
		n = num_oom_cmds >> 1;
		for (i = 0; i < n; i++)
			e->wr(e->priv, oom_cmds[2 * i], oom_cmds[2 * i + 1]);
		/* This macro tile has been partially rendered before, so there
		 * is a mask plane to consume - the vendor's per-render-target
		 * SGXMKIF_HWRTDATA_RT_STATUS_SPMRENDER, per macro tile. */
		dpm_state = sgx_spm_load(s, dpm_state | 6);
	} else {
		cookie[13] |= mask;
	}
	dpm_state = sgx_spm_store(s, dpm_state | 0x90);
	e->wr(e->priv, SGX_S_DPM_STATE, dpm_state);
	e->wr(e->priv, SGX_S_DPM_CONTEXT, ctx_val);
	e->wr(e->priv, SGX_S_DPM_PARTIAL, 1);
	goto tail;

fire:
	e->wr(e->priv, SGX_S_DPM_CONTEXT, 3);
	e->wr(e->priv, SGX_S_DPM_PARTIAL, 0);
	extra = 0;
tail:
	offset += cookie[7];
	e->wr(e->priv, SGX_S_3D_PARAM_BASE, offset + extra);
out:
	if (!wait_ev)
		return 0;
	return sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, wait_ev,
				   wait_ev, SGX_K_EVENT_HOST_CLEAR, wait_ev);
fail:
	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 0);
	return -22;	/* -EINVAL */
}

/* Xpsb_oom_abort at 0x3cf0, transcribed from xpsb_oom_abort() in
 * tools/xpsb-open/xpsb_hw.c:734-758: stop the tiler and choose the recovery
 * mode. It does not grow the parameter heap - the answer it gives back asks
 * for a partial render, which rasters what is already binned and then resumes
 * the tiler into the pages that frees.
 *
 * cookie[15] latches the DPM status: bit 4 means a global abort, every macro
 * tile, and bits 3:0 name the one the DPM picked otherwise. cookie[13] bit 30
 * is set by the previous resume when almost no headroom came back, and
 * escalates the next abort to global - which is what stops a scene from
 * recovering forever without making progress. */
static inline int sgx_oom_abort(struct sgx_scene_env *s, unsigned int *cookie,
				unsigned int *bca, unsigned int *rca,
				unsigned int *oflags)
{
	const struct sgx_kick_env *e = &s->k;
	unsigned int status = e->rd(e->priv, SGX_S_DPM_STATUS);

	cookie[15] = status;
	if (cookie[13] & 0x40000000u) {
		if (!(status & 0x10))
			cookie[15] = 0x10;
		sgx_wrb(e, SGX_S_DPM_MODE, 4);
	} else {
		sgx_wrb(e, SGX_S_DPM_MODE, (status & 0x10) ? 4 : 2);
	}

	*bca = SGX_S_RASTER_BLOCK;
	*rca = SGX_S_TA;
	*oflags = SGX_S_FIRE_FLAG_XHW_OOM;
	cookie[14] = 1;
	return 0;
}

/* The out-of-memory branch of Xpsb_scene_switch_fire at 0x47b8: the tiler
 * resume, phase five of the partial render. The DPM rewrites its page table
 * once per allocation context, so the high halves of the per-context tile
 * counters are saved across the swap and put back. Whether any headroom came
 * back is recorded in cookie[13] bit 30, which is what stops the next
 * out-of-memory from livelocking. */
static inline int sgx_oom_partial(struct sgx_scene_env *s, unsigned int *cookie)
{
	const struct sgx_kick_env *e = &s->k;
	unsigned int save[16] = { 0 }, n, i, slot;
	int save_all = (cookie[15] & 0x10) != 0;

	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, ((cookie[15] >> 4) ^ 1u) & 1u);
	sgx_set_alloc_mode(s, (s->alloc_mode & ~1u) |
			      ((s->alloc_mode >> 1) & 1u));
	e->wr(e->priv, SGX_S_DPM_PAGE_TABLE, s->oom_page_table);
	e->wr(e->priv, SGX_S_DPM_REQUEST, 1);
	if (sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_DPM_A,
				SGX_S_EV_DPM_A, SGX_K_EVENT_HOST_CLEAR,
				SGX_S_EV_DPM_A))
		goto fail;

	slot = cookie[15] & 0xf;
	n = save_all ? ((cookie[0] == 0) ? 4u : 16u) : 0u;
	if (s->regions) {
		if (save_all)
			for (i = 0; i < n; i++)
				save[i] = s->regions[i][1] & 0xffff0000u;
		else
			save[slot] = s->regions[slot][1] & 0xffff0000u;
	}

	sgx_set_alloc_mode(s, (s->alloc_mode & ~1u) |
			      ((s->alloc_mode >> 2) & 1u));
	e->wr(e->priv, SGX_S_DPM_REQUEST, 1);
	if (sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_DPM_A,
				SGX_S_EV_DPM_A, SGX_K_EVENT_HOST_CLEAR,
				SGX_S_EV_DPM_A))
		goto fail;

	if (s->regions) {
		if (save_all)
			for (i = 0; i < n; i++)
				s->regions[i][1] =
					(s->regions[i][1] & 0xffff) | save[i];
		else
			s->regions[slot][1] =
				(s->regions[slot][1] & 0xffff) | save[slot];
	}

	e->wr(e->priv, SGX_S_DPM_REQUEST, 4);
	if (sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_DPM_B,
				SGX_S_EV_DPM_B, SGX_K_EVENT_HOST_CLEAR,
				SGX_S_EV_DPM_B))
		goto fail;
	e->wr(e->priv, SGX_S_DPM_REQUEST2, 2);
	if (sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_DPM_D,
				SGX_S_EV_DPM_D, SGX_K_EVENT_HOST_CLEAR,
				SGX_S_EV_DPM_D))
		goto fail;

	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 0);
	if (((e->rd(e->priv, SGX_S_DPM_TA_LOCAL_B) & 0xffff) -
	     (e->rd(e->priv, SGX_S_DPM_FREE) >> 16)) <= 0x1f)
		cookie[13] |= 0x40000000u;
	else
		cookie[13] &= ~0x40000000u;
	sgx_wrb(e, SGX_S_DPM_MODE, 1);
	return 0;

fail:
	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 0);
	return 0;
}

/* Xpsb_scene_switch_fire at 0x4550. */
static inline int sgx_scene_switch_fire(struct sgx_scene_env *s,
					unsigned int fire_flags,
					unsigned int hw_context,
					unsigned int *cookie,
					unsigned int offset, unsigned int engine,
					unsigned int flags,
					const unsigned int *oom_cmds,
					unsigned int num_oom_cmds,
					unsigned int *rca)
{
	const struct sgx_kick_env *e = &s->k;
	unsigned int ctx_bit = (hw_context == 1) ? 1u : 0u;
	unsigned int base = (s->alloc_mode & ~1u) | ctx_bit;

	if (engine == SGX_S_SCENE_ENGINE_RASTER) {
		sgx_set_alloc_mode(s, (base & ~2u) | (ctx_bit << 1));
		if ((flags & (SGX_S_SCENE_FLAG_DIRTY |
			      SGX_S_SCENE_FLAG_COMPLETE)) !=
		    (SGX_S_SCENE_FLAG_DIRTY | SGX_S_SCENE_FLAG_COMPLETE))
			return 0;
		if (sgx_scene_fire_common(s, cookie, 1, offset, flags,
					  oom_cmds, num_oom_cmds, rca) == -22)
			return 0;
		sgx_zls_arm(s, cookie, offset);
		sgx_kick_render(e);
		return 0;
	}
	if (engine != SGX_S_SCENE_ENGINE_TA)
		return 0;

	sgx_set_alloc_mode(s, (base & ~4u) | (ctx_bit << 2));

	if (fire_flags & SGX_S_FIRE_FLAG_XHW_OOM)
		return sgx_oom_partial(s, cookie);

	if (flags & SGX_S_SCENE_FLAG_DIRTY) {
		sgx_scene_fire_common(s, cookie, 0, offset, flags, NULL, 0, rca);
		sgx_zls_arm(s, cookie, offset);
		sgx_kick_ta(e);
		return 0;
	}

	/* Clean scene: bind the parameter buffer and start the tiler. */
	e->wr(e->priv, SGX_S_TA_PARAM_BASE, offset + cookie[8]);
	e->wr(e->priv, SGX_S_DPM_ZLS_ENABLE, 0);
	sgx_zls_arm(s, cookie, offset);
	e->wr(e->priv, SGX_S_DPM_REQUEST, 2);
	e->wr(e->priv, SGX_S_DPM_REQUEST2, 2);
	e->wr(e->priv, SGX_S_TA_CTRL2, 1);
	sgx_wrb(e, SGX_S_TA_START, 0x80000000);
	if (flags & SGX_S_SCENE_FLAG_SETUP) {
		sgx_emit_scene_setup(e, cookie, offset);
		e->wr(e->priv, SGX_S_TA_STATE, 0);
	}
	sgx_kick_wait_clear(e, 0, 0, 0, SGX_K_EVENT_STATUS, SGX_S_EV_TA_SETUP,
			    SGX_S_EV_TA_SETUP, SGX_K_EVENT_HOST_CLEAR,
			    SGX_S_EV_TA_SETUP);
	sgx_kick_ta(e);
	return 0;
}

#endif
