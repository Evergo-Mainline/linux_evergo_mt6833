// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MIPI CSI v0.5 driver
 *
 * Copyright (c) 2023, MediaTek Inc.
 * Copyright (c) 2023, BayLibre Inc.
 */

#include <dt-bindings/phy/phy.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "phy-mtk-io.h"
#include "phy-mtk-mipi-csi-0-5-rx-reg.h"

#define CSIXB_OFFSET		0x1000

struct mtk_mipi_cdphy_port {
	struct device *dev;
	void __iomem *base;
	struct phy *phy;
	u32 type;
	u32 mode;
	u32 num_lanes;
	bool mt6833;
	/*
	 * Which of the three MT6833 PHYs this node is, from the
	 * "mediatek,mt6833-phy-port" DT property:
	 *
	 *     0 front camera    0x11c80000  mt6833_front_phy_golden
	 *     1 main camera     0x11c84000  mt6833_main_phy_golden
	 *     2 ultra wide      0x11c88000  mt6833_uw_phy_golden
	 *
	 * -1 keeps the legacy full window replay for the old single
	 * main camera node at the 64 KiB window base.
	 */
	int mt6833_phy_port;
	/*
	 * The vendor kernel never programs the MT6833 CSI PHY analog window from
	 * Linux at all -- its imgsensor driver only maps SENINF_MAP_BASE_ANA and
	 * then never touches it -- so whatever the bootloader left there is what
	 * stock Android runs on.  For a port that the bootloader may already have
	 * set up correctly, writing our captured main-sensor values on top can do
	 * more harm than good.
	 */
	bool skip_ana;
};

enum PHY_TYPE {
	DPHY = 0,
	CPHY,
	CDPHY,
};

static void mtk_phy_csi_cdphy_ana_eq_tune(void __iomem *base)
{
	mtk_phy_update_field(base + MIPI_RX_ANA18_CSIXA, RG_CSI0A_L0_T0AB_EQ_IS, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA18_CSIXA, RG_CSI0A_L0_T0AB_EQ_BW, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA1C_CSIXA, RG_CSI0A_L1_T1AB_EQ_IS, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA1C_CSIXA, RG_CSI0A_L1_T1AB_EQ_BW, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA20_CSI0A, RG_CSI0A_L2_T1BC_EQ_IS, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA20_CSI0A, RG_CSI0A_L2_T1BC_EQ_BW, 1);

	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA18_CSIXA, RG_CSI0A_L0_T0AB_EQ_IS, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA18_CSIXA, RG_CSI0A_L0_T0AB_EQ_BW, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA1C_CSIXA, RG_CSI0A_L1_T1AB_EQ_IS, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA1C_CSIXA, RG_CSI0A_L1_T1AB_EQ_BW, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA20_CSI0A, RG_CSI0A_L2_T1BC_EQ_IS, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA20_CSI0A, RG_CSI0A_L2_T1BC_EQ_BW, 1);
}

static void mtk_phy_csi_dphy_ana_eq_tune(void __iomem *base)
{
	mtk_phy_update_field(base + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L0_EQ_IS, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L0_EQ_BW, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L1_EQ_IS, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L1_EQ_BW, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA1C_CSIXA, RG_CSI1A_L2_EQ_IS, 1);
	mtk_phy_update_field(base + MIPI_RX_ANA1C_CSIXA, RG_CSI1A_L2_EQ_BW, 1);

	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L0_EQ_IS, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L0_EQ_BW, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L1_EQ_IS, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA18_CSIXA, RG_CSI1A_L1_EQ_BW, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA1C_CSIXA, RG_CSI1A_L2_EQ_IS, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA1C_CSIXA, RG_CSI1A_L2_EQ_BW, 1);
}

/*
 * Physical lane mode override.
 *
 * All six D-PHY lanes of a port live in one register, MIPI_RX_ANA00_CSIXA:
 * three in the A half (CSIXA_L0/L1/L2) and three in the B half at +0x1000
 * (CSIXB_L0/L1/L2).  Each lane owns a *_CKMODE_EN bit that turns it into the
 * clock lane instead of a data lane, and a *_CKSEL bit that selects which edge
 * of the recovered clock is sampled.
 *
 * Upstream hardcodes 4D1C with CSIXA_L2 as the clock.  phy_lanes makes that
 * arrangement runtime tunable, because a camera module whose flex lands the
 * clock on a different pin produces exactly the symptom we have on the ultra
 * wide angle port: the sensor streams, CMMCLK runs, and the CSI2 receiver
 * never sees a single packet because no lane is in clock mode where the clock
 * actually arrives.
 *
 *   phy_lanes: six characters, in the order
 *       CSIXA_L0, CSIXA_L1, CSIXA_L2, CSIXB_L0, CSIXB_L1, CSIXB_L2
 *     'D' = data lane (CKMODE_EN = 0)
 *     'C' = clock lane (CKMODE_EN = 1)
 *     '-' = leave that lane untouched
 *
 *   phy_cksel: bitmask of *_CKSEL values, bit 0 -> CSIXA_L0 ... bit 5 -> CSIXB_L2.
 *
 * The defaults reproduce the previously hardcoded values exactly, and are also
 * what tells mtk_mipi_phy_power_on() whether the operator asked for anything:
 * a port that skips the analog table (mediatek,no-ana-init) stays untouched
 * unless one of these two differs from its default.
 */
static char phy_lanes[8] = "DDCDDD";
module_param_string(phy_lanes, phy_lanes, sizeof(phy_lanes), 0644);
MODULE_PARM_DESC(phy_lanes,
		 "Physical D-PHY lane modes, CSIXA_L0/A_L1/A_L2/B_L0/B_L1/B_L2, C = clock, D = data, - = leave (default DDCDDD)");
static unsigned int phy_cksel = 0x3f;
module_param(phy_cksel, uint, 0644);
MODULE_PARM_DESC(phy_cksel,
		 "Per lane *_CKSEL bitmask, bit 0 = CSIXA_L0 ... bit 5 = CSIXB_L2 (default 0x3f)");

#define MTK_PHY_LANES_DEFAULT	"DDCDDD"
#define MTK_PHY_CKSEL_DEFAULT	0x3f

struct mtk_phy_lane_bits {
	u32 off;		/* MIPI_RX_ANA00_CSIXA, B half shifted */
	u32 ckmode;
	u32 cksel;
};

static const struct mtk_phy_lane_bits mtk_phy_lane_bits[] = {
	{ 0x0000,	RG_CSIXA_DPHY_L0_CKMODE_EN, RG_CSIXA_DPHY_L0_CKSEL },
	{ 0x0000,	RG_CSIXA_DPHY_L1_CKMODE_EN, RG_CSIXA_DPHY_L1_CKSEL },
	{ 0x0000,	RG_CSIXA_DPHY_L2_CKMODE_EN, RG_CSIXA_DPHY_L2_CKSEL },
	{ CSIXB_OFFSET,	RG_CSIXA_DPHY_L0_CKMODE_EN, RG_CSIXA_DPHY_L0_CKSEL },
	{ CSIXB_OFFSET,	RG_CSIXA_DPHY_L1_CKMODE_EN, RG_CSIXA_DPHY_L1_CKSEL },
	{ CSIXB_OFFSET,	RG_CSIXA_DPHY_L2_CKMODE_EN, RG_CSIXA_DPHY_L2_CKSEL },
};

