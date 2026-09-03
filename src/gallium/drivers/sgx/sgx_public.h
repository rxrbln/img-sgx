/* SPDX-License-Identifier: MIT
 * Copyright (C) 2026 René Rebe <rene@exactco.de> */
/* What the Mesa loader's screen constructor needs from the driver, and the
 * only header of ours that drm_helper.h includes. It lives here rather than
 * only inside a Mesa tree so that a sync into a fresh tree builds. */
#ifndef SGX_PUBLIC_H
#define SGX_PUBLIC_H

struct pipe_screen;

struct pipe_screen *sgx_screen_create(int fd);

#endif
