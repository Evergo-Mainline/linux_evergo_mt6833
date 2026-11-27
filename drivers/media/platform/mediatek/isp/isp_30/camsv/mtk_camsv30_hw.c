// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 BayLibre
 * Copyright (c) 2022 MediaTek Inc.
 */

#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sprintf.h>

#include "mtk_camsv.h"
#include "mtk_camsv30_regs.h"
#include <linux/debugfs.h>
#include <linux/uaccess.h>

#define MTK_CAMSV30_AUTOSUSPEND_DELAY_MS 100

static const struct mtk_cam_conf camsv30_conf = {
	.tg_sen_mode = 0x00010002U, /* TIME_STP_EN = 1. DBL_DATA_BUS = 1 */
	.module_en = 0x40000001U, /* enable double buffer and TG */
	.dma_special_fun = 0x61000000U, /* enable RDMA insterlace */
	.imgo_con = 0x80000080U, /* DMA FIFO depth and burst */
	.imgo_con2 = 0x00020002U, /* DMA priority */
	.imgo_con3 = 0x00020002U, /* DMA pre-priority */
	.enableFH = false, /* Frame Header disabled */
};

static void fmt_to_sparams(u32 mbus_fmt, struct mtk_cam_sparams *sparams)
{
	switch (mbus_fmt) {
	/* SBGGR values coming from isp5.0 configuration.
	 * not tested on isp2.0
	 */
	case MEDIA_BUS_FMT_SBGGR12_1X12:
	case MEDIA_BUS_FMT_SGBRG12_1X12:
	case MEDIA_BUS_FMT_SGRBG12_1X12:
	case MEDIA_BUS_FMT_SRGGB12_1X12:
		sparams->w_factor = 1;
		sparams->module_en_pak = 0x4;
		sparams->fmt_sel = 0x2;
		sparams->pak = 0x5;
		sparams->imgo_stride = 0x000B0000;
		break;
	case MEDIA_BUS_FMT_SBGGR10_1X10:
	case MEDIA_BUS_FMT_SGBRG10_1X10:
	case MEDIA_BUS_FMT_SGRBG10_1X10:
	case MEDIA_BUS_FMT_SRGGB10_1X10:
		sparams->w_factor = 1;
		sparams->module_en_pak = 0x4;
		sparams->fmt_sel = 0x1;
		sparams->pak = 0x6;
		sparams->imgo_stride = 0x000B0000;
		break;
	case MEDIA_BUS_FMT_SBGGR8_1X8:
	case MEDIA_BUS_FMT_SGBRG8_1X8:
	case MEDIA_BUS_FMT_SGRBG8_1X8:
	case MEDIA_BUS_FMT_SRGGB8_1X8:
		sparams->w_factor = 1;
		sparams->module_en_pak = 0x4;
		sparams->fmt_sel = 0x0;
		sparams->pak = 0x7;
		sparams->imgo_stride = 0x000B0000;
		break;
	case MEDIA_BUS_FMT_UYVY8_1X16:
	case MEDIA_BUS_FMT_VYUY8_1X16:
	case MEDIA_BUS_FMT_YUYV8_1X16:
	case MEDIA_BUS_FMT_YVYU8_1X16:
		sparams->w_factor = 2;
		sparams->module_en_pak = 0x8;
		sparams->fmt_sel = 0x1000003;
		sparams->pak = 0x0;
		sparams->imgo_stride = 0x00090000;
		break;
	default:
		break;
	}
}

/*
 * Runtime IMGO window override.
 *
 * The one piece of this driver that was reverse engineered rather than read
 * out of a vendor header is the IMG0 window layout inside the bank, and the
 * per-line byte count of the stream that actually arrives is not settled
 * either: 8159 is what an unpacked 16-bit container implies for 4080 pixels,
 * while a packed RAW10 line is 5100 bytes.  Every attempt at those numbers
 * used to cost a rebuild and a reflash; with these it costs an echo to
 * /sys/kernel/debug/mtk-camsv/win.
 *
 * When xsize is non-zero all four values are used verbatim, otherwise the
 * window is computed from the negotiated format.
 */
static u32 mtk6833_win_xsize;
static u32 mtk6833_win_ysize;
static u32 mtk6833_win_stride;
static u32 mtk6833_win_con;

/* Activity counters, printed by the regs file. */
static u32 mtk6833_irq_n;
static u32 mtk6833_don_n;
static u32 mtk6833_last_st;
static u32 mtk6833_last_inter_st;

static u32 mtk_camsv30_read(struct mtk_cam_dev *priv, u32 reg)
{
	return readl(priv->regs + reg);
}

static void mtk_camsv30_write(struct mtk_cam_dev *priv, u32 reg, u32 value)
{
	writel(value, priv->regs + reg);
}

static u32 mtk_camsv30_img0_read(struct mtk_cam_dev *priv, u32 reg)
{
	return readl(priv->regs_img0 + reg);
}

static void mtk_camsv30_img0_write(struct mtk_cam_dev *priv, u32 reg, u32 value)
{
	writel(value, priv->regs_img0 + reg);
}

static u32 mtk_camsv30_tg_read(struct mtk_cam_dev *priv, u32 reg)
{
	return readl(priv->regs_tg + reg);
}