static bool mtk_phy_lane_override(void)
{
	return strcmp(phy_lanes, MTK_PHY_LANES_DEFAULT) != 0 ||
	       phy_cksel != MTK_PHY_CKSEL_DEFAULT;
}

/*
 * Analog front end inspection and override.
 *
 * A port that runs with mediatek,no-ana-init keeps whatever the bootloader put
 * in its slice, and there is no other way to find out what that is: the
 * register window is not exposed to userspace, and the debugfs dumper that
 * reads the whole 0xb000 SENINF window reliably wedges the SoC.  Reading the
 * port's own slice is fine though -- power_on does it for every normal port
 * through mtk_phy_update_field() -- so dump it there, one device at a time.
 *
 * ana_force writes the given value into MIPI_RX_ANA00_CSIXA of both halves.
 * The main sensor, which works, ends up with 0x00070010 there (its golden
 * table replay overwrites the lane bits that mtk_mipi_phy_power_on_base() had
 * just set), so this is the cheapest way to ask "does the ultra wide port
 * need exactly that too?".
 */
static bool ana_dump __read_mostly = false;
module_param(ana_dump, bool, 0644);
MODULE_PARM_DESC(ana_dump, "Dump MIPI_RX_ANA00..0x7c of the port's own analog slice on every power on (default 0)");

static unsigned int ana_force __read_mostly = 0xffffffff;
module_param(ana_force, uint, 0644);
MODULE_PARM_DESC(ana_force, "Write this value to MIPI_RX_ANA00_CSIXA of both halves on power on; 0xffffffff = leave as is");

/*
 * Whether to run the analog power up sequence at all.
 *
 * The ultra wide angle port carries mediatek,no-ana-init because replaying the
 * main sensor's captured table through a port whose slice had not been powered
 * used to wedge the SoC.  Its own slice turns out to be perfectly readable and
 * writable, though, and it is stuck at MIPI_RX_ANA00_CSIXA = 0 on both halves:
 * RG_CSIXA_BG_CORE_EN and RG_CSIXA_BG_LPF_EN are clear, so the bandgap never
 * comes up and the receiver cannot see a lane.  That is what
 * mtk_mipi_phy_power_on_base() exists to do, and it is exactly what the skip
 * avoids, so let it be turned back on from userspace without a reflash:
 *
 *     echo 1 > /sys/module/phy_mtk_mipi_csi_0_5/parameters/ana_init
 *
 * and restart the stream.  -1 keeps following the device tree.
 */
static int ana_init = -1;
module_param(ana_init, int, 0644);
MODULE_PARM_DESC(ana_init, "1 = full analog power up sequence, 2 = golden table only (write only, no read-modify-write), 0 = never, -1 = follow mediatek,no-ana-init (default)");

static bool mtk_phy_do_ana_init(struct mtk_mipi_cdphy_port *port)
{
	return ana_init < 0 ? !port->skip_ana : ana_init != 0;
}

static bool mtk_phy_ana_golden_only(void)
{
	return ana_init == 2;
}

/*
 * Slice survey, for finding out which 0x2000 block of the 64 KiB window really
 * belongs to a port.
 *
 * The ports are not equally accessible: the slice the ultra wide angle port is
 * mapped at can be read but drops most of what is written to it, while the
 * window base wedges the SoC outright when the main sensor's PHY is down.
 * ana_probe makes any base address readable and writable from userspace:
 *
 *   echo 0x11c84000 > .../ana_probe     # dump that slice on next power on
 *   echo 0x00070010 > .../ana_probe_wr  # and try writing this to A/B ANA00
 *
 * A slice that accepts ana_probe_wr and reads it back is a live PHY.
 * 0xffffffff disables each half.
 */
static unsigned int ana_probe __read_mostly = 0xffffffff;
module_param(ana_probe, uint, 0644);
MODULE_PARM_DESC(ana_probe, "Absolute base of an extra analog slice to dump on power on; 0xffffffff = off");

static unsigned int ana_probe_wr __read_mostly = 0xffffffff;
module_param(ana_probe_wr, uint, 0644);
MODULE_PARM_DESC(ana_probe_wr, "Value to write to ANA00 of both halves at ana_probe; 0xffffffff = read only");

static void mtk_phy_csi_dump_ana(struct device *dev, void __iomem *base)
{
	static const u32 half[2] = { 0x0000, CSIXB_OFFSET };
	unsigned int h, off;

	for (h = 0; h < 2; h++) {
		void __iomem *reg = base + half[h];

		for (off = 0; off < 0x80; off += 0x20)
			dev_info(dev,
				 "ana %c%02x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 h ? 'B' : 'A', off,
				 readl(reg + off + 0x00), readl(reg + off + 0x04),
				 readl(reg + off + 0x08), readl(reg + off + 0x0c),
				 readl(reg + off + 0x10), readl(reg + off + 0x14),
				 readl(reg + off + 0x18), readl(reg + off + 0x1c));
	}
}

static void mtk_phy_csi_probe_slice(struct device *dev)
{
	void __iomem *base;
	u32 a, b;

	if (ana_probe == 0xffffffff)
		return;

	base = ioremap(ana_probe, 0x2000);
	if (!base) {
		dev_warn(dev, "ana probe: cannot map %#010x\n", ana_probe);
		return;
	}

	dev_info(dev, "ana probe %#010x:\n", ana_probe);
	mtk_phy_csi_dump_ana(dev, base);

	if (ana_probe_wr != 0xffffffff) {
		a = readl(base);
		b = readl(base + CSIXB_OFFSET);
		writel(ana_probe_wr, base);
		writel(ana_probe_wr, base + CSIXB_OFFSET);
		dev_info(dev, "ana probe wr %#010x: A=%08x (was %08x) B=%08x (was %08x)\n",
			 ana_probe_wr, readl(base), a,
			 readl(base + CSIXB_OFFSET), b);
		writel(a, base);
		writel(b, base + CSIXB_OFFSET);
	}

	iounmap(base);
}

/*
 * Read only survey of every 0x2000 slice in the analog window.
 *
 * Each slice is announced *before* it is touched, so if the kernel stalls on
 * one of them the last line of the log names the culprit -- accessing a slice
 * whose PHY is powered down stalls the whole SoC for a minute or two, and that
 * is the only signal that ever comes back.  Never writes.
 */
static bool ana_sweep __read_mostly;
module_param(ana_sweep, bool, 0644);
MODULE_PARM_DESC(ana_sweep, "Dump every 0x2000 slice of the analog window on power on, read only (default 0)");

static void mtk_phy_csi_sweep_window(struct device *dev)
{
	static const u32 base_addr[] = {
		0x11c80000, 0x11c82000, 0x11c84000, 0x11c86000,
		0x11c88000, 0x11c8a000, 0x11c8c000, 0x11c8e000,
	};
	unsigned int i;

	if (!ana_sweep)
		return;

	for (i = 0; i < ARRAY_SIZE(base_addr); i++) {
		void __iomem *base = ioremap(base_addr[i], 0x1000);

		if (!base) {
			dev_warn(dev, "ana sweep %#010x: cannot map\n", base_addr[i]);
			continue;
		}

		dev_info(dev, "ana sweep %#010x: A00=%08x\n",
			 base_addr[i], readl(base));
		iounmap(base);
	}
}

