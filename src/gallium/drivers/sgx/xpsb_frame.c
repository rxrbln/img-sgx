/* Open replacement for Xpsb.so - the SGX frame renderer.
 *
 * Moved out of test/drmcube.c with the words it emits unchanged. The heap,
 * the rastgeom records, the draw records, the four register/value streams and
 * the two relocation lists are generated, not replayed; the buffer table is
 * carried across as the literal it is there. Constants whose bit-level
 * meaning is not decoded are carried verbatim and named by region.
 *
 * Beyond drmcube: the destination and the sampled texture can be replaced by
 * caller-supplied surfaces, the cube mesh by a single quad, and the two
 * clearing draws can be dropped. The clear is on by default because that path
 * is the one that renders on this silicon today; nothing here has run without
 * it. test_frame.c holds every buffer to drmcube's output dword for dword
 * wherever behaviour should not have changed.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _LARGEFILE64_SOURCE
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "xpsb_frame.h"
#include "xpsb_heap.h"
#include "xpsb_pds.h"

/* getenv() is a linear scan of the environment and glibc's does a strncmp per
 * entry. These are asked per issue list and per record, which measured at a
 * large part of a frame's CPU; the answer cannot change during a run. */
#define XPSB_ENVS(name) __extension__({					\
	static const char *xpsb_envs_cached_;				\
	static int xpsb_envs_got_;					\
	if (!xpsb_envs_got_) {						\
		xpsb_envs_cached_ = getenv(name);			\
		xpsb_envs_got_ = 1;					\
	}								\
	xpsb_envs_cached_;						\
})


/* ---- psb / DRM ABI ----
 *
 * Mirrored from the GPL kernel module's drm.h and psb_drm.h. The command
 * argument is the form without PSB_DETEAR, which is what drmcube submits and
 * what the running kernel accepts; DRM dispatches on the ioctl number alone,
 * so the size encoded here only has to cover the fields the driver reads. */
#define DRM_IOCTL_BASE 'd'
#define DRM_COMMAND_BASE 0x40
#define DRM_IOWR(nr, sz) ((3u << 30) | (DRM_IOCTL_BASE << 8) | (nr) | ((sz) << 16))

#define DRM_BO_FLAG_READ      (1ULL << 0)
#define DRM_BO_FLAG_WRITE     (1ULL << 1)
#define DRM_BO_FLAG_MAPPABLE  (1ULL << 5)
#define DRM_BO_FLAG_MEM_LOCAL (1ULL << 24)
#define DRM_BO_FLAG_MEM_TT    (1ULL << 25)

struct bo_create_req { uint64_t mask, size, buffer_start; unsigned hint, page_alignment; };
struct bo_info_rep {
	uint64_t flags, mask, size, offset, arg_handle, buffer_start;
	unsigned handle, fence_flags, rep_flags, page_alignment;
	unsigned desired_tile_stride, hw_tile_stride, tile_info, pad64;
	uint64_t expand_pad[4];
};
struct bo_info_req {
	uint64_t mask, flags;
	unsigned handle, hint, fence_class, desired_tile_stride, tile_info, pad64;
	uint64_t presumed_offset;
};
union bo_create_arg { struct bo_create_req req; struct bo_info_rep rep; };
union bo_map_arg { struct bo_info_req req; struct bo_info_rep rep; };
struct bo_handle_arg { unsigned handle; };
struct bo_arg_rep { struct bo_info_rep bo_info; int ret; unsigned pad; };
struct bo_op_req { int op; unsigned arg_handle; struct bo_info_req bo_req; };
struct bo_op_arg {
	uint64_t next;
	union { struct bo_op_req req; struct bo_arg_rep rep; } d;
	int handled; unsigned pad64;
};
struct fence_arg {
	unsigned handle, fence_class, type, flags, signaled, error, sequence, pad64;
	uint64_t expand_pad[2];
};
/* The trailing sVideoInfo is the PSB_DETEAR form, 144 bytes rather than 116.
 * drm_unlocked_ioctl copies _IOC_SIZE(cmd) bytes into a fixed 512-byte stack
 * buffer and its size check is #if 0'd out, so the short form is accepted -
 * but it leaves sVideoInfo as uninitialised kernel stack. psb_cmdbuf_2d reads
 * that flag, and a value of PSB_DELAYED_2D_BLIT makes the kernel spin waiting
 * for a display interrupt that will never come. Engines 2 and 3 never reach
 * that read, which is why the short form worked; sending the full form zeroed
 * is safe against either kernel build and is required once anything here
 * submits on engine 0. */
struct psb_video_info {
	uint32_t flag;
	uint32_t x, y, w, h;
	uint32_t pFBBOHandle;
	void *pFBVirtAddr;
};
struct psb_cmdbuf_arg {
	uint64_t buffer_list, clip_rects, scene_arg, fence_arg;
	uint32_t ta_flags, ta_handle, ta_offset, ta_size;
	uint32_t oom_handle, oom_offset, oom_size;
	uint32_t cmdbuf_handle, cmdbuf_offset, cmdbuf_size;
	uint32_t reloc_handle, reloc_offset, num_relocs;
	int32_t damage; uint32_t fence_flags, engine;
	uint32_t feedback_ops, feedback_handle, feedback_offset;
	uint32_t feedback_breakpoints, feedback_size;
	struct psb_video_info sVideoInfo;
};

#define IOC_BO_CREATE      DRM_IOWR(0xcd, sizeof(union bo_create_arg))
#define IOC_BO_MAP         DRM_IOWR(0xcf, sizeof(union bo_map_arg))
#define IOC_BO_UNMAP       DRM_IOWR(0xd0, sizeof(struct bo_handle_arg))
#define IOC_BO_UNREFERENCE DRM_IOWR(0xd2, sizeof(union bo_map_arg))
#define IOC_FENCE_WAIT     DRM_IOWR(0xca, sizeof(struct fence_arg))
#define IOC_FENCE_UNREF    DRM_IOWR(0xc7, sizeof(struct fence_arg))
#define IOC_PSB_CMDBUF     DRM_IOWR(DRM_COMMAND_BASE + 0x00, sizeof(struct psb_cmdbuf_arg))

/* ---- the captured buffer set ---- */
const struct xpsb_fb_desc xpsb_frame_bufs[XPSB_FRAME_NBUF] = {
	{    7864320ull, 0x0000000020000021ull, 0x0000000000ull, 0x0000000000ull },  /* 0 */
	{      65536ull, 0x0000000004000023ull, 0x0016000000ull, 0x00ff000000ull },  /* 1 */
	{     131072ull, 0x0008000020000021ull, 0x0000000000ull, 0x0000000000ull },  /* 2 */
	{      98304ull, 0x0000000080000021ull, 0x0000000000ull, 0x0000000000ull },  /* 3 */
	{    2097152ull, 0x00000000010000a4ull, 0x0000000000ull, 0x0000000000ull },  /* 4 */
	{    4554752ull, 0x0001000010000021ull, 0x0000000000ull, 0x0000000000ull },  /* 5 */
	{      65536ull, 0x0000000004000023ull, 0x0000000000ull, 0x0000000000ull },  /* 6 */
	{      16384ull, 0x0000000004000023ull, 0x0000000000ull, 0x0000000000ull },  /* 7 */
};
const int xpsb_ta_list[XPSB_FRAME_NBUF] = { 0, 1, 2, 3, 4, 5, 6, 7 };
const int xpsb_raster_list[XPSB_RAS_LIST_LEN] = { 0, -1, 2, 1, 3, 4 };
/* per-pass validate flags for the raster list (may differ from TA) */
const uint64_t xpsb_raster_vflags[XPSB_RAS_LIST_LEN] = {
	0x0ull, 0x16000000ull, 0x0ull, 0x16000000ull, 0x0ull, 0x0ull
};
const uint64_t xpsb_raster_vmask[XPSB_RAS_LIST_LEN] = {
	0x0ull, 0xff000000ull, 0x0ull, 0xff000000ull, 0x0ull, 0x0ull
};

/* ---- relocation descriptors, carried from test/reloc_tables.h ---- */
const struct xpsb_reloc xpsb_ta_relocs[XPSB_NUM_TA_RELOCS] = {
	/* op, where, buffer, mask, shift, pre_add, background, dst_buffer, arg0, arg1 */
	{ XPSB_RELOC_OP_OFFSET     , 0x000001,  1, 0xfffffffc, 0x20002,      0x0,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00000a,  0, 0xffffffff, 0x0,      0x0,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x00000c,  2, 0x0000000f, 0x0,      0x0,   0x200000,  0,  0x10, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00000c,  2, 0x000000f0, 0xf0004,      0x0,        0x0,  0,  0x10, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00000c,  2, 0x0007ff00, 0x40008,      0x0,        0x0,  0,  0x10, 1 },
	{ XPSB_RELOC_OP_USE_REG    , 0x000008,  2, 0x0000000f, 0x0,     0x20,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000008,  2, 0x000000f0, 0xf0004,     0x20,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000008,  2, 0x0007ff00, 0x40008,     0x20,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_REG    , 0x000030,  2, 0x0000000f, 0x0,     0x40,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000030,  2, 0x000000f0, 0xf0004,     0x40,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000030,  2, 0x0007ff00, 0x40008,     0x40,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000000,  0, 0x00ffffff, 0x40000,    0x100,        0x0,  3,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000002,  0, 0x00ffffff, 0x40000,     0xc0,  0xc000000,  3,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x000048,  2, 0x0000000f, 0x0,     0x60,   0x100000,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000048,  2, 0x000000f0, 0xf0004,     0x60,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000048,  2, 0x0007ff00, 0x40008,     0x60,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000052,  1, 0xffffffff, 0x0,      0x0,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000014,  0, 0x00ffffff, 0x40000,    0x160,        0x0,  3,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000016,  0, 0x00ffffff, 0x40000,    0x120,  0xc000000,  3,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000060,  0, 0xffffffff, 0x0,    0x164,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x000062,  2, 0x0000000f, 0x0,     0x80,   0x200000,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000062,  2, 0x000000f0, 0xf0004,     0x80,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x000062,  2, 0x0007ff00, 0x40008,     0x80,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00000d,  5, 0xffffffff, 0x0,      0x0,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000025,  6, 0xf0000000, 0x0,      0x0,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000027,  6, 0x0ffffff0, 0x0,      0x0,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000029,  6, 0x0ffffff0, 0x0,      0x0,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00002b,  6, 0x0ffffff0, 0x0,      0x0,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00002d,  6, 0x0ffffff0, 0x0,      0x0,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000031,  3, 0x00ffffff, 0x40000,      0x0,  0x2000000,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00003d,  0, 0xffffffff, 0x40004,     0x20,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000043,  3, 0x00ffffff, 0x40000,     0x50,  0x2000000,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000088,  0, 0xffffffff, 0x0,    0x1bc,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x00008c,  2, 0x0000000f, 0x0,     0xa0,   0x200000,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00008c,  2, 0x000000f0, 0xf0004,     0xa0,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00008c,  2, 0x0007ff00, 0x40008,     0xa0,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x0000a0,  2, 0x0000000f, 0x0,     0xc0,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000a0,  2, 0x000000f0, 0xf0004,     0xc0,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000a0,  2, 0x0007ff00, 0x40008,     0xc0,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_OFFSET     , 0x0000b4,  0, 0x00ffffff, 0x40000,    0x2c0,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x0000b6,  0, 0x00ffffff, 0x40000,    0x280,  0xc000000,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x0000c0,  0, 0xffffffff, 0x0,    0x2c4,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x0000c2,  2, 0x0000000f, 0x0,     0xe0,   0x200000,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000c2,  2, 0x000000f0, 0xf0004,     0xe0,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000c2,  2, 0x0007ff00, 0x40008,     0xe0,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000000,  0, 0x0fffffff, 0x40000,    0x300, 0x40000000,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000003,  0, 0xffffffff, 0x0,    0x1fc,        0x0,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000005,  0, 0x0fffffff, 0x40000,    0x220,        0x0,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x0000da,  7, 0xffffffff, 0x0,      0x0,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x0000d0,  2, 0x0000000f, 0x0,    0x100,   0x180000,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000d0,  2, 0x000000f0, 0xf0004,    0x100,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000d0,  2, 0x0007ff00, 0x40008,    0x100,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_OFFSET     , 0x0000e8,  5, 0xffffffff, 0x0,  0x45800,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x0000ec,  2, 0x0000000f, 0x0,    0x140,   0x200000,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000ec,  2, 0x000000f0, 0xf0004,    0x140,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x0000ec,  2, 0x0007ff00, 0x40008,    0x140,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x001120,  0, 0xffffffff, 0x0,   0x43e4,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x001124,  2, 0x0000000f, 0x0,    0x160,   0x200000,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x001124,  2, 0x000000f0, 0xf0004,    0x160,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x001124,  2, 0x0007ff00, 0x40008,    0x160,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x001138,  0, 0xffffffff, 0x0,   0x44c4,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x00113a,  2, 0x0000000f, 0x0,    0x180,   0x200000,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00113a,  2, 0x000000f0, 0xf0004,    0x180,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00113a,  2, 0x0007ff00, 0x40008,    0x180,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000007,  0, 0x0fffffff, 0x40000,   0x44e0, 0x40000000,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00000a,  0, 0xffffffff, 0x0,   0x4464,        0x0,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00000c,  0, 0x0fffffff, 0x40000,   0x4480,        0x0,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x001149,  0, 0x00ffffff, 0x40000,    0x380,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00114b,  0, 0x00ffffff, 0x40000,    0x340,  0xc000000,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x001158,  0, 0xffffffff, 0x0,   0x451c,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x00115a,  2, 0x0000000f, 0x0,    0x1a0,   0x200000,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00115a,  2, 0x000000f0, 0xf0004,    0x1a0,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x00115a,  2, 0x0007ff00, 0x40008,    0x1a0,        0x0,  0,  0x10, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x00000e,  0, 0x0fffffff, 0x40000,   0x4560, 0x40000000,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000011,  0, 0xffffffff, 0x0,    0x3e4,        0x0,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000013,  0, 0x0fffffff, 0x40000,    0x3a0,        0x0,  5,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000015,  0, 0x0fffffff, 0x40000,    0x180, 0x60000000,  5,   0x0, 0 },
};

const struct xpsb_reloc xpsb_raster_relocs[XPSB_NUM_RAS_RELOCS] = {
	/* op, where, buffer, mask, shift, pre_add, background, dst_buffer, arg0, arg1 */
	{ XPSB_RELOC_OP_OFFSET     , 0x010001,  1, 0xfffffffc, 0x20002,      0x0,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x01000a,  0, 0xffffffff, 0x0,  0x40000,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_USE_REG    , 0x01000c,  2, 0x0000000f, 0x0,   0x2000,   0x200000,  0,  0x10, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x01000c,  2, 0x000000f0, 0xf0004,   0x2000,        0x0,  0,  0x10, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x01000c,  2, 0x0007ff00, 0x40008,   0x2000,        0x0,  0,  0x10, 1 },
	{ XPSB_RELOC_OP_USE_REG    , 0x010008,  2, 0x0000000f, 0x0,   0x2020,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x010008,  2, 0x000000f0, 0xf0004,   0x2020,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x010008,  2, 0x0007ff00, 0x40008,   0x2020,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_REG    , 0x010030,  2, 0x0000000f, 0x0,   0x2040,   0x100000,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x010030,  2, 0x000000f0, 0xf0004,   0x2040,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_USE_OFFSET , 0x010030,  2, 0x0007ff00, 0x40008,   0x2040,        0x0,  0,   0x8, 1 },
	{ XPSB_RELOC_OP_OFFSET     , 0x01003a,  3, 0xffffffff, 0x0,      0x0,        0x0,  0,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000400,  0, 0x00ffffff, 0x40000,  0x40100,        0x0,  4,   0x0, 0 },
	{ XPSB_RELOC_OP_OFFSET     , 0x000402,  0, 0x00ffffff, 0x40000,  0x400c0,  0xc000000,  4,   0x8, 1 },
	{ XPSB_RELOC_OP_OFFSET     , 0x008003,  4, 0x00ffffff, 0x40000,   0x1000,  0x2000000,  5,   0x8, 1 },
	{ XPSB_RELOC_OP_OFFSET     , 0x008017,  0, 0xffffffff, 0x40004,  0x40020,        0x0,  5,   0x8, 1 },
};

/* Buffer 0 is the parameter heap. Every non-zero dword is written from this
 * table rather than replayed as a byte blob, so the layout is visible and the
 * size-dependent fields are computed rather than carried.
 *
 * Decoded and computed by xpsb_gen_heap(): the two render-target surface
 * descriptors (0x000/0x003/0x04b), the tile-count shadow (0x05a), twelve size
 * floats, the present rectangle and the viewport quad (state group 8).
 *
 * The remaining entries are constants whose bit-level meaning is not fully
 * decoded. They are named by region rather than understood field by field -
 * stated plainly rather than dressed up as generation. */


/* Everything in the heap that describes the render target: the two surface
 * descriptors, the tile shadow, the twelve size floats, the present rectangle
 * and the viewport quad. sp is a stride in pixels. */
static void heap_dest_fields(uint32_t *h, int w, int hgt, unsigned sp,
			     uint32_t fmt)
{
	/* The twelve size floats are the x and y of three full-screen quads -
	 * (x, y, z, w) records at heap+0x1bc, +0x43e4 and +0x4424, vertices
	 * (0,0), (w,0), (0,h), (w,h) - so six carry w and six carry h. */
	static const unsigned w_floats[6] = {
		0x073, 0x07b, 0x10fd, 0x1105, 0x110d, 0x1115
	};
	static const unsigned h_floats[6] = {
		0x078, 0x07c, 0x1102, 0x1106, 0x1112, 0x1116
	};
	float fw = (float)w, fh = (float)hgt;
	float hw2 = fw * 0.5f, hh2 = fh * 0.5f, nh2 = -hh2;
	unsigned i;

	h[0x000] = xpsb_pbe_packmode(fmt) << 28 | (sp - 1u) << 15;
	h[0x003] = ((unsigned)(hgt - 1) << 12) | (unsigned)(w - 1);
	h[0x04b] = XPSB_SURF_FMT(fmt) |
		   ((unsigned)(w - 1) << 12) | (unsigned)(hgt - 1);
	h[0x05a] = ((((unsigned)w + 15u) / 16u) << 16) |
		   (((unsigned)hgt + 15u) / 16u);
	for (i = 0; i < 6; i++) {
		memcpy(&h[w_floats[i]], &fw, 4);
		memcpy(&h[h_floats[i]], &fh, 4);
	}
	/* Present destination: origin, extent and surface size. The tile range
	 * that actually bounds the blit is in the raster stream. */
	h[0x10002] = ((unsigned)XPSB_PRESENT_Y << 12) | (unsigned)XPSB_PRESENT_X;
	h[0x10003] = (((unsigned)(XPSB_PRESENT_Y + hgt) - 1u) << 12) |
		     ((unsigned)(XPSB_PRESENT_X + w) - 1u);
	h[0x10033] = XPSB_SURF_FMT(fmt) |
		     ((unsigned)(w - 1) << 12) | (unsigned)(hgt - 1);
	/* XPSB_VP_SCALE multiplies the group 8 viewport floats, to tell an MTE
	 * that applies them from one that ignores them: if the picture does
	 * not follow this, the group is not in circuit. */
	{
		const char *vs = XPSB_ENVS("XPSB_VP_SCALE");
		float k = vs && *vs ? (float)atof(vs) : 1.0f;
		float a = hw2 * k, b = hh2 * k, c = nh2 * k;
		uint32_t *vp = h + xpsb_heap_state_off(h, XPSB_STATE_VIEWPORT);

		memcpy(&vp[0], &a, 4);
		memcpy(&vp[1], &a, 4);
		memcpy(&vp[2], &b, 4);
		memcpy(&vp[3], &c, 4);
	}
}

void xpsb_gen_heap(uint32_t *h, int w, int hgt, uint32_t stride, int depth_test)
{
	unsigned sp = stride ? stride : (((unsigned)w + 31u) & ~31u);

	/* Synthesised rather than transcribed - see xpsb_heap.c. What is still
	 * a literal table lives there too, and test_heap gates the migration
	 * by diffing the result against the capture dword for dword. */
	struct xpsb_heap_cfg cfg;

	cfg.w = w; cfg.h = hgt; cfg.stride = sp; cfg.fmt = XPSB_FMT_8888;
	xpsb_heap_synth(h, &cfg);

	/* The per-draw ISP word 0x1148 was captured as 0x01d00000: compare func
	 * [24:22] = ALWAYS with depth write-disable [20] set. A depth buffer is
	 * attached, so enabling the test is a compare function (3 = LEQUAL). */
	if (depth_test) {
		uint32_t *a = h + xpsb_heap_state_off(h, XPSB_STATE_ISP_A);

		*a = (*a & ~(7u << 22) & ~(1u << 20)) | (3u << 22);
	}
}

uint32_t xpsb_heap_extent(const uint32_t *h)
{
	return h ? h[XPSB_HEAP_EXTENT] : 0u;
}

/* Inclusive, so a rectangle of h pixels writes h-1.
 *
 * Word 0x003 is the height in [23:12] and the **stride** in [11:0]: the
 * generator writes (hgt - 1) << 12 | (sp - 1), and 0x000 carries the stride
 * again. It is not the extent - that is 0x04b, which holds the format with the
 * width and the height. Writing the rectangle's width here put it in the
 * stride, so a pass rendering a rectangle read the surface's rows at the
 * rectangle's width: a 48 wide damage rectangle addressed a 1600 wide surface
 * 48 pixels a row, and the picture sheared back to the top left corner, one
 * pixel further every row. A whole-surface pass never showed it because there
 * the width and the stride are the same number.
 *
 * The stride is kept and only the height is narrowed. What bounds the far edge
 * sideways is the ISP's render box, which xpsb_ta_raster_set_range() sets from
 * the same rectangle. */
void xpsb_heap_set_extent(uint32_t *h, unsigned w, unsigned hgt)
{
	(void)w;
	if (!h || !hgt)
		return;
	h[XPSB_HEAP_EXTENT] = ((hgt - 1u) << 12) |
			      (h[XPSB_HEAP_EXTENT] & 0xfffu);
}

/* The enable is the whole of blending in the heap: captures with ONE/ONE,
 * SRC_ALPHA and equation MIN differ by no dwords at all, because the factors
 * and the equation are compiled into the pixel program. */
void xpsb_heap_set_blend(uint32_t *h, int on)
{
	uint32_t *a = h + xpsb_heap_state_off(h, XPSB_STATE_ISP_A);

	if (on)
		*a |= XPSB_ISP_BLEND;
	else
		*a &= ~XPSB_ISP_BLEND;
}

/* The state block's layout. A group's dword is one for the mask plus the
 * sizes of every present group below it, so putting a group in or taking one
 * out moves everything above it and the descriptor's count - which is what
 * xpsb_heap_set_cull() used to do for group 12 alone, done for the block. */
static const unsigned char state_group_size[XPSB_STATE_NGROUPS] = {
	1, 1, 1, 1, 1, 1,	/* ISP A B C, back-face A B C */
	3, 2, 6, 1, 1, 1, 1,	/* PDS, region clip, viewport, wrap, outsel, wclamp, MTE control */
	0, 1, 1,		/* terminate, texsize, texfloat */
};

unsigned xpsb_state_size(unsigned group)
{
	return group < XPSB_STATE_NGROUPS ? state_group_size[group] : 0u;
}

unsigned xpsb_state_dwords(uint32_t mask)
{
	unsigned g, n = 1;

	for (g = 0; g < XPSB_STATE_NGROUPS; g++)
		if (mask & (1u << g))
			n += state_group_size[g];
	return n;
}

/* Home while what the DMA carries fits between the mask and the descriptor,
 * else the run past it. Seventeen dwords are carried as eighteen and go to
 * the alternate: measured, a seventeen-dword block at home reaching the
 * descriptor's dword renders nothing while eighteen at the alternate does. */
static unsigned state_base_for(unsigned carried)
{
	return carried <= XPSB_STATE_HOME_ROOM ? XPSB_HEAP_STATE :
						 XPSB_HEAP_STATE_ALT;
}

unsigned xpsb_dma_ctl_dwords(uint32_t ctl)
{
	return ((ctl & 0xfu) + 1u) * (((ctl >> 4) & 0xfu) + 1u);
}

unsigned xpsb_heap_state_regs(const uint32_t *h)
{
	return (xpsb_dma_ctl_dwords(h[XPSB_HEAP_STATE_DESC + 1]) + 3u) / 4u;
}

/* By the mask's presence, not by the descriptor's count: the count is the
 * DMA's, which carries a dword more than a block of 17, 19 or 23. */
unsigned xpsb_heap_state_base(const uint32_t *h)
{
	return h[XPSB_HEAP_STATE] ? XPSB_HEAP_STATE : XPSB_HEAP_STATE_ALT;
}

uint32_t xpsb_state_dma_ctl(unsigned n, unsigned *carried)
{
	unsigned m;

	for (m = n; m <= XPSB_STATE_MAX_DWORDS + 1u; m++) {
		uint32_t ctl = xpsb_dma_ctl(m, 0);

		if (ctl) {
			if (carried)
				*carried = m;
			return ctl;
		}
	}
	return 0;
}

/* The copy program's two instruction forms, from the captured fifteen-dword
 * one (xpsb_gen_usse() slot 0x1a0, "mov.skipinv.repeat15 o0, pa0" and
 * "emitst.end.freep #0, #15"): the repeat count is USE1 [15:12], one less
 * than the copies (EURASIA_USE1_RMSKCNT_SHIFT, sgxdefs.h:5207), the
 * destination USE0 [27:21] and the source [13:7] (EURASIA_USE0_DST_SHIFT
 * :5295, SRC1_SHIFT :5301), and the emit's count is its source 1 immediate
 * in the same [13:7] (BuildEMIT, usecodegen.h:1458-1490). The captured
 * slots at 0x80, 0xe0 and 0x180 - two, eleven and six - read the same way. */
#define STATE_COPY_MOV_W1	0x28a10001u
#define STATE_COPY_MOV_W0	0xa0000000u
#define STATE_COPY_EMIT_W1	0xfb274000u
#define STATE_COPY_EMIT_W0	0xa0200000u

unsigned xpsb_usse_state_copy(uint32_t *slot, unsigned n)
{
	unsigned at = 0, from = 0;

	if (!slot || !n || n > XPSB_USSE_STATE_MAX)
		return 0;
	while (from < n) {
		unsigned k = n - from > 16u ? 16u : n - from;

		slot[at++] = STATE_COPY_MOV_W0 | (from << 21) | (from << 7);
		slot[at++] = STATE_COPY_MOV_W1 | ((k - 1u) << 12);
		from += k;
	}
	slot[at++] = STATE_COPY_EMIT_W0 | (n << 7);
	slot[at++] = STATE_COPY_EMIT_W1;
	return at * 4u;
}

