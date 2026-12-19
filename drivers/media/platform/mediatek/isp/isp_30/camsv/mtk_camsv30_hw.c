// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 BayLibre
 * Copyright (c) 2022 MediaTek Inc.
 */

#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/jiffies.h>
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
#include <linux/dma-mapping.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-dma-sg.h>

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
		/*
		 * 0x000b here, and 0x0807 was measured to be wrong for RAW10:
		 * with it IMGO_ERR stormed at 92k interrupts and PASS1_DONE
		 * stopped completely (don=0).  0x0807 is what the vendor uses for
		 * the byte-wide PDAF channel (0x438 = 0x08070280), so this field
		 * is format dependent.  With 0x000b the frame still completes at
		 * 22 fps and IMGO delivers a 1 MiB fragment, so this value is the
		 * closer of the two; the remaining error is elsewhere.
		 */
		sparams->imgo_stride = 0x000B0000;
		break;
	case MEDIA_BUS_FMT_SBGGR8_1X8:
	case MEDIA_BUS_FMT_SGBRG8_1X8:
	case MEDIA_BUS_FMT_SGRBG8_1X8:
	case MEDIA_BUS_FMT_SRGGB8_1X8:
		sparams->w_factor = 1;
		sparams->module_en_pak = 0x4;
		sparams->fmt_sel = 0x0;
		/*
		 * PAK must keep the golden vendor value 0x48 here.
		 *
		 * This field, not FMT_SEL, is what decides how the engine packs
		 * the samples.  It used to be overwritten with the placeholder 0x7
		 * (a value with no vendor reference behind it), and with that the
		 * DMA kept emitting 16-bit words holding RAW10 shifted left by six
		 * bits -- measured: every even byte a multiple of 64 and every
		 * 16-bit sample a multiple of 64, max >> 6 = 582.  Reading that as
		 * one byte per pixel yields a stream where only the top two bits of
		 * each sample survive.
		 *
		 * 0x48 is what the stock Android dump has in 0x04c, and it is the
		 * value the earlier working 8-bit capture ran with.
		 */
		sparams->pak = 0x48;
		/*
		 * 0x0807, not the 0x000b the wider formats use.  This is the only
		 * stride-format field in the whole driver with a vendor reference:
		 * the stock stack streams the byte-wide PDAF channel with
		 * 0x438 = 0x08070280 (low half 640 bytes per line).  It was once
		 * hardcoded here and then "fixed" to 0x000b by analogy with Bayer
		 * 10/12, which was a guess -- there is no CAMSV driver in the
		 * vendor tree to check either value against.
		 */
		sparams->imgo_stride = 0x08070000;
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
static bool mtk6833_fbc_switched;
static u32 mtk6833_last_st;
static u32 mtk6833_dbg_n;
/*
 * Interrupt storm guard.  A mis-sized FBC or a bogus DMA window can raise
 * tens of thousands of IMGO_ERR interrupts per second, which floods the
 * 115200 console with dev_info lines until the box is no longer reachable
 * -- writing the Android 636x3056 FBC_IMGO_CTL2 value onto a 4080x3072
 * window did exactly that.  A burst above MTK6833_STORM_LIMIT in one
 * second masks every source and logs why: the stream dies, the machine
 * stays alive and reachable.
 */
#define MTK6833_STORM_LIMIT	1000
static u32 mtk6833_storm_n;
static unsigned long mtk6833_storm_win;
static u32 mtk6833_storm_hits;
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

/*
 * Absolute-offset accessors.
 *
 * Everything above is relative to one of the three aliases (regs = +0x10,
 * regs_tg = +0x120, regs_img0 = +0x420), which is convenient for the generic
 * code but makes it very easy to land on the wrong register: writing "0x048"
 * through mtk_camsv30_write() actually hits 0x058, and "0x04c" hits 0x05c.
 * Several of the comments in this file are the wreckage of exactly that.  The
 * vendor-exact replay below therefore works in absolute block offsets, which
 * are the same numbers the Android dump uses.
 */
static void mtk_camsv30_abs_write(struct mtk_cam_dev *priv, u32 off, u32 value)
{
	writel(value, priv->base + off);
}

static u32 mtk_camsv30_abs_read(struct mtk_cam_dev *priv, u32 off)
{
	return readl(priv->base + off);
}

struct mt6833_camsv_reg {
	u16 off;
	u32 val;
};

/*
 * Vendor-exact CAMSV program, copied verbatim from a live Android CAMSV2
 * block (0x1a092000, DT node "camsv3") while the stock camera was previewing
 * the S5KJN1 636x3056 PDAF stream on VC1 / DT 0x30.
 *
 * Provenance: camera-ref/android-camsv2-stream.bin twice, one hour apart,
 * across a screen-off period.  Only words that both dumps agreed on are
 * listed; see tools/gen_camsv_prog.py.  Left out on purpose:
 *
 *   0x000 0x03c  frame counters                        0x010  MODULE_EN (driver owns)
 *   0x01c        INT_STATUS                0x134  TG_VF_CON (stream on/off)
 *   0x16c        TG_INTER_ST               0x1a8 0x1ac  per-frame runtime
 *   0x400        DMA_SOF_RSTSTAT           0x420  IMGO base (driver owns)
 *   0x800 0x804  CAMSV command queue       0xa04  FBC_IMGO_CTL2 (per-session)
 *
 * This table exists because every value this driver used to invent for these
 * offsets disagreed with the one block we know works:
 *
 *   - 0x030 CLK_EN was 0x8007, Android has 0x8005 (bit 1 is not set).
 *   - 0x04c PAK   was 0x6,    Android has 0x48.
 *   - 0x014 FMT_SEL was 0x1,  Android has 0x0 for this byte-wide stream.
 *   - 0x438 STRIDE was sparams.imgo_stride | bpl, i.e. a 0x000bxxxx format
 *     field lifted from the Bayer table.  Android reads 0x08070280: the low
 *     half is 640 bytes per line, the high half is 0x0807.  Neither half of
 *     that encoding appears anywhere in the vendor tree -- there is no CAMSV
 *     driver in it at all -- so it was guesswork.
 *   - 0x144 0x154 0x158 0x160 0x168 0x194 0x1b0 0x2d0 0x2e4 0x418 0x42c
 *     0x440 0x444 0x44c 0x51c..0x53c 0x760 0x774 0x7b4..0x7c4 0xa00 were
 *     never written by this driver at all, and FBC (0xa00) is enabled on the
 *     working stack.
 */
