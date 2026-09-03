/* The part's two hardware scene contexts.
 *
 * EUR_CR_DPM_STATE_CONTEXT_ID (sgx535defs.h:1605-1614) carries three one-bit
 * fields, and each one says which of two scene contexts one side of the DPM is
 * working in: ALLOC the tiler's page allocations, DALLOC the render's
 * deallocations, LS the state store/load/clear task. One bit is where the
 * count of two comes from - it is not a constant chosen here.
 *
 * The vendor's microkernel keeps exactly two software slots against those
 * bits, sContext0RTData and sContext1RTData (sgx_mkif.h:303-306), picks the
 * slot already holding the render target, else a free one, else the one the
 * other engine is not using (3d.asm:2451-2492) - which is the policy this
 * pool implements.
 *
 * What is per context rather than per device is the DPM state table, the DPM
 * control table, the MTE object tail pointer memory and the TE tail pointer
 * cache: StoreDPMContext (sgx_utils.asm:2390-2560) saves those four and
 * nothing else. The parameter buffer - the free lists, the page tables and the
 * page accounting - is not among them, and on this revision FIX_HW_BRN_25910
 * forces the tiler's and the render's parameter buffer register sets to hold
 * the same buffer (sgx_utils.asm:1089-1094, 1193-1204). Two scenes therefore
 * cannot be in flight over separate parameter memory here, which is why this
 * pool hands a context to one frame at a time and refuses when both are held.
 *
 * No register access: the caller writes the context bits through
 * sgx_scene.h's allocation mode, so this is pure policy and is swept on the
 * host by test/sgx_scenectx_test.c.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_SCENECTX_H_
#define _SGX_SCENECTX_H_

/* EUR_CR_DPM_STATE_CONTEXT_ID and its three selectors. sgx_scene.h calls the
 * same register SGX_S_DPM_ALLOC_MODE and builds the word; these are here so
 * the field a caller means is named rather than shifted in place. */
#define SGX_CTX_STATE_CONTEXT_ID	0x0630u
#define SGX_CTX_ID_LS_MASK		0x00000001u
#define SGX_CTX_ID_DALLOC_MASK		0x00000002u
#define SGX_CTX_ID_ALLOC_MASK		0x00000004u

/* Two, because each selector is one bit wide. */
#define SGX_CTX_COUNT			(SGX_CTX_ID_LS_MASK + 1u)

/* One context. owner is the scene that last fired on it, held so a scene that
 * comes back finds its own DPM state still there; busy is the scene whose
 * render is still on the core, which is what makes the context unavailable
 * rather than merely used. stamp orders the free ones least-recently-returned
 * first. */
struct sgx_ctx_slot {
	const void *owner;
	const void *busy;
	unsigned long stamp;
};

struct sgx_ctx_pool {
	struct sgx_ctx_slot slot[SGX_CTX_COUNT];
	unsigned int usable;	/* 1 or SGX_CTX_COUNT */
	unsigned long clock;
	unsigned long reuses;	/* frames that kept the context they had */
	unsigned long switches;	/* frames that took the other one */
	unsigned long refusals;	/* frames refused because both were held */
	unsigned long overlaps;	/* frames started while another still rendered */
};

/* Is a context other than the one named free to take? The caller uses this to
 * decide whether it may skip draining the render in `busy` - true means the
 * incoming frame has somewhere to go that the render is not using. */
static inline bool sgx_ctx_free_other(const struct sgx_ctx_pool *p, int busy)
{
	unsigned int i, n = p->usable < SGX_CTX_COUNT ? p->usable : SGX_CTX_COUNT;

	if (busy < 0)
		return false;
	for (i = 0; i < n; i++)
		if ((int)i != busy && !p->slot[i].busy)
			return true;
	return false;
}

/* usable is the module's answer to how many contexts to use. Out of range is
 * refused, not clamped: a caller that asked for three has a bug, and running
 * it on two would hide it. */
static inline int sgx_ctx_pool_init(struct sgx_ctx_pool *p, unsigned int usable)
{
	unsigned int i;

	if (!usable || usable > SGX_CTX_COUNT)
		return -22;	/* -EINVAL */
	for (i = 0; i < SGX_CTX_COUNT; i++) {
		p->slot[i].owner = 0;
		p->slot[i].busy = 0;
		p->slot[i].stamp = 0;
	}
	p->usable = usable;
	p->clock = 0;
	p->reuses = 0;
	p->switches = 0;
	p->refusals = 0;
	return 0;
}

