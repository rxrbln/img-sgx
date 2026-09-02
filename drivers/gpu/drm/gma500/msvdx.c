// SPDX-License-Identifier: GPL-2.0-only
/*
 * MSVDX/VXD video decode: bringing the block up and running the host/firmware
 * message ring.
 *
 * The sequence is the vendor's, from the GPL driver that shipped against this
 * machine's msvdx_fw.bin (upstream/src/psb-kernel-source_4.42.0-0ubuntu2~1010um5/
 * psb-kernel-source/psb_msvdxinit.c and psb_msvdx.c): clocks on, MMU
 * bypass off, RENDEC pointed at two buffers and initialised, firmware
 * uploaded into the MTX's code and data RAM and read back, the communication
 * area zeroed, the program counter set and the thread started, then wait for
 * the firmware to write its signature.
 *
 * What is different here, and deliberately: no interrupt line. The host
 * interrupt stays masked and the message pump polls MSVDX_INTERRUPT_STATUS,
 * which still latches - the same thing psb_poll_mtx_irq() does during the
 * vendor's own bring-up. A decode is synchronous either way, and this keeps
 * the block out of the display driver's shared interrupt path until there is
 * hardware evidence that the rest of it works.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/slab.h>

#include <asm/cacheflush.h>

#include <drm/drm_cache.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_print.h>

#include "psb_drv.h"
#include "msvdx.h"
#include "msvdx_drm.h"
#include "msvdx_msg.h"
#include "msvdx_reg.h"

#define MSVDX_FW_NAME		"msvdx_fw.bin"

/* The vendor polls a register a thousand times at 100 us (psb_msvdxinit.c:51-70).
 * Kept, because the firmware's signature genuinely takes a while to appear. */
#define MSVDX_POLL_COUNT	1000
#define MSVDX_POLL_DELAY_US	100

static u32 msvdx_rd(struct msvdx_device *m, u32 off)
{
	return ioread32(m->regs + off);
}

static void msvdx_wr(struct msvdx_device *m, u32 val, u32 off)
{
	iowrite32(val, m->regs + off);
}

static int msvdx_wait_reg(struct msvdx_device *m, u32 off, u32 want, u32 mask)
{
	unsigned int i;

	for (i = 0; i < MSVDX_POLL_COUNT; i++) {
		if ((msvdx_rd(m, off) & mask) == want)
			return 0;
		udelay(MSVDX_POLL_DELAY_US);
	}
	return -ETIMEDOUT;
}

/* ---------------------------------------------------------------- the MMU */

/*
 * The decoder's MMU takes the same two-level, 1024-entry, 4 KiB-page tables
 * the SGX's does - the vendor drove both from one psb_mmu.c and handed the
 * decoder the same page directory - so the entry encoding comes from
 * sgx_mmu.h rather than being derived again. What differs is who points the
 * hardware at the directory: for the SGX the host writes a base register, for
 * the decoder the directory's physical address travels in every message.
 */
static void msvdx_flush_range(void *p, size_t n)
{
	clflush_cache_range(p, n);
}

static int msvdx_mmu_init(struct sgx_mmu *mmu)
{
	memset(mmu, 0, sizeof(*mmu));
	/* The directory's address goes into a 32-bit message field and every
	 * page table entry is a 32-bit frame number, so nothing here may sit
	 * above 4 GiB. */
	mmu->pd = (u32 *)get_zeroed_page(GFP_KERNEL | __GFP_DMA32);
	if (!mmu->pd)
		return -ENOMEM;
	mmu->pd_phys = virt_to_phys(mmu->pd);
	if ((u64)mmu->pd_phys >> 32) {
		free_page((unsigned long)mmu->pd);
		mmu->pd = NULL;
		return -ENOMEM;
	}
	msvdx_flush_range(mmu->pd, PAGE_SIZE);
	return 0;
}

static void msvdx_mmu_fini(struct sgx_mmu *mmu)
{
	unsigned int i;

	for (i = 0; i < SGX_MMU_PDES; i++)
		if (mmu->pt[i])
			free_page((unsigned long)mmu->pt[i]);
	if (mmu->pd)
		free_page((unsigned long)mmu->pd);
	memset(mmu, 0, sizeof(*mmu));
}

static u32 *msvdx_mmu_table(struct sgx_mmu *mmu, u64 va)
{
	unsigned int pde = sgx_mmu_pde_of(va);
	u32 *pt;

	if (mmu->pt[pde])
		return mmu->pt[pde];

	pt = (u32 *)get_zeroed_page(GFP_KERNEL | __GFP_DMA32);
	if (!pt)
		return NULL;
	if ((u64)virt_to_phys(pt) >> 32) {
		free_page((unsigned long)pt);
		return NULL;
	}
	msvdx_flush_range(pt, PAGE_SIZE);
	mmu->pt[pde] = pt;
	mmu->pd[pde] = ((u32)(virt_to_phys(pt) >> SGX_PTE_SHIFT) << SGX_PTE_SHIFT) |
		       SGX_PTE_VALID;
	msvdx_flush_range(&mmu->pd[pde], sizeof(mmu->pd[pde]));
	return pt;
}