static const struct mt6833_camsv_reg mt6833_pdaf_prog[] = {
	{ 0x0010, 0x40000015 },	/* MODULE_EN */
	/*
	 * FMT_SEL.  The generated table dropped this because the capture tool
	 * kept only nonzero words, but 0 is the value the working stack has and
	 * the hardware reset value here reads 0x00000100 -- so leaving it out
	 * meant it was never written at all.
	 */
	{ 0x0014, 0x00000000 },
	{ 0x0018, 0x00021871 }, /* INT_EN: 0x31871 minus IMGO_ERR/OVERRUN b16/b17 */
	{ 0x002c, 0x00000010 },	/* IMGO_FBC */
	{ 0x0030, 0x00008005 },	/* CLK_EN */
	{ 0x0038, 0x01000000 },
	{ 0x0048, 0x00000002 },
	{ 0x004c, 0x00000048 },	/* PAK */
	{ 0x0130, 0x00012001 },	/* TG_SEN_MODE */
	{ 0x0138, 0x027c0000 },	/* TG_GRAB_PXL: 636 */
	{ 0x013c, 0x0bf00000 },	/* TG_GRAB_LIN: 3056 */
	{ 0x0144, 0x00001430 },
	{ 0x0154, 0x00000010 },
	{ 0x0158, 0x0fffffff },
	{ 0x0160, 0x001da83c },
	{ 0x0168, 0x027c0bf1 },
	{ 0x0194, 0x00000019 },
	{ 0x01b0, 0x00000001 },
	{ 0x02d0, 0x000e0010 },
	{ 0x02e4, 0x0000004a },
	{ 0x0418, 0x61000000 },	/* DMA special fun */
	{ 0x042c, 0x00800080 },
	{ 0x0430, 0x0000027f },	/* IMGO XSIZE: 640 - 1 */
	{ 0x0434, 0x00000bef },	/* IMGO YSIZE: 3056 - 1 */
	{ 0x0438, 0x08070280 },	/* IMGO STRIDE */
	{ 0x043c, 0x80000080 },	/* IMGO CON */
	{ 0x0440, 0x00400030 },	/* IMGO CON2 */
	{ 0x0444, 0x00200010 },	/* IMGO CON3 */
	{ 0x044c, 0x00800080 },
	{ 0x051c, 0x00800080 },	/* second DMA bank */
	{ 0x052c, 0x80000080 },
	{ 0x0530, 0x00800080 },
	{ 0x0534, 0x00800080 },
	{ 0x053c, 0x00800080 },
	{ 0x0760, 0xffff0000 },
	{ 0x0774, 0xffff0000 },
	{ 0x07b4, 0xffffffff },
	{ 0x07bc, 0xffffffff },
	{ 0x07c4, 0xffffffff },
	/*
	 * FBC_IMGO_CTL1: vendor value 0x8c00 at initialisation time.
	 *
	 * It must NOT be left at 0 here -- see the measured dmesg summary in
	 * mtk_camsv30_update_buffers_add(): with FBC already off during
	 * power-up, raising IMGO_EN produces SV_IMGO_ERR on every frame and
	 * PASS1_DON never fires (irq storm, 95233 interrupts/s, seq stuck at
	 * 0xffffffff).  With FBC at 0x8c00 the engine initialises cleanly.
	 *
	 * Compression is then turned off in update_buffers_add(), right
	 * before IMGO_EN goes up.  That combination is the only one measured
	 * to both stay alive and actually write pixels:
	 *
	 *   aa=25067520 (nothing written) with FBC on and MASK_DB_LOAD set
	 *   aa=12533760 (12.5 MB real pixels) with FBC off and MASK_DB_LOAD
	 *   clear, applied after the stream is running
	 */
	{ 0x0a00, 0x00008c00 },	/* FBC_IMGO_CTL1: vendor init value */
};

/*
 * Replay the table above instead of the hand-built MT6833 sequence.
 *
 * Default on: the hand-built sequence has never delivered a byte, and this is
 * the only CAMSV configuration we have that is known to work, because it is
 * the one running on the stock stack.
 *
 *   mtk_camsv30_hw.camsv_vendor_exact=0   on the kernel command line to go back
 */
static bool camsv_vendor_exact __read_mostly = true;
module_param(camsv_vendor_exact, bool, 0644);
MODULE_PARM_DESC(camsv_vendor_exact,
		 "Replay the vendor CAMSV program captured from Android (default: 1)");

/*
 * Run the MT6833 IMGO_RST_TRIG / SW_RST sequence before programming.
 *
 * Default off: it leaves CAMSV_IMGO_RST_ST (bit1) set forever, which parks
 * the DMA engine in reset, while the stock stack keeps SW_CTL at 0.  See the
 * long note at the call site in mtk_camsv30_setup().
 */
static bool camsv_imgo_rst __read_mostly;
module_param(camsv_imgo_rst, bool, 0644);
MODULE_PARM_DESC(camsv_imgo_rst,
		 "Reset IMGO before programming (default: 0, matches the vendor)");

