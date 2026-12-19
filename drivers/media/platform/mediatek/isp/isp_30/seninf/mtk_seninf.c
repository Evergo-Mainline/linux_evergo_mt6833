// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2022 MediaTek Inc.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/phy/phy.h>
#include <linux/debugfs.h>
#include <linux/fs.h>

extern void mtk_csi_phy_mt6833_apply_vendor(struct phy *phy);
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/videodev2.h>
#include <media/media-device.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-mc.h>
#include <media/v4l2-subdev.h>

#include "mtk_seninf_reg.h"

#define SENINF_TIMESTAMP_STEP		0x67
#define SENINF_SETTLE_DELAY		0x15
#define SENINF_HS_TRAIL_PARAMETER	0x8

#define SENINF_MAX_NUM_INPUTS		4
#define SENINF_MAX_NUM_OUTPUTS		6
#define SENINF_MAX_NUM_MUXES		6
#define SENINF_MAX_NUM_PADS		(SENINF_MAX_NUM_INPUTS + \
					 SENINF_MAX_NUM_OUTPUTS)

#define SENINF_DEFAULT_BUS_FMT		MEDIA_BUS_FMT_SGRBG10_1X10
#define SENINF_DEFAULT_WIDTH		1920
#define SENINF_DEFAULT_HEIGHT		1080

#define SENINF_PAD_10BIT		0

#define SENINF_TEST_MODEL		0
#define SENINF_NORMAL_MODEL		1
#define SENINF_ALL_ERR_IRQ_EN		0x7f
#define SENINF_IRQ_CLR_SEL		0x80000000

#define SENINF_MIPI_SENSOR		0x8

enum PIXEL_MODE {
	ONE_PIXEL_MODE  = 0x0,
	TWO_PIXEL_MODE  = 0x1,
	FOUR_PIXEL_MODE = 0x2,
};

/* Port number in the device tree. */
enum mtk_seninf_port {
	CSI_PORT_0 = 0,	/* 4D1C or 2D1C */
	CSI_PORT_1,	/* 4D1C */
	CSI_PORT_2,	/* 4D1C */
	CSI_PORT_0B,	/* 2D1C */
};

enum mtk_seninf_id {
	SENINF_1 = 0,
	SENINF_2 = 1,
	SENINF_3 = 2,
	SENINF_5 = 4,
};

static const u32 port_to_seninf_id[] = {
	[CSI_PORT_0] = SENINF_1,
	[CSI_PORT_1] = SENINF_3,
	[CSI_PORT_2] = SENINF_5,
	[CSI_PORT_0B] = SENINF_2,
};

enum mtk_seninf_phy_mode {
	SENINF_PHY_MODE_NONE,
	SENINF_PHY_MODE_4D1C,
	SENINF_PHY_MODE_2D1C,
};

enum mtk_seninf_format_flag {
	MTK_SENINF_FORMAT_BAYER = BIT(0),
	MTK_SENINF_FORMAT_DPCM = BIT(1),
	MTK_SENINF_FORMAT_JPEG = BIT(2),
	MTK_SENINF_FORMAT_INPUT_ONLY = BIT(3),
};

/**
 * struct mtk_seninf_conf - Model-specific SENINF parameters
 * @model: Model description
 * @nb_inputs: Number of SENINF inputs
 * @nb_muxes: Number of SENINF MUX (FIFO) instances
 * @nb_outputs: Number of outputs (to CAM and CAMSV instances)
 */
struct mtk_seninf_conf {
	const char *model;
	u8 nb_inputs;
	u8 nb_muxes;
	u8 nb_outputs;
};

/**
 * struct mtk_seninf_format_info - Information about media bus formats
 * @code: V4L2 media bus code
 * @flags: Flags describing the format, as a combination of MTK_SENINF_FORMAT_*
 */
struct mtk_seninf_format_info {
	u32 code;
	u32 flags;
};

/**
 * struct mtk_seninf_input - SENINF input block
 * @pad: DT port and media entity pad number
 * @seninf_id: SENINF hardware instance ID
 * @base: Memory mapped I/O based address
 * @seninf: Back pointer to the mtk_seninf
 * @phy: PHY connected to the input
 * @phy_mode: PHY operation mode (NONE when the input is not connected)
 * @bus: CSI-2 bus configuration from DT
 * @source_sd: Source subdev connected to the input
 */
struct mtk_seninf_input {
	enum mtk_seninf_port pad;
	enum mtk_seninf_id seninf_id;
	void __iomem *base;
	struct mtk_seninf *seninf;

	struct phy *phy;
	enum mtk_seninf_phy_mode phy_mode;

	struct v4l2_mbus_config_mipi_csi2 bus;

	struct v4l2_subdev *source_sd;
};

/**
 * struct mtk_seninf_mux - SENINF MUX channel
 * @pad: DT port and media entity pad number
 * @mux_id: MUX hardware instance ID
 * @base: Memory mapped I/O based address
 * @seninf: Back pointer to the mtk_seninf
 */
struct mtk_seninf_mux {
	unsigned int pad;
	unsigned int mux_id;
	void __iomem *base;
	struct mtk_seninf *seninf;
};

/**
 * struct mtk_seninf - Top-level SENINF device
 * @dev: The (platform) device
 * @phy: PHYs at the SENINF inputs
 * @num_clks: Number of clocks in the clks array
 * @clks: Clocks
 * @base: Memory mapped I/O base address
 * @media_dev: Media controller device
 * @v4l2_dev: V4L2 device
 * @subdev: V4L2 subdevice
 * @pads: Media entity pads
 * @notifier: V4L2 async notifier for source subdevs
 * @ctrl_handler: V4L2 controls handler
 * @source_format: Active format on the source pad
 * @inputs: Array of SENINF inputs
 * @muxes: Array of MUXes
 * @conf: Model-specific SENINF parameters
 * @is_testmode: Whether or not the test pattern generator is enabled
 */
struct mtk_seninf {
	struct device *dev;
	struct phy *phy[5];
	unsigned int num_clks;
	struct clk_bulk_data *clks;
	/* MT6833 has three SENINF clock domains; the bulk list only covers
	 * the first, these two optional handles cover the other two. */
	struct clk *seninf1_clk;
	struct clk *seninf2_clk;
	void __iomem *base;

	struct media_device media_dev;
	struct v4l2_device v4l2_dev;
	struct v4l2_subdev subdev;
	struct media_pad pads[SENINF_MAX_NUM_PADS];
	struct v4l2_async_notifier notifier;
	struct v4l2_ctrl_handler ctrl_handler;

	struct mtk_seninf_input inputs[SENINF_MAX_NUM_INPUTS];
	struct mtk_seninf_mux muxes[SENINF_MAX_NUM_MUXES];

	const struct mtk_seninf_conf *conf;

	bool is_testmode;
	bool mt6833;
	/*
	 * The sink pad whose format libcamera configured last.  The media
	 * links of all bound sensors stay enabled all the time (nothing
	 * toggles them per camera), so the enabled-link lookup used before
	 * always picked the first sensor; the format write is the only
	 * per-camera signal there is.  -1 = none yet.
	 */
	int last_fmt_sink;
	/*
	 * The input that seninf_s_stream() started for source pad 4.  The
	 * routing table is static and pairs that pad with sink 0, so a second
	 * camera (ultra wide / front) is picked by its enabled media link;
	 * the stop call has to land on the same input even if the link was
	 * torn down in between.
	 */
	struct mtk_seninf_input *stream_input;
	struct dentry *dbg;
};

inline struct mtk_seninf *sd_to_mtk_seninf(struct v4l2_subdev *sd)
{
	return container_of(sd, struct mtk_seninf, subdev);
}

static inline bool mtk_seninf_pad_is_sink(struct mtk_seninf *priv,
					  unsigned int pad)
{
	return pad < priv->conf->nb_inputs;
}

static inline bool mtk_seninf_pad_is_source(struct mtk_seninf *priv,
					    unsigned int pad)
{
	return !mtk_seninf_pad_is_sink(priv, pad);
}

/* -----------------------------------------------------------------------------
 * Formats
 */

static const struct mtk_seninf_format_info mtk_seninf_formats[] = {
	{
		.code = MEDIA_BUS_FMT_SBGGR8_1X8,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGBRG8_1X8,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGRBG8_1X8,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SRGGB8_1X8,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SBGGR10_1X10,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGBRG10_1X10,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SBGGR12_1X12,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGBRG12_1X12,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGRBG12_1X12,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SRGGB12_1X12,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SBGGR14_1X14,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGBRG14_1X14,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGRBG14_1X14,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SRGGB14_1X14,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SBGGR16_1X16,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGBRG16_1X16,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SGRBG16_1X16,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_SRGGB16_1X16,
		.flags = MTK_SENINF_FORMAT_BAYER,
	}, {
		.code = MEDIA_BUS_FMT_UYVY8_1X16,
	}, {
		.code = MEDIA_BUS_FMT_VYUY8_1X16,
	}, {
		.code = MEDIA_BUS_FMT_YUYV8_1X16,
	}, {
		.code = MEDIA_BUS_FMT_YVYU8_1X16,
	}, {
		.code = MEDIA_BUS_FMT_JPEG_1X8,
		.flags = MTK_SENINF_FORMAT_JPEG,
	}, {
		.code = MEDIA_BUS_FMT_S5C_UYVY_JPEG_1X8,
		.flags = MTK_SENINF_FORMAT_JPEG,
	},
	/* Keep the input-only formats last. */
	{
		.code = MEDIA_BUS_FMT_SGRBG10_DPCM8_1X8,
		.flags = MTK_SENINF_FORMAT_DPCM | MTK_SENINF_FORMAT_INPUT_ONLY,
	}, {
		.code = MEDIA_BUS_FMT_SRGGB10_DPCM8_1X8,
		.flags = MTK_SENINF_FORMAT_DPCM | MTK_SENINF_FORMAT_INPUT_ONLY,
	}, {
		.code = MEDIA_BUS_FMT_SBGGR10_DPCM8_1X8,
		.flags = MTK_SENINF_FORMAT_DPCM | MTK_SENINF_FORMAT_INPUT_ONLY,
	}, {
		.code = MEDIA_BUS_FMT_SGBRG10_DPCM8_1X8,
		.flags = MTK_SENINF_FORMAT_DPCM | MTK_SENINF_FORMAT_INPUT_ONLY,
	}
};

static const struct mtk_seninf_format_info *mtk_seninf_format_info(u32 code)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mtk_seninf_formats); ++i) {
		if (mtk_seninf_formats[i].code == code)
			return &mtk_seninf_formats[i];
	}

	return NULL;
}

/* -----------------------------------------------------------------------------
 * I/O Accessors
 */
static u32 mtk_seninf_read(struct mtk_seninf *priv, u32 reg)
{
	return readl(priv->base + reg);
}

static void mtk_seninf_write(struct mtk_seninf *priv, u32 reg, u32 value)
{
	writel(value, priv->base + reg);
}

static void __mtk_seninf_update(struct mtk_seninf *priv, u32 reg,
				u32 mask, u32 value)
{
	u32 val = mtk_seninf_read(priv, reg);

	mtk_seninf_write(priv, reg, (val & ~mask) | (value & mask));
}