static struct page **msvdx_obj_pages(struct drm_gem_object *obj)
{
	return to_drm_gem_shmem_obj(obj)->pages;
}

static int msvdx_mmu_map(struct sgx_mmu *mmu, struct drm_gem_object *obj,
			 u64 gpu_va, u64 offset, u64 size, bool read_only,
			 bool unmap)
{
	struct page **pages = msvdx_obj_pages(obj);
	u64 i, n = size >> SGX_PTE_SHIFT;

	if (!unmap && !pages)
		return -EINVAL;

	/* The pages are write-combining for userspace but still cached in the
	 * kernel's direct map; a line written back later lands on top of what
	 * the decoder read. The SGX side learned this the hard way. */
	if (!unmap)
		drm_clflush_pages(&pages[offset >> SGX_PTE_SHIFT], n);

	for (i = 0; i < n; i++) {
		u64 va = gpu_va + (i << SGX_PTE_SHIFT);
		u32 *pt = msvdx_mmu_table(mmu, va);
		unsigned int idx = sgx_mmu_pte_of(va);

		if (!pt)
			return -ENOMEM;
		if (unmap)
			pt[idx] = 0;
		else
			pt[idx] = sgx_mmu_pte(page_to_pfn(pages[(offset >> SGX_PTE_SHIFT) + i]),
					      read_only ? 0x2 : 0);
		msvdx_flush_range(&pt[idx], sizeof(pt[idx]));
	}
	return 0;
}

/* ------------------------------------------------------------- the address
 * space bookkeeping */

static struct msvdx_binding *msvdx_find(struct msvdx_file *mf, u64 va, u64 size)
{
	struct msvdx_binding *b;

	if (!size)
		return NULL;
	list_for_each_entry(b, &mf->bindings, head)
		if (va >= b->gpu_va && size <= b->size &&
		    va - b->gpu_va <= b->size - size)
			return b;
	return NULL;
}

static bool msvdx_overlaps(struct msvdx_file *mf, u64 va, u64 size)
{
	struct msvdx_binding *b;

	list_for_each_entry(b, &mf->bindings, head)
		if (va < b->gpu_va + b->size && b->gpu_va < va + size)
			return true;
	return false;
}

/* ------------------------------------------------------------ the firmware */

static void msvdx_mtx_write_core_reg(struct msvdx_device *m, u32 reg, u32 val)
{
	msvdx_wr(m, val, MSVDX_MTX_REGISTER_READ_WRITE_DATA);
	msvdx_wr(m, reg & ~(MSVDX_MTX_RW_REQ_RNW | MSVDX_MTX_RW_REQ_DREADY),
		 MSVDX_MTX_REGISTER_READ_WRITE_REQUEST);
	msvdx_wait_reg(m, MSVDX_MTX_REGISTER_READ_WRITE_REQUEST,
		       MSVDX_MTX_RW_REQ_DREADY, MSVDX_MTX_RW_REQ_DREADY);
}

/* Walk the MTX's RAM banks writing, or reading back and comparing, one word at
 * a time. The bank id changes with the address, which is why the control
 * register is rewritten whenever it does (psb_msvdxinit.c:121-168). */
static int msvdx_ram_xfer(struct msvdx_device *m, u32 mem, u32 bank_size,
			  u32 addr, unsigned int words, const u32 *data,
			  bool verify)
{
	u32 saved = msvdx_rd(m, MSVDX_MTX_RAM_ACCESS_CONTROL);
	u32 cur_bank = ~0u;
	unsigned int i;
	int ret = 0;

	if (msvdx_wait_reg(m, MSVDX_MTX_RAM_ACCESS_STATUS, 1, ~0u))
		return -ETIMEDOUT;

	for (i = 0; i < words; i++) {
		u32 bank = mem + (addr / bank_size);

		if (bank != cur_bank) {
			u32 ctrl = (bank << MSVDX_MTX_RAM_ACC_MCMID_SHIFT) |
				   ((addr >> 2) << MSVDX_MTX_RAM_ACC_ADDR_SHIFT) |
				   MSVDX_MTX_RAM_ACC_MCMAI |
				   (verify ? MSVDX_MTX_RAM_ACC_MCMR : 0);

			msvdx_wr(m, ctrl, MSVDX_MTX_RAM_ACCESS_CONTROL);
			cur_bank = bank;
		}
		addr += 4;

		if (!verify)
			msvdx_wr(m, data[i], MSVDX_MTX_RAM_ACCESS_DATA_TRANSFER);
		if (msvdx_wait_reg(m, MSVDX_MTX_RAM_ACCESS_STATUS, 1, ~0u)) {
			ret = -ETIMEDOUT;
			break;
		}
		if (verify &&
		    msvdx_rd(m, MSVDX_MTX_RAM_ACCESS_DATA_TRANSFER) != data[i]) {
			DRM_ERROR("msvdx: firmware readback differs at word %u\n", i);
			ret = -EIO;
			break;
		}
	}
	msvdx_wr(m, saved, MSVDX_MTX_RAM_ACCESS_CONTROL);
	return ret;
}