static void mt6833_camsv_replay(struct mtk_cam_dev *cam_dev, u32 w, u32 h,
				u32 bpl, const struct mtk_cam_sparams *sparams)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mt6833_pdaf_prog); i++) {
		u32 off = mt6833_pdaf_prog[i].off;
		u32 val = mt6833_pdaf_prog[i].val;

		if (off == 0x0010) {
			/*
			 * IMGO_EN (bit 4) has to wait for a destination address.
			 * setup() runs at REQBUFS time, when the base is still 0, and
			 * an enabled IMGO pointed at 0 latches an error that never
			 * clears.  mtk_camsv30_update_buffers_add() sets the bit once
			 * the buffer is known, which is the only ordering that works.
			 */
			val &= ~BIT(4);
		} else if (off == 0x0138 || off == 0x013c || off == 0x0430 ||
			   off == 0x0434 || off == 0x0438 || off == 0x0168) {
			/*
			 * Window registers stay format-derived: the captured values
			 * describe 636x3056 byte-wide.  Negotiating exactly that
			 * reproduces them bit for bit (see the ALIGN below), while
			 * a wider format still gets a coherent window instead of a
			 * 640-byte stride under a 4080-pixel TG.
			 *
			 * 0x0168 belongs here too -- see the write below.
			 */
			continue;
		}

		mtk_camsv30_abs_write(cam_dev, off, val);
	}

	mtk_camsv30_abs_write(cam_dev, 0x0138, (w * sparams->w_factor) << 16);
	mtk_camsv30_abs_write(cam_dev, 0x013c, h << 16);
	/*
	 * IMGO XSIZE is the number of *pixels* per line minus one, not the
	 * 16-byte-aligned line stride minus one.  The two only coincide when
	 * the width is a multiple of 16 (4080, 3264, 2304, 1920 all are).  For
	 * the IMX355 1640x1232 binned mode the stride is padded to 1648, and
	 * writing XSIZE=1647 makes the engine drop every other line: only 616
	 * rows land in memory and all of them carry the same Bayer row phase.
	 * Measured live: poking 0x0430 from 1647 to 1639 restores all 1232
	 * rows with alternating row parity without touching anything else.
	 */
	mtk_camsv30_abs_write(cam_dev, 0x0430, (w * sparams->w_factor) - 1U);
	mtk_camsv30_abs_write(cam_dev, 0x0434, h - 1U);
	mtk_camsv30_abs_write(cam_dev, 0x0438, sparams->imgo_stride | bpl);

		/*
		 * The replay table was captured from a stream running in the
		 * engine's 8-bit mode -- it carries 0x014 = 0 and 0x04c = 0x48,
		 * which is exactly why the DMA delivered one byte per pixel even
		 * though the media bus said 10 bits.  The geometry writes just
		 * above already come from the negotiated format, so the pixel
		 * format has to follow it as well; otherwise every consumer reads
		 * the buffer as 16-bit samples and pairs up neighbouring pixels.
		 *
		 * Offsets are absolute: FMT_SEL lives at 0x014 and PAK at 0x04c in
		 * this block's map (the same numbers the Android dump uses).
		 */
		mtk_camsv30_abs_write(cam_dev, 0x0014, sparams->fmt_sel);
		mtk_camsv30_abs_write(cam_dev, 0x004c, sparams->pak);

	/*
	 * 0x0168 encodes (width << 16) | (height + 1).  The captured value
	 * 0x027c0bf1 is (636 << 16) | 3057, and leaving it there while the
	 * negotiated geometry is 4080x3072 makes TG count 636 pixels per line.
	 *
	 * That is directly observable: 0x0160 is TG_FRMSIZE_ST, the running
	 * pixel count, and it read 0x001da83c = 636*3056-4 before this write
	 * and 0x00bf3ffc = 4080*3072-4 after -- i.e. TG had been parsing a
	 * 4080-wide stream as 636-wide the whole time.
	 */
	mtk_camsv30_abs_write(cam_dev, 0x0168,
			      ((w * sparams->w_factor) << 16) | (h + 1));

dev_info(cam_dev->dev,
		 "vendor-exact CAMSV replay: %u registers, 0x014=%08x 0x04c=%08x 0x030=%08x 0x438=%08x\n",
		 (unsigned int)ARRAY_SIZE(mt6833_pdaf_prog),
		 mtk_camsv30_abs_read(cam_dev, 0x014),
		 mtk_camsv30_abs_read(cam_dev, 0x04c),
		 mtk_camsv30_abs_read(cam_dev, 0x030),
		 mtk_camsv30_abs_read(cam_dev, 0x0438));
}