unsigned xpsb_usse_state_copy_off(unsigned n)
{
	return XPSB_USSE_STATE_OFF + (n - 1u) * XPSB_USSE_STATE_SLOT;
}

unsigned xpsb_usse_state_copy_size(unsigned n)
{
	return n > 16u ? 24u : 16u;
}

int xpsb_heap_state_off(const uint32_t *h, unsigned group)
{
	unsigned base = xpsb_heap_state_base(h);
	uint32_t mask = h[base];
	unsigned g, off = 1;

	if (group >= XPSB_STATE_NGROUPS || !(mask & (1u << group)))
		return -1;
	for (g = 0; g < group; g++)
		if (mask & (1u << g))
			off += state_group_size[g];
	return (int)(base + off);
}

unsigned xpsb_heap_pds_dw(const uint32_t *h, unsigned w)
{
	int off = xpsb_heap_state_off(h, XPSB_STATE_PDS);

	/* The group is in every block this driver builds; a heap without it
	 * has no PDS binding to name and the captured dword is as good as any. */
	return (off < 0 ? XPSB_HEAP_STATE + 2u : (unsigned)off) + w;
}

int xpsb_heap_state_set(uint32_t *h, unsigned group, int on,
			const uint32_t *words)
{
	uint32_t blk[XPSB_STATE_MAX_DWORDS];
	unsigned base, nbase, n, nn, size, at, g, i, carried;
	uint32_t mask, nmask, ctl;

	if (group >= XPSB_STATE_NGROUPS || (on && !words))
		return -EINVAL;
	size = state_group_size[group];
	base = xpsb_heap_state_base(h);
	mask = h[base];
	n = xpsb_state_dwords(mask);
	if (mask & (1u << group)) {
		if (on) {
			memcpy(h + xpsb_heap_state_off(h, group), words, size * 4);
			return 0;
		}
		nmask = mask & ~(1u << group);
	} else {
		if (!on)
			return 0;
		nmask = mask | (1u << group);
	}
	nn = xpsb_state_dwords(nmask);
	ctl = xpsb_state_dma_ctl(nn, &carried);
	if (!ctl)
		return -ENOSPC;
	nbase = state_base_for(carried);
	if (carried > (nbase == XPSB_HEAP_STATE ? XPSB_STATE_HOME_ROOM :
						  XPSB_STATE_ALT_ROOM))
		return -ENOSPC;
	/* Rebuilt group by group rather than shifted: the two blocks may not
	 * even overlap. */
	blk[0] = nmask;
	at = 1;
	for (g = 0; g < XPSB_STATE_NGROUPS; g++) {
		if (!(nmask & (1u << g)))
			continue;
		if (g == group)
			memcpy(blk + at, words, size * 4);
		else
			memcpy(blk + at, h + xpsb_heap_state_off(h, g),
			       state_group_size[g] * 4);
		at += state_group_size[g];
	}
	for (i = 0; i < n; i++)
		h[base + i] = 0;
	memcpy(h + nbase, blk, nn * 4);
	h[XPSB_HEAP_STATE_DESC + 1] = ctl;
	/* The descriptor's address follows the block. Its low byte is the
	 * block's offset in the 0x100-byte window, wherever the window is: the
	 * frame's at heap+0x4500, a record's copy at a multiple of 0x100. */
	h[XPSB_HEAP_STATE_DESC] = (h[XPSB_HEAP_STATE_DESC] & ~0xffu) |
				  ((nbase * 4u) & 0xffu);
	return 0;
}

int xpsb_heap_set_isp(uint32_t *h, const uint32_t *ff, const uint32_t *bf)
{
	int two = (ff[0] & XPSB_ISP_2SIDED) != 0;
	int ret;

	if (two && !bf)
		return -EINVAL;
	/* Groups come out before any goes in, so the block never needs more
	 * room than the result does. */
	ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_B,
				  (ff[0] & XPSB_ISP_BPRES) != 0, ff + 1);
	if (!ret && !(ff[0] & XPSB_ISP_BPRES) && ff[0] & XPSB_ISP_CPRES)
		ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_C, 1, ff + 2);
	if (!ret && !(ff[0] & XPSB_ISP_CPRES))
		ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_C, 0, NULL);
	if (!ret && !two) {
		ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_BF_A, 0, NULL);
		if (!ret)
			ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_BF_B, 0, NULL);
		if (!ret)
			ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_BF_C, 0, NULL);
	}
	if (!ret && (ff[0] & XPSB_ISP_BPRES) && ff[0] & XPSB_ISP_CPRES)
		ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_C, 1, ff + 2);
	if (!ret && two) {
		ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_BF_A, 1, bf);
		if (!ret)
			ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_BF_B, 1, bf + 1);
		if (!ret)
			ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_BF_C, 1, bf + 2);
	}
	if (!ret)
		ret = xpsb_heap_state_set(h, XPSB_STATE_ISP_A, 1, ff);
	return ret;
}

/* Group 12 is not in the captured block, so switching culling on is a layout
 * change and not a store: the mask gains its bit, the word goes between group
 * 11 and group 14, and the descriptor that DMAs the block has to name one more
 * dword. Off restores the captured fifteen exactly, which is what keeps
 * test_heap's dword-for-dword diff against the capture green. */
void xpsb_heap_set_cull(uint32_t *h, uint32_t word, int on)
{
	xpsb_heap_state_set(h, XPSB_STATE_CULL, on, &word);
}

/* DOUTI iterator control words, one per sampled unit, from the two captures
 * that have this plumbing shape: tools/isa-pds/pds_corpus.txt P_mt2 for one
 * unit and P_mt3 for two. Bits 3:0 are the texture coordinate set, and that is
 * the only field this stream differs from the captures in - P_mt2 samples set
 * 1 where the working stream samples set 0, and P_mt3 samples sets 1 and 2
 * where our vertex record carries 0 and 1. Everything else is verbatim: unit 0
 * of two drops the last-texture-issue bit and unit 1 carries no USE issue,
 * because the iterated colour goes with the first unit's iterator. */
static const uint32_t pds_itr[XPSB_NTEX_MAX][XPSB_NTEX_MAX] = {
	{ 0x0fc0aa00 },
	{ 0x0fc0a200, 0x0c00fa01 },
};

/* Placeholder texture addresses. The RC_TEX relocation replaces the whole
 * dword, so only unit 0's is the value the captured heap carried. */
static const uint32_t pds_tex_addr[XPSB_NTEX_MAX] = { 0x804ea000, 0x804ef000 };

static unsigned pri_pds_dwords(unsigned ntex)
{
	struct xpsb_pds_tex tex[XPSB_NTEX_MAX] = { { 0, 0, 0, 0 } };
	uint32_t use[3] = { 0 }, data[XPSB_PDS_MAX_DATA];
	uint32_t code[XPSB_PDS_MAX_CODE];
	unsigned nd = 0, nc, off;

	xpsb_pds_gen_primary(ntex, tex, use, data, &nd, code, &nc, &off);
	return nd;
}

/* Which coordinate set a set is to the part: a set carried on a colour
 * iterator is not a coordinate set at all, so the ones that remain number
 * from TC0 without the gaps they leave. */
unsigned xpsb_attrib_tc_index(const struct xpsb_attribs *a, unsigned set)
{
	unsigned i, n = 0;

	for (i = 0; i < set && i < a->nset; i++)
		if (!a->set[i].on_colour)
			n++;
	return n;
}

/* The issue list an attribute configuration produces. The colour rides on the
 * first issue and every set that is sampled or iterated gets one, in set
 * order - which is also the order they claim primary attribute registers in. */
static unsigned volume_texproj(void);

static unsigned attrib_issue_list(const struct xpsb_attribs *a,
				  struct xpsb_pds_issue *out);

/* The list, with the flat-shade corner stamped on whichever issue carries the
 * colour - the packed one on USEISSUE_V0, or the coordinate set it rides in
 * under FIX_HW_BRN_25211. The MTE's shade model is not enough on its own: the
 * vendor writes the iterator's own FLATSHADE field from the same model
 * (opengles1/usegles.c:2240-2252, validate.c:4476-4482), and gouraud there is
 * a written value, not the reset one.
 *
 * Stamping it on an issue that also samples is legal - the field is the USE
 * half's, and the vendor's generator merges a sampling issue onto a flat one
 * without disturbing it (codegen/pds/pds.c:1176-1177). What is not supported
 * is a TAG sampling the very set the program wants flat
 * (usc2/regpack.c:5722-5726), which cannot arise here: a->colour_set is only
 * ever a set nothing samples. */
/* EURASIA_PDS_DOUTI_USEISSUE_ZABS: the plane the ISP's depth follows, as
 * three coefficients, which PCOEFF hands back for punch-through
 * (opengles2/use.c:2335-2378). The last USE issue of the list. */
#define XPSB_DOUTI_ZABS	14u

static unsigned attrib_issues(const struct xpsb_attribs *a,
			      struct xpsb_pds_issue *out)
{
	unsigned n = attrib_issue_list(a, out), i;

	if (a->pt_coeff && n < XPSB_PDS_MAX_ISSUE) {
		memset(&out[n], 0, sizeof out[n]);
		out[n].texissue = XPSB_DOUTI_NONE;
		out[n].useissue = XPSB_DOUTI_ZABS;
		out[n].usedim = 3;
		out[n].unpacked = 1;
		out[n].useset = 0xffu;
		out[n].word = XPSB_DOUTI_NONE | XPSB_DOUTI_ZABS << 12 |
			      XPSB_DOUTI_FMT_DEFAULT | 2u << 22 |
			      XPSB_DOUTI_USEEN | XPSB_DOUTI_USELAST;
		n++;
	}

	if (!a->flatshade)
		return n;
	for (i = 0; i < n; i++) {
		unsigned u = out[i].useissue, s = out[i].useset;
		int set = s < XPSB_NSET_MAX && s < a->nset;

		if ((u == XPSB_DOUTI_COLOUR0 && !set && !a->colour_smooth) ||
		    (a->colour_set && u == a->colour_set - 1u) ||
		    (set && ((a->flat_sets >> s) & 1u)))
			out[i].flatshade = (uint8_t)a->flatshade;
	}
	return n;
}

static unsigned attrib_issue_list(const struct xpsb_attribs *a,
				  struct xpsb_pds_issue *out)
{
	unsigned i, n = 0, j, carried = 0;
	/* The frame carries XPSB_NSET_MAX sets and a->set[] holds that
	 * many, so a program reporting more would be read past the end of
	 * it and would name a set index the caller's per-set arrays do not
	 * have either. */
	unsigned nset = a->nset > XPSB_NSET_MAX ? XPSB_NSET_MAX : a->nset;

	/* An iterated set rides on a sampled set's issue rather than taking
	 * one of its own. The captured two-unit frame carries the iterated
	 * colour on unit 0's DOUTI - useissue 10 beside texissue 0 - and has
	 * two issues in all, not three (work/attrib-binding/README.md 3).
	 * Giving the colour an issue to itself made a third, and a DOUTI
	 * beyond what the frame expects does not deliver: section 4 measures
	 * the extra one as inert however it is placed. That is what left a
	 * second sampled unit reading state nothing ever wrote, and ioquake3
	 * drew its lit surfaces black. */
	for (i = 0; i < nset; i++) {
		/* Every unit reading the set, whether or not the set carries
		 * its coordinate: each needs its own DOUTT for the texture
		 * state SMP reads. */
		unsigned ntex = a->set[i].sampled > a->set[i].units ?
				a->set[i].sampled : a->set[i].units;
		unsigned u, nu = ntex ? ntex : 1u;

		if (!ntex && !a->set[i].iterated)
			continue;
		/* Iterated-only sets are placed by the sampled ones below,
		 * and only get an issue of their own if none is left to
		 * carry them. */
		if (!ntex)
			continue;
		/* One issue per unit reading the set - two units sharing a
		 * coordinate set is two issues on the same texissue, each
		 * with its own texture state and its own texel register. The
		 * set's iterated value rides on the first of them. */
		for (u = 0; u < nu && n < XPSB_PDS_MAX_ISSUE; u++) {
			memset(&out[n], 0, sizeof out[n]);
				out[n].useset = 0xffu;
			/* SGX_TEXISSUE_ZERO points every texture issue at
			 * coordinate set zero. No capture has two texture
			 * issues naming different sets, so whether the field
			 * selects the set at all is a derivation; this tells
			 * a second unit that reads the wrong set from one
			 * that is handed no coordinate.
			 *
			 * Measured: no change. Pointed at set zero the two
			 * issues are word-identical to the one-set frame that
			 * works, and the second texel is still absent - so it
			 * is not the field. A recorded negative. */
			out[n].texissue = ntex ?
					  (XPSB_ENVS("SGX_TEXISSUE_ZERO") ? 0u :
					   (uint8_t)i) : XPSB_DOUTI_NONE;
			/* Not a width: [9:8] of the word is the DDK's TEXPROJ,
			 * written here as the code plus one. The vendor's
			 * rule is one branch - a projected sample (TXP) asks
			 * for TEXPROJ_T and divides by the coordinate's own
			 * last component, and every other sample asks for
			 * TEXPROJ_RHW and is perspective-corrected against
			 * the RHW plane the record's fourth position float
			 * carries (opengles1/usegles.c:2209-2219,
			 * opengles2/use.c:2263-2273). TEXPROJ_S (3) is only
			 * on cores with SGX_FEATURE_CEM_S_USES_PROJ and is
			 * reserved here (sgxdefs.h:3695-3698).
			 *
			 * RHW is what lets a sampled set be two floats rather
			 * than three: under T the third float is the divisor
			 * and nothing else - a volume's slice was measured
			 * consumed by it, every coordinate selecting the last
			 * slice. "texdim 2 stalls the render" was this
			 * waiting on a plane the frame did not then declare;
			 * every frame declares one now. */
			out[n].texdim = a->set[i].projected ? 3 :
					volume_texproj();
			out[n].useissue = XPSB_DOUTI_NONE;
			out[n].usedim = 1;
			{
				unsigned it = nset;

				/* This set's own iterated value first, then
				 * the next set that is iterated and not
				 * sampled - the colour, in the shape the
				 * capture has.
				 *
				 * Every unit's issue may carry one, not only
				 * the first. A set read by two units takes an
				 * issue per unit and the second used to leave
				 * its DOUTI empty, so a program with three
				 * sets and two units on one of them wanted
				 * four issues where the data array holds
				 * three - the generator refused the list, the
				 * frame kept the template's iterators and
				 * every sample read the wrong coordinate.
				 * That is glmark2's jellyfish, whose two
				 * samplers share a set: filling the second
				 * issue's slot brings it to three and it
				 * renders. SGX_NO_CARRY_SPARE goes back to
				 * the first unit only. */
				if (!u && a->set[i].iterated)
					it = i;
				else if (u && XPSB_ENVS("SGX_NO_CARRY_SPARE"))
					it = nset;
				else
					for (j = carried; j < nset; j++)
						if (a->set[j].iterated &&
						    !a->set[j].sampled &&
						    !a->set[j].units) {
							it = j;
							carried = j + 1;
							break;
						}
				if (it < nset) {
					out[n].useissue = a->set[it].on_colour ?
					  (uint8_t)(a->set[it].on_colour == 2u ?
					             XPSB_DOUTI_COLOUR1 : XPSB_DOUTI_COLOUR0) :
					  (uint8_t)xpsb_attrib_tc_index(a, it);
					out[n].usedim = a->set[it].width;
					out[n].useset = (uint8_t)it;
					out[n].unpacked = 1;
					out[n].usef16 = a->set[it].f16;
				}
			}
			n++;
		}
	}
	/* Whatever no sampled set could carry - a program with no textures at
	 * all, or with more iterated sets than sampled ones - still needs an
	 * iterator, so it takes an issue of its own here. */
	for (i = carried; i < nset && n < XPSB_PDS_MAX_ISSUE; i++) {
		if (!a->set[i].iterated || a->set[i].sampled ||
		    a->set[i].units)
			continue;
		memset(&out[n], 0, sizeof out[n]);
				out[n].useset = 0xffu;
		out[n].texissue = XPSB_DOUTI_NONE;
		out[n].texdim = 3;
		out[n].useissue = a->set[i].on_colour ?
					  (uint8_t)(a->set[i].on_colour == 2u ?
					             XPSB_DOUTI_COLOUR1 : XPSB_DOUTI_COLOUR0) :
					  (uint8_t)xpsb_attrib_tc_index(a, i);
		out[n].usedim = a->set[i].width;
		out[n].useset = (uint8_t)i;
		out[n].unpacked = 1;
		out[n].usef16 = a->set[i].f16;
		n++;
	}
	/* A frame that issues no texture at all renders many times slower than
	 * one that does, for the same geometry and the same pixels: an
	 * iterated set on its own costs 106 ms where the same scene beside a
	 * sampled set costs 5.7. Every captured frame issues a texture, and
	 * the shapes this driver runs fast are the ones that do. A program
	 * that samples for itself asks for no DOUTT, so give the first issue
	 * one anyway - the texel it fetches is simply not read.
	 *
	 * Measured on glmark2's textured cube, which is exactly this shape:
	 * 226 ms a frame to 17.4, render 106 ms to 6.6. The feature suite is
	 * unchanged at 58 of 63 with no faults, the textured cases among them,
	 * and the cube's brightness and coverage match the frame it drew
	 * before. SGX_NO_DUMMY_TEX puts it back. */
	/* A program with no coordinate set still gets a list of its own: the
	 * one the tail below would add to any other program, the TAG issue a
	 * textureless pixel task needs, carrying the packed colour where the
	 * program reads one. Without it the frame kept whatever list the
	 * previous program installed - its sets, its texture issue and its
	 * punch-through dependency (pds_use_for_issues) - against records and
	 * an ISP word that describe none of them, which stopped the core on a
	 * plain quad after a discarding one. */
	if (!nset && !XPSB_ENVS("SGX_NO_EMPTY_ATTRIBS")) {
		memset(&out[0], 0, sizeof out[0]);
			out[0].useset = 0xffu;
		out[0].texissue = 0;
		out[0].texdim = 1;
		out[0].useissue = XPSB_DOUTI_NONE;
		out[0].usedim = 1;
		out[0].dummy = 1;
		n = 1;
	}
	if (n && !a->no_dummy && !XPSB_ENVS("SGX_NO_DUMMY_TEX")) {
		unsigned q;

		for (q = 0; q < n; q++)
			if (out[q].texissue != XPSB_DOUTI_NONE)
				break;
		if (q == n) {
			unsigned pick = n;

			/* An issue of its own at the end, which displaces no
			 * set. On by default for the single-issue shape: the
			 * vendor driver never submits a frame without a
			 * texture issue, and the measured cost of one is the
			 * 18x - glmark2's untextured scenes at 2 frames a
			 * second against 53. The result is the captured
			 * two-issue shape exactly. The tail becomes texture
			 * unit zero; a record that binds no texture gets the
			 * context's own buffer patched in so its fetch lands
			 * on mapped memory. Marked so xpsb_heap_set_attribs()
			 * can drop it when the program does not fit, rather
			 * than losing the frame. SGX_NO_DUMMY_TAIL turns it
			 * off.
			 *
			 * A frame carrying two live sets gets one too, as a
			 * third issue. That used to be refused because where
			 * the part expects the texel register between two
			 * live sets was unestablished - but a tail issue does
			 * not sit between them, it follows both, and it is
			 * the convert form that moved a register and rendered
			 * ioquake3's world flat. The convert form stays
			 * behind SGX_DUMMY_ANY as the recorded experiment.
			 *
			 * Costly to refuse: glmark2's phong and cel iterate
			 * two sets and sample nothing, so they were the one
			 * shape that never got a texture issue, and a
			 * textureless pixel task without one dribbles - the
			 * same scene with the dummy taken away by
			 * SGX_NO_DUMMY_TAIL goes from 7 fps to 1.
			 *
			 * Safe by construction: if the third issue makes the
			 * PDS program outgrow the room before the vertex
			 * descriptor, the shed below drops the dummy first
			 * and the frame is exactly what it was.
			 *
			 * A tail only while the generator can build one.
			 * Three live sets already fill the program, so the
			 * fourth issue was appended here, refused there and
			 * shed - and the frame went out with no TAG issue at
			 * all. The fold below is what those frames get
			 * instead. */
			/* Against the spare block, not the captured slot: a
			 * list of four fits there and xpsb_pri_pds_off()
			 * moves the program to it on its own. Three
			 * coordinate sets and a dummy is the shape glmark2's
			 * jellyfish needs, and refusing it here left that
			 * scene with no texture issue at all. */
			if (xpsb_pds_list_fits(n + 1u, 1,
					       XPSB_PDS_MAX_DATA) &&
			    !XPSB_ENVS("SGX_NO_DUMMY_TAIL")) {
				memset(&out[n], 0, sizeof out[n]);
				out[n].useset = 0xffu;
				/* Set 0, unless asked otherwise. Every frame reads its
				 * first coordinate set through this issue, and a sampler
				 * takes a fixed width from a set - which is the shape of
				 * the group-14 rule, where TC0 must be a UV pair once a
				 * second set follows it. SGX_DUMMY_SET moves it. */
				out[n].texissue = 0;
				if (XPSB_ENVS("SGX_DUMMY_SET"))
					out[n].texissue = (uint8_t)atoi(
						XPSB_ENVS("SGX_DUMMY_SET"));
				/* No projection. This field is DOUTI[9:8],
				 * TEXPROJ, written as texdim - 1: a real
				 * sampled set asks for RHW so its fetch is
				 * perspective correct, and a three-component
				 * one asks for T. The dummy fetches a texel
				 * nothing reads, so a projection is at best
				 * a per-pixel divide for nothing - and it
				 * divides by a component of the coordinate
				 * set that a narrow varying never emits. */
				out[n].texdim = 1;
				out[n].useissue = XPSB_DOUTI_NONE;
				out[n].usedim = 1;
				out[n].dummy = 1;
				n++;
			} else if (XPSB_ENVS("SGX_DUMMY_FOLD") &&
				   out[n - 1].texissue == XPSB_DOUTI_NONE) {
				/* No room for one of its own, so the TAG
				 * rides on the last issue. That is where the
				 * tail's texel register would have been -
				 * xpsb_attrib_bases() gives an issue its
				 * iterated registers and then its texel, so a
				 * fold onto the last issue moves no set's
				 * base, while the SGX_DUMMY_ANY form below
				 * folds onto an arbitrary one and moves every
				 * base behind it. The vendor merges the same
				 * way, copying EURASIA_DOUTI_TAG_MASK into
				 * the iterator before it
				 * (PDSGeneratePixelShaderProgram).
				 *
				 * Opt-in until it is measured. It has never
				 * run on the part - the run that was meant to
				 * test it carried none of these changes - and
				 * a three-set frame that renders nothing is
				 * worse than one that renders the wrong
				 * colour, so the default stays the shape the
				 * part has been running. SGX_DUMMY_FOLD=1. */
				out[n - 1].texissue = 0;
				out[n - 1].texdim = 1;
				out[n - 1].dummy = 1;
			} else if (XPSB_ENVS("SGX_DUMMY_ANY")) {
				for (q = 0; q < n; q++) {
					unsigned u = out[q].useissue;

					if (u == XPSB_DOUTI_NONE ||
					    u >= nset || !a->set[u].values) {
						pick = q;
						break;
					}
				}
				if (pick >= n)
					pick = 0;
				out[pick].texissue = 0;
				/* The same width a real sample of that set
				 * would ask for. Three told the TAG to read a
				 * third component from a set declared two
				 * floats wide, and it waited on one the
				 * iterator never sends: the core stalled with
				 * no MMU fault, which is plasma-welcome's
				 * lost frames. */
				/* The same width a real sample of that set
				 * would ask for. Three told the TAG to read a
				 * third component from a set declared two
				 * floats wide, and it waited on one the
				 * iterator never sends: the core stalled with
				 * no MMU fault, which is plasma-welcome's
				 * lost frames. */
				out[pick].texdim = (a->nset &&
						    a->set[0].projected) ?
						   3 : volume_texproj();
				out[pick].dummy = 1;
			}
		}
	}
	/* An issue that iterates and one that samples, merged into the one
	 * issue the part is ever given. Every captured frame's issues carry a
	 * texture - the two-unit word pair is 0fc0a200, 0c00fa01, the first of
	 * which samples unit 0 and iterates the colour on the same issue.
	 * Split across two, with the first carrying no texture at all, the
	 * sample returns nothing: the frame runs faultless and the texel is
	 * zero. One issue can name both, and the register layout is the same
	 * either way - the iterated floats then the texel.
	 *
	 * It does not help: merged, the texel is still zero. Kept behind
	 * SGX_ISSUE_MERGE as a recorded negative, since the shape it produces
	 * is the one the captured frames use and that is worth not retrying
	 * from scratch.
	 *
	 * Retried anyway in 2026-09 as the vendor's general rule rather than
	 * this two-issue case - PDSGeneratePixelShaderProgram() folds an
	 * iterator that carries a texture into the issue before it when that
	 * one carries none, copying only EURASIA_DOUTI_TAG_MASK: TEXISSUE,
	 * TEXCENTROID, TEXWRAP, TEXPROJ and TEXLASTISSUE. Written that way it
	 * is **worth nothing measurable** - glmark2's texture, shading and
	 * bump scenes come out at the same frame rate with it on and off, each
	 * run on its own - and it costs the fragment-discard case once a
	 * previous draw has left the part's transform armed.
	 *
	 * The apparent gain that made it look worth having (texture:linear 29
	 * fps to 50) came from *this* block being enabled by the same
	 * variable at the same time, which is the negative above: it is fast
	 * because the texel it samples is zero. Two merges under one name.
	 * Anyone measuring here should set only one at a time and check the
	 * texel, not the frame rate. */
	if (n == 2 && out[0].texissue == XPSB_DOUTI_NONE &&
	    out[0].useissue != XPSB_DOUTI_NONE &&
	    out[1].texissue != XPSB_DOUTI_NONE &&
	    out[1].useissue == XPSB_DOUTI_NONE &&
	    XPSB_ENVS("SGX_ISSUE_MERGE")) {
		out[0].texissue = out[1].texissue;
		out[0].texdim = out[1].texdim;
		n = 1;
	}
	/* The colour goes on the first issue when that issue iterates nothing
	 * of its own, and on one of its own otherwise. Without any set at all
	 * it is the whole list - the vendor's untextured word.
	 *
	 * But not when a set is iterated. The loop above has already built
	 * that set's word - texissue none, useissue naming the set, unpacked,
	 * usedim its width - which is what xpsb_pds.h's decode of the
	 * vendor's primary emitter calls a varying. The insert below is
	 * conditional and these three assignments were not, so the varying was
	 * pushed to issue 1 and a packed colour nobody asked for took issue 0,
	 * where the compiled program looks for its input. It read an 8888
	 * dword as floats - denormals near 1e-43 - and glmark2's gouraud
	 * rendered its whole canvas black. */
	for (i = 0; i < nset; i++)
		if (a->set[i].iterated)
			break;
	/* An iterated set already holds issue 0, so a colour the program reads
	 * takes one of its own at the end - in front, it moved the set every
	 * read is based on. With no issue at all its base stayed 0, which is
	 * set 0's, and alacritty read its background out of the coordinates. */
	if (i < nset) {
		if (!a->colour || n >= XPSB_PDS_MAX_ISSUE)
			return n;	/* no room: the sets still stand */
		memset(&out[n], 0, sizeof out[n]);
				out[n].useset = 0xffu;
		out[n].texissue = XPSB_DOUTI_NONE;
		out[n].useissue = XPSB_DOUTI_COLOUR0;
		out[n].usedim = 4;
		out[n].unpacked = 0;
		return n + 1;
	}
	/* And when issue 0 iterates nothing of its own it carries the colour
	 * rather than needing one inserted - which is what the comment above
	 * describes and what the captured two-unit frame does, useissue ten
	 * beside its texissue. Nothing reached that case: the insert below
	 * fires only when there is no issue at all or when issue 0's useissue
	 * is already taken, so a lone sampled set - whose useissue is none -
	 * left the colour with no issue and no register, and
	 * xpsb_attrib_bases() then left its base at zero, which is that set's
	 * own. The program unpacked the coordinate as a colour for it. */
	if (n && a->colour && out[0].useissue == XPSB_DOUTI_NONE) {
		out[0].useissue = XPSB_DOUTI_COLOUR0;
		out[0].usedim = 4;
		out[0].unpacked = 0;
		return n;
	}
	if (!n || out[0].useissue != XPSB_DOUTI_NONE) {
		if (n >= XPSB_PDS_MAX_ISSUE)
			return 0;
		memmove(out + 1, out, n * sizeof *out);
		memset(&out[0], 0, sizeof out[0]);
			out[0].useset = 0xffu;
		out[0].texissue = XPSB_DOUTI_NONE;
		out[0].usedim = 4;
		n++;
	}
	out[0].useissue = XPSB_DOUTI_COLOUR0;
	out[0].usedim = 4;
	out[0].unpacked = 0;
	return n;
}