static void mtk_phy_csi_force_ana(struct device *dev, void __iomem *base)
{
	if (ana_force == 0xffffffff)
		return;

	writel(ana_force, base + MIPI_RX_ANA00_CSIXA);
	writel(ana_force, base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA);
	dev_info(dev, "ana force %#010x: A00=%08x B00=%08x\n", ana_force,
		 readl(base + MIPI_RX_ANA00_CSIXA),
		 readl(base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA));
}

static void mtk_phy_csi_lane_modes(struct device *dev, void __iomem *base)
{
	unsigned int i;

	if (strlen(phy_lanes) != ARRAY_SIZE(mtk_phy_lane_bits)) {
		dev_warn(dev, "phy_lanes must be %zu characters, got \"%s\"\n",
			 ARRAY_SIZE(mtk_phy_lane_bits), phy_lanes);
		return;
	}

	for (i = 0; i < ARRAY_SIZE(mtk_phy_lane_bits); i++) {
		const struct mtk_phy_lane_bits *bits = &mtk_phy_lane_bits[i];
		void __iomem *reg = base + bits->off + MIPI_RX_ANA00_CSIXA;
		u32 val = 0;

		switch (phy_lanes[i]) {
		case 'C':
		case 'c':
			val |= bits->ckmode;
			break;
		case 'D':
		case 'd':
			break;
		default:
			continue;	/* '-' and anything else */
		}

		if (phy_cksel & BIT(i))
			val |= bits->cksel;

		mtk_phy_update_bits(reg, bits->ckmode | bits->cksel, val);
	}
}

struct mtk_phy_reg {
	u16 off;
	u32 val;
};