static void msvdx_comms_reset(struct msvdx_device *m)
{
	u32 flags = m->rev >= MSVDX_POULSBO_D1 ? MSVDX_NODE_FLAGS_D1
					       : MSVDX_NODE_FLAGS_D0;

	msvdx_wr(m, flags, MSVDX_COMMS_OFFSET_FLAGS);
	msvdx_wr(m, 0, MSVDX_COMMS_MSG_COUNTER);
	msvdx_wr(m, 0, MSVDX_COMMS_SIGNATURE);
	msvdx_wr(m, 0, MSVDX_COMMS_TO_HOST_RD_INDEX);
	msvdx_wr(m, 0, MSVDX_COMMS_TO_HOST_WRT_INDEX);
	msvdx_wr(m, 0, MSVDX_COMMS_TO_MTX_RD_INDEX);
	msvdx_wr(m, 0, MSVDX_COMMS_TO_MTX_WRT_INDEX);
	msvdx_wr(m, 0, MSVDX_COMMS_FW_STATUS);
}

static int msvdx_load_fw(struct msvdx_device *m)
{
	const struct firmware *raw = NULL;
	const struct msvdx_fw_header *hdr;
	const u32 *text, *data;
	u32 bank_size;
	int ret;

	ret = request_firmware(&raw, MSVDX_FW_NAME, m->ddev->dev);
	if (ret) {
		DRM_INFO("msvdx: no " MSVDX_FW_NAME " (%d); decode unavailable\n",
			 ret);
		return ret;
	}

	hdr = (const struct msvdx_fw_header *)raw->data;
	if (msvdx_fw_header_bad(hdr, raw->size)) {
		DRM_ERROR("msvdx: " MSVDX_FW_NAME " is not a version %d image of %zu bytes\n",
			  MSVDX_FW_VERSION, raw->size);
		ret = -EINVAL;
		goto out;
	}

	msvdx_wr(m, MSVDX_MTX_SOFT_RESET_BIT, MSVDX_MTX_SOFT_RESET);
	msvdx_comms_reset(m);

	bank_size = 1u << (((msvdx_rd(m, MSVDX_MTX_RAM_BANK) &
			     MSVDX_MTX_RAM_BANK_SIZE_MASK) >>
			    MSVDX_MTX_RAM_BANK_SIZE_SHIFT) + 2);
	if (!bank_size) {
		ret = -EIO;
		goto out;
	}

	text = (const u32 *)(raw->data + sizeof(*hdr));
	data = text + hdr->text_size;

	ret = msvdx_ram_xfer(m, MSVDX_MTX_CORE_CODE_MEM, bank_size,
			     MSVDX_MTX_PC_START - MSVDX_MTX_CODE_BASE,
			     hdr->text_size, text, false);
	if (!ret)
		ret = msvdx_ram_xfer(m, MSVDX_MTX_CORE_DATA_MEM, bank_size,
				     hdr->data_location - MSVDX_MTX_DATA_BASE,
				     hdr->data_size, data, false);
	if (!ret)
		ret = msvdx_ram_xfer(m, MSVDX_MTX_CORE_CODE_MEM, bank_size,
				     MSVDX_MTX_PC_START - MSVDX_MTX_CODE_BASE,
				     hdr->text_size, text, true);
	if (!ret)
		ret = msvdx_ram_xfer(m, MSVDX_MTX_CORE_DATA_MEM, bank_size,
				     hdr->data_location - MSVDX_MTX_DATA_BASE,
				     hdr->data_size, data, true);
	if (ret)
		goto out;

	msvdx_mtx_write_core_reg(m, MSVDX_MTX_PC, MSVDX_MTX_PC_START);
	msvdx_wr(m, MSVDX_MTX_ENABLE_BIT, MSVDX_MTX_ENABLE);

	ret = msvdx_wait_reg(m, MSVDX_COMMS_SIGNATURE,
			     MSVDX_COMMS_SIGNATURE_VALUE, ~0u);
	if (ret)
		DRM_ERROR("msvdx: firmware started but never signed on\n");
out:
	release_firmware(raw);
	return ret;
}

/* ------------------------------------------------------------ the ring */

/*
 * Post one message. From psb_mtx_send() (psb_msvdx.c:329-404), with the
 * vendor's two BUG_ON()s turned into refusals - a full ring is a caller's
 * mistake, not a reason to take the machine down.
 */
