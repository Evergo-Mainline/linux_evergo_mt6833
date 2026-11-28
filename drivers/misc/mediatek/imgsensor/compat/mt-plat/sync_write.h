/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Vendor headers call this to get a posted write followed by a barrier.
 * Mainline has no mt-plat/ tree, so map it onto the generic accessors.
 */
#ifndef __MTK_IMGSENSOR_COMPAT_SYNC_WRITE_H__
#define __MTK_IMGSENSOR_COMPAT_SYNC_WRITE_H__

#include <linux/io.h>

#define mt_reg_sync_writel(v, a)	do { writel((v), (a)); wmb(); } while (0)
#define mt_reg_sync_writew(v, a)	do { writew((v), (a)); wmb(); } while (0)
#define mt_reg_sync_writeb(v, a)	do { writeb((v), (a)); wmb(); } while (0)

#endif