static void mtk_camsv30_tg_write(struct mtk_cam_dev *priv, u32 reg, u32 value)
{
	writel(value, priv->regs_tg + reg);
}

static void mtk_camsv30_update_buffers_add(struct mtk_cam_dev *cam_dev,
					   struct mtk_cam_dev_buffer *buf)
{
	mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_BASE_ADDR, buf->daddr);

	mtk_camsv30_write(cam_dev, CAMSV_IMGO_FBC, 0x1U);

	if (cam_dev->mt6833) {
		/*
		 * Only now is there somewhere for IMGO to write.  Drop whatever
		 * error the previous frame left latched, then enable the DMA.
		 */
		mtk_camsv30_write(cam_dev, CAMSV_INT_STATUS, ~0U);
		mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN,
				  mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN) | BIT(4));
		dev_info_once(cam_dev->dev, "IMGO armed at %pad\n", &buf->daddr);
	}
}

static void mtk_camsv30_cmos_vf_hw_enable(struct mtk_cam_dev *cam_dev,
					  bool pak_en)
{
	u32 clk_en;

	clk_en = CAMSV_TG_DP_CLK_EN | CAMSV_DMA_DP_CLK_EN;
	if (pak_en)
		clk_en |= CAMSV_PAK_DP_CLK_EN;
	mtk_camsv30_write(cam_dev, CAMSV_CLK_EN, clk_en);
	mtk_camsv30_tg_write(cam_dev, CAMSV_TG_VF_CON,
			     mtk_camsv30_tg_read(cam_dev, CAMSV_TG_VF_CON) |
			     CAMSV_TG_VF_CON_VFDATA_EN);
}

static void mtk_camsv30_cmos_vf_hw_disable(struct mtk_cam_dev *cam_dev,
					   bool pak_en)
{
	mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_MODE,
			     mtk_camsv30_tg_read(cam_dev, CAMSV_TG_SEN_MODE) &
			     ~CAMSV_TG_SEN_MODE_CMOS_EN);
	mtk_camsv30_tg_write(cam_dev, CAMSV_TG_VF_CON,
			     mtk_camsv30_tg_read(cam_dev, CAMSV_TG_VF_CON) &
			     ~CAMSV_TG_VF_CON_VFDATA_EN);
}

