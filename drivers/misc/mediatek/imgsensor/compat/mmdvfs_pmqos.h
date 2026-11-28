/* SPDX-License-Identifier: GPL-2.0 */
/*
 * seninf_clk.h wants PM_QOS_CAM_FREQ for the DFS ioctls.  Mainline's pm_qos
 * has no camera class, so the id lives in the mmdvfs shim next door and the
 * QoS calls themselves resolve to nothing (see mmdvfs_mgr.h).
 */
#ifndef __MTK_IMGSENSOR_COMPAT_MMDVFS_PMQOS_H__
#define __MTK_IMGSENSOR_COMPAT_MMDVFS_PMQOS_H__

#include <mmdvfs_mgr.h>

#endif