static const struct mtk_phy_reg mt6833_phy_golden[] = {
	{ 0x0000, 0x00070010 },
	{ 0x0004, 0x00420844 },
	{ 0x0008, 0x44031010 },
	{ 0x000c, 0x02001010 },
	{ 0x0010, 0x00001010 },
	{ 0x0014, 0x00000045 },
	{ 0x0018, 0x10101010 },
	{ 0x001c, 0x10101010 },
	{ 0x0020, 0x20000000 },
	{ 0x0054, 0x00000111 },
	{ 0x00f0, 0x000000e2 },
	{ 0x1000, 0x00070010 },
	{ 0x1004, 0x00420844 },
	{ 0x1008, 0x44031010 },
	{ 0x100c, 0x02001010 },
	{ 0x1010, 0x00001010 },
	{ 0x1014, 0x00000045 },
	{ 0x1018, 0x10101010 },
	{ 0x101c, 0x10101010 },
	{ 0x1020, 0x20000000 },
	{ 0x1054, 0x00000111 },
	{ 0x10f0, 0x000000e2 },
	{ 0x2010, 0x10000000 },
	{ 0x2014, 0x10000000 },
	{ 0x2020, 0x10000000 },
	{ 0x2024, 0x10000000 },
	{ 0x2028, 0x10000000 },
	{ 0x202c, 0x10000000 },
	{ 0x2030, 0x00000101 },
	{ 0x2040, 0x0000001d },
	{ 0x2044, 0x0000ffff },
	{ 0x2048, 0x000000f0 },
	{ 0x204c, 0x0000ff1d },
	{ 0x2050, 0x3f000404 },
	{ 0x2054, 0x00030000 },
	{ 0x2058, 0x020000e4 },
	{ 0x2060, 0x00700000 },
	{ 0x2064, 0x00700000 },
	{ 0x2068, 0x00700000 },
	{ 0x206c, 0x00700000 },
	{ 0x2080, 0x80000000 },
	{ 0x2088, 0x80000000 },
	{ 0x20f0, 0x000000f0 },
	{ 0x20f4, 0xffffffff },
	{ 0x2110, 0x00005f00 },
	{ 0x2114, 0x00040387 },
	{ 0x2118, 0x00000704 },
	{ 0x2120, 0x00007d00 },
	{ 0x2124, 0x00040387 },
	{ 0x2128, 0x00000704 },
	{ 0x2130, 0x0000af00 },
	{ 0x2134, 0x00040387 },
	{ 0x2138, 0x00000704 },
	{ 0x2140, 0x0000be00 },
	{ 0x2144, 0x00040387 },
	{ 0x2148, 0x00000704 },
	{ 0x2184, 0x00000001 },
	{ 0x2188, 0x01050701 },
	{ 0x2190, 0x00000002 },
	{ 0x2198, 0x0000ffff },
	{ 0x21a0, 0x00000002 },
	{ 0x21a8, 0x0000ffff },
	{ 0x21b0, 0x00000002 },
	{ 0x21b8, 0x0000ffff },
	{ 0x21c0, 0x00000002 },
	{ 0x21c8, 0x0000ffff },
	{ 0x21f0, 0x000000ff },
	{ 0x221c, 0xffff0000 },
	{ 0x2264, 0xffffffff },
	{ 0x2284, 0x0000ffff },
	{ 0x228c, 0x00005161 },
	{ 0x3008, 0x44440012 },
	{ 0x3010, 0x0e492300 },
	{ 0x3014, 0x0e492301 },
	{ 0x3018, 0x12492400 },
	{ 0x3024, 0x09000000 },
	{ 0x3034, 0x09000000 },
	{ 0x3044, 0x09000000 },
	{ 0x3054, 0x09000000 },
	{ 0x3080, 0x0003ffff },
	{ 0x3084, 0x0003ffff },
	{ 0x3088, 0x0003ffff },
	{ 0x308c, 0x0003ffff },
	{ 0x30f0, 0x80000000 },
	{ 0x3100, 0x10100000 },
	{ 0x3104, 0xffffffff },
	{ 0x3130, 0x0f0f0380 },
	{ 0x3134, 0x00005161 },
	{ 0x4000, 0x00074713 },
	{ 0x4004, 0x00420844 },
	{ 0x4008, 0x44001111 },
	{ 0x400c, 0x02001111 },
	{ 0x4010, 0x00001010 },
	{ 0x4014, 0x00000045 },
	{ 0x4018, 0x00090909 },
	{ 0x401c, 0x00090909 },
	{ 0x4020, 0x203f403f },
	{ 0x4024, 0x30030000 },
	{ 0x4040, 0x03330000 },
	{ 0x4054, 0x00000111 },
	{ 0x4060, 0x03330000 },
	{ 0x4070, 0x02210000 },
	{ 0x4080, 0x01110000 },
	{ 0x4090, 0x03070000 },
	{ 0x40a0, 0x231d0000 },
	{ 0x40a4, 0x00001d02 },
	{ 0x40f0, 0x000200e2 },
	{ 0x5000, 0x00070713 },
	{ 0x5004, 0x00420844 },
	{ 0x5008, 0x44001111 },
	{ 0x500c, 0x02001111 },
	{ 0x5014, 0x00000045 },
	{ 0x5018, 0x00090909 },
	{ 0x501c, 0x00090909 },
	{ 0x5020, 0x203f613f },
	{ 0x5024, 0x30030000 },
	{ 0x5040, 0x00330000 },
	{ 0x5054, 0x00000111 },
	{ 0x5060, 0x00330000 },
	{ 0x5070, 0x00210000 },
	{ 0x5080, 0x00110000 },
	{ 0x5090, 0x03030000 },
	{ 0x50a0, 0x52f80000 },
	{ 0x50a4, 0x00007313 },
	{ 0x50f0, 0x000200e2 },
	{ 0x6000, 0x00000f01 },
	{ 0x6004, 0x80403102 },
	{ 0x6010, 0x10000000 },
	{ 0x6014, 0x10000000 },
	{ 0x6020, 0x10201702 },
	{ 0x6024, 0x10201702 },
	{ 0x6028, 0x10201702 },
	{ 0x602c, 0x10201702 },
	{ 0x6030, 0x00000110 },
	{ 0x6034, 0x10101010 },
	{ 0x6040, 0x0000001d },
	{ 0x6044, 0x0000ffff },
	{ 0x6048, 0x000000f0 },
	{ 0x604c, 0x0000ff1d },
	{ 0x6050, 0x3f000404 },
	{ 0x6054, 0x00030000 },
	{ 0x6058, 0x020000e4 },
	{ 0x6060, 0x00700000 },
	{ 0x6064, 0x00700000 },
	{ 0x6068, 0x00700000 },
	{ 0x606c, 0x00700000 },
	{ 0x6080, 0x80000000 },
	{ 0x6088, 0x80000000 },
	{ 0x60a0, 0x0000bbbb },
	{ 0x60f0, 0x000000f0 },
	{ 0x60f4, 0xffffffff },
	{ 0x6110, 0x00005f00 },
	{ 0x6114, 0x00040387 },
	{ 0x6118, 0x00000704 },
	{ 0x6120, 0x00007d00 },
	{ 0x6124, 0x00040387 },
	{ 0x6128, 0x00000704 },
	{ 0x6130, 0x0000af00 },
	{ 0x6134, 0x00040387 },
	{ 0x6138, 0x00000704 },
	{ 0x6140, 0x0000be00 },
	{ 0x6144, 0x00040387 },
	{ 0x6148, 0x00000704 },
	{ 0x6184, 0x00000001 },
	{ 0x6188, 0x01050701 },
	{ 0x6190, 0x00000002 },
	{ 0x6198, 0x0000ffff },
	{ 0x61a0, 0x00000002 },
	{ 0x61a8, 0x0000ffff },
	{ 0x61b0, 0x00000002 },
	{ 0x61b8, 0x0000ffff },
	{ 0x61c0, 0x00000002 },
	{ 0x61c8, 0x0000ffff },
	{ 0x61f0, 0x000000ff },
	{ 0x6264, 0xffffffff },
	{ 0x6284, 0x0000ffff },
	{ 0x628c, 0x00005161 },
	{ 0x7008, 0x44440012 },
	{ 0x7010, 0x0e492300 },
	{ 0x7014, 0x0e492301 },
	{ 0x7018, 0x12492410 },
	{ 0x7024, 0x09000000 },
	{ 0x7034, 0x09000000 },
	{ 0x7044, 0x09000000 },
	{ 0x7054, 0x09000000 },
	{ 0x7080, 0x0003ffff },
	{ 0x7084, 0x0003ffff },
	{ 0x7088, 0x0003ffff },
	{ 0x708c, 0x0003ffff },
	{ 0x70f0, 0x80000000 },
	{ 0x7100, 0x10100000 },
	{ 0x7104, 0xffffffff },
	{ 0x7130, 0x0f0f0380 },
	{ 0x7134, 0x00005161 },
	{ 0x8000, 0x00070010 },
	{ 0x8004, 0x00420844 },
	{ 0x8008, 0x44031010 },
	{ 0x800c, 0x02001010 },
	{ 0x8010, 0x00001010 },
	{ 0x8014, 0x00000045 },
	{ 0x8018, 0x10101010 },
	{ 0x801c, 0x10101010 },
	{ 0x8020, 0x20000000 },
	{ 0x8054, 0x00000111 },
	{ 0x80f0, 0x000000e2 },
	{ 0x9000, 0x00070010 },
	{ 0x9004, 0x00420844 },
	{ 0x9008, 0x44031010 },
	{ 0x900c, 0x02001010 },
	{ 0x9010, 0x00001010 },
	{ 0x9014, 0x00000045 },
	{ 0x9018, 0x10101010 },
	{ 0x901c, 0x10101010 },
	{ 0x9020, 0x20000000 },
	{ 0x9054, 0x00000111 },
	{ 0x90f0, 0x000000e2 },
	{ 0xa010, 0x10000000 },
	{ 0xa014, 0x10000000 },
	{ 0xa020, 0x10000000 },
	{ 0xa024, 0x10000000 },
	{ 0xa028, 0x10000000 },
	{ 0xa02c, 0x10000000 },
	{ 0xa030, 0x00000101 },
	{ 0xa040, 0x0000001d },
	{ 0xa044, 0x0000ffff },
	{ 0xa048, 0x000000f0 },
	{ 0xa04c, 0x0000ff1d },
	{ 0xa050, 0x3f000404 },
	{ 0xa054, 0x00030000 },
	{ 0xa058, 0x020000e4 },
	{ 0xa060, 0x00700000 },
	{ 0xa064, 0x00700000 },
	{ 0xa068, 0x00700000 },
	{ 0xa06c, 0x00700000 },
	{ 0xa080, 0x80000000 },
	{ 0xa088, 0x80000000 },
	{ 0xa0f0, 0x000000f0 },
	{ 0xa0f4, 0xffffffff },
	{ 0xa110, 0x00005f00 },
	{ 0xa114, 0x00040387 },
	{ 0xa118, 0x00000704 },
	{ 0xa120, 0x00007d00 },
	{ 0xa124, 0x00040387 },
	{ 0xa128, 0x00000704 },
	{ 0xa130, 0x0000af00 },
	{ 0xa134, 0x00040387 },
	{ 0xa138, 0x00000704 },
	{ 0xa140, 0x0000be00 },
	{ 0xa144, 0x00040387 },
	{ 0xa148, 0x00000704 },
	{ 0xa184, 0x00000001 },
	{ 0xa188, 0x01050701 },
	{ 0xa190, 0x00000002 },
	{ 0xa198, 0x0000ffff },
	{ 0xa1a0, 0x00000002 },
	{ 0xa1a8, 0x0000ffff },
	{ 0xa1b0, 0x00000002 },
	{ 0xa1b8, 0x0000ffff },
	{ 0xa1c0, 0x00000002 },
	{ 0xa1c8, 0x0000ffff },
	{ 0xa1f0, 0x000000ff },
	{ 0xa21c, 0xffff0000 },
	{ 0xa264, 0xffffffff },
	{ 0xa284, 0x0000ffff },
	{ 0xa28c, 0x00005161 },
	{ 0xb008, 0x44440012 },
	{ 0xb010, 0x0e492300 },
	{ 0xb014, 0x0e492301 },
	{ 0xb018, 0x12492400 },
	{ 0xb024, 0x09000000 },
	{ 0xb034, 0x09000000 },
	{ 0xb044, 0x09000000 },
	{ 0xb054, 0x09000000 },
	{ 0xb080, 0x0003ffff },
	{ 0xb084, 0x0003ffff },
	{ 0xb088, 0x0003ffff },
	{ 0xb08c, 0x0003ffff },
	{ 0xb0f0, 0x80000000 },
	{ 0xb100, 0x10100000 },
	{ 0xb104, 0xffffffff },
	{ 0xb130, 0x0f0f0380 },
	{ 0xb134, 0x00005161 },
};