unsigned xpsb_attrib_issues(const struct xpsb_attribs *a, unsigned *nissue,
			    unsigned char *issue_of)
{
	struct xpsb_pds_issue issue[XPSB_PDS_MAX_ISSUE];
	unsigned n = attrib_issues(a, issue), i, u = 0;

	for (i = 0; i < n; i++)
		if (issue[i].texissue != XPSB_DOUTI_NONE) {
			if (issue_of && u < XPSB_MAX_TEX)
				issue_of[u] = (unsigned char)i;
			u++;
		}
	if (nissue)
		*nissue = n;
	return u;
}

/* Where the coordinate sets begin in the record: behind the position quad
 * and the colour quads the MTE emits. The base colour quad is always there;
 * the offset colour one only when a set is carried on V1. */
unsigned xpsb_attrib_set_base(const struct xpsb_attribs *a)
{
	unsigned i, n = 8;

	for (i = 0; i < a->nset; i++)
		if (a->set[i].on_colour == 2u)
			return 12u;
	return n;
}

unsigned xpsb_attrib_stride(const struct xpsb_attribs *a)
{
	unsigned i, n = xpsb_attrib_set_base(a);

	if (XPSB_ENVS("SGX_SET_BASE"))
		n = (unsigned)atoi(XPSB_ENVS("SGX_SET_BASE"));

	for (i = 0; i < a->nset; i++)
		if (!a->set[i].on_colour)
			n += a->set[i].width;
	/* Experiment: trailing floats no set names, so the record widens
	 * without the frame iterating any more components. */
	if (XPSB_ENVS("SGX_STRIDE_PAD"))
		n += (unsigned)atoi(XPSB_ENVS("SGX_STRIDE_PAD"));
	return n;
}

void xpsb_attrib_bases(const struct xpsb_attribs *a, unsigned *colour,
		       unsigned *set_base, unsigned *tex_base)
{
	struct xpsb_pds_issue issue[XPSB_PDS_MAX_ISSUE];
	unsigned n = attrib_issues(a, issue), i, reg = 0, s = 0;

	if (colour)
		*colour = 0;
	if (XPSB_ENVS("SGX_DUMP_ISSUES")) {
		unsigned q;

		fprintf(stderr, "xpsb: in nset %u colour %u", a->nset,
			a->colour);
		for (q = 0; q < a->nset; q++)
			fprintf(stderr, " [w %u samp %u iter %u f16 %u]",
				a->set[q].width, a->set[q].sampled,
				a->set[q].iterated, a->set[q].f16);
		fprintf(stderr, "\n");
		fprintf(stderr, "xpsb: %u issue(s):", n);
		for (q = 0; q < n; q++)
			fprintf(stderr, " [tex %d dim %u, use %d dim %u "
				"unpacked %u f16 %u]",
				(int)(int8_t)issue[q].texissue,
				issue[q].texdim, (int)(int8_t)issue[q].useissue,
				issue[q].usedim, issue[q].unpacked,
				issue[q].usef16);
		fprintf(stderr, "\n");
	}
	for (i = 0; i < n; i++) {
		if (issue[i].useissue != XPSB_DOUTI_NONE) {
			if (issue[i].unpacked) {
				/* The caller's array holds one base per set,
				 * so an issue naming anything else - a colour
				 * on useissue ten, or a set index past the two
				 * the frame carries - would write past the end
				 * of it. It is a stack array in both callers,
				 * which is a corrupted return address rather
				 * than a wrong picture. The texture bases below
				 * have carried this guard since three samplers
				 * on one varying did exactly that. */
				if (set_base && issue[i].useset < XPSB_NSET_MAX)
					set_base[issue[i].useset] = reg;
				reg += xpsb_douti_regs(issue[i].usedim,
						       issue[i].usef16);
			} else {
				if (colour)
					*colour = reg;
				reg++;
			}
		}
		if (issue[i].texissue != XPSB_DOUTI_NONE) {
			/* One entry per texture issue, not per set: several
			 * samplers can read one coordinate set - three on one
			 * varying is the ordinary shape of a lit surface - and
			 * capping this at the set count silently dropped every
			 * base past the second, so those units read a register
			 * the iterator never filled and sampled black. The
			 * bound is the issue list's own. */
			if (tex_base && s < XPSB_MAX_TEX)
				tex_base[s] = reg;
			s++;
			reg++;
		}
	}
	(void)i;
}

unsigned xpsb_attrib_pt_base(const struct xpsb_attribs *a)
{
	struct xpsb_pds_issue issue[XPSB_PDS_MAX_ISSUE];
	unsigned n = attrib_issues(a, issue), i, reg = 0;

	for (i = 0; i < n; i++) {
		if (issue[i].useissue == XPSB_DOUTI_ZABS)
			return reg;
		if (issue[i].useissue != XPSB_DOUTI_NONE)
			reg += issue[i].unpacked ?
			       xpsb_douti_regs(issue[i].usedim,
					       issue[i].usef16) : 1u;
		if (issue[i].texissue != XPSB_DOUTI_NONE)
			reg++;
	}
	/* No room was left for the iteration: no punch-through form */
	return 0;
}

/* Rebuilds the primary PDS program in place. The USE task words and the
 * texture state words are read back out of the heap rather than carried here,
 * so whatever xpsb_frame_set_texture() wrote survives and the ntex == 1 form
 * regenerates the captured dwords exactly. */
static void heap_set_pri_pds(uint32_t *h, unsigned ntex)
{
	struct xpsb_pds_tex tex[XPSB_NTEX_MAX];
	uint32_t data[XPSB_PDS_MAX_DATA], code[XPSB_PDS_MAX_CODE], use[3];
	uint32_t *ctl, *pri;
	unsigned nd, nc, off, u;

	use[0] = h[XPSB_PRI_PDS_DW + xpsb_pds_ds_dword(0, 0)];
	use[1] = h[XPSB_PRI_PDS_DW + xpsb_pds_ds_dword(0, 1)];
	use[2] = h[XPSB_PRI_PDS_DW + xpsb_pds_ds_dword(1, 0)];
	for (u = 0; u < ntex; u++) {
		tex[u].ctl = h[xpsb_texctl_dw_at(XPSB_PRI_PDS_OFF, u)];
		tex[u].fmt = h[xpsb_texstate_dw_at(XPSB_PRI_PDS_OFF, u)];
		tex[u].addr = pds_tex_addr[u];
		tex[u].itr = pds_itr[ntex - 1][u];
	}
	if (xpsb_pds_gen_primary(ntex, tex, use, data, &nd, code, &nc, &off))
		return;

	/* Only the region this base owns: the arrays are sized for the widest
	 * list the spare block can hold, and clearing that much from the
	 * captured slot ran over the vertex descriptor behind it. */
	memset(h + XPSB_PRI_PDS_DW, 0,
	       XPSB_PRI_PDS_END - XPSB_PRI_PDS_OFF);
	memcpy(h + XPSB_PRI_PDS_DW, data, nd * 4);
	memcpy(h + XPSB_PRI_PDS_DW + off / 4, code, nc * 4);
	/* the bare secondary program shares heap+0x380, which the code segment
	 * only reaches at two units */
	if (XPSB_PRI_PDS_OFF + off + nc * 4 <= XPSB_SEC_PDS_NULL)
		h[XPSB_SEC_PDS_NULL / 4] = XPSB_PDS_HALT;

	ctl = h + xpsb_heap_pds_dw(h, XPSB_PDS_W_CTL);
	pri = h + xpsb_heap_pds_dw(h, XPSB_PDS_W_PRI);
	*ctl = (*ctl & ~XPSB_VARYING_MASK) | ((1u + ntex) & XPSB_VARYING_MASK);
	*pri = (*pri & 0x00ffffffu) | (nd << 24);
}

/* The vertex-fetch DMA descriptor's control word counts dwords, and the stride
 * the fetch program multiplies the index by is in bytes. Both are derived from
 * the record the caller writes, so they cannot drift from it. */
/* A DOUTD control word for d dwords into attribute offset ao.
 *
 * The burst-size field is four bits, so the single-line XPSB_DMA_CTL() wraps
 * silently past sixteen dwords. This is the divisor search the stock driver
 * runs at psb_dri.so:0x381c5 - the largest burst below sixteen that divides
 * the transfer - giving a contiguous multi-line descriptor instead. */
uint32_t xpsb_dma_ctl(unsigned d, unsigned ao)
{
	unsigned bs = d, i;

	if (!d)
		return 0;
	if (d > 16) {
		for (i = 15; i > 1; i--)
			if (d % i == 0 && d / i <= 16)
				break;
		if (i <= 1)
			return 0;
		bs = i;
	}
	return 0x80000000u | ((bs - 1u) << 21) | (((d / bs) - 1u) << 4) |
	       (bs - 1u) | (ao << 8);
}

unsigned xpsb_record_floats(unsigned n)
{
	unsigned m;

	for (m = n ? n : 1u; m <= 16u * 16u; m++)
		if (xpsb_dma_ctl(m, 0))
			return m;
	return 0;
}

void xpsb_heap_set_ntex(uint32_t *h, unsigned ntex)
{
	unsigned nfloat = xpsb_vtx_stride(ntex);
	uint32_t ctl = xpsb_dma_ctl(nfloat, 0);

	if (ntex < 1 || ntex > XPSB_NTEX_MAX || !ctl) return;
	h[XPSB_VTXDMA_DW] = ctl;
	h[XPSB_VTXSTRIDE_DW] = nfloat * 4u;
	heap_set_pri_pds(h, ntex);
}

/* The TEXPROJ an unprojected sample's issue carries, as texdim (the code plus
 * one): RHW, the vendor's answer for every sample that is not a TXP;
 * SGX_3D_TEXPROJ=<0..3> puts any of the four codes in for the experiment. */
static unsigned volume_texproj(void)
{
	const char *e = XPSB_ENVS("SGX_3D_TEXPROJ");

	if (e && *e >= '0' && *e <= '3')
		return (unsigned)(*e - '0') + 1u;
	return 2u;
}

unsigned xpsb_attrib_texproj(const struct xpsb_attribs *a, unsigned unit)
{
	struct xpsb_pds_issue issue[XPSB_PDS_MAX_ISSUE];
	unsigned n = attrib_issues(a, issue), i, u = 0;

	for (i = 0; i < n; i++) {
		if (issue[i].texissue == XPSB_DOUTI_NONE)
			continue;
		if (u == unit)
			return issue[i].texdim ? issue[i].texdim - 1u : 0u;
		u++;
	}
	return 0;
}

/* Group 14 holds three bits per coordinate set: 1 for two floats, 3 for three,
 * 5 for three delivered projected - which is what a sampled set is - and 7 for
 * four. The captured word is 0x00000005, one projected set. The DDK names
 * them EURASIA_MTE_TEXDIM_UV, UVS, UVT and UVST (sgxdefs.h:2061-2065): the
 * three-float form is S present, so it is also a volume's slice coordinate. */
/* One set's three-bit code, which is also what says where its projection
 * divisor is: T is the last component the code names. */
static unsigned tcset_code(const struct xpsb_attribs *a, unsigned i)
{
	/* By the set's own component count, which is the whole of the
	 * vendor's rule: two floats are UV, three UVS and four UVST, and the
	 * vertex size grows by that many (opengles2/shader.c:2245-2270,
	 * opengles1/fftnlgles.c:1024-1090). Nothing there declares a UVT set
	 * for an ordinary sample - T is the projection divisor, and a sample
	 * that needs one is a projected sample, which carries the coordinate
	 * and the divisor together.
	 *
	 * This used to answer 5 - UVT - for every sampled set, so a two-float
	 * coordinate cost three record floats and the third was read as a
	 * divisor. attrib_issues() asks for TEXPROJ_RHW instead and the
	 * divisor comes off the position's RHW plane. */
	unsigned w = a->set[i].width & 7u;

	if (a->set[i].projected)
		return 7;
	if (w >= 4)
		return 7;
	if (w == 3)
		return 3;
	return 1;
}

/* Which float of a set the TAG divides the coordinate by, or -1 for a set it
 * does not project.
 *
 * TEXPROJ_T divides by T, and the declared dimension says which float that
 * is: UVT names three components and T is the third, UVST names four and T is
 * the fourth (EURASIA_MTE_TEXDIM_*, sgxdefs.h:2061-2065). So it is always the
 * set's last float, and a record that writes the divisor at a fixed third one
 * hands a four-float set a divisor of whatever the varying's fourth component
 * held - zero, for a coordinate pair Mesa packed into one varying, which
 * leaves the unit sampling one texel for every pixel. */
int xpsb_attrib_proj_float(const struct xpsb_attribs *a, unsigned set)
{
	unsigned code;

	if (!a || set >= a->nset || !a->set[set].sampled)
		return -1;
	/* Only a projected sample is divided by a component of its own set;
	 * every other one is TEXPROJ_RHW and divided by the position's plane,
	 * so no float of the set is a divisor. */
	if (!a->set[set].projected)
		return -1;
	code = tcset_code(a, set);
	if (!(code & 4u))		/* no T, so nothing is divided by it */
		return -1;
	return (int)(a->set[set].width & 7u) - 1;
}

/* Group 14 holds three bits per coordinate set: 1 for two floats, 3 for three,
 * 5 for three delivered projected - which is what a sampled set is - and 7 for
 * four. The captured word is 0x00000005, one projected set. The DDK names
 * them EURASIA_MTE_TEXDIM_UV, UVS, UVT and UVST (sgxdefs.h:2061-2065): the
 * three-float form is S present, so it is also a volume's slice coordinate. */
static uint32_t attrib_tcset_word(const struct xpsb_attribs *a)
{
	/* SGX_TCSET_WORD overrides group 14 outright. The codes below past
	 * 5 and 7 are extrapolation - no capture has a second three-bit
	 * field set at all - so a sweep is the only way to tell whether this
	 * word is what a two-set frame gets wrong. */
	{
		const char *e = XPSB_ENVS("SGX_TCSET_WORD");

		if (e && *e)
			return (uint32_t)strtoul(e, NULL, 0);
	}

	uint32_t w = 0;
	unsigned i;

	for (i = 0; i < a->nset; i++)
		if (!a->set[i].on_colour)
			w |= tcset_code(a, i) <<
				     (3 * xpsb_attrib_tc_index(a, i));
	return w;
}

/* The record's width, in the three places that describe it: the vertex DMA's
 * dword count, the byte stride the fetch walks and the group-10 field the MTE
 * reads. They have to name one width, and a caller that writes its vertices
 * at a wider record than its attributes need says so here. */
int xpsb_heap_set_record_width(uint32_t *h, unsigned nfloat,
			       int offset_colour)
{
	uint32_t ctl = xpsb_dma_ctl(nfloat, 0);
	uint32_t *g10;

	if (!h || !ctl) {
		errno = EINVAL;
		return -1;
	}
	h[XPSB_VTXDMA_DW] = ctl;
	h[XPSB_VTXSTRIDE_DW] = nfloat * 4u;
	g10 = h + xpsb_heap_state_off(h, XPSB_STATE_OUTSEL);
	*g10 = (*g10 & ~XPSB_STATE_G10_DW) |
	       ((nfloat << XPSB_STATE_G10_SHIFT) & XPSB_STATE_G10_DW);
	if (offset_colour)
		*g10 |= XPSB_STATE_G10_OFFSET;
	else
		*g10 &= ~XPSB_STATE_G10_OFFSET;
	return 0;
}


/* The pixel data-master control word.
 *
 * This is CalculatePixelDMSInfo() from the DDK (eurasia/common/dmscalc), for
 * SGX535's constants, and it exists because the three task-size fields are not
 * independent of the shader: they are all derived from how many primary
 * attribute registers a pixel costs. The driver used to write only the pixel
 * size and leave PDSTASKSIZE and USETASKSIZE at whatever the captured frame
 * had - 24 blocks and 4 - which is a budget computed for the capture's own
 * pixel size.
 *
 * A PDS task may claim at most a quarter of the primary attribute space
 * (PVR_ATTRIBUTES_DM_SUBDIVISION). The capture's 24 blocks is already above
 * that for a two-component varying and survives; at three or four components
 * the per-pixel size rounds up from 4 registers to 8, the same 24 blocks now
 * asks for twice the space, and the task can never be allocated. The pixel
 * task then never launches, the render makes no progress at all, and the
 * kernel times it out as a locked core - which is what glmark2's build and
 * shading scenes did on every frame.
 *
 * temps of zero means "not known here"; the task size is then bounded only by
 * the attribute space, which is what the capture's own value assumes. */
#define XPSB_DMS_CHUNK		32u	/* EURASIA_PDS_CHUNK_SIZE          */
#define XPSB_DMS_BLOCK_PIXELS	4u	/* PVR_BLOCK_SIZE_IN_PIXELS        */
#define XPSB_DMS_SEC_SUBDIV	3u	/* ..._SUBDIVISION_FOR_PIXELS      */
#define XPSB_DMS_DM_SUBDIV	4u	/* PVR_ATTRIBUTES_DM_SUBDIVISION   */
#define XPSB_DMS_MAX_VS_SEC	300u	/* PVR_MAX_VS_SECONDARIES          */
#define XPSB_DMS_USETASK_MAX	4u	/* EURASIA_PDS_USETASKSIZE_MAXSIZE + 1 */
#define XPSB_DMS_PDSTASK_MAX	32u	/* EURASIA_PDS_PDSTASKSIZE_MAX     */
#define XPSB_DMS_USE_PDS_RATIO	8u	/* ..._USESIZETOPDSSIZE_MAX_RATIO  */
/* The attribute register budget, as sgxinit.c derives it:
 * EURASIA_USE_NUM_UNIFIED_REGISTERS less the output partitions and the
 * microkernel's own secondary attributes. The first two are headers; the
 * third is the microkernel's, and one chunk is the smallest it can be, so
 * this is the largest budget the arithmetic may assume. */
#define XPSB_DMS_UNIFIED_REGS	2048u	/* EURASIA_USE_NUM_UNIFIED_REGISTERS */
/* The whole temporary region, EURASIA_USE_GLOBAL_TEMP_REG_LIMIT: sgxinit.c
 * programs EUR_CR_USE_TMPREG from it and the part reads back 0x44, which is
 * that arithmetic exactly - granularity 4, 24 initialised, 384 registers. */
#define XPSB_DMS_TEMP_TOTAL	xpsb_dms_temp_total()
/* SGX_TEMP_STORE=512 when the kernel was loaded with sgx_temp_regs=512 */
static unsigned xpsb_dms_temp_total(void)
{
	static unsigned n;

	if (!n) {
		const char *e = getenv("SGX_TEMP_STORE");

		n = e && atoi(e) >= 512 ? 512u : 384u;
	}
	return n;
}
#define XPSB_DMS_OUT_PARTITION	64u	/* EURASIA_OUTPUT_PARTITION_SIZE   */
#define XPSB_DMS_OUT_PARTITIONS	6u	/* EURASIA_USSE_NUM_OUTPUT_PARTITIONS */
#define XPSB_DMS_UKERNEL_SA	XPSB_DMS_CHUNK
/* The temporaries come out of the same store and sit below the attributes:
 * sgxinit.c derives ui32AttribRegStart from ui32NumUSETemporaryRegisters, so
 * the attribute budget starts above the whole temporary region. Leaving that
 * out made this budget 384 registers too generous, which is the input the
 * note below suspected. */
#define XPSB_DMS_ATTR_REGS	(XPSB_DMS_UNIFIED_REGS - \
				 XPSB_DMS_TEMP_TOTAL - \
				 XPSB_DMS_OUT_PARTITION * \
				 XPSB_DMS_OUT_PARTITIONS - \
				 XPSB_DMS_UKERNEL_SA)
/* The share of the store one pixel task's temporaries may use:
 * PVR_TEMPORARIES_SUBDIVISION of the temporary region, not of the unified
 * store - dmscalc.c divides psSGXInfo->ui32NumUSETemporaryRegisters, which
 * sgxinit.c reports as the 384 EUR_CR_USE_TMPREG was programmed from. Taken
 * from the unified store this was 1024, and a task was let hold four blocks
 * of a 24-temporary program where the vendor allows two. */
#define XPSB_DMS_TEMP_SUBDIV	2u	/* PVR_TEMPORARIES_SUBDIVISION     */
#define XPSB_DMS_TEMP_REGS	(XPSB_DMS_TEMP_TOTAL / XPSB_DMS_TEMP_SUBDIV)

static unsigned align_up(unsigned v, unsigned a)
{
	return a ? ((v + a - 1u) / a) * a : v;
}

uint32_t xpsb_pds_dms_word(uint32_t cur, unsigned pixel_regs, unsigned temps,
			   unsigned sa_dwords)
{
	unsigned pa_px, attr_chunks, sa_chunks, pa_chunks;
	unsigned use_task, use_chunks, pds_chunks, pds_blocks, quarter;

	/* Rounded to four for the USSE's stride granularity, which is what
	 * makes five registers cost the same as eight. */
	pa_px = align_up(pixel_regs, 4u);
	if (!pa_px)
		return cur;

	sa_chunks = (sa_dwords + XPSB_DMS_CHUNK - 1u) / XPSB_DMS_CHUNK;
	sa_chunks += (XPSB_DMS_MAX_VS_SEC + XPSB_DMS_CHUNK - 1u) /
		     XPSB_DMS_CHUNK;
	attr_chunks = XPSB_DMS_ATTR_REGS / XPSB_DMS_CHUNK;
	if (attr_chunks <= sa_chunks)
		return cur;
	pa_chunks = attr_chunks - sa_chunks;

	/* How many 2x2 blocks one USE task may hold, bounded by the temporary
	 * registers it needs and then by the attribute space of one
	 * subdivision. */
	use_task = XPSB_DMS_USETASK_MAX;
	if (temps) {
		unsigned tchunk = align_up(temps * XPSB_DMS_BLOCK_PIXELS,
					   XPSB_DMS_CHUNK);

		use_task = tchunk && XPSB_DMS_TEMP_REGS >= tchunk ?
			   XPSB_DMS_TEMP_REGS / tchunk : 1u;
		if (use_task > XPSB_DMS_USETASK_MAX)
			use_task = XPSB_DMS_USETASK_MAX;
	}
	use_chunks = (pa_chunks + XPSB_DMS_SEC_SUBDIV - 1u) /
		     XPSB_DMS_SEC_SUBDIV;
	if (use_task * XPSB_DMS_BLOCK_PIXELS * pa_px >
	    use_chunks * XPSB_DMS_CHUNK)
		use_task = (use_chunks * XPSB_DMS_CHUNK) /
			   (XPSB_DMS_BLOCK_PIXELS * pa_px);
	if (!use_task)
		use_task = 1u;

	/* And how many a PDS task may hold: the maximum-sized USE tasks that
	 * fit, plus the one smaller task at the end. */
	use_chunks = align_up(use_task * XPSB_DMS_BLOCK_PIXELS * pa_px,
			      XPSB_DMS_CHUNK) / XPSB_DMS_CHUNK;
	if (!use_chunks)
		use_chunks = 1u;
	pds_chunks = (XPSB_DMS_SEC_SUBDIV - 1u) * (use_chunks - 1u);
	pds_chunks = pa_chunks > pds_chunks ? pa_chunks - pds_chunks : 1u;
	pds_blocks = (pds_chunks / use_chunks) * use_task +
		     ((pds_chunks % use_chunks) * XPSB_DMS_CHUNK) /
		     (XPSB_DMS_BLOCK_PIXELS * pa_px);

	/* The quarter of the attribute space a PDS task may not exceed. This
	 * is the clamp the captured word violates once a pixel costs eight
	 * registers rather than four. */
	quarter = (pa_chunks * XPSB_DMS_CHUNK) / XPSB_DMS_DM_SUBDIV;
	if (pds_blocks * XPSB_DMS_BLOCK_PIXELS * pa_px > quarter)
		pds_blocks = quarter > XPSB_DMS_BLOCK_PIXELS * pa_px ?
			     quarter / (XPSB_DMS_BLOCK_PIXELS * pa_px) : 1u;
	if (pds_blocks > XPSB_DMS_PDSTASK_MAX)
		pds_blocks = XPSB_DMS_PDSTASK_MAX;
	if (pds_blocks > XPSB_DMS_USE_PDS_RATIO * use_task)
		pds_blocks = XPSB_DMS_USE_PDS_RATIO * use_task;
	/* One USE task a PDS task: spanning several, the later ones read some
	 * of their pixels' texels and iterated values before they had landed,
	 * the registers still holding an earlier task's data - ioquake3 at the
	 * vendor's ratio showed tens of such 2x2 quads a frame. */
	if (pds_blocks > use_task && !XPSB_ENVS("SGX_PDS_MULTI_USE"))
		pds_blocks = use_task;
	if (!pds_blocks)
		pds_blocks = 1u;

	cur &= ~(XPSB_DMS_PIXELSIZE_MASK | XPSB_DMS_USETASK_MASK |
		 XPSB_DMS_PDSTASK_MASK);
	cur |= (pixel_regs & 0x7fu);
	cur |= ((use_task - 1u) & 3u) << XPSB_DMS_USETASK_SHIFT;
	cur |= (pds_blocks & 0x1fu) << XPSB_DMS_PDSTASK_SHIFT;
	return cur;
}

