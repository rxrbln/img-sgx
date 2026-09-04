/* SGX kick sequences - the register order that starts the tiler and the
 * renderer.
 *
 * This is a transcription of xpsb_kick_ta() and xpsb_kick_render() in
 * tools/xpsb-open/xpsb_hw.c, which are themselves transcribed from
 * Xpsb_closed_kick_ta at 0x4f10 and Xpsb_closed_kick_render at 0x5040. That
 * code runs today on bare metal and every frame this project has rendered went
 * through it, so it is the tested article and this file must not diverge from
 * it. test/sgx_kick_test.c holds both implementations against each other and
 * compares the emitted register traffic write for write.
 *
 * The reason it exists separately at all is that the userspace version derefs a
 * volatile pointer and calls gettimeofday(), neither of which belongs in a
 * kernel module. Register access and the clock are injected instead, so the
 * same sequence serves readl/writel in the module and a recording harness in
 * the host test.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_KICK_H_
#define _SGX_KICK_H_

#ifdef __KERNEL__
#include <linux/delay.h>
#endif

#define SGX_K_USE_CTRL		0x0804
#define SGX_K_PDS_CTRL		0x0a08
/* Named from the vendor's own SGX535 register header, which is in the tree at
 * upstream/openpvrsgx/.../services4/srvkm/hwdefs/sgx535defs.h. These were
 * guessed as flushes before it was read, and two of them are not flushes at
 * all - which is worth spelling out, because "the kick flushes the BIF" was
 * reasoning built on the wrong name. */
#define SGX_K_PDS_INV1		0x0ad4	/* EUR_CR_PDS_INV1, data-store cache */
#define SGX_K_PDS_INV_CSC	0x0ae0	/* EUR_CR_PDS_INV_CSC, code/state    */
#define SGX_K_BIF_TA_REQ_BASE	0x0c90	/* EUR_CR_BIF_TA_REQ_BASE, not a flush */
#define SGX_K_TA_KICK		0x0200
#define SGX_K_3D_KICK		0x0428
#define SGX_K_3D_CTRL		0x043c
#define SGX_K_EVENT_STATUS	0x012c
#define SGX_K_EVENT_HOST_CLEAR	0x0134
#define SGX_K_EVENT_STATUS3	0x0138
#define SGX_K_EVENT_HOST_CLEAR3	0x0140

/* EUR_CR_EVENT_STATUS bit 26, MADD_CACHE_INVALCOMPLETE: the data/texel cache
 * invalidate has finished. Not a "kick done" bit - the kick asks for the
 * invalidate and waits for this, which is why every kick already invalidates
 * the texel cache and a stale texel is not something to go looking for. */
#define SGX_K_EV_CACHE_INVAL	0x04000000u
#define SGX_K_TIMEOUT_US	100000u

/* Everything the sequences need from the world outside them. now_us must be
 * monotonic; the module passes ktime, the test passes a counter it advances
 * itself so the timeout path is reachable without waiting for it. */
/* Uncached register reads, so every pass of a long wait costs the bus. The
 * yield is held back rather than taken on every pass because several of these
 * polls are handshakes that answer within microseconds, and the DPM's heap
 * load fails outright if they sleep. */
#define SGX_POLL_SPIN_MAX	4096u

/* A completion wait is a different shape of wait. A render runs for
 * milliseconds, so a handshake's budget of uncached reads buys nothing there
 * and spends a core the frame could have drawn with. */
#define SGX_EVENT_SPIN_MAX	64u

struct sgx_kick_env {
	void *priv;
	unsigned int (*rd)(void *priv, unsigned int off);
	void (*wr)(void *priv, unsigned int off, unsigned int val);
	unsigned long long (*now_us)(void *priv);
	unsigned int use_ctrl;
	/* Passes to spin before the poll below starts sleeping. Zero takes
	 * the default. */
	unsigned int spin_max;
	/* The same for a completion wait, which gives up spinning far
	 * sooner. Zero takes the default. */
	unsigned int ev_spin_max;
};

/* Write then read back, which is how the binary orders every kick. The
 * read-back is not decorative: it is what keeps a posted write from being
 * overtaken by the kick that follows it. */
static inline void sgx_wrb(const struct sgx_kick_env *e, unsigned int off,
			   unsigned int val)
{
	e->wr(e->priv, off, val);
	(void)e->rd(e->priv, off);
}

/* Xpsb_poll_reg_for_value at 0x4ca0. The binary also accumulates a histogram of
 * the two DPM state registers on every pass; that is instrumentation with no
 * effect on the hardware and is not reproduced. */
