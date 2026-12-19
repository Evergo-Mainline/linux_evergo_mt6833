// SPDX-License-Identifier: GPL-2.0
/*
 * OmniVision OV16A1Q 16 MP raw sensor driver
 *
 * Ported from the vendor imgsensor driver for Xiaomi evergo (MT6833):
 * the front camera is an OV16A1Q from OFILM (chip id 0x1641) or QTECH
 * (chip id 0x1642).  The init and preview register tables below are
 * taken verbatim from
 *
 *   drivers/misc/mediatek/imgsensor/src/common/v1_1/ov16a1qofilm_mipi_raw/
 *
 * and the power sequence from imgsensor_pwr_seq.c:
 *
 *   RST low -> DOVDD 1.8 V -> DVDD 1.2 V -> AVDD 2.8 V -> MCLK -> RST high
 *
 * Only the 2304x1728@30 preview mode is exposed; on the vendor driver
 * capture, normal video and slim video all reuse the same geometry, so
 * one mode table is enough for the bring-up.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define OV16A1Q_REG_MODE_SELECT		CCI_REG8(0x0100)
#define OV16A1Q_MODE_STANDBY		0x00
#define OV16A1Q_MODE_STREAMING		0x01

#define OV16A1Q_REG_CHIP_ID_H		CCI_REG8(0x300b)
#define OV16A1Q_REG_CHIP_ID_L		CCI_REG8(0x300c)
#define OV16A1Q_CHIP_ID_OFILM		0x1641
#define OV16A1Q_CHIP_ID_QTECH		0x1642

#define OV16A1Q_REG_FLL_H		CCI_REG8(0x380e)
#define OV16A1Q_REG_FLL_L		CCI_REG8(0x380f)
#define OV16A1Q_FLL_MAX			0x7ff6
/*
 * The vendor preview mode runs at VTS 3704 lines (0x380e/0x380f in the
 * mode table).  Letting the frame length drop below that (the AGC pushed
 * vblank down to 8 lines, i.e. VTS 1736) makes the sensor stop delivering
 * frames after a few dozen frames, so keep the minimum at the mode's VTS.
 */
#define OV16A1Q_VBLANK_MIN		(OV16A1Q_MODE_FLL - OV16A1Q_MODE_HEIGHT)

#define OV16A1Q_REG_EXPOSURE_H		CCI_REG8(0x3500)
#define OV16A1Q_REG_EXPOSURE_M		CCI_REG8(0x3501)
#define OV16A1Q_REG_EXPOSURE_L		CCI_REG8(0x3502)
#define OV16A1Q_EXPOSURE_MIN		8
#define OV16A1Q_EXPOSURE_STEP		1
#define OV16A1Q_EXPOSURE_DEFAULT	1844
#define OV16A1Q_EXPOSURE_MARGIN		8

#define OV16A1Q_REG_GAIN_H		CCI_REG8(0x3508)
#define OV16A1Q_REG_GAIN_L		CCI_REG8(0x3509)
/*
 * Vendor gain units: BASEGAIN = 0x40 (64) is 1x, max 16x = 1024, and the
 * register value is gain * 256 / BASEGAIN = gain * 4, clamped to 256..3968
 * (real again 15.5x).
 */
#define OV16A1Q_ANA_GAIN_MIN		64
#define OV16A1Q_ANA_GAIN_MAX		1024
#define OV16A1Q_ANA_GAIN_STEP		1
#define OV16A1Q_ANA_GAIN_DEFAULT	64

/* Preview geometry: 4656x3496 full array, binned to 2304x1728. */
#define OV16A1Q_NATIVE_WIDTH		4656
#define OV16A1Q_NATIVE_HEIGHT		3496

struct ov16a1q_reg {
	u16 reg;
	u8 val;
};

struct ov16a1q {
	struct device *dev;
	struct clk *clk;
	struct clk *cam_camtg;
	struct clk *cam_seninf;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	struct regulator *dovdd;
	struct regulator *dvdd;
	struct regulator *avdd;

	struct v4l2_subdev sd;
	struct media_pad pad;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *rotation;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *analogue_gain;

	s64 link_freq_menu;
};

static inline struct ov16a1q *to_ov16a1q(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ov16a1q, sd);
}

static int ov16a1q_write_table(struct ov16a1q *ov16a1q,
			       const struct ov16a1q_reg *table,
			       unsigned int count)
{
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = regmap_write(ov16a1q->regmap, table[i].reg, table[i].val);
		if (ret) {
			dev_err(ov16a1q->dev,
				"failed to write reg 0x%04x: %d\n",
				table[i].reg, ret);
			return ret;
		}
	}

	return 0;
}