/* A core recovery destroys both contexts' DPM state, so nothing is owned and
 * nothing is outstanding afterwards. Keeping an owner across it would let a
 * scene take back a context whose state tables no longer describe it. */
static inline void sgx_ctx_pool_reset(struct sgx_ctx_pool *p)
{
	unsigned int i;

	for (i = 0; i < SGX_CTX_COUNT; i++) {
		p->slot[i].owner = 0;
		p->slot[i].busy = 0;
		p->slot[i].stamp = 0;
	}
	p->clock = 0;
}

/* Take a context for this scene. Returns its number, or -EBUSY when every
 * usable context still belongs to a render that has not been waited for -
 * which the caller answers by draining, never by taking one anyway. */
static inline int sgx_ctx_take(struct sgx_ctx_pool *p, const void *scene)
{
	unsigned int i, n = p->usable < SGX_CTX_COUNT ? p->usable : SGX_CTX_COUNT;
	unsigned long oldest = 0;
	int best = -1;

	for (i = 0; i < n; i++)
		if (p->slot[i].owner == scene && !p->slot[i].busy) {
			p->reuses++;
			return (int)i;
		}
	for (i = 0; i < n; i++) {
		if (p->slot[i].busy)
			continue;
		if (best < 0 || p->slot[i].stamp < oldest) {
			best = (int)i;
			oldest = p->slot[i].stamp;
		}
	}
	if (best < 0) {
		p->refusals++;
		return -16;	/* -EBUSY */
	}
	if (p->slot[best].owner != scene)
		p->switches++;
	/* A scene names one context. The stale claim on the other has to go or
	 * a later take would find two slots answering to this scene and the
	 * choice between them would be the array order. A slot whose render is
	 * still outstanding keeps its name: that render is this scene's. */
	for (i = 0; i < SGX_CTX_COUNT; i++)
		if (i != (unsigned int)best && p->slot[i].owner == scene &&
		    !p->slot[i].busy)
			p->slot[i].owner = 0;
	p->slot[best].owner = scene;
	return (int)best;
}

/* The frame is done with the context and no render of its is outstanding. */
static inline void sgx_ctx_put(struct sgx_ctx_pool *p, int ctx)
{
	unsigned int i;

	if (ctx < 0 || (unsigned int)ctx >= SGX_CTX_COUNT)
		return;
	p->slot[ctx].busy = 0;
	p->slot[ctx].stamp = ++p->clock;
	/* The scene may have taken the other context while this one's render
	 * was outstanding - take could not drop the claim then. The later
	 * claim is the live one, so this becomes free rather than a second
	 * context answering to the same scene. */
	for (i = 0; i < SGX_CTX_COUNT; i++)
		if (i != (unsigned int)ctx && p->slot[ctx].owner &&
		    p->slot[i].owner == p->slot[ctx].owner)
			p->slot[ctx].owner = 0;
}

/* The frame fired a render on this context and did not wait for it. Until the
 * wait, the context is not available to anything else: handing it out would
 * put a second scene's tiler on the DPM context the running render is
 * deallocating from. */
static inline void sgx_ctx_hold(struct sgx_ctx_pool *p, int ctx,
				const void *scene)
{
	if (ctx < 0 || (unsigned int)ctx >= SGX_CTX_COUNT)
		return;
	p->slot[ctx].busy = scene;
}

/* A scene is going away: no context may go on naming it, or a later scene at
 * the same address would be taken for it. */
static inline void sgx_ctx_forget(struct sgx_ctx_pool *p, const void *scene)
{
	unsigned int i;

	for (i = 0; i < SGX_CTX_COUNT; i++) {
		if (p->slot[i].owner == scene)
			p->slot[i].owner = 0;
		if (p->slot[i].busy == scene)
			p->slot[i].busy = 0;
	}
}

/* Is a render outstanding on any context? The submit path asks before it
 * reprograms anything the running render still reads. */
static inline int sgx_ctx_any_busy(const struct sgx_ctx_pool *p)
{
	unsigned int i;

	for (i = 0; i < SGX_CTX_COUNT; i++)
		if (p->slot[i].busy)
			return 1;
	return 0;
}

#endif