#define mtk_seninf_update(priv, reg, field, val)			\
	__mtk_seninf_update(priv, reg, reg##_##field,		\
			    FIELD_PREP(reg##_##field, val))

static u32 mtk_seninf_input_read(struct mtk_seninf_input *input, u32 reg)
{
	return readl(input->base + reg);
}

static void mtk_seninf_input_write(struct mtk_seninf_input *input, u32 reg,
				   u32 value)
{
	writel(value, input->base + reg);
}

static void __mtk_seninf_input_update(struct mtk_seninf_input *input, u32 reg,
				      u32 mask, u32 value)
{
	u32 val = mtk_seninf_input_read(input, reg);

	mtk_seninf_input_write(input, reg, (val & ~mask) | (value & mask));
}

#define mtk_seninf_input_update(input, reg, field, val)			\
	__mtk_seninf_input_update(input, reg, reg##_##field,	\
				  FIELD_PREP(reg##_##field, val))

static u32 mtk_seninf_mux_read(struct mtk_seninf_mux *mux, u32 reg)
{
	return readl(mux->base + reg);
}

static void mtk_seninf_mux_write(struct mtk_seninf_mux *mux, u32 reg,
				 u32 value)
{
	writel(value, mux->base + reg);
}

static void __mtk_seninf_mux_update(struct mtk_seninf_mux *mux, u32 reg,
				    u32 mask, u32 value)
{
	u32 val = mtk_seninf_mux_read(mux, reg);

	mtk_seninf_mux_write(mux, reg, (val & ~mask) | (value & mask));
}

#define mtk_seninf_mux_update(mux, reg, field, val)			\
	__mtk_seninf_mux_update(mux, reg, reg##_##field,	\
				FIELD_PREP(reg##_##field, val))

/* -----------------------------------------------------------------------------
 * Hardware Configuration
 *
 * The SENINF is the camera sensor interface. On the input side it contains
 * input channels (also named SENINF), each made of a CSI-2 receiver, an
 * interface for parallel sensors, and a test pattern generator. The inputs are
 * routed through a N:M crossbar switch (TOP MUX) to VC/DT filters with a FIFO
 * (MUX). The MUX are routed to another N:M crossbar switch (CAM MUX), whose
 * output is then connected to other IP cores.
 *
 *            +-------------------------------------------------------+
 *            | SENINF                                                |
 *            |                                                       |
 * +-------+  |   +----------+    TOP MUX                             |
 * |       |  |   |  SENINF  |      |\                        CAM MUX |
 * | D-PHY | ---> | CSI-2 RX | ---> | |      +------------+      |\   |
 * |       |  |   |   TPG    |   -> | | ---> | MUX (FIFO) | ---> | | ---> CAMSV
 * +-------+  |   +----------+   -> | |      +------------+   -> | |  |
 *            |                     |/                        -> | |  |
 *            |                                                  |/   |
 *            |                                                       |
 *    ...     |       ...                         ...                --->
 *            |                                                       |
 *            |                                                       |
 *            +-------------------------------------------------------+
 *
 * The number of PHYs, SENINF and MUX differ between SoCs. MT8167 has a single
 * MUX and thus no output CAM MUX crossbar switch.
 */

static void mtk_seninf_csi2_setup_phy(struct mtk_seninf *priv)
{
	/* CSI0 */
	if (priv->inputs[CSI_PORT_0].phy) {
		struct mtk_seninf_input *input = &priv->inputs[CSI_PORT_0];

		mtk_seninf_update(priv, SENINF_TOP_PHY_SENINF_CTL_CSI0,
				  DPHY_MODE, 0 /* 4D1C*/);
		mtk_seninf_update(priv, SENINF_TOP_PHY_SENINF_CTL_CSI0,
				  CK_SEL_1, input->bus.clock_lane);
		mtk_seninf_update(priv, SENINF_TOP_PHY_SENINF_CTL_CSI0,
				  CK_SEL_2, 2);
		mtk_seninf_update(priv, SENINF_TOP_PHY_SENINF_CTL_CSI0,
				  PHY_SENINF_LANE_MUX_CSI0_EN, 1);
	}

	/* CSI1 */
	if (priv->inputs[CSI_PORT_1].phy) {
		struct mtk_seninf_input *input = &priv->inputs[CSI_PORT_1];

		mtk_seninf_update(priv, SENINF_TOP_PHY_SENINF_CTL_CSI1,
				  DPHY_MODE, 0 /* 4D1C */);
		mtk_seninf_update(priv, SENINF_TOP_PHY_SENINF_CTL_CSI1,
				  CK_SEL_1, input->bus.clock_lane);
		mtk_seninf_update(priv, SENINF_TOP_PHY_SENINF_CTL_CSI1,
				  PHY_SENINF_LANE_MUX_CSI1_EN, 1);
	}
}

static void mtk_seninf_input_setup_csi2_rx(struct mtk_seninf_input *input)
{
	unsigned int lanes[4] = { };
	unsigned int i;

	/*
	 * Configure data lane muxing. In 2D1C mode, lanes 0 to 2 correspond to
	 * CSIx[AB]_L{0,1,2}, and in 4D1C lanes 0 to 5 correspond to
	 * CSIxA_L{0,1,2}, CSIxB_L{0,1,2}.
	 *
	 * The clock lane must be skipped when calculating the index of the
	 * physical data lane. For instance, in 4D1C mode, the sensor clock
	 * lane is typically connected to lane 2 (CSIxA_L2), and the sensor
	 * data lanes 0-3 to lanes 1 (CSIxA_L1), 3 (CSIxB_L0), 0 (CSIxA_L0) and
	 * 4 (CSIxB_L1). The when skipping the clock lane, the data lane
	 * indices become 1, 2, 0 and 3.
	 */
	for (i = 0; i < input->bus.num_data_lanes; ++i) {
		lanes[i] = input->bus.data_lanes[i];
		if (lanes[i] > input->bus.clock_lane)
			lanes[i]--;
	}

	mtk_seninf_input_update(input, MIPI_RX_CON24_CSI0,
				CSI0_BIST_LN0_MUX, lanes[0]);
	mtk_seninf_input_update(input, MIPI_RX_CON24_CSI0,
				CSI0_BIST_LN1_MUX, lanes[1]);
	mtk_seninf_input_update(input, MIPI_RX_CON24_CSI0,
				CSI0_BIST_LN2_MUX, lanes[2]);
	mtk_seninf_input_update(input, MIPI_RX_CON24_CSI0,
				CSI0_BIST_LN3_MUX, lanes[3]);
}

static void mtk_seninf_input_setup_csi2(struct mtk_seninf_input *input,
					struct v4l2_subdev_state *state)
{
	const struct mtk_seninf_format_info *fmtinfo;
	const struct v4l2_mbus_framefmt *format;
	unsigned int dpcm;
	unsigned int data_lane_num = input->bus.num_data_lanes;
	unsigned int data_header_order = 1;
	unsigned int val = 0;

	format = v4l2_subdev_state_get_format(state, input->pad, 0);
	fmtinfo = mtk_seninf_format_info(format->code);

	/* Configure timestamp */
	mtk_seninf_input_write(input, SENINF_TG1_TM_STP, SENINF_TIMESTAMP_STEP);

	/* HQ */
	mtk_seninf_input_write(input, SENINF_TG1_PH_CNT, 0x0);
	mtk_seninf_input_write(input, SENINF_TG1_SEN_CK, 0x10001);

	/* First Enable Sensor interface and select pad (0x1a04_0200) */
	mtk_seninf_input_update(input, SENINF_CTRL, SENINF_EN, 1);
	mtk_seninf_input_update(input, SENINF_CTRL, PAD2CAM_DATA_SEL, SENINF_PAD_10BIT);
	mtk_seninf_input_update(input, SENINF_CTRL, SENINF_SRC_SEL, 0);
	mtk_seninf_input_update(input, SENINF_CTRL_EXT, SENINF_CSI2_IP_EN, 1);
	mtk_seninf_input_update(input, SENINF_CTRL_EXT, SENINF_NCSI2_IP_EN, 0);

	/* DPCM Enable */
	dpcm = fmtinfo->flags & MTK_SENINF_FORMAT_DPCM ? 0x2a : 0;
	val = 1 << ((dpcm == 0x2a) ? 15 : ((dpcm & 0xF) + 7));
	mtk_seninf_input_write(input, SENINF_CSI2_DPCM, val);

	/* Settle delay */
	mtk_seninf_input_update(input, SENINF_CSI2_LNRD_TIMING,
				DATA_SETTLE_PARAMETER, SENINF_SETTLE_DELAY);

	/* HQ */
	mtk_seninf_input_write(input, SENINF_CSI2_LNRC_FSM, 0x10);

	/* CSI2 control */
	val = mtk_seninf_input_read(input, SENINF_CSI2_CTL)
	    | (data_header_order << 16) | 0x10 | ((1 << data_lane_num) - 1);
	mtk_seninf_input_write(input, SENINF_CSI2_CTL, val);

	mtk_seninf_input_update(input, SENINF_CSI2_RESYNC_MERGE_CTL,
				BYPASS_LANE_RESYNC, 0);
	mtk_seninf_input_update(input, SENINF_CSI2_RESYNC_MERGE_CTL, CDPHY_SEL, 0);
	mtk_seninf_input_update(input, SENINF_CSI2_RESYNC_MERGE_CTL,
				CPHY_LANE_RESYNC_CNT, 3);
	mtk_seninf_input_update(input, SENINF_CSI2_MODE, CSR_CSI2_MODE, 0);
	mtk_seninf_input_update(input, SENINF_CSI2_MODE, CSR_CSI2_HEADER_LEN, 0);
	mtk_seninf_input_update(input, SENINF_CSI2_DPHY_SYNC, SYNC_SEQ_MASK_0, 0xff00);
	mtk_seninf_input_update(input, SENINF_CSI2_DPHY_SYNC, SYNC_SEQ_PAT_0, 0x001d);

	mtk_seninf_input_update(input, SENINF_CSI2_CTL, CLOCK_HS_OPTION, 0);
	mtk_seninf_input_update(input, SENINF_CSI2_CTL, HSRX_DET_EN, 0);
	mtk_seninf_input_update(input, SENINF_CSI2_CTL, HS_TRAIL_EN, 1);
	mtk_seninf_input_update(input, SENINF_CSI2_HS_TRAIL, HS_TRAIL_PARAMETER,
				SENINF_HS_TRAIL_PARAMETER);

	/* Set debug port to output packet number */
	mtk_seninf_input_update(input, SENINF_CSI2_DGB_SEL, DEBUG_EN, 1);
	mtk_seninf_input_update(input, SENINF_CSI2_DGB_SEL, DEBUG_SEL, 0x1a);

	/* HQ */
	mtk_seninf_input_write(input, SENINF_CSI2_SPARE0, 0xfffffffe);

	/* Enable CSI2 IRQ mask */
	/* Turn on all interrupt */
	mtk_seninf_input_write(input, SENINF_CSI2_INT_EN, 0xffffffff);
	/* Write clear CSI2 IRQ */
	mtk_seninf_input_write(input, SENINF_CSI2_INT_STATUS, 0xffffffff);
	/* Enable CSI2 Extend IRQ mask */
	/* Turn on all interrupt */
	mtk_seninf_input_update(input, SENINF_CTRL, CSI2_SW_RST, 1);
	udelay(1);
	mtk_seninf_input_update(input, SENINF_CTRL, CSI2_SW_RST, 0);
}

static void mtk_seninf_mux_setup(struct mtk_seninf_mux *mux,
				 struct mtk_seninf_input *input,
				 struct v4l2_subdev_state *state)
{
	const struct mtk_seninf_format_info *fmtinfo;
	const struct v4l2_mbus_framefmt *format;
	unsigned int pix_sel_ext;
	unsigned int pix_sel;
	unsigned int hs_pol = 0;
	unsigned int vs_pol = 0;
	unsigned int pixel_mode = TWO_PIXEL_MODE;
	unsigned int val;

	format = v4l2_subdev_state_get_format(state, input->pad, 0);
	fmtinfo = mtk_seninf_format_info(format->code);

	/* Enable mux */
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_MUX_EN, 1);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_SRC_SEL,
			      SENINF_MIPI_SENSOR);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL_EXT,
			      SENINF_SRC_SEL_EXT, SENINF_NORMAL_MODEL);

	switch (pixel_mode) {
	case 1: /* 2 Pixel */
		pix_sel_ext = 0;
		pix_sel = 1;
		break;
	case 2: /* 4 Pixel */
		pix_sel_ext = 1;
		pix_sel = 0;
		break;
	default: /* 1 Pixel */
		pix_sel_ext = 0;
		pix_sel = 0;
		break;
	}

	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL_EXT,
			      SENINF_PIX_SEL_EXT, pix_sel_ext);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_PIX_SEL, pix_sel);

	if (!(fmtinfo->flags & MTK_SENINF_FORMAT_JPEG)) {
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FULL_WR_EN, 2);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FLUSH_EN, 0x1b);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_PUSH_EN, 0x1f);
	} else {
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FULL_WR_EN, 0);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FLUSH_EN, 0x18);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_PUSH_EN, 0x1e);
	}

	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_HSYNC_POL, hs_pol);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_VSYNC_POL, vs_pol);

	val = mtk_seninf_mux_read(mux, SENINF_MUX_CTRL);
	mtk_seninf_mux_write(mux, SENINF_MUX_CTRL, val |
			     SENINF_MUX_CTRL_SENINF_IRQ_SW_RST |
			     SENINF_MUX_CTRL_SENINF_MUX_SW_RST);
	mtk_seninf_mux_write(mux, SENINF_MUX_CTRL, val &
			     ~(SENINF_MUX_CTRL_SENINF_IRQ_SW_RST |
			       SENINF_MUX_CTRL_SENINF_MUX_SW_RST));

	/* HQ */
	mtk_seninf_mux_write(mux, SENINF_MUX_SPARE, 0xc2000);
}

static void mtk_seninf_top_mux_setup(struct mtk_seninf *priv,
				     enum mtk_seninf_id seninf_id,
				     struct mtk_seninf_mux *mux)
{
	unsigned int val;

	/*
	 * Use the top mux (from SENINF input to MUX) to configure routing, and
	 * hardcode a 1:1 mapping from the MUX instances to the SENINF outputs.
	 */
	val = mtk_seninf_read(priv, SENINF_TOP_MUX_CTRL)
		& ~(0xf << (mux->mux_id * 4));
	val |= (seninf_id & 0xf) << (mux->mux_id * 4);
	mtk_seninf_write(priv, SENINF_TOP_MUX_CTRL, val);

	mtk_seninf_write(priv, SENINF_TOP_CAM_MUX_CTRL, 0x76541010);
}

static void seninf_enable_test_pattern(struct mtk_seninf *priv,
				       struct v4l2_subdev_state *state)
{
	struct mtk_seninf_input *input = &priv->inputs[CSI_PORT_0];
	struct mtk_seninf_mux *mux = &priv->muxes[0];
	const struct mtk_seninf_format_info *fmtinfo;
	const struct v4l2_mbus_framefmt *format;
	unsigned int val;
	unsigned int pixel_mode = TWO_PIXEL_MODE;
	unsigned int pix_sel_ext;
	unsigned int pix_sel;
	unsigned int hs_pol = 0;
	unsigned int vs_pol = 0;
	unsigned int seninf = 0;
	unsigned int mux_id = mux->mux_id;

	format = v4l2_subdev_state_get_format(state, priv->conf->nb_inputs, 0);
	fmtinfo = mtk_seninf_format_info(format->code);

	mtk_seninf_update(priv, SENINF_TOP_CTRL, MUX_LP_MODE, 0);

	mtk_seninf_update(priv, SENINF_TOP_CTRL, SENINF_PCLK_EN, 1);
	mtk_seninf_update(priv, SENINF_TOP_CTRL, SENINF2_PCLK_EN, 1);

	mtk_seninf_input_update(input, SENINF_CTRL, SENINF_EN, 1);
	mtk_seninf_input_update(input, SENINF_CTRL, SENINF_SRC_SEL, 1);
	mtk_seninf_input_update(input, SENINF_CTRL_EXT,
				SENINF_TESTMDL_IP_EN, 1);

	mtk_seninf_input_update(input, SENINF_TG1_TM_CTL, TM_EN, 1);
	mtk_seninf_input_update(input, SENINF_TG1_TM_CTL, TM_PAT, 0xc);
	mtk_seninf_input_update(input, SENINF_TG1_TM_CTL, TM_VSYNC, 4);
	mtk_seninf_input_update(input, SENINF_TG1_TM_CTL, TM_DUMMYPXL, 0x28);

	if (fmtinfo->flags & MTK_SENINF_FORMAT_BAYER)
		mtk_seninf_input_update(input, SENINF_TG1_TM_CTL, TM_FMT, 0x0);
	else
		mtk_seninf_input_update(input, SENINF_TG1_TM_CTL, TM_FMT, 0x1);

	switch (format->code) {
	case MEDIA_BUS_FMT_UYVY8_1X16:
	case MEDIA_BUS_FMT_VYUY8_1X16:
	case MEDIA_BUS_FMT_YUYV8_1X16:
	case MEDIA_BUS_FMT_YVYU8_1X16:
		mtk_seninf_input_write(input, SENINF_TG1_TM_SIZE,
				       (format->height + 8) << 16 |
				       format->width * 2);
		break;
	default:
		mtk_seninf_input_write(input, SENINF_TG1_TM_SIZE,
				       (format->height + 8) << 16 |
				       format->width);
		break;
	}