static void mtk_camsv30_update_buffers_add(struct mtk_cam_dev *cam_dev,
					   struct mtk_cam_dev_buffer *buf)
{
	mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_BASE_ADDR, buf->daddr);

	/*
	 * 0x02c IMGO_FBC.  Android streams with 0x10 here, not 0x1; the old
	 * value was a guess and 0x10 is what the working block reads.
	 */
	mtk_camsv30_write(cam_dev, CAMSV_IMGO_FBC, cam_dev->mt6833 ? 0x10U : 0x1U);

	if (cam_dev->mt6833) {
		/*
		 * Only now is there somewhere for IMGO to write.  Drop whatever
		 * error the previous frame left latched, then enable the DMA.
		 *
		 * FBC_IMGO_CTL1 is deliberately left at the vendor value 0x8c00
		 * here -- see the switch in isp_irq_camsv30().  Writing 0x0c00
		 * at this point (b594) deadlocks exactly like writing 0 did:
		 * IMGO_ERR the instant IMGO_EN rises, don=0, irqs=96259.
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

	dev_info(cam_dev->dev,
		 "setup: mbus=0x%04x w=%u h=%u bpl=%u fmt_sel=%08x pak=%08x mstride=%08x\n",
		 mbus_fmt, w, h, bpl, sparams.fmt_sel, sparams.pak,
		 sparams.imgo_stride);

	if (pm_runtime_get_sync(cam_dev->dev) < 0) {
		dev_err(cam_dev->dev, "failed to get pm_runtime\n");
		return;
	}

	/* Fresh picture for the per-stream irq diagnostics. */
	mtk6833_irq_n = 0;
	mtk6833_don_n = 0;
	mtk6833_dbg_n = 0;
	mtk6833_fbc_switched = false;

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
	 * MT6833 CAMSV soft reset -- OFF by default.
	 *
	 * CAMSV_SW_CTL bit1 is CAMSV_IMGO_RST_ST, and this very header's own
	 * note on a previous mis-mapped SW_CTL spells out the consequence:
	 * "IMGO stays in reset and the DMA writes nothing".
	 *
	 * Measured on b577 with the block clocked (CG_CON = 0x0003da3a, the
	 * vendor value) and the stream running:
	 *
	 *   - the trigger sequence below completes: no "reset never reported
	 *     done" warning is ever printed, i.e. the poll does reach 0x3,
	 *   - after writing SW_RST (0x4) and then 0x0, SW_CTL still reads
	 *     0x00000002, and it stays there for the whole session,
	 *   - neither 0x0 nor 0x4 nor 0x2 clears it -- the bit is sticky.
	 *
	 * Meanwhile the same register on the stock stack reads 0x00000000
	 * while streaming, i.e. the vendor never resets IMGO this way at all;
	 * its CAMSV is programmed straight from user space through the mmap
	 * register window.  So the sequence was our own invention, it left the
	 * DMA engine parked in reset, and that is exactly the "frame fully
	 * received (0x1a8 = 636*3056) but IMGO never writes" symptom.
	 *
	 * Keep it reachable behind a parameter for A/B, but do not run it by
	 * default:
	 *
	 *   mtk_camsv30_hw.camsv_imgo_rst=1
	 */
	if (cam_dev->mt6833) {
		if (camsv_imgo_rst) {
			unsigned int poll = 0;

			mtk_camsv30_write(cam_dev, CAMSV_SW_CTL_6833, 0x0U);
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
			/* Leave SW_CTL exactly as the vendor stack keeps it. */
			mtk_camsv30_write(cam_dev, CAMSV_SW_CTL_6833, 0x0U);
		}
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
		/*
		 * IMGO_ERR (bit16) and IMGO_OVERRUN (bit17) are deliberately
		 * excluded: 0x00031871 carries both, and with the window still
		 * mismatched (1 byte out per pixel against an 8160-byte stride)
		 * IMGO raises the error on every frame.  Measured on b595 that is
		 * 104451 interrupts against 15 PASS1_DONs, and the storm wedged
		 * the whole board -- the serial console stopped answering.
		 *
		 * The error itself is already fully understood and is not
		 * actionable from the interrupt path, so the bits are dropped
		 * here and PASS1_DON alone drives buffer completion.
		 */
		int_en = 0x00021871;
	mtk_camsv30_write(cam_dev, CAMSV_INT_EN, int_en);

	if (cam_dev->mt6833 && camsv_vendor_exact) {
		/*
		 * Vendor-exact replay of the program the stock Android stack
		 * runs on this block.  The soft reset above has already cleared
		 * SW_CTL, INT_EN is part of the table, and TG_VF_CON (0x134) is
		 * deliberately left to the stream on/off handshake.
		 *
		 * The line stride is rounded up to 16 bytes, which is what turns
		 * a negotiated 636 into the 640 the vendor window actually uses
		 * (XSIZE 639, STRIDE 0x08070280).
		 */
		mt6833_camsv_replay(cam_dev, w, h, ALIGN(bpl, 16), &sparams);
	} else if (cam_dev->mt6833) {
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
		/* XSIZE is width-1, not stride-1; see mt6833_camsv_replay(). */
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_XSIZE_6833,
				       (w * sparams.w_factor) - 1U);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_YSIZE_6833, h - 1U);
		/*
		 * Stride high half.  This used to be the literal 0x08070000, taken
		 * from a vendor snapshot of the 636x3056 PDAF stream, which is a
		 * byte-based data type.  For raw Bayer the vendor's own value is
		 * 0x000B0000 (see fmt_to_sparams()), and a live vendor dump of a
		 * 4080x3072 raw-10 stream reads exactly 0x000b1fe0 there -- so the
		 * high half is per-format, not a constant.  Take it from the format.
		 */
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_STRIDE_6833,
				       sparams.imgo_stride | bpl);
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
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_XSIZE_6833,
				       (w * sparams.w_factor) - 1U);
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_YSIZE_6833, h - 1U);
		/* Stride high half: see the note on the first copy above. */
		mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_STRIDE_6833,
				       sparams.imgo_stride | bpl);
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

        if (cam_dev->mt6833) {
                /*
                 * DB_EN (MODULE_EN b30) must be clear.
                 *
                 * With it set, every CTL/DMA write -- IMGO base, XSIZE/YSIZE/
                 * STRIDE, IMGO_CON, CTL_EN -- only lands in the staging page.
                 * A separate load event is needed to copy staging into the
                 * copy the hardware actually reads, and nothing in this driver
                 * ever generates one.  The DMA therefore always ran with a
                 * base and window of zero, which is why IMGO never wrote a
                 * byte and no PASS1_DONE was ever raised, no matter what the
                 * registers were set to.
                 *
                 * The vendor value 0x40000015 keeps b30 set because Android's
                 * HAL drives the load from the command queue once per frame
                 * (libccd's per-frame SUB table).  We have no such producer,
                 * so the configuration has to be applied immediately.
                 *
                 * Measured on b584 with this bit cleared: PASS1_DONE went from
                 * 0 to ~22 per second and V4L2 started delivering buffers.
                 *
                 * mt6895's cam_cap.c does the same thing explicitly:
                 *   cam_clr(CAMSV_MODULE_EN, CAMSV_MODULE_EN_DB_EN);
                 * and then selects DB_LOAD_SRC b29:28 = 2.
                 */
                mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN,
                                  mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN) & ~BIT(30));
                mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN,
                                  (mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN) &
                                   ~GENMASK(29, 28)) | (2U << 28));

                /*
                 * DCIF_SET.MASK_DB_LOAD (0x058 bit 7) must be clear.
                 *
                 * Two independent sources agree on this register:
                 *
                 *   vendor mt6853 map: CAMSV_REG_DCIF_SET(module)
                 *                      = isp_devs[module].regs + 0x0058
                 *   mt6895 cam_cap.c : cam_clr(CAMSV_DCIF_SET,
                 *                              CAMSV_DCIF_SET_MASK_DB_LOAD)
                 *                      where MASK_DB_LOAD = BIT(7)
                 *
                 * This block powers up with bit 7 SET -- measured
                 * 0x00000080 -- while the working Android stack streams with
                 * 0x00000000.  MASK_DB_LOAD gates the double-buffer load, so
                 * leaving it set blocks exactly the staging->live copy that
                 * clearing DB_EN above is supposed to make automatic.  That
                 * is consistent with everything else observed here: TG runs
                 * (PASS1_DON at frame rate, TG_FRMSIZE_ST reaching
                 * 4080*3072-4) while IMGO never emits a single byte on the
                 * bus, because its base and window were never loaded.
                 *
                 * Writing 0 to it at runtime does stick, but does not help:
                 * the load decision is made at frame start, so it has to be
                 * cleared here, before the stream is armed.
                 */
                mtk_camsv30_abs_write(cam_dev, 0x0058, 0x00000000);

                /*
                 * CQ/frame-header DMA base (absolute 0x0804).
                 *
                 * The CAMSV block still writes two status words per frame
                 * (at offsets 0x00 and 0x30) to the address programmed in
                 * 0x0804 even though this driver does not enable the CQ
                 * engine (0x0800 stays 0).  Android programs 0x0804 with
                 * its CQ ring base (0xfdc80000).  With the register left
                 * at its reset value of 0, every frame performed a write
                 * to IOVA 0 and raised an IOMMU translation fault
                 * (master larb13 port6, fault type 0x12).  Point it at a
                 * private coherent scratch page so the writes stay mapped
                 * and harmless.
                 */
                mtk_camsv30_abs_write(cam_dev, 0x0804,
                                      (u32)cam_dev->scratch_dma);
        }

	pm_runtime_put_autosuspend(cam_dev->dev);
}