static int msvdx_mtx_send(struct msvdx_device *m, const u32 *msg)
{
	unsigned int words = msvdx_msg_words(msvdx_msg_size(msg));
	unsigned int rd, wr, pad, i;

	if (!words || words > MSVDX_NUM_WORDS_MTX_BUF)
		return -EINVAL;

	/* The ring is in VEC local RAM, which is not readable with the clocks
	 * off (psb_msvdx.c:337-338). */
	msvdx_wr(m, MSVDX_CLK_ENABLE_ALL, MSVDX_MAN_CLK_ENABLE);

	rd = msvdx_rd(m, MSVDX_COMMS_TO_MTX_RD_INDEX);
	wr = msvdx_rd(m, MSVDX_COMMS_TO_MTX_WRT_INDEX);
	if (rd >= MSVDX_NUM_WORDS_MTX_BUF || wr >= MSVDX_NUM_WORDS_MTX_BUF)
		return -EIO;

	pad = msvdx_ring_pad_words(wr, MSVDX_NUM_WORDS_MTX_BUF, words);
	if (pad) {
		u32 padmsg[2];

		/* Filling the tail while the read index is at zero would leave
		 * write == read, which the firmware reads as an empty ring. */
		if (!rd || !msvdx_ring_fits(rd, wr, MSVDX_NUM_WORDS_MTX_BUF,
					    pad + words))
			return -EBUSY;
		/* A padding message is a header and nothing else, so only its
		 * first word carries anything. */
		msvdx_pad_msg_build(padmsg, pad << 2);
		for (i = 0; i < pad; i++, wr++)
			msvdx_wr(m, i ? 0 : padmsg[0],
				 MSVDX_COMMS_TO_MTX_BUF + (wr << 2));
		wr = 0;
		msvdx_wr(m, wr, MSVDX_COMMS_TO_MTX_WRT_INDEX);
	}

	if (!msvdx_ring_fits(rd, wr, MSVDX_NUM_WORDS_MTX_BUF, words))
		return -EBUSY;

	for (i = 0; i < words; i++) {
		msvdx_wr(m, msg[i], MSVDX_COMMS_TO_MTX_BUF + (wr << 2));
		if (++wr == MSVDX_NUM_WORDS_MTX_BUF)
			wr = 0;
	}
	msvdx_wr(m, wr, MSVDX_COMMS_TO_MTX_WRT_INDEX);

	msvdx_wr(m, MSVDX_CLK_ENABLE_ALL, MSVDX_MAN_CLK_ENABLE);
	msvdx_wr(m, 1, MSVDX_MTX_KICKI);
	return 0;
}

/* Read one message off the to-host ring, or -EAGAIN if it is empty. */
static int msvdx_mtx_recv(struct msvdx_device *m, u32 *msg, unsigned int max)
{
	unsigned int rd, wr, words, i;

	rd = msvdx_rd(m, MSVDX_COMMS_TO_HOST_RD_INDEX);
	wr = msvdx_rd(m, MSVDX_COMMS_TO_HOST_WRT_INDEX);
	if (rd == wr)
		return -EAGAIN;
	if (rd >= MSVDX_NUM_WORDS_HOST_BUF || wr >= MSVDX_NUM_WORDS_HOST_BUF)
		return -EIO;

	msg[0] = msvdx_rd(m, MSVDX_COMMS_TO_HOST_BUF + (rd << 2));
	words = msvdx_msg_words(msvdx_msg_size(msg));
	if (!words || words > max)
		return -EIO;
	if (++rd >= MSVDX_NUM_WORDS_HOST_BUF)
		rd = 0;

	for (i = 1; i < words; i++) {
		msg[i] = msvdx_rd(m, MSVDX_COMMS_TO_HOST_BUF + (rd << 2));
		if (++rd >= MSVDX_NUM_WORDS_HOST_BUF)
			rd = 0;
	}
	msvdx_wr(m, rd, MSVDX_COMMS_TO_HOST_RD_INDEX);
	return 0;
}

/*
 * Wait for the firmware to say something.
 *
 * The host interrupt line is masked, so this polls the status register the way
 * psb_poll_mtx_irq() does; the MTX bit is cleared as soon as it is seen
 * because it is the ring, not the bit, that carries the message.
 */
static int msvdx_wait_msg(struct msvdx_device *m, u32 *msg, unsigned int max,
			  unsigned long end)
{
	for (;;) {
		u32 stat = msvdx_rd(m, MSVDX_INTERRUPT_STATUS);
		int ret;

		if (stat & MSVDX_INT_MMU_FAULT_MASK) {
			msvdx_wr(m, stat, MSVDX_INTERRUPT_CLEAR);
			DRM_ERROR("msvdx: MMU fault, status %08x\n", stat);
			return -EFAULT;
		}
		if (stat & MSVDX_INT_MTX_MASK)
			msvdx_wr(m, MSVDX_INT_MTX_MASK, MSVDX_INTERRUPT_CLEAR);

		ret = msvdx_mtx_recv(m, msg, max);
		if (ret != -EAGAIN)
			return ret;
		if (time_after(jiffies, end))
			return -ETIMEDOUT;
		usleep_range(100, 200);
	}
}