	mtk_seninf_input_write(input, SENINF_TG1_TM_CLK, 0x8);
	mtk_seninf_input_write(input, SENINF_TG1_TM_STP, 0x1);

	/* Set top mux */
	val = (mtk_seninf_read(priv, SENINF_TOP_MUX_CTRL) & (~(0xf << (mux_id * 4)))) |
		((seninf & 0xf) << (mux_id * 4));
	mtk_seninf_write(priv, SENINF_TOP_MUX_CTRL, val);

	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_MUX_EN, 1);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL_EXT,
			      SENINF_SRC_SEL_EXT, SENINF_TEST_MODEL);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_SRC_SEL, 1);

	switch (pixel_mode) {
	case 1:
		pix_sel_ext = 0;
		pix_sel = 1;
		break;
	case 2:
		pix_sel_ext = 1;
		pix_sel = 0;
		break;
	default:
		pix_sel_ext = 0;
		pix_sel = 0;
		break;
	}

	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL_EXT,
			      SENINF_PIX_SEL_EXT, pix_sel_ext);

	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_PIX_SEL, pix_sel);

	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_PUSH_EN, 0x1f);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FLUSH_EN, 0x1b);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FULL_WR_EN, 2);

	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_HSYNC_POL, hs_pol);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_VSYNC_POL, vs_pol);
	mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, SENINF_HSYNC_MASK, 1);

	mtk_seninf_mux_write(mux, SENINF_MUX_INTEN,
			     SENINF_IRQ_CLR_SEL | SENINF_ALL_ERR_IRQ_EN);

	mtk_seninf_mux_write(mux, SENINF_MUX_CTRL,
			     mtk_seninf_mux_read(mux, SENINF_MUX_CTRL) |
			     SENINF_MUX_CTRL_SENINF_IRQ_SW_RST |
			     SENINF_MUX_CTRL_SENINF_MUX_SW_RST);
	udelay(1);
	mtk_seninf_mux_write(mux, SENINF_MUX_CTRL,
			     mtk_seninf_mux_read(mux, SENINF_MUX_CTRL) &
			     ~(SENINF_MUX_CTRL_SENINF_IRQ_SW_RST |
			       SENINF_MUX_CTRL_SENINF_MUX_SW_RST));

	//check this
	mtk_seninf_write(priv, SENINF_TOP_CAM_MUX_CTRL, 0x76540010);

	dev_dbg(priv->dev, "%s: OK\n", __func__);
}

/* MT6833 (ISP6s) has a different SENINF register layout than the MT8365
 * templates: TOP mux at 0x0010, CAM_MUX packed in 0x0400.., CSI2 control at
 * 0x0210, CSI2 block at 0x0a00, MUX control at 0x0d00 (enable is BIT(0)).
 * When this table was first captured, six registers the vendor sets were
 * missing from it: 0x0100, 0x02f8 and the 0x0618/0x061c pair (plus the same
 * pair in the CSI2 instance-2 window at 0x2618/0x261c).  They are added here
 * because everything else in the snapshot matched byte for byte, so these were
 * the only writes we did not make at all.
 */
struct mt6833_seninf_reg {
	u16 off;
	u32 val;
};

static const struct mt6833_seninf_reg mt6833_seninf_golden[] = {
	{ 0x0008, 0x32100000 },
	{ 0x0010, 0x03020202 },
	{ 0x0014, 0x00000004 },
	/*
	 * No {0x0064, 1} here: the TOP PHY port selectors 0x60..0x74 are
	 * written per camera from cam->phy_port in mtk_seninf_mt6833_start(),
	 * and replaying the snapshot value would briefly enable the main
	 * sensor's PHY while a different camera is starting.
	 */
	{ 0x0080, 0x00000100 },
	{ 0x0084, 0x00000100 },
	{ 0x00f8, 0x00ff0000 },
	{ 0x00fc, 0x000f0040 },
	{ 0x0100, 0x02800000 },
	{ 0x02f8, 0x00ff0000 },
	{ 0x0400, 0x03020100 },
	{ 0x0404, 0x07060104 },
	{ 0x0408, 0x0b0a0908 },
	{ 0x040c, 0x0f0e0d0c },
	{ 0x0410, 0x0000e021 },
	{ 0x0418, 0x0000ffff },
	{ 0x0420, 0x002b0003 },
	{ 0x0434, 0x00300103 },
	{ 0x0480, 0x00000100 },
	{ 0x04f8, 0x00ff0000 },
	{ 0x0500, 0x00000002 },
	{ 0x0504, 0x0c000ff0 },
	{ 0x0508, 0x0c000ff0 },
	{ 0x0510, 0x00000002 },
	{ 0x0520, 0x00000002 },
	{ 0x0530, 0x00000002 },
	{ 0x0540, 0x00000002 },
	{ 0x0550, 0x00000002 },
	{ 0x0554, 0x0bf0027c },
	{ 0x0558, 0x0bf0027c },
	{ 0x0560, 0x00000002 },
	{ 0x0570, 0x00000002 },
	{ 0x0580, 0x00000002 },
	{ 0x0590, 0x00000002 },
	{ 0x05a0, 0x00000002 },
	{ 0x05b0, 0x00000002 },
	{ 0x05c0, 0x00000002 },
	{ 0x05d0, 0x00000002 },
	{ 0x05e0, 0x00000002 },
	{ 0x05f0, 0x00000002 },
	{ 0x0618, 0x00010030 },
	{ 0x061c, 0x87654321 },
	{ 0x0d00, 0x00000001 },
	{ 0x0d04, 0x001f0208 },
	{ 0x0d10, 0x80000000 },
	{ 0x0d20, 0x0c000ff0 },
	{ 0x0d28, 0x01fd0000 },
	{ 0x0d30, 0x0c000ff0 },
	{ 0x2200, 0x00000001 },
	{ 0x2210, 0x00000001 },
	{ 0x22f8, 0x00ff0000 },
	{ 0x2618, 0x00010030 },
	{ 0x261c, 0x87654321 },
	{ 0x2a00, 0x0000000f },
	{ 0x2a04, 0x001f0036 },
	{ 0x2a10, 0x00000106 },
	{ 0x2a20, 0x002b0011 },
	{ 0x2a24, 0x00300111 },
	{ 0x2a60, 0x00000100 },
	{ 0x2a64, 0x00000200 },
	{ 0x2a80, 0x00010810 },
	{ 0x2a84, 0x10081818 },
	{ 0x2a90, 0x01800990 },
	{ 0x2a94, 0x11881998 },
	{ 0x2aa0, 0x02400a51 },
	{ 0x2aa4, 0x12481a59 },
	{ 0x2ab0, 0x03c00bd0 },
	{ 0x2ab4, 0x13c81bd8 },
	{ 0x2ac0, 0x80000000 },
	{ 0x2ac8, 0x00000325 },
	{ 0x2ad0, 0x00020000 },
	{ 0x2ad4, 0x13ec002b },
	{ 0x2adc, 0x000014d1 },
	{ 0x2ae0, 0x00020000 },
	{ 0x2af8, 0x00ff0000 },
	{ 0x2afc, 0x00070007 },
	/*
	 * Lane deskew / settle table (CSI2 block + 0x104..0x118).
	 *
	 * These four are the only registers in the whole SENINF window that the
	 * vendor sets while streaming and this driver never wrote at all.  The
	 * same four values appear identically on every one of the six SENINF
	 * instances in a live snapshot, i.e. they are generic MIPI receiver
	 * initialisation rather than anything port specific, which is why they
	 * can be applied here alongside the rest of the CSI2 block.
	 */
	{ 0x2b04, 0x2e2d2c2b },
	{ 0x2b08, 0x1f1d192f },
	{ 0x2b0c, 0x00002422 },
	{ 0x2b18, 0x12121212 },
	/*
	 * Mux 0 extended configuration (0x0d00 block + 0x40 / 0xa0 / 0xa4 /
	 * 0xf0).  Present on stock only for mux 0 and mux 1 -- the two muxes
	 * that are actually enabled -- and mux 0's words differ from mux 1's,
	 * so they are per-mux state rather than more common initialisation.
	 */
	/*
	 * mux0 frame geometry / beat configuration.  These three are set by
	 * stock only when it actually starts streaming (they read 0 while the
	 * camera is closed), and the capture this table came from had the two
	 * upper ones wrong: 0x0d40 was 0x00010001 and 0x0da0 was 0xc5604600.
	 * A live streaming dump of the same board reads 0x00020002 and
	 * 0x40004000, with 0x0da4 holding the frame's pixel count
	 * (0x00bf4000 = 4080 * 3072).  With the stale pair the mux never
	 * pushes anything, so the consumer only ever sees VS/SOF.
	 */
	{ 0x0d40, 0x00020002 },
	{ 0x0da0, 0x40004000 },
	{ 0x0da4, 0x00bf4000 },
	{ 0x0df0, 0x00ff0000 },
};

#define MT6833_TOP_MUX_CTRL	0x0010
#define MT6833_CAM_MUX_CTRL	0x0400
#define MT6833_CAM_MUX_OPT	0x0420
#define MT6833_CAM_MUX_CHK0	0x0500
#define MT6833_CAM_MUX_CHK1	0x0504
#define MT6833_CSI2_CTRL	0x2210
#define MT6833_CSI2_BLOCK	0x2a00

/*
 * Drive the sensor's *second* virtual channel the way the stock stack does.
 *
 * The S5KJN1 emits two streams on one 4-lane link: VC0 / DT 0x2b (RAW10,
 * 4080x3072) and VC1 / DT 0x30 (byte-wide, 636x3056, PDAF metadata).  Android
 * fans them out in the SENINF crossbar to two consumers - cammux0 -> CAM_A
 * for the image and cammux5 -> CAMSV (0x1a092000) for the metadata - and the
 * CAMSV side is the only one we have a complete, known-working reference for.
 * So mux1 and cammux5 are programmed from the live Android snapshot instead of
 * being disabled.
 *
 * The captured values, all absolute offsets from the SENINF base:
 *
 *   mux0   0d00=00000001 0d04=001f0208 0d10=80000000
 *          0d20=0c000ff0 0d28=01fd0000 0d30=0c000ff0
 *   mux1   1d00=00000001 1d04=001f0209 1d10=80000000 1d18=00000004
 *          1d20=0bf0027c 1d28=004f0000 1d30=0bf0027b 1d34=0000027b
 *
 * i.e. mux1 is mux0 with the source selector one higher (0x09 vs 0x08), one
 * extra register, and its window set to 636x3056.
 *
 *   cammux  0404=07060104 (cammux5 <- 1)  0434=00300103 (VC1, DT 0x30)
 *           0550=00000002 0554=0bf0027c 0558=0bf0027c
 *
 * Note the check window packs height<<16 | width, which is why cammux5 reads
 * 0x0bf0027c and cammux0 0x0c000ff0.
 *
 * Why the default is 0 (main image).  Routing cammux5 at the PDAF stream is
 * what the vendor stack does, but it makes CAMSV's TG geometry -- which the
 * driver takes from the V4L2 negotiation, 4080x3072 -- disagree with the
 * stream that actually arrives, 636x3056.  A TG whose programmed line width
 * is 6.4x the real one can never fill a line, so it never completes a frame,
 * no frame-end event is raised and IMGO stays idle.  That one mismatch was
 * the entire "frames never end" mystery.
 *
 * Measured with cammux5 <- mux0: 0x1a8 walks the full 0x00bf4000
 * (12,533,760 = 4080*3072), 0x1ac reads back as (4080<<16)|3072, and both
 * wrap every frame -- the first real frame cadence this port has seen.
 */
static bool mt6833_pdaf_mux __read_mostly = false;
module_param(mt6833_pdaf_mux, bool, 0644);
MODULE_PARM_DESC(mt6833_pdaf_mux,
		 "Route cammux5/mux1 to the sensor's VC1 PDAF stream like the vendor stack (default: 0 = main image via mux0/VC0)");

/*
 * Data lane swizzle, experiment knob only.
 *
 * MIPI_RX_CON24_CSI0 (offset 0x0824 inside every SENINF instance window) holds
 * four nibbles that pick which physical D-PHY lane feeds logical data lane
 * 0..3.  That is the same thing mtk_seninf_input_setup_csi2_rx() programs from
 * the DT "data-lanes" property -- except that function never runs on MT6833,
 * because mtk_seninf_start() takes the mt6833 early return first, so the DT
 * lane order is silently ignored and only the reset value is in effect.
 *
 * Every stock MT6833 snapshot (idle, main streaming, ultra wide streaming)
 * has this register at zero, so the SoC does work with the reset value and
 * this is *not* expected to be the fix -- it exists so that a module whose
 * flex is wired in a different order can be tried without a rebuild:
 *
 *   bits 25:24 -> LN0 mux     bits 29:28 -> LN2 mux
 *   bits 27:26 -> LN1 mux     bits 31:30 -> LN3 mux
 *
 * e.g. 0x0e4a0000 walks LN0<-2, LN1<-1, LN2<-3, LN3<-0.
 * 0xffffffff (the default) leaves the hardware alone.
 */
static unsigned int mt6833_lane_mux __read_mostly = 0xffffffff;
module_param(mt6833_lane_mux, uint, 0644);
MODULE_PARM_DESC(mt6833_lane_mux,
		 "Override MIPI_RX_CON24_CSI0 data lane mux (nibbles LN3..LN0 at bits 31:24); 0xffffffff = leave as is");
/*
 * The CSI2 receiver sits at 0x0a00 inside its own SENINF instance, so these
 * are offsets from input->base.  MT6833_CSI2_BLOCK above is instance 2's
 * *absolute* offset (0x2000 + 0x0a00); adding it to input->base as well, as
 * an earlier revision did, put the whole receiver programming at 0x4a00 --
 * SENINF instance 4, whose window reads all zero in a live Android streaming
 * dump.  Instance 2 was then configured twice, once correctly by the golden
 * table and once at an address the vendor never touches.
 */
#define MT6833_CSI2_CTRL_OFF	0x0210
#define MT6833_CSI2_OFF		0x0a00
#define MT6833_MUX_CTRL		0x0d00
#define MT6833_MUX_CTRL_1	0x0d04
#define MT6833_CAMSV_CAMMUX	5

/*
 * Per input description of the two cameras this board carries, taken from a
 * live dump of the SENINF window on stock MIUI with each camera previewing.
 * The vendor crossbar gives every camera its own CSI2 receiver instance, its
 * own PHY port and its own D-PHY digital values; feeding CAMSV from the
 * second camera needs all three, which is why replaying the main sensor's
 * snapshot for it produced no data at all.
 *
 * cammux_chk is the CAMMUX check window, packed height << 16 | width.
 */