static irqreturn_t isp_irq_camsv30(int irq, void *data)
{
	struct mtk_cam_dev *cam_dev = (struct mtk_cam_dev *)data;
	struct mtk_cam_dev_buffer *buf;
	unsigned long flags = 0;
	unsigned int irq_status;

        /*
         * After stream-off the engine still drains the tail of the frame
         * that was in flight, but the buffers (and the dummy) are being
         * torn down.  Refuse to touch the tracking lists once streaming
         * is off: otherwise the tail interrupt re-programs the freed
         * dummy IOVA and the DMA scribbles freed memory.
         *
         * But DO acknowledge the latch.  Without the write-back the status
         * register stays set, the IRQ line stays asserted and this handler
         * re-enters forever -- the storm freezes the whole machine with no
         * panic and no trace (seen on b674: desktop and SSH dead after the
         * first front-camera stream close).  Clearing the latch is enough;
         * do NOT mask INT_EN here, because this guard also catches the
         * spurious latch raised between VF enable and stream-on, and a mask
         * there leaves the whole stream without interrupts (seen on b675).
         */
        if (!READ_ONCE(cam_dev->streaming)) {
                static unsigned int tail_n;

                irq_status = mtk_camsv30_read(cam_dev, CAMSV_INT_STATUS);
                if (irq_status)
                        mtk_camsv30_write(cam_dev, CAMSV_INT_STATUS,
                                          irq_status);
                if (tail_n < 4) {
                        tail_n++;
                        dev_info(cam_dev->dev,
                                 "tail irq outside streaming: st=%08x (n=%u)\n",
                                 irq_status, tail_n);
                }
                return IRQ_HANDLED;
        }

	spin_lock_irqsave(&cam_dev->irqlock, flags);

	irq_status = mtk_camsv30_read(cam_dev, CAMSV_INT_STATUS);
	mtk6833_irq_n++;
	mtk6833_last_st = irq_status;

	if (time_after(jiffies, mtk6833_storm_win)) {
		if (mtk6833_storm_n > MTK6833_STORM_LIMIT) {
			mtk6833_storm_hits++;
			mtk_camsv30_write(cam_dev, CAMSV_INT_EN, 0);
			dev_err(cam_dev->dev,
				"irq storm: %u in 1s, INT_EN masked (hit %u, last st=%08x)\n",
				mtk6833_storm_n, mtk6833_storm_hits,
				mtk6833_last_st);
		}
		mtk6833_storm_n = 0;
		mtk6833_storm_win = jiffies + HZ;
	}
	mtk6833_storm_n++;
	mtk6833_last_inter_st = mtk_camsv30_tg_read(cam_dev, 0x04c);
	if (irq_status & (cam_dev->mt6833 ? CAMSV_IRQ_PASS1_DON_MT6833 :
			  CAMSV_IRQ_PASS1_DON)) {
		mtk6833_don_n++;

		/*
		 * Switch FBC_IMGO_CTL1 from 0x8c00 to 0x0c00 once the engine is
		 * demonstrably transferring -- i.e. on the first PASS1_DON.
		 *
		 * 0x8c00 is bit15 (FBC_EN) | bit11 | bit10, and that combination
		 * runs but writes nothing (every buffer stayed at the 0xAA fill).
		 * 0x0c00 drops FBC_EN and keeps bits 11/10, which are mandatory:
		 * with them clear (0x0000) IMGO_ERR fires the moment IMGO_EN goes
		 * up, PASS1_DON never arrives and the console drowns in 95k
		 * interrupts/s.
		 *
		 * The timing matters as much as the value.  Doing this before
		 * IMGO_EN (b590/b594) or before the engine has run at all
		 * deadlocks; doing it here reproduces the one arrangement that
		 * produced real pixels (aa=12533760, head=121112111211...).
		 */
		if (cam_dev->mt6833 && !mtk6833_fbc_switched) {
			mtk6833_fbc_switched = true;
			mtk_camsv30_abs_write(cam_dev, 0x0a00, 0x00000c00);
			dev_info(cam_dev->dev,
				 "FBC_IMGO_CTL1 -> 0x0c00 after first PASS1_DON\n");
		}
	}
	{
		static u32 dbg_last;
		/*
		 * The old gate was dbg_n < 40 with dbg_n static for the whole
		 * boot, so after the first forty interrupts nothing was ever
		 * printed again -- "no irq log" said nothing about whether
		 * pass-1-done was arriving.  Sample instead: every 128th
		 * interrupt unconditionally, plus the first few status
		 * changes.  mtk6833_irq_n/don_n are reset in setup(), so each
		 * stream starts a fresh picture.
		 */
		if ((mtk6833_irq_n & 0x3ff) == 1 || mtk6833_dbg_n < 8) {
			dev_info(cam_dev->dev,
				 "csirq#%u st=%08x don=%u tg=%08x mod=%08x pak=%08x base=%08x seq=%u\n",
				 mtk6833_irq_n, irq_status, mtk6833_don_n,
				 mtk_camsv30_tg_read(cam_dev, 0x04c),
				 mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN),
				 mtk_camsv30_read(cam_dev, CAMSV_PAK),
				 mtk_camsv30_img0_read(cam_dev,
						       CAMSV_IMGO_SV_BASE_ADDR),
				 cam_dev->sequence);
			dbg_last = irq_status;
			mtk6833_dbg_n++;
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
				buf->v4l2_buf.sequence = cam_dev->buf_seq++;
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
		 * Two bits differ between our CG_CON and the vendor's, and they
		 * point in opposite directions:
		 *
		 *   ours (before)  0x0003ea3a   bit13 = 1, bit12 = 0
		 *   vendor (live)  0x0003da3a   bit13 = 0, bit12 = 1
		 *
		 * so 0x3ea3a ^ 0x3da3a == 0x3000 covers both.  Bit 13 is
		 * CLK_CAM_M_CCU0 and stock leaves it gated, which is why clearing
		 * it here is right.  Bit 12 is CLK_CAM_M_CAMSV3 -- this very block
		 * (clk-mt6833-cam_m.c: GATE_CAM_M(CLK_CAM_M_CAMSV3, "cam_m_camsv3",
		 * "cam_ck", 12)) -- and stock has it *ungated*.
		 *
		 * An earlier revision cleared bit 12 instead of setting it and
		 * observed no change, correctly, because bit 12 was already 0;
		 * that was read as "bit 12 does not matter" rather than "this
		 * write goes the wrong way".  Measured on b576 with the stream
		 * running:
		 *
		 *   python3 cs.py 1a000000 4 -w 4=1000    -> CG_CON 0003da3a
		 *
		 * i.e. writing CG_SET with bit 12 reproduces the vendor value
		 * exactly.  CG_SET (0x04) sets bits, CG_CLR (0x08) clears them.
		 *
		 * Note this is a second source of the gate: the driver already
		 * enables "camsys_camsv" through clk_bulk_prepare_enable(), yet
		 * the gate still reads shut, so whatever the clock framework
		 * computes for that id does not land on this hardware bit.
		 */
		writel(BIT(13), cam_dev->camsys + 0x08);
		writel(BIT(12), cam_dev->camsys + 0x04);
		dev_info(cam_dev->dev, "camsys CG_CON=%08x (vendor 0003da3a)\n",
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
		      "win=%x,%x,%x,%x (all zero = computed)\n"
		      "scratch_dma=%pad cq_base_804=%08x cq_en_800=%08x\n",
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
		      mtk6833_win_stride, mtk6833_win_con,
		      &cam_dev->scratch_dma,
		      mtk_camsv30_abs_read(cam_dev, 0x0804),
		      mtk_camsv30_abs_read(cam_dev, 0x0800));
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

/*
 * /sys/kernel/debug/mtk-camsv/peek
 *
 *   write "1"  point IMGO at the coherent dummy buffer and enable it
 *   read       dump that buffer's head
 *
 * Why this exists: 0x1a8 counts the bytes transferred within the current
 * frame.  Polled in a loop it climbs 878952 -> 544416 -> 163452 -> 1943616 and
 * wraps, and 1943616 == 636 * 3056 exactly -- a whole frame of data moves every
 * frame.  Yet the v4l2 buffers read as all zero.
 *
 * Every user-space route to that memory is closed on this board: arm64
 * ioremap()/memremap() refuse RAM, devmem_is_allowed() rejects System RAM (the
 * buffer sits at physical 0x1_0950_0000, past 4 GiB), /proc/kcore does not
 * exist, and VIDIOC_EXPBUF returns EINVAL because this memops has no dmabuf
 * ops.  Going through vb2 from here is not safe either -- vb2_plane_cookie()
 * faults on a buffer taken off cam_dev->buf_list.
 *
 * So use cam_dev->dummy instead: mtk_cam_vb2_queue_setup() already allocates
 * it with dma_alloc_coherent(), so dummy.fhaddr is a CPU address that needs no
 * sync and no translation.  Pointing IMGO there makes the engine write into
 * memory we can simply read.
 */
static int mtk_camsv30_dbg_peek_show(struct seq_file *s, void *unused)
{
	struct mtk_cam_dev *cam_dev = s->private;
	const u8 *p;
	unsigned int i, nz = 0, nzw = 0;

	seq_printf(s, "dummy_iova=%pad cpu=%px size=%u used=%d\n",
		   &cam_dev->dummy.daddr,
		   (void *)(unsigned long)cam_dev->dummy.fhaddr,
		   cam_dev->dummy_size, cam_dev->is_dummy_used);
	seq_printf(s, "imgo_base=%08x module_en=%08x\n",
		   mtk_camsv30_img0_read(cam_dev, CAMSV_IMGO_SV_BASE_ADDR),
		   mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN));

	/*
	 * The 0x0500 bank is a second DMA window in this block.  The golden
	 * vendor table only ever writes its FIFO/burst fields (0x051c, 0x052c,
	 * 0x0530, 0x0534, 0x053c) and never a base address, so an engine fed
	 * from here would DMA to whatever those registers happen to hold.  That
	 * is a candidate for the recurring
	 *   mtk-iommu: fault ... iova=0xfe000012 ... (larb=0 port=6) write
	 * which only appears while streaming and corrupted kernel memory
	 * badly enough to produce "Bad page map" in the soft IPA process.
	 */
	seq_printf(s, "bank2=%08x %08x %08x %08x %08x %08x %08x %08x\n",
		   mtk_camsv30_abs_read(cam_dev, 0x0500),
		   mtk_camsv30_abs_read(cam_dev, 0x0504),
		   mtk_camsv30_abs_read(cam_dev, 0x0508),
		   mtk_camsv30_abs_read(cam_dev, 0x050c),
		   mtk_camsv30_abs_read(cam_dev, 0x0510),
		   mtk_camsv30_abs_read(cam_dev, 0x0514),
		   mtk_camsv30_abs_read(cam_dev, 0x0518),
		   mtk_camsv30_abs_read(cam_dev, 0x051c));

	if (!cam_dev->dummy.fhaddr || !cam_dev->dummy_size) {
		seq_puts(s, "no dummy buffer (run VIDIOC_REQBUFS first)\n");
		return 0;
	}

	p = (const u8 *)(unsigned long)cam_dev->dummy.fhaddr;
	for (i = 0; i < 64; i++)
		if (p[i])
			nz++;
	seq_printf(s, "first64_nonzero=%u\nhead:", nz);
	for (i = 0; i < 64; i++)
		seq_printf(s, " %02x", p[i]);
	seq_putc(s, '\n');

	for (i = 0; i < PAGE_SIZE / 4; i++)
		if (((const u32 *)p)[i])
			nzw++;
	seq_printf(s, "page_nonzero_words=%u/%u\n", nzw,
		   (unsigned int)(PAGE_SIZE / 4));
	return 0;
}

static ssize_t mtk_camsv30_dbg_peek_write(struct file *file,
					  const char __user *ubuf, size_t count,
					  loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct mtk_cam_dev *cam_dev = m->private;
	char c;

	if (count < 1)
		return count;
	if (get_user(c, ubuf))
		return -EFAULT;
	if (c != '1')
		return -EINVAL;
	if (!cam_dev->dummy.fhaddr || !cam_dev->dummy_size)
		return -ENOMEM;

	mtk_camsv30_img0_write(cam_dev, CAMSV_IMGO_SV_BASE_ADDR,
			       cam_dev->dummy.daddr);
	/*
	 * Shrink the line to the real one before enabling the DMA.  The vendor
	 * window is 640 bytes per line, and 640 * 3056 = 1,955,840 runs 12 KiB
	 * past dummy_size (1,943,616 = 636 * 3056).  With stride 636 the engine
	 * lands exactly inside the allocation.
	 */
	mtk_camsv30_abs_write(cam_dev, 0x0430, 636 - 1);
	mtk_camsv30_abs_write(cam_dev, 0x0438, 0x08070000 | 636);
	mtk_camsv30_write(cam_dev, CAMSV_MODULE_EN,
			  mtk_camsv30_read(cam_dev, CAMSV_MODULE_EN) | BIT(4));
	dev_info(cam_dev->dev, "peek: IMGO -> dummy %pad (stride 636)\n",
		 &cam_dev->dummy.daddr);
	return count;
}

static int mtk_camsv30_dbg_peek_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_camsv30_dbg_peek_show, inode->i_private);
}