/*
 * Snapshot of the ultra wide angle camera's own PHY while it streamed on
 * stock MIUI, captured through the vendor /dev/seninf mmap (see
 * mt6833-port/dump/ana_stock_cam2.bin and CAMERA-ULTRAWIDE.md).
 *
 * The three CSI PHYs sit at a 0x4000 stride from the window base:
 *
 *     port 0 (front)      0x11c80000   active signature ANA00 = 0x00074713
 *     port 1 (main)       0x11c84000   "
 *     port 2 (ultra wide) 0x11c88000   "
 *
 * with the active camera's block carrying 0x00074713 while the other two
 * idle at 0x00074710.  Every previous attempt mapped the ultra wide port at
 * 0x11c82000, which is not a PHY at all, which is why its ANA00 read zero,
 * why writes were dropped, and why the receiver never saw a packet.
 *
 * Offsets are relative to the port's own base, so the table starts at 0.
 */
static const struct mtk_phy_reg mt6833_uw_phy_golden[] = {
	{ 0x0000, 0x00074713 }, { 0x0004, 0x00420844 },
	{ 0x0008, 0x44001010 }, { 0x000c, 0x02001010 },
	{ 0x0010, 0x00001010 }, { 0x0014, 0x00000045 },
	{ 0x0018, 0x00090909 }, { 0x001c, 0x00090909 },
	{ 0x0020, 0x203f403f }, { 0x0024, 0x30030000 },
	{ 0x0040, 0x03330000 }, { 0x0054, 0x00000111 },
	{ 0x0060, 0x03330000 }, { 0x0070, 0x02210000 },
	{ 0x0080, 0x01110000 }, { 0x0090, 0x03070000 },
	{ 0x00a0, 0x09460000 }, { 0x00a4, 0x00002b1a },
	{ 0x00f0, 0x000200e2 },
	{ 0x1000, 0x00070713 }, { 0x1004, 0x00420844 },
	{ 0x1008, 0x44001010 }, { 0x100c, 0x02001010 },
	{ 0x1014, 0x00000045 }, { 0x1018, 0x00090909 },
	{ 0x101c, 0x00090909 }, { 0x1020, 0x203f423f },
	{ 0x1024, 0x30030000 }, { 0x1040, 0x00330000 },
	{ 0x1054, 0x00000111 }, { 0x1070, 0x00210000 },
	{ 0x1080, 0x00110000 }, { 0x1090, 0x03030000 },
	{ 0x10a0, 0x643d0000 }, { 0x10a4, 0x0000a416 },
	{ 0x10f0, 0x000200e2 },
	{ 0x2000, 0x00000f01 }, { 0x2004, 0x80403102 },
	{ 0x2010, 0x10000000 }, { 0x2014, 0x10000000 },
	{ 0x2020, 0x30201702 }, { 0x2024, 0x30201702 },
	{ 0x2028, 0x30201702 }, { 0x202c, 0x30201702 },
	{ 0x2030, 0x00000110 }, { 0x2034, 0x10101010 },
	{ 0x2040, 0x0000001d }, { 0x2044, 0x0000ffff },
	{ 0x2048, 0x000000f0 }, { 0x204c, 0x0000ff1d },
	{ 0x2050, 0x3f000404 }, { 0x2054, 0x00030000 },
	{ 0x2058, 0x020000e4 }, { 0x2060, 0x00700000 },
	{ 0x2064, 0x00700000 }, { 0x2068, 0x00700000 },
	{ 0x206c, 0x00700000 }, { 0x2080, 0x80000000 },
	{ 0x2088, 0x80000000 }, { 0x20a0, 0x0000ffff },
	{ 0x20f0, 0x000000f0 }, { 0x20f4, 0xffffffff },
	{ 0x2110, 0x00005f00 }, { 0x2114, 0x00040387 },
	{ 0x2118, 0x00000704 }, { 0x2120, 0x00007d00 },
	{ 0x2124, 0x00040387 }, { 0x2128, 0x00000704 },
	{ 0x2130, 0x0000af00 }, { 0x2134, 0x00040387 },
	{ 0x2138, 0x00000704 }, { 0x2140, 0x0000be00 },
	{ 0x2144, 0x00040387 }, { 0x2148, 0x00000704 },
	{ 0x2184, 0x00000001 }, { 0x2188, 0x01050701 },
	{ 0x2190, 0x00000002 }, { 0x2198, 0x0000ffff },
	{ 0x21a0, 0x00000002 }, { 0x21a8, 0x0000ffff },
	{ 0x21b0, 0x00000002 }, { 0x21b8, 0x0000ffff },
	{ 0x21c0, 0x00000002 }, { 0x21c8, 0x0000ffff },
	{ 0x21f0, 0x000000ff }, { 0x221c, 0xffff0000 },
	{ 0x2264, 0xffffffff }, { 0x2284, 0x0000ffff },
	{ 0x228c, 0x00005161 },
	{ 0x3008, 0x44440012 }, { 0x3010, 0x0e492300 },
	{ 0x3014, 0x0e492301 }, { 0x3018, 0x12492410 },
	{ 0x3024, 0x09000000 }, { 0x3034, 0x09000000 },
	{ 0x3044, 0x09000000 }, { 0x3054, 0x09000000 },
	{ 0x3080, 0x0003ffff }, { 0x3084, 0x0003ffff },
	{ 0x3088, 0x0003ffff }, { 0x308c, 0x0003ffff },
	{ 0x30f0, 0x80000000 }, { 0x3100, 0x10100000 },
	{ 0x3104, 0xffffffff }, { 0x3130, 0x0f0f0380 },
	{ 0x3134, 0x00005161 },
};

/*
 * Per port snapshots for the front camera (port 0, PHY at 0x11c80000) and
 * the main camera (port 1, PHY at 0x11c84000), captured on stock Android
 * while each camera streamed.  Only the active camera's 0x4000 block of the
 * shared 64 KiB analog window flips its ANA00 to 0x00074713, so every block
 * holds its own calibration; the front block additionally carries a unique
 * DT tuning (0x2000 block) which is why the cameras cannot share one table.
 *
 * Extracted with: nonzero dwords of ana_stock_front.bin[0x0000..0x3fff]
 * and ana_stock_cam0.bin[0x4000..0x7fff], offsets rebased to zero.
 */