static void mtk_camsv30_setup(struct mtk_cam_dev *cam_dev, u32 w, u32 h,
			      u32 bpl, u32 mbus_fmt)
{
	const struct mtk_cam_conf *conf = cam_dev->conf;
	int poll_num = 1000;
	u32 int_en = INT_ST_MASK_CAMSV;
	struct mtk_cam_sparams sparams;

	fmt_to_sparams(mbus_fmt, &sparams);

	if (pm_runtime_get_sync(cam_dev->dev) < 0) {
		dev_err(cam_dev->dev, "failed to get pm_runtime\n");
		return;
	}

	mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_MODE,
			     cam_dev->mt6833 ? 0x00012001 : conf->tg_sen_mode);

	mtk_camsv30_tg_write(cam_dev,
			     CAMSV_TG_SEN_GRAB_PXL, (w * sparams.w_factor) << 16U);

	mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_GRAB_LIN, h << 16U);

	/*
	 * PATH_CFG stays at its reset value while the vendor stack streams: a
	 * snapshot taken with the camera previewing reads 0x00000000 here.  This
	 * used to write 0x1000, a bit lifted from the *next* register (0x144,
	 * which holds 0x1430 on both this engine and CAM_A) -- a different
	 * register entirely.  The vendor driver only ever read-modify-writes
	 * PATH_CFG to clear bits 20:21, never to set anything.
	 */
	mtk_camsv30_tg_write(cam_dev, CAMSV_TG_PATH_CFG, 0x0U);

	/*
	 * CAMSV soft reset.
	 *
	 * MT6853/MT6833 use a different order from the generic block: trigger
	 * IMGO_RST_TRIG first, poll IMGO_RST_ST, then SW_RST, then clear.
	 * Vendor ISP_Reset() in cameraisp/src/mt6853/camera_isp.c does exactly
	 *   0x1  ->  poll (SW_CTL & 0x3) == 0x3  ->  0x4  ->  0x0
	 *
	 * This path used to run the *generic* order here (SW_RST first) and
	 * then "never came back out": SW_CTL stuck at 0x2 for the rest of the
	 * session, which read as a property of the trigger.  It is a property
	 * of the order -- the generic sequence wedges this block.  Follow the
	 * vendor order instead, and keep the poll bounded because the vendor's
	 * own loop is infinite.
	 */
	if (cam_dev->mt6833) {
		unsigned int poll = 0;

		mtk_camsv30_write(cam_dev, CAMSV_SW_CTL_6833,
				  CAMSV_IMGO_RST_TRIG);
		while ((mtk_camsv30_read(cam_dev, CAMSV_SW_CTL_6833) & 0x3) != 0x3 &&
		       poll++ < 1000)
			;
		mtk_camsv30_write(cam_dev, CAMSV_SW_CTL_6833, CAMSV_SW_RST);
		mtk_camsv30_write(cam_dev, CAMSV_SW_CTL_6833, 0x0U);
		if (poll >= 1000)
			dev_warn(cam_dev->dev,
				 "CAMSV IMGO reset never reported done (SW_CTL=%08x)\n",
				 mtk_camsv30_read(cam_dev, CAMSV_SW_CTL_6833));
	} else {
		mtk_camsv30_write(cam_dev, CAMSV_SW_CTL, CAMSV_SW_RST);
		mtk_camsv30_write(cam_dev, CAMSV_SW_CTL, 0x0U);
		mtk_camsv30_write(cam_dev, CAMSV_SW_CTL,
				  CAMSV_IMGO_RST_TRIG);

		while (mtk_camsv30_read(cam_dev, CAMSV_SW_CTL) !=
			       (CAMSV_IMGO_RST_TRIG | CAMSV_IMGO_RST_ST) &&
		       poll_num++ < 1000)
			;

		mtk_camsv30_write(cam_dev, CAMSV_SW_CTL, 0x0U);
	}

	if (cam_dev->mt6833)
		int_en = 0x00031871;
	mtk_camsv30_write(cam_dev, CAMSV_INT_EN, int_en);

	if (cam_dev->mt6833) {
		/* MT6833: follow the vendor CAMSV sequence ported from the
		 * ISP 7.1 HAL (see K50 cam_cap). Raw-10 packed pixel path. */
		u32 v;

		/* hold shadow registers while writing the window */
		v = mtk_camsv30_tg_read(cam_dev, CAMSV_TG_PATH_CFG);
		mtk_camsv30_tg_write(cam_dev, CAMSV_TG_PATH_CFG, v | BIT(11));
		mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_MODE, 0x0);
		mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_GRAB_PXL, w << 16U);
		mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_GRAB_LIN, h << 16U);
		mtk_camsv30_write(cam_dev, CAMSV_FMT_SEL, 0x1);
		mtk_camsv30_write(cam_dev, CAMSV_PAK, 0x6);
		/*
		 * IMGO window: computed instead of copied, and at the offsets this
		 * SoC decodes (the _6833 constants -- the window sits at
		 * +0x10..+0x24 in the bank, not at +0x08..+0x18).
		 *
		 * The values used to be the literals 5099 / h-1 / 5099 / h-1 / 5100,
		 * transcribed from a vendor dump taken at a different resolution.
		 * It put 5099 into both XSIZE and STRIDE (for 4080x3072 RAW10 the
		 * stride is 8160 bytes, and the stride register also carries the
		 * 0x000B0000 pixel-mode field from fmt_to_sparams(), so the value
		 * has to be 0x000B1FE0), and wrote h-1 into IMGO_SV_CON, which is a
		 * control register.  The DMA answered with IMGO_ERR on every frame,
		 * invisible only because the INT_EN value this replaced happened to
		 * leave bit 16 clear.
		 */
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_XSIZE_6833, bpl - 1U);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_YSIZE_6833, h - 1U);
		/*
		 * Stride high half.  The vendor snapshot reads 0x08070280 for a
		 * 636x3056 stream at bpl 640: 0x0807 above the byte stride, where
		 * the generic tables here use 0x000B.  Bits 0..2 differ (0x07 vs
		 * 0x0B) and the vendor value also carries bit 11.
		 */
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_STRIDE_6833,
				       0x08070000U | bpl);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON_6833,
				       conf->imgo_con);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON2_6833, 0x00400030U);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON3_6833, 0x00200010U);
		mtk_camsv30_tg_write(cam_dev, CAMSV_TG_PATH_CFG, v & ~BIT(11));
		/*
		 * TG mode.  This used to be 0x00010001, which clobbered the vendor
		 * 0x00012001 written earlier in this function -- the missing bit 13
		 * is the difference between the Android dump and ours.
		 */
		mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_MODE, 0x00012001);
		/*
		 * Top config.  The sequence this was transcribed from wrote 0x008
		 * three times as "module en low part", but with regs = base + 0x10
		 * 0x008 *is* CAMSV_INT_EN -- so those writes did nothing except
		 * clobber the interrupt enables.  The Android dump has MODULE_EN at
		 * 0x010 = 0x40000015, not 0x20000015: bit 30 rather than bit 29.
		 */
		mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN, 0x40000015);
		mtk_camsv30_write(cam_dev, CAMSV_FMT_SEL, 0x1);
		mtk_camsv30_write(cam_dev, CAMSV_PAK, 0x6);
		mtk_camsv30_write(cam_dev, 0x048, 0x0); /* DCIF_SET */
		/*
		 * Nothing is written to 0x04c here: with regs = base + 0x10,
		 * CAMSV_PAK already *is* 0x04c.  The sequence this was taken from
		 * zeroed what its own map called "MISC" at 0x04c, which on this
		 * map simply undoes the 0x381 packing setting written above.
		 */
		/* IMGO config */
		mtk_camsv30_write(cam_dev, 0x408, 0x61000000);
		/* authoritative copy: this one lands after the shadow hold is released */
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_XSIZE_6833, bpl - 1U);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_YSIZE_6833, h - 1U);
		/* Stride high half: see the note on the first copy above. */
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_STRIDE_6833,
				       0x08070000U | bpl);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON_6833,
				       conf->imgo_con);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON2_6833, 0x00400030U);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON3_6833, 0x00200010U);
		mtk_camsv30_img0_write(cam_dev, 0x028, 0x80550045);
		mtk_camsv30_img0_write(cam_dev, 0x02c, 0x80300020);
		mtk_camsv30_write(cam_dev, 0xa00, 0x0); /* FBC reset */
		/*
		 * Last word on the IMGO window: whatever the debugfs knob asked
		 * for, applied after every write the vendor sequence makes so
		 * nothing below can undo it.
		 */
		if (mtk6833_win_xsize) {
			mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_XSIZE_6833,
					       mtk6833_win_xsize);
			mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_YSIZE_6833,
					       mtk6833_win_ysize);
			mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_STRIDE_6833,
					       mtk6833_win_stride);
			mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON_6833,
					       mtk6833_win_con);
			dev_info(cam_dev->dev,
				 "IMGO window overridden: xsize=%08x ysize=%08x stride=%08x con=%08x\n",
				 mtk6833_win_xsize, mtk6833_win_ysize,
				 mtk6833_win_stride, mtk6833_win_con);
		}
		/* enable clocks: TG/QBN/PAK/IMGO DP clocks */
		mtk_camsv30_write(cam_dev, CAMSV_CLK_EN, 0x8007);
		/* TG enable, then IMGO enable */
		mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_MODE,
				     mtk_camsv30_tg_read(cam_dev, CAMSV_TG_SEN_MODE) | BIT(0));
		mtk_camsv30_img0_write(cam_dev, 0x030, 0x0); /* IMGO_CROP */
		/*
		 * IMGO_EN (bit 4) stays *off* until a destination address exists.
		 * It used to be set here -- and this line also reset the whole
		 * register back to 0x20000015, undoing the vendor value written
		 * earlier in this function, which is why every read-back showed
		 * 0x20000015 no matter what.  Enabling the DMA at S_FMT/REQBUFS
		 * time leaves it pointed at address 0 for as long as it takes to
		 * start streaming, and the error it latches from that never
		 * clears: that is the IMGO_ERR storm.
		 */
		mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN, 0x40000015);

		/*
		 * Interrupt enable LAST, and it has to be this value.
		 *
		 * The vendor sequence this block was transcribed from pokes offset
		 * 0x008 three times ("module en low part", 0x20000015) before
		 * writing CAMSV_INT_EN = 0x00031871.  In this register map 0x008
		 * *is* CAMSV_INT_EN, so those writes do not touch a module-enable
		 * register at all -- they clobber the interrupt enables, and the
		 * read-back from the debugfs dump confirmed it: int_en = 0x15 with
		 * bits 11 and 12 clear.  Those two bits are exactly what
		 * isp_irq_camsv30() tests for on MT6833, so no frame-done interrupt
		 * can ever be delivered and every capture times out with an empty
		 * status register -- while the sensor, the receiver and the mux all
		 * report success.
		 */
		mtk_camsv30_write(cam_dev, CAMSV_INT_EN, 0x00031871);
	} else {
	mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN,
			  conf->module_en | sparams.module_en_pak);
	mtk_camsv30_write(cam_dev, CAMSV_FMT_SEL, sparams.fmt_sel);
	mtk_camsv30_write(cam_dev, CAMSV_PAK, sparams.pak);

	if (cam_dev->mt6833) {
		/* Golden vendor values for the MT6833 CAMSV DMA/top block. */
		mtk_camsv30_write(cam_dev, 0x408, 0x61000000);
		mtk_camsv30_write(cam_dev, 0x01c, 0x00000010);
		mtk_camsv30_write(cam_dev, 0x028, 0x01000000);
		mtk_camsv30_write(cam_dev, 0x038, 0x00000002);
		mtk_camsv30_img0_write(cam_dev, 0x00c, 0x00800080);
		mtk_camsv30_img0_write(cam_dev, 0x010, bpl - 1U);
		mtk_camsv30_img0_write(cam_dev, 0x014, h - 1U);
		mtk_camsv30_img0_write(cam_dev, 0x018, sparams.imgo_stride | bpl);
		mtk_camsv30_img0_write(cam_dev, 0x01c, conf->imgo_con);
		mtk_camsv30_img0_write(cam_dev, 0x020, 0x00400030);
		mtk_camsv30_img0_write(cam_dev, 0x024, 0x00200010);
	} else {
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_XSIZE, bpl - 1U);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_YSIZE, h - 1U);

		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_STRIDE, sparams.imgo_stride | bpl);

		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON, conf->imgo_con);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_CON2, conf->imgo_con2);
	}

	/* CMOS_EN first */
	mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_MODE,
			     mtk_camsv30_tg_read(cam_dev, CAMSV_TG_SEN_MODE) | 0x1U);

	/* finally, CAMSV_MODULE_EN : IMGO_EN */
	mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN,
			  mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN) | 0x00000010U);
	}

	pm_runtime_put_autosuspend(cam_dev->dev);
}

