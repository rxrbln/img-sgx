/* One frame, from a validated stream to a rendered scene.
 *
 * The phase order here is transcribed from frame_submit() and
 * frame_raster_fire() in tools/baremetal/sgxtri.c, which is what renders every
 * frame this project has produced. Unlike sgx_kick.h and sgx_scene.h it is not
 * compiled from that source at build time - the reference is entangled with
 * sgxtri's frame struct, its out-of-memory loop and its event waits, so there
 * is nothing to extract. This is a transcription checked by reading, and the
 * test asserts the sequence it is supposed to produce rather than comparing
 * against a second implementation. That is a weaker guarantee than the other
 * two headers carry and is worth knowing when reading a pass.
 *
 * The out-of-memory recovery is driven from psb_sgx_render.c rather than here:
 * sgx_scene.h has the phases and this file has the waits, but the loop that
 * decides how many recoveries to allow needs the frame's streams and its
 * scene, which only the submit path holds.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_FIRE_H_
#define _SGX_FIRE_H_

#ifdef __KERNEL__
#include <linux/delay.h>
#endif

#include "sgx_scene.h"

#define SGX_F_SOFT_RESET	0x0080
#define SGX_F_RESET_ISP		0x00000020u	/* _PSB_CS_RESET_ISP_RESET, bit 5 */

/* Events the two passes end on, from psb_reg.h. */
/* psb_irq.c:249-252 - the DPM raises these when the parameter heap runs out.
 * A wait that only tests its own event reports "did not finish" for what is
 * really out-of-memory, which is a different problem with a different fix. */
#define SGX_F_EV_DPM_OOM_MT	(1u << 1)
#define SGX_F_EV_DPM_OOM_GBL	(1u << 2)
#define SGX_F_EV_DPM_MEM_THRESH	(1u << 3)
#define SGX_F_EV_OOM_MASK	(SGX_F_EV_DPM_OOM_MT | SGX_F_EV_DPM_OOM_GBL | \
				 SGX_F_EV_DPM_MEM_THRESH)
/* Only these two mean the heap is actually exhausted. The threshold is a
 * warning the DPM raises well before that, on frames that go on to finish
 * perfectly well - recovering on it aborts a healthy tiler mid-scene, which
 * renders nothing and reports no fault, because the recovery itself
 * succeeds. */
#define SGX_F_EV_OOM_HARD	(SGX_F_EV_DPM_OOM_MT | SGX_F_EV_DPM_OOM_GBL)

#define SGX_F_EV_TA_FINISHED	0x00002000u
/* _PSB_CE_TA_TERMINATE, psb_reg.h:80 - the tiler acknowledging the abort. */
#define SGX_F_EV_TA_TERMINATE	0x00001000u
#define SGX_F_EV_END_RENDER	0x00040000u
/* psb_schedule.c:863-865 - the 3D core telling the DPM it has finished handing
 * parameter pages back. The render ending is only half of a frame; the other
 * half is this. */
#define SGX_F_EV_DPM_3D_MEM_FREE	0x00000001u

/* Apply a validated {offset,value} stream. Validation is the caller's job and
 * has already happened by here - this writes what it is given. */
static inline void sgx_apply_stream(const struct sgx_kick_env *e,
				    const unsigned int *s, unsigned int dwords)
{
	unsigned int i;

	for (i = 0; i + 1 < dwords; i += 2)
		e->wr(e->priv, s[i], s[i + 1]);
}

/* The tiler pass: apply the TA stream, bind the scene and start the tiler.
 *
 * A fresh scene arrives CLEARED and the last pass clears that bit again, so
 * SETUP is all that is left and sgx_scene_switch_fire() takes its clean-scene
 * branch. */
static inline int sgx_fire_ta(struct sgx_scene_env *sc, unsigned int hw_context,
			      const unsigned int *ta,
			      unsigned int ta_dwords, unsigned int *cookie,
			      unsigned int offset,
			      const unsigned int *oom, unsigned int oom_dwords,
			      unsigned int fire_flags, unsigned int *rca)
{
	sgx_apply_stream(&sc->k, ta, ta_dwords);
	return sgx_scene_switch_fire(sc, fire_flags, hw_context,
				     cookie, offset,
				     SGX_S_SCENE_ENGINE_TA,
				     SGX_S_SCENE_FLAG_SETUP, oom, oom_dwords,
				     rca);
}

/* The raster pass.
 *
 * The ISP reset comes first: a ZLS format change needs one, and the reset is
 * two writes rather than one because the bit does not self-clear.
 *
 * The flags are 0x0f. The tiler completing sets DIRTY and COMPLETE, and the
 * fire adds SETUP and SETUP_ONLY because the same hardware scene is still
 * bound. SETUP_ONLY is what skips the page-table rebind and its event
 * handshake inside sgx_scene_fire_common() - without it the raster pass
 * rebinds a scene that is already bound and waits for an event that will not
 * come. */