/* Vendor init table, written once after power on. */
static const struct ov16a1q_reg ov16a1q_init_regs[] = {
	{ 0x0103, 0x01 }, { 0x0102, 0x00 }, { 0x0301, 0x48 }, { 0x0302, 0x31 },
	{ 0x0303, 0x04 }, { 0x0305, 0xc2 }, { 0x0306, 0x00 }, { 0x0320, 0x02 },
	{ 0x0323, 0x04 }, { 0x0326, 0xd8 }, { 0x0327, 0x0b }, { 0x0329, 0x01 },
	{ 0x0343, 0x04 }, { 0x0344, 0x01 }, { 0x0345, 0x2c }, { 0x0346, 0xc0 },
	{ 0x034a, 0x07 }, { 0x300e, 0x22 }, { 0x3012, 0x41 }, { 0x3016, 0xd2 },
	{ 0x3018, 0x70 }, { 0x301e, 0x98 }, { 0x3025, 0x03 }, { 0x3026, 0x10 },
	{ 0x3027, 0x08 }, { 0x3102, 0x00 }, { 0x3400, 0x04 }, { 0x3406, 0x04 },
	{ 0x3408, 0x04 }, { 0x3421, 0x09 }, { 0x3422, 0x20 }, { 0x3423, 0x15 },
	{ 0x3424, 0x40 }, { 0x3425, 0x14 }, { 0x3426, 0x04 }, { 0x3504, 0x08 },
	{ 0x3508, 0x01 }, { 0x3509, 0x00 }, { 0x350a, 0x01 }, { 0x350b, 0x00 },
	{ 0x350c, 0x00 }, { 0x3548, 0x01 }, { 0x3549, 0x00 }, { 0x354a, 0x01 },
	{ 0x354b, 0x00 }, { 0x354c, 0x00 }, { 0x3600, 0xff }, { 0x3602, 0x42 },
	{ 0x3603, 0x7b }, { 0x3608, 0x9b }, { 0x360a, 0x69 }, { 0x360b, 0x53 },
	{ 0x3618, 0xc0 }, { 0x361a, 0x8b }, { 0x361d, 0x20 }, { 0x361e, 0x30 },
	{ 0x361f, 0x01 }, { 0x3620, 0x89 }, { 0x3624, 0x8f }, { 0x3629, 0x09 },
	{ 0x362e, 0x50 }, { 0x3631, 0xe2 }, { 0x3632, 0xe2 }, { 0x3634, 0x10 },
	{ 0x3635, 0x10 }, { 0x3636, 0x10 }, { 0x3639, 0xa6 }, { 0x363a, 0xaa },
	{ 0x363b, 0x0c }, { 0x363c, 0x16 }, { 0x363d, 0x29 }, { 0x363e, 0x4f },
	{ 0x3642, 0xa8 }, { 0x3652, 0x00 }, { 0x3653, 0x00 }, { 0x3654, 0x8a },
	{ 0x3656, 0x0c }, { 0x3657, 0x8e }, { 0x3660, 0x80 }, { 0x3663, 0x00 },
	{ 0x3664, 0x00 }, { 0x3668, 0x05 }, { 0x3669, 0x05 }, { 0x370d, 0x10 },
	{ 0x370e, 0x05 }, { 0x370f, 0x10 }, { 0x3711, 0x01 }, { 0x3712, 0x09 },
	{ 0x3713, 0x40 }, { 0x3714, 0xe4 }, { 0x3716, 0x04 }, { 0x3717, 0x01 },
	{ 0x3718, 0x02 }, { 0x3719, 0x01 }, { 0x371a, 0x02 }, { 0x371b, 0x02 },
	{ 0x371c, 0x01 }, { 0x371d, 0x02 }, { 0x371e, 0x12 }, { 0x371f, 0x02 },
	{ 0x3720, 0x14 }, { 0x3721, 0x12 }, { 0x3722, 0x44 }, { 0x3723, 0x60 },
	{ 0x372f, 0x34 }, { 0x3726, 0x21 }, { 0x37d0, 0x02 }, { 0x37d1, 0x10 },
	{ 0x37db, 0x08 }, { 0x3808, 0x12 }, { 0x3809, 0x30 }, { 0x380a, 0x0d },
	{ 0x380b, 0xa8 }, { 0x380c, 0x03 }, { 0x380d, 0x52 }, { 0x380e, 0x0f },
	{ 0x380f, 0x50 }, { 0x3814, 0x11 }, { 0x3815, 0x11 }, { 0x3820, 0x00 },
	{ 0x3821, 0x06 }, { 0x3822, 0x00 }, { 0x3823, 0x04 }, { 0x3837, 0x10 },
	{ 0x383c, 0x34 }, { 0x383d, 0xff }, { 0x383e, 0x0d }, { 0x383f, 0x22 },
	{ 0x3857, 0x00 }, { 0x388f, 0x00 }, { 0x3890, 0x00 }, { 0x3891, 0x00 },
	{ 0x3d81, 0x10 }, { 0x3d83, 0x0c }, { 0x3d84, 0x00 }, { 0x3d85, 0x1b },
	{ 0x3d88, 0x00 }, { 0x3d89, 0x00 }, { 0x3d8a, 0x00 }, { 0x3d8b, 0x01 },
	{ 0x3d8c, 0x77 }, { 0x3d8d, 0xa0 }, { 0x3f00, 0x02 }, { 0x3f0c, 0x07 },
	{ 0x3f0d, 0x2f }, { 0x4012, 0x0d }, { 0x4015, 0x04 }, { 0x4016, 0x1b },
	{ 0x4017, 0x04 }, { 0x4018, 0x0b }, { 0x401b, 0x1f }, { 0x401e, 0x01 },
	{ 0x401f, 0x38 }, { 0x4500, 0x20 }, { 0x4501, 0x6a }, { 0x4502, 0xb4 },
	{ 0x4586, 0x00 }, { 0x4588, 0x02 }, { 0x4640, 0x01 }, { 0x4641, 0x04 },
	{ 0x4643, 0x00 }, { 0x4645, 0x03 }, { 0x4806, 0x40 }, { 0x480e, 0x00 },
	{ 0x4815, 0x2b }, { 0x481b, 0x3c }, { 0x4833, 0x18 }, { 0x4837, 0x08 },
	{ 0x484b, 0x07 }, { 0x4850, 0x41 }, { 0x4860, 0x00 }, { 0x4861, 0xec },
	{ 0x4864, 0x00 }, { 0x4883, 0x00 }, { 0x4888, 0x10 }, { 0x4a00, 0x10 },
	{ 0x4e00, 0x00 }, { 0x4e01, 0x04 }, { 0x4e02, 0x01 }, { 0x4e03, 0x00 },
	{ 0x4e04, 0x08 }, { 0x4e05, 0x04 }, { 0x4e06, 0x00 }, { 0x4e07, 0x13 },
	{ 0x4e08, 0x01 }, { 0x4e09, 0x00 }, { 0x4e0a, 0x15 }, { 0x4e0b, 0x0e },
	{ 0x4e0c, 0x00 }, { 0x4e0d, 0x17 }, { 0x4e0e, 0x07 }, { 0x4e0f, 0x00 },
	{ 0x4e10, 0x19 }, { 0x4e11, 0x06 }, { 0x4e12, 0x00 }, { 0x4e13, 0x1b },
	{ 0x4e14, 0x08 }, { 0x4e15, 0x00 }, { 0x4e16, 0x1f }, { 0x4e17, 0x08 },
	{ 0x4e18, 0x00 }, { 0x4e19, 0x21 }, { 0x4e1a, 0x0e }, { 0x4e1b, 0x00 },
	{ 0x4e1c, 0x2d }, { 0x4e1d, 0x30 }, { 0x4e1e, 0x00 }, { 0x4e1f, 0x6a },
	{ 0x4e20, 0x05 }, { 0x4e21, 0x00 }, { 0x4e22, 0x6c }, { 0x4e23, 0x05 },
	{ 0x4e24, 0x00 }, { 0x4e25, 0x6e }, { 0x4e26, 0x39 }, { 0x4e27, 0x00 },
	{ 0x4e28, 0x7a }, { 0x4e29, 0x6d }, { 0x4e2a, 0x00 }, { 0x4e2b, 0x00 },
	{ 0x4e2c, 0x00 }, { 0x4e2d, 0x00 }, { 0x4e2e, 0x00 }, { 0x4e2f, 0x00 },
	{ 0x4e30, 0x00 }, { 0x4e31, 0x00 }, { 0x4e32, 0x00 }, { 0x4e33, 0x00 },
	{ 0x4e34, 0x00 }, { 0x4e35, 0x00 }, { 0x4e36, 0x00 }, { 0x4e37, 0x00 },
	{ 0x4e38, 0x00 }, { 0x4e39, 0x00 }, { 0x4e3a, 0x00 }, { 0x4e3b, 0x00 },
	{ 0x4e3c, 0x00 }, { 0x4e3d, 0x00 }, { 0x4e3e, 0x00 }, { 0x4e3f, 0x00 },
	{ 0x4e40, 0x00 }, { 0x4e41, 0x00 }, { 0x4e42, 0x00 }, { 0x4e43, 0x00 },
	{ 0x4e44, 0x00 }, { 0x4e45, 0x00 }, { 0x4e46, 0x00 }, { 0x4e47, 0x00 },
	{ 0x4e48, 0x00 }, { 0x4e49, 0x00 }, { 0x4e4a, 0x00 }, { 0x4e4b, 0x00 },
	{ 0x4e4c, 0x00 }, { 0x4e4d, 0x00 }, { 0x4e4e, 0x00 }, { 0x4e4f, 0x00 },
	{ 0x4e50, 0x00 }, { 0x4e51, 0x00 }, { 0x4e52, 0x00 }, { 0x4e53, 0x00 },
	{ 0x4e54, 0x00 }, { 0x4e55, 0x00 }, { 0x4e56, 0x00 }, { 0x4e57, 0x00 },
	{ 0x4e58, 0x00 }, { 0x4e59, 0x00 }, { 0x4e5a, 0x00 }, { 0x4e5b, 0x00 },
	{ 0x4e5c, 0x00 }, { 0x4e5d, 0x00 }, { 0x4e5e, 0x00 }, { 0x4e5f, 0x00 },
	{ 0x4e60, 0x00 }, { 0x4e61, 0x00 }, { 0x4e62, 0x00 }, { 0x4e63, 0x00 },
	{ 0x4e64, 0x00 }, { 0x4e65, 0x00 }, { 0x4e66, 0x00 }, { 0x4e67, 0x00 },
	{ 0x4e68, 0x00 }, { 0x4e69, 0x00 }, { 0x4e6a, 0x00 }, { 0x4e6b, 0x00 },
	{ 0x4e6c, 0x00 }, { 0x4e6d, 0x00 }, { 0x4e6e, 0x00 }, { 0x4e6f, 0x00 },
	{ 0x4e70, 0x00 }, { 0x4e71, 0x00 }, { 0x4e72, 0x00 }, { 0x4e73, 0x00 },
	{ 0x4e74, 0x00 }, { 0x4e75, 0x00 }, { 0x4e76, 0x00 }, { 0x4e77, 0x00 },
	{ 0x4e78, 0x1c }, { 0x4e79, 0x1e }, { 0x4e7a, 0x00 }, { 0x4e7b, 0x00 },
	{ 0x4e7c, 0x2c }, { 0x4e7d, 0x2f }, { 0x4e7e, 0x79 }, { 0x4e7f, 0x7b },
	{ 0x4e80, 0x0a }, { 0x4e81, 0x31 }, { 0x4e82, 0x66 }, { 0x4e83, 0x81 },
	{ 0x4e84, 0x03 }, { 0x4e85, 0x40 }, { 0x4e86, 0x02 }, { 0x4e87, 0x09 },
	{ 0x4e88, 0x43 }, { 0x4e89, 0x53 }, { 0x4e8a, 0x32 }, { 0x4e8b, 0x67 },
	{ 0x4e8c, 0x05 }, { 0x4e8d, 0x83 }, { 0x4e8e, 0x00 }, { 0x4e8f, 0x00 },
	{ 0x4e90, 0x00 }, { 0x4e91, 0x00 }, { 0x4e92, 0x00 }, { 0x4e93, 0x00 },
	{ 0x4e94, 0x00 }, { 0x4e95, 0x00 }, { 0x4e96, 0x00 }, { 0x4e97, 0x00 },
	{ 0x4e98, 0x00 }, { 0x4e99, 0x00 }, { 0x4e9a, 0x00 }, { 0x4e9b, 0x00 },
	{ 0x4e9c, 0x00 }, { 0x4e9d, 0x00 }, { 0x4e9e, 0x00 }, { 0x4e9f, 0x00 },
	{ 0x4ea0, 0x00 }, { 0x4ea1, 0x00 }, { 0x4ea2, 0x00 }, { 0x4ea3, 0x00 },
	{ 0x4ea4, 0x00 }, { 0x4ea5, 0x00 }, { 0x4ea6, 0x1e }, { 0x4ea7, 0x20 },
	{ 0x4ea8, 0x32 }, { 0x4ea9, 0x6d }, { 0x4eaa, 0x18 }, { 0x4eab, 0x7f },
	{ 0x4eac, 0x00 }, { 0x4ead, 0x00 }, { 0x4eae, 0x7c }, { 0x4eaf, 0x07 },
	{ 0x4eb0, 0x7c }, { 0x4eb1, 0x07 }, { 0x4eb2, 0x07 }, { 0x4eb3, 0x1c },
	{ 0x4eb4, 0x07 }, { 0x4eb5, 0x1c }, { 0x4eb6, 0x07 }, { 0x4eb7, 0x1c },
	{ 0x4eb8, 0x07 }, { 0x4eb9, 0x1c }, { 0x4eba, 0x07 }, { 0x4ebb, 0x14 },
	{ 0x4ebc, 0x07 }, { 0x4ebd, 0x1c }, { 0x4ebe, 0x07 }, { 0x4ebf, 0x1c },
	{ 0x4ec0, 0x07 }, { 0x4ec1, 0x1c }, { 0x4ec2, 0x07 }, { 0x4ec3, 0x1c },
	{ 0x4ec4, 0x2c }, { 0x4ec5, 0x2f }, { 0x4ec6, 0x79 }, { 0x4ec7, 0x7b },
	{ 0x4ec8, 0x7c }, { 0x4ec9, 0x07 }, { 0x4eca, 0x7c }, { 0x4ecb, 0x07 },
	{ 0x4ecc, 0x00 }, { 0x4ecd, 0x00 }, { 0x4ece, 0x07 }, { 0x4ecf, 0x31 },
	{ 0x4ed0, 0x69 }, { 0x4ed1, 0x7f }, { 0x4ed2, 0x67 }, { 0x4ed3, 0x00 },
	{ 0x4ed4, 0x00 }, { 0x4ed5, 0x00 }, { 0x4ed6, 0x7c }, { 0x4ed7, 0x07 },
	{ 0x4ed8, 0x7c }, { 0x4ed9, 0x07 }, { 0x4eda, 0x33 }, { 0x4edb, 0x7f },
	{ 0x4edc, 0x00 }, { 0x4edd, 0x16 }, { 0x4ede, 0x00 }, { 0x4edf, 0x00 },
	{ 0x4ee0, 0x32 }, { 0x4ee1, 0x70 }, { 0x4ee2, 0x01 }, { 0x4ee3, 0x30 },
	{ 0x4ee4, 0x22 }, { 0x4ee5, 0x28 }, { 0x4ee6, 0x6f }, { 0x4ee7, 0x75 },
	{ 0x4ee8, 0x00 }, { 0x4ee9, 0x00 }, { 0x4eea, 0x30 }, { 0x4eeb, 0x7f },
	{ 0x4eec, 0x00 }, { 0x4eed, 0x00 }, { 0x4eee, 0x00 }, { 0x4eef, 0x00 },
	{ 0x4ef0, 0x69 }, { 0x4ef1, 0x7f }, { 0x4ef2, 0x07 }, { 0x4ef3, 0x30 },
	{ 0x4ef4, 0x32 }, { 0x4ef5, 0x09 }, { 0x4ef6, 0x7d }, { 0x4ef7, 0x65 },
	{ 0x4ef8, 0x00 }, { 0x4ef9, 0x00 }, { 0x4efa, 0x00 }, { 0x4efb, 0x00 },
	{ 0x4efc, 0x7f }, { 0x4efd, 0x09 }, { 0x4efe, 0x7f }, { 0x4eff, 0x09 },
	{ 0x4f00, 0x1e }, { 0x4f01, 0x7c }, { 0x4f02, 0x7f }, { 0x4f03, 0x09 },
	{ 0x4f04, 0x7f }, { 0x4f05, 0x0b }, { 0x4f06, 0x7c }, { 0x4f07, 0x02 },
	{ 0x4f08, 0x7c }, { 0x4f09, 0x02 }, { 0x4f0a, 0x32 }, { 0x4f0b, 0x64 },
	{ 0x4f0c, 0x32 }, { 0x4f0d, 0x64 }, { 0x4f0e, 0x32 }, { 0x4f0f, 0x64 },
	{ 0x4f10, 0x32 }, { 0x4f11, 0x64 }, { 0x4f12, 0x31 }, { 0x4f13, 0x4f },
	{ 0x4f14, 0x83 }, { 0x4f15, 0x84 }, { 0x4f16, 0x63 }, { 0x4f17, 0x64 },
	{ 0x4f18, 0x83 }, { 0x4f19, 0x84 }, { 0x4f1a, 0x31 }, { 0x4f1b, 0x32 },
	{ 0x4f1c, 0x7b }, { 0x4f1d, 0x7c }, { 0x4f1e, 0x2f }, { 0x4f1f, 0x30 },
	{ 0x4f20, 0x30 }, { 0x4f21, 0x69 }, { 0x4d06, 0x08 }, { 0x5000, 0x01 },
	{ 0x5001, 0x40 }, { 0x5002, 0x53 }, { 0x5003, 0x42 }, { 0x5004, 0x08 },
	{ 0x5005, 0x00 }, { 0x5012, 0x60 }, { 0x5038, 0x00 }, { 0x5081, 0x00 },
	{ 0x5180, 0x00 }, { 0x5181, 0x10 }, { 0x5182, 0x07 }, { 0x5183, 0x8f },
	{ 0x5184, 0x03 }, { 0x5208, 0xc2 }, { 0x5820, 0xc5 }, { 0x5854, 0x00 },
	{ 0x58cb, 0x03 }, { 0x5bd0, 0x15 }, { 0x5bd1, 0x02 }, { 0x5c0e, 0x11 },
	{ 0x5c11, 0x00 }, { 0x5c16, 0x02 }, { 0x5c17, 0x01 }, { 0x5c1a, 0x04 },
	{ 0x5c1b, 0x03 }, { 0x5c21, 0x10 }, { 0x5c22, 0x10 }, { 0x5c23, 0x04 },
	{ 0x5c24, 0x0c }, { 0x5c25, 0x04 }, { 0x5c26, 0x0c }, { 0x5c27, 0x04 },
	{ 0x5c28, 0x0c }, { 0x5c29, 0x04 }, { 0x5c2a, 0x0c }, { 0x5c2b, 0x01 },
	{ 0x5c2c, 0x01 }, { 0x5c2e, 0x08 }, { 0x5c30, 0x04 }, { 0x5c35, 0x03 },
	{ 0x5c36, 0x03 }, { 0x5c37, 0x03 }, { 0x5c38, 0x03 }, { 0x5d00, 0xff },
	{ 0x5d01, 0x0f }, { 0x5d02, 0x80 }, { 0x5d03, 0x44 }, { 0x5d05, 0xfc },
	{ 0x5d06, 0x0b }, { 0x5d08, 0x10 }, { 0x5d09, 0x10 }, { 0x5d0a, 0x04 },
	{ 0x5d0b, 0x0c }, { 0x5d0c, 0x04 }, { 0x5d0d, 0x0c }, { 0x5d0e, 0x04 },
	{ 0x5d0f, 0x0c }, { 0x5d10, 0x04 }, { 0x5d11, 0x0c }, { 0x5d12, 0x01 },
	{ 0x5d13, 0x01 }, { 0x5d15, 0x10 }, { 0x5d16, 0x10 }, { 0x5d17, 0x10 },
	{ 0x5d18, 0x10 }, { 0x5d1a, 0x10 }, { 0x5d1b, 0x10 }, { 0x5d1c, 0x10 },
	{ 0x5d1d, 0x10 }, { 0x5d1e, 0x04 }, { 0x5d1f, 0x04 }, { 0x5d20, 0x04 },
	{ 0x5d27, 0x64 }, { 0x5d28, 0xc8 }, { 0x5d29, 0x96 }, { 0x5d2a, 0xff },
	{ 0x5d2b, 0xc8 }, { 0x5d2c, 0xff }, { 0x5d2d, 0x04 }, { 0x5d34, 0x00 },
	{ 0x5d35, 0x08 }, { 0x5d36, 0x00 }, { 0x5d37, 0x04 }, { 0x5d4a, 0x00 },
	{ 0x5d4c, 0x00 },
};