static inline int sgx_poll_reg_spin(const struct sgx_kick_env *e,
				    unsigned int off, unsigned int mask,
				    unsigned int val, unsigned int timeout_us,
				    unsigned int smax)
{
	unsigned long long start = e->now_us(e->priv);
	unsigned int spins = 0;

	for (;;) {
		if ((e->rd(e->priv, off) & mask) == val)
			return 0;
		/* The clock is an uncached HPET read on this platform, and one
		 * per pass dominated the machine: a quarter of all CPU time
		 * while a frame rendered. The deadlines here are milliseconds,
		 * so checking once per batch is as good and costs nothing.
		 * Every pass once the wait is a sleeping one, where it is
		 * cheap beside the sleep. */
		if ((spins >= smax || (spins & 0xffu) == 0u) &&
		    e->now_us(e->priv) - start >= timeout_us)
			return -16;	/* -EBUSY */
		spins++;
		/* Poulsbo is a single core and the long waits here are entered
		 * under the device-wide fire lock with a two-second budget.
		 * Spinning one out uninterrupted starves everything else on
		 * the machine, which presents as a locked-up system rather
		 * than a frame that failed.
		 *
		 * The yield is held back until the wait is clearly a long one.
		 * Several of these polls are handshakes that answer within
		 * microseconds, and sleeping through one loses it: rescheduling
		 * on every pass made the DPM's heap load fail outright. */
#ifdef __KERNEL__
		cpu_relax();
		/* Clearly a long wait by now - a render takes hundreds of
		 * milliseconds - so give the core up instead of spinning it
		 * out. Yielding without sleeping still charged the wait to
		 * this task and left nothing for the X server to draw with. */
		if (spins >= smax) {
			usleep_range(50, 200);
			cond_resched();
		}
#endif
	}
}

/* The handshake budget. Several of these polls answer within microseconds and
 * the DPM's heap load fails outright if they sleep, so it stays high. */
static inline int sgx_poll_reg(const struct sgx_kick_env *e, unsigned int off,
			       unsigned int mask, unsigned int val,
			       unsigned int timeout_us)
{
	return sgx_poll_reg_spin(e, off, mask, val, timeout_us,
				 e->spin_max ? e->spin_max :
				 SGX_POLL_SPIN_MAX);
}

static inline unsigned int sgx_ev_spin(const struct sgx_kick_env *e)
{
	return e->ev_spin_max ? e->ev_spin_max : SGX_EVENT_SPIN_MAX;
}

/* Xpsb_er_kick_wait_clear at 0x4e10: optionally poke a register, wait for a
 * status bit, acknowledge it, then wait for the acknowledge to take. A failed
 * wait is reported but does not stop the acknowledge from being issued - the
 * binary does it in that order and a frame that skipped the acknowledge would
 * leave the event latched for the next one. */
static inline int sgx_kick_wait_clear(const struct sgx_kick_env *e, int do_kick,
				      unsigned int kick_off,
				      unsigned int kick_val,
				      unsigned int stat_off, unsigned int mask,
				      unsigned int val, unsigned int clear_off,
				      unsigned int clear_val)
{
	int ret = 0;

	if (do_kick)
		sgx_wrb(e, kick_off, kick_val);

	if (sgx_poll_reg(e, stat_off, mask, val, SGX_K_TIMEOUT_US))
		ret = -16;

	sgx_wrb(e, clear_off, clear_val);
	(void)sgx_poll_reg(e, stat_off, mask, 0, SGX_K_TIMEOUT_US);
	return ret;
}

/* The preamble both kicks share: flush the bus interface, then the two TA
 * flush registers, then hand the USSE its control word. */
static inline void sgx_kick_preamble(const struct sgx_kick_env *e)
{
	sgx_kick_wait_clear(e, 1, SGX_K_PDS_INV1, 1,
			    SGX_K_EVENT_STATUS3, 0x44, 0x44,
			    SGX_K_EVENT_HOST_CLEAR3, 0x44);
	sgx_kick_wait_clear(e, 1, SGX_K_PDS_INV_CSC, 1,
			    SGX_K_EVENT_STATUS3, 1, 1,
			    SGX_K_EVENT_HOST_CLEAR3, 1);
	sgx_kick_wait_clear(e, 1, SGX_K_USE_CTRL, e->use_ctrl | 0x10000000,
			    SGX_K_EVENT_STATUS, SGX_K_EV_CACHE_INVAL,
			    SGX_K_EV_CACHE_INVAL, SGX_K_EVENT_HOST_CLEAR,
			    SGX_K_EV_CACHE_INVAL);
}

/* Xpsb_closed_kick_ta at 0x4f10. The BIF flush is the one difference from the
 * render kick and it comes first, before the preamble. */
static inline int sgx_kick_ta(const struct sgx_kick_env *e)
{
	e->wr(e->priv, SGX_K_BIF_TA_REQ_BASE, 0x30000000);
	sgx_kick_preamble(e);
	e->wr(e->priv, SGX_K_PDS_CTRL, 1);
	sgx_wrb(e, SGX_K_TA_KICK, 1);
	return 0;
}

/* Xpsb_closed_kick_render at 0x5040: the same preamble, no BIF flush, and
 * 3D_CTRL is armed before PDS_CTRL. */
static inline int sgx_kick_render(const struct sgx_kick_env *e)
{
	sgx_kick_preamble(e);
	e->wr(e->priv, SGX_K_3D_CTRL, 1);
	e->wr(e->priv, SGX_K_PDS_CTRL, 1);
	sgx_wrb(e, SGX_K_3D_KICK, 1);
	return 0;
}

#endif