static inline int sgx_fire_raster(struct sgx_scene_env *sc,
				  unsigned int hw_context,
				  const unsigned int *ras,
				  unsigned int ras_dwords, unsigned int *cookie,
				  unsigned int offset,
				  const unsigned int *oom,
				  unsigned int oom_dwords,
				  unsigned int fire_flags, unsigned int *rca)
{
	const struct sgx_kick_env *e = &sc->k;

	if (sc->isp_reset) {
		e->wr(e->priv, SGX_F_SOFT_RESET, SGX_F_RESET_ISP);
		e->wr(e->priv, SGX_F_SOFT_RESET, 0);
	}
	sgx_apply_stream(e, ras, ras_dwords);

	*rca = SGX_S_RETURN;
	return sgx_scene_switch_fire(sc, fire_flags, hw_context,
				     cookie, offset,
				     SGX_S_SCENE_ENGINE_RASTER,
				     SGX_S_SCENE_FLAG_SETUP |
				     SGX_S_SCENE_FLAG_SETUP_ONLY |
				     SGX_S_SCENE_FLAG_DIRTY |
				     SGX_S_SCENE_FLAG_COMPLETE,
				     oom, oom_dwords, rca);
}

/* Wait for one of the two completion events and acknowledge it. Returns
 * -EBUSY if it never arrives, which on this hardware means the GPU is not
 * coming back on its own. */
static inline int sgx_wait_event(const struct sgx_kick_env *e,
				 unsigned int ev, unsigned int timeout_us)
{
	unsigned int st;
	int ret = sgx_poll_reg_spin(e, SGX_K_EVENT_STATUS, ev, ev, timeout_us,
				    sgx_ev_spin(e));

	if (ret)
		return ret;
	/* Acknowledge the out-of-memory bits raised in the same status word,
	 * not only the event waited for. They are sticky: left set, every
	 * later wait sees them, and the DPM does not carry on recycling
	 * parameter memory - the page index walks off the end of the heap
	 * instead of coming back round. The kernel's own handler drops them
	 * the same way, because the task they belong to has already been
	 * dispatched by the time they are read. */
	st = e->rd(e->priv, SGX_K_EVENT_STATUS);
	e->wr(e->priv, SGX_K_EVENT_HOST_CLEAR, ev | (st & SGX_F_EV_OOM_MASK));
	return 0;
}

/* Wait for an event, but come back early if the DPM says it ran out of
 * parameter memory.
 *
 * Returns 0 when the event arrived, 1 when the out-of-memory bits came up
 * first, and -EBUSY on a timeout. sgx_wait_event() cannot express the middle
 * case, so every out-of-memory looked like a tiler that did not finish - and
 * the fix for the two is not the same one.
 *
 * Transcribed from wait_event() in tools/baremetal/sgxtri.c:3846-3938. The OOM
 * bits are acknowledged here, as they are there, because the recovery has to
 * see a clear status word before it fires anything. */
static inline int sgx_wait_event_oom(const struct sgx_kick_env *e,
				     unsigned int ev, unsigned int timeout_us)
{
	unsigned long long start = e->now_us(e->priv);
	unsigned int smax = sgx_ev_spin(e);
	unsigned int spins = 0;

	for (;;) {
		unsigned int st = e->rd(e->priv, SGX_K_EVENT_STATUS);

		if ((st & ev) == ev) {
			e->wr(e->priv, SGX_K_EVENT_HOST_CLEAR,
			      ev | (st & SGX_F_EV_OOM_MASK));
			return 0;
		}
		if (st & SGX_F_EV_OOM_HARD) {
			e->wr(e->priv, SGX_K_EVENT_HOST_CLEAR,
			      st & SGX_F_EV_OOM_MASK);
			return 1;
		}
		/* Acknowledged so it does not stay latched, but not acted on:
		 * the tiler is still running and still expected to finish. */
		if (st & SGX_F_EV_DPM_MEM_THRESH)
			e->wr(e->priv, SGX_K_EVENT_HOST_CLEAR,
			      SGX_F_EV_DPM_MEM_THRESH);
		/* Batched for the same reason as sgx_poll_reg(): the clock is
		 * an uncached HPET read and one per pass cost more than the
		 * wait. */
		if ((spins >= smax || (spins & 0xffu) == 0u) &&
		    e->now_us(e->priv) - start >= timeout_us)
			return -16;	/* -EBUSY */
		spins++;
#ifdef __KERNEL__
		cpu_relax();
		if (spins >= smax) {
			usleep_range(50, 200);
			cond_resched();
		}
#endif
	}
}

/* The same wait with the out-of-memory bits dropped rather than reported.
 *
 * Inside a recovery there is no tiler task current, so the DPM can raise them
 * again with nothing to do about it; sgxtri re-arms a bounded number of times
 * (wait_event_no_oom(), sgxtri.c:3946-3960) rather than treating them as an
 * answer. Unbounded, a scene that raises one per pass never leaves the loop. */
#define SGX_F_NO_OOM_RETRIES	16

static inline int sgx_wait_event_no_oom(const struct sgx_kick_env *e,
					unsigned int ev,
					unsigned int timeout_us)
{
	unsigned int tries;

	for (tries = 0; tries < SGX_F_NO_OOM_RETRIES; tries++) {
		int ret = sgx_wait_event_oom(e, ev, timeout_us);

		if (ret <= 0)
			return ret;
	}
	return -16;
}

#endif