static const struct mtk_phy_reg mt6833_front_phy_golden[] = {
	{ 0x0000, 0x00074713 },
	{ 0x0004, 0x00420844 },
	{ 0x0008, 0x44000f0f },
	{ 0x000c, 0x02001010 },
	{ 0x0010, 0x00001010 },
	{ 0x0014, 0x00000045 },
	{ 0x0018, 0x00090909 },
	{ 0x001c, 0x00090909 },
	{ 0x0020, 0x203f603f },
	{ 0x0024, 0x30030000 },
	{ 0x0040, 0x03330000 },
	{ 0x0054, 0x00000111 },
	{ 0x0060, 0x03330000 },
	{ 0x0070, 0x02000000 },
	{ 0x0080, 0x01110000 },
	{ 0x0090, 0x03070000 },
	{ 0x00a0, 0x468a0000 },
	{ 0x00a4, 0x00006460 },
	{ 0x00f0, 0x000200e2 },
	{ 0x1000, 0x00070713 },
	{ 0x1004, 0x00420844 },
	{ 0x1008, 0x44001010 },
	{ 0x100c, 0x02001010 },
	{ 0x1010, 0x00001010 },
	{ 0x1014, 0x00000045 },
	{ 0x1018, 0x00090909 },
	{ 0x101c, 0x00090909 },
	{ 0x1020, 0x203f413f },
	{ 0x1024, 0x30030000 },
	{ 0x1040, 0x00330000 },
	{ 0x1054, 0x00000111 },
	{ 0x1060, 0x00330000 },
	{ 0x1070, 0x00210000 },
	{ 0x1080, 0x00110000 },
	{ 0x1090, 0x03030000 },
	{ 0x10a0, 0xc54d0000 },
	{ 0x10a4, 0x0000c584 },
	{ 0x10f0, 0x000200e2 },
	{ 0x2000, 0x00000f01 },
	{ 0x2004, 0x80403102 },
	{ 0x2010, 0x10000000 },
	{ 0x2014, 0x10000000 },
	{ 0x2020, 0x30201702 },
	{ 0x2024, 0x30201702 },
	{ 0x2028, 0x30201702 },
	{ 0x202c, 0x30201702 },
	{ 0x2030, 0x00000110 },
	{ 0x2034, 0x10101010 },
	{ 0x2040, 0x0000001d },
	{ 0x2044, 0x0000ffff },
	{ 0x2048, 0x000000f0 },
	{ 0x204c, 0x0000ff1d },
	{ 0x2050, 0x3f000404 },
	{ 0x2054, 0x00030000 },
	{ 0x2058, 0x020000e4 },
	{ 0x2060, 0x00700000 },
	{ 0x2064, 0x00700000 },
	{ 0x2068, 0x00700000 },
	{ 0x206c, 0x00700000 },
	{ 0x2080, 0x80000000 },
	{ 0x2088, 0x80000000 },
	{ 0x20a0, 0x00009999 },
	{ 0x20f0, 0x000000f0 },
	{ 0x20f4, 0xffffffff },
	{ 0x2110, 0x00005f00 },
	{ 0x2114, 0x00040387 },
	{ 0x2118, 0x00000704 },
	{ 0x2120, 0x00007d00 },
	{ 0x2124, 0x00040387 },
	{ 0x2128, 0x00000704 },
	{ 0x2130, 0x0000af00 },
	{ 0x2134, 0x00040387 },
	{ 0x2138, 0x00000704 },
	{ 0x2140, 0x0000be00 },
	{ 0x2144, 0x00040387 },
	{ 0x2148, 0x00000704 },
	{ 0x2184, 0x00000001 },
	{ 0x2188, 0x01050701 },
	{ 0x2190, 0x00000002 },
	{ 0x2198, 0x0000ffff },
	{ 0x21a0, 0x00000002 },
	{ 0x21a8, 0x0000ffff },
	{ 0x21ac, 0x000000a4 },
	{ 0x21b0, 0x00000002 },
	{ 0x21b8, 0x0000ffff },
	{ 0x21c0, 0x00000002 },
	{ 0x21c8, 0x0000ffff },
	{ 0x21f0, 0x000000ff },
	{ 0x221c, 0xffff0000 },
	{ 0x2264, 0xffffffff },
	{ 0x2284, 0x0000ffff },
	{ 0x228c, 0x00005161 },
	{ 0x3008, 0x44440012 },
	{ 0x3010, 0x0e492300 },
	{ 0x3014, 0x0e492301 },
	{ 0x3018, 0x12492410 },
	{ 0x3024, 0x09000000 },
	{ 0x3034, 0x09000000 },
	{ 0x3044, 0x09000000 },
	{ 0x3054, 0x09000000 },
	{ 0x3080, 0x0003ffff },
	{ 0x3084, 0x0003ffff },
	{ 0x3088, 0x0003ffff },
	{ 0x308c, 0x0003ffff },
	{ 0x30f0, 0x80000000 },
	{ 0x3100, 0x10100000 },
	{ 0x3104, 0xffffffff },
	{ 0x3130, 0x0f0f0380 },
	{ 0x3134, 0x00005161 },
};

static const struct mtk_phy_reg mt6833_main_phy_golden[] = {
	{ 0x0000, 0x00074713 },
	{ 0x0004, 0x00420844 },
	{ 0x0008, 0x44001010 },
	{ 0x000c, 0x02001111 },
	{ 0x0010, 0x00001010 },
	{ 0x0014, 0x00000045 },
	{ 0x0018, 0x00090909 },
	{ 0x001c, 0x00090909 },
	{ 0x0020, 0x203f613f },
	{ 0x0024, 0x30030000 },
	{ 0x0040, 0x03330000 },
	{ 0x0054, 0x00000111 },
	{ 0x0060, 0x03330000 },
	{ 0x0070, 0x02210000 },
	{ 0x0080, 0x01000000 },
	{ 0x0090, 0x03070000 },
	{ 0x00a0, 0x06c50000 },
	{ 0x00a4, 0x0000538a },
	{ 0x00f0, 0x000200e2 },
	{ 0x1000, 0x00070713 },
	{ 0x1004, 0x00420844 },
	{ 0x1008, 0x44001111 },
	{ 0x100c, 0x02001010 },
	{ 0x1014, 0x00000045 },
	{ 0x1018, 0x00090909 },
	{ 0x101c, 0x00090909 },
	{ 0x1020, 0x203f613f },
	{ 0x1024, 0x30030000 },
	{ 0x1040, 0x00330000 },
	{ 0x1054, 0x00000111 },
	{ 0x1060, 0x00330000 },
	{ 0x1070, 0x00210000 },
	{ 0x1080, 0x00110000 },
	{ 0x1090, 0x03030000 },
	{ 0x10a4, 0x0000c141 },
	{ 0x10f0, 0x000200e2 },
	{ 0x2000, 0x00000f01 },
	{ 0x2004, 0x80403102 },
	{ 0x2010, 0x10000000 },
	{ 0x2014, 0x10000000 },
	{ 0x2020, 0x10201702 },
	{ 0x2024, 0x10201702 },
	{ 0x2028, 0x10201702 },
	{ 0x202c, 0x10201702 },
	{ 0x2030, 0x00000110 },
	{ 0x2034, 0x10101010 },
	{ 0x2040, 0x0000001d },
	{ 0x2044, 0x0000ffff },
	{ 0x2048, 0x000000f0 },
	{ 0x204c, 0x0000ff1d },
	{ 0x2050, 0x3f000404 },
	{ 0x2054, 0x00030000 },
	{ 0x2058, 0x020000e4 },
	{ 0x2060, 0x00700000 },
	{ 0x2064, 0x00700000 },
	{ 0x2068, 0x00700000 },
	{ 0x206c, 0x00700000 },
	{ 0x2080, 0x80000000 },
	{ 0x2088, 0x80000000 },
	{ 0x20a0, 0x0000bbbb },
	{ 0x20f0, 0x000000f0 },
	{ 0x20f4, 0xffffffff },
	{ 0x2110, 0x00005f00 },
	{ 0x2114, 0x00040387 },
	{ 0x2118, 0x00000704 },
	{ 0x2120, 0x00007d00 },
	{ 0x2124, 0x00040387 },
	{ 0x2128, 0x00000704 },
	{ 0x2130, 0x0000af00 },
	{ 0x2134, 0x00040387 },
	{ 0x2138, 0x00000704 },
	{ 0x2140, 0x0000be00 },
	{ 0x2144, 0x00040387 },
	{ 0x2148, 0x00000704 },
	{ 0x2184, 0x00000001 },
	{ 0x2188, 0x01050701 },
	{ 0x2190, 0x00000002 },
	{ 0x2198, 0x0000ffff },
	{ 0x21a0, 0x00000002 },
	{ 0x21a8, 0x0000ffff },
	{ 0x21b0, 0x00000002 },
	{ 0x21b8, 0x0000ffff },
	{ 0x21c0, 0x00000002 },
	{ 0x21c8, 0x0000ffff },
	{ 0x21f0, 0x000000ff },
	{ 0x221c, 0xffff0000 },
	{ 0x2264, 0xffffffff },
	{ 0x2284, 0x0000ffff },
	{ 0x228c, 0x00005161 },
	{ 0x3008, 0x44440012 },
	{ 0x3010, 0x0e492300 },
	{ 0x3014, 0x0e492301 },
	{ 0x3018, 0x12492410 },
	{ 0x3024, 0x09000000 },
	{ 0x3034, 0x09000000 },
	{ 0x3044, 0x09000000 },
	{ 0x3054, 0x09000000 },
	{ 0x3080, 0x0003ffff },
	{ 0x3084, 0x0003ffff },
	{ 0x3088, 0x0003ffff },
	{ 0x308c, 0x0003ffff },
	{ 0x30f0, 0x80000000 },
	{ 0x3100, 0x10100000 },
	{ 0x3104, 0xffffffff },
	{ 0x3130, 0x0f0f0380 },
	{ 0x3134, 0x00005161 },
};