static irqreturn_t isp_irq_camsv30(int irq, void *data)
{
	struct mtk_cam_dev *cam_dev = (struct mtk_cam_dev *)data;
	struct mtk_cam_dev_buffer *buf;
	unsigned long flags = 0;
	unsigned int irq_status;

	spin_lock_irqsave(&cam_dev->irqlock, flags);

	irq_status = mtk_camsv30_read(cam_dev, CAMSV_INT_STATUS);
	mtk6833_irq_n++;
	mtk6833_last_st = irq_status;
	mtk6833_last_inter_st = mtk_camsv30_tg_read(cam_dev, 0x04c);
	if (irq_status & (cam_dev->mt6833 ? CAMSV_IRQ_PASS1_DON_MT6833 :
			  CAMSV_IRQ_PASS1_DON))
		mtk6833_don_n++;
	{
		static u32 dbg_last;
		static int dbg_n;
		if (dbg_n < 40 && irq_status && irq_status != dbg_last) {
			dev_info(cam_dev->dev,
				 "irq status=%08x tg_inter_st=%08x seq=%u\n",
				 irq_status,
				 mtk_camsv30_tg_read(cam_dev, 0x04c), /* TG_INTER_ST */
				 cam_dev->sequence);
			dbg_last = irq_status;
			dbg_n++;
		}
	}
	if (irq_status)
		mtk_camsv30_write(cam_dev, CAMSV_INT_STATUS, irq_status);

	if (irq_status & INT_ST_MASK_CAMSV_ERR) {
		/*
		 * Rate-limited: a mis-programmed IMGO re-asserts on every frame, and
		 * an unconditional dev_err() there floods the console -- and the
		 * evenring/plog channel this board logs through -- badly enough to
		 * make the machine unusable.  The first few say what it is, the
		 * counter says how many were dropped.
		 */
		static u32 err_n;
		static unsigned long err_last;
		static bool storm_stopped;

		if (err_n < 5 || time_after(jiffies, err_last + 10 * HZ)) {
			dev_err(cam_dev->dev, "irq error 0x%x (n=%u)\n",
				(unsigned int)(irq_status & INT_ST_MASK_CAMSV_ERR),
				err_n);
			err_last = jiffies;
		}
		err_n++;

		/*
		 * Safety valve.  When the TG is told one geometry and the sensor
		 * sends another, the error re-asserts tens of thousands of times a
		 * second and no frame ever completes.  Rate-limiting the print
		 * keeps the console alive but the machine still burns all its time
		 * in this handler, so if we have never completed a frame and the
		 * count is this high, shut the front end down instead of spinning.
		 */
		/*
		 * start_streaming() sets sequence to (unsigned int)-1, not 0, so the
		 * obvious !cam_dev->sequence test never fired and this valve never
		 * opened: the storm ran to 49 million interrupts and took the SPI bus
		 * (and with it the touchscreen) down with it.
		 */
		if (!storm_stopped && cam_dev->sequence == (unsigned int)-1 &&
		    err_n > 200000) {
			storm_stopped = true;
			mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN, 0);
			mtk_camsv30_tg_write(cam_dev, CAMSV_TG_SEN_MODE, 0);
			mtk_camsv30_tg_write(cam_dev, CAMSV_TG_VF_CON, 0);
			dev_err(cam_dev->dev,
				"irq error storm: %u errors, no frame done -- CAMSV stopped\n",
				err_n);
		}
	}

	/* De-queue frame */
	if (irq_status & (cam_dev->mt6833 ? CAMSV_IRQ_PASS1_DON_MT6833 : CAMSV_IRQ_PASS1_DON)) {
		cam_dev->sequence++;

		if (!cam_dev->is_dummy_used) {
			buf = list_first_entry_or_null(&cam_dev->buf_list,
						       struct mtk_cam_dev_buffer,
						       list);
			if (buf) {
				buf->v4l2_buf.sequence = cam_dev->sequence;
				buf->v4l2_buf.vb2_buf.timestamp = ktime_get_ns();
				vb2_buffer_done(&buf->v4l2_buf.vb2_buf,
						VB2_BUF_STATE_DONE);
				list_del(&buf->list);
			}
		}

		if (list_empty(&cam_dev->buf_list)) {
			(*cam_dev->hw_functions->mtk_cam_update_buffers_add)
						(cam_dev, &cam_dev->dummy);
			cam_dev->is_dummy_used = true;
		} else {
			buf = list_first_entry_or_null(&cam_dev->buf_list,
						       struct mtk_cam_dev_buffer,
						       list);
			(*cam_dev->hw_functions->mtk_cam_update_buffers_add)
						(cam_dev, buf);
			cam_dev->is_dummy_used = false;
		}
	}

	spin_unlock_irqrestore(&cam_dev->irqlock, flags);

	return IRQ_HANDLED;
}