/* The task control words an issue list implies: what the task must wait for,
 * and whether it is punch-through. Shared by the frame's own primary program
 * and by the per-record ones, which have to agree with their own issue lists
 * rather than inherit the frame's. */
static void pds_use_for_issues(uint32_t use[3], unsigned n,
			       const struct xpsb_pds_issue *issue,
			       const struct xpsb_attribs *a)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (issue[i].texissue != XPSB_DOUTI_NONE)
			break;
	if (i == n)
		use[0] &= ~XPSB_DOUTU_TEXDEP;
	else
		use[0] |= XPSB_DOUTU_TEXDEP;
	use[1] &= ~(XPSB_DOUTU1_PUNCHTHROUGH | XPSB_DOUTU1_EXE1);
	if (a->uses_kill && !XPSB_ENVS("SGX_NO_PUNCHTHROUGH"))
		use[1] |= XPSB_DOUTU1_PUNCHTHROUGH_PHASE1;
	for (i = 0; i < n; i++)
		if (issue[i].useissue != XPSB_DOUTI_NONE)
			break;
	if (i == n)
		use[0] &= ~XPSB_DOUTU_ITERDEP;
	else
		use[0] |= XPSB_DOUTU_ITERDEP;
}

/* The captured slot holds 24 dwords of data and code together, which is three
 * sampled units - a fourth issue's address lands on memory dword 24. A list
 * that does not fit is built in the free block above the video constants
 * instead, which no relocation and nothing else in the heap names. Everything
 * that fits stays exactly where the capture had it, so a frame that works
 * today is byte-identical. */
/* Drop the dummy texture issues so a list that overruns its region can be
 * retried: one that also iterates keeps the iteration and loses the TAG, one
 * that does nothing else comes off. Returns the count left, or 0 when there
 * was nothing to shed. */
static unsigned pds_shed_dummies(struct xpsb_pds_issue *issue, unsigned n,
				 uint32_t *use)
{
	unsigned i, kept = 0;

	for (i = 0; i < n; i++) {
		if (!issue[i].dummy) {
			issue[kept++] = issue[i];
		} else if (issue[i].useissue != XPSB_DOUTI_NONE) {
			issue[i].texissue = XPSB_DOUTI_NONE;
			issue[i].dummy = 0;
			issue[kept++] = issue[i];
		}
	}
	if (kept == n || !kept)
		return 0;
	use[0] &= ~XPSB_DOUTU_TEXDEP;
	for (i = 0; i < kept; i++)
		if (issue[i].texissue != XPSB_DOUTI_NONE)
			use[0] |= XPSB_DOUTU_TEXDEP;
	return kept;
}

static int pds_fits_captured(unsigned n, const struct xpsb_pds_issue *issue,
			     const uint32_t *use)
{
	uint32_t data[XPSB_PDS_MAX_DATA], code[XPSB_PDS_MAX_CODE];
	unsigned nd = 0, nc = 0, off = 0;

	return !xpsb_pds_gen_primary_issues_max(n, issue, use, data, &nd, code,
						&nc, &off,
						XPSB_PDS_CAP_DATA) &&
	       XPSB_PRI_PDS_OFF + off + nc * 4 <= XPSB_PRI_PDS_END;
}

/* As above, for the spare block: it takes a wider list, and
   xpsb_heap_set_attribs() builds against XPSB_PDS_MAX_DATA there. */
static int pds_fits_alt(unsigned n, const struct xpsb_pds_issue *issue,
			const uint32_t *use)
{
	uint32_t data[XPSB_PDS_MAX_DATA], code[XPSB_PDS_MAX_CODE];
	unsigned nd = 0, nc = 0, off = 0;

	return !xpsb_pds_gen_primary_issues_max(n, issue, use, data, &nd, code,
						&nc, &off,
						XPSB_PDS_MAX_DATA) &&
	       XPSB_PRI_PDS_ALT + off + nc * 4 <= XPSB_PRI_PDS_ALT_END;
}

unsigned xpsb_pri_pds_off(const struct xpsb_attribs *a)
{
	struct xpsb_pds_issue issue[XPSB_PDS_MAX_ISSUE];
	uint32_t use[3] = { 0, 0, 0 };
	unsigned n, k;

	if (!a)
		return XPSB_PRI_PDS_OFF;
	n = attrib_issues(a, issue);
	if (!n)
		return XPSB_PRI_PDS_OFF;
	/* What the chooser saw, which is the first thing to ask when a program
	 * with several sampled units stalls: how many issues its attributes
	 * came to, how many of those are texture issues, and which block would
	 * hold them. */
	if (XPSB_ENVS("SGX_PDS_ROOM")) {
		unsigned q, ntex = 0;

		for (q = 0; q < n; q++)
			if (issue[q].texissue != XPSB_DOUTI_NONE)
				ntex++;
		fprintf(stderr, "xpsb: pds: %u issue(s), %u texture, "
			"captured %d, alt %d; nset %u", n, ntex,
			pds_fits_captured(n, issue, use),
			pds_fits_alt(n, issue, use), a->nset);
		for (q = 0; q < a->nset; q++)
			fprintf(stderr, " [w %u samp %u iter %u]",
				a->set[q].width, a->set[q].sampled,
				a->set[q].iterated);
		fputc('\n', stderr);
	}
	/* The captured slot first, and shedding into it exactly as before, so
	 * every frame that renders today is laid out where it always was. The
	 * spare block is for the lists that have nowhere else to go. */
	if (pds_fits_captured(n, issue, use))
		return XPSB_PRI_PDS_OFF;
	/* Before shedding: what the shed takes away first is the dummy
	 * texture issue, and a pixel task without one runs an order of
	 * magnitude slower. Three coordinate sets and a dummy is glmark2
	 * jellyfish, and it is the shape that has nowhere else to go. */
	if (pds_fits_alt(n, issue, use))
		return XPSB_PRI_PDS_ALT;
	k = pds_shed_dummies(issue, n, use);
	if (k && pds_fits_captured(k, issue, use))
		return XPSB_PRI_PDS_OFF;
	return XPSB_PRI_PDS_ALT;
}

int xpsb_heap_set_attribs(uint32_t *h, const struct xpsb_attribs *a,
			  unsigned *pri_dwords)
{
	struct xpsb_pds_issue issue[XPSB_PDS_MAX_ISSUE];
	uint32_t data[XPSB_PDS_MAX_DATA], code[XPSB_PDS_MAX_CODE], use[3];
	uint32_t *ctl, *pri;
	unsigned nd, nc, off, n, i, t = 0, nfloat;
	unsigned base, base_dw, base_end;

	if (!h || !a || a->nset > XPSB_NSET_MAX)
		return -1;
	base = xpsb_pri_pds_off(a);
	base_dw = base / 4;
	base_end = base == XPSB_PRI_PDS_OFF ? XPSB_PRI_PDS_END :
					      XPSB_PRI_PDS_ALT_END;
	/* A set carries two to four floats. Anything else indexes the record
	 * layout out of its table and encodes a group-14 width the iterator
	 * does not have, so it is refused here rather than rendered from. */
	for (i = 0; i < a->nset; i++)
		if ((a->set[i].width & 7u) < 2u || (a->set[i].width & 7u) > 4u)
			return -1;
	n = attrib_issues(a, issue);
	if (!n)
		return -1;
	/* Experiment: every issue's iterated width, leaving the record's
	 * stride as it is. Applied here because the list is built by several
	 * paths and one of them carries a set from another unit. */
	if (XPSB_ENVS("SGX_USEDIM")) {
		unsigned q, wv = (unsigned)atoi(XPSB_ENVS("SGX_USEDIM"));

		for (q = 0; q < n; q++)
			if (issue[q].useissue != XPSB_DOUTI_NONE)
				issue[q].usedim = (uint8_t)wv;
	}

	use[0] = h[XPSB_PRI_PDS_DW + xpsb_pds_ds_dword(0, 0)];
	use[1] = h[XPSB_PRI_PDS_DW + xpsb_pds_ds_dword(0, 1)];
	use[2] = h[XPSB_PRI_PDS_DW + xpsb_pds_ds_dword(1, 0)];
	/* The task's dependency bits have to match the issues it is actually
	 * given, and a discarding program is punch-through - the same rules a
	 * per-record program follows, so they live in one place. */
	pds_use_for_issues(use, n, issue, a);
	for (i = 0; i < n; i++) {
		unsigned u;

		if (issue[i].texissue == XPSB_DOUTI_NONE)
			continue;
		/* The heap carries the two units the capture had, so a third
		 * issue's words are read from the same unit its address comes
		 * from. Indexing past them took whatever followed the unit
		 * array as a texture's control and format words, and the
		 * fetch then ran past the bound buffer: an MMU fault inside
		 * the texture window with the cache as the requestor. */
		/* Always from the captured slot: that is where the driver
		 * writes a unit's words, whichever base the program is built
		 * at, so the two never have to agree on where they are. */
		/* The unit this issue samples: a program reading only unit 1
		 * has one issue, and unit 0's words there sampled the wrong
		 * texture while unit 1's ran into the program's code. */
		u = xpsb_attrib_issue_unit(a, t);
		if (u >= XPSB_MAX_TEX)
			u = 0;
		issue[i].ctl = h[xpsb_texctl_dw_at(xpsb_tex_unit_base(u), u)];
		issue[i].fmt = h[xpsb_texstate_dw_at(xpsb_tex_unit_base(u), u)];
		issue[i].addr = pds_tex_addr[u < XPSB_NTEX_MAX ? u : 0];
		t++;
	}
	nd = nc = off = 0;
	/* The code segment must stay clear of the vertex PDS program's data
	 * at heap+0x3a0, which is what caps the issue list. Bounded against
	 * that offset and not against XPSB_VTXDMA_DW * 4, which is one dword
	 * past it and let the code overwrite the descriptor's first word.
	 *
	 * A program that does not fit sheds its dummy texture issue first: the
	 * dummy is a speed lever, not a correctness one, and failing here
	 * loses the whole frame. A converted issue goes back to iterating
	 * only; a tail issue comes off the list. A list the generator refuses
	 * outright - four issues overrun its data array - is the same case. */
	if (XPSB_ENVS("SGX_PDS_LIST")) {
		unsigned q;

		fprintf(stderr, "xpsb: pds: %u issue(s):\n", n);
		for (q = 0; q < n; q++)
			fprintf(stderr, "xpsb: pds:   %u: texissue %d texdim %u "
				"useissue %d usedim %u unpacked %u dummy %d "
				"word %08x\n",
				q, (int)(int8_t)issue[q].texissue,
				(unsigned)issue[q].texdim,
				(int)(int8_t)issue[q].useissue,
				(unsigned)issue[q].usedim,
				(unsigned)issue[q].unpacked,
				(int)issue[q].dummy, issue[q].word);
	}
	if (xpsb_pds_gen_primary_issues_max(n, issue, use, data, &nd, code,
					    &nc, &off,
					    base == XPSB_PRI_PDS_OFF ?
					    XPSB_PDS_CAP_DATA :
					    XPSB_PDS_MAX_DATA) ||
	    base + off + nc * 4 > base_end) {
		unsigned kept = 0;

		if (XPSB_ENVS("SGX_PDS_ROOM")) {
			unsigned q;

			fprintf(stderr, "xpsb: pds: %u issue(s) want data %u + "
				"code %u = %u byte(s) at 0x%x, and the vertex "
				"descriptor is at 0x%x\n", n, off, nc * 4,
				off + nc * 4, XPSB_PRI_PDS_OFF,
				XPSB_PDS_VTXDESC_OFF);
			/* Data and code of zero mean the generator refused the
			 * list rather than sizing it, so the count is what did
			 * not fit and the list itself is what to look at. */
			for (q = 0; q < n; q++)
				fprintf(stderr, "xpsb: pds:   issue %u: "
					"texissue %d, useissue %d, dummy %d\n",
					q, (int)issue[q].texissue,
					(int)issue[q].useissue,
					(int)issue[q].dummy);
		}

		kept = pds_shed_dummies(issue, n, use);
		if (!kept)
			return -1;
		n = kept;
		if (xpsb_pds_gen_primary_issues_max(n, issue, use, data, &nd,
						    code, &nc, &off,
						    base == XPSB_PRI_PDS_OFF ?
						    XPSB_PDS_CAP_DATA :
						    XPSB_PDS_MAX_DATA))
			return -1;
		if (base + off + nc * 4 > base_end)
			return -1;
	}
	if (XPSB_ENVS("SGX_ISSUE_PROBE")) {
		unsigned q, ntex = 0, ndum = 0;

		for (q = 0; q < n; q++) {
			if (issue[q].texissue != XPSB_DOUTI_NONE) ntex++;
			if (issue[q].dummy) ndum++;
		}
		fprintf(stderr, "sgx: issues %u, texture %u, dummy %u\n",
			n, ntex, ndum);
	}

	/* Everything this frame claims about the region, checked against the
	 * region itself before the part is asked to run it. Each of these was
	 * a real defect that reached the hardware as a core stall with no MMU
	 * fault, which says nothing about which number was wrong. */
	if (!XPSB_ENVS("SGX_NO_PDS_CHECK")) {
		unsigned end = base + off + nc * 4;
		unsigned q, hi, samples = 0;

		for (q = 0; q < n; q++)
			if (issue[q].texissue != XPSB_DOUTI_NONE)
				samples = 1;
		hi = xpsb_pds_list_high_dw(n, (int)samples);

		if (base + hi * 4u >= base_end)
			fprintf(stderr, "xpsb: pds: issue %u reaches dword %u "
				"(0x%x), past the region ending 0x%x\n",
				n - 1, hi, base + hi * 4u, base_end);
		if (end > base_end)
			fprintf(stderr, "xpsb: pds: code ends at 0x%x, past "
				"the region ending 0x%x\n", end, base_end);
		/* The captured slot has the secondary program's HALT behind
		 * it and the vertex fetch behind that; a program that reaches
		 * either leaves the frame running one of them as PDS code. */
		if (base == XPSB_PRI_PDS_OFF && end > XPSB_PDS_VTXDESC_OFF)
			fprintf(stderr, "xpsb: pds: code ends at 0x%x, over "
				"the vertex descriptor at 0x%x\n", end,
				XPSB_PDS_VTXDESC_OFF);
		/* A TAG told to read more components than the set it names is
		 * declared to carry waits for one the iterator never sends. */
		for (q = 0; q < n; q++) {
			unsigned set, w;

			if (issue[q].texissue == XPSB_DOUTI_NONE ||
			    !issue[q].texdim)
				continue;
			set = issue[q].texissue;
			if (set >= a->nset)
				continue;
			w = a->set[set].width & 7u;
			if (issue[q].texdim > w)
				fprintf(stderr, "xpsb: pds: issue %u samples "
					"set %u for %u component(s), and the "
					"set carries %u\n", q, set,
					issue[q].texdim, w);
		}
	}
	memset(h + base_dw, 0, base_end - base);
	memcpy(h + base_dw, data, nd * 4);
	memcpy(h + base_dw + off / 4, code, nc * 4);
	if (XPSB_PRI_PDS_OFF + off + nc * 4 <= XPSB_SEC_PDS_NULL)
		h[XPSB_SEC_PDS_NULL / 4] = XPSB_PDS_HALT;
	if (XPSB_ENVS("SGX_PDS_WROTE"))
		fprintf(stderr, "xpsb: pds wrote: %u issue(s), data %u dword(s)"
			", code %u at 0x%x, first code word %08x, 0x380 now "
			"%08x\n", n, nd, nc, base + off, code[0],
			h[XPSB_SEC_PDS_NULL / 4]);

	/* The whole word, not only the pixel size: the task sizes beside it
	 * are derived from the same per-pixel cost and the capture's 24 and 4
	 * are a budget computed for the capture's own. See
	 * xpsb_pds_dms_word().
	 *
	 * This used to be behind SGX_DMS_CALC, on the grounds that the
	 * fragment-discard case failed with it - which was
	 * attribs.ntemps being read before codegen had run, fixed in the same
	 * commit that added the calculation. A program with constants has had
	 * the computed word ever since, because the driver's secondary-PDS
	 * builder writes it again with its own secondary size; a program with
	 * none never entered that builder and so kept the capture's task
	 * sizes. Both get the arithmetic now, and the secondary size is the
	 * builder's to add. SGX_DMS_KEEP inherits the capture's for an A/B. */
	ctl = h + xpsb_heap_pds_dw(h, XPSB_PDS_W_CTL);
	if (!XPSB_ENVS("SGX_DMS_KEEP"))
		*ctl = xpsb_pds_dms_word(*ctl, xpsb_pds_issue_regs(n, issue),
					 a->ntemps, 0u);
	else
		*ctl = (*ctl & ~XPSB_VARYING_MASK) |
		       (xpsb_pds_issue_regs(n, issue) & XPSB_VARYING_MASK);
	/* Experiment: the pixel size alone, leaving the record stride and the
	 * issues' usedim as they are, to tell the two apart. */
	if (XPSB_ENVS("SGX_PIXELSIZE"))
		*ctl = (*ctl & ~XPSB_VARYING_MASK) |
		       ((unsigned)atoi(XPSB_ENVS("SGX_PIXELSIZE")) &
			XPSB_VARYING_MASK);
	if (XPSB_ENVS("SGX_DMS_PROBE"))
		fprintf(stderr, "sgx: dms %08x: pixelsize %u, usetask %u, "
			"pdstask %u, secattr %u (issue regs %u)\n",
			*ctl, *ctl & 0x7fu, (*ctl >> 16) & 3u,
			(*ctl >> 25) & 0x1fu, (*ctl >> 18) & 0x7fu,
			xpsb_pds_issue_regs(n, issue));
	pri = h + xpsb_heap_pds_dw(h, XPSB_PDS_W_PRI);
	*pri = (*pri & 0x00ffffffu) | (nd << 24);
	if (pri_dwords)
		*pri_dwords = nd;

	nfloat = xpsb_record_floats(xpsb_attrib_stride(a));
	if (xpsb_heap_set_record_width(h, nfloat,
				       xpsb_attrib_set_base(a) > 8u))
		return -1;
	h[xpsb_heap_state_off(h, XPSB_STATE_TEXSIZE)] = attrib_tcset_word(a);
	/* The TA's per-set coordinate float format, beside the widths that
	 * name them. The vendor emits the two together
	 * (opengles2/shader.c:SetupProgramOutputSelects, its
	 * ui32TexCoordPrecision); a frame that emits only the widths runs on
	 * whatever that register last held. Every set this driver writes is
	 * 32-bit, so the word is zero - but it has to be said, not assumed. */
	if (!XPSB_ENVS("SGX_NO_TEXFLOAT")) {
		uint32_t tf = 0;
		const char *e = XPSB_ENVS("SGX_TEXFLOAT_WORD");

		if (e && *e)
			tf = (uint32_t)strtoul(e, NULL, 0);
		xpsb_heap_state_set(h, XPSB_STATE_TEXFLOAT, 1, &tf);
	}
	return 0;
}

/* The record the vertex DMA fetched, emitted by this program. The repeat
 * count is four bits, so one mov carries sixteen dwords and no more: a record
 * of twenty had 19 masked to 3 and emitted four, which is the position and
 * nothing else, and every varying past it reached the iterator as whatever
 * the register last held. That is glmark2's terrain drawn in one flat colour
 * - it needs twenty - and it is why a record wider than sixteen "does not
 * draw". Wide records take a mov apiece, the same shape
 * xpsb_usse_state_copy() already uses, and the template's own emit follows
 * them. The slot is thirty-two bytes, which holds three movs and the emit. */
#define XPSB_VTX_COPY_MOV_W0	0xa0000000u
#define XPSB_VTX_COPY_MOV_W1	0x28a10001u
#define XPSB_VTX_COPY_EMIT_W0	0xa0200000u
#define XPSB_VTX_COPY_EMIT_W1	0xfb275000u

/* A record of n dwords passed through: a mov of up to sixteen per 16-dword
 * run, then the emit. Returns the size in bytes, 0 for a width no slot holds. */
unsigned xpsb_usse_vtx_copy(uint32_t *slot, unsigned dwords)
{
	unsigned at = 0, from = 0;

	if (!slot || !dwords || dwords > XPSB_USSE_VTXCOPY_MAX)
		return 0;
	while (from < dwords) {
		unsigned k = dwords - from > 16u ? 16u : dwords - from;

		slot[at++] = XPSB_VTX_COPY_MOV_W0 | (from << 21) | (from << 7);
		slot[at++] = XPSB_VTX_COPY_MOV_W1 | ((k - 1u) << 12);
		from += k;
	}
	slot[at++] = XPSB_VTX_COPY_EMIT_W0;
	slot[at++] = XPSB_VTX_COPY_EMIT_W1;
	return at * 4u;
}

unsigned xpsb_usse_vtx_copy_off(unsigned dwords)
{
	return XPSB_USSE_VTXCOPY_OFF + (dwords - 1u) * XPSB_USSE_VTXCOPY_SLOT;
}

void xpsb_usse_set_vtx_dwords(uint32_t *u, unsigned dwords)
{
	uint32_t *w = u + XPSB_USSE_VTX_OFF / 4;
	unsigned at = 0, from = 0, chunk = 16u;

	if (!dwords)
		return;
	/* SGX_VTX_COPY_CHUNK: at most this many dwords per mov */
	if (XPSB_ENVS("SGX_VTX_COPY_CHUNK")) {
		chunk = (unsigned)atoi(XPSB_ENVS("SGX_VTX_COPY_CHUNK"));
		if (chunk < 1u || chunk > 16u)
			chunk = 16u;
	}
	if (((dwords <= 16u && chunk == 16u) || XPSB_ENVS("SGX_NO_WIDE_VTX")) &&
	    !XPSB_ENVS("SGX_VTX_COPY_NOP") && !XPSB_ENVS("SGX_VTX_COPY_EXTRA")) {
		w[1] = (w[1] & ~XPSB_USSE_VTX_MASK) |
		       (((dwords - 1u) << 12) & XPSB_USSE_VTX_MASK);
		return;
	}
	/* Three movs and the emit is the whole slot; a record past that would
	 * run into the next program, so it keeps the narrow form and the
	 * caller's own width check refuses it. */
	if ((dwords + chunk - 1u) / chunk > 3u)
		return;
	while (from < dwords) {
		unsigned k = dwords - from > chunk ? chunk : dwords - from;

		w[at++] = XPSB_VTX_COPY_MOV_W0 | (from << 21) | (from << 7);
		w[at++] = XPSB_VTX_COPY_MOV_W1 | ((k - 1u) << 12);
		from += k;
	}
	/* SGX_VTX_COPY_EXTRA=dst,src,n: one more mov of n dwords, pa src to o dst */
	if (XPSB_ENVS("SGX_VTX_COPY_EXTRA") && at + 4u <= 8u) {
		unsigned d = 0, sr = 0, k = 0;

		if (sscanf(XPSB_ENVS("SGX_VTX_COPY_EXTRA"), "%u,%u,%u", &d, &sr,
			   &k) == 3 && k >= 1u && k <= 16u) {
			w[at++] = XPSB_VTX_COPY_MOV_W0 | (d << 21) | (sr << 7);
			w[at++] = XPSB_VTX_COPY_MOV_W1 | ((k - 1u) << 12);
		}
	}
	/* SGX_VTX_COPY_REV: the movs in reverse order */
	if (XPSB_ENVS("SGX_VTX_COPY_REV") && at >= 4u) {
		unsigned i;

		for (i = 0; i < at / 4u; i++) {
			uint32_t a0 = w[2 * i], a1 = w[2 * i + 1];

			w[2 * i] = w[at - 2 - 2 * i];
			w[2 * i + 1] = w[at - 1 - 2 * i];
			w[at - 2 - 2 * i] = a0;
			w[at - 1 - 2 * i] = a1;
		}
	}
	/* SGX_VTX_COPY_NOP=n: padding before the emit, while the slot holds it */
	if (XPSB_ENVS("SGX_VTX_COPY_NOP")) {
		unsigned k = (unsigned)atoi(XPSB_ENVS("SGX_VTX_COPY_NOP"));

		while (k-- && at + 4u <= 8u) {
			w[at++] = 0x00000000u;
			w[at++] = 0xf8000140u;
		}
	}
	w[at++] = XPSB_VTX_COPY_EMIT_W0;
	w[at++] = XPSB_VTX_COPY_EMIT_W1;
}

/* ---- caller-supplied surfaces ---- */

/* The row pitch of a linear (TEXTYPE_STRIDE) surface, in bytes.
 *
 * The descriptor carries no pitch - xpsb_tex_state_mode() writes a width and
 * a height and nothing else - so the unit derives one, and the layout, the
 * upload and the sampler check all have to agree with whatever it derives.
 * The vendor's own figure for this core is ALIGN(width, 32) texels:
 * sgxfeaturedefs.h:189-224 gives SGX535 SGX_FEATURE_TEXTURE_STRIDE_
 * GRANULARITY_32, sgxdefs.h:5015-5044 turns that into EURASIA_TAG_STRIDE_
 * ALIGN0 = ALIGN1 = 32 with THRESHOLD 0, and opengles1/texmgmt.c:1873-1886
 * compares a surface's own stride against exactly that before deciding it
 * needs an explicit one. (The granularity-8 figure in the same header is
 * SGX520's, one block up, and reading it as ours cost a wrong theory once.)
 *
 * The suite says the derived pitch is nevertheless not what a one-byte
 * surface is read at: lumrows gets row 0 of a 2x2 GL_LUMINANCE right and row
 * 1 black, while texquad reads row 1 of a 2x2 four-byte texture correctly at
 * this same rule. So the rule is a parameter until one sweep settles it -
 * SGX_TEX_PITCH_ALIGN sets the texel granularity (32 by default) and
 * SGX_TEX_PITCH_MIN a floor in bytes (none by default). Both are read here,
 * where the layout, the view and both surface checks reach them, so the
 * three cannot disagree. */
unsigned xpsb_linear_stride(uint32_t format, uint32_t width)
{
	unsigned bpp = xpsb_format_bpp(format);
	unsigned align = 32u, min = 0u, n;
	const char *e;

	if (!bpp || !width)
		return 0;
	e = XPSB_ENVS("SGX_TEX_PITCH_ALIGN");
	if (e && *e) {
		unsigned v = (unsigned)strtoul(e, NULL, 0);

		/* A power of two, or the pitch is not a pitch. */
		if (v && !(v & (v - 1u)))
			align = v;
	}
	e = XPSB_ENVS("SGX_TEX_PITCH_MIN");
	if (e && *e)
		min = (unsigned)strtoul(e, NULL, 0);
	n = bpp * ((width + align - 1u) & ~(align - 1u));
	return n < min ? min : n;
}

