// SPDX-License-Identifier: GPL-2.0
/*
 * Mainline has no hardware_info table and no MMDVFS QoS provider, but the
 * vendor imgsensor code references both unconditionally at link time.
 *
 * The camera-module strings are only ever read to fill the per-sensor
 * "hw info" blobs that the vendor HAL uses to tell two suppliers of the same
 * sensor apart.  Empty strings make that lookup miss and fall back to the
 * plain sensorID match, which is what we want on a board whose module is not
 * known in advance.
 */
#include <linux/types.h>
#include <linux/compiler.h>

#include "linux/hardware_info.h"

char main_cam_name[HARDWARE_MAX_ITEM_LONGTH];
char main_cam_moduleid[HARDWARE_MAX_ITEM_LONGTH];
char main_cam_sensorid[HARDWARE_MAX_ITEM_LONGTH];
char main_cam_fuseid[HARDWARE_MAX_ITEM_LONGTH];

char sub_cam_name[HARDWARE_MAX_ITEM_LONGTH];
char sub_cam_moduleid[HARDWARE_MAX_ITEM_LONGTH];
char sub_cam_sensorid[HARDWARE_MAX_ITEM_LONGTH];
char sub_cam_fuseid[HARDWARE_MAX_ITEM_LONGTH];

char wide_cam_name[HARDWARE_MAX_ITEM_LONGTH];
char wide_cam_moduleid[HARDWARE_MAX_ITEM_LONGTH];
char wide_cam_sensorid[HARDWARE_MAX_ITEM_LONGTH];
char wide_cam_fuseid[HARDWARE_MAX_ITEM_LONGTH];

char macro_cam_name[HARDWARE_MAX_ITEM_LONGTH];
char macro_cam_moduleid[HARDWARE_MAX_ITEM_LONGTH];
char macro_cam_sensorid[HARDWARE_MAX_ITEM_LONGTH];
char macro_cam_fuseid[HARDWARE_MAX_ITEM_LONGTH];

/*
 * Only the main camera (S5KJN1/SUNNY) is built so far.  The vendor hardware
 * info table is unconditional though - it names both suppliers for all three
 * camera positions - so the OTP readers for the modules that are not compiled
 * in need weak definitions to link.  Returning an error makes the table lookup
 * fall through to the plain sensorID match, which is exactly what we want for
 * a board whose module is not known ahead of time.
 */
#define IMGSENSOR_WEAK_OTP(fn)						\
	__weak unsigned int fn(unsigned char *data, u16 i2cId)		\
	{								\
		return 1;						\
	}

IMGSENSOR_WEAK_OTP(ov50c40ofilm_get_otpdata)
IMGSENSOR_WEAK_OTP(ov16a1qofilm_get_otpdata)
IMGSENSOR_WEAK_OTP(ov16a1qqtech_get_otpdata)
IMGSENSOR_WEAK_OTP(imx355sunny_get_otpdata)
IMGSENSOR_WEAK_OTP(imx355ofilm_get_otpdata)

/*
 * seninf_clk.c asks the CKGEN for the MCLK source rate when it cannot derive
 * it from the clock tree.  mainline exposes that through the CCF, and the only
 * caller here passes an id that the CCF path already handles, so zero is a
 * fine answer for the unhandled case.
 */
__weak unsigned int mt_get_ckgen_freq(unsigned int clk_id)
{
	return 0;
}