/* Preview 2304x1728@30: vendor ov16a1qofilm_preview_setting. */
static const struct ov16a1q_reg ov16a1q_preview_regs[] = {
	{ 0x0305, 0x7a }, { 0x0307, 0x01 }, { 0x4837, 0x15 }, { 0x0329, 0x01 },
	{ 0x0344, 0x01 }, { 0x0345, 0x2c }, { 0x034a, 0x07 }, { 0x3608, 0x75 },
	{ 0x360a, 0x69 }, { 0x361a, 0x8b }, { 0x361e, 0x30 }, { 0x3639, 0x93 },
	{ 0x363a, 0x99 }, { 0x3642, 0x98 }, { 0x3654, 0x8a }, { 0x3656, 0x0c },
	{ 0x3663, 0x00 }, { 0x370e, 0x05 }, { 0x3712, 0x08 }, { 0x3713, 0xc0 },
	{ 0x3714, 0xe2 }, { 0x37d0, 0x02 }, { 0x37d1, 0x10 }, { 0x37db, 0x04 },
	{ 0x3808, 0x09 }, { 0x3809, 0x00 }, { 0x380a, 0x06 }, { 0x380b, 0xc0 },
	{ 0x380c, 0x03 }, { 0x380d, 0x84 }, { 0x380e, 0x0e }, { 0x380f, 0x78 },
	{ 0x3814, 0x22 }, { 0x3815, 0x22 }, { 0x3820, 0x01 }, { 0x3821, 0x0c },
	{ 0x3822, 0x00 }, { 0x383c, 0x22 }, { 0x383f, 0x33 }, { 0x4015, 0x02 },
	{ 0x4016, 0x0d }, { 0x4017, 0x00 }, { 0x4018, 0x07 }, { 0x401b, 0x1f },
	{ 0x401f, 0xfe }, { 0x4500, 0x20 }, { 0x4501, 0x6a }, { 0x4502, 0xe4 },
	{ 0x4e05, 0x04 }, { 0x4e11, 0x06 }, { 0x4e1d, 0x25 }, { 0x4e26, 0x44 },
	{ 0x4e29, 0x6d }, { 0x5000, 0x09 }, { 0x5001, 0x42 }, { 0x5003, 0x42 },
	{ 0x5820, 0xc5 }, { 0x5854, 0x00 }, { 0x5bd0, 0x19 }, { 0x5c0e, 0x13 },
	{ 0x5c11, 0x00 }, { 0x5c16, 0x01 }, { 0x5c17, 0x00 }, { 0x5c1a, 0x00 },
	{ 0x5c1b, 0x00 }, { 0x5c21, 0x08 }, { 0x5c22, 0x08 }, { 0x5c23, 0x02 },
	{ 0x5c24, 0x06 }, { 0x5c25, 0x02 }, { 0x5c26, 0x06 }, { 0x5c27, 0x02 },
	{ 0x5c28, 0x06 }, { 0x5c29, 0x02 }, { 0x5c2a, 0x06 }, { 0x5c2b, 0x00 },
	{ 0x5c2c, 0x00 }, { 0x5d01, 0x07 }, { 0x5d08, 0x08 }, { 0x5d09, 0x08 },
	{ 0x5d0a, 0x02 }, { 0x5d0b, 0x06 }, { 0x5d0c, 0x02 }, { 0x5d0d, 0x06 },
	{ 0x5d0e, 0x02 }, { 0x5d0f, 0x06 }, { 0x5d10, 0x02 }, { 0x5d11, 0x06 },
	{ 0x5d12, 0x00 }, { 0x5d13, 0x00 }, { 0x3500, 0x00 }, { 0x3501, 0x07 },
	{ 0x3502, 0x34 }, { 0x3508, 0x01 }, { 0x3509, 0x00 },
};