unsigned xpsb_format_bpp(uint32_t format)
{
	switch (format) {
	case XPSB_FMT_A8:      return 1;
	case XPSB_FMT_AL88:
	case XPSB_FMT_4444:
	case XPSB_FMT_1555:
	case XPSB_FMT_565:
	case XPSB_FMT_YUY2:
	case XPSB_FMT_UYVY:    return 2;
	case XPSB_FMT_8888:
	case XPSB_FMT_BGR8888: return 4;
	case XPSB_FMT_U16:
	case XPSB_FMT_S16:
	case XPSB_FMT_F16:     return 2;
	case XPSB_FMT_U1616:
	case XPSB_FMT_S1616:
	case XPSB_FMT_F1616:
	case XPSB_FMT_F32:     return 4;
	default:               return 0;
	}
}

/* There is no pitch field anywhere in the texture state, so the hardware reads
 * a surface at exactly this stride. A caller whose surface differs has to be
 * refused rather than sampled wrongly. */
static int exact_log2(uint32_t v)
{
	int n = 0;

	if (!v || (v & (v - 1u)))
		return -1;
	while (v > 1u) { v >>= 1; n++; }
	return n;
}

int xpsb_surface_check(const struct xpsb_surface_desc *s)
{
	unsigned bpp = xpsb_format_bpp(s->format);
	int lw, lh;

	/* A block format has no pitch and no texel size; it is described by
	 * its log2 sizes alone, which is the twiddled form. */
	if (s->format == XPSB_FMT_ETC1 && !s->twiddled) {
		errno = EINVAL;
		return -1;
	}
	if ((!bpp && s->format != XPSB_FMT_ETC1) || !s->w || !s->h ||
	    s->w > 4096 || s->h > 4096) {
		errno = EINVAL;
		return -1;
	}
	/* A twiddled surface is addressed by log2 of its dimensions and holds
	 * no pitch at all, so the stride rule below does not apply to it and
	 * a non-power-of-two size has no encoding. */
	if (s->twiddled) {
		lw = exact_log2(s->w);
		lh = exact_log2(s->h);
		if (lw < 0 || lh < 0) {
			errno = EINVAL;
			return -1;
		}
	} else if (s->stride != xpsb_linear_stride(s->format, s->w)) {
		errno = EINVAL;
		return -1;
	}
	/* A volume is a log2 encoding in all three axes - SSIZE is four bits
	 * like USIZE and VSIZE - so it is twiddled or it is nothing. */
	if (s->depth > 1 &&
	    (!s->twiddled || s->depth > 4096 || exact_log2(s->depth) < 0)) {
		errno = EINVAL;
		return -1;
	}
	if (s->nlevels > 1) {
		uint32_t d = s->w > s->h ? s->w : s->h, n = 1;

		if (s->depth > d)
			d = s->depth;

		while (d > 1u) { d >>= 1; n++; }
		if (s->nlevels > n || s->nlevels > 15u) {
			errno = EINVAL;
			return -1;
		}
	}
	if (s->mipfilter > 1 || s->twiddled > 1) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

uint32_t xpsb_twiddle_index(uint32_t x, uint32_t y,
			    uint32_t log2w, uint32_t log2h)
{
	uint32_t n = log2w < log2h ? log2w : log2h;
	uint32_t idx = 0, c;

	for (c = 0; c < n; c++) {
		idx |= ((y >> c) & 1u) << (2u * c);
		idx |= ((x >> c) & 1u) << (2u * c + 1u);
	}
	/* Past the square part only one axis still has bits, and they sit
	 * above the interleaved block in their original order. */
	if (log2w > n)
		idx |= (x >> n) << (2u * n);
	else if (log2h > n)
		idx |= (y >> n) << (2u * n);
	return idx;
}

uint32_t xpsb_twiddle_level_offset(uint32_t w, uint32_t h, uint32_t level)
{
	uint32_t off = 0, i;

	for (i = 0; i < level; i++) {
		off += w * h;
		w = w > 1u ? w >> 1 : 1u;
		h = h > 1u ? h >> 1 : 1u;
	}
	return off;
}

static int twiddle_both(void *tw, void *lin, uint32_t w, uint32_t h,
			uint32_t lin_stride, unsigned bpp, int to_twiddled)
{
	int lw = exact_log2(w), lh = exact_log2(h);
	unsigned char *t8 = tw, *l8 = lin;
	uint32_t x, y;

	if (lw < 0 || lh < 0 || !bpp || !tw || !lin) {
		errno = EINVAL;
		return -1;
	}
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			uint32_t i = xpsb_twiddle_index(x, y,
							(uint32_t)lw,
							(uint32_t)lh);
			unsigned char *a = t8 + (size_t)i * bpp;
			unsigned char *b = l8 + (size_t)y * lin_stride +
					   (size_t)x * bpp;

			if (to_twiddled) memcpy(a, b, bpp);
			else		 memcpy(b, a, bpp);
		}
	}
	return 0;
}

int xpsb_twiddle_level(void *dst, const void *src, uint32_t w, uint32_t h,
		       uint32_t src_stride, unsigned bpp)
{
	return twiddle_both(dst, (void *)(uintptr_t)src, w, h, src_stride,
			    bpp, 1);
}

int xpsb_untwiddle_level(void *dst, const void *src, uint32_t w, uint32_t h,
			 uint32_t dst_stride, unsigned bpp)
{
	return twiddle_both((void *)(uintptr_t)src, dst, w, h, dst_stride,
			    bpp, 0);
}

uint32_t xpsb_twiddle3_index(uint32_t x, uint32_t y, uint32_t z,
			     uint32_t log2w, uint32_t log2h, uint32_t log2d,
			     enum xpsb_twiddle3 order)
{
	uint32_t idx = 0, bit = 0, c;

	if (order == XPSB_TWIDDLE3_SLICES)
		return (z << (log2w + log2h)) |
		       xpsb_twiddle_index(x, y, log2w, log2h);
	/* One bit from each axis that still has one, y then x then z, until
	 * only one axis is left - whose remaining bits are then contiguous,
	 * which is what the 2D rule does with the longer axis. */
	for (c = 0; c < log2w || c < log2h || c < log2d; c++) {
		if (c < log2h)
			idx |= ((y >> c) & 1u) << bit++;
		if (c < log2w)
			idx |= ((x >> c) & 1u) << bit++;
		if (c < log2d)
			idx |= ((z >> c) & 1u) << bit++;
	}
	return idx;
}

uint32_t xpsb_twiddle3_level_offset(uint32_t w, uint32_t h, uint32_t d,
				    uint32_t level)
{
	uint32_t off = 0, i;

	for (i = 0; i < level; i++) {
		off += w * h * d;
		w = w > 1u ? w >> 1 : 1u;
		h = h > 1u ? h >> 1 : 1u;
		d = d > 1u ? d >> 1 : 1u;
	}
	return off;
}

static int twiddle3_both(void *tw, void *lin, uint32_t w, uint32_t h,
			 uint32_t d, uint32_t lin_stride, uint32_t lin_slice,
			 unsigned bpp, enum xpsb_twiddle3 order,
			 int to_twiddled)
{
	int lw = exact_log2(w), lh = exact_log2(h), ld = exact_log2(d);
	unsigned char *t8 = tw, *l8 = lin;
	uint32_t x, y, z;

	if (lw < 0 || lh < 0 || ld < 0 || !bpp || !tw || !lin) {
		errno = EINVAL;
		return -1;
	}
	for (z = 0; z < d; z++)
		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++) {
				uint32_t i = xpsb_twiddle3_index(x, y, z,
						(uint32_t)lw, (uint32_t)lh,
						(uint32_t)ld, order);
				unsigned char *a = t8 + (size_t)i * bpp;
				unsigned char *b = l8 + (size_t)z * lin_slice +
						   (size_t)y * lin_stride +
						   (size_t)x * bpp;

				if (to_twiddled) memcpy(a, b, bpp);
				else		 memcpy(b, a, bpp);
			}
	return 0;
}

int xpsb_twiddle3_level(void *dst, const void *src, uint32_t w, uint32_t h,
			uint32_t d, uint32_t src_stride, uint32_t src_slice,
			unsigned bpp, enum xpsb_twiddle3 order)
{
	return twiddle3_both(dst, (void *)(uintptr_t)src, w, h, d, src_stride,
			     src_slice, bpp, order, 1);
}

int xpsb_untwiddle3_level(void *dst, const void *src, uint32_t w, uint32_t h,
			  uint32_t d, uint32_t dst_stride, uint32_t dst_slice,
			  unsigned bpp, enum xpsb_twiddle3 order)
{
	return twiddle3_both((void *)(uintptr_t)src, dst, w, h, d, dst_stride,
			     dst_slice, bpp, order, 0);
}

/* EURASIA_TAG_BORDERMAP_OFFSET_<n>x<n> (sgxdefs.h:5064-5075, the !SGX545
 * branch) is "offset to first map face, in texels" and runs 56, 64, 80, ...
 * 16432 for 1x1 to 2048x2048. The steps are 8, 16, 32, ... - 8n between the
 * entry for n and the entry for 2n - so the table is one prefix sum: the
 * corner block first (CORNERS_OFFSET 52, padded to 56, sgxdefs.h:5061), then
 * the face for each size in turn, the face for size n occupying 8n texels.
 * 545's table is the same form four texels further along, its corner block
 * being 56 (sgxdefs.h:5080-5096), and it confirms the reading.
 *
 * This is the offset the unit itself uses. Handed an address with a border
 * address mode selected, it fetches at that address plus this many texels -
 * measured on the part at 2x2 (256 bytes), 4x4 (320) and 8x8 (448), the last
 * of them to the byte. So the address in DOUTT2 is the map's base and this is
 * where the texture's own texels begin. */
uint32_t xpsb_border_map_face_offset(uint32_t size)
{
	/* EURASIA_TEXTURESIZE_MAX is 2048 on this core (sgxdefs.h:423) and
	 * the table's last entry is 2048x2048; a larger texture has no
	 * border map at all rather than an extrapolated one. */
	if (!size || size > 2048u || exact_log2(size) < 0)
		return 0;
	return 48u + 8u * size;
}

/* The table's whole extent for that size: everything up to its own face, and
 * that face too, 8n texels further on.
 *
 * This is NOT what a texture puts in front of its texels. Measured 2026-09-03
 * at 2x2, 4x4 and 8x8: the unit fetches at the address it is handed plus
 * xpsb_border_map_face_offset(size), exactly, so level 0 belongs at the face
 * offset and not past the whole extent. The function stays because the extent
 * is what the DDK's table describes and the host suite checks the prefix sum
 * against it; xpsb_border_map_face_offset() is the one the layout uses. */
uint32_t xpsb_border_map_texels(uint32_t size)
{
	uint32_t face = xpsb_border_map_face_offset(size);

	return face ? face + 8u * size : 0u;
}

/* Word 1 agrees with both decodes bit for bit. Word 0 differs: a clamp/nearest
 * 8888 texture is 0x03fe0090 in the captured GL stream and 0x001e0092 in
 * Xpsb.so.
 *
 * That is no longer a mystery. Reversing psb_dri.so identified word 0 bits
 * 26:21 as the LOD bias field, value (code - 31) / 8, named by its own assert
 * string "lodbiasi <= 0x3f" - so 31 is exactly bias 0. The two words decode as
 * bias +0.000 for the capture and bias -3.875, the minimum, for Xpsb. Xpsb
 * gets away with it because its textures are never mipmapped and the LOD
 * clamps to 0 regardless.
 *
 * So the capture's value is the neutral one and stays the default, and the
 * only genuinely unexplained bit between the two is bit 1. Both forms occur in
 * the working frame - heap+0x348 is the capture's, heap+0x4a and heap+0x10032
 * are Xpsb's - so neither is untried on this silicon. */
int xpsb_tex_state_mode(uint32_t *w0, uint32_t *w1,
			const struct xpsb_surface_desc *s, int mode)
{
	/* The first three are Xpsb.so's own Render enum, whose third mode is a
	 * clamp variant whose code 7 gl-re/textures.md section 1.2 records as
	 * never determined. Mirrored repeat is not in that enum at all - it is
	 * code 1, from psb_dri.so's translate_wrap at 0x2d280 - so it gets a
	 * mode of its own rather than borrowing the one nobody decoded. */
	/* The hardware's address-mode codes, indexed by the caller's mode.
	 * Named by the DDK as EURASIA_PDS_DOUTT0_ADDRMODE_*: 0 REPEAT,
	 * 1 FLIP (mirrored repeat), 2 CLAMP (clamp to edge), 3 FLIPCLAMP,
	 * 7 OGLCLAMP - legacy GL_CLAMP, which is what Xpsb.so's clampGL
	 * selects and what this table's third entry has always been. That
	 * entry stays for the callers that use it, but the Gallium driver no
	 * longer selects it: code 7 renders nothing on this part, and no
	 * vendor code chooses it either. See sgx_wrap_of().
	 * Codes 4 to 6 are the border forms - CLAMPBDR 5, CLAMPBDRMEM 6,
	 * REPEATBDRMEM 4 - which nothing in the vendor stack selects; the
	 * two MEM forms need the border map in front of the texels, which
	 * the caller says it laid out with border_map. */
	static const uint32_t addr_code[8] = { 0, 2, 7, 1, 3, 5, 6, 4 };
	/* The filter field is two bits, not one: 0 POINT, 1 LINEAR, 2 ANISO,
	 * 3 ANISOPOINT (EURASIA_PDS_DOUTT0_MINFILTER_*). The ratio in
	 * ANISOCTL is only acted on when the filter itself names ANISO, so
	 * the two have to be set together. */
	static const uint32_t filter_code[4] = { 0, 1, 2, 3 };
	uint32_t base;

	if (mode != XPSB_TEXCTL_CAPTURE && mode != XPSB_TEXCTL_XPSB) {
		errno = EINVAL;
		return -1;
	}
	if (xpsb_surface_check(s)) return -1;
	if (s->umode > 7 || s->vmode > 7 || s->smode > 7 ||
	    s->minfilter > 3 || s->magfilter > 3) {
		errno = EINVAL;
		return -1;
	}
	/* A border-map mode without a map would read whatever precedes the
	 * texels as its border. The map's table is square and log2-sized, so
	 * that is the only shape it is offered on. */
	if (s->umode >= XPSB_WRAP_CLAMP_BORDER_MAP ||
	    s->vmode >= XPSB_WRAP_CLAMP_BORDER_MAP ||
	    s->smode >= XPSB_WRAP_CLAMP_BORDER_MAP) {
		if (!s->border_map || !s->twiddled || s->w != s->h ||
		    !xpsb_border_map_face_offset(s->w)) {
			errno = EINVAL;
			return -1;
		}
	}

	base = mode == XPSB_TEXCTL_XPSB ? 0x001e0002u : 0x03fe0000u;
	*w0 = base
	    | ((addr_code[s->umode] << 6) & 0x000001c0u)
	    | ((addr_code[s->vmode] << 3) & 0x00000038u)
	    | ((filter_code[s->minfilter] << 10) & 0x00000c00u)
	    | ((filter_code[s->magfilter] << 12) & 0x00003000u)
	    | (xpsb_format_bpp(s->format) == 1 ? 0x40000000u : 0u)
	    | (s->chanrep ? 0x40000000u : 0u)
	    | (s->gamma ? 0x08000000u : 0u);
	/* The slice axis, [2:0]. Left at the captured word's zero for a 2D
	 * texture, which is REPEAT and which no 2D sample consults. */
	if (s->depth > 1)
		*w0 = (*w0 & ~0x00000007u) | (addr_code[s->smode] & 7u);
	/* Bits 20:17 are the top level index, and the 0xF both bases carry is
	 * that field saturated - which is how the blob spells "not mipmapped".
	 * A real chain replaces it with its own last level. */
	if (s->nlevels > 1) {
		*w0 = (*w0 & ~0x001e0000u)
		    | (((s->nlevels - 1u) & 0xfu) << 17);
		if (s->mipfilter)
			*w0 |= 0x00000200u;
	}
	/* The LOD adjust, DOUTT0[26:21]. Left alone at the field's zero so the
	 * captured word is reproduced exactly when nothing asks for a bias. */
	if (s->lod_bias && s->lod_bias != XPSB_LOD_BIAS_ZERO)
		*w0 = (*w0 & ~0x07e00000u) | ((s->lod_bias & 0x3fu) << 21);
	/* Anisotropy is two fields, not one: the ratio at DOUTT0[16:14] and an
	 * anisotropic mode in each filter field. The DDK writes both together
	 * and the ratio on its own selects nothing, so this does not offer a
	 * way to set one without the other. Filter code 2 is ANISO - linear
	 * within the footprint - against 3, ANISOPOINT. */
	if (s->aniso) {
		*w0 = (*w0 & ~0x0001c000u) | ((s->aniso & 7u) << 14);
		if (s->minfilter)
			*w0 = (*w0 & ~0x00000c00u) | (2u << 10);
		if (s->magfilter)
			*w0 = (*w0 & ~0x00003000u) | (2u << 12);
	}
	/* And the highest level the unit may sample, which shares the field
	 * the chain's last level went into above: a sampler asking for fewer
	 * levels than the texture carries clamps here rather than by
	 * describing a shorter chain, so the levels stay addressable. */
	if (s->nlevels > 1 && s->max_level_set &&
	    s->max_level < s->nlevels - 1u)
		*w0 = (*w0 & ~0x001e0000u)
		    | ((s->max_level & 0xfu) << 17);
	if (s->twiddled) {
		/* Texture type zero, the twiddled 2D form, unless the caller
		 * names another - a cube is type 2 with the same log2 sizes,
		 * its faces found by the unit from one base address. A volume
		 * is type 1 and carries its depth in the same form at
		 * [15:12]. */
		uint32_t type = s->depth > 1 ? XPSB_TEXTYPE_3D : s->textype;

		*w1 = ((type & 7u) << 29)
		    | ((uint32_t)s->format << 24)
		    | ((uint32_t)exact_log2(s->w) << 16)
		    | ((uint32_t)exact_log2(s->h));
		if (s->depth > 1)
			*w1 |= (uint32_t)exact_log2(s->depth) << 12;
	} else
		*w1 = XPSB_SURF_FMT(s->format)
		    | (((s->w - 1u) << 12) & 0x00fff000u)
		    | ((s->h - 1u) & 0x00000fffu);
	return 0;
}

/* A GL LOD bias as the six-bit field the TAG reads. Clamped rather than
 * refused: GL lets a caller ask for any bias and expects the implementation's
 * own range to apply, which is what MAX_TEXTURE_LOD_BIAS reports. */
uint32_t xpsb_lod_bias_code(float bias)
{
	float steps;

	if (!(bias > XPSB_LOD_BIAS_MIN))	/* also catches NaN */
		return 0u;
	if (bias > XPSB_LOD_BIAS_MAX)
		bias = XPSB_LOD_BIAS_MAX;
	steps = (bias - XPSB_LOD_BIAS_MIN) * 8.0f + 0.5f;
	return (uint32_t)steps & 0x3fu;
}

int xpsb_tex_state(uint32_t *w0, uint32_t *w1,
		   const struct xpsb_surface_desc *s)
{
	return xpsb_tex_state_mode(w0, w1, s, XPSB_TEXCTL_CAPTURE);
}

/* The pixel back end's pack mode for a target, EURASIA_PIXELBE2S0_PACKMODE
 * (sgxdefs.h), in the surface word's [31:28] as the vendor's 2D driver writes
 * it: a one-byte target is MONO8 (8). Without it every target was stored as
 * A8R8G8B8, four bytes a pixel whatever its depth. */
uint32_t xpsb_pbe_packmode(uint32_t fmt)
{
	return fmt == XPSB_FMT_A8 ? 8u : 0u;
}

int xpsb_heap_set_dest(uint32_t *h, const struct xpsb_surface_desc *d)
{
	unsigned bpp = xpsb_format_bpp(d->format);

	if (xpsb_surface_check(d) || !bpp) return -1;
	/* The line stride counts pixels, as the vendor's 2D driver writes it
	 * (stride / bpp). Counted in dwords it was right only for a four-byte
	 * target, which is every target the capture had. */
	heap_dest_fields(h, (int)d->w, (int)d->h, d->stride / bpp, d->format);
	return 0;
}

/* Buffer 3 (MEM_RASTGEOM) holds three geometry records the rasteriser uses for
 * the clear and the present blit. Screen coordinates are 12.4 fixed point
 * biased 0x4000, so 0x48004000 is (128.0, 0.0). Each record is a header, a
 * vertex count, then three (packed_xy, 1.0f) pairs. Only the coordinates
 * depend on render size; the header words are heap offsets. */
#define FIX124(v) ((uint32_t)(((int)((v) * 16.0f)) + 0x4000))
#define XY(x, y)  ((FIX124(x) << 16) | FIX124(y))

static uint32_t f32_bits(float v)
{
	uint32_t u;

	memcpy(&u, &v, sizeof u);
	return u;
}

/* The record's own triangle is the capture's: (0,0), (w,0), (0,h) with (u,v)
 * of (0,0), (1,0), (0,1). Growing it to contain the whole render was tried and
 * measured on the part - a triangle covering the surface four times over
 * changes nothing at all, and collapsing it to a point changes everything - so
 * the object's extent decides nothing here and the capture stands. What moves
 * it is SGX_BG_SCALE below, kept as an instrument rather than a shape. */

/* Records 0 and 1 clear the target; record 2 is the present blit. The two
 * header words are heap addresses, so off0/offc are both the placeholder the
 * record carries and the pre_add of the relocation that overwrites it. */
static const struct { unsigned at, vtx; uint32_t h1, off0, offc, ox, oy; }
rast_rec[3] = {
	{ 0x000, 0x00b, 0x00030000, 0x00100, 0x000c0, 0, 0 },
	{ 0x014, 0x01f, 0x00030001, 0x00160, 0x00120, 0, 0 },
	{ 0x400, 0x40b, 0x00030001, 0x40100, 0x400c0,
	  XPSB_PRESENT_X, XPSB_PRESENT_Y },
};

#define RAST_H0(o) (((XPSB_HEAP_ADDR + (o)) >> 4) & 0x00ffffffu)

/* SGX_BG_SCALE and SGX_BG_OFF move the two background objects' triangle
 * without moving anything else, so a sweep can say whether the region a
 * load-back reaches follows this record at all. SCALE is the leg as a multiple
 * of the surface - 1.0 is the capture, 2.0 the triangle that contains the
 * whole render - and OFF="dx,dy" translates it in pixels. The coordinates
 * follow the positions in both cases, so a picture that moves is the record
 * and a picture that does not is something else.
 *
 * Diagnostic only: unset, the generator behaves exactly as it does below. */
static void rast_user_tri(float fw, float fh, float *sx, float *sy,
			  float *dx, float *dy)
{
	const char *es = XPSB_ENVS("SGX_BG_SCALE"), *eo = XPSB_ENVS("SGX_BG_OFF");

	*dx = *dy = 0.0f;
	if (eo)
		sscanf(eo, "%f,%f", dx, dy);
	if (!es)
		return;
	*sx = (float)strtod(es, NULL) * fw;
	*sy = (float)strtod(es, NULL) * fh;
}

void xpsb_gen_rastgeom_from(uint32_t *b, int w, int h, unsigned first)
{
	unsigned r;

	for (r = first; r < 3; r++) {
		uint32_t *p = b + rast_rec[r].at;
		float ox = (float)rast_rec[r].ox, oy = (float)rast_rec[r].oy;
		float fw = (float)w, fh = (float)h;
		float a = fw, c = fh, dx, dy;

		rast_user_tri(fw, fh, &a, &c, &dx, &dy);
		ox += dx;
		oy += dy;
		p[0] = RAST_H0(rast_rec[r].off0);
		p[1] = rast_rec[r].h1;
		p[2] = 0x0c000000u | RAST_H0(rast_rec[r].offc);
		/* The vertex format word: TSP size 2, one (u,v) pair a vertex
		 * (2 << EURASIA_PARAM_VF_TSP_SIZE_SHIFT, sgxdefs.h:8075). */
		b[rast_rec[r].vtx - 2] = 0x00000002;
		p = b + rast_rec[r].vtx;
		/* Positions and (u,v) at +3..+8 are one affine map - moving
		 * one without the other leaves every pixel sampling a clamped
		 * corner - so the legs and the coordinates scale together. */
		p[0] = XY(ox, oy);         p[1] = 0x3f800000;
		p[2] = XY(ox + a, oy);     p[3] = 0x3f800000;
		p[4] = XY(ox, oy + c);     p[5] = 0x3f800000;
		/* Record 0 samples nothing, so its coordinate slot stays as
		 * the capture left it. All six of the others are written, not
		 * only the two the capture has non-zero, because a translated
		 * triangle has no zero coordinate left. */
		if (r >= 1) {
			uint32_t *t = b + rast_rec[r].at + 3;

			t[0] = f32_bits(dx / fw);       t[1] = f32_bits(dy / fh);
			t[2] = f32_bits((dx + a) / fw); t[3] = f32_bits(dy / fh);
			t[4] = f32_bits(dx / fw);       t[5] = f32_bits((dy + c) / fh);
		}
	}
}

/* The three records as the hardware will read them, decoded. Called at submit
 * with the mapped buffer, so what it prints is what reached memory and not
 * what the generator meant to write - which is the difference between "the
 * region does not follow the record" and "the record never arrived". */
void xpsb_rastgeom_dump(FILE *f, const uint32_t *b)
{
	static const char *name[3] = { "clear", "loadback", "present" };
	unsigned r, i;

	if (!f || !b)
		return;
	for (r = 0; r < 3; r++) {
		const uint32_t *p = b + rast_rec[r].at;
		const uint32_t *v = b + rast_rec[r].vtx;

		fprintf(f, "sgx: rastgeom %u (%s) hdr %08x %08x %08x vf %08x\n",
			r, name[r], p[0], p[1], p[2], b[rast_rec[r].vtx - 2]);
		for (i = 0; i < 3; i++) {
			float u, uv;
			uint32_t xy = v[i * 2];

			memcpy(&u, p + 3 + i * 2, sizeof u);
			memcpy(&uv, p + 4 + i * 2, sizeof uv);
			fprintf(f, "sgx:   v%u xy %08x = (%.2f,%.2f) z %08x "
				"uv (%.4f,%.4f)\n", i, xy,
				((double)(int)((xy >> 16) & 0xffffu) - 0x4000) / 16.0,
				((double)(int)(xy & 0xffffu) - 0x4000) / 16.0,
				v[i * 2 + 1], (double)u, (double)uv);
		}
	}
}

void xpsb_rastgeom_clear_none(uint32_t *b)
{
	unsigned r;

	for (r = 0; r < 2; r++) {
		uint32_t *p = b + rast_rec[r].vtx;
		uint32_t at = XY(0.0f, 0.0f);

		p[0] = at; p[2] = at; p[4] = at;
	}
}

