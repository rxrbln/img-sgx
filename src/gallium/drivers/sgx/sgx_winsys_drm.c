/* The real DRM backend for the winsys.
 *
 * Everything else in this driver reaches the kernel through sgx_ioctl_ops, so
 * that the tests can supply a mock and never open a device. This is the one
 * place that does the real thing, and it is deliberately the only one.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "sgx_winsys.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

static int drm_ioctl(void *dev, unsigned long req, void *arg)
{
	int fd = (int)(intptr_t)dev;
	int ret;

	/* DRM ioctls are restarted rather than failed on a signal; returning
	 * -EINTR to the caller would look like a rejected submit. */
	do {
		ret = ioctl(fd, req, arg);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret == -1 ? -errno : 0;
}

static void *drm_mmap(void *dev, uint64_t offset, size_t len)
{
	int fd = (int)(intptr_t)dev;
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		       (off_t)offset);

	return p == MAP_FAILED ? NULL : p;
}

static void drm_munmap(void *dev, void *addr, size_t len)
{
	(void)dev;
	munmap(addr, len);
}

struct sgx_winsys *sgx_winsys_create_drm(int fd)
{
	struct sgx_ioctl_ops ops;
	struct sgx_winsys *ws;

	if (fd < 0)
		return NULL;
	ops.ioctl = drm_ioctl;
	ops.mmap = drm_mmap;
	ops.munmap = drm_munmap;
	ops.dev = (void *)(intptr_t)fd;
	ws = sgx_winsys_create(&ops);
	if (ws)
		sgx_winsys_set_fd(ws, fd);
	return ws;
}