#define OV16A1Q_MODE_WIDTH	2304
#define OV16A1Q_MODE_HEIGHT	1728
#define OV16A1Q_MODE_FLL	3704
#define OV16A1Q_MODE_LLP	900	/* register value, units of 8 pixels */

/*
 * libcamera derives its line duration as (width + hblank) / pixelRate.
 * The vendor timing (imgsensor_info.pre) is pclk 100 MHz with HTS 900 in
 * 8-pixel units, i.e. 7200 pixels per 9.0 us line (3704 lines at 30 fps):
 * 7200 / 9.0 us = 800 MHz.  Advertise the array readout rate, not the MIPI
 * link capacity (378 MHz * 2 * 4 lanes / 10 bpp = 302.4 Mpix/s, vendor
 * mipi_pixel_rate).  With 302.4M libcamera computed a 23.8 us line
 * duration, so the AGC requested 2.6x too few exposure lines and the front
 * preview came out dark.
 */
#define OV16A1Q_PIXEL_RATE	800000000ULL

static int ov16a1q_power_on(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov16a1q *ov16a1q = to_ov16a1q(sd);
	int ret;

	/*
	 * Vendor order (imgsensor_pwr_seq.c,
	 * SENSOR_DRVNAME_OV16A1QOFILM_MIPI_RAW):
	 *
	 *   RST low -> DOVDD -> DVDD -> AVDD -> MCLK -> RST high
	 */
	gpiod_set_value_cansleep(ov16a1q->reset_gpio, 1);	/* assert reset */
	usleep_range(2000, 3000);

	ret = regulator_enable(ov16a1q->dovdd);
	if (ret)
		return ret;
	usleep_range(1000, 2000);
	ret = regulator_enable(ov16a1q->dvdd);
	if (ret)
		goto err_dovdd;
	usleep_range(1000, 2000);
	ret = regulator_enable(ov16a1q->avdd);
	if (ret)
		goto err_dvdd;
	usleep_range(2000, 3000);

	ret = clk_prepare_enable(ov16a1q->clk);
	if (ret)
		goto err_avdd;

	if (ov16a1q->cam_camtg) {
		ret = clk_prepare_enable(ov16a1q->cam_camtg);
		if (ret)
			goto err_clk;
	}
	if (ov16a1q->cam_seninf) {
		ret = clk_prepare_enable(ov16a1q->cam_seninf);
		if (ret)
			goto err_camtg;
	}

	dev_info(dev, "power_on: xclk %lu Hz, gates %s(%lu Hz)/%s(%lu Hz)\n",
		 clk_get_rate(ov16a1q->clk),
		 ov16a1q->cam_camtg ? "ok" : "absent",
		 ov16a1q->cam_camtg ? clk_get_rate(ov16a1q->cam_camtg) : 0UL,
		 ov16a1q->cam_seninf ? "ok" : "absent",
		 ov16a1q->cam_seninf ? clk_get_rate(ov16a1q->cam_seninf) : 0UL);

	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ov16a1q->reset_gpio, 0);	/* release reset */
	usleep_range(5000, 6000);

	/*
	 * The 553-entry init table is deliberately NOT written here.  Probe
	 * powers the sensor up just long enough to read the chip id; writing
	 * the full init sequence during early boot would mean every boot
	 * drives a ~600 byte I2C burst through the front camera before
	 * switch root, which is exactly the kind of thing that stalls early
	 * boot when the module misbehaves.  The vendor stack writes init at
	 * open() too -- ov16a1q_start_streaming() does the same.
	 */
	return 0;

