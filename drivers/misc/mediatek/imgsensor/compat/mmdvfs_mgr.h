/* SPDX-License-Identifier: GPL-2.0 */
/*
 * imgsensor only asks mmdvfs two questions: which ISP clock levels exist, and
 * which one is current (the DFS_CUR_ISP_CLOCK ioctl).  This tree has no
 * mmdvfs QoS provider, so report "no levels" and let the caller fall back to
 * its own table.
 */
#ifndef __MTK_IMGSENSOR_COMPAT_MMDVFS_MGR_H__
#define __MTK_IMGSENSOR_COMPAT_MMDVFS_MGR_H__

#include <linux/types.h>

#define PM_QOS_CAM_FREQ		0

static inline int mmdvfs_qos_get_freq_steps(u32 id, u64 *steps, u32 *num)
{
	*num = 0;
	return 0;
}

static inline u64 mmdvfs_qos_get_freq(u32 id)
{
	return 0;
}

/*
 * Mainline dropped the global pm_qos class API in favour of device-scoped
 * frequency QoS.  There is no camera vote to make here, so the DFS ioctls
 * become no-ops rather than being rewired to a provider that does not exist.
 */
struct pm_qos_request;

static inline void pm_qos_add_request(void *req, u32 id, int value)
{
}

static inline void pm_qos_remove_request(void *req)
{
}

static inline void pm_qos_update_request(void *req, int value)
{
}

#endif