static int mtk_camsv30_runtime_suspend(struct device *dev)
{
	struct mtk_cam_dev *cam_dev = dev_get_drvdata(dev);
	struct vb2_queue *vbq = &cam_dev->vdev.vbq;

	if (vb2_is_streaming(vbq)) {
		mutex_lock(&cam_dev->op_lock);
		v4l2_subdev_call(&cam_dev->subdev, video, s_stream, 0);
		mutex_unlock(&cam_dev->op_lock);
	}

	clk_bulk_disable_unprepare(cam_dev->num_clks, cam_dev->clks);

	return 0;
}

static void mtk_camsv30_subsys_unhalt(struct mtk_cam_dev *cam_dev)
{
	if (cam_dev->camsys) {
		writel(0, cam_dev->camsys + 0x350);
		writel(0, cam_dev->camsys + 0x358);
		writel(0, cam_dev->camsys + 0x360);
		writel(0, cam_dev->camsys + 0x368);
		writel(0, cam_dev->camsys + 0x3bc);
		/*
		 * Clear exactly one clock gate: bit 13.
		 *
		 * Before this the CAMSV interrupt line never moved -- it sat at 23
		 * for an entire session while the sensor was streaming and the
		 * CSI-2 receiver kept counting packets.  Our CG_CON reads
		 * 0x0003ea3a, Android's live dump reads 0x0003da3a.  Those two are
		 * NOT one bit apart: 0x3ea3a ^ 0x3da3a == 0x3000, i.e. bit 13 is
		 * set for us and clear for Android while bit 12 is clear for us and
		 * set for Android.  So the previous revision, which cleared bit 12,
		 * was a no-op -- b426 proved it, the register still read 0x0003ea3a
		 * straight after the write.  b427 clears bit 13 and CG_CON does
		 * become 0x0003ca3a.
		 *
		 * The vendor driver goes further and clears all 32 bits on every
		 * clock enable ("Enable clock by hardcode: CAMSYS_CG_CLR =
		 * 0xffffffff", drivers/misc/mediatek/cameraisp/src/mt6853/
		 * camera_isp.c).  That is what the b421 experiment did: it did wake
		 * the block up and tripled the interrupt count, but it is not the
		 * state the hardware is meant to run in.
		 *
		 * CAMSYS_CG_SET (0x04) sets bits, CAMSYS_CG_CLR (0x08) clears them.
		 */
		writel(BIT(13), cam_dev->camsys + 0x08);
		dev_info(cam_dev->dev, "camsys CG_CON=%08x\n",
			 readl(cam_dev->camsys));
	}
	if (cam_dev->infracfg)
		writel(0x00600000, cam_dev->infracfg + 0x2a4);
}