static const struct file_operations mtk_camsv30_dbg_peek_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv30_dbg_peek_open,
	.read = seq_read,
	.write = mtk_camsv30_dbg_peek_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * iovachk -- resolve an arbitrary IOVA through the IOMMU domain this device
 * belongs to.
 *
 * Both engines are stuck at "IMGO never writes a byte and never issues a bus
 * transaction".  One explanation nobody has tested is that the IOVA handed to
 * IMGO (0xff000000, from the vendor ISP_ION_MAP_PA path) is simply not present
 * in the domain the hardware walks.  A DMA aimed at an unmapped IOVA normally
 * faults, but this IOMMU's fault IRQ (14016000.iommu, IRQ 138) has counted 0
 * for the whole bring-up, so a silent miss cannot be ruled out by that alone.
 *
 * CAMSV sits on larb13 and CAM_A on larb16, and the mainline iommu node lists
 * both in mediatek,larbs, so they resolve in the same domain -- querying a
 * CAM_A IOVA from here is valid.
 *
 *   echo ff000000 > iovachk
 *   cat iovachk
 */
static unsigned long mtk_camsv30_dbg_iova;
static phys_addr_t mtk_camsv30_dbg_phys;
static unsigned int mtk_camsv30_dbg_plen = 256;

/*
 * Dump memory the hardware is supposed to have written.
 *
 * Everything userspace tried so far reads through the driver's own mmap,
 * whose cache state is unknown, and VIDIOC_EXPBUF returns EINVAL so there is
 * no dma_buf to sync either.  Reading from ring 0 settles the question that
 * actually matters: did IMGO put any byte into that buffer?
 *
 * memremap() is used rather than ioremap() because the target is System RAM
 * (a CMA buffer) and ioremap() refuses RAM on arm64.
 */