err_camtg:
	if (ov16a1q->cam_camtg)
		clk_disable_unprepare(ov16a1q->cam_camtg);
err_clk:
	clk_disable_unprepare(ov16a1q->clk);
err_avdd:
	regulator_disable(ov16a1q->avdd);
err_dvdd:
	regulator_disable(ov16a1q->dvdd);
err_dovdd:
	regulator_disable(ov16a1q->dovdd);
	return ret;
}

static int ov16a1q_power_off(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov16a1q *ov16a1q = to_ov16a1q(sd);

	gpiod_set_value_cansleep(ov16a1q->reset_gpio, 1);
	usleep_range(1000, 2000);
	if (ov16a1q->cam_seninf)
		clk_disable_unprepare(ov16a1q->cam_seninf);
	if (ov16a1q->cam_camtg)
		clk_disable_unprepare(ov16a1q->cam_camtg);
	clk_disable_unprepare(ov16a1q->clk);
	regulator_disable(ov16a1q->avdd);
	regulator_disable(ov16a1q->dvdd);
	regulator_disable(ov16a1q->dovdd);

	return 0;
}

static int ov16a1q_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov16a1q *ov16a1q =
		container_of(ctrl->handler, struct ov16a1q, ctrl_handler);
	u32 gain_reg, fll;
	int ret;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = cci_write(ov16a1q->regmap, OV16A1Q_REG_EXPOSURE_H,
				(ctrl->val >> 16) & 0xf, &ret);
		if (ret)
			return ret;
		ret = cci_write(ov16a1q->regmap, OV16A1Q_REG_EXPOSURE_M,
				(ctrl->val >> 8) & 0xff, &ret);
		if (ret)
			return ret;
		return cci_write(ov16a1q->regmap, OV16A1Q_REG_EXPOSURE_L,
				 ctrl->val & 0xff, &ret);
	case V4L2_CID_ANALOGUE_GAIN:
		/* reg = gain * 4, clamped like the vendor gain2reg(). */
		gain_reg = clamp_t(u32, ctrl->val * 4, 256, 3968);
		ret = cci_write(ov16a1q->regmap, OV16A1Q_REG_GAIN_H,
				(gain_reg >> 8) & 0x7f, &ret);
		if (ret)
			return ret;
		return cci_write(ov16a1q->regmap, OV16A1Q_REG_GAIN_L,
				 gain_reg & 0xfe, &ret);
	case V4L2_CID_VBLANK:
		fll = OV16A1Q_MODE_HEIGHT + ctrl->val;
		ret = cci_write(ov16a1q->regmap, OV16A1Q_REG_FLL_H,
				(fll >> 8) & 0x7f, &ret);
		if (ret)
			return ret;
		return cci_write(ov16a1q->regmap, OV16A1Q_REG_FLL_L,
				 fll & 0xff, &ret);
	default:
		return -EINVAL;
	}
}

