/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The vendor kernel keeps a "hardware info" table describing the fitted
 * camera modules and exposes it to imgsensor_hw_register_info.c.  Without it
 * the lookup falls through to the plain sensorID match, which is the table's
 * own fallback path anyway.  Only the size constants the driver declares its
 * buffers with are needed here; the module strings themselves are provided as
 * empty stubs in imgsensor_compat.c.
 */
#ifndef __MTK_IMGSENSOR_COMPAT_HARDWARE_INFO_H__
#define __MTK_IMGSENSOR_COMPAT_HARDWARE_INFO_H__

#define HARDWARE_MAX_ITEM_LONGTH	32
#define HARDWARE_MODULEID_LONGTH	8

#endif
