/* Open replacement for Xpsb.so - composite pixel shader generation.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _XPSB_SHADER_H_
#define _XPSB_SHADER_H_

#include <stdint.h>

#define XPSB_NUM_OPS 14

#define XPSB_OP_CLEAR    0
#define XPSB_OP_SRC      1
#define XPSB_OP_DST      2
#define XPSB_OP_OVER     3
#define XPSB_OP_ADD     12
#define XPSB_OP_SATURATE 13

/* How the source and mask reach the shader. The binary derives all four from
 * the picture formats in psb3DPrepareComposite:
 *
 *   src_no_alpha  the source format has no alpha channel, so its alpha is
 *                 taken as one rather than sampled
 *   src_is_a8     the source is PICT_a8 (0x08018000), alpha only
 *   scalar_src    the source is a repeating 1x1 picture, supplied as a
 *                 constant in a secondary attribute instead of a texture
 *   scalar_mask   likewise for the mask; also set when there is no mask
 */
struct xpsb_shader_flags {
	int src_no_alpha;
	int src_is_a8;
	int scalar_src;
	int scalar_mask;
};

/* Emit the two SOP2 instructions for one Render operator into out[4].
 * Returns -1 for an operator outside 0..13. */
int xpsb_composite_shader(int op, const struct xpsb_shader_flags *f,
			  uint32_t *out);

/* Non-zero for operators that never read the destination. */
extern const uint8_t xpsb_opaque_ops[XPSB_NUM_OPS];

#endif /* _XPSB_SHADER_H_ */