static const struct v4l2_ctrl_ops ov16a1q_ctrl_ops = {
	.s_ctrl = ov16a1q_s_ctrl,
};

static int ov16a1q_start_streaming(struct ov16a1q *ov16a1q)
{
	int ret;

	/*
	 * Full init sequence first (the vendor driver does the same in
	 * sensor_init() during open), then the mode table, both while the
	 * sensor is in software standby, before MODE_SELECT is set to
	 * streaming -- the same order the vendor driver uses.
	 */
	ret = ov16a1q_write_table(ov16a1q, ov16a1q_init_regs,
				  ARRAY_SIZE(ov16a1q_init_regs));
	if (ret)
		return ret;

	ret = ov16a1q_write_table(ov16a1q, ov16a1q_preview_regs,
				  ARRAY_SIZE(ov16a1q_preview_regs));
	if (ret)
		return ret;

	/* Re-apply the current control values after the mode switch. */
	ret = __v4l2_ctrl_s_ctrl(ov16a1q->exposure, ov16a1q->exposure->val);
	if (ret)
		return ret;
	ret = __v4l2_ctrl_s_ctrl(ov16a1q->analogue_gain,
				 ov16a1q->analogue_gain->val);
	if (ret)
		return ret;
	ret = __v4l2_ctrl_s_ctrl(ov16a1q->vblank, ov16a1q->vblank->val);
	if (ret)
		return ret;

	return cci_write(ov16a1q->regmap, OV16A1Q_REG_MODE_SELECT,
			 OV16A1Q_MODE_STREAMING, &ret);
}

static void ov16a1q_stop_streaming(struct ov16a1q *ov16a1q)
{
	int ret;

	cci_write(ov16a1q->regmap, OV16A1Q_REG_MODE_SELECT,
		  OV16A1Q_MODE_STANDBY, &ret);
}

static int ov16a1q_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct ov16a1q *ov16a1q = to_ov16a1q(sd);
	struct device *dev = ov16a1q->dev;
	int ret;

	if (enable) {
		ret = pm_runtime_resume_and_get(dev);
		if (ret < 0)
			return ret;
		ret = ov16a1q_start_streaming(ov16a1q);
		if (ret) {
			pm_runtime_put(dev);
			return ret;
		}
	} else {
		ov16a1q_stop_streaming(ov16a1q);
		pm_runtime_put(dev);
	}

	return 0;
}

static const struct v4l2_subdev_video_ops ov16a1q_video_ops = {
	.s_stream = ov16a1q_s_stream,
};

static int ov16a1q_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt;
	struct v4l2_rect *crop;

	/*
	 * Never dereference a format the state does not hold: if this is
	 * called before media_entity_pads_init() the state has zero pads and
	 * get_format() returns NULL (that ordering bug crashed probe with
	 * "NULL pointer dereference at virtual address 0" once already).
	 */
	fmt = v4l2_subdev_state_get_format(state, 0);
	if (!fmt)
		return -EINVAL;

	fmt->width = OV16A1Q_MODE_WIDTH;
	fmt->height = OV16A1Q_MODE_HEIGHT;
	fmt->code = MEDIA_BUS_FMT_SBGGR8_1X8;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_DEFAULT;
	fmt->xfer_func = V4L2_XFER_FUNC_DEFAULT;

	/* Native array: the sensor bins the full 4656x3496 down to the mode. */
	crop = v4l2_subdev_state_get_crop(state, 0);
	if (crop) {
		crop->left = 0;
		crop->top = 0;
		crop->width = OV16A1Q_NATIVE_WIDTH;
		crop->height = OV16A1Q_NATIVE_HEIGHT;
	}

	return 0;
}