void xpsb_gen_rastgeom(uint32_t *b, int w, int h)
{
	xpsb_gen_rastgeom_from(b, w, h, 0);
}

/* Buffer 5 opens with the draw-record array: four records describing the
 * draws in the frame. The first three are 7 dwords (stride 0x1C); the last is
 * a 4-dword terminator whose word 2 is 0xc0000000.
 *
 *   +0x00  0x?2001xxx  record header, low 12 bits a heap offset
 *   +0x04  0x0c02a2NN  NN counts down 3,2,4,1 across the records
 *   +0x08  draw command: 0x81400000 | index_count
 *   +0x0c  index-buffer address (relocated)
 *   +0x14  primitive-descriptor address
 *   +0x18  0x02000103 / 0x06000303  draw kind
 *
 * Record 2 is the user geometry: the caller overwrites its draw command with
 * the live index count and the kernel relocates its index pointer, which is
 * why XPSB_DRAW_CMD_OFF is 0x40 - word 2 of the third record.
 *
 * Words 0, 3 and 5 are the three relocated dwords, so their heap offsets live
 * in the descriptor and feed both the placeholder here and the pre_add of the
 * matching relocation. Descriptor 3 is the terminator. */
const struct xpsb_draw_desc xpsb_draw_descs[4] = {
	{ 0x40000000, 0x0300, 3, 0x01fc, 0x0220, 0x02000103, 6 },
	{ 0x40000000, 0x44e0, 2, 0x4464, 0x4480, 0x02000103, 6 },
	{ 0x40000000, 0x4560, 4, 0x03e4, 0x03a0, 0x06000303, 6 },
	{ 0x60000000, 0x0180, 1, 0,      0,      0,          0 },
};

static void put_draw_record(uint32_t *p, const struct xpsb_draw_desc *d,
			    int terminator)
{
	p[0] = d->hdr_bg | (((XPSB_HEAP_ADDR + d->state) >> 4) & 0x0fffffffu);
	p[1] = 0x0c02a200u | d->seq;
	if (terminator) {
		p[2] = 0xc0000000u;
		p[3] = 0;
		return;
	}
	p[2] = XPSB_DRAW_CMD_TAG | d->nidx;
	p[3] = XPSB_HEAP_ADDR + d->idx;
	p[4] = 0;
	p[5] = ((XPSB_HEAP_ADDR + d->prim) >> 4) & 0x0fffffffu;
	p[6] = d->kind;
}

unsigned xpsb_gen_draw_records_from(uint32_t *b, unsigned first)
{
	unsigned r, n = 0;

	if (first > XPSB_USER_DRAW) return 0;
	for (r = first; r < XPSB_NUM_DRAW; r++)
		put_draw_record(b + n++ * XPSB_DRAW_STRIDE,
				&xpsb_draw_descs[r], 0);
	put_draw_record(b + n * XPSB_DRAW_STRIDE, &xpsb_draw_descs[3], 1);
	return n + 1;
}

unsigned xpsb_gen_draw_records_n(uint32_t *b, unsigned first, unsigned ntex)
{
	unsigned n = xpsb_gen_draw_records_from(b, first);

	if (!n || ntex < 1 || ntex > XPSB_NTEX_MAX) return 0;
	b[(XPSB_USER_DRAW - first) * XPSB_DRAW_STRIDE + 6] =
		XPSB_DRAW_KIND((xpsb_vtx_stride(ntex) + 3) / 4);
	return n;
}

void xpsb_gen_draw_records(uint32_t *b)
{
	xpsb_gen_draw_records_from(b, 0);
}

unsigned xpsb_draw_cmd_off(unsigned first)
{
	return (XPSB_USER_DRAW - first) * XPSB_DRAW_STRIDE * 4 + 8;
}

/* The vertex record is 11 floats: position, colour, texture coordinate. z, w
 * and q are the constants drmquad.c feeds for a screen-space quad. Corners run
 * (x0,y0) (x1,y0) (x1,y1) (x0,y1), which is drmquad.c:749-750's winding, and
 * the indices triangulate it the way the driver does. */
unsigned xpsb_vtx_stride(unsigned ntex)
{
	return 8 + 3 * ntex;
}

unsigned xpsb_gen_quad_n(float *vtx, uint16_t *idx, const struct xpsb_quad *q,
			 unsigned ntex, unsigned *nvtx)
{
	static const uint16_t tri[6] = { 0, 1, 3, 1, 2, 3 };
	const float x[4] = { q->x0, q->x1, q->x1, q->x0 };
	const float y[4] = { q->y0, q->y0, q->y1, q->y1 };
	const float u[4] = { q->u0, q->u1, q->u1, q->u0 };
	const float v[4] = { q->v0, q->v0, q->v1, q->v1 };
	const float m[4] = { q->m0, q->m1, q->m1, q->m0 };
	const float n[4] = { q->n0, q->n0, q->n1, q->n1 };
	unsigned stride = xpsb_vtx_stride(ntex), k;

	if (ntex < 1 || ntex > XPSB_NTEX_MAX) return 0;
	for (k = 0; k < 4; k++) {
		float *o = vtx + (size_t)k * stride;
		o[0] = x[k]; o[1] = y[k]; o[2] = 0.5f; o[3] = 1.0f;
		o[4] = q->r; o[5] = q->g; o[6] = q->b; o[7] = q->a;
		o[8] = u[k]; o[9] = v[k]; o[10] = 1.0f;
		if (ntex > 1) {
			o[11] = m[k]; o[12] = n[k]; o[13] = 1.0f;
		}
	}
	if (idx) memcpy(idx, tri, sizeof tri);
	if (nvtx) *nvtx = 4;
	return 6;
}

unsigned xpsb_gen_quad(float *vtx, uint16_t *idx, const struct xpsb_quad *q,
		       unsigned *nvtx)
{
	return xpsb_gen_quad_n(vtx, idx, q, 1, nvtx);
}

/* Sixteen USSE programs in 32-byte slots, carried from test/drmcube.c as the
 * 64-bit instruction words they are there. Only two are parameterised: the
 * clear colour's 21-bit immediate, and the fragment slot, which the composite
 * path overwrites. */
/* The clear colour is a full 32-bit immediate in the clear program, spread
 * across three fields: bits 20:0 in the low word, 25:21 at w1[8:4] and 31:26
 * at w1[17:12]. */
void xpsb_usse_set_clear(uint32_t *u, uint32_t clear)
{
	uint32_t *w = u + 0x0040 / 4;

	w[1] = (w[1] & ~0x0003f1f0u) | ((clear >> 21) & 0x1fu) << 4 |
	       ((clear >> 26) & 0x3fu) << 12;
	w[0] = clear & 0x001fffffu;
}

unsigned xpsb_gen_usse(uint32_t *u, uint32_t clear)
{
	static const struct { unsigned off; uint64_t insn[4]; }
	slots[XPSB_USSE_NSLOT] = {
		{ 0x0000, { 0xfb20000484208180ull, 0xfb24004481200080ull } },
		{ 0x0020, { 0xf834800000000000ull } },
		{ 0x0040, { 0xfca7f18100000000ull } },	/* clear colour, below */
		{ 0x0060, { 0x28851001a0000000ull } },
		{ 0x0080, { 0x28a11001a0000000ull, 0xfb274000a0200100ull } },
		{ 0x00a0, { 0x28a13001a0000000ull, 0xfb275000a0200000ull } },
		{ 0x00c0, { 0xfca7f1810000ff00ull } },
		{ 0x00e0, { 0x28a1a001a0000000ull, 0xfb274000a0200580ull } },
		{ 0x0100, { 0x81840005a0000080ull } },	/* fragment */
		{ 0x0140, { 0x28a1a001a0000000ull, 0xfb275000a0200000ull } },
		{ 0x0160, { 0x28a13001a0000000ull, 0xfb275000a0200000ull } },
		{ 0x0180, { 0x28a15001a0000000ull, 0xfb274000a0200300ull } },
		{ 0x01a0, { 0x28a1e001a0000000ull, 0xfb274000a0200780ull } },
		{ 0x2000, { 0xfb20000484208180ull, 0xfb24004481200080ull } },
		{ 0x2020, { 0xf834800000000000ull } },
		{ 0x2040, { 0x28851001a0000000ull } },
	};
	unsigned k, j;

	memset(u, 0, XPSB_USSE_DW * 4);
	for (k = 1; k <= XPSB_USSE_STATE_MAX; k++)
		xpsb_usse_state_copy(u + xpsb_usse_state_copy_off(k) / 4, k);
	for (k = 1; k <= XPSB_USSE_VTXCOPY_MAX; k++)
		xpsb_usse_vtx_copy(u + xpsb_usse_vtx_copy_off(k) / 4, k);
	for (k = 0; k < XPSB_USSE_NSLOT; k++) {
		uint32_t *w = u + slots[k].off / 4;
		uint64_t i0 = slots[k].insn[0];

		/* All 32 bits of the clear colour; only bits 20:0 used to be
		 * written, which dropped the alpha's top three bits. */
		w[0] = (uint32_t)i0;
		w[1] = (uint32_t)(i0 >> 32);
		if (slots[k].off == 0x0040)
			xpsb_usse_set_clear(u, clear);
		for (j = 1; j < 4; j++) {
			w[j * 2]     = (uint32_t)slots[k].insn[j];
			w[j * 2 + 1] = (uint32_t)(slots[k].insn[j] >> 32);
		}
	}
	return XPSB_USSE_DW;
}

/* The end-of-tile emitpix2's state immediate, (srcsel << 6) | 0x204, spread
 * over both instruction words as the vendor's 2D driver writes it: srcsel is
 * the byte of the pixel a one-byte pack mode stores, 1 for a 16-bit one. */
void xpsb_usse_set_emit(uint32_t *u, unsigned srcsel)
{
	static const unsigned at[2] = { 0x0000, 0x2000 };
	uint32_t v = (srcsel & 7u) << 6 | 0x204u;
	unsigned k;

	for (k = 0; k < 2; k++) {
		uint32_t *w = u + at[k] / 4;

		w[2] = 0x80200080u | ((v << 22) & 0x0fc00000u);
		w[3] = 0xfb240004u | ((v << 10) & 0x00c00000u) |
		       ((v >> 3) & 0x000001f8u);
	}
}

unsigned xpsb_usse_video(uint32_t *u, uint32_t fourcc)
{
	const uint32_t *prog;
	unsigned n = 0;

	prog = xpsb_vidshader(fourcc, &n);
	if (!prog || n > XPSB_USSE_VID_SLOT)
		return 0;
	memset(u + XPSB_USSE_VID_OFF / 4, 0, XPSB_USSE_VID_SLOT * 4);
	memcpy(u + XPSB_USSE_VID_OFF / 4, prog, n * 4);
	return n;
}

/* Instructions 0, 1 and 2 of the packed program are the only PCKUNPCKs in it,
 * at dwords 0, 2 and 4; their high words are untouched. Checked against
 * tools/isa-usse/usse-dis, which reads 0xa0400082 as pa1 and reports no other
 * field changed. */
int xpsb_usse_video_pa(uint32_t *u, uint32_t fourcc, unsigned pa)
{
	uint32_t *w = u + XPSB_USSE_VID_OFF / 4;
	unsigned i;

	if (xpsb_vidshader_offset(fourcc) != XPSB_USSE_OFF_PACKED ||
	    pa > (XPSB_PCK_SRC1_MASK >> XPSB_PCK_SRC1_SHIFT)) {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; i < 3; i++)
		w[2 * i] = (w[2 * i] & ~XPSB_PCK_SRC1_MASK) |
			   (pa << XPSB_PCK_SRC1_SHIFT);
	return 0;
}

void xpsb_heap_set_video(uint32_t *h, const float *conv)
{
	h[XPSB_HEAP_USE_TEMPS] = conv ? XPSB_VID_TEMPS : 0;
	if (conv)
		memcpy(h + XPSB_VID_CONST_DW, conv,
		       XPSB_VID_CONST_N * sizeof *conv);
	else
		memset(h + XPSB_VID_CONST_DW, 0,
		       XPSB_VID_CONST_N * sizeof *conv);
}

/* offset / 16 in bits [18:8] is read off the captured word, 0x00181025 for the
 * program at 0x100: derived, but the relocation's 0x0007ff00 mask replaces the
 * whole field before the stream is read. */
void xpsb_heap_set_frag_use(uint32_t *h, uint32_t off)
{
	uint32_t o = off ? off : XPSB_USSE_FRAG_OFF;

	h[XPSB_PRI_PDS_DW] = (h[XPSB_PRI_PDS_DW] & ~0x0007ff00u) |
			     (((o >> 4) << 8) & 0x0007ff00u);
}

/* Both constant routes into the secondary attribute bank are the same PDS
 * program shape, so the video path's emitter builds the composite scalar too:
 * one constant is its n == 1 case, eleven its DMA case. */
unsigned xpsb_gen_sec_pds(uint32_t *out, const float *consts, unsigned n,
			  uint32_t const_addr, unsigned *dsize)
{
	struct xpsb_vidshader_sa_pds pds;

	if (!n || xpsb_vidshader_emit_sa_pds(&pds, consts, n, const_addr))
		return 0;
	memcpy(out, pds.prog, pds.n_prog * 4);
	if (dsize)
		*dsize = pds.data_dwords;
	return pds.n_prog;
}

void xpsb_heap_set_sec_pds(uint32_t *h, uint32_t off, unsigned dsize,
			   unsigned nattr)
{
	uint32_t at = off ? off : XPSB_SEC_PDS_NULL;
	/* Blocks of 128 bytes, and nattr counts registers. */
	uint32_t blocks = (nattr * 4u + 0x7fu) >> 7;

	uint32_t *ctl = h + xpsb_heap_pds_dw(h, XPSB_PDS_W_CTL);

	h[xpsb_heap_pds_dw(h, XPSB_PDS_W_SEC)] =
		(((XPSB_HEAP_ADDR + at) >> 4) & 0x00ffffffu) |
		((uint32_t)dsize << 24);
	*ctl = (*ctl & ~XPSB_SA_BLOCK_MASK) | ((blocks << 18) & XPSB_SA_BLOCK_MASK);
}

void xpsb_usse_default_frag(uint32_t *slot)
{
	memset(slot, 0, XPSB_USSE_SLOT_DW * 4);
	slot[0] = XPSB_FRAG_DEFAULT_LO;
	slot[1] = XPSB_FRAG_DEFAULT_HI;
}

/* The composite shader is two SOP2 instructions, low word first, in the same
 * 32-byte slot the captured single-instruction program occupies. */
int xpsb_usse_composite(uint32_t *slot, int op,
			const struct xpsb_shader_flags *fl)
{
	uint32_t w[4];

	if (!fl || xpsb_composite_shader(op, fl, w)) {
		errno = EINVAL;
		return -1;
	}
	memset(slot, 0, XPSB_USSE_SLOT_DW * 4);
	memcpy(slot, w, sizeof w);
	return 0;
}

/* ---- relocation emitters ----
 *
 * The 77 TA records are not a repeating pattern: most of them address heap
 * state blocks whose contents are captured constants, and those are carried
 * verbatim in the order they appear. Only three classes vary, and each is
 * derived from the same descriptor as the dword it patches:
 *
 *   RC_DRAW   three records per draw block, at dwords 7r+0, +3 and +5
 *   RC_CLEAR  two records per clearing rastgeom record
 *   RC_TEX    one record per texture unit, at heap dword 0xda + 2u
 *   RC_PRI    the primary PDS binding, whose background is that program's
 *             data-segment size and so follows the texture unit count
 *   RC_FRAG   the user draw's fragment USE task, whose pre_add is the byte
 *             offset of the program in buffer 2 and whose arg0 is its size
 *
 * arg0 is the size psb_grab_use_base() reserves in the USE window. All thirteen
 * captured USE relocations carry eight bytes per instruction of the program
 * they name - 0x8 for the one-instruction slots, 0x10 for the two-instruction
 * ones - so it is the program size in bytes.
 *
 * RC_DEST and RC_TEX also carry the caller's surface offset as pre_add, which
 * is the only reason a caller-supplied surface touches this table at all. */
#define RC_BASE  0
#define RC_SKIP  1	/* generated together with the preceding RC_DRAW */
#define RC_DEST  2
#define RC_CLEAR 3
#define RC_DRAW  4
#define RC_TERM  5
#define RC_TEX   6
#define RC_SEC   7	/* the pixel binding's secondary PDS program */
#define RC_PRI   8	/* the pixel binding's primary PDS program */
#define RC_FRAG  9	/* the user draw's fragment USE task, three records */
/* The ISP background object, raster register 0x4c4: which rastgeom record
 * paints a tile the tiler did not bin. Record 0 clears it; record 1 loads it
 * back from the colour buffer, which is what a frame drawing over an existing
 * picture needs. */
#define RC_BG    10
/* The state block's descriptor names the block by address, and the block
 * moves once it outgrows its home - see xpsb_heap_state_base(). */
#define RC_STATE 11
/* Its DOUTU, three records: the copy program follows the block's size. */
#define RC_STATE_USE 12

static const struct { unsigned at, cls, arg; } ta_reloc_class[] = {
	{  0, RC_DEST,  0 },
	{ 11, RC_CLEAR, 0 }, { 12, RC_CLEAR, 0 },
	{ 16, RC_DEST,  0 },
	{ 17, RC_CLEAR, 1 }, { 18, RC_CLEAR, 1 },
	{ 29, RC_BG,    0 },
	{ 45, RC_DRAW,  0 }, { 46, RC_SKIP, 0 }, { 47, RC_SKIP, 0 },
	{ 48, RC_TEX,   0 },
	{ 49, RC_FRAG,  0 }, { 50, RC_FRAG, 0 }, { 51, RC_FRAG, 0 },
	{ 64, RC_DRAW,  1 }, { 65, RC_SKIP, 0 }, { 66, RC_SKIP, 0 },
	{ 67, RC_SEC,   0 }, { 68, RC_PRI, 0 },
	{ 69, RC_STATE, 0 },
	{ 70, RC_STATE_USE, 0 }, { 71, RC_STATE_USE, 0 }, { 72, RC_STATE_USE, 0 },
	{ 73, RC_DRAW,  2 }, { 74, RC_SKIP, 0 }, { 75, RC_SKIP, 0 },
	{ 76, RC_TERM,  0 },
};

static unsigned reloc_class(unsigned at, unsigned *arg)
{
	unsigned i;

	for (i = 0; i < sizeof ta_reloc_class / sizeof ta_reloc_class[0]; i++)
		if (ta_reloc_class[i].at == at) {
			*arg = ta_reloc_class[i].arg;
			return ta_reloc_class[i].cls;
		}
	return RC_BASE;
}

static void put_draw_relocs(struct xpsb_reloc *o, unsigned slot,
			    const struct xpsb_draw_desc *d, int terminator)
{
	unsigned w = slot * XPSB_DRAW_STRIDE;

	memset(o, 0, (terminator ? 1 : 3) * sizeof o[0]);
	o[0].reloc_op = XPSB_RELOC_OP_OFFSET;
	o[0].where = w;
	o[0].buffer = XPSB_BUF_HEAP;
	o[0].mask = 0x0fffffff;
	o[0].shift = 0x40000;
	o[0].pre_add = d->state;
	o[0].background = d->hdr_bg;
	o[0].dst_buffer = XPSB_BUF_VTX;
	if (terminator) return;

	o[1].reloc_op = XPSB_RELOC_OP_OFFSET;
	o[1].where = w + 3;
	o[1].buffer = XPSB_BUF_HEAP;
	o[1].mask = 0xffffffff;
	o[1].pre_add = d->idx;
	o[1].dst_buffer = XPSB_BUF_VTX;

	o[2].reloc_op = XPSB_RELOC_OP_OFFSET;
	o[2].where = w + 5;
	o[2].buffer = XPSB_BUF_HEAP;
	o[2].mask = 0x0fffffff;
	o[2].shift = 0x40000;
	o[2].pre_add = d->prim;
	o[2].dst_buffer = XPSB_BUF_VTX;
}

unsigned xpsb_gen_ta_relocs(struct xpsb_reloc *out,
			    const struct xpsb_reloc_cfg *c)
{
	unsigned i, n = 0, cls, arg;

	/* Two clears or none: dropping only one leaves a rastgeom record with
	 * no draw. Past two texture units the descriptor array spills past the
	 * address list and the attribute DMA splits, which adds a relocation
	 * this emitter does not produce. */
	if (c->first_draw != 0 && c->first_draw != XPSB_USER_DRAW) return 0;
	if (c->ntex < 1 || c->ntex > XPSB_NTEX_MAX) return 0;

	for (i = 0; i < XPSB_NUM_TA_RELOCS; i++) {
		cls = reloc_class(i, &arg);
		switch (cls) {
		case RC_SKIP:
			break;
		case RC_CLEAR:
			if (c->first_draw) break;
			out[n++] = xpsb_ta_relocs[i];
			break;
		case RC_DEST:
			out[n] = xpsb_ta_relocs[i];
			out[n++].pre_add = c->dest_offset;
			break;
		case RC_DRAW:
			if (arg < c->first_draw) break;
			put_draw_relocs(out + n, arg - c->first_draw,
					&xpsb_draw_descs[arg], 0);
			n += 3;
			break;
		case RC_TERM:
			put_draw_relocs(out + n, XPSB_NUM_DRAW - c->first_draw,
					&xpsb_draw_descs[3], 1);
			n += 1;
			break;
		case RC_SEC:
			out[n] = xpsb_ta_relocs[i];
			if (c->pds_dw)
				out[n].where = c->pds_dw + XPSB_PDS_W_SEC;
			if (c->sec_pds_off) {
				out[n].pre_add = c->sec_pds_off;
				out[n].background =
					(uint32_t)c->sec_pds_dwords << 24;
			}
			n++;
			/* The DOUTD source is data dword 0 of that program, and
			 * it is a heap address: the same whole-dword form as the
			 * captured DMA descriptors at heap+0x60, +0x88 and
			 * +0xc0, each of which carries one of these. */
			if (c->sec_const_off) {
				memset(&out[n], 0, sizeof out[n]);
				out[n].reloc_op = XPSB_RELOC_OP_OFFSET;
				out[n].where = c->sec_pds_off / 4;
				out[n].buffer = XPSB_BUF_HEAP;
				out[n].mask = 0xffffffff;
				out[n].pre_add = c->sec_const_off;
				out[n].dst_buffer = XPSB_BUF_HEAP;
				n++;
			}
			break;
		case RC_FRAG:
			out[n] = xpsb_ta_relocs[i];
			/* The DOUTU words are the primary program's own data
			 * dword 0, so they follow it when it moves. */
			if (c->pri_pds_off)
				out[n].where += c->pri_pds_off / 4 -
						XPSB_PRI_PDS_DW;
			if (c->frag_use_off) {
				out[n].pre_add = c->frag_use_off;
				out[n].arg0 = c->frag_use_size;
			}
			n++;
			break;
		case RC_BG:
			out[n] = xpsb_ta_relocs[i];
			if (c->bg_load)
				out[n].pre_add = 0x50;
			n++;
			break;
		case RC_STATE:
			out[n] = xpsb_ta_relocs[i];
			if (c->state_off)
				out[n].pre_add = c->state_off;
			n++;
			break;
		case RC_STATE_USE:
			out[n] = xpsb_ta_relocs[i];
			if (c->state_use_off) {
				out[n].pre_add = c->state_use_off;
				out[n].arg0 = c->state_use_size;
			}
			n++;
			break;
		case RC_PRI:
			out[n] = xpsb_ta_relocs[i];
			if (c->pds_dw)
				out[n].where = c->pds_dw + XPSB_PDS_W_PRI;
			if (c->pri_pds_off)
				out[n].pre_add = c->pri_pds_off;
			/* The issue list's own count when it built the
			 * program: sizing three issues through the plain
			 * generator returns zero, which declares an empty
			 * program over a real one. */
			out[n++].background =
				(c->pri_pds_dwords ? c->pri_pds_dwords :
				 pri_pds_dwords(c->ntex)) << 24;
			break;
		case RC_TEX: {
			/* One per address slot the primary program carries,
			 * not one per bound unit: a slot no unit patches keeps
			 * its placeholder, which is mapped nowhere, and the
			 * render faults on it with the cache as the requestor.
			 * Those slots take unit 0's buffer - it is always
			 * bound and nothing reads the texel. */
			unsigned u, ns = c->ntexslot > c->ntex ?
					 c->ntexslot : c->ntex;

			if (ns > XPSB_MAX_TEX)
				ns = XPSB_MAX_TEX;
			for (u = 0; u < ns; u++) {
				/* The unit this texture issue samples, which
				 * is not the issue's own ordinal when the
				 * program skips a unit */
				unsigned un = c->tex_unit_set ? c->tex_unit[u] : u;
				unsigned b = un < c->ntex ? un : 0;
				unsigned at = c->nissue ? c->tex_issue[u] : u;

				out[n] = xpsb_ta_relocs[i];
				out[n].where = xpsb_texaddr_dw_at(
					c->pri_pds_off ? c->pri_pds_off :
							 XPSB_PRI_PDS_OFF, at);
				out[n].buffer = XPSB_BUF_TEX + b;
				out[n++].pre_add = un < c->ntex ?
						   c->tex_offset[un] : 0;
			}
			break;
		}
		default:
			out[n++] = xpsb_ta_relocs[i];
			break;
		}
	}
	return n;
}

/* The raster pass has no draw records: it blits the render target, which is at
 * validate position 3 there, so only that one record follows the caller's
 * destination offset. */
unsigned xpsb_gen_raster_relocs(struct xpsb_reloc *out,
				const struct xpsb_reloc_cfg *c)
{
	unsigned i;

	for (i = 0; i < XPSB_NUM_RAS_RELOCS; i++) {
		out[i] = xpsb_raster_relocs[i];
		if (out[i].reloc_op == XPSB_RELOC_OP_OFFSET &&
		    out[i].where == 0x01003a && out[i].buffer == 3)
			out[i].pre_add = c->dest_offset;
		/* The render pass's background object is not here: this is
		 * the present blit, whose own background object is record 2.
		 * Retargeting it would blit at (0,0) through the wrong scene
		 * block. The render pass is patched through RC_BG above. */
	}
	return XPSB_NUM_RAS_RELOCS;
}

/* SGX register/value pair streams. psb_memcpy_check() copies size>>3 pairs, so
 * the stream is (reg,value) dwords; the kernel validates reg < 0x1000 against a
 * deny-list. None of the TA values are relocated - they are literals. The only
 * relocated value in either stream is raster reg 0x4c4, patched by the kernel.
 * Values a relocation patches are written as captured constants. */