static unsigned long msvdx_deadline(unsigned int timeout_ms)
{
	return jiffies + msecs_to_jiffies(timeout_ms ?: 1000);
}

/* A decode ends on one of these; anything else the firmware says on the way -
 * an ACK, a test response - is not the answer to this command. */
static bool msvdx_is_reply(unsigned int id)
{
	switch (id) {
	case MSVDX_MSGID_CMD_COMPLETED:
	case MSVDX_MSGID_CMD_COMPLETED_BATCH:
	case MSVDX_MSGID_CMD_FAILED:
	case MSVDX_MSGID_CMD_UNSUPPORTED:
	case MSVDX_MSGID_CMD_HW_PANIC:
	case MSVDX_MSGID_DEBLOCK_REQUIRED:
		return true;
	}
	return false;
}

/* ------------------------------------------------------------- per file */

static struct msvdx_file *msvdx_file_find(struct msvdx_device *m,
					  struct drm_file *file)
{
	struct msvdx_file *mf;

	list_for_each_entry(mf, &m->files, head)
		if (mf->file == file)
			return mf;
	return NULL;
}

static int msvdx_rendec_bind(struct msvdx_device *m, struct msvdx_file *mf)
{
	int ret;

	/* The RENDEC base registers are written once, so their addresses have
	 * to translate in every directory the firmware is ever given. */
	ret = msvdx_mmu_map(&mf->mmu, m->ccb0, MSVDX_VM_RENDEC_A, 0,
			    MSVDX_RENDEC_A_SIZE, false, false);
	if (ret)
		return ret;
	ret = msvdx_mmu_map(&mf->mmu, m->ccb1, MSVDX_VM_RENDEC_B, 0,
			    MSVDX_RENDEC_B_SIZE, false, false);
	if (ret)
		return ret;
	mf->rendec_bound = true;
	return 0;
}

static struct msvdx_file *msvdx_file_get(struct drm_device *dev,
					 struct drm_file *file)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct msvdx_device *m = dev_priv->msvdx;
	struct msvdx_file *mf;

	if (!m || !m->hw_up)
		return ERR_PTR(-ENODEV);

	mutex_lock(&m->files_lock);
	mf = msvdx_file_find(m, file);
	if (mf)
		goto out;

	mf = kzalloc(sizeof(*mf), GFP_KERNEL);
	if (!mf) {
		mf = ERR_PTR(-ENOMEM);
		goto out;
	}
	mf->file = file;
	mutex_init(&mf->lock);
	INIT_LIST_HEAD(&mf->bindings);
	if (msvdx_mmu_init(&mf->mmu)) {
		kfree(mf);
		mf = ERR_PTR(-ENOMEM);
		goto out;
	}
	if (msvdx_rendec_bind(m, mf)) {
		msvdx_mmu_fini(&mf->mmu);
		kfree(mf);
		mf = ERR_PTR(-ENOMEM);
		goto out;
	}
	list_add(&mf->head, &m->files);
out:
	mutex_unlock(&m->files_lock);
	return mf;
}

static void msvdx_file_free(struct msvdx_file *mf)
{
	struct msvdx_binding *b, *tmp;

	list_for_each_entry_safe(b, tmp, &mf->bindings, head) {
		msvdx_mmu_map(&mf->mmu, b->obj, b->gpu_va, b->offset, b->size,
			      b->read_only, true);
		drm_gem_shmem_unpin(to_drm_gem_shmem_obj(b->obj));
		drm_gem_object_put(b->obj);
		list_del(&b->head);
		kfree(b);
	}
	msvdx_mmu_fini(&mf->mmu);
	mutex_destroy(&mf->lock);
	kfree(mf);
}

void msvdx_file_release(struct drm_device *dev, struct drm_file *file)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct msvdx_device *m = dev_priv->msvdx;
	struct msvdx_file *mf;

	if (!m)
		return;
	mutex_lock(&m->files_lock);
	mf = msvdx_file_find(m, file);
	if (mf)
		list_del(&mf->head);
	mutex_unlock(&m->files_lock);
	if (mf)
		msvdx_file_free(mf);
}

/* ------------------------------------------------------------- the ioctls */

int msvdx_ioctl_get_param(struct drm_device *dev, void *data,
			  struct drm_file *file)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct msvdx_device *m = dev_priv->msvdx;
	struct drm_msvdx_get_param *args = data;

	if (!m)
		return -ENODEV;
	if (args->pad)
		return -EINVAL;

	switch (args->param) {
	case MSVDX_PARAM_REVISION:
		args->value = m->rev;
		return 0;
	case MSVDX_PARAM_FW_LOADED:
		args->value = m->fw_loaded;
		return 0;
	case MSVDX_PARAM_STANDARDS:
		/* Empty, and it will stay empty until the per-slice command
		 * stream for a standard is established rather than copied. */
		args->value = MSVDX_STANDARDS_SUPPORTED;
		return 0;
	case MSVDX_PARAM_VM_START:
		args->value = MSVDX_VM_USER_START;
		return 0;
	case MSVDX_PARAM_VM_SIZE:
		args->value = MSVDX_VM_USER_SIZE;
		return 0;
	}
	return -EINVAL;
}