static int ov16a1q_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	/*
	 * Advertise the 8-bit code only, like s5kjn1 does.  The sensor
	 * streams RAW10, but the CAMSV's byte-wide packing path (PAK 0x48)
	 * is the one the main and ultra wide cameras negotiate through
	 * libcamera and the only one whose output alignment the software
	 * ISP understands: the 10-bit path delivers samples shifted left by
	 * six bits and breaks the statistics histograms.
	 */
	code->code = MEDIA_BUS_FMT_SBGGR8_1X8;

	return 0;
}

static int ov16a1q_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *sd_state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0)
		return -EINVAL;

	if (fse->code != MEDIA_BUS_FMT_SBGGR8_1X8)
		return -EINVAL;

	fse->min_width = fse->max_width = OV16A1Q_MODE_WIDTH;
	fse->min_height = fse->max_height = OV16A1Q_MODE_HEIGHT;

	return 0;
}

static int ov16a1q_get_selection(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		sel->r = *v4l2_subdev_state_get_crop(sd_state, 0);
		return 0;
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.top = 0;
		sel->r.left = 0;
		sel->r.width = OV16A1Q_NATIVE_WIDTH;
		sel->r.height = OV16A1Q_NATIVE_HEIGHT;
		return 0;
	}

	return -EINVAL;
}

static const struct v4l2_subdev_pad_ops ov16a1q_pad_ops = {
	.enum_mbus_code = ov16a1q_enum_mbus_code,
	.enum_frame_size = ov16a1q_enum_frame_size,
	.get_selection = ov16a1q_get_selection,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = v4l2_subdev_get_fmt,
};

static const struct v4l2_subdev_internal_ops ov16a1q_internal_ops = {
	.init_state = ov16a1q_init_state,
};

static const struct v4l2_subdev_ops ov16a1q_subdev_ops = {
	.video = &ov16a1q_video_ops,
	.pad = &ov16a1q_pad_ops,
};

static int ov16a1q_init_controls(struct ov16a1q *ov16a1q)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *hdl = &ov16a1q->ctrl_handler;
	s64 exposure_max, vblank_def, hblank;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 11);
	if (ret)
		return ret;

	ret = v4l2_fwnode_device_parse(ov16a1q->dev, &props);
	if (ret)
		goto error;

	ov16a1q->link_freq = v4l2_ctrl_new_int_menu(hdl, &ov16a1q_ctrl_ops,
						    V4L2_CID_LINK_FREQ, 0, 0,
						    &ov16a1q->link_freq_menu);
	if (ov16a1q->link_freq)
		ov16a1q->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	/*
	 * Mounting rotation, same as the main and ultra-wide sensors.
	 * libcamera builds properties::Rotation from this control's default
	 * value; without it the front preview comes out sideways.
	 */
	ov16a1q->rotation = v4l2_ctrl_new_std(hdl, NULL,
					      V4L2_CID_CAMERA_SENSOR_ROTATION,
					      0, 270, 90, 90);
	if (ov16a1q->rotation)
		ov16a1q->rotation->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	/*
	 * libcamera refuses to enumerate a sensor without V4L2_CID_PIXEL_RATE
	 * and uses (width + hblank) / pixelRate as the line duration; see the
	 * note on OV16A1Q_PIXEL_RATE.
	 */
	v4l2_ctrl_new_std(hdl, &ov16a1q_ctrl_ops, V4L2_CID_PIXEL_RATE,
			  OV16A1Q_PIXEL_RATE, OV16A1Q_PIXEL_RATE, 1,
			  OV16A1Q_PIXEL_RATE);

	vblank_def = OV16A1Q_MODE_FLL - OV16A1Q_MODE_HEIGHT;
	ov16a1q->vblank = v4l2_ctrl_new_std(hdl, &ov16a1q_ctrl_ops,
					    V4L2_CID_VBLANK,
					    OV16A1Q_VBLANK_MIN,
					    OV16A1Q_FLL_MAX -
					    OV16A1Q_MODE_HEIGHT,
					    1, vblank_def);

	/*
	 * The HTS register is programmed in units of 8 pixels (900 -> 7200),
	 * so the blanking is 7200 - width.  libcamera treats HBLANK
	 * (0x009e0902) as a mandatory sensor control and refuses to create
	 * the camera without it.
	 */
	hblank = OV16A1Q_MODE_LLP * 8 - OV16A1Q_MODE_WIDTH;
	ov16a1q->hblank = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_HBLANK,
					    hblank, hblank, 1, hblank);
	if (ov16a1q->hblank)
		ov16a1q->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	exposure_max = OV16A1Q_MODE_FLL - OV16A1Q_EXPOSURE_MARGIN;
	ov16a1q->exposure = v4l2_ctrl_new_std(hdl, &ov16a1q_ctrl_ops,
					      V4L2_CID_EXPOSURE,
					      OV16A1Q_EXPOSURE_MIN,
					      exposure_max,
					      OV16A1Q_EXPOSURE_STEP,
					      OV16A1Q_EXPOSURE_DEFAULT);

	ov16a1q->analogue_gain = v4l2_ctrl_new_std(hdl, &ov16a1q_ctrl_ops,
						   V4L2_CID_ANALOGUE_GAIN,
						   OV16A1Q_ANA_GAIN_MIN,
						   OV16A1Q_ANA_GAIN_MAX,
						   OV16A1Q_ANA_GAIN_STEP,
						   OV16A1Q_ANA_GAIN_DEFAULT);

	ret = v4l2_ctrl_new_fwnode_properties(hdl, &ov16a1q_ctrl_ops,
					      &props);
	if (ret)
		goto error;

	if (hdl->error) {
		ret = hdl->error;
		dev_err(ov16a1q->dev, "control init failed: %d\n", ret);
		goto error;
	}

	ov16a1q->sd.ctrl_handler = hdl;
	return 0;

error:
	v4l2_ctrl_handler_free(hdl);
	return ret;
}

static int ov16a1q_read_id(struct ov16a1q *ov16a1q, u32 *id)
{
	u64 h = 0, l = 0;
	int ret;

	ret = cci_read(ov16a1q->regmap, OV16A1Q_REG_CHIP_ID_H, &h, &ret);
	if (ret)
		return ret;
	ret = cci_read(ov16a1q->regmap, OV16A1Q_REG_CHIP_ID_L, &l, &ret);
	if (ret)
		return ret;

	*id = (h << 8) | l;
	return 0;
}