struct mt6833_cam_cfg {
	unsigned int seninf_id;
	unsigned int phy_port;
	u32 phy_dig;		/* 0x9400 */
	u32 phy_dig2;		/* 0x9c00 */
	u32 phy_8430;
	u32 phy_8c40;
	u32 top_mux;		/* 0x0010 */
	u32 csi2_opt0;
	u32 csi2_opt0_off;
	u32 csi2_opt1;
	u32 csi2_opt1_off;
	u32 cammux_chk;
	u32 mux_win2;		/* 0x0d28 */
	u32 mux_win3;		/* 0x0d30 */
	bool mux_win2_width;	/* 0x0d28 = (width / 8 - 1) << 16 */
	bool mux_win3_width;	/* 0x0d30 = (width / 8 - 1) << 16 */
	bool skip_csi2_opt;	/* 0xd0/0xd4 are runtime status here */
};

static const struct mt6833_cam_cfg mt6833_cams[] = {
	{
		/* S5KJN1, main: 4080x3072 RAW10 on VC0 plus a VC1 stream */
		.seninf_id = 2, .phy_port = 1,
		.phy_dig = 0x00080280, .phy_dig2 = 0x00080280,
		.phy_8430 = 0x00000315, .phy_8c40 = 1,
		.top_mux = 0x03020202,
		.csi2_opt0 = 0x002b0011, .csi2_opt0_off = 0x20,
		.csi2_opt1 = 0x00300111, .csi2_opt1_off = 0x24,
		.cammux_chk = 0x0c000ff0,
		.mux_win2 = 0x01fd0000,
		.mux_win3 = 0x0c000ff0,
		.mux_win2_width = true,
	}, {
		/* IMX355, ultra wide angle: 3280x2464 RAW10 on VC0 */
		.seninf_id = 4, .phy_port = 2,
		.phy_dig = 0x00002280, .phy_dig2 = 0x00000280,
		.phy_8430 = 0x00020315, .phy_8c40 = 0,
		.top_mux = 0x03020104,
		.csi2_opt0 = 0x00d40000, .csi2_opt0_off = 0xd0,
		.csi2_opt1 = 0x1004002b, .csi2_opt1_off = 0xd4,
		.cammux_chk = 0x09a00cd0,
		.mux_win2 = 0x01990000,
		.mux_win3 = 0x09a00cd0,
		.mux_win2_width = true,
		/*
		 * Instance 4 has no DT/VC option word at 0x4a20/0x4a24: the
		 * stock dump reads zero there and 0x4ad0/0x4ad4 carry what looks
		 * like received-packet status (they change between two captures
		 * of the same stream).  Do not write them.
		 */
		.skip_csi2_opt = true,
	}, {
		/*
		 * OV16A1Q, front camera: 2304x1728 RAW10 on VC0.
		 *
		 * PHY port 0 / SENINF instance 0, i.e. the first analog window
		 * at 0x11c80000 -- the same address the main sensor used before
		 * it moved to port 1.  The per-port values below come from the
		 * stock seninf_cam1.bin dump (front previewing): the D-PHY
		 * digital words are identical to the main sensor's, the mux
		 * window 0x0d28 reads zero, 0x0d30 carries 0x011f0000, and
		 * 0x0ad0/0x0ad4 are packet status like on instance 4 -- there
		 * is no readable DT/VC option word, so do not write one.
		 */
		.seninf_id = 0, .phy_port = 0,
		.phy_dig = 0x00080280, .phy_dig2 = 0x00080280,
		.phy_8430 = 0x00000315, .phy_8c40 = 1,
		.top_mux = 0x03020200,
		.cammux_chk = 0x06c00900,	/* 1728<<16 | 2304 */
		.mux_win2 = 0x00000000,
		.mux_win3 = 0x011f0000,
		.mux_win3_width = true,
		.skip_csi2_opt = true,
	},
};

static inline const struct mt6833_cam_cfg *mt6833_cam(unsigned int port)
{
	if (port >= ARRAY_SIZE(mt6833_cams))
		return &mt6833_cams[0];
	return &mt6833_cams[port];
}