int msvdx_ioctl_vm_bind(struct drm_device *dev, void *data,
			struct drm_file *file)
{
	struct drm_msvdx_vm_bind *args = data;
	struct msvdx_file *mf;
	struct msvdx_binding *b, *tmp;
	struct drm_gem_object *obj;
	int ret;

	if (args->flags & ~(u32)(MSVDX_BIND_UNBIND | MSVDX_BIND_READ_ONLY))
		return -EINVAL;
	if (!args->size || (args->size | args->gpu_va | args->offset) & (PAGE_SIZE - 1))
		return -EINVAL;
	if (args->gpu_va < MSVDX_VM_USER_START ||
	    args->size > MSVDX_VM_USER_SIZE ||
	    args->gpu_va - MSVDX_VM_USER_START > MSVDX_VM_USER_SIZE - args->size)
		return -EINVAL;

	mf = msvdx_file_get(dev, file);
	if (IS_ERR(mf))
		return PTR_ERR(mf);

	mutex_lock(&mf->lock);

	if (args->flags & MSVDX_BIND_UNBIND) {
		ret = -ENOENT;
		list_for_each_entry_safe(b, tmp, &mf->bindings, head) {
			if (b->gpu_va != args->gpu_va)
				continue;
			msvdx_mmu_map(&mf->mmu, b->obj, b->gpu_va, b->offset,
				      b->size, b->read_only, true);
			drm_gem_shmem_unpin(to_drm_gem_shmem_obj(b->obj));
			drm_gem_object_put(b->obj);
			list_del(&b->head);
			kfree(b);
			ret = 0;
			break;
		}
		goto out;
	}

	if (msvdx_overlaps(mf, args->gpu_va, args->size)) {
		ret = -EBUSY;
		goto out;
	}

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj) {
		ret = -ENOENT;
		goto out;
	}
	if (args->offset > obj->size || obj->size - args->offset < args->size) {
		ret = -EINVAL;
		goto out_put;
	}
	ret = drm_gem_shmem_pin(to_drm_gem_shmem_obj(obj));
	if (ret)
		goto out_put;

	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b) {
		ret = -ENOMEM;
		goto out_unpin;
	}
	b->obj = obj;
	b->gpu_va = args->gpu_va;
	b->offset = args->offset;
	b->size = args->size;
	b->read_only = args->flags & MSVDX_BIND_READ_ONLY;

	ret = msvdx_mmu_map(&mf->mmu, obj, b->gpu_va, b->offset, b->size,
			    b->read_only, false);
	if (ret) {
		kfree(b);
		goto out_unpin;
	}
	list_add(&b->head, &mf->bindings);
	mutex_unlock(&mf->lock);
	return 0;

out_unpin:
	drm_gem_shmem_unpin(to_drm_gem_shmem_obj(obj));
out_put:
	drm_gem_object_put(obj);
out:
	mutex_unlock(&mf->lock);
	return ret;
}

int msvdx_ioctl_ping(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct msvdx_device *m = dev_priv->msvdx;
	struct drm_msvdx_ping *args = data;
	u32 msg[MSVDX_NUM_WORDS_HOST_BUF];
	u32 out[2] = { 0, 0 };
	int ret;

	if (!m || !m->hw_up || !m->fw_loaded)
		return -ENODEV;
	if (args->flags || args->pad)
		return -EINVAL;

	msvdx_test_msg_build(out);

	mutex_lock(&m->lock);
	ret = msvdx_mtx_send(m, out);
	if (!ret)
		ret = msvdx_wait_msg(m, msg, ARRAY_SIZE(msg),
				     msvdx_deadline(args->timeout_ms));
	mutex_unlock(&m->lock);
	if (ret)
		return ret;

	args->reply_id = msvdx_msg_id(msg);
	return 0;
}

/*
 * One slice.
 *
 * Everything this refuses, it refuses because getting it wrong produces a
 * picture rather than an error. The standard is checked against what the
 * driver has established programming for - nothing, today - so a caller
 * cannot get a decode out of this by supplying an operating mode it read off
 * a capture.
 */
