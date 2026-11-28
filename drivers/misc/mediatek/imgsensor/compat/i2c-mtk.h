/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The vendor i2c-mtk.h exposes a transfer helper that takes two extra
 * arguments: a "filter msg" flag for suppressing error logs on a sensor that
 * is not populated, and a speed override in kHz.  Mainline's i2c-mt65xx picks
 * its own speed from the bus-frequency property and already uses DMA for the
 * sizes a camera sensor produces, so map the helper onto i2c_transfer() and
 * drop the two extras.
 *
 * hw_trig_i2c_* implement a hardware-triggered transfer used only by the
 * "sensor flash" path; nothing here needs it.
 */
#ifndef __MTK_IMGSENSOR_COMPAT_I2C_MTK_H__
#define __MTK_IMGSENSOR_COMPAT_I2C_MTK_H__

#include <linux/i2c.h>

#define I2C_A_FILTER_MSG	0x00000001

static inline int mtk_i2c_transfer(struct i2c_adapter *adap,
				   struct i2c_msg *msgs, int num,
				   int filter_msg, int speed_khz)
{
	return i2c_transfer(adap, msgs, num);
}

static inline int hw_trig_i2c_enable(struct i2c_adapter *adap)
{
	return 0;
}

static inline int hw_trig_i2c_disable(struct i2c_adapter *adap)
{
	return 0;
}

#endif