static void mtk_seninf_mt6833_start(struct mtk_seninf *priv,
				    struct mtk_seninf_input *input,
				    struct mtk_seninf_mux *mux,
				    const struct v4l2_mbus_framefmt *format)
{
	void __iomem *ifb = input->base;
	unsigned int port = input->pad;
	unsigned int mux_id = mux->mux_id;
	unsigned int k = MT6833_CAMSV_CAMMUX;
	const struct mt6833_cam_cfg *cam = mt6833_cam(port);
	u32 chk = cam->cammux_chk;
	u32 win2 = cam->mux_win2;
	u32 win3 = cam->mux_win3;

	/*
	 * The mux and cammux check windows should match the frame geometry the
	 * sensor actually streams in the current mode, not the one captured
	 * on stock Android: the same camera switches between the full-res
	 * mode and binned modes with different sizes (e.g. IMX355 streams
	 * 1640x1232 when libcamera picks its 2x2 binned mode).
	 *
	 * The stock snapshots show the encoding used:
	 *   0xd20 / cammux check window: height << 16 | width
	 *   0xd28 or 0xd30: (width / 8 - 1) << 16 (which of the two carries it
	 *   is board/camera wiring, see the mux_win*_width flags).
	 *
	 * Note: the IMX355 "half frame" bug turned out not to be caused by
	 * these windows -- the mux counted a full frame (0x0da4 =
	 * 1640*1232) all along.  The real culprit was CAMSV IMGO XSIZE being
	 * written as the 16-byte-aligned stride minus one instead of
	 * width-1; see mtk_camsv30_hw.c.  Keeping the windows format-derived
	 * is still the correct thing to do.
	 */
	if (format && format->width >= 8 && format->height) {
		u32 width_q = ((format->width / 8 - 1) << 16) & 0xffff0000;

		chk = ((u32)format->height << 16) | (format->width & 0xffff);
		win2 = cam->mux_win2_width ? width_q : 0;
		win3 = cam->mux_win3_width ? width_q : chk;
	}

	dev_info(priv->dev,
		 "mt6833 window: %ux%u chk=%#010x win2=%#010x win3=%#010x\n",
		 format ? format->width : 0, format ? format->height : 0,
		 chk, win2, win3);

	/*
	 * TOP PHY control for this CSI port, 0x60 + 4 * port.
	 *
	 * Stock Android has exactly 1 in the register of the port that is in
	 * use -- 0x0064 = 1 for the main sensor, 0x0068 = 1 for the ultra wide
	 * module -- and 0 everywhere else, so bit 0 is the port enable.  This
	 * used to be a read-modify-write that cleared bit 0 and set bits 1 and
	 * 9 (0x202).  That went unnoticed for the main sensor because
	 * mt6833_seninf_golden[] happens to carry 0x064 = 1 and the replay
	 * below overwrote the bad value; there is no golden entry for 0x068, so
	 * the ultra wide angle port was left *disabled*.
	 *
	 * Write it after the replay so nothing can undo it.
	 */
	/* Apply the vendor golden SENINF configuration captured on stock
	 * Android while the S5KJN1 was streaming. */
	for (unsigned int gi = 0; gi < ARRAY_SIZE(mt6833_seninf_golden); gi++) {
		u32 goff = mt6833_seninf_golden[gi].off;

		/*
		 * The snapshot also carries the CSI2 receiver of SENINF instance
		 * 2 (0x2000..0x2fff).  Replaying it while another camera streams
		 * switches that receiver on as well, which stock never does --
		 * see the 0x2200/0x2210/0x2a00.. entries in the full-window diff.
		 * Keep only the entries that belong to this camera's instance.
		 */
		if (goff >= 0x1000 && goff < 0x6000 &&
		    (goff >> 12) != cam->seninf_id)
			continue;

		writel(mt6833_seninf_golden[gi].val, priv->base + goff);
	}

	/*
	 * TOP PHY port selectors, 0x60 + 4 * port.
	 *
	 * Stock Android keeps exactly one of them at 1: while the main sensor
	 * streams 0x0060 = 0x0068 = 0x006c = 0 and only 0x0064 = 1; while the
	 * ultra wide streams only 0x0068 = 1.  So the six registers are mutually
	 * exclusive selects, not independent enables.
	 *
	 * This used to write just the bit for the camera being started, which
	 * was enough for the main sensor because mt6833_seninf_golden[] already
	 * carries {0x064, 1}.  For the ultra wide that left *both* 0x0064 and
	 * 0x0068 set, i.e. the selector pointed at the main sensor's PHY while
	 * the rest of the pipeline was set up for SENINF instance 4.  Clear the
	 * whole group and then select this camera's port.
	 */
	for (unsigned int p = 0; p < 6; p++)
		writel(p == cam->phy_port, priv->base + 0x60 + 4 * p);

	dev_info(priv->dev,
		 "top phy ports: 0x60=%#010x 0x64=%#010x 0x68=%#010x 0x6c=%#010x\n",
		 readl(priv->base + 0x60), readl(priv->base + 0x64),
		 readl(priv->base + 0x68), readl(priv->base + 0x6c));

	/*
	 * CSI D-PHY digital tuning.
	 *
	 * These four registers repeat in each of the four 0x800 blocks of the
	 * SENINF window and are identical in every stock snapshot -- camera off,
	 * main streaming, ultra wide streaming -- so they are static board
	 * calibration, not per-stream state.  A full-window diff against
	 * seninf_cam2b.bin shows our kernel still running the reset values:
	 *
	 *     offset  stock      ours (before this write)
	 *     0x8100  0x0000000a 0x00000002
	 *     0x8244  0x00002105 0x00007147
	 *     0x8300  0x000004f1 0x000004ff
	 *     0x8444  0x00000001 0x00000000
	 *
	 * Nothing in this driver ever programmed them, so on this board only the
	 * bootloader had touched the block.  They look like D-PHY timing (HS
	 * settle / prepare / zero) and are the last configuration difference
	 * left between this tree and stock.
	 */
	{
		static const struct {
			u32 off;
			u32 val;
		} mt6833_dphy_dig[] = {
			{ 0x8100, 0x0000000a }, { 0x8244, 0x00002105 },
			{ 0x8300, 0x000004f1 }, { 0x8444, 0x00000001 },
			{ 0x8900, 0x0000000a }, { 0x8a44, 0x00002105 },
			{ 0x8b00, 0x000004f1 }, { 0x8c44, 0x00000001 },
			{ 0x9100, 0x0000000a }, { 0x9244, 0x00002105 },
			{ 0x9300, 0x000004f1 }, { 0x9444, 0x00000001 },
			{ 0x9900, 0x0000000a }, { 0x9a44, 0x00002105 },
			{ 0x9b00, 0x000004f1 }, { 0x9c44, 0x00000001 },
		};
		unsigned int di;

		for (di = 0; di < ARRAY_SIZE(mt6833_dphy_dig); di++)
			writel(mt6833_dphy_dig[di].val,
			       priv->base + mt6833_dphy_dig[di].off);

		dev_info(priv->dev,
			 "dphy dig: 0x8100=%08x 0x8244=%08x 0x8300=%08x 0x8444=%08x\n",
			 readl(priv->base + 0x8100), readl(priv->base + 0x8244),
			 readl(priv->base + 0x8300), readl(priv->base + 0x8444));
	}

	/*
	 * The TOP mux routing is left exactly as the golden table programmed
	 * it.  mtk_seninf_top_mux_setup() never runs on MT6833 (this function
	 * returns early from mtk_seninf_start()), so an earlier revision
	 * re-applied "mux%u <- seninf %u" here by hand.  A live Android dump
	 * taken while the S5KJN1 was streaming shows 0x0008 = 0x32100000, i.e.
	 * the same value the golden table already writes, and 0x0010 =
	 * 0x03020202, which this driver also writes after the snapshot.  The
	 * hand-written field therefore only made the hardware differ from the
	 * vendor stack (0x32100002) without changing any routing, and it has
	 * been removed.
	 */

	/* CSI2 receiver (golden values from the vendor HAL). */
	writel(1, ifb + MT6833_CSI2_CTRL_OFF);
	writel(0x0000000f, ifb + MT6833_CSI2_OFF + 0x00);
	writel(0x001f0036, ifb + MT6833_CSI2_OFF + 0x04);
	writel(0, ifb + MT6833_CSI2_OFF + 0x08);
	writel(0x00000106, ifb + MT6833_CSI2_OFF + 0x10);
	if (!cam->skip_csi2_opt) {
		writel(cam->csi2_opt0, ifb + MT6833_CSI2_OFF + cam->csi2_opt0_off);
		writel(cam->csi2_opt1, ifb + MT6833_CSI2_OFF + cam->csi2_opt1_off);
	}
	writel(0x00000100, ifb + MT6833_CSI2_OFF + 0x60);
	writel(0x00000200, ifb + MT6833_CSI2_OFF + 0x64);
	writel(0x00000400, ifb + MT6833_CSI2_OFF + 0x68);
	writel(0x00000800, ifb + MT6833_CSI2_OFF + 0x6c);
	writel(readl(ifb + MT6833_CSI2_OFF + 0xe0) | (1 << 17),
	       ifb + MT6833_CSI2_OFF + 0xe0);
	writel(readl(ifb + 0x0200) | 0x1, ifb + 0x0200);

	/*
	 * Lane swizzle, only when the admin asked for one.  This is a plain
	 * write into the instance window, which is safe even while the receiver
	 * is running; reading it back is fine too, unlike the analog window.
	 */
	if (mt6833_lane_mux != 0xffffffff) {
		writel(mt6833_lane_mux, ifb + 0x0824);
		dev_info(priv->dev,
			 "lane mux: 0x0824 <= %#010x reads %#010x\n",
			 mt6833_lane_mux, readl(ifb + 0x0824));
	}

	/*
	 * The D-PHY digital values belong to the port, not to the SoC: the
	 * vendor dump shows 0x9400 carrying 0x08 for the main sensor and
	 * 0x22 for the ultra wide module.
	 */
	writel(cam->phy_dig, priv->base + 0x9400);
	writel(cam->phy_dig2, priv->base + 0x9c00);
	writel(cam->phy_8430, priv->base + 0x8430);
	writel(cam->phy_8c40, priv->base + 0x8c40);

	/*
	 * SENINF MUX: enable, source = MIPI sensor group 0, pix mode 2.
	 *
	 * These are *absolute* offsets from the SENINF base, matching the
	 * golden table.  The four window/threshold writes used to be written
	 * as "mux->base + 0x10 / 0x20 / 0x28 / 0x30", i.e. without the 0xd00
	 * block offset -- for mux 0 that lands on the TOP MUX control
	 * (0x0010 = 0x03020202), the CSI2 region and the timer at 0x0028,
	 * clobbering the routing that the golden table had just set up.
	 *
	 * Every write is read back because a previous session showed
	 * 0xd00/0xd04 holding values that neither the golden table nor this
	 * function had written; this log says where they actually went.
	 */
	{
		static const struct {
			u32 off;
			u32 val;
		} mt6833_mux_regs[] = {
			{ MT6833_MUX_CTRL,   0x00000001 },	/* enable */
			{ MT6833_MUX_CTRL_1, 0x001f0208 },	/* src/sel */
			{ 0x0d10,	     0x80000000 },
		};
		unsigned long mux_off = 0x1000UL * mux_id;
		unsigned int mi;

		dev_info(priv->dev,
			 "mt6833 mux cfg: mux_id=%u base_off=%#lx privbase=%p muxbase=%p\n",
			 mux->mux_id,
			 (unsigned long)(mux->base - priv->base),
			 priv->base, mux->base);

		for (mi = 0; mi < ARRAY_SIZE(mt6833_mux_regs); mi++) {
			writel(mt6833_mux_regs[mi].val,
			       priv->base + mux_off + mt6833_mux_regs[mi].off);
			dev_info(priv->dev, "  mux[%#05lx] <= %#010x reads %#010x\n",
				 (unsigned long)mt6833_mux_regs[mi].off,
				 mt6833_mux_regs[mi].val,
				 readl(priv->base + mux_off +
				       mt6833_mux_regs[mi].off));
		}

		/*
		 * Frame window.  This is *not* the same for every sensor: on
		 * stock Android, while the ultra wide module streamed, mux0
		 * held 0x09a00cd0 (2464<<16 | 3280) and 0x01990000, while the
		 * main sensor leaves 0x0c000ff0 (3072<<16 | 4080) and
		 * 0x01fd0000.  The mux derives its line and frame boundaries
		 * from these, so a window that is larger than the incoming
		 * frame keeps the mux waiting for pixels that never arrive and
		 * no VS/SOF ever reaches CAMSV -- which is exactly the "start
		 * logs fine, zero interrupts" symptom seen with the 4080x3072
		 * window in place.
		 */
		writel(chk, priv->base + mux_off + 0x0d20);
		writel(win2, priv->base + mux_off + 0x0d28);
		writel(win3, priv->base + mux_off + 0x0d30);
		dev_info(priv->dev,
			 "  mux win %#010x %#010x %#010x reads %#010x %#010x %#010x\n",
			 chk, win2, win3,
			 readl(priv->base + mux_off + 0x0d20),
			 readl(priv->base + mux_off + 0x0d28),
			 readl(priv->base + mux_off + 0x0d30));
	}

	/* TOP mux: mux0/1/2 listen to intf 2 (golden 0x03020202). */
	writel(0x03020202, priv->base + MT6833_TOP_MUX_CTRL);

	/*
	 * Routing, taken from the stock Android snapshot.
	 *
	 * On the vendor stack the sensor's two virtual channels fan out to two
	 * different consumers, and the crossbar says so plainly:
	 *
	 *   0x04404 = 0x07060104  -- cammux4<-4, cammux5<-1, cammux6<-6, ...
	 *   0x04410 = 0x0000e021  -- only cammux0 and cammux5 enabled
	 *   0x04420 = 0x002b0003  -- cammux0: VC0, data type 0x2b (RAW10)
	 *   0x04434 = 0x00300103  -- cammux5: VC1, data type 0x30
	 *
	 * cammux0 carries mux0's VC0 / 4080x3072 stream to CAM_A (the full ISP,
	 * driven by its command queue); cammux5 carries mux1's VC1 /
	 * 636x3056 stream to CAMSV.  See
	 * Documentation/driver-api/media/mediatek-mt6833-camera.rst.
	 *
	 * This tree drives CAMSV, so cammux5 is repointed at whichever mux we
	 * actually started, and its option word and check window are rewritten
	 * for VC0 / RAW10 at our geometry.  Note that CAM_A's CTL_START at
	 * 0x1a030074 reading 0 in a vendor dump does not mean the ISP is idle:
	 * that address is the write-only trigger, and the status is at
	 * CAM_REG_CTL_START_ST (0x0078).
	 *
	 * The previous revision of this function fanned every cammux out to the
	 * mux it had just programmed and overwrote all sixteen option and check
	 * windows, destroying the rest of the snapshot; keep the snapshot
	 * intact and change one thing at a time.
	 */
	/* The TOP mux word differs per camera: mux0 follows the CSI2 instance. */
	writel(cam->top_mux, priv->base + MT6833_TOP_MUX_CTRL);

	/*
	 * Byte-wise read-modify-write on top: byte mux_id of 0x0010 carries
	 * the SENINF instance mux mux_id listens to, and the bytes belong to
	 * different muxes, so a whole-word write for one camera can clobber
	 * the routing of another stream that is already running.  This keeps
	 * the known-good per-camera base word (0x03020202) intact and only
	 * repoints the byte this stream owns.
	 */
	{
		u32 top = readl(priv->base + MT6833_TOP_MUX_CTRL);

		top &= ~(0xffu << (8 * mux_id));
		top |= (cam->seninf_id & 0xf) << (8 * mux_id);
		writel(top, priv->base + MT6833_TOP_MUX_CTRL);
		dev_info(priv->dev,
			 "top mux 0x0010: mux%u <- seninf %u, now %#010x\n",
			 mux_id, cam->seninf_id, top);
	}

	writel(0x03020100, priv->base + MT6833_CAM_MUX_CTRL);
	if (mt6833_pdaf_mux) {
		/* Vendor crossbar: cammux5 <- 1, everyone else keeps its source. */
		writel(0x07060104, priv->base + MT6833_CAM_MUX_CTRL + 4);
	} else {
		/*
		 * cammux k follows whichever mux the driver actually allocated.
		 *
		 * The crossbar words hold one source BYTE per cammux, four
		 * cammuxes per word:
		 *
		 *     0x0400 = cammux0..3   (stock 0x03020100: cammuxN <- N)
		 *     0x0404 = cammux4..7   (stock 0x07060104: cammux5 <- 1,
		 *                            the PDAF mux, everyone else <- itself)
		 *
		 * Byte-wise read-modify-write so the other cammuxes -- cammux0
		 * feeds CAM_A, cammux6 carries the ultra wide window on stock --
		 * keep their sources when a second camera streams.
		 */
		unsigned int cw = k / 4;	/* crossbar word index */
		unsigned int cb = k % 4;	/* byte index inside the word */
		u32 cm = readl(priv->base + MT6833_CAM_MUX_CTRL + 4 * cw);

		cm &= ~(0xffu << (8 * cb));
		cm |= (mux_id & 0xff) << (8 * cb);
		writel(cm, priv->base + MT6833_CAM_MUX_CTRL + 4 * cw);
	}
	writel(0x0b0a0908, priv->base + MT6833_CAM_MUX_CTRL + 8);
	writel(0x0f0e0d0c, priv->base + MT6833_CAM_MUX_CTRL + 12);
	/* Enable only the cammuxes this stream uses, keep cammux0 (CAM_A). */
	writel(readl(priv->base + 0x0410) | (BIT(0) | BIT(k)),
	       priv->base + 0x0410);

	/* cammux0 (-> CAM_A): VC0, RAW10, our size. */
	writel(0x002b0003, priv->base + MT6833_CAM_MUX_OPT);
	/*
	 * cammux5 (-> CAMSV): high half 0x0030 is the data type, bit 8 of the
	 * low half marks VC1.  Vendor, or our own VC0/RAW10 window.
	 */
	writel(mt6833_pdaf_mux ? 0x00300103 : 0x002b0003,
	       priv->base + MT6833_CAM_MUX_OPT + 4 * k);
	writel(0x00000002, priv->base + MT6833_CAM_MUX_CHK0);
	writel(chk, priv->base + MT6833_CAM_MUX_CHK1);
	writel(mt6833_pdaf_mux ? 0x0bf0027c : chk,
	       priv->base + MT6833_CAM_MUX_CHK1 + 4);
	writel(0x00000002, priv->base + MT6833_CAM_MUX_CHK0 + 0x10 * k);
	writel(mt6833_pdaf_mux ? 0x0bf0027c : chk,
	       priv->base + MT6833_CAM_MUX_CHK1 + 0x10 * k);
	writel(mt6833_pdaf_mux ? 0x0bf0027c : chk,
	       priv->base + MT6833_CAM_MUX_CHK1 + 0x10 * k + 4);

	/*
	 * Note on 0x1d00: that address is not a "mirror" of the mux block, it
	 * is mux1's own register window (the vendor stride is 0x0d00 + 0x1000
	 * * i, and 0x1d00 + 0x1a004000 = 0x1a005d00).  On stock it is the mux
	 * that feeds cammux5/CAMSV, configured with SRC_SEL 9 rather than 8,
	 * i.e. it watches the sensor's second virtual channel.
	 *
	 * Mux1 is never force-disabled here: with several sensors bound the
	 * media controller can allocate mux1 for a second stream, and writing
	 * a zero over it would kill that stream's frame window.  The window
	 * registers below already pin mux1 to the pdaf geometry when needed.
	 */
	if (mt6833_pdaf_mux) {
		/* Vendor mux1: same shape as mux0, selector +1, 636x3056. */
		writel(0x00000001, priv->base + 0x1d00);
		writel(0x001f0209, priv->base + 0x1d04);
		writel(0x80000000, priv->base + 0x1d10);
		writel(0x00000004, priv->base + 0x1d18);
		writel(0x0bf0027c, priv->base + 0x1d20);
		writel(0x004f0000, priv->base + 0x1d28);
		writel(0x0bf0027b, priv->base + 0x1d30);
		writel(0x0000027b, priv->base + 0x1d34);
		dev_info(priv->dev,
			 "mt6833 pdaf mux: mux1 on, cammux5 <- 1 (VC1/DT 0x30 636x3056), 0x1d04=%08x\n",
			 readl(priv->base + 0x1d04));
	}

	dev_info(priv->dev,
		 "mt6833 start: port %u intf %u mux %u cammux %u csi2=%08x\n",
		 port, input->seninf_id, mux_id, k,
		 readl(ifb + MT6833_CSI2_OFF));
}

static void mtk_seninf_start(struct mtk_seninf *priv,
			     struct v4l2_subdev_state *state,
			     struct mtk_seninf_input *input,
			     struct mtk_seninf_mux *mux)
{
	phy_power_on(input->phy);

	if (priv->mt6833) {
		mtk_seninf_mt6833_start(priv, input, mux,
					v4l2_subdev_state_get_format(state, input->pad, 0));
		return;
	}

	mtk_seninf_input_setup_csi2_rx(input);
	mtk_seninf_input_setup_csi2(input, state);

	mtk_seninf_mux_setup(mux, input, state);
	mtk_seninf_top_mux_setup(priv, input->seninf_id, mux);
}

static void mtk_seninf_stop(struct mtk_seninf *priv,
			    struct mtk_seninf_input *input)
{
	unsigned int val;

	/* Disable CSI2(2.5G) first */
	val = mtk_seninf_input_read(input, SENINF_CSI2_CTL);
	val &= ~(SENINF_CSI2_CTL_CLOCK_LANE_EN |
		 SENINF_CSI2_CTL_DATA_LANE3_EN |
		 SENINF_CSI2_CTL_DATA_LANE2_EN |
		 SENINF_CSI2_CTL_DATA_LANE1_EN |
		 SENINF_CSI2_CTL_DATA_LANE0_EN);
	mtk_seninf_input_write(input, SENINF_CSI2_CTL, val);

	if (!priv->is_testmode)
		phy_power_off(input->phy);
}

/* -----------------------------------------------------------------------------
 * V4L2 Controls
 */

static int seninf_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct mtk_seninf *priv = container_of(ctrl->handler,
					       struct mtk_seninf, ctrl_handler);

	switch (ctrl->id) {
	case V4L2_CID_TEST_PATTERN:
		priv->is_testmode = !!ctrl->val;
		break;
	}

	return 0;
}

static const struct v4l2_ctrl_ops seninf_ctrl_ops = {
	.s_ctrl = seninf_set_ctrl,
};

static const char *const seninf_test_pattern_menu[] = {
	"No test pattern",
	"Static horizontal color bars",
};

static int seninf_initialize_controls(struct mtk_seninf *priv)
{
	struct v4l2_ctrl_handler *handler;
	int ret;

	handler = &priv->ctrl_handler;
	ret = v4l2_ctrl_handler_init(handler, 2);
	if (ret)
		return ret;

	v4l2_ctrl_new_std_menu_items(handler, &seninf_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(seninf_test_pattern_menu) - 1,
				     0, 0, seninf_test_pattern_menu);

	priv->is_testmode = false;

	if (handler->error) {
		ret = handler->error;
		dev_err(priv->dev,
			"Failed to init controls(%d)\n", ret);
		v4l2_ctrl_handler_free(handler);
		return ret;
	}

	priv->subdev.ctrl_handler = handler;

	return 0;
}

/*
 * Resolve the SENINF input that belongs to a routing sink pad.
 *
 * seninf_init_state() builds a fixed 1:1 routing (sink pad i <-> source pad
 * nb_inputs + i), so source pad 4 -- the only one wired to CAMSV in this
 * tree -- is always paired with sink pad 0, i.e. CSI0/PHY port 1.  That is
 * correct for the main sensor but wrong for the ultra wide and front
 * cameras, which sit on other sink pads.  MT6833 drives every camera
 * through mux0 anyway (TOP_MUX byte 0 <- seninf id) and the CAMMUX
 * crossbar is programmed from mux->mux_id, so feeding mux0 from whichever
 * input is actually bound is what the hardware expects.
 *
 * With several sensors bound at once the old fallback (grab the first
 * bound input) would silently route the wrong camera, so it only fires
 * when exactly one input is bound.  Callers that need the *active* camera
 * should use mtk_seninf_linked_input(), which checks the enabled media
 * links instead.
 */