unsigned xpsb_gen_ta_stream(uint32_t *p)
{
	static const uint32_t s[] = {
		0x0204, 0x00000000,  0x0218, 0x00400000,
		0x023c, 0x00000082,  0x0240, 0x358637bd,
		0x0244, 0x358637bd,  0x0250, 0x00000088,
		0x0238, 0x40002000,			/* relocated: src buffer 5 */
	};
	memcpy(p, s, sizeof s);
	return sizeof s / 4;			/* dwords */
}

unsigned xpsb_gen_ta_raster_stream(uint32_t *p, int w, int h)
{
	uint32_t s[] = {
		0x0400, 0x00ffff80,  0x0404, 0x00000000,
		0x040c, 0x00000000,  0x0410, 0x00000000,	/* tile counts, below */
		0x0414, 0x00000100,  0x0418, 0x00000001,
		0x041c, 0x0da24260,  0x0420, 0x00000000,
		0x0424, 0x0000fbf4,  0x042c, 0x00000000,
		0x0480, 0x00450000,  0x0cb0, 0x80000000,	/* width, below */
		0x0484, 0x004da000,  0x0488, 0x004da000,	/* relocated: buffer 6 */
		0x048c, 0x004da000,  0x0490, 0x004da000,
		0x0494, 0x000000ff,  0x04c4, 0x02008000,	/* relocated: buffer 3 */
		0x04bc, 0x00000200,  0x04b8, 0x3f800000,
		0x04c8, 0x00000088,  0x04dc, 0x00000000,
		0x0800, 0x00000000,  0x0a5c, 0x20010020,	/* relocated: buffer 0 */
		0x0a60, 0x00000004,  0x0a64, 0x00004fff,
	};
	/* The last tile, not how many there are. 0x0410 is
	 * EUR_CR_ISP_RENDBOX2 (sgx535defs.h:1189-1194) and the vendor writes
	 * it as ceil(x1 / 16) - 1 - "round down for left and top, round up for
	 * bottom and right", SGXTQ_SetupTransferRenderBox
	 * (sgxtransfer_utils.c:3259-3273). The present chunk below already
	 * writes an inclusive last tile from a capture, and the captured
	 * ta-raster values are the same arithmetic: 100 gave 6, 200 gave 12,
	 * 33 gave 2.
	 *
	 * It was a count here, which renders one tile column and one tile row
	 * past the surface. On a whole-surface render the extent clip at heap
	 * dword 0x003 discards them and they cost only work; move the surface
	 * address to a damage rectangle's origin and they land in the picture.
	 * The heap's tile shadow at 0x05a is a count and is not this. */
	s[7] = ((uint32_t)XPSB_LAST_TILE(w) << 16) |
	       (uint32_t)XPSB_LAST_TILE(h);
	/* 0x480 is the ISP's Z load/store control - see
	 * xpsb_ta_raster_set_z_load() for the decode. [17:16] is the load
	 * format and [19:18] the store format, both 1 (I24ZI8S) here; [15:8]
	 * is the extent in sixteen-pixel tiles, one less than the width in
	 * them; the 0xd0 low byte enables and forces the depth and stencil
	 * store, and bit 22 comes from the vendor's scene terminate. */
	s[21] = 0x004500d0u | ((((uint32_t)w + 15u) / 16u - 1u) & 0xffu) << 8;
	/* SGX_RASTER_SET=reg:val[,reg:val] overrides a register of this stream
	 * in place, to sweep for the one that makes a pass load the depth it
	 * stored rather than start from the background at 0x4b8. */
	{
		const char *e = XPSB_ENVS("SGX_RASTER_SET");

		while (e && *e) {
			unsigned long reg = strtoul(e, (char **)&e, 0);
			unsigned long val;
			unsigned i;

			if (*e != ':')
				break;
			val = strtoul(e + 1, (char **)&e, 0);
			for (i = 0; i + 1 < sizeof s / 4; i += 2)
				if (s[i] == (uint32_t)reg)
					s[i + 1] = (uint32_t)val;
			if (*e == ',')
				e++;
		}
	}
	memcpy(p, s, sizeof s);
	return sizeof s / 4;
}

/* Multisampling. The field map and the provenance of every value are in
 * xpsb_frame.h; this is the arithmetic.
 *
 * One nibble an axis, in sixteenths of a pixel, four samples a word. */
static uint32_t msaa_word(const unsigned char *xy)
{
	uint32_t v = 0;
	unsigned i;

	for (i = 0; i < 4; i++)
		v |= ((uint32_t)(xy[i * 2] & 0xfu) << (i * 8)) |
		     ((uint32_t)(xy[i * 2 + 1] & 0xfu) << (i * 8 + 4));
	return v;
}

unsigned xpsb_msaa_axis(unsigned samples)
{
	switch (samples) {
	case XPSB_MSAA_1X:	return 1;
	case XPSB_MSAA_4X:	return 2;
	default:		return 0;
	}
}

uint32_t xpsb_msaa_positions(unsigned samples)
{
	/* The pixel centre, which is what OpenGL mode asks for at one sample;
	 * the other three nibbles are unread with a single sample and the
	 * vendor leaves them zero. */
	static const unsigned char one[8] = { 8, 8, 0, 0, 0, 0, 0, 0 };
	/* The rotated grid the vendor programs at 2x2. */
	static const unsigned char four[8] = { 6, 2, 14, 6, 2, 10, 10, 14 };

	switch (samples) {
	case XPSB_MSAA_1X:	return msaa_word(one);
	case XPSB_MSAA_4X:	return msaa_word(four);
	default:		return 0;
	}
}

int xpsb_ta_set_msaa(uint32_t *p, unsigned n, unsigned samples)
{
	unsigned axis = xpsb_msaa_axis(samples);
	uint32_t pos = xpsb_msaa_positions(samples);
	unsigned i;

	if (!p || !axis)
		return -1;
	for (i = 0; i + 1 < n; i += 2) {
		if (p[i] == 0x0204)
			p[i + 1] = (p[i + 1] & 0x3fffffffu) |
				   (axis > 1 ? 0xc0000000u : 0u);
		else if (p[i] == 0x0250)
			p[i + 1] = pos;
	}
	return 0;
}

int xpsb_ta_raster_set_msaa(uint32_t *p, unsigned n, int w, int h,
			    unsigned samples)
{
	unsigned axis = xpsb_msaa_axis(samples);
	uint32_t pos = xpsb_msaa_positions(samples);
	/* Absolute, from the geometry, not scaled from what is in the stream:
	 * a setter that multiplied in place could not be applied twice and
	 * could not go back to one sample. RENDBOX2 takes the last tile
	 * inclusive, so the sample-tile count carries the same less one. */
	uint32_t tx = (uint32_t)((w + 15) / 16) * axis - 1u;
	uint32_t ty = (uint32_t)((h + 15) / 16) * axis - 1u;
	/* A target narrower than a tile still occupies one */
	uint32_t ext = (uint32_t)((w + 15) / 16) * axis - 1u;
	unsigned i;

	if (!p || !axis || w < 1 || h < 1)
		return -1;
	/* XPSB_MSAA_RENDBOX=0 leaves the render box in pixel tiles, to answer
	 * on the part whether the ISP walks the box in sample tiles - which is
	 * inferred here, not read out of the DDK. */
	{
		const char *e = XPSB_ENVS("XPSB_MSAA_RENDBOX");

		if (e && *e && strtoul(e, NULL, 0) == 0) {
			tx = (uint32_t)XPSB_LAST_TILE(w);
			ty = (uint32_t)XPSB_LAST_TILE(h);
		}
	}
	/* Eight bits a side, so 2x2 cannot reach the 2048 one sample can. */
	if (tx > 0xffu || ty > 0xffu || ext > 0xffu)
		return -1;
	for (i = 0; i + 1 < n; i += 2) {
		switch (p[i]) {
		case 0x04c8:
			p[i + 1] = pos;
			break;
		case 0x042c:
			p[i + 1] = axis > 1 ? 1u : 0u;
			break;
		case 0x0410:
			/* The ISP's render box, in tiles. Inferred rather than
			 * read: the DDK's only writer of RENDBOX is the
			 * transfer queue, which is never multisampled
			 * (sgxtransfer_utils.c:3270-3273). What is read is
			 * that the region-header array holds one entry per
			 * sample tile - FillLastRgnLUT() scales the screen
			 * maxima by the sample count
			 * (sgxrender_targets.c:271-272) and the array is
			 * allocated at tiles-per-macrotile times that count
			 * (sgxrender_targets.c:2408-2409, 2433-2435). The box
			 * bounds the walk over those headers, so it is taken
			 * to be in the same tiles they are. */
			p[i + 1] = (p[i + 1] & ~0x00ff00ffu) | (tx << 16) | ty;
			break;
		case 0x0480:
			/* EUR_CR_ISP_ZLSCTL [15:8] is the extent in
			 * sixteen-pixel tiles less one. It doubles in x only:
			 * the vendor's own EGL depth setup multiplies the
			 * extent by two and the buffer by four when the
			 * surface is multisampled (srv_sgx.c:410-414,
			 * 430-434). */
			p[i + 1] = (p[i + 1] & ~0x0000ff00u) | (ext << 8);
			break;
		default:
			break;
		}
	}
	return 0;
}

/* The planar video route delivers its nine coefficients as hardware filter
 * taps, appended to this list; the packed route uses the secondary attributes
 * instead and appends nothing. */
/* The pixel extent the ISP iterates, as (h-1)<<12 | (w-1). */
/* Narrow the tiler and the ISP to a rectangle of tiles. The stream is built
 * for the whole surface, which is what a frame that clears needs; a frame that
 * only touches part of an existing picture - which is most of what a display
 * server asks for - rasters every tile of it for nothing. Registers 0x040c and
 * 0x0410 are the first and last tile, as xpsb_gen_raster_stream() writes them
 * for the present chunk. */
void xpsb_ta_raster_set_range(uint32_t *p, unsigned n, unsigned tx0,
			      unsigned ty0, unsigned tx1, unsigned ty1)
{
	unsigned i;

	if (!p || tx1 < tx0 || ty1 < ty0)
		return;
	for (i = 0; i + 1 < n; i += 2) {
		if (p[i] == 0x040c)
			p[i + 1] = (tx0 << 16) | ty0;
		else if (p[i] == 0x0410)
			p[i + 1] = (tx1 << 16) | ty1;
	}
}

/* Bit 8 of raster register 0x4bc goes with the background object: the captured
 * present chunk, whose background object is the load-back record, carries
 * 0x300 where the render chunk's clearing one carries 0x200, and the
 * out-of-memory chunk needed 0x300 on hardware. Found by scanning for the
 * register rather than by index, so an edit to the stream cannot move it
 * silently. */
void xpsb_ta_raster_set_bg_load(uint32_t *p, unsigned n, int on)
{
	unsigned i;

	if (!p)
		return;
	for (i = 0; i + 1 < n; i += 2)
		if (p[i] == 0x04bc) {
			p[i + 1] = (p[i + 1] & 0xffu) | (on ? 0x300u : 0x200u);
			return;
		}
}

/* Register 0x0480 is the ISP's Z load/store control. Its layout, and what is
 * still missing from it.
 *
 * psb_dri.so builds the word at 0x2ab70: ((depth_rb->width >> 4) - 1) << 8,
 * then 0x50000 for a four-byte depth buffer, 0xa0000 for a narrower one and a
 * literal 0xf0000 when there is no depth buffer at all; psb_scene_terminate
 * (0x2a3c2) ORs 0x004000d0 into the emitted word, as the captured 0x004507d0
 * at 128 pixels shows. The generator used to fold the extent and that 0xd0
 * into one (w - 3) << 4, which is right only for widths dividing by sixteen:
 * a 100 pixel target got 0x10 and stored no depth at all.
 *
 * Measured against the depth buffer read back after a render, with
 * SGX_DEPTH_DUMP, at 64x64 and a window depth of 0.25, then confirmed field
 * by field against the DDK's EUR_CR_ISP_ZLSCTL for this core:
 *
 *   bit 0    LOADTILED: the Z/S buffer in memory is tiled (ours is linear).
 *   bit 1    SLOADEN, master stencil load enable.
 *   bit 2    ZLOADEN, master depth load enable.
 *   bit 3    STORETILED.
 *   bit 4    ZSTOREEN, master depth store enable.
 *   bit 5    FORCEZLOAD: load every region, marked in its header or not.
 *   bit 6    FORCEZSTORE: store every region likewise.
 *   bit 7    SSTOREEN, master stencil store enable.
 *   [15:8]   extent in sixteen-pixel tiles, one less than the width in them.
 *   [17:16]  load format: 0 F32Z, 1 I24ZI8S, 2 I16ZI16Z, 3 F32ZI8S1V.
 *   [19:18]  store format, the same encoding: 0 stores 0xbe800000,
 *            1 stores 0x00400000, 2 stores 0xc000c000, 3 renders nothing.
 *            The vendor's 0x05/0x0a/0x0f are the pairs (1,1), (2,2), (3,3).
 *   bit 20   ZONLYRENDER, bit 21 LOADMASK, bit 22 STOREMASK.
 *
 * The enable is two-level, which is what the single-bit sweep could not see:
 * the master bit honours the per-region ZLOAD/ZSTOREENABLE header bits the
 * tiler leaves clear, and the FORCE bit overrides them for every region -
 * so ZLOADEN alone loaded nothing and FORCEZLOAD alone loaded nothing, and
 * the working store was ZSTOREEN+FORCEZSTORE all along, not two mystery
 * enables. A continuation pass ORs ZLOADEN|SLOADEN|FORCEZLOAD, which is what
 * the vendor's GL does for the pass after a mid-scene render; the load and
 * store bases at 0x0484-0x0490 already carry the depth buffer on every pass.
 * FORCEZLOAD reads the flat ZLOAD_BASE with the ISP addressing each tile the
 * mirror of how FORCEZSTORE already writes - the per-region header path was a
 * dead end, because the tiler leaves the region ZLS base (dword 2) zero.
 *
 * The one further thing a load pass needs is the background object's mask
 * plane off (below): with it on, the object reset the loaded depth. With that
 * cleared the split and splitblend depth oracle cases - the shape of
 * ioquake3's GL_EQUAL dynamic-light pass - render correctly on hardware,
 * against the far plane before. SGX_ZLS_AND, SGX_ZLS_OR and SGX_ZLS_SET
 * rewrite the stream for experiments; SGX_ZLS_ALL applies the rewrite to a
 * clearing pass too, and SGX_ZLS_BG replaces the background depth at 0x4b8. */
void xpsb_ta_raster_set_z_store(uint32_t *p, unsigned n, int on)
{
	unsigned i;

	for (i = 0; p && !on && i + 1 < n; i += 2)
		if (p[i] == 0x0480)
			p[i + 1] &= ~XPSB_ZLS_STORE;
}

void xpsb_ta_raster_set_z_load(uint32_t *p, unsigned n, int on)
{
	const char *ea = XPSB_ENVS("SGX_ZLS_AND"), *eo = XPSB_ENVS("SGX_ZLS_OR");
	uint32_t and_m = ea ? (uint32_t)strtoul(ea, NULL, 0) : XPSB_ZLS_LOAD_AND;
	uint32_t or_m = eo ? (uint32_t)strtoul(eo, NULL, 0) : XPSB_ZLS_LOAD_OR;
	unsigned i;

	if (!p || (!on && !XPSB_ENVS("SGX_ZLS_ALL")))
		return;
	for (i = 0; i + 1 < n; i += 2) {
		if (p[i] == 0x0480) {
			p[i + 1] = (p[i + 1] & and_m) | or_m;
			if (XPSB_ENVS("SGX_DEBUG"))
				fprintf(stderr, "sgx: z load: 0x0480 = "
					"%08x\n", p[i + 1]);
		}
		/* The background object's mask plane (EUR_CR_ISP_BGOBJ bit 8)
		 * is for an SPM partial render, and on a load pass it resets
		 * the tile depth the ZLS just loaded - the loaded near quad
		 * stopped occluding the far one. Cleared here so the object
		 * still runs its load-back (bit 9, ENABLEBGTAG, stays) without
		 * touching depth. Measured: with it set the split oracle shows
		 * the far plane, without it every depth case renders. */
		else if (on && p[i] == 0x04bc)
			p[i + 1] &= ~XPSB_BGOBJ_MASK;
		/* The background object's depth, per pass: whether it writes
		 * the tile depth here is what decides if a load could survive
		 * it. */
		else if (p[i] == 0x04b8 && XPSB_ENVS("SGX_ZLS_BG"))
			p[i + 1] = (uint32_t)strtoul(XPSB_ENVS("SGX_ZLS_BG"),
						     NULL, 0);
	}
	/* SGX_ZLS_SET=reg:val[,reg:val] is SGX_RASTER_SET restricted to this
	 * pass, so a candidate can be tried on the continuation without also
	 * changing the pass that clears. */
	{
		const char *e = XPSB_ENVS("SGX_ZLS_SET");

		while (e && *e) {
			unsigned long reg = strtoul(e, (char **)&e, 0), val;

			if (*e != ':')
				break;
			val = strtoul(e + 1, (char **)&e, 0);
			for (i = 0; i + 1 < n; i += 2)
				if (p[i] == (uint32_t)reg)
					p[i + 1] = (uint32_t)val;
			if (*e == ',')
				e++;
		}
	}
}

unsigned xpsb_gen_ta_raster_stream_coeffs(uint32_t *p, int w, int h,
					  const uint32_t *sgx_coeffs)
{
	unsigned n = xpsb_gen_ta_raster_stream(p, w, h);

	if (!sgx_coeffs)
		return n;
	return n + xpsb_vidshader_emit_coeff_regs(p + n, sgx_coeffs);
}

/* The three ISP background-object registers, decoded in
 * gl-re/scene-management.md section 5 and confirmed on hardware here:
 *
 *   0x4c4  background object pointer, ((gpu + pre_add) >> 4) | (ncoord << 25).
 *          Relocated against buffer 3 at pre_add 0x50 - rastgeom record 1, the
 *          load-back object - where the ordinary raster stream uses record 0,
 *          the clear. Pointing this back at record 0 makes a recovered frame
 *          lose everything the partial render drew, which is what it is for.
 *   0x4bc  low 8 bits the background stencil value, bits 9:8 control. The low
 *          byte provably does nothing without a stencil test: 0x2ff and 0x200
 *          render identically.
 *   0x4b8  background depth, an IEEE-754 float. Rewriting it with the same
 *          bits is byte-identical; 0.0f instead of 1.0f loses 171110 of 249920
 *          covered pixels, everything failing the depth test against a near
 *          background.
 *
 * Bit 8 of 0x4bc is why the recovery used to lose the tail of a flushed macro
 * tile. psb_dri.so writes stencil|0x300 in the ordinary raster chunk and
 * stencil|0x200 here, and 0x200 is what was captured - but on this frame the
 * bit has to stay set, or every recovery drops geometry. With it set, three
 * scenes over three heap sizes all come back byte-identical to the same scene
 * rendered without a recovery; with it clear, all of them lose.
 *
 * Bit 8 is EUR_CR_ISP_BGOBJ_MASK (sgx535defs.h:1427-1428), the background
 * object's participation in the mask plane, which is what a partial render
 * builds. That is why a recovery needs it set and a plain depth load needs it
 * clear: the first is accumulating a plane, the second has none. */
unsigned xpsb_gen_oom_stream(uint32_t *p)
{
	static const uint32_t s[] = {
		0x04c4, 0x02008005,			/* relocated */
		0x04bc, 0x00000300,
		0x04b8, 0x3f800000,
	};
	memcpy(p, s, sizeof s);
	return sizeof s / 4;
}

void xpsb_ta_raster_set_bg(uint32_t *p, unsigned n, uint32_t depth,
			   unsigned stencil)
{
	unsigned i;

	if (!p)
		return;
	for (i = 0; i + 1 < n; i += 2) {
		if (p[i] == 0x04b8)
			p[i + 1] = depth;
		else if (p[i] == 0x04bc)
			p[i + 1] = (p[i + 1] & ~0xffu) | (stencil & 0xffu);
	}
}

void xpsb_rastgeom_set_z(uint32_t *b, unsigned first, uint32_t z)
{
	unsigned r;

	if (!b)
		return;
	for (r = first; r < 2; r++) {
		uint32_t *p = b + rast_rec[r].vtx;

		p[1] = z; p[3] = z; p[5] = z;
	}
}

/* The present blit's destination is a rectangle of 16-pixel screen tiles,
 * carried by raster registers 0x40c (first tile) and 0x410 (last tile) - not
 * by anything in the heap. Confirmed by capturing the binary stack at two
 * window sizes and diffing. */
unsigned xpsb_gen_raster_stream(uint32_t *p, int w, int h)
{
	uint32_t s[] = {
		0x0480, 0x00000000,  0x04c4, 0x02008100,	/* relocated */
		0x04bc, 0x00000300,  0x04dc, 0x00000000,
		0x04b8, 0x3f800000,  0x0404, 0x00000003,
		0x0414, 0x00000100,  0x041c, 0x00000000,
		0x0420, 0x00000000,  0x04c8, 0x00000088,
		0x042c, 0x00000000,  0x0a5c, 0x20050020,	/* relocated */
		0x0a60, 0x00000004,  0x0a64, 0x00004fff,
		0x040c, 0x00000000,  0x0410, 0x00000000,	/* tile range, below */
	};
	s[29] = ((uint32_t)(XPSB_PRESENT_X / 16) << 16) |
		(uint32_t)(XPSB_PRESENT_Y / 16);
	s[31] = ((uint32_t)((XPSB_PRESENT_X + w - 1) / 16) << 16) |
		(uint32_t)((XPSB_PRESENT_Y + h - 1) / 16);
	memcpy(p, s, sizeof s);
	return sizeof s / 4;
}

/* ---- buffer objects ---- */

static int drm_call(int fd, unsigned long req, void *arg)
{
	int rc;
	do { rc = ioctl(fd, req, arg); } while (rc == -1 && errno == EINTR);
	return rc;
}

static int bo_new(struct xpsb_frame *f, struct xpsb_bo *b, uint64_t size,
		  uint64_t create)
{
	union bo_create_arg c;

	memset(&c, 0, sizeof c);
	c.req.size = size;
	c.req.mask = create;
	c.req.page_alignment = 1;
	if (drm_call(f->fd, IOC_BO_CREATE, &c)) return -1;
	b->handle = c.rep.handle; b->size = c.rep.size; b->gpu = c.rep.offset;
	b->create = create;
	b->token = c.rep.arg_handle; b->start = c.rep.buffer_start;
	b->base = mmap64(NULL, (size_t)(b->size + b->start), PROT_READ | PROT_WRITE,
			 MAP_SHARED, f->fd, (off64_t)b->token);
	if (b->base == MAP_FAILED) { b->base = NULL; return -1; }
	b->cpu = (char *)b->base + b->start;
	return 0;
}

/* CPU access is bracketed by BO_MAP/BO_UNMAP separately from the mmap. */
static int bo_begin(struct xpsb_frame *f, struct xpsb_bo *b)
{
	union bo_map_arg m;

	memset(&m, 0, sizeof m);
	m.req.handle = b->handle;
	m.req.mask = DRM_BO_FLAG_READ | DRM_BO_FLAG_WRITE;
	if (drm_call(f->fd, IOC_BO_MAP, &m)) return -1;
	b->gpu = m.rep.offset;
	return 0;
}

static void bo_end(struct xpsb_frame *f, struct xpsb_bo *b)
{
	struct bo_handle_arg h;

	h.handle = b->handle;
	drm_call(f->fd, IOC_BO_UNMAP, &h);
}

static void bo_free(struct xpsb_frame *f, struct xpsb_bo *b)
{
	struct bo_handle_arg h;

	if (b->base) munmap(b->base, (size_t)(b->size + b->start));
	if (b->handle) {
		h.handle = b->handle;
		drm_call(f->fd, IOC_BO_UNREFERENCE, &h);
	}
	memset(b, 0, sizeof *b);
}

int xpsb_frame_map(struct xpsb_frame *f, unsigned idx)
{
	if (idx > XPSB_FRAME_SUBST) { errno = EINVAL; return -1; }
	return bo_begin(f, &f->bo[idx]);
}

void xpsb_frame_unmap(struct xpsb_frame *f, unsigned idx)
{
	if (idx <= XPSB_FRAME_SUBST) bo_end(f, &f->bo[idx]);
}

static void build_list(struct xpsb_frame *f, struct bo_op_arg *v, const int *idx,
		       unsigned n, const uint64_t *vf, const uint64_t *vm)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		int b = idx[i] < 0 ? XPSB_FRAME_SUBST : idx[i];
		memset(&v[i], 0, sizeof v[0]);
		v[i].d.req.op = 0;
		v[i].d.req.bo_req.handle = idx[i] < 0 ? f->bo[b].handle
						     : f->vhandle[b];
		v[i].d.req.bo_req.flags = vf ? vf[i] : xpsb_frame_bufs[idx[i]].vflags;
		v[i].d.req.bo_req.mask  = vm ? vm[i] : xpsb_frame_bufs[idx[i]].vmask;
		v[i].next = (i + 1 < n) ? (uint64_t)(uintptr_t)&v[i + 1] : 0;
	}
}

static int write_relocs(struct xpsb_frame *f)
{
	struct xpsb_reloc ta[XPSB_MAX_TA_RELOCS], ras[XPSB_NUM_RAS_RELOCS];
	unsigned i, n, patched = 0;

	n = xpsb_gen_ta_relocs(ta, &f->rcfg);
	if (!n) { errno = EINVAL; return -1; }
	/* heap+0x3e4 has room for 14 indices, so retarget the one relocation
	 * that produces the index address into free space in buffer 5. */
	for (i = 0; i < n; i++)
		if (ta[i].reloc_op == XPSB_RELOC_OP_OFFSET &&
		    ta[i].buffer == XPSB_BUF_HEAP && ta[i].pre_add == 0x3e4 &&
		    ta[i].dst_buffer == XPSB_BUF_VTX) {
			ta[i].buffer = XPSB_BUF_VTX;
			ta[i].pre_add = XPSB_IDX_OFF;
			patched++;
		}
	if (patched != 1) { errno = EINVAL; return -1; }
	f->nta_reloc = n;
	f->nras_reloc = xpsb_gen_raster_relocs(ras, &f->rcfg);

	if (bo_begin(f, &f->relbo)) return -1;
	memcpy((char *)f->relbo.cpu + XPSB_TA_RELOC_OFF, ta, n * sizeof ta[0]);
	memcpy((char *)f->relbo.cpu + XPSB_RAS_RELOC_OFF, ras,
	       f->nras_reloc * sizeof ras[0]);
	bo_end(f, &f->relbo);
	return 0;
}

/* Writes the secondary PDS program and points the binding at it. It leaves
 * heap+0x380 either because it carries constants and needs a data segment, or
 * because a second sampled unit has pushed the primary code segment onto that
 * address; both land in the same free block.
 *
 * The video path's eleven conversion floats and a composite's single scalar are
 * the same emitter's two cases and the same bank, so they cannot both be on. */