static void mtk_camsv30_dump_phys(struct seq_file *s, phys_addr_t pa,
				  unsigned int len)
{
	phys_addr_t start = pa & PAGE_MASK;
	unsigned int off = pa - start, span, i, nz = 0;
	u8 *base, *p;

	span = PAGE_ALIGN(off + len);
	base = memremap(start, span, MEMREMAP_WB);
	if (!base) {
		seq_puts(s, "  memremap failed\n");
		return;
	}

	p = base + off;
	for (i = 0; i < len; i++)
		if (p[i])
			nz++;

	seq_printf(s, "  nonzero=%u/%u\n", nz, len);
	for (i = 0; i < len; i += 16) {
		seq_printf(s, "  %012llx %*ph\n",
			   (unsigned long long)(pa + i), 16, p + i);
	}

	memunmap(base);
}

static int mtk_camsv30_dbg_iovachk_show(struct seq_file *s, void *unused)
{
	struct mtk_cam_dev *cam_dev = s->private;
	struct iommu_domain *dom;
	phys_addr_t pa;

	dom = iommu_get_domain_for_dev(cam_dev->dev);
	seq_printf(s, "dev=%s domain=%px\n", dev_name(cam_dev->dev), dom);
	if (!dom) {
		seq_puts(s, "no iommu domain bound to this device\n");
		return 0;
	}
	seq_printf(s, "iova=%#lx\n", mtk_camsv30_dbg_iova);
	pa = iommu_iova_to_phys(dom, (dma_addr_t)mtk_camsv30_dbg_iova);
	seq_printf(s, "phys=%pa  %s\n", &pa, pa ? "MAPPED" : "NOT MAPPED");
	if (pa)
		mtk_camsv30_dump_phys(s, pa, 64);
	return 0;
}