static struct mtk_seninf_input *
mtk_seninf_input_for_sink_pad(struct mtk_seninf *priv, u32 sink_pad)
{
	struct mtk_seninf_input *input;
	struct mtk_seninf_input *bound = NULL;
	unsigned int i, nbound = 0;

	if (sink_pad >= priv->conf->nb_inputs)
		return NULL;

	input = &priv->inputs[sink_pad];
	if (input->source_sd)
		return input;

	for (i = 0; i < priv->conf->nb_inputs; i++) {
		if (!priv->inputs[i].source_sd)
			continue;
		nbound++;
		bound = &priv->inputs[i];
	}

	if (nbound == 1) {
		dev_info(priv->dev,
			 "sink pad %u is unbound, using input %u (%s) instead\n",
			 sink_pad, bound->pad, bound->source_sd->name);
		return bound;
	}

	return input;
}

/*
 * Find the SENINF input whose media link to a sensor is enabled.
 *
 * libcamera's simple pipeline enables the sensor -> SENINF link for the
 * camera that is about to stream and disables the others, which is the
 * only reliable way to tell the three CSI ports apart at run time: the
 * routing table is static and the subdev endpoint strings are not part of
 * the ABI.  Return NULL when no such link exists so the caller can fall
 * back to the routing-table input.
 */
static struct mtk_seninf_input *
mtk_seninf_linked_input(struct mtk_seninf *priv)
{
	struct media_entity *entity = &priv->subdev.entity;
	struct media_link *link;

	list_for_each_entry(link, &entity->links, list) {
		struct mtk_seninf_input *input;

		if (!(link->flags & MEDIA_LNK_FL_ENABLED))
			continue;
		if (link->sink->entity != entity)
			continue;
		if (link->sink->index >= priv->conf->nb_inputs)
			continue;
		input = &priv->inputs[link->sink->index];
		if (!input->source_sd)
			continue;
		if (link->source->entity != &input->source_sd->entity)
			continue;
		return input;
	}

	return NULL;
}

/* -----------------------------------------------------------------------------
 * V4L2 Subdev Operations
 */
static int seninf_s_stream(struct v4l2_subdev *sd, unsigned int source_pad,
			   int on)
{
	struct mtk_seninf *priv = sd_to_mtk_seninf(sd);
	struct v4l2_subdev_state *state;
	struct mtk_seninf_input *input;
	struct mtk_seninf_mux *mux;
	struct v4l2_subdev *source;
	u32 sink_pad;
	int ret;

	/* Stream control can only operate on source pads. */
	if (source_pad < priv->conf->nb_inputs ||
	    source_pad >= priv->conf->nb_inputs + priv->conf->nb_outputs)
		return -EINVAL;

	/*
	 * Locate the SENINF input and MUX for the source pad.
	 *
	 * Hardcode a 1:1 mapping of MUX instances to SENINF
	 * outputs to match the TOP_CAM_MUX configuration in
	 * mtk_seninf_top_mux_setup().
	 */
	state = v4l2_subdev_lock_and_get_active_state(&priv->subdev);
	if (!state)
		return -EPIPE;

	ret = v4l2_subdev_routing_find_opposite_end(&state->routing, source_pad, 0, &sink_pad,
						    NULL);
	if (ret) {
		dev_dbg(priv->dev, "No sink pad routed to source pad %u\n",
			source_pad);
		goto unlock;
	}

	mux = &priv->muxes[source_pad - priv->conf->nb_inputs];

	if (!on) {
		/*
		 * Stop the input that was started, not the one the static
		 * routing table happens to name: libcamera tears the sensor
		 * links down around stream-off, and with several sensors
		 * bound the routing fallback could otherwise stop the wrong
		 * camera (or none at all).
		 */
		input = priv->stream_input;
		if (!input)
			input = mtk_seninf_input_for_sink_pad(priv, sink_pad);
		if (!input || !input->source_sd) {
			dev_err(priv->dev, "no input bound for source pad %u\n",
				source_pad);
			ret = -EINVAL;
			goto unlock;
		}
		priv->stream_input = NULL;

		if (!priv->is_testmode) {
			source = input->source_sd;
			ret = v4l2_subdev_call(source, video, s_stream, 0);
			if (ret)
				dev_err(priv->dev,
					"failed to stop source %s: %d\n",
					source->entity.name, ret);
		}

		mtk_seninf_stop(priv, input);
		pm_runtime_put(priv->dev);
		goto unlock;
	}

	/*
	 * Pick the input whose sink pad libcamera configured last (the format
	 * write is the per-camera signal; see seninf_set_fmt()).  Fall back to
	 * the enabled media link and then to the static route, which is what
	 * covers plain v4l2src users that never touch subdev formats.
	 */
	input = NULL;
	if (priv->last_fmt_sink >= 0 &&
	    priv->last_fmt_sink < priv->conf->nb_inputs)
		input = &priv->inputs[priv->last_fmt_sink];
	if (!input || !input->source_sd)
		input = mtk_seninf_linked_input(priv);
	if (!input || !input->source_sd)
		input = mtk_seninf_input_for_sink_pad(priv, sink_pad);

	if (!input || !input->source_sd) {
		ret = -EINVAL;
		goto unlock;
	}
	priv->stream_input = input;

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		dev_err(priv->dev, "Failed to pm_runtime_get_sync: %d\n", ret);
		pm_runtime_put_noidle(priv->dev);
		goto unlock;
	}

	/* If test mode is enabled, just enable the test pattern generator. */
	if (priv->is_testmode) {
		seninf_enable_test_pattern(priv, state);
		ret = 0;
		goto unlock;
	}

	/* Start the SENINF first and then the source. */
	mtk_seninf_start(priv, state, input, mux);

	source = input->source_sd;
	ret = v4l2_subdev_call(source, video, s_stream, 1);
	if (ret) {
		dev_err(priv->dev, "failed to start source %s: %d\n",
			source->entity.name, ret);
		mtk_seninf_stop(priv, input);
		pm_runtime_put(priv->dev);
	} else if (priv->mt6833) {
		/* Vendor programs the CSI RX after the sensor is already
		 * streaming; re-apply the golden setup at this point. */
		msleep(300);
		mtk_csi_phy_mt6833_apply_vendor(input->phy);
		mtk_seninf_mt6833_start(priv, input, mux,
					v4l2_subdev_state_get_format(state, input->pad, 0));
		dev_info(priv->dev, "mt6833 post-start golden applied\n");

		/*
		 * In-driver probe.  Reading these through debugfs from user
		 * space wedges the SoC once the camera clocks are gated, so
		 * report them here while the runtime PM reference is held:
		 * whether CSI-2 saw any packet at all, and whether the mux
		 * produced a frame (0x0da4 counts pixels of the last frame).
		 */
		msleep(200);
		dev_info(priv->dev,
			 "mt6833 probe: csi2 st=%08x en=%08x ctl=%08x dgb=%08x mux_pix=%08x mux_en=%08x\n",
			 readl(input->base + SENINF_CSI2_INT_STATUS),
			 readl(input->base + SENINF_CSI2_INT_EN),
			 readl(input->base + SENINF_CSI2_CTL),
			 readl(input->base + SENINF_CSI2_DGB_SEL),
			 readl(priv->base + 0x1000UL * mux->mux_id + 0x0da4),
			 readl(priv->base + 0x1000UL * mux->mux_id + MT6833_MUX_CTRL));

		/*
		 * Full register dump of the CSI2 receiver and of mux0, so the two
		 * can be diffed word by word against the stock MIUI dumps taken
		 * while each camera was previewing (dump/android-cam-dumps).
		 */
		for (unsigned int row = 0; row < 0x100; row += 0x20) {
			dev_info(priv->dev,
				 "csi2 %03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 row,
				 readl(input->base + MT6833_CSI2_OFF + row + 0x00),
				 readl(input->base + MT6833_CSI2_OFF + row + 0x04),
				 readl(input->base + MT6833_CSI2_OFF + row + 0x08),
				 readl(input->base + MT6833_CSI2_OFF + row + 0x0c),
				 readl(input->base + MT6833_CSI2_OFF + row + 0x10),
				 readl(input->base + MT6833_CSI2_OFF + row + 0x14),
				 readl(input->base + MT6833_CSI2_OFF + row + 0x18),
				 readl(input->base + MT6833_CSI2_OFF + row + 0x1c));
		}

		for (unsigned int row = 0; row < 0x40; row += 0x10) {
			dev_info(priv->dev,
				 "mux0 %03x: %08x %08x %08x %08x\n", row,
				 readl(priv->base + 0x1000UL * mux->mux_id + 0x0d00 + row + 0x0),
				 readl(priv->base + 0x1000UL * mux->mux_id + 0x0d00 + row + 0x4),
				 readl(priv->base + 0x1000UL * mux->mux_id + 0x0d00 + row + 0x8),
				 readl(priv->base + 0x1000UL * mux->mux_id + 0x0d00 + row + 0xc));
		}

		/*
		 * Did the data land on a different CSI2 receiver?  Print the
		 * control, interrupt and packet counters of all six instances
		 * so a mis-routed stream is visible instead of silently lost.
		 */
		for (unsigned int inst = 0; inst < 6; inst++) {
			void __iomem *ib = priv->base + 0x1000UL * inst + MT6833_CSI2_OFF;

			dev_info(priv->dev,
				 "csi2 inst%u: ctl=%08x irqst=%08x pkt=%08x en=%08x\n",
				 inst, readl(ib + 0x00), readl(ib + 0xc8),
				 readl(ib + 0xdc), readl(ib + 0x10));
		}

		/*
		 * Full SENINF window, 0x0000..0x9ffc, eight words per line, so it
		 * can be turned back into a binary and diffed word by word
		 * against the stock MIUI dumps (seninf_cam2b.bin).  Everything
		 * that matters for this bring-up lives below 0xa000: TOP registers
		 * 0x0000+, the CAMMUX crossbar at 0x0400, the muxes at
		 * 0x0d00+0x1000*i, the six CSI2 receivers at 0x0a00+0x1000*i and
		 * the D-PHY digital blocks at 0x8400/0x8c00/0x9400/0x9c00.
		 *
		 * Deliberately stop at 0x9ffc: reading past the mapped window is
		 * what used to wedge the SoC.
		 */
		for (unsigned int base_off = 0; base_off < 0xa000; base_off += 0x20) {
			dev_info(priv->dev,
				 "seninf %04x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 base_off,
				 readl(priv->base + base_off + 0x00),
				 readl(priv->base + base_off + 0x04),
				 readl(priv->base + base_off + 0x08),
				 readl(priv->base + base_off + 0x0c),
				 readl(priv->base + base_off + 0x10),
				 readl(priv->base + base_off + 0x14),
				 readl(priv->base + base_off + 0x18),
				 readl(priv->base + base_off + 0x1c));
		}
		dev_info(priv->dev, "seninf dump end\n");
	}

unlock:
	v4l2_subdev_unlock_state(state);
	return ret;
};

static int seninf_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	return seninf_s_stream(sd, pad, 1);
}

static int seninf_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	return seninf_s_stream(sd, pad, 0);
}

static const struct v4l2_mbus_framefmt mtk_seninf_default_fmt = {
	.code = SENINF_DEFAULT_BUS_FMT,
	.width = SENINF_DEFAULT_WIDTH,
	.height = SENINF_DEFAULT_HEIGHT,
	.field = V4L2_FIELD_NONE,
	.colorspace = V4L2_COLORSPACE_SRGB,
	.xfer_func = V4L2_XFER_FUNC_DEFAULT,
	.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT,
	.quantization = V4L2_QUANTIZATION_DEFAULT,
};

static int __seninf_set_routing(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_krouting *routing)
{
	int ret;

	ret = v4l2_subdev_routing_validate(sd, routing, V4L2_SUBDEV_ROUTING_ONLY_1_TO_1);
	if (ret)
		return ret;

	ret = v4l2_subdev_set_routing_with_fmt(sd, state, routing,
					       &mtk_seninf_default_fmt);

	if (ret)
		return ret;

	return 0;
}

static int seninf_init_state(struct v4l2_subdev *sd,
			    struct v4l2_subdev_state *state)
{
	struct mtk_seninf *priv = sd_to_mtk_seninf(sd);
	struct v4l2_subdev_route routes[SENINF_MAX_NUM_OUTPUTS] = { };
	struct v4l2_subdev_krouting routing = {
		.routes = routes,
	};
	unsigned int i;

	/*
	 * Initialize one route for supported source pads.
	 * It is a single route from the first sink pad to the source pad,
	 * while on SENINF 5.0 the routing table will map sink pads to source
	 * pads connected to CAMSV 1:1 (skipping the first two source pads
	 * connected to the CAM instances).
	 */
	routing.num_routes = priv->conf->nb_outputs;

	for (i = 0; i < routing.num_routes; i++) {
		struct v4l2_subdev_route *route = &routes[i];

		route->sink_pad = i;
		route->sink_stream = 0;
		route->source_pad = priv->conf->nb_inputs + i;
		route->source_stream = 0;
		route->flags = V4L2_SUBDEV_ROUTE_FL_ACTIVE;
	}

	return __seninf_set_routing(sd, state, &routing);
}

static int seninf_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	const struct mtk_seninf_format_info *fmtinfo;
	struct mtk_seninf *priv = sd_to_mtk_seninf(sd);

	if (code->index >= ARRAY_SIZE(mtk_seninf_formats))
		return -EINVAL;

	fmtinfo = &mtk_seninf_formats[code->index];
	if (fmtinfo->flags & MTK_SENINF_FORMAT_INPUT_ONLY &&
	    mtk_seninf_pad_is_source(priv, code->pad))
		return -EINVAL;

	code->code = fmtinfo->code;

	return 0;
}

