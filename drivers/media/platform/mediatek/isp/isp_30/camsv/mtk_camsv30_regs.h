/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2022 MediaTek Inc.
 */

#ifndef __MTK_CAMSV30_REGS_H__
#define __MTK_CAMSV30_REGS_H__

/* CAMSV */
#define CAMSV_MODULE_EN				0x0000
#define CAMSV_FMT_SEL				0x0004
#define CAMSV_INT_EN				0x0008
#define CAMSV_INT_STATUS			0x000c
#define CAMSV_SW_CTL				0x0010
#define CAMSV_IMGO_FBC				0x001C
#define CAMSV_CLK_EN				0x0020
#define CAMSV_PAK				0x003c

/* CAMSV_TG */
#define CAMSV_TG_SEN_MODE			0x0010
#define CAMSV_TG_VF_CON				0x0014
#define CAMSV_TG_SEN_GRAB_PXL			0x0018
#define CAMSV_TG_SEN_GRAB_LIN			0x001c
#define CAMSV_TG_PATH_CFG			0x0020

/* CAMSV_IMG0 */
#define CAMSV_IMGO_SV_BASE_ADDR			0x0000
#define CAMSV_IMGO_SV_XSIZE			0x0008
#define CAMSV_IMGO_SV_YSIZE			0x000c
#define CAMSV_IMGO_SV_STRIDE			0x0010
#define CAMSV_IMGO_SV_CON			0x0014
#define CAMSV_IMGO_SV_CON2			0x0018

/*
 * MT6833 is CAMSV 3.0.  Its IMG0 bank also starts at +0x420, but inside
 * the bank the window sits at +0x10..+0x24, not at +0x08..+0x18 like the
 * MT8183 map the constants above were written for.  Using the MT8183
 * offsets on this SoC puts every window register 8 bytes early: XSIZE
 * lands on 0x428, YSIZE on 0x42c, STRIDE on 0x430 (the real XSIZE) and
 * CON on 0x434 (the real YSIZE) -- so the DMA is fed a stride where it
 * expects a width and raises IMGO_ERR on every frame.
 */
#define CAMSV_IMGO_SV_XSIZE_6833		0x0010
#define CAMSV_IMGO_SV_YSIZE_6833		0x0014
#define CAMSV_IMGO_SV_STRIDE_6833		0x0018
#define CAMSV_IMGO_SV_CON_6833			0x001c
#define CAMSV_IMGO_SV_CON2_6833			0x0020
#define CAMSV_IMGO_SV_CON3_6833			0x0024

/*
 * SW_CTL did NOT move.  The vendor MT6853/MT6833 driver defines it as
 * module_base + 0x0020 (see drivers/misc/mediatek/cameraisp/src/mt6853/inc/
 * cam_regs.h: CAMSV_REG_SW_CTL), which is +0x0010 relative to the
 * cam_dev->regs window -- exactly the offset the generic CAMSV_SW_CTL above
 * already uses.  An earlier revision moved it to 0x0030 (+0x040 absolute),
 * which is not SW_CTL at all: IMGO_RST_ST then never appears, the reset poll
 * times out, IMGO stays in reset and the DMA writes nothing.
 */
#define CAMSV_SW_CTL_6833			0x0010

#define CAMSV_TG_SEN_MODE_CMOS_EN		BIT(0)
#define CAMSV_TG_VF_CON_VFDATA_EN		BIT(0)

/* CAMSV_CLK_EN bits */
#define CAMSV_TG_DP_CLK_EN			BIT(0)
#define CAMSV_PAK_DP_CLK_EN			BIT(2)
#define CAMSV_DMA_DP_CLK_EN			BIT(15)

/* CAMSV_SW_CTL bits */
#define CAMSV_IMGO_RST_TRIG			BIT(0)
#define CAMSV_IMGO_RST_ST			BIT(1)
#define CAMSV_SW_RST				BIT(2)

/* IRQ BITS */
#define CAMSV_IRQ_TG_ERR			BIT(4)
#define CAMSV_IRQ_TG_GBERR			BIT(5)
#define CAMSV_IRQ_PASS1_DON			BIT(10)
#define CAMSV_IRQ_IMGO_ERR			BIT(16)

/*
 * CAMSV 3.0 (MT6833) reports pass-1-done on bits 11 and 12 rather than bit
 * 10, and programs CAMSV_INT_EN with its own mask (0x00031871) instead of
 * INT_ST_MASK_CAMSV.  Name both layouts explicitly so neither reads as a
 * typo of the other.
 */
#define CAMSV_IRQ_HW_PASS1_DON			BIT(11)
#define CAMSV_IRQ_SW_PASS1_DON			BIT(12)
#define CAMSV_IRQ_PASS1_DON_MT6833		\
	(CAMSV_IRQ_HW_PASS1_DON | CAMSV_IRQ_SW_PASS1_DON)

#define INT_ST_MASK_CAMSV                                                      \
	(CAMSV_IRQ_PASS1_DON)

#define INT_ST_MASK_CAMSV_ERR                                                  \
	(CAMSV_IRQ_TG_ERR | CAMSV_IRQ_TG_GBERR | CAMSV_IRQ_IMGO_ERR)

#endif /* __MTK_CAMSV30_REGS_H__ */