/* Pick the per port golden table for a MT6833 CSI PHY. */
static void mt6833_phy_port_table(int port,
				  const struct mtk_phy_reg **table,
				  unsigned int *count)
{
	switch (port) {
	case 0:
		*table = mt6833_front_phy_golden;
		*count = ARRAY_SIZE(mt6833_front_phy_golden);
		break;
	case 1:
		*table = mt6833_main_phy_golden;
		*count = ARRAY_SIZE(mt6833_main_phy_golden);
		break;
	case 2:
		*table = mt6833_uw_phy_golden;
		*count = ARRAY_SIZE(mt6833_uw_phy_golden);
		break;
	default:
		*table = mt6833_phy_golden;
		*count = ARRAY_SIZE(mt6833_phy_golden);
		break;
	}
}

static void mtk_mipi_phy_power_on_base(struct mtk_mipi_cdphy_port *port,
				       void __iomem *base)
{
	/*
	 * The driver currently supports DPHY and CD-PHY phys,
	 * but the only mode supported is DPHY,
	 * so CD-PHY capable phys must be configured in DPHY mode
	 */
	if (port->type == CDPHY) {
		mtk_phy_update_field(base + MIPI_RX_ANA00_CSIXA, RG_CSI0A_CPHY_EN, 0);
		mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA,
				     RG_CSI0A_CPHY_EN, 0);
	}

	/*
	 * Which physical lane is the clock is the one wiring property a camera
	 * module can get wrong in a way nothing else compensates for, so it is
	 * driver tunable.  The default reproduces the old hardcoded 4D1C
	 * arrangement bit for bit: CSIXA_LNR0 --> D2, CSIXA_LNR1 --> D0,
	 * CSIXA_LNR2 --> C, CSIXB_LNR0 --> D1, CSIXB_LNR1 --> D3.
	 */
	mtk_phy_csi_lane_modes(port->dev, base);

	/* Byte clock invert */
	mtk_phy_update_field(base + MIPI_RX_ANAA8_CSIXA, RG_CSIXA_CDPHY_L0_T0_BYTECK_INVERT, 1);
	mtk_phy_update_field(base + MIPI_RX_ANAA8_CSIXA, RG_CSIXA_DPHY_L1_BYTECK_INVERT, 1);
	mtk_phy_update_field(base + MIPI_RX_ANAA8_CSIXA, RG_CSIXA_CDPHY_L2_T1_BYTECK_INVERT, 1);

	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANAA8_CSIXA,
			     RG_CSIXA_CDPHY_L0_T0_BYTECK_INVERT, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANAA8_CSIXA,
			     RG_CSIXA_DPHY_L1_BYTECK_INVERT, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANAA8_CSIXA,
			     RG_CSIXA_CDPHY_L2_T1_BYTECK_INVERT, 1);

	/* Start ANA EQ tuning */
	if (port->type == CDPHY)
		mtk_phy_csi_cdphy_ana_eq_tune(base);
	else
		mtk_phy_csi_dphy_ana_eq_tune(base);

	/* End ANA EQ tuning */
	mtk_phy_set_bits(base + MIPI_RX_ANA40_CSIXA, 0x90);

	mtk_phy_update_field(base + MIPI_RX_ANA24_CSIXA, RG_CSIXA_RESERVE, 0x40);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA24_CSIXA, RG_CSIXA_RESERVE, 0x40);
	mtk_phy_update_field(base + MIPI_RX_WRAPPER80_CSIXA, CSR_CSI_RST_MODE, 0);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_WRAPPER80_CSIXA, CSR_CSI_RST_MODE, 0);
	/* ANA power on */
	mtk_phy_update_field(base + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_CORE_EN, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_CORE_EN, 1);
	usleep_range(20, 40);
	mtk_phy_update_field(base + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_LPF_EN, 1);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_LPF_EN, 1);
}

/*
 * Only slice 0 of the analog window is touched.  Writing the golden table into
 * other slices is tolerated, but *reading* one of them wedges the SoC if that
 * PHY is not powered (mtk_phy_update_field() is a read-modify-write), and the
 * whole machine dies without a panic -- so never bring up a slice that no
 * powered camera asked for.
 */
static int mtk_mipi_phy_power_on(struct phy *phy)
{
	struct mtk_mipi_cdphy_port *port = phy_get_drvdata(phy);
	unsigned int i;

	if (ana_dump)
		mtk_phy_csi_dump_ana(port->dev, port->base);

	mtk_phy_csi_force_ana(port->dev, port->base);
	mtk_phy_csi_probe_slice(port->dev);
	mtk_phy_csi_sweep_window(port->dev);

	if (!mtk_phy_do_ana_init(port)) {
		/*
		 * Leave the golden table alone, but still honour an explicit
		 * lane override: which physical lane carries the clock is a
		 * property of the camera module, not board calibration, so a
		 * module wired differently needs it even on a port whose analog
		 * state the bootloader already set up.
		 */
		if (mtk_phy_lane_override()) {
			dev_info(port->dev, "lane override: %s cksel=%#x\n",
				 phy_lanes, phy_cksel);
			mtk_phy_csi_lane_modes(port->dev, port->base);
		}
		dev_info(port->dev, "analog window left as the bootloader set it\n");
		return 0;
	}

	if (mtk_phy_ana_golden_only()) {
		dev_info(port->dev, "analog power up sequence skipped, golden table only\n");
	} else {
		mtk_mipi_phy_power_on_base(port, port->base);
		dev_info(port->dev, "ana init done: A00=%08x B00=%08x\n",
			 readl(port->base + MIPI_RX_ANA00_CSIXA),
			 readl(port->base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA));
	}

	if (!port->mt6833)
		return 0;

	{
		const struct mtk_phy_reg *table;
		unsigned int count;

		mt6833_phy_port_table(port->mt6833_phy_port, &table, &count);
		for (i = 0; i < count; i++)
			writel(table[i].val, port->base + table[i].off);
	}

	if (!mtk_phy_ana_golden_only())
		dev_info(port->dev, "ana golden done: A00=%08x B00=%08x\n",
			 readl(port->base + MIPI_RX_ANA00_CSIXA),
			 readl(port->base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA));

	if (ana_dump)
		mtk_phy_csi_dump_ana(port->dev, port->base);

	return 0;
}