static int seninf_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *fmt)
{
	struct mtk_seninf *priv = sd_to_mtk_seninf(sd);
	const struct mtk_seninf_format_info *fmtinfo;
	struct v4l2_mbus_framefmt *format;

	/*
	 * TODO (?): We should disallow setting formats on the source pad
	 * completely, as the SENINF can't perform any processing. This would
	 * however break usage of the test pattern generator, as there would be
	 * no way to configure formats at all when no active input is selected.
	 */

	/*
	 * Default to the first format if the requested media bus code isn't
	 * supported.
	 */
	fmtinfo = mtk_seninf_format_info(fmt->format.code);
	if (!fmtinfo) {
		fmtinfo = &mtk_seninf_formats[0];
		fmt->format.code = fmtinfo->code;
	}

	/* Interlaced formats are not supported yet. */
	fmt->format.field = V4L2_FIELD_NONE;

	/* Store the format. */

	format = v4l2_subdev_state_get_format(state, fmt->pad, fmt->stream);
	if (!format)
		return -EINVAL;

	*format = fmt->format;

	if (mtk_seninf_pad_is_source(priv, fmt->pad))
		return 0;

	/*
	 * Remember the sink pad libcamera configured.  All sensor media links
	 * stay enabled all the time (libcamera never toggles them per camera),
	 * so this format write is the only reliable per-camera signal and
	 * seninf_s_stream() uses it to pick the input on MT6833, where all
	 * cameras share mux0 / one CAMSV instance.
	 */
	priv->last_fmt_sink = fmt->pad;

	/*
	 * Propagate the format to the source pads.
	 *
	 * SENINF cannot process pixels, so every source pad carries exactly the
	 * sink pad's format.  This used to "propagate" by re-fetching fmt->pad
	 * and assigning the same value again -- a no-op -- which left pads
	 * nb_inputs..nb_inputs+nb_outputs-1 stuck at SENINF_DEFAULT_BUS_FMT
	 * (SGRBG10_1X10, 0x300a).  A consumer that reads the format off the
	 * source pad feeding its capture node therefore saw RAW10 no matter what
	 * the sensor reported: libcamera asked the video node for BA10 /
	 * 16 bits per pixel even with the sensor advertising an 8-bit code.
	 */
	for (unsigned int pad = priv->conf->nb_inputs;
	     pad < priv->conf->nb_inputs + priv->conf->nb_outputs; ++pad) {
		format = v4l2_subdev_state_get_format(state, pad, fmt->stream);
		if (!format)
			return -EINVAL;

		*format = fmt->format;
	}

	return 0;
}

static int seninf_set_routing(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state,
			      enum v4l2_subdev_format_whence which,
			      struct v4l2_subdev_krouting *routing)
{
	return __seninf_set_routing(sd, state, routing);
}

static const struct v4l2_subdev_core_ops seninf_subdev_core_ops = {
	.subscribe_event = v4l2_ctrl_subdev_subscribe_event,
	.unsubscribe_event = v4l2_event_subdev_unsubscribe,
};

static const struct v4l2_subdev_pad_ops seninf_subdev_pad_ops = {
	.enum_mbus_code = seninf_enum_mbus_code,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = seninf_set_fmt,
	.link_validate = v4l2_subdev_link_validate_default,
	.set_routing = seninf_set_routing,
	.enable_streams = seninf_enable_streams,
	.disable_streams = seninf_disable_streams,
};

static const struct v4l2_subdev_internal_ops seninf_internal_ops = {
	.init_state = seninf_init_state,
};

static const struct v4l2_subdev_ops seninf_subdev_ops = {
	.core = &seninf_subdev_core_ops,
	.pad = &seninf_subdev_pad_ops,
};

/* -----------------------------------------------------------------------------
 * Media Entity Operations
 */

static const struct media_entity_operations seninf_media_ops = {
	.get_fwnode_pad = v4l2_subdev_get_fwnode_pad_1_to_1,
};

/* -----------------------------------------------------------------------------
 * Async Subdev Notifier
 */

struct mtk_seninf_async_connection {
	struct v4l2_async_connection asc;
	struct mtk_seninf_input *input;
	unsigned int port;
};

static int mtk_seninf_fwnode_parse(struct device *dev,
				   unsigned int id)

{
	struct mtk_seninf *priv = dev_get_drvdata(dev);
	struct mtk_seninf_async_connection *s_asd;
	unsigned int port;
	struct mtk_seninf_input *input;
	struct fwnode_handle *ep, *fwnode;
	struct v4l2_fwnode_endpoint vep = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct v4l2_async_connection *asc;
	int ret;

	ep = fwnode_graph_get_endpoint_by_id(dev_fwnode(dev), id, 0, 0);
	if (!ep)
		return 0;

	fwnode = fwnode_graph_get_remote_port_parent(ep);
	ret = v4l2_fwnode_endpoint_parse(ep, &vep);
	if (ret) {
		dev_err(dev, "parse endpoint port %u failed: %d\n", id, ret);
		ret = -EINVAL;
		goto out;
	}

	dev_info(dev, "port %u remote fwnode %pfw\n", id, fwnode);
	asc = v4l2_async_nf_add_fwnode(&priv->notifier, fwnode,
				       struct v4l2_async_connection);
	if (IS_ERR(asc)) {
		ret = PTR_ERR(asc);
		goto out;
	}
	s_asd = container_of(asc, struct mtk_seninf_async_connection, asc);

	port = vep.base.port;
	s_asd->port = port;

	if (mtk_seninf_pad_is_source(priv, port))
		return 0;

	if (vep.bus_type != V4L2_MBUS_CSI2_DPHY) {
		dev_err(dev, "port %u bus type %u not CSI2\n", port, vep.bus_type);
		ret = -EINVAL;
		goto out;
	}

	input = &priv->inputs[port];

	input->pad = port;
	if (priv->mt6833 && port < ARRAY_SIZE(mt6833_cams))
		input->seninf_id = mt6833_cam(port)->seninf_id;
	else
		input->seninf_id = port_to_seninf_id[port];
	input->base = priv->base + 0x1000 * input->seninf_id;
	input->seninf = priv;

	input->bus = vep.bus.mipi_csi2;

	input->phy = devm_of_phy_get_by_index(dev, to_of_node(ep)->parent, 0);
	if (IS_ERR(input->phy)) {
		dev_err(dev, "port %u failed to get phy:%ld\n", port, PTR_ERR(input->phy));
		ret = PTR_ERR(input->phy);
		goto out;
	}
	input->phy_mode = SENINF_PHY_MODE_4D1C;

	s_asd->input = input;

	ret = 0;
out:
	fwnode_handle_put(ep);
	fwnode_handle_put(fwnode);
	return ret;
}

static int mtk_seninf_notifier_bound(struct v4l2_async_notifier *notifier,
				     struct v4l2_subdev *sd,
				     struct v4l2_async_connection *asc)
{
	struct mtk_seninf *priv = container_of(notifier, struct mtk_seninf, notifier);
	struct mtk_seninf_async_connection *s_asd =
		container_of(asc, struct mtk_seninf_async_connection, asc);
	struct device_link *link;
	int ret;

	dev_info(priv->dev, "%s bound to SENINF port %u\n", sd->entity.name,
		s_asd->port);

	if (mtk_seninf_pad_is_sink(priv, s_asd->port)) {
		struct mtk_seninf_input *input = s_asd->input;

		input->source_sd = sd;

		link = device_link_add(priv->dev, sd->dev,
				       DL_FLAG_PM_RUNTIME | DL_FLAG_STATELESS);
		if (!link) {
			dev_err(priv->dev,
				"Failed to create device link from source %s\n", sd->name);
			return -EINVAL;
		}

		ret = media_create_pad_link(&sd->entity, 0,
					    &priv->subdev.entity, input->pad,
					    MEDIA_LNK_FL_IMMUTABLE |
					    MEDIA_LNK_FL_ENABLED);
	} else {
		link = device_link_add(sd->dev, priv->dev,
				       DL_FLAG_PM_RUNTIME | DL_FLAG_STATELESS);
		if (!link) {
			dev_err(priv->dev,
				"Failed to create device link to output %s\n", sd->name);
			return -EINVAL;
		}

		ret = media_create_pad_link(&priv->subdev.entity, s_asd->port,
					    &sd->entity, 0,
					    MEDIA_LNK_FL_IMMUTABLE |
					    MEDIA_LNK_FL_ENABLED);
	}
	dev_info(priv->dev, "link port %u <-> %s ret=%d\n",
		 s_asd->port, sd->entity.name, ret);
	if (ret)
		dev_err(priv->dev, "Failed to create links between SENINF port %u and %s (%d)\n",
			s_asd->port, sd->entity.name, ret);

	return ret;
}

static int mtk_seninf_notifier_complete(struct v4l2_async_notifier *notifier)
{
	struct mtk_seninf *priv = container_of(notifier, struct mtk_seninf, notifier);
	int ret;

	ret = v4l2_device_register_subdev_nodes(&priv->v4l2_dev);
	if (ret)
		dev_err(priv->dev, "Failed to register subdev nodes: %d\n", ret);

	return ret;
}

static const struct v4l2_async_notifier_operations mtk_seninf_async_ops = {
	.bound = mtk_seninf_notifier_bound,
	.complete = mtk_seninf_notifier_complete,
};

/* -----------------------------------------------------------------------------
 * Probe & Remove
 */

static int mtk_seninf_media_init(struct mtk_seninf *priv)
{
	struct media_pad *pads = priv->pads;
	const struct mtk_seninf_conf *conf = priv->conf;
	struct device *dev = priv->dev;
	struct media_device *media_dev = &priv->media_dev;
	u8 num_pads = conf->nb_outputs + conf->nb_inputs;
	unsigned int i;
	int ret;

	media_dev->dev = dev;
	strscpy(media_dev->model, conf->model, sizeof(media_dev->model));
	snprintf(media_dev->bus_info, sizeof(media_dev->bus_info),
		 "platform:%s", dev_name(dev));
	media_dev->hw_revision = 0;
	media_device_init(media_dev);

	for (i = 0; i < conf->nb_inputs; i++)
		pads[i].flags = MEDIA_PAD_FL_SINK;
	for (i = conf->nb_inputs; i < num_pads; i++)
		pads[i].flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&priv->subdev.entity, num_pads, pads);
	if (ret)
		goto err_clean_media;

	return 0;
err_clean_media:
	media_device_cleanup(media_dev);

	return ret;
}

static int mtk_seninf_v4l2_async_register(struct mtk_seninf *priv)
{
	struct device *dev = priv->dev;
	const struct mtk_seninf_conf *conf = priv->conf;
	int ret;
	unsigned int i;

	v4l2_async_nf_init(&priv->notifier, &priv->v4l2_dev);

	for (i = 0; i < conf->nb_inputs + conf->nb_outputs; ++i) {
		ret = mtk_seninf_fwnode_parse(dev, i);

		if (ret) {
			dev_err(dev, "Failed to parse endpoint at port %d, err: %d\n", i, ret);
			goto err_clean_notififer;
		}
	}

	priv->notifier.ops = &mtk_seninf_async_ops;
	ret = v4l2_async_nf_register(&priv->notifier);
	if (ret)
		dev_err(dev, "Failed to register async notifier: %d\n", ret);
	return 0;

err_clean_notififer:
	v4l2_async_nf_cleanup(&priv->notifier);

	return ret;
}

static int mtk_seninf_v4l2_register(struct mtk_seninf *priv)
{
	struct v4l2_subdev *sd = &priv->subdev;
	struct device *dev = priv->dev;
	int ret;

	/* Initialize media device & pads. */
	ret = mtk_seninf_media_init(priv);
	dev_info(dev, "r1 media_init=%d\n", ret);
	if (ret)
		return ret;

	/* Initialize & register v4l2 device. */
	priv->v4l2_dev.mdev = &priv->media_dev;

	ret = v4l2_device_register(dev, &priv->v4l2_dev);
	dev_info(dev, "r2 v4l2_device_register=%d\n", ret);
	if (ret) {
		dev_err(dev, "Failed to register V4L2 device: %d\n", ret);
		goto err_clean_media;
	}

	/* Register the media device before the async notifier binds sensor
	 * and CAMSV, otherwise their entities are created outside this media
	 * device and the graph links are invalid. */
	ret = media_device_register(&priv->media_dev);
	dev_info(dev, "r2b media_register=%d\n", ret);
	if (ret) {
		dev_err(dev, "failed to register media device: %d\n", ret);
		goto err_unreg_v4l2;
	}

	/* Initialize & register subdev. */
	v4l2_subdev_init(sd, &seninf_subdev_ops);
	sd->internal_ops = &seninf_internal_ops;
	sd->dev = dev;
	sd->entity.function = MEDIA_ENT_F_VID_IF_BRIDGE;
	sd->entity.ops = &seninf_media_ops;
	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE | V4L2_SUBDEV_FL_HAS_EVENTS
		  |  V4L2_SUBDEV_FL_STREAMS;
	strscpy(sd->name, dev_name(dev), sizeof(sd->name));
	ret = seninf_initialize_controls(priv);
	dev_info(dev, "r3 controls=%d\n", ret);
	if (ret) {
		dev_err(dev, "Failed to initialize controls: %d\n", ret);
		goto err_unreg_v4l2;
	}
	v4l2_set_subdevdata(sd, priv);

	ret = v4l2_subdev_init_finalize(sd);
	dev_info(dev, "r4 subdev_finalize=%d\n", ret);
	if (ret)
		goto err_free_handler;

	ret = v4l2_device_register_subdev(&priv->v4l2_dev, sd);
	dev_info(dev, "r5 register_subdev=%d\n", ret);
	if (ret) {
		dev_err(dev, "Failed to register subdev: %d\n", ret);
		goto err_cleanup_subdev;
	}

	/* Set up async device */
	ret = mtk_seninf_v4l2_async_register(priv);
	dev_info(dev, "r6 async_register=%d\n", ret);
	if (ret) {
		dev_err(dev, "Failed to register v4l2 async notifier: %d\n", ret);
		goto err_unreg_subdev;
	}

	dev_info(dev, "r7 media already registered\n");

	return 0;

err_unreg_subdev:
	v4l2_device_unregister_subdev(sd);
err_cleanup_subdev:
	v4l2_subdev_cleanup(sd);
err_free_handler:
	v4l2_ctrl_handler_free(&priv->ctrl_handler);
err_unreg_v4l2:
	v4l2_device_unregister(&priv->v4l2_dev);
err_clean_media:
	media_entity_cleanup(&sd->entity);
	media_device_cleanup(&priv->media_dev);

	return ret;
}

static ssize_t mtk_seninf_poke_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[64];
	unsigned int off, val;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x %x", &off, &val) != 2)
		return -EINVAL;
	if (off >= 0xb000)
		return -EINVAL;
	writel(val, priv->base + off);
	dev_info(priv->dev, "poke %04x = %08x (read %08x)\n",
		 off, val, readl(priv->base + off));
	return count;
}