int msvdx_ioctl_decode(struct drm_device *dev, void *data,
		       struct drm_file *file)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct msvdx_device *m = dev_priv->msvdx;
	struct drm_msvdx_decode *args = data;
	struct msvdx_render_params p = {};
	struct msvdx_file *mf;
	u32 msg[MSVDX_NUM_WORDS_HOST_BUF];
	u32 out[MSVDX_RENDER_MSG_SIZE / 4];
	int ret;

	if (!m || !m->hw_up || !m->fw_loaded)
		return -ENODEV;
	if (args->flags || args->pad || args->pad2)
		return -EINVAL;
	if (!args->operating_mode)
		return -EINVAL;
	if (args->standard > MSVDX_STD_VC1)
		return -EINVAL;

	/* MSVDX_PARAM_STANDARDS reports the same mask, so a caller that asked
	 * first is never surprised here. */
	if (!(BIT(args->standard) & MSVDX_STANDARDS_SUPPORTED))
		return -EOPNOTSUPP;

	mf = msvdx_file_get(dev, file);
	if (IS_ERR(mf))
		return PTR_ERR(mf);

	mutex_lock(&mf->lock);
	/* The firmware dereferences this; if it is not mapped the decoder
	 * walks into an MMU fault instead of decoding. */
	if (!msvdx_find(mf, args->lldma_gpu_va, (u64)args->lldma_words << 2)) {
		mutex_unlock(&mf->lock);
		return -EINVAL;
	}

	p.buffer_size = args->lldma_words;
	p.mmu_ptd = (u32)mf->mmu.pd_phys | MSVDX_MMUPTD_INVALIDATE;
	p.lldma_va = (u32)args->lldma_gpu_va;
	p.context = args->context;
	p.operating_mode = args->operating_mode;
	p.first_mb_in_slice = args->first_mb_in_slice;
	p.last_mb_in_frame = args->last_mb_in_frame;
	p.flags = MSVDX_RENDER_HOST_INT;
	mutex_unlock(&mf->lock);

	mutex_lock(&m->lock);
	p.fence = ++m->fence_next;
	if (msvdx_render_msg_build(out, &p)) {
		mutex_unlock(&m->lock);
		return -EINVAL;
	}
	ret = msvdx_mtx_send(m, out);
	if (!ret) {
		unsigned long end = msvdx_deadline(args->timeout_ms);

		do {
			ret = msvdx_wait_msg(m, msg, ARRAY_SIZE(msg), end);
		} while (!ret && !msvdx_is_reply(msvdx_msg_id(msg)));
	}
	mutex_unlock(&m->lock);

	if (ret == -ETIMEDOUT) {
		args->status = MSVDX_DECODE_TIMEOUT;
		return 0;
	}
	if (ret)
		return ret;

	args->fw_msg_id = msvdx_msg_id(msg);
	switch (args->fw_msg_id) {
	case MSVDX_MSGID_CMD_COMPLETED:
	case MSVDX_MSGID_CMD_COMPLETED_BATCH:
		/* A completion for another fence is not this one's answer. */
		if (msvdx_completed_fence(msg) != p.fence) {
			args->status = MSVDX_DECODE_FAILED;
			break;
		}
		args->status = MSVDX_DECODE_COMPLETED;
		break;
	case MSVDX_MSGID_CMD_HW_PANIC:
		args->status = MSVDX_DECODE_PANIC;
		args->irq_status = msvdx_failed_irqstatus(msg);
		break;
	default:
		args->status = MSVDX_DECODE_FAILED;
		args->irq_status = msvdx_failed_irqstatus(msg);
		break;
	}
	return 0;
}

/* --------------------------------------------------------------- bring-up */

static int msvdx_alloc_ccb(struct drm_device *dev, struct drm_gem_object **out,
			   size_t size)
{
	struct drm_gem_shmem_object *shmem;
	int ret;

	shmem = drm_gem_shmem_create(dev, size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);
	if (shmem->base.filp)
		mapping_set_gfp_mask(shmem->base.filp->f_mapping,
				     GFP_KERNEL | __GFP_DMA32);
	ret = drm_gem_shmem_pin(shmem);
	if (ret) {
		drm_gem_object_put(&shmem->base);
		return ret;
	}
	*out = &shmem->base;
	return 0;
}

static void msvdx_free_ccb(struct drm_gem_object **obj)
{
	if (!*obj)
		return;
	drm_gem_shmem_unpin(to_drm_gem_shmem_obj(*obj));
	drm_gem_object_put(*obj);
	*obj = NULL;
}

/* RENDEC wants page counts, and both buffers are page multiples by
 * construction (psb_msvdxinit.c:541-570). */