static int ov16a1q_parse_fwnode(struct ov16a1q *ov16a1q)
{
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct fwnode_handle *ep;
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(ov16a1q->dev), NULL);
	if (!ep)
		return -EINVAL;

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return ret;

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != 4) {
		dev_err(ov16a1q->dev, "expected 4 data lanes, got %u\n",
			bus_cfg.bus.mipi_csi2.num_data_lanes);
		ret = -EINVAL;
		goto out;
	}

	if (bus_cfg.nr_of_link_frequencies != 1) {
		dev_err(ov16a1q->dev, "expected one link frequency, got %u\n",
			bus_cfg.nr_of_link_frequencies);
		ret = -EINVAL;
		goto out;
	}
	ov16a1q->link_freq_menu = bus_cfg.link_frequencies[0];

out:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int ov16a1q_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ov16a1q *ov16a1q;
	u32 chip_id;
	int ret;

	ov16a1q = devm_kzalloc(dev, sizeof(*ov16a1q), GFP_KERNEL);
	if (!ov16a1q)
		return -ENOMEM;

	ov16a1q->dev = dev;

	ov16a1q->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(ov16a1q->regmap))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->regmap),
				     "failed to init regmap\n");

	ov16a1q->clk = devm_clk_get(dev, "xvclk");
	if (IS_ERR(ov16a1q->clk))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->clk),
				     "failed to get xvclk\n");

	ov16a1q->cam_camtg = devm_clk_get_optional(dev, "camsys_camtg");
	if (IS_ERR(ov16a1q->cam_camtg))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->cam_camtg),
				     "failed to get camsys_camtg\n");
	ov16a1q->cam_seninf = devm_clk_get_optional(dev, "camsys_seninf");
	if (IS_ERR(ov16a1q->cam_seninf))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->cam_seninf),
				     "failed to get camsys_seninf\n");

	ov16a1q->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ov16a1q->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->reset_gpio),
				     "failed to get reset gpio\n");

	ov16a1q->dovdd = devm_regulator_get(dev, "dovdd");
	if (IS_ERR(ov16a1q->dovdd))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->dovdd),
				     "failed to get dovdd\n");
	ov16a1q->dvdd = devm_regulator_get(dev, "dvdd");
	if (IS_ERR(ov16a1q->dvdd))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->dvdd),
				     "failed to get dvdd\n");
	ov16a1q->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(ov16a1q->avdd))
		return dev_err_probe(dev, PTR_ERR(ov16a1q->avdd),
				     "failed to get avdd\n");

	ret = ov16a1q_parse_fwnode(ov16a1q);
	if (ret)
		return ret;

	v4l2_i2c_subdev_init(&ov16a1q->sd, client, &ov16a1q_subdev_ops);
	/*
	 * libcamera opens the sensor through its /dev/v4l-subdevN node
	 * (CameraSensor -> V4L2Device); without HAS_DEVNODE no node is
	 * registered and the camera is skipped with "Failed to open V4L2
	 * device".  imx355 and s5kjn1 both set this flag.
	 */
	ov16a1q->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	ov16a1q->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ov16a1q->sd.internal_ops = &ov16a1q_internal_ops;

	ret = ov16a1q_init_controls(ov16a1q);
	if (ret)
		return ret;

	/*
	 * Initialize the source pad BEFORE v4l2_subdev_init_finalize(): the
	 * finalize call invokes ov16a1q_init_state(), which dereferences the
	 * state's per-pad format array, and that array is sized from the
	 * entity pad count at the time the state is allocated.  Pads first
	 * is also the order imx355 (and every other driver with an
	 * init_state hook) uses.
	 */
	ov16a1q->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&ov16a1q->sd.entity, 1, &ov16a1q->pad);
	if (ret) {
		dev_err(dev, "failed to init entity pads: %d\n", ret);
		goto error_ctrls;
	}

	ov16a1q->sd.state_lock = ov16a1q->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&ov16a1q->sd);
	if (ret < 0) {
		dev_err_probe(dev, ret, "subdev init error\n");
		goto error_media_entity;
	}

	/*
	 * Power the sensor once to check the chip id.  Both module vendors
	 * share the same board slot, so accept either id.
	 */
	ret = ov16a1q_power_on(dev);
	if (ret)
		goto error_subdev;

	ret = ov16a1q_read_id(ov16a1q, &chip_id);
	ov16a1q_power_off(dev);
	if (ret) {
		dev_err(dev, "failed to read chip id: %d\n", ret);
		goto error_subdev;
	}
	if (chip_id != OV16A1Q_CHIP_ID_OFILM &&
	    chip_id != OV16A1Q_CHIP_ID_QTECH) {
		dev_err(dev, "unexpected chip id 0x%04x\n", chip_id);
		ret = -ENODEV;
		goto error_subdev;
	}
	dev_info(dev, "OV16A1Q chip id 0x%04x detected\n", chip_id);

	ret = v4l2_async_register_subdev_sensor(&ov16a1q->sd);
	if (ret) {
		dev_err(dev, "failed to register subdev: %d\n", ret);
		goto error_subdev;
	}

	/*
	 * The sensor is physically off right now (the chip id check above
	 * powered it down again), so mark runtime PM as suspended rather
	 * than active: pm_runtime_idle() would schedule a runtime suspend
	 * and power the sensor down a second time, triggering unbalanced
	 * clock/regulator disables.
	 */
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);

	return 0;

error_subdev:
	v4l2_subdev_cleanup(&ov16a1q->sd);
error_media_entity:
	media_entity_cleanup(&ov16a1q->sd.entity);
error_ctrls:
	v4l2_ctrl_handler_free(ov16a1q->sd.ctrl_handler);
	return ret;
}

static void ov16a1q_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov16a1q *ov16a1q = to_ov16a1q(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(&ov16a1q->sd);
	media_entity_cleanup(&ov16a1q->sd.entity);
	v4l2_ctrl_handler_free(ov16a1q->sd.ctrl_handler);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev)) {
		ov16a1q_power_off(&client->dev);
		pm_runtime_set_suspended(&client->dev);
	}
}

static const struct dev_pm_ops ov16a1q_pm_ops = {
	SET_RUNTIME_PM_OPS(ov16a1q_power_off, ov16a1q_power_on, NULL)
};

static const struct of_device_id ov16a1q_of_match[] = {
	{ .compatible = "ovti,ov16a1q" },
	{ }
};
MODULE_DEVICE_TABLE(of, ov16a1q_of_match);

static struct i2c_driver ov16a1q_i2c_driver = {
	.driver = {
		.name = "ov16a1q",
		.pm = &ov16a1q_pm_ops,
		.of_match_table = ov16a1q_of_match,
	},
	.probe = ov16a1q_probe,
	.remove = ov16a1q_remove,
};

module_i2c_driver(ov16a1q_i2c_driver);

MODULE_DESCRIPTION("OmniVision OV16A1Q sensor driver");
MODULE_LICENSE("GPL");