static int frame_write_sec_pds(struct xpsb_frame *f, uint32_t *h)
{
	uint32_t prog[XPSB_SEC_PDS_MAX], off, const_off = 0;
	unsigned n = 0, dsize = 0, nattr = 0;

	if (f->video_on) {
		const_off = XPSB_VID_CONST_OFF;
		nattr = XPSB_VID_CONST_N;
		n = xpsb_gen_sec_pds(prog, f->video_conv, XPSB_VID_CONST_N,
				     XPSB_HEAP_ADDR + const_off, &dsize);
	} else if (f->scalar_on) {
		nattr = 1;
		n = xpsb_gen_sec_pds(prog, (const float *)&f->scalar, 1, 0,
				     &dsize);
	}
	if (nattr && !n) { errno = EINVAL; return -1; }
	off = (n || f->rcfg.ntex > 1) ? XPSB_SEC_PDS_OFF : 0;

	memset(h + XPSB_SEC_PDS_OFF / 4, 0, XPSB_SEC_PDS_MAX * 4);
	if (n)
		memcpy(h + XPSB_SEC_PDS_OFF / 4, prog, n * 4);
	else if (off)
		h[XPSB_SEC_PDS_OFF / 4] = XPSB_PDS_HALT;

	xpsb_heap_set_sec_pds(h, off, dsize, nattr);
	f->rcfg.sec_pds_off = off;
	f->rcfg.sec_pds_dwords = dsize;
	f->rcfg.sec_const_off = const_off;
	return 0;
}

int xpsb_frame_set_geometry(struct xpsb_frame *f, int w, int h,
			    uint32_t stride, int depth_test)
{
	uint32_t sp = stride ? stride : (((uint32_t)w + 31u) & ~31u);

	/* One pixel, not one tile: the render box is counted in tiles and a
	 * target smaller than one still fills one. See the note in
	 * xpsb_ta_raster_set_msaa(). */
	if (w < 1 || h < 1 || sp < (uint32_t)w) { errno = EINVAL; return -1; }
	/* EURASIA_RENDERSIZE_MAXX/MAXY - refused rather than clamped, the way
	 * SGXAddRenderTarget() refuses it. */
	if ((unsigned)w > XPSB_RENDER_SIZE_MAX ||
	    (unsigned)h > XPSB_RENDER_SIZE_MAX) { errno = EINVAL; return -1; }
	if ((uint64_t)sp * (uint32_t)h * 4 > f->bo[XPSB_BUF_RT].size) {
		errno = ENOSPC;
		return -1;
	}

	f->w = w; f->h = h; f->stride = sp; f->depth_test = depth_test;
	f->scene.w = (uint32_t)w; f->scene.h = (uint32_t)h;
	f->dest.handle = f->bo[XPSB_BUF_RT].handle;
	f->dest.offset = 0;
	f->dest.w = (uint32_t)w; f->dest.h = (uint32_t)h;
	f->dest.stride = sp * 4;
	f->dest.format = XPSB_FMT_8888;
	f->vhandle[XPSB_BUF_RT] = f->bo[XPSB_BUF_RT].handle;

	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) return -1;
	xpsb_gen_heap(f->bo[XPSB_BUF_HEAP].cpu, w, h, sp, depth_test);
	/* the heap is regenerated from scratch, so re-apply the state that does
	 * not come from the geometry */
	xpsb_heap_set_blend(f->bo[XPSB_BUF_HEAP].cpu, f->blend);
	xpsb_heap_set_ntex(f->bo[XPSB_BUF_HEAP].cpu, f->rcfg.ntex);
	xpsb_heap_set_video(f->bo[XPSB_BUF_HEAP].cpu,
			    f->video_on ? f->video_conv : NULL);
	xpsb_heap_set_frag_use(f->bo[XPSB_BUF_HEAP].cpu, f->rcfg.frag_use_off);
	if (frame_write_sec_pds(f, f->bo[XPSB_BUF_HEAP].cpu)) {
		xpsb_frame_unmap(f, XPSB_BUF_HEAP);
		return -1;
	}
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);

	if (xpsb_frame_map(f, XPSB_BUF_RASTGEOM)) return -1;
	xpsb_gen_rastgeom_from(f->bo[XPSB_BUF_RASTGEOM].cpu, w, h,
			       f->rcfg.first_draw);
	xpsb_frame_unmap(f, XPSB_BUF_RASTGEOM);

	if (xpsb_frame_map(f, XPSB_BUF_VTX)) return -1;
	f->ndraw = xpsb_gen_draw_records_n(f->bo[XPSB_BUF_VTX].cpu,
					   f->rcfg.first_draw, f->rcfg.ntex);
	f->draw_cmd_off = xpsb_draw_cmd_off(f->rcfg.first_draw);
	xpsb_frame_unmap(f, XPSB_BUF_VTX);

	if (xpsb_frame_map(f, XPSB_BUF_CMD)) return -1;
	{
		char *c = f->bo[XPSB_BUF_CMD].cpu;
		f->nta  = xpsb_gen_ta_stream((uint32_t *)(c + XPSB_TA_TA_OFF));
		f->ncmd = xpsb_gen_ta_raster_stream((uint32_t *)(c + XPSB_TA_CMD_OFF), w, h);
		f->noom = xpsb_gen_oom_stream((uint32_t *)(c + XPSB_TA_OOM_OFF));
		f->nras = xpsb_gen_raster_stream((uint32_t *)(c + XPSB_RAS_CMD_OFF), w, h);
	}
	xpsb_frame_unmap(f, XPSB_BUF_CMD);
	return 0;
}

int xpsb_frame_init(struct xpsb_frame *f, int drmfd, int w, int h)
{
	uint32_t sp = ((uint32_t)w + 31u) & ~31u;
	int err;
	unsigned i;

	memset(f, 0, sizeof *f);
	f->fd = drmfd;
	f->scene.num_buffers = XPSB_SCENE_NB;
	f->rcfg.first_draw = 0;
	f->rcfg.ntex = 1;
	f->texctl_mode = XPSB_TEXCTL_CAPTURE;
	f->blend_op = -1;

	for (i = 0; i < XPSB_FRAME_NBUF; i++) {
		uint64_t sz = xpsb_frame_bufs[i].size;
		uint64_t need = (uint64_t)sp * (uint32_t)h * 4;

		if ((i == XPSB_BUF_RT || i == XPSB_BUF_DEPTH) && sz < need) sz = need;
		if (i == XPSB_BUF_TEX && sz < XPSB_TEX_BYTES) sz = XPSB_TEX_BYTES;
		if (bo_new(f, &f->bo[i], sz, xpsb_frame_bufs[i].create)) goto fail;
		f->vhandle[i] = f->bo[i].handle;
	}
	/* The raster pass writes into a buffer the X server owns; until the
	 * caller supplies one, a private BO stands in. */
	if (bo_new(f, &f->bo[XPSB_FRAME_SUBST], 4u << 20,
		   DRM_BO_FLAG_MEM_TT | DRM_BO_FLAG_READ | DRM_BO_FLAG_WRITE |
		   DRM_BO_FLAG_MAPPABLE)) goto fail;
	if (bo_new(f, &f->relbo, 1u << 20,
		   DRM_BO_FLAG_MEM_LOCAL | DRM_BO_FLAG_READ | DRM_BO_FLAG_WRITE |
		   DRM_BO_FLAG_MAPPABLE)) goto fail;
	if (xpsb_frame_map(f, XPSB_BUF_USSE)) goto fail;
	xpsb_gen_usse(f->bo[XPSB_BUF_USSE].cpu, XPSB_CLEAR_DEFAULT);
	xpsb_frame_unmap(f, XPSB_BUF_USSE);
	if (xpsb_frame_set_geometry(f, w, h, 0, 1)) goto fail;
	if (write_relocs(f)) goto fail;
	return 0;
fail:
	err = errno;
	xpsb_frame_fini(f);
	errno = err;
	return -1;
}

void xpsb_frame_fini(struct xpsb_frame *f)
{
	unsigned i;

	for (i = 0; i <= XPSB_FRAME_SUBST; i++) bo_free(f, &f->bo[i]);
	bo_free(f, &f->relbo);
}

/* ---- caller-supplied surfaces, quad and clear ---- */

int xpsb_frame_set_dest(struct xpsb_frame *f, const struct xpsb_surface_desc *d)
{
	unsigned bpp = xpsb_format_bpp(d->format);

	if (xpsb_surface_check(d)) return -1;
	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) return -1;
	if (xpsb_heap_set_dest(f->bo[XPSB_BUF_HEAP].cpu, d)) {
		int e = errno;
		xpsb_frame_unmap(f, XPSB_BUF_HEAP);
		errno = e;
		return -1;
	}
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);

	f->dest = *d;
	f->w = (int)d->w; f->h = (int)d->h;
	f->stride = d->stride / bpp;
	f->scene.w = d->w; f->scene.h = d->h;
	f->vhandle[XPSB_BUF_RT] = d->handle;
	f->rcfg.dest_offset = d->offset;
	return write_relocs(f);
}

int xpsb_frame_set_texctl_mode(struct xpsb_frame *f, int mode)
{
	if (mode != XPSB_TEXCTL_CAPTURE && mode != XPSB_TEXCTL_XPSB) {
		errno = EINVAL;
		return -1;
	}
	f->texctl_mode = mode;
	return 0;
}

/* Everything a second sampled unit needs, in the order the stream carries it:
 * the descriptor at heap+0x350/0x354, the address slot and its relocation at
 * where=0x370 against validate position 8, the primary PDS program grown to a
 * 16-dword data segment and a six-dword code segment, the two binding words
 * that declare that size and the extra iterated varying, the secondary program
 * displaced out of heap+0x380, the vertex record 44 -> 56 bytes with its DMA
 * control word, emit count and draw-record granule count following it.
 *
 * Three of those are derived rather than captured, and each says so where it is
 * written: the two iterator control words' coordinate-set nibble, the vertex
 * USE program's emit count, and the draw record's granule count.
 * xpsb_3d.c holds XPSB_3D_CAP_MASK_TEX closed until they are confirmed on
 * hardware; the frame layer itself no longer refuses the configuration.
 *
 * All three have since been confirmed, and a two-unit frame has rendered on
 * hardware - tools/baremetal/sgxtri with SGXTRI_NTEX=2, written up in
 * work/attrib-binding/. Primary attributes come out allocated strictly in
 * sequence: pa0 the iterated colour, then pa[1 + u] the sampled texel of unit
 * u, shown by giving unit 1 a flat texel unlike unit 0's checkerboard.
 *
 * That frame also found the trap in this path. At ntex == 2 the primary PDS
 * program grows to a sixteen-dword data segment, so its code segment starts at
 * heap+0x380 - exactly where the secondary program's bare HALT sits.
 * xpsb_heap_set_ntex() rebuilds the program but does not move that HALT, which
 * is why xpsb_frame_set_ntex() calls frame_write_sec_pds() right after it.
 * Anyone driving the heap setter directly must displace the secondary program
 * too, or the frame does not fault - it times out with the watchdog still
 * seeing motion. */
int xpsb_frame_set_ntex(struct xpsb_frame *f, unsigned n)
{
	if (n < 1 || n > XPSB_NTEX_MAX) { errno = EINVAL; return -1; }
	if (f->rcfg.ntex == n) return 0;
	f->rcfg.ntex = n;

	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) return -1;
	xpsb_heap_set_ntex(f->bo[XPSB_BUF_HEAP].cpu, n);
	if (frame_write_sec_pds(f, f->bo[XPSB_BUF_HEAP].cpu)) {
		xpsb_frame_unmap(f, XPSB_BUF_HEAP);
		return -1;
	}
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);

	if (xpsb_frame_map(f, XPSB_BUF_USSE)) return -1;
	xpsb_usse_set_vtx_dwords(f->bo[XPSB_BUF_USSE].cpu, xpsb_vtx_stride(n));
	xpsb_frame_unmap(f, XPSB_BUF_USSE);

	if (xpsb_frame_map(f, XPSB_BUF_VTX)) return -1;
	f->ndraw = xpsb_gen_draw_records_n(f->bo[XPSB_BUF_VTX].cpu,
					   f->rcfg.first_draw, n);
	xpsb_frame_unmap(f, XPSB_BUF_VTX);
	return write_relocs(f);
}

int xpsb_frame_set_texture(struct xpsb_frame *f, int unit,
			   const struct xpsb_surface_desc *t)
{
	uint32_t w0, w1, *h;

	if (unit < 0 || unit >= (int)f->rcfg.ntex) { errno = EINVAL; return -1; }
	if (xpsb_tex_state_mode(&w0, &w1, t, f->texctl_mode)) return -1;

	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) return -1;
	h = f->bo[XPSB_BUF_HEAP].cpu;
	h[(XPSB_TEXCTL_OFF + unit * XPSB_TEX_UNIT_STEP) / 4] = w0;
	h[(XPSB_TEXSTATE_OFF + unit * XPSB_TEX_UNIT_STEP) / 4] = w1;
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);

	f->tex[unit] = *t;
	f->vhandle[XPSB_BUF_TEX + unit] = t->handle;
	f->rcfg.tex_offset[unit] = t->offset;
	return write_relocs(f);
}

int xpsb_frame_set_quad(struct xpsb_frame *f, const struct xpsb_quad *q)
{
	float vtx[4 * XPSB_VTX_STRIDE_MAX];
	size_t bytes = 4 * xpsb_vtx_stride(f->rcfg.ntex) * sizeof vtx[0];
	uint16_t idx[6];
	char *b;

	f->nidx = xpsb_gen_quad_n(vtx, idx, q, f->rcfg.ntex, NULL);
	if (!f->nidx) { errno = EINVAL; return -1; }
	if (xpsb_frame_map(f, XPSB_BUF_VTX)) return -1;
	b = f->bo[XPSB_BUF_VTX].cpu;
	memcpy(b + XPSB_VTX_OFF, vtx, bytes);
	memcpy(b + XPSB_IDX_OFF, idx, sizeof idx);
	*(uint32_t *)(b + f->draw_cmd_off) = XPSB_DRAW_CMD_TAG | f->nidx;
	xpsb_frame_unmap(f, XPSB_BUF_VTX);
	return 0;
}

/* Dropping the clear changes the draw-record array, the rastgeom array and ten
 * relocations at once. Nothing in test/ has ever submitted that stream, so the
 * clear stays on until a readback on hardware shows the destination's prior
 * contents surviving outside the quad. */
int xpsb_frame_set_clear(struct xpsb_frame *f, int on)
{
	unsigned want = on ? 0 : XPSB_USER_DRAW;

	if (f->rcfg.first_draw == want) return 0;
	f->rcfg.first_draw = want;

	if (xpsb_frame_map(f, XPSB_BUF_RASTGEOM)) return -1;
	memset(f->bo[XPSB_BUF_RASTGEOM].cpu, 0, 0x400 * 4);
	xpsb_gen_rastgeom_from(f->bo[XPSB_BUF_RASTGEOM].cpu, f->w, f->h, want);
	xpsb_frame_unmap(f, XPSB_BUF_RASTGEOM);

	if (xpsb_frame_map(f, XPSB_BUF_VTX)) return -1;
	memset(f->bo[XPSB_BUF_VTX].cpu, 0,
	       (XPSB_NUM_DRAW + 1) * XPSB_DRAW_STRIDE * 4);
	f->ndraw = xpsb_gen_draw_records_n(f->bo[XPSB_BUF_VTX].cpu, want,
					   f->rcfg.ntex);
	f->draw_cmd_off = xpsb_draw_cmd_off(want);
	xpsb_frame_unmap(f, XPSB_BUF_VTX);

	return write_relocs(f);
}

/* Blending touches exactly two places: enable bit 25 of the per-draw ISP word,
 * and the fragment slot, which carries the Porter-Duff factors as the two SOP2
 * instructions xpsb_composite_shader() emits. Nothing else in the heap moves -
 * captures that differ only in blend factors differ by no heap dwords at all.
 *
 * Never submitted on this hardware by our code, so it stays off by default and
 * the caller has to ask for it by operator. */
static int frame_write_frag(struct xpsb_frame *f, const uint32_t *slot)
{
	if (xpsb_frame_map(f, XPSB_BUF_USSE)) return -1;
	memcpy((char *)f->bo[XPSB_BUF_USSE].cpu + XPSB_USSE_FRAG_OFF, slot,
	       XPSB_USSE_SLOT_DW * 4);
	xpsb_frame_unmap(f, XPSB_BUF_USSE);
	return 0;
}

int xpsb_frame_set_composite(struct xpsb_frame *f, int op,
			     const struct xpsb_shader_flags *fl)
{
	uint32_t slot[XPSB_USSE_SLOT_DW];

	if (xpsb_usse_composite(slot, op, fl)) return -1;
	if (frame_write_frag(f, slot)) return -1;
	/* Two instructions, which is what xpsb_composite_shader() builds. The
	 * reservation was never set here at all, so it kept the captured
	 * one-instruction size while the program behind it was twice that. */
	f->rcfg.frag_use_off = XPSB_USSE_FRAG_OFF;
	f->rcfg.frag_use_size = XPSB_COMPOSITE_DW * 4u;

	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) return -1;
	xpsb_heap_set_blend(f->bo[XPSB_BUF_HEAP].cpu, 1);
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);

	f->blend = 1;
	f->blend_op = op;
	f->blend_flags = *fl;
	return 0;
}

/* The constant reaches sa0 as PDS data, so it is the program itself that
 * changes when it does; the binding then declares one secondary attribute so
 * the bank the DOUTA writes into is allocated. */
int xpsb_frame_set_scalar(struct xpsb_frame *f, int on, uint32_t argb)
{
	int prev = f->scalar_on, ret;

	if (on && f->video_on) { errno = EINVAL; return -1; }
	/* the constant is copied as four bytes, never read as a float */
	f->scalar_on = on ? 1 : 0;
	f->scalar = argb;

	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) return -1;
	ret = frame_write_sec_pds(f, f->bo[XPSB_BUF_HEAP].cpu);
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);
	if (ret) {
		f->scalar_on = prev;
		return -1;
	}
	return write_relocs(f);
}

/* Everything the packed YUV path adds, in the order the stream carries it: the
 * FOURCC's program into the video USSE slot with its texel source moved to pa1,
 * the temporary-register count and the eleven floats in the heap, the secondary
 * PDS program that DMAs them into sa0..sa10, and the user draw's USE task
 * pointed at the video slot instead of the fragment one.
 *
 * Unchanged, deliberately: the DOUTI iterator word at heap 0xd9, the USE task's
 * 0x180000 dependency background, the eleven-float vertex record and the one
 * sampled unit. Route B keeps every plumbing dword that has already submitted
 * and moves the shader instead (disasm/video-integration.md sections 1 and 2).
 *
 * The temporary-register count is the one word here that no capture of this
 * plumbing carries; see XPSB_VID_TEMPS. */
int xpsb_frame_set_video(struct xpsb_frame *f, uint32_t fourcc,
			 const float *conv)
{
	int prev = f->video_on, ret;
	unsigned vid_dw = 0;
	uint32_t *h;

	if (!fourcc && !f->video_on)
		return 0;
	if (fourcc) {
		if (xpsb_vidshader_offset(fourcc) != XPSB_USSE_OFF_PACKED ||
		    !conv || f->scalar_on) {
			errno = f->scalar_on ? EINVAL : ENOSYS;
			return -1;
		}
	}
	f->video_on = fourcc ? 1 : 0;
	f->video_fourcc = fourcc;
	if (f->video_on)
		memcpy(f->video_conv, conv, sizeof f->video_conv);

	if (f->video_on) {
		if (xpsb_frame_map(f, XPSB_BUF_USSE)) goto fail;
		vid_dw = xpsb_usse_video(f->bo[XPSB_BUF_USSE].cpu, fourcc);
		ret = !vid_dw ||
		      xpsb_usse_video_pa(f->bo[XPSB_BUF_USSE].cpu, fourcc,
					 XPSB_VID_SRC_PA);
		xpsb_frame_unmap(f, XPSB_BUF_USSE);
		if (ret) { errno = EINVAL; goto fail; }
	}

	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) goto fail;
	h = f->bo[XPSB_BUF_HEAP].cpu;
	xpsb_heap_set_video(h, f->video_on ? f->video_conv : NULL);
	xpsb_heap_set_frag_use(h, f->video_on ? XPSB_USSE_VID_OFF : 0);
	ret = frame_write_sec_pds(f, h);
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);
	if (ret) goto fail;

	f->rcfg.frag_use_off = f->video_on ? XPSB_USSE_VID_OFF : 0;
	/* What the emitter wrote, which it reports, rather than the whole
	 * slot: the reservation names the program the USE register has to
	 * cover, and reserving the slot claimed more of the window than the
	 * program occupies. */
	f->rcfg.frag_use_size = f->video_on ? vid_dw * 4u : 0;
	return write_relocs(f);
fail:
	ret = errno;
	f->video_on = prev;
	errno = ret;
	return -1;
}

int xpsb_frame_set_blend(struct xpsb_frame *f, int on)
{
	uint32_t slot[XPSB_USSE_SLOT_DW];

	if (on) {
		if (f->blend_op < 0) { errno = EINVAL; return -1; }
		return xpsb_frame_set_composite(f, f->blend_op, &f->blend_flags);
	}

	xpsb_usse_default_frag(slot);
	if (frame_write_frag(f, slot)) return -1;

	if (xpsb_frame_map(f, XPSB_BUF_HEAP)) return -1;
	xpsb_heap_set_blend(f->bo[XPSB_BUF_HEAP].cpu, 0);
	xpsb_frame_unmap(f, XPSB_BUF_HEAP);

	f->blend = 0;
	return 0;
}

int xpsb_frame_submit(struct xpsb_frame *f)
{
	struct bo_op_arg vlist[XPSB_FRAME_NBUF + XPSB_NTEX_MAX - 1];
	int talist[XPSB_FRAME_NBUF + XPSB_NTEX_MAX - 1];
	uint64_t tavf[XPSB_FRAME_NBUF + XPSB_NTEX_MAX - 1];
	uint64_t tavm[XPSB_FRAME_NBUF + XPSB_NTEX_MAX - 1];
	unsigned nlist = XPSB_FRAME_NBUF + f->rcfg.ntex - 1, i;
	struct psb_cmdbuf_arg ca;
	struct fence_arg fa;

	/* Sampled units past the first extend the TA list, so their relocations
	 * can name validate position 8 upwards; they place like buffer 7. */
	for (i = 0; i < nlist; i++) {
		talist[i] = i < XPSB_FRAME_NBUF ? xpsb_ta_list[i] : (int)i;
		tavf[i] = i < XPSB_FRAME_NBUF ? xpsb_frame_bufs[i].vflags : 0;
		tavm[i] = i < XPSB_FRAME_NBUF ? xpsb_frame_bufs[i].vmask : 0;
	}
	build_list(f, vlist, talist, nlist, tavf, tavm);
	memset(&fa, 0, sizeof fa); memset(&ca, 0, sizeof ca);
	ca.engine = XPSB_TA_ENGINE; ca.ta_flags = XPSB_TA_TAFLAGS;
	ca.cmdbuf_handle = f->bo[XPSB_BUF_CMD].handle;
	ca.cmdbuf_offset = XPSB_TA_CMD_OFF; ca.cmdbuf_size = f->ncmd;
	ca.ta_handle = f->bo[XPSB_BUF_CMD].handle;
	ca.ta_offset = XPSB_TA_TA_OFF; ca.ta_size = f->nta;
	ca.oom_handle = f->bo[XPSB_BUF_CMD].handle;
	ca.oom_offset = XPSB_TA_OOM_OFF; ca.oom_size = f->noom;
	ca.reloc_handle = f->relbo.handle; ca.reloc_offset = XPSB_TA_RELOC_OFF;
	ca.num_relocs = f->nta_reloc;
	ca.buffer_list = (uint64_t)(uintptr_t)&vlist[0];
	ca.scene_arg = (uint64_t)(uintptr_t)&f->scene;
	ca.fence_arg = (uint64_t)(uintptr_t)&fa;
	if (drm_call(f->fd, IOC_PSB_CMDBUF, &ca)) return -1;
	if (fa.handle && fa.handle != ~0u) {
		drm_call(f->fd, IOC_FENCE_WAIT, &fa);
		drm_call(f->fd, IOC_FENCE_UNREF, &fa);
	}

	build_list(f, vlist, xpsb_raster_list, XPSB_RAS_LIST_LEN,
		   xpsb_raster_vflags, xpsb_raster_vmask);
	memset(&fa, 0, sizeof fa); memset(&ca, 0, sizeof ca);
	ca.engine = XPSB_RAS_ENGINE; ca.ta_flags = XPSB_RAS_TAFLAGS;
	ca.cmdbuf_handle = f->bo[XPSB_BUF_CMD].handle;
	ca.cmdbuf_offset = XPSB_RAS_CMD_OFF; ca.cmdbuf_size = f->nras;
	ca.ta_handle = f->bo[XPSB_BUF_CMD].handle;
	ca.ta_offset = XPSB_RAS_TA_OFF; ca.ta_size = XPSB_RAS_TA_SIZE;
	ca.oom_handle = f->bo[XPSB_BUF_CMD].handle;
	ca.oom_offset = XPSB_RAS_OOM_OFF; ca.oom_size = XPSB_RAS_OOM_SIZE;
	ca.reloc_handle = f->relbo.handle; ca.reloc_offset = XPSB_RAS_RELOC_OFF;
	ca.num_relocs = f->nras_reloc;
	ca.buffer_list = (uint64_t)(uintptr_t)&vlist[0];
	ca.fence_arg = (uint64_t)(uintptr_t)&fa;
	if (drm_call(f->fd, IOC_PSB_CMDBUF, &ca)) return -1;
	if (fa.handle && fa.handle != ~0u) {
		drm_call(f->fd, IOC_FENCE_WAIT, &fa);
		drm_call(f->fd, IOC_FENCE_UNREF, &fa);
	}
	return 0;
}

int xpsb_frame_readback(struct xpsb_frame *f, void *dst, uint32_t dst_stride)
{
	const char *src;
	char *d = dst;
	uint32_t row = (uint32_t)f->w * 4, src_stride = f->stride * 4;
	int y;

	if (!dst_stride) dst_stride = row;
	if (f->vhandle[XPSB_BUF_RT] != f->bo[XPSB_BUF_RT].handle) {
		errno = EINVAL;			/* a caller-owned destination */
		return -1;
	}
	if (xpsb_frame_map(f, XPSB_BUF_RT)) return -1;
	/* GPU memory is uncached, so pull whole rows rather than pixels: at
	 * 512x512 that is 0.7 s of user time over 60 frames against 7.9 s. */
	src = f->bo[XPSB_BUF_RT].cpu;
	for (y = 0; y < f->h; y++)
		memcpy(d + (size_t)y * dst_stride,
		       src + (size_t)y * src_stride, row);
	xpsb_frame_unmap(f, XPSB_BUF_RT);
	return 0;
}