static int mtk_camsv30_runtime_resume(struct device *dev)
{
	struct mtk_cam_dev *cam_dev = dev_get_drvdata(dev);
	struct mtk_cam_video_device *vdev = &cam_dev->vdev;
	const struct v4l2_pix_format_mplane *fmt = &vdev->format;
	struct vb2_queue *vbq = &vdev->vbq;
	struct mtk_cam_dev_buffer *buf, *buf_prev;
	int ret;
	unsigned long flags = 0;

	ret = clk_bulk_prepare_enable(cam_dev->num_clks, cam_dev->clks);
	if (ret) {
		dev_err(dev, "failed to enable clock:%d\n", ret);
		return ret;
	}

	mtk_camsv30_subsys_unhalt(cam_dev);

	if (vb2_is_streaming(vbq)) {
		mtk_camsv30_setup(cam_dev, fmt->width, fmt->height,
				  fmt->plane_fmt[0].bytesperline, vdev->fmtinfo->code);

		buf = list_first_entry_or_null(&cam_dev->buf_list,
					       struct mtk_cam_dev_buffer,
					       list);
		if (buf) {
			mtk_camsv30_update_buffers_add(cam_dev, buf);
			cam_dev->is_dummy_used = false;
		} else {
			mtk_camsv30_update_buffers_add(cam_dev, &cam_dev->dummy);
			cam_dev->is_dummy_used = true;
		}

		mtk_camsv30_cmos_vf_hw_enable(cam_dev, vdev->fmtinfo->packed);

		/* Stream on the sub-device */
		mutex_lock(&cam_dev->op_lock);
		ret = v4l2_subdev_call(&cam_dev->subdev, video, s_stream, 1);

		if (ret) {
			cam_dev->stream_count--;
			if (cam_dev->stream_count == 0)
				media_pipeline_stop(vdev->vdev.entity.pads);
		}
		mutex_unlock(&cam_dev->op_lock);

		if (ret)
			goto fail_no_stream;
	}

	return 0;

fail_no_stream:
	spin_lock_irqsave(&cam_dev->irqlock, flags);
	list_for_each_entry_safe(buf, buf_prev, &cam_dev->buf_list, list) {
		buf->daddr = 0ULL;
		list_del(&buf->list);
		vb2_buffer_done(&buf->v4l2_buf.vb2_buf, VB2_BUF_STATE_ERROR);
	}
	spin_unlock_irqrestore(&cam_dev->irqlock, flags);
	return ret;
}

static struct mtk_cam_hw_functions mtk_camsv30_hw_functions = {
	.mtk_cam_setup = mtk_camsv30_setup,
	.mtk_cam_update_buffers_add = mtk_camsv30_update_buffers_add,
	.mtk_cam_cmos_vf_hw_enable = mtk_camsv30_cmos_vf_hw_enable,
	.mtk_cam_cmos_vf_hw_disable = mtk_camsv30_cmos_vf_hw_disable,
};

