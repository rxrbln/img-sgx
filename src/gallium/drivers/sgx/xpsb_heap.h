/* Synthesising the parameter heap.
 *
 * The heap this driver submits started life as a transcribed capture: a table
 * of literal dwords, patched afterwards by generators for the parts that were
 * understood. That is enough to parameterise one known-good frame and not
 * enough to build an arbitrary one, which is what a real driver needs. This
 * file is where the literals are replaced by code, one category at a time.
 *
 * The rule is that synthesis must reproduce the capture exactly. Every
 * category moved across is checked dword for dword against the transcription
 * by test_heap, so a category is either fully understood or still a literal -
 * never approximately right.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _XPSB_HEAP_H_
#define _XPSB_HEAP_H_

#include <stdint.h>

/* One heap dword and where it goes. */
struct xpsb_heap_dw { uint32_t at; uint32_t v; };

/* The parameter heap exactly as captured, which synthesis has to reproduce.
 * This is the reference test_heap diffs against; it shrinks to nothing only
 * when every category has been moved into code. */
extern const struct xpsb_heap_dw xpsb_heap_captured[];
extern const unsigned xpsb_heap_captured_n;

/* The part of it that is still a literal table rather than generated. */
extern const struct xpsb_heap_dw xpsb_heap_rest[];
extern const unsigned xpsb_heap_rest_n;

/* The PDS programs the parameter heap carries. Six distinct ones, placed at
 * fourteen offsets - the heap holds several copies of most of them. */
enum xpsb_heap_pds {
	XPSB_HEAP_PDS_HALT,	/* halt on its own: the null secondary program */
	XPSB_HEAP_PDS_USE,	/* movs doutu; halt */
	XPSB_HEAP_PDS_TEX,	/* movs doutu; douti; doutt; halt - pixel, one unit */
	XPSB_HEAP_PDS_CONST,	/* movs doutd; movs doutu; halt - the constant loader */
	XPSB_HEAP_PDS_VTX,	/* mul; movsa doutd; movs doutu; halt - vertex fetch */
	XPSB_HEAP_PDS_CLEARA,	/* the two conditional clear programs, which */
	XPSB_HEAP_PDS_CLEARB,	/* branch on a state word before issuing */
	XPSB_HEAP_PDS_COUNT
};

/* What the heap is being built for. Passing NULL where a config is expected
 * means the captured one - 128x128, 8888, stride 128 - which is what test_heap
 * diffs against. */
struct xpsb_heap_cfg {
	int w, h;
	unsigned stride;	/* in pixels */
	uint32_t fmt;
};

/* Emit one program at *p; returns the dwords written. */
unsigned xpsb_heap_pds_emit(uint32_t *p, enum xpsb_heap_pds which);

/* Write the whole parameter heap. Reproduces the transcribed capture exactly;
 * xpsb_heap_literals() reports how much of it is still a literal table, which
 * is the number this file exists to drive to zero. */
void xpsb_heap_synth(uint32_t *heap, const struct xpsb_heap_cfg *cfg);
unsigned xpsb_heap_literals(void);
unsigned xpsb_heap_synthesised(void);


/* The rasterised-extent controls, heap dwords 0x14 and 0x15. Each set bit in
 * the field doubles the extent covered, from a base of 16 pixels:
 *
 *	pixels = 16 * 2 ^ popcount(field)
 *
 * X is [17:12] of dword 0x14 and Y is [24:20] of dword 0x15, measured at four
 * heights and two widths. Anything past the extent is left black rather than
 * clipped or wrapped, so all ones - the maximum, and what the capture holds -
 * is what a driver wants; one value then serves every render size.
 *
 * The remaining set bits in each dword are measured inert. They are kept so
 * the synthesis still reproduces the capture bit for bit, not because they are
 * known to do anything.
 */
#define XPSB_EXT_X(v)		(((v) & 0x3fu) << 12)
#define XPSB_EXT_Y(v)		(((v) & 0x1fu) << 20)
#define XPSB_EXT_X_REST		0x00040800u
#define XPSB_EXT_Y_REST		0x06000000u

#endif