static const struct file_operations mtk_seninf_poke_fops = {
	.open = simple_open,
	.write = mtk_seninf_poke_write,
	.llseek = default_llseek,
};

static ssize_t mtk_seninf_dump_read(struct file *file, char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[256];
	unsigned int off = *ppos;
	size_t room = count < sizeof(buf) ? count : sizeof(buf);
	int n = 0;

	if (off >= 0xb000)
		return 0;

	/*
	 * Stay inside both our own buffer and the caller's.  The earlier
	 * version bounded only the former and then copy_to_user()'d up to 256
	 * bytes whatever ``count`` was, so any reader with a smaller buffer
	 * (cat included) had its memory scribbled on and died with SIGSEGV
	 * instead of just reading the file.
	 *
	 * Every line is exactly 16 bytes: "%04x = %08x\n".
	 */
	while (n + 16 <= (int)room && off < 0xb000) {
		n += scnprintf(buf + n, sizeof(buf) - n, "%04x = %08x\n",
			       off, readl(priv->base + off));
		off += 4;
	}
	if (!n)
		return 0;
	*ppos = off;
	if (copy_to_user(ubuf, buf, n))
		return -EFAULT;
	return n;
}

static const struct file_operations mtk_seninf_dump_fops = {
	.open = simple_open,
	.read = mtk_seninf_dump_read,
	.llseek = default_llseek,
};

/*
 * CSI-2 receiver state, read from input->base rather than priv->base.
 *
 * The CSI-2 programming goes through mtk_seninf_input_write(), i.e.
 * input->base + reg, where input->base is priv->base + 0x1000 * seninf_id.
 * The "dump" file reads priv->base, and this block aliases every 4 KiB, so a
 * dump taken there reports the wrong window and says nothing about whether
 * packets are actually arriving.  Reading through input->base is what makes
 * INT_STATUS and the debug port meaningful.
 */
static ssize_t mtk_seninf_csi2_read(struct file *file, char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[640];
	size_t room = count < sizeof(buf) ? count : sizeof(buf);
	int n = 0, i, k;

	if (*ppos)
		return 0;

	for (i = 0; i < SENINF_MAX_NUM_INPUTS; i++) {
		struct mtk_seninf_input *in = &priv->inputs[i];

		if (!in->base)
			continue;
		n += scnprintf(buf + n, sizeof(buf) - n,
			       "in%d id=%u ctl=%08x int_en=%08x int_st=%08x dgb_sel=%08x\n",
			       i, in->seninf_id,
			       readl(in->base + SENINF_CSI2_CTL),
			       readl(in->base + SENINF_CSI2_INT_EN),
			       readl(in->base + SENINF_CSI2_INT_STATUS),
			       readl(in->base + SENINF_CSI2_DGB_SEL));
		for (k = 0; k < 16 && n < (int)sizeof(buf) - 16; k += 2)
			n += scnprintf(buf + n, sizeof(buf) - n,
				       "  a%02x=%08x a%02x=%08x\n",
				       0x00 + k * 4,
				       readl(in->base + 0xa00 + k * 4),
				       0x04 + k * 4,
				       readl(in->base + 0xa00 + k * 4 + 4));
	}
	if (!n)
		return 0;
	if (n > (int)room)
		n = room;
	if (copy_to_user(ubuf, buf, n))
		return -EFAULT;
	*ppos += n;
	return n;
}

static const struct file_operations mtk_seninf_csi2_fops = {
	.open = simple_open,
	.read = mtk_seninf_csi2_read,
	.llseek = default_llseek,
};

/*
 * muxfix: runtime A/B switch for the SENINF mux front-end fields.
 *
 * mtk_seninf_start() returns early on MT6833, so neither
 * mtk_seninf_mux_setup() nor mtk_seninf_top_mux_setup() ever runs and the mux
 * keeps whatever the vendor snapshot left in it.  mtk_seninf_mt6833_start()
 * now re-applies the TOP mux routing itself; this file exists so that the FIFO
 * push/flush fields can be toggled without another flash:
 *
 *	cat  /sys/kernel/debug/mtk-seninf/muxfix   # what is programmed now
 *	echo 1 > .../muxfix                        # apply the generic FIFO setup
 *	echo 0 > .../muxfix                        # back to the snapshot values
 */
static void mtk_seninf_muxfix_apply(struct mtk_seninf *priv, bool on)
{
	struct mtk_seninf_mux *mux = &priv->muxes[0];
	u32 before = mtk_seninf_mux_read(mux, SENINF_MUX_CTRL);

	if (on) {
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FULL_WR_EN, 2);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FLUSH_EN, 0x1b);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_PUSH_EN, 0x1f);
	} else {
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FULL_WR_EN, 0);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_FLUSH_EN, 0);
		mtk_seninf_mux_update(mux, SENINF_MUX_CTRL, FIFO_PUSH_EN, 0);
	}

	dev_info(priv->dev, "muxfix: mux%u ctrl %#010x -> %#010x (on=%d)\n",
		 mux->mux_id, before,
		 mtk_seninf_mux_read(mux, SENINF_MUX_CTRL), on);
}

static ssize_t mtk_seninf_muxfix_read(struct file *file, char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	struct mtk_seninf_mux *mux = &priv->muxes[0];
	char buf[192];
	int n;

	if (*ppos)
		return 0;

	n = scnprintf(buf, sizeof(buf),
		      "mux%u ctrl=%#010x ctrl1=%#010x topmux=%#010x\n",
		      mux->mux_id,
		      mtk_seninf_mux_read(mux, SENINF_MUX_CTRL),
		      readl(priv->base + MT6833_MUX_CTRL_1),
		      readl(priv->base + SENINF_TOP_MUX_CTRL));
	if (n > (int)count)
		n = count;
	if (copy_to_user(ubuf, buf, n))
		return -EFAULT;
	*ppos += n;
	return n;
}

static ssize_t mtk_seninf_muxfix_write(struct file *file,
				       const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[16];
	unsigned int on;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x", &on) != 1)
		return -EINVAL;

	mtk_seninf_muxfix_apply(priv, on != 0);
	return count;
}

static const struct file_operations mtk_seninf_muxfix_fops = {
	.open = simple_open,
	.read = mtk_seninf_muxfix_read,
	.write = mtk_seninf_muxfix_write,
	.llseek = default_llseek,
};

static ssize_t mtk_seninf_stream_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[8];
	int val;
	struct mtk_seninf_input *input = &priv->inputs[0];

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	if (val) {
		int ret = pm_runtime_get_sync(priv->dev);

		if (ret < 0)
			return ret;
		if (!input->phy) {
			dev_err(priv->dev, "seninf port0 not bound yet\n");
			return -ENODEV;
		}
		phy_power_on(input->phy);
		msleep(50);
		mtk_csi_phy_mt6833_apply_vendor(input->phy);
		mtk_seninf_mt6833_start(priv, input, &priv->muxes[0], NULL);
		dev_info(priv->dev, "debugfs: seninf started on port0/mux0\n");
	} else {
		if (input->phy)
			mtk_seninf_stop(priv, input);
		dev_info(priv->dev, "debugfs: seninf stopped\n");
		pm_runtime_put_autosuspend(priv->dev);
	}
	return count;
}

static const struct file_operations mtk_seninf_stream_fops = {
	.open = simple_open,
	.write = mtk_seninf_stream_write,
	.llseek = default_llseek,
};

static int seninf_probe(struct platform_device *pdev)
{
	/* List of clocks required by seninf. */
	static const char * const clk_names[] = {
		"cam_seninf", "top_mux_seninf"
	};

	struct mtk_seninf *priv;
	struct device *dev = &pdev->dev;
	unsigned int i;
	int ret;

	priv = devm_kzalloc(dev, sizeof(struct mtk_seninf), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->conf = of_device_get_match_data(dev);
	priv->mt6833 = of_device_is_compatible(dev->of_node,
					       "mediatek,mt6833-seninf");
	priv->last_fmt_sink = -1;
	dev_info(dev, "step1 conf=%p\n", priv->conf);

	dev_set_drvdata(dev, priv);
	priv->dev = dev;

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base)) {
		dev_err(dev, "step2 ioremap failed %ld\n", PTR_ERR(priv->base));
		return PTR_ERR(priv->base);
	}
	dev_info(dev, "step2 ioremap ok\n");

	priv->num_clks = ARRAY_SIZE(clk_names);
	priv->clks = devm_kcalloc(dev, priv->num_clks,
				  sizeof(*priv->clks), GFP_KERNEL);
	if (!priv->clks)
		return -ENOMEM;

	for (i = 0; i < priv->num_clks; ++i)
		priv->clks[i].id = clk_names[i];

	ret = devm_clk_bulk_get(dev, priv->num_clks, priv->clks);
	if (ret) {
		dev_err(dev, "step3 clk_bulk_get failed %d\n", ret);
		return ret;
	}

	/*
	 * The vendor stack clocks SENINF, SENINF1 and SENINF2 separately
	 * (three TOP_MUX_SENINF* entries in its device tree), while this
	 * driver descends from the single domain MT8365 driver.  SENINF
	 * instance 4, which the ultra wide angle camera uses, sits on one
	 * of the two other domains, so its block has no clock at all
	 * unless these are enabled -- which matches the observed failure
	 * mode: the instance window reads back but writes are dropped and
	 * the CSI PHY slice never comes up.  They are optional so the
	 * MT8365 device trees keep working.
	 */
	priv->seninf1_clk = devm_clk_get_optional(dev, "top_mux_seninf1");
	if (IS_ERR(priv->seninf1_clk))
		priv->seninf1_clk = NULL;
	priv->seninf2_clk = devm_clk_get_optional(dev, "top_mux_seninf2");
	if (IS_ERR(priv->seninf2_clk))
		priv->seninf2_clk = NULL;
	dev_info(dev, "step3 clocks ok (extra domains: %s, %s)\n",
		 priv->seninf1_clk ? "seninf1" : "-",
		 priv->seninf2_clk ? "seninf2" : "-");

	for (i = 0; i < priv->conf->nb_muxes; ++i) {
		struct mtk_seninf_mux *mux = &priv->muxes[i];

		mux->pad = priv->conf->nb_inputs + i;
		mux->mux_id = i;
		mux->base = priv->base + 0x1000 * i;
		mux->seninf = priv;
	}

	ret = mtk_seninf_v4l2_register(priv);
	dev_info(dev, "step4 v4l2_register ret=%d\n", ret);

	priv->dbg = debugfs_create_dir("mtk-seninf", NULL);
	debugfs_create_file("poke", 0200, priv->dbg, priv,
			    &mtk_seninf_poke_fops);
	debugfs_create_file("dump", 0400, priv->dbg, priv,
			    &mtk_seninf_dump_fops);
	debugfs_create_file("csi2", 0400, priv->dbg, priv,
			    &mtk_seninf_csi2_fops);
	debugfs_create_file("muxfix", 0644, priv->dbg, priv,
			    &mtk_seninf_muxfix_fops);
	debugfs_create_file("stream", 0200, priv->dbg, priv,
			    &mtk_seninf_stream_fops);
	if (!ret)
		pm_runtime_enable(dev);

	return ret;
}

static int seninf_pm_suspend(struct device *dev)
{
	struct mtk_seninf *priv = dev_get_drvdata(dev);

	dev_dbg(dev, "seninf runtime suspend\n");
	clk_disable_unprepare(priv->seninf1_clk);
	clk_disable_unprepare(priv->seninf2_clk);
	clk_bulk_disable_unprepare(priv->num_clks, priv->clks);

	return 0;
}

static int seninf_pm_resume(struct device *dev)
{
	struct mtk_seninf *priv = dev_get_drvdata(dev);
	int ret;

	dev_dbg(dev, "seninf runtime resume\n");
	ret = clk_bulk_prepare_enable(priv->num_clks, priv->clks);
	if (ret) {
		dev_err(dev, "failed to enable clock:%d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(priv->seninf1_clk);
	if (ret)
		dev_err(dev, "failed to enable seninf1 clock:%d\n", ret);
	ret = clk_prepare_enable(priv->seninf2_clk);
	if (ret)
		dev_err(dev, "failed to enable seninf2 clock:%d\n", ret);

	mtk_seninf_csi2_setup_phy(priv);

	return 0;
}

static const struct dev_pm_ops runtime_pm_ops = {
	SET_RUNTIME_PM_OPS(seninf_pm_suspend, seninf_pm_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				pm_runtime_force_resume)
};

static void seninf_remove(struct platform_device *pdev)
{
	struct mtk_seninf *priv = dev_get_drvdata(&pdev->dev);

	media_device_unregister(&priv->media_dev);
	media_device_cleanup(&priv->media_dev);
	v4l2_async_nf_unregister(&priv->notifier);
	v4l2_async_nf_cleanup(&priv->notifier);
	v4l2_device_unregister_subdev(&priv->subdev);
	v4l2_subdev_cleanup(&priv->subdev);
	v4l2_ctrl_handler_free(&priv->ctrl_handler);
	media_entity_cleanup(&priv->subdev.entity);
	v4l2_device_unregister(&priv->v4l2_dev);

	pm_runtime_disable(priv->dev);

}

static const struct mtk_seninf_conf seninf_8365_conf = {
	.model = "mtk-camsys-3.0",
	.nb_inputs = 4,
	.nb_muxes = 6,
	.nb_outputs = 4,
};

static const struct mtk_seninf_conf seninf_6833_conf = {
	.model = "mtk-camsys-3.0",
	.nb_inputs = 4,
	.nb_muxes = 6,
	.nb_outputs = 4,
};

static const struct of_device_id mtk_seninf_of_match[] = {
	{
		.compatible = "mediatek,mt8365-seninf",
		.data = &seninf_8365_conf,
	}, {
		.compatible = "mediatek,mt6833-seninf",
		.data = &seninf_6833_conf,
	},
	{
	},
};
MODULE_DEVICE_TABLE(of, mtk_seninf_of_match);

static struct platform_driver seninf_pdrv = {
	.driver	= {
		.name	= "mtk-seninf",
		.pm  = &runtime_pm_ops,
		.of_match_table = mtk_seninf_of_match,
	},
	.probe	= seninf_probe,
	.remove	= seninf_remove,
};

module_platform_driver(seninf_pdrv);

MODULE_DESCRIPTION("MTK sensor interface driver");
MODULE_AUTHOR("Louis Kuo <louis.kuo@mediatek.com>");
MODULE_LICENSE("GPL");