static ssize_t mtk_camsv30_dbg_regs_read(struct file *file,
					 char __user *ubuf, size_t count,
					 loff_t *ppos)
{
	struct mtk_cam_dev *cam_dev = file->private_data;
	u32 imgo_xsize, imgo_ysize, imgo_stride, imgo_con;
	char buf[768];
	int n;

	if (*ppos)
		return 0;

	/*
	 * Read the IMG0 window at the offsets this SoC decodes, not at the
	 * MT8183 ones -- otherwise the dump reports whatever happens to live
	 * 8 bytes earlier and looks like the driver never wrote anything.
	 */
	if (cam_dev->mt6833) {
		imgo_xsize = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_XSIZE_6833);
		imgo_ysize = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_YSIZE_6833);
		imgo_stride = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_STRIDE_6833);
		imgo_con = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_CON_6833);
	} else {
		imgo_xsize = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_XSIZE);
		imgo_ysize = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_YSIZE);
		imgo_stride = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_STRIDE);
		imgo_con = mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_CON);
	}

	n = scnprintf(buf, sizeof(buf),
		      "module_en=%08x fmt_sel=%08x int_en=%08x int_st=%08x\n"
		      "sw_ctl=%08x clk_en=%08x pak=%08x\n"
		      "tg_sen_mode=%08x tg_vf_con=%08x tg_grab_pxl=%08x tg_grab_lin=%08x tg_path=%08x\n"
		      "imgo_base=%08x imgo_xsize=%08x imgo_ysize=%08x imgo_stride=%08x imgo_con=%08x\n"
		      "tg_inter_st=%08x tg_0x48=%08x\n"
		      "irqs=%u don=%u last_st=%08x last_inter_st=%08x\n"
		      "win=%x,%x,%x,%x (all zero = computed)\n",
		      mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN),
		      mtk_camsv30_read(cam_dev, CAMSV_FMT_SEL),
		      mtk_camsv30_read(cam_dev, CAMSV_INT_EN),
		      mtk_camsv30_read(cam_dev, CAMSV_INT_STATUS),
		      mtk_camsv30_read(cam_dev, CAMSV_SW_CTL),
		      mtk_camsv30_read(cam_dev, CAMSV_CLK_EN),
		      mtk_camsv30_read(cam_dev, CAMSV_PAK),
		      mtk_camsv30_tg_read(cam_dev, CAMSV_TG_SEN_MODE),
		      mtk_camsv30_tg_read(cam_dev, CAMSV_TG_VF_CON),
		      mtk_camsv30_tg_read(cam_dev, CAMSV_TG_SEN_GRAB_PXL),
		      mtk_camsv30_tg_read(cam_dev, CAMSV_TG_SEN_GRAB_LIN),
		      mtk_camsv30_tg_read(cam_dev, CAMSV_TG_PATH_CFG),
		      mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_BASE_ADDR),
		      imgo_xsize, imgo_ysize, imgo_stride, imgo_con,
		      mtk_camsv30_tg_read(cam_dev, 0x4c),
		      mtk_camsv30_tg_read(cam_dev, 0x48),
		      mtk6833_irq_n, mtk6833_don_n, mtk6833_last_st,
		      mtk6833_last_inter_st,
		      mtk6833_win_xsize, mtk6833_win_ysize,
		      mtk6833_win_stride, mtk6833_win_con);
	return simple_read_from_buffer(ubuf, count, ppos, buf, n);
}

static const struct file_operations mtk_camsv30_dbg_regs_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = mtk_camsv30_dbg_regs_read,
	.llseek = default_llseek,
};

static ssize_t mtk_camsv30_dbg_win_write(struct file *file,
					 const char __user *ubuf, size_t count,
					 loff_t *ppos)
{
	char buf[96];
	u32 x, y, st, c;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sscanf(buf, "%x %x %x %x", &x, &y, &st, &c) != 4)
		return -EINVAL;

	mtk6833_win_xsize = x;
	mtk6833_win_ysize = y;
	mtk6833_win_stride = st;
	mtk6833_win_con = c;
	return count;
}

static const struct file_operations mtk_camsv30_dbg_win_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = mtk_camsv30_dbg_win_write,
	.llseek = default_llseek,
};

/*
 * Raw register write, offset relative to the CAMSV base (0x000..0xffc).
 *
 * Most of the MT6833 values this driver writes were carried over from older
 * SoCs, and the only way to find out which of them actually matter is to try
 * something else on a live stream.  Cycling a kernel build through the phone
 * for every candidate is far too slow, so this lets a suspect value be
 * corrected from userspace and judged in the same boot:
 *
 *   echo "140 1430" > /sys/kernel/debug/mtk-camsv/poke   # TG_PATH_CFG
 *
 * Offsets are the absolute ones ``evcam peek``/the vendor's cam_regs.h use,
 * i.e. regs (which is base + 0x10) minus 0x10.
 */
static ssize_t mtk_camsv30_dbg_poke_write(struct file *file,
					  const char __user *ubuf, size_t count,
					  loff_t *ppos)
{
	struct mtk_cam_dev *cam_dev = file->private_data;
	void __iomem *base = (char __iomem *)cam_dev->regs - 0x10;
	char buf[96];
	u32 off, val;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sscanf(buf, "%x %x", &off, &val) != 2)
		return -EINVAL;
	if (off > 0xffc || (off & 3))
		return -EINVAL;

	writel(val, base + off);
	dev_info(cam_dev->dev, "poke %03x = %08x (read %08x)\n",
		 off, val, readl(base + off));
	return count;
}

static const struct file_operations mtk_camsv30_dbg_poke_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = mtk_camsv30_dbg_poke_write,
	.llseek = default_llseek,
};