static void msvdx_rendec_program(struct msvdx_device *m)
{
	u32 val;

	msvdx_wr(m, (u32)MSVDX_VM_RENDEC_A, MSVDX_RENDEC_BASE_ADDR0);
	msvdx_wr(m, (u32)MSVDX_VM_RENDEC_B, MSVDX_RENDEC_BASE_ADDR1);

	val = ((MSVDX_RENDEC_A_SIZE / 4096) << MSVDX_RENDEC_BUF_SIZE0_SHIFT) |
	      ((MSVDX_RENDEC_B_SIZE / 4096) << MSVDX_RENDEC_BUF_SIZE1_SHIFT);
	msvdx_wr(m, val, MSVDX_RENDEC_BUFFER_SIZE);

	val = (0u << MSVDX_RENDEC_CTRL1_DECODE_START_SHIFT) |
	      (1u << MSVDX_RENDEC_CTRL1_BURST_SIZE_W_SHIFT) |
	      (1u << MSVDX_RENDEC_CTRL1_BURST_SIZE_R_SHIFT) |
	      MSVDX_RENDEC_CTRL1_EXTERNAL_MEMORY;
	msvdx_wr(m, val, MSVDX_RENDEC_CONTROL1);

	msvdx_wr(m, MSVDX_RENDEC_CONTEXT_INIT, MSVDX_RENDEC_CONTEXT0);
	msvdx_wr(m, MSVDX_RENDEC_CONTEXT_INIT, MSVDX_RENDEC_CONTEXT1);
	msvdx_wr(m, MSVDX_RENDEC_CONTEXT_INIT, MSVDX_RENDEC_CONTEXT2);
	msvdx_wr(m, MSVDX_RENDEC_CONTEXT_INIT, MSVDX_RENDEC_CONTEXT3);
	msvdx_wr(m, MSVDX_RENDEC_CONTEXT_INIT, MSVDX_RENDEC_CONTEXT4);
	msvdx_wr(m, MSVDX_RENDEC_CONTEXT_INIT, MSVDX_RENDEC_CONTEXT5);

	msvdx_wr(m, MSVDX_RENDEC_CTRL0_INITIALISE, MSVDX_RENDEC_CONTROL0);
}

static int msvdx_reset(struct msvdx_device *m)
{
	int ret;

	msvdx_wr(m, MSVDX_SW_RESET_ALL, MSVDX_CONTROL);
	ret = msvdx_wait_reg(m, MSVDX_CONTROL, 0, MSVDX_CONTROL_SOFT_RESET);
	if (ret)
		return ret;

	/* The line stays masked; the status register still latches, which is
	 * what the message pump polls. */
	msvdx_wr(m, 0, MSVDX_HOST_INTERRUPT_ENABLE);
	msvdx_wr(m, 0xffffffff, MSVDX_INTERRUPT_CLEAR);
	return 0;
}

int msvdx_init(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	struct msvdx_device *m;
	int ret;

	m = devm_kzalloc(dev->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	m->ddev = dev;
	mutex_init(&m->lock);
	mutex_init(&m->files_lock);
	INIT_LIST_HEAD(&m->files);
	m->rev = pdev->revision;

	dev_priv->msvdx_reg = ioremap(pci_resource_start(pdev, 0) +
				      MSVDX_MMIO_OFFSET, MSVDX_MMIO_SIZE);
	if (!dev_priv->msvdx_reg)
		return -ENOMEM;
	m->regs = dev_priv->msvdx_reg;

	ret = msvdx_reset(m);
	if (ret)
		goto err_unmap;

	msvdx_wr(m, MSVDX_CLK_ENABLE_ALL, MSVDX_MAN_CLK_ENABLE);
	/* MMU_CONTROL0's requestor bits are bypasses: a set bit means that
	 * requestor does not translate. Zero turns the MMU on. */
	msvdx_wr(m, 0, MSVDX_MMU_CONTROL0);

	ret = msvdx_alloc_ccb(dev, &m->ccb0, MSVDX_RENDEC_A_SIZE);
	if (ret)
		goto err_unmap;
	ret = msvdx_alloc_ccb(dev, &m->ccb1, MSVDX_RENDEC_B_SIZE);
	if (ret)
		goto err_ccb;

	msvdx_rendec_program(m);
	m->hw_up = true;

	/* A missing firmware file is not a failure: the block is up, PING and
	 * DECODE say -ENODEV, and the display driver carries on. */
	if (!msvdx_load_fw(m))
		m->fw_loaded = true;

	msvdx_wr(m, MSVDX_CLK_ENABLE_MINIMAL, MSVDX_MAN_CLK_ENABLE);
	dev_priv->msvdx = m;

	DRM_INFO("msvdx: rev %02x up, firmware %s\n", m->rev,
		 m->fw_loaded ? "loaded" : "absent");
	return 0;

err_ccb:
	msvdx_free_ccb(&m->ccb0);
err_unmap:
	iounmap(dev_priv->msvdx_reg);
	dev_priv->msvdx_reg = NULL;
	return ret;
}

void msvdx_fini(struct drm_device *dev)
{
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct msvdx_device *m = dev_priv->msvdx;
	struct msvdx_file *mf, *tmp;

	if (!m)
		return;

	list_for_each_entry_safe(mf, tmp, &m->files, head) {
		list_del(&mf->head);
		msvdx_file_free(mf);
	}

	msvdx_reset(m);
	msvdx_wr(m, 0, MSVDX_MAN_CLK_ENABLE);
	msvdx_free_ccb(&m->ccb1);
	msvdx_free_ccb(&m->ccb0);

	mutex_destroy(&m->files_lock);
	mutex_destroy(&m->lock);

	iounmap(dev_priv->msvdx_reg);
	dev_priv->msvdx_reg = NULL;
	dev_priv->msvdx = NULL;
}