void mtk_csi_phy_mt6833_apply_vendor(struct phy *phy)
{
	struct mtk_mipi_cdphy_port *port = phy_get_drvdata(phy);
	void __iomem *base = port->base;
	const struct mtk_phy_reg *table;
	unsigned int i, count;

	if (!mtk_phy_do_ana_init(port))
		return;

	mt6833_phy_port_table(port->mt6833_phy_port, &table, &count);
	for (i = 0; i < count; i++)
		writel(table[i].val, base + table[i].off);
}
EXPORT_SYMBOL_GPL(mtk_csi_phy_mt6833_apply_vendor);

static int mtk_mipi_phy_power_off(struct phy *phy)
{
	struct mtk_mipi_cdphy_port *port = phy_get_drvdata(phy);
	void __iomem *base = port->base;

	/*
	 * Disabling the bandgap is a read-modify-write, so it has to be skipped
	 * in golden-only mode: there the port is mapped at the window base and
	 * reading it may touch a PHY that is not powered.
	 */
	if (mtk_phy_ana_golden_only())
		return 0;

	/* Disable MIPI BG. */
	mtk_phy_update_field(base + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_CORE_EN, 0);
	mtk_phy_update_field(base + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_LPF_EN, 0);

	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_CORE_EN, 0);
	mtk_phy_update_field(base + CSIXB_OFFSET + MIPI_RX_ANA00_CSIXA, RG_CSIXA_BG_LPF_EN, 0);

	return 0;
}

static struct phy *mtk_mipi_cdphy_xlate(struct device *dev,
					const struct of_phandle_args *args)
{
	struct mtk_mipi_cdphy_port *priv = dev_get_drvdata(dev);

	/*
	 * If PHY is CD-PHY then we need to get the operating mode
	 * For now only D-PHY mode is supported
	 */
	if (priv->type == CDPHY) {
		if (args->args_count != 1) {
			dev_err(dev, "invalid number of arguments\n");
			return ERR_PTR(-EINVAL);
		}
		switch (args->args[0]) {
		case PHY_TYPE_DPHY:
			priv->mode = DPHY;
			if (priv->num_lanes != 4) {
				dev_err(dev, "Only 4D1C mode is supported for now!\n");
				return ERR_PTR(-EINVAL);
			}
			break;
		default:
			dev_err(dev, "Unsupported PHY type: %i\n", args->args[0]);
			return ERR_PTR(-EINVAL);
		}
	} else {
		if (args->args_count) {
			dev_err(dev, "invalid number of arguments\n");
			return ERR_PTR(-EINVAL);
		}
		priv->mode = DPHY;
	}

	return priv->phy;
}

static const struct phy_ops mtk_cdphy_ops = {
	.power_on	= mtk_mipi_phy_power_on,
	.power_off	= mtk_mipi_phy_power_off,
	.owner		= THIS_MODULE,
};

static int mtk_mipi_cdphy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy_provider *phy_provider;
	struct mtk_mipi_cdphy_port *port;
	struct resource *res;
	struct phy *phy;
	int ret;
	u32 phy_type;

	port = devm_kzalloc(dev, sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;

	dev_set_drvdata(dev, port);

	port->dev = dev;
	port->mt6833 = of_device_is_compatible(dev->of_node,
					       "mediatek,mt6833-csi-rx");
	/*
	 * "mediatek,mt6833-phy-port" selects the per port golden table.
	 * Keep reading "mediatek,uw-phy" for old device trees: the ultra
	 * wide node used that boolean before the three way property
	 * existed.  The legacy default is -1 (full window replay).
	 */
	port->mt6833_phy_port = -1;
	if (device_property_read_bool(dev, "mediatek,uw-phy"))
		port->mt6833_phy_port = 2;
	device_property_read_u32(dev, "mediatek,mt6833-phy-port",
				 &port->mt6833_phy_port);
	if (port->mt6833_phy_port < 0 || port->mt6833_phy_port > 2)
		port->mt6833_phy_port = -1;
	port->skip_ana = device_property_read_bool(dev, "mediatek,no-ana-init");

	/*
	 * Do not reserve the region exclusively.  On MT6833 every CSI PHY has its
	 * own 0x2000 slice of one 64 KiB analog window at 0x11c80000, and the
	 * MT6833 bring-up code replays a full-window golden table through
	 * whichever port it powers on, so a second port needs to map a window
	 * that overlaps the first one.  devm_platform_ioremap_resource() would
	 * fail that second probe with -EBUSY.
	 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(dev, "no memory resource\n");
		return -ENODEV;
	}

	port->base = devm_ioremap(dev, res->start, resource_size(res));
	if (!port->base) {
		dev_err(dev, "failed to map %pR\n", res);
		return -ENOMEM;
	}

	ret = of_property_read_u32(dev->of_node, "num-lanes", &port->num_lanes);
	if (ret) {
		dev_err(dev, "Failed to read num-lanes property: %i\n", ret);
		return ret;
	}

	/*
	 * phy-type is optional, if not present, PHY is considered to be CD-PHY
	 */
	if (device_property_present(dev, "phy-type")) {
		ret = of_property_read_u32(dev->of_node, "phy-type", &phy_type);
		if (ret) {
			dev_err(dev, "Failed to read phy-type property: %i\n", ret);
			return ret;
		}
		switch (phy_type) {
		case PHY_TYPE_DPHY:
			port->type = DPHY;
			break;
		default:
			dev_err(dev, "Unsupported PHY type: %i\n", phy_type);
			return -EINVAL;
		}
	} else {
		port->type = CDPHY;
	}

	phy = devm_phy_create(dev, NULL, &mtk_cdphy_ops);
	if (IS_ERR(phy)) {
		dev_err(dev, "Failed to create PHY: %ld\n", PTR_ERR(phy));
		return PTR_ERR(phy);
	}

	port->phy = phy;
	phy_set_drvdata(phy, port);

	phy_provider = devm_of_phy_provider_register(dev, mtk_mipi_cdphy_xlate);
	if (IS_ERR(phy_provider)) {
		dev_err(dev, "Failed to register PHY provider: %ld\n",
			PTR_ERR(phy_provider));
		return PTR_ERR(phy_provider);
	}

	return 0;
}

static const struct of_device_id mtk_mipi_cdphy_of_match[] = {
	{ .compatible = "mediatek,mt8365-csi-rx" },
	{ .compatible = "mediatek,mt6833-csi-rx" },
	{ /* sentinel */},
};
MODULE_DEVICE_TABLE(of, mtk_mipi_cdphy_of_match);

static struct platform_driver mipi_cdphy_pdrv = {
	.probe = mtk_mipi_cdphy_probe,
	.driver	= {
		.name	= "mtk-mipi-csi-0-5",
		.of_match_table = mtk_mipi_cdphy_of_match,
	},
};
module_platform_driver(mipi_cdphy_pdrv);

MODULE_DESCRIPTION("MediaTek MIPI CSI CD-PHY v0.5 Driver");
MODULE_AUTHOR("Louis Kuo <louis.kuo@mediatek.com>");
MODULE_LICENSE("GPL");