static int mtk_camsv30_probe(struct platform_device *pdev)
{
	static const char * const clk_names[] = {
		"camsys_cam_cgpdn",
		"camsys_camtg_cgpdn",
		"camsys_camsv",
		"camsys_camsv1",
		"camsys_larb13",
		"camsys_larb14",
		"camsys_ccu_gals",
		"camsys_cam2mm_gals"
	};

	struct mtk_cam_dev *cam_dev;
	struct device *dev = &pdev->dev;
	int ret;
	int i;

	cam_dev = devm_kzalloc(dev, sizeof(*cam_dev), GFP_KERNEL);
	if (!cam_dev)
		return -ENOMEM;

	cam_dev->conf = of_device_get_match_data(dev);
	cam_dev->mt6833 = of_device_is_compatible(dev->of_node,
						  "mediatek,mt6833-camsv");
	if (!cam_dev->conf)
		return -ENODEV;

	cam_dev->dev = dev;
	dev_set_drvdata(dev, cam_dev);

	{
		void __iomem *base;

		/* MT6833 exposes CAMSV as one 0x1000 window: main registers at
		 * +0x10, the TG block at +0x120 and IMGO at +0x420. */
		base = devm_platform_ioremap_resource(pdev, 0);
		if (IS_ERR(base)) {
			dev_err(dev, "failed to map register base\n");
			return PTR_ERR(base);
		}
		cam_dev->regs = base + 0x10;
		cam_dev->regs_tg = base + 0x120;
		cam_dev->regs_img0 = base + 0x420;
	}

	cam_dev->num_clks = ARRAY_SIZE(clk_names);
	cam_dev->clks = devm_kcalloc(dev, cam_dev->num_clks,
				     sizeof(*cam_dev->clks), GFP_KERNEL);
	if (!cam_dev->clks)
		return -ENOMEM;

	for (i = 0; i < cam_dev->num_clks; ++i)
		cam_dev->clks[i].id = clk_names[i];

	ret = devm_clk_bulk_get(dev, cam_dev->num_clks, cam_dev->clks);
	if (ret) {
		dev_err(dev, "failed to get clocks: %i\n", ret);
		return ret;
	}

	cam_dev->camsys = NULL;
	cam_dev->infracfg = NULL;
	{
		struct device_node *np;

		np = of_parse_phandle(dev->of_node, "mediatek,camsys", 0);
		if (np) {
			cam_dev->camsys = devm_of_iomap(dev, np, 0, NULL);
			of_node_put(np);
		}
		np = of_parse_phandle(dev->of_node, "mediatek,infracfg", 0);
		if (np) {
			cam_dev->infracfg = devm_of_iomap(dev, np, 0, NULL);
			of_node_put(np);
		}
	}

	cam_dev->irq = platform_get_irq(pdev, 0);
	ret = devm_request_irq(dev, cam_dev->irq,
			       isp_irq_camsv30, 0,
			       dev_name(dev), cam_dev);
	if (ret != 0) {
		dev_err(dev, "failed to request irq=%d\n", cam_dev->irq);
		return -ENODEV;
	}

	cam_dev->hw_functions = &mtk_camsv30_hw_functions;

	spin_lock_init(&cam_dev->irqlock);

	/* initialise runtime power management */
	pm_runtime_set_autosuspend_delay(dev, MTK_CAMSV30_AUTOSUSPEND_DELAY_MS);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	//pm_runtime_get_sync(dev);

	/* Initialize the v4l2 common part */
	ret = mtk_cam_dev_init(cam_dev);
	if (!ret) {
		struct dentry *dir = debugfs_create_dir("mtk-camsv", NULL);

		debugfs_create_file("regs", 0400, dir, cam_dev,
				    &mtk_camsv30_dbg_regs_fops);
		debugfs_create_file("win", 0200, dir, cam_dev,
				    &mtk_camsv30_dbg_win_fops);
		debugfs_create_file("poke", 0200, dir, cam_dev,
				    &mtk_camsv30_dbg_poke_fops);
	}
	return ret;
}

static void mtk_camsv30_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_cam_dev *cam_dev = dev_get_drvdata(dev);

	mtk_cam_dev_cleanup(cam_dev);
	pm_runtime_put_autosuspend(dev);
	pm_runtime_disable(dev);

}

static const struct dev_pm_ops mtk_camsv30_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				pm_runtime_force_resume)
	SET_RUNTIME_PM_OPS(mtk_camsv30_runtime_suspend,
			   mtk_camsv30_runtime_resume, NULL)
};

static const struct of_device_id mtk_camsv30_of_ids[] = {
	{
		.compatible = "mediatek,mt8365-camsv",
		.data = &camsv30_conf,
	}, {
		.compatible = "mediatek,mt6833-camsv",
		.data = &camsv30_conf,
	},
	{}
};
MODULE_DEVICE_TABLE(of, mtk_camsv30_of_ids);

static struct platform_driver mtk_camsv30_driver = {
	.probe = mtk_camsv30_probe,
	.remove = mtk_camsv30_remove,
	.driver = {
		.name = "mtk-camsv-isp30",
		.of_match_table = mtk_camsv30_of_ids,
		.pm = &mtk_camsv30_pm_ops,
	}
};

module_platform_driver(mtk_camsv30_driver);

MODULE_DESCRIPTION("MediaTek CAMSV ISP3.0 driver");
MODULE_AUTHOR("Florian Sylvestre <fsylvestre@baylibre.com>");
MODULE_LICENSE("GPL");