static int mtk_camsv30_dbg_physpeek_show(struct seq_file *s, void *unused)
{
	unsigned int len = mtk_camsv30_dbg_plen;

	if (!len || len > 4096)
		len = 256;
	seq_printf(s, "phys=%pa len=%u\n", &mtk_camsv30_dbg_phys, len);
	mtk_camsv30_dump_phys(s, mtk_camsv30_dbg_phys, len);
	return 0;
}

static ssize_t mtk_camsv30_dbg_iovachk_write(struct file *file,
					     const char __user *ubuf,
					     size_t count, loff_t *ppos)
{
	char buf[32];
	unsigned long v;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%lx", &v) != 1)
		return -EINVAL;
	mtk_camsv30_dbg_iova = v;
	return count;
}

static ssize_t mtk_camsv30_dbg_physpeek_write(struct file *file,
					      const char __user *ubuf,
					      size_t count, loff_t *ppos)
{
	char buf[64];
	unsigned long long v;
	unsigned int n = 0;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%llx %u", &v, &n) < 1)
		return -EINVAL;
	mtk_camsv30_dbg_phys = (phys_addr_t)v;
	if (n)
		mtk_camsv30_dbg_plen = n;
	return count;
}

static int mtk_camsv30_dbg_iovachk_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_camsv30_dbg_iovachk_show, inode->i_private);
}

static int mtk_camsv30_dbg_physpeek_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_camsv30_dbg_physpeek_show, inode->i_private);
}

static const struct file_operations mtk_camsv30_dbg_iovachk_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv30_dbg_iovachk_open,
	.read = seq_read,
	.write = mtk_camsv30_dbg_iovachk_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static const struct file_operations mtk_camsv30_dbg_physpeek_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv30_dbg_physpeek_open,
	.read = seq_read,
	.write = mtk_camsv30_dbg_physpeek_write,
	.llseek = seq_lseek,
	.release = single_release,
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
		cam_dev->base = base;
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

	/*
	 * Keep a coherent page mapped for the lifetime of the device.  It
	 * must not be one of the streaming buffers, because the CQ/frame
	 * header write channel stays programmed across start/stop and may
	 * write as the pipeline drains after the last buffer is returned.
	 */
	cam_dev->scratch_cpu = dma_alloc_coherent(dev, PAGE_SIZE,
						  &cam_dev->scratch_dma,
						  GFP_KERNEL);
	if (!cam_dev->scratch_cpu) {
		dev_err(dev, "failed to allocate CQ scratch page\n");
		pm_runtime_disable(dev);
		return -ENOMEM;
	}

	/* Initialize the v4l2 common part */
	ret = mtk_cam_dev_init(cam_dev);
	if (ret) {
		dma_free_coherent(dev, PAGE_SIZE, cam_dev->scratch_cpu,
				  cam_dev->scratch_dma);
		pm_runtime_disable(dev);
		return ret;
	}
	if (!ret) {
		struct dentry *dir = debugfs_create_dir("mtk-camsv", NULL);

		debugfs_create_file("regs", 0400, dir, cam_dev,
				    &mtk_camsv30_dbg_regs_fops);
		debugfs_create_file("win", 0200, dir, cam_dev,
				    &mtk_camsv30_dbg_win_fops);
		debugfs_create_file("poke", 0200, dir, cam_dev,
				    &mtk_camsv30_dbg_poke_fops);
		debugfs_create_file("peek", 0400, dir, cam_dev,
				    &mtk_camsv30_dbg_peek_fops);
		debugfs_create_file("iovachk", 0644, dir, cam_dev,
				    &mtk_camsv30_dbg_iovachk_fops);
		debugfs_create_file("physpeek", 0644, dir, cam_dev,
				    &mtk_camsv30_dbg_physpeek_fops);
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
	dma_free_coherent(dev, PAGE_SIZE, cam_dev->scratch_cpu,
			  cam_dev->scratch_dma);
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
