// SPDX-License-Identifier: GPL-2.0
/* Minimal CAM_A (MRAW) capture helper for MT6833 bring-up. */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/dma-mapping.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/soc/mediatek/mtk-cmdq.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox_controller.h>
#include <linux/delay.h>
#include <linux/pm_runtime.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>

#include "mt6833_cam_a_golden.h"

#define CAMRAW_W 4080
#define CAMRAW_H 3072
#define CAMRAW_SIZE (CAMRAW_W * CAMRAW_H * 2)

struct camraw_dev {
	struct device *dev;
	void *pvirt;
	phys_addr_t pphys;
	size_t psize;
	void __iomem *regs;
	int irq;
	unsigned int irq_count;
	unsigned int status_seen[8];
	unsigned int status_cnt;
	unsigned int last_st;		/* last CTL_RAW_INT_STATUS the ISR read */
	unsigned int last_st2;	/* last CTL_RAW_INT6_STATUSX the ISR read */
	unsigned int last_noack;	/* entries where st==0 && st2==0 */
	/* Frame-end evidence.  Counted in the ISR only: 0x0104 is W1C and
	 * 0x0108 read-to-clear, so a polling read destroys exactly the status
	 * it is looking for.
	 */
	unsigned int p1_vs_cnt;		/* INT1 bit0  VS */
	unsigned int p1_sof_cnt;	/* INT1 bit6  SOF */
	unsigned int p1_hw_cnt;		/* INT1 bit14 HW_PASS1_DON_ST */
	unsigned int p1_sw_cnt;		/* INT1 bit16 SW_PASS1_DON_ST */
	unsigned int swp1_last;		/* last value written to 0x0080 */
	unsigned int cq_armed;
	unsigned int cq_started;
	unsigned int cq_wr;     /* descriptor slots written by cqfill */
	unsigned int cq_ntx;    /* descriptors to submit (0 = all of cq_wr) */
	unsigned int rd_off;    /* regdump window start (byte offset) */
	unsigned int rd_n;      /* regdump window length in u32 words */
	struct cmdq_client *cmdq;
	void __iomem *gce_regs;
	void __iomem *camsys;	/* 0x1a000000, for CG_CON/CG_SET/CG_CLR */
	struct clk_bulk_data *clks;
	int num_clks;
	void *buf;
	dma_addr_t phys;
	void __iomem *larb16;	/* 0x1a00f000: IMGO = port 0, CQI_R1 = port 2 */
	void __iomem *camsys_rawa;	/* 0x1a04f000: CAM_A (RAWA) clock gates */
	void __iomem *inner;	/* 0x1a038000: CAM_A inner page (TG shadow) */
	unsigned int cs_off, cs_n;	/* camsysdump window, camsys_main */
	unsigned int ra_off, ra_n;	/* rawadump window, camsys_rawa */
	int gce_send_ret;	/* last mbox_send_message() result */
	struct dentry *dir;
	struct dentry *f_frame;
};

/* mtk-smi's SMI_LARB_NONSEC_CON() / F_MMU_EN, kept local so this file does
 * not have to reach into the SMI driver's private header.
 */
#define CAMRAW_LARB_NONSEC_CON(id)	(0x380 + ((id) * 4))
#define CAMRAW_F_MMU_EN			BIT(0)

static int camraw_size_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;

	seq_printf(s, "%u\n%pad\n", CAMRAW_SIZE, &cr->phys);
	return 0;
}
static int camraw_size_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_size_show, inode->i_private);
}
static const struct file_operations camraw_size_fops = {
	.owner = THIS_MODULE,
	.open = camraw_size_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t camraw_read(struct file *file, char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	loff_t pos = *ppos;
	size_t avail;

	if (pos >= CAMRAW_SIZE)
		return 0;
	avail = CAMRAW_SIZE - pos;
	if (count > avail)
		count = avail;
	if (copy_to_user(ubuf, (char *)cr->buf + pos, count))
		return -EFAULT;
	*ppos = pos + count;
	return count;
}
static ssize_t camraw_write(struct file *file, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	loff_t pos = *ppos;
	size_t avail;

	if (pos >= CAMRAW_SIZE)
		return -ENOSPC;
	avail = CAMRAW_SIZE - pos;
	if (count > avail)
		count = avail;
	if (copy_from_user((char *)cr->buf + pos, ubuf, count))
		return -EFAULT;
	*ppos = pos + count;
	return count;
}

static int camraw_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}
static const struct file_operations camraw_frame_fops = {
	.owner = THIS_MODULE,
	.open = camraw_open,
	.read = camraw_read,
	.write = camraw_write,
	.llseek = default_llseek,
};

#define CAM_REG_INT6_STATUS	0x0154
#define CAM_REG_INT6_STATUSX	0x0158
#define CAM_REG_INT5_STATUS	0x0144
#define CAM_REG_INT2_STATUS	0x0114
#define CAM_REG_INT3_STATUS	0x0124
#define CAM_REG_INT4_STATUS	0x0134
#define CAM_REG_RAW_INT_STATUS	0x0104
#define CAM_REG_IMGO_ERR	0x4068
#define CAM_REG_RAW_INT_EN	0x0100
#define CAM_REG_CTL_SW_PASS1_DONE 0x0080
#define CAM_REG_CTL_SW_SUB_CTL	0x0084
#define CAM_REG_TG_FRMSIZE_ST	0x1f38
#define CAM_REG_DMA_CQ_CNT	0x40ac
#define CAM_REG_TG_INTER_ST	0x1f3c

/*
 * The INT1 status bits that answer "did a frame end".  Names are from the
 * mt6853 vendor header (inc/cam_regs.h, "CAM interrupt status").
 *
 * MT6833 has BOTH a hardware and a software PASS1_DONE.  That matters: ISP7.1
 * (mt6895) only has the software one, so its rule "FRAME_DONE is raised only
 * from SW_PASS1_DON_ST" cannot be assumed to hold here.
 */
#define CAMRAW_INT1_VS		BIT(0)	/* VS_INT_ST */
#define CAMRAW_INT1_SOF		BIT(6)	/* SOF_INT_ST */
#define CAMRAW_INT1_HW_P1_DONE	BIT(14)	/* HW_PASS1_DON_ST */
#define CAMRAW_INT1_SW_P1_DONE	BIT(16)	/* SW_PASS1_DON_ST */

static irqreturn_t mtk_camraw_irq(int irq, void *data)
{
	struct camraw_dev *cr = data;
	unsigned int st = readl(cr->regs + CAM_REG_RAW_INT_STATUS);
	unsigned int st2 = readl(cr->regs + CAM_REG_INT6_STATUSX);
	unsigned int i2 = readl(cr->regs + CAM_REG_INT2_STATUS);
	unsigned int i3 = readl(cr->regs + CAM_REG_INT3_STATUS);
	unsigned int i4 = readl(cr->regs + CAM_REG_INT4_STATUS);
	unsigned int i5 = readl(cr->regs + CAM_REG_INT5_STATUS);
	unsigned int i6 = readl(cr->regs + CAM_REG_INT6_STATUS);
	unsigned int seen = (st << 16) | (st2 & 0xffff);
	int i, noval = 1;

	cr->irq_count++;
	cr->last_st = st;
	cr->last_st2 = st2;
	if (st & CAMRAW_INT1_VS)
		cr->p1_vs_cnt++;
	if (st & CAMRAW_INT1_SOF)
		cr->p1_sof_cnt++;
	if (st & CAMRAW_INT1_HW_P1_DONE)
		cr->p1_hw_cnt++;
	if (st & CAMRAW_INT1_SW_P1_DONE)
		cr->p1_sw_cnt++;
	/* The IRQ line is shared by every status bank.  A source we never
	 * read stays asserted and turns the handler into an interrupt storm:
	 * replay enables six banks but only 0x104/0x158 used to be acked,
	 * which produced ~45 million unserviced interrupts and starved CMDQ
	 * and everything else.  The golden table also enables INT3 (0x120) and
	 * INT4 (0x130), which the vendor ISR reads as dmaiStatus/dropStatus, so
	 * they are acked here too.
	 */
	if (!st && !st2 && !i2 && !i3 && !i4 && !i5 && !i6)
		cr->last_noack++;

	if (cr->cq_armed == 1 && (st & 0x1)) {
		/* sync the CQ start to the VS interrupt like the vendor HAL */
		writel(0, cr->regs + 0x74);
		writel(1, cr->regs + 0x74);
		cr->cq_armed = 2;
		dev_info(cr->dev, "cqsched: START written on VS (tg=%08x)\n",
			 readl(cr->regs + CAM_REG_TG_INTER_ST));
	}
	if (cr->cq_armed == 2) {
		unsigned int s6 = readl(cr->regs + CAM_REG_INT6_STATUS);
		unsigned int s6x = readl(cr->regs + CAM_REG_INT6_STATUSX);
		unsigned int v150 = readl(cr->regs + 0x150);

		if (s6 || s6x || v150 == 0x5a5a5a5a) {
			dev_info(cr->dev,
				 "cqsched: int6=%08x int6x=%08x 150=%08x tg=%08x\n",
				 s6, s6x, v150,
				 readl(cr->regs + CAM_REG_TG_INTER_ST));
			cr->cq_armed = 0;
		}
	}
	for (i = 0; i < 8; i++) {
		if (cr->status_seen[i] == seen) {
			noval = 0;
			break;
		}
	}
	if (noval && cr->status_cnt < 8) {
		cr->status_seen[cr->status_cnt++] = seen;
		dev_info(cr->dev, "irq#%u raw=%08x int6x=%08x tg=%08x imgo_err=%08x cqcnt=%08x\n",
			 cr->irq_count, st, st2,
			 readl(cr->regs + CAM_REG_TG_INTER_ST),
			 readl(cr->regs + CAM_REG_IMGO_ERR),
			 readl(cr->regs + CAM_REG_DMA_CQ_CNT));
	}
	/* ack: status regs are W1C */
	if (st)
		writel(st, cr->regs + CAM_REG_RAW_INT_STATUS);
	if (st2)
		writel(st2, cr->regs + CAM_REG_INT6_STATUSX);
	if (i2)
		writel(i2, cr->regs + CAM_REG_INT2_STATUS);
	if (i3)
		writel(i3, cr->regs + CAM_REG_INT3_STATUS);
	if (i4)
		writel(i4, cr->regs + CAM_REG_INT4_STATUS);
	if (i5)
		writel(i5, cr->regs + CAM_REG_INT5_STATUS);
	if (i6)
		writel(i6, cr->regs + CAM_REG_INT6_STATUS);
	return IRQ_HANDLED;
}



#define CAMRAW_CAMSYS_BASE 0x1a000000
#define CAMRAW_CAMSYS_SIZE 0x1000
#define CAMRAW_CAMSYS_RAWA_BASE 0x1a04f000

/*
 * camsysdump / rawadump -- the two blocks above CAM_A that nothing has ever
 * looked at.
 *
 *   0x1a000000  camsys_main : CG_CON/CG_SET/CG_CLR plus the halt-enable mask
 *                              the vendor touches at +0x120
 *                              (ISP_Halt_Mask() in the vendor camera_isp.c).
 *   0x1a04f000  camsys_rawa : CAM_A's own clock gates (ra_cam, ra_camtg,
 *                              ra_larbx) -- a separate base from camsys_main,
 *                              so clearing CG_CON at 0x1a000000 does not open
 *                              them.
 *
 * Same window protocol as regdump: write "<hex off> <count>" to load a
 * window, then read the file.
 */
static ssize_t camraw_cswin_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos,
				  unsigned int max_off, unsigned int *p_off,
				  unsigned int *p_n)
{
	char buf[32];
	unsigned int off, n;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x %u", &off, &n) != 2)
		return -EINVAL;
	if ((off & 3) || n == 0 || n > 256)
		return -EINVAL;
	if (off + n * 4 > max_off + 4)
		return -EINVAL;
	*p_off = off;
	*p_n = n;
	return count;
}

static ssize_t camraw_camsysdump_write(struct file *file,
				       const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;

	return camraw_cswin_write(file, ubuf, count, ppos, 0xffc,
				  &cr->cs_off, &cr->cs_n);
}

static int camraw_camsysdump_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	unsigned int i;

	if (!cr->camsys)
		return -ENODEV;
	for (i = 0; i < cr->cs_n; i++)
		seq_printf(s, "%03x %08x\n", cr->cs_off + i * 4,
			   readl(cr->camsys + cr->cs_off + i * 4));
	return 0;
}

static int camraw_camsysdump_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_camsysdump_show, inode->i_private);
}

static const struct file_operations camraw_camsysdump_fops = {
	.owner = THIS_MODULE,
	.open = camraw_camsysdump_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = camraw_camsysdump_write,
};

static ssize_t camraw_rawadump_write(struct file *file,
				     const char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;

	return camraw_cswin_write(file, ubuf, count, ppos, 0xffc,
				  &cr->ra_off, &cr->ra_n);
}

static int camraw_rawadump_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	unsigned int i;

	if (!cr->camsys_rawa)
		return -ENODEV;
	for (i = 0; i < cr->ra_n; i++)
		seq_printf(s, "%03x %08x\n", cr->ra_off + i * 4,
			   readl(cr->camsys_rawa + cr->ra_off + i * 4));
	return 0;
}

static int camraw_rawadump_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_rawadump_show, inode->i_private);
}

static const struct file_operations camraw_rawadump_fops = {
	.owner = THIS_MODULE,
	.open = camraw_rawadump_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = camraw_rawadump_write,
};

/* rawa -- write "<hex off> <hex val>" to the CAM_A clock-gate block. */
static ssize_t camraw_rawa_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;
	char buf[96];
	u32 off, val;

	if (!cr->camsys_rawa)
		return -ENODEV;
	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x %x", &off, &val) != 2)
		return -EINVAL;
	if (off > 0xffc || (off & 3))
		return -EINVAL;

	writel(val, cr->camsys_rawa + off);
	dev_info(cr->dev, "rawa wr %03x = %08x (CG_CON now %08x)\n",
		 off, val, readl(cr->camsys_rawa));
	return count;
}

static int camraw_rawa_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;

	if (!cr->camsys_rawa)
		return -ENODEV;
	seq_printf(s, "CG_CON=%08x\n", readl(cr->camsys_rawa));
	return 0;
}

static int camraw_rawa_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_rawa_show, inode->i_private);
}

static const struct file_operations camraw_rawa_fops = {
	.owner = THIS_MODULE,
	.open = camraw_rawa_open,
	.read = seq_read,
	.write = camraw_rawa_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * replay -- write the captured vendor CAM_A program, then start the ISP.
 *
 * Two separate actions on purpose: '1' only writes the register program,
 * 's' pulses CTL_START in it.  Writing the program without starting lets the
 * readback be checked first, and starting an unprogrammed ISP is meaningless.
 *
 * DMA enable (CTL_DMA_EN / CTL_DMA2_EN) is deliberately not part of the
 * table: the DMA base addresses belong to the vendor HAL and are not
 * replayed, so enabling the DMA engines here would point them at address 0.
 * Enable those explicitly once the bases have been set with a real buffer.
 */
static unsigned int camraw_replay_n;

/*
 * ISP6S CQ descriptor, captured from the vendor ring while the stock camera
 * streamed (see ispdbg-cap/cq_ring.txt):
 *
 *	0000 18050004  fd1b5004     write 6 values to 0x0004, values at 0xfd1b5004
 *	0000 18010040  fd1b5040     write 2 values to 0x0040
 *	0000 18020048  fd1b5048     write 3 values to 0x0048
 *	0000 18000054  fd1b5054     write 1 value  to 0x0054
 *
 * so:
 *	ctrl[15:0]  = register offset low half
 *	ctrl[24:16] = count - 1
 *	ctrl[26:25] = type (0 = write)
 *	ctrl[31:27] = address bits [20:16], 3 for the CAM_A page
 *	iova        = 32-bit address of `count` consecutive u32 values
 *
 * The earlier attempts used 12 bytes {ctrl, u64 iova} (MT6895) and 8 bytes
 * {ctrl, value} (value inline); both are wrong here, which is why the engine
 * reported CQ_THR0_DONE without ever writing a register.
 */
struct mt6833_cq_desc8 {
	u32 ctrl;
	u32 iova;
} __packed;

#define CQ_SHADOW_OFF	0x1000	/* value table, after the descriptor array */

/*
 * IMGO / DMA setup, copied field by field from a vendor CAM_A dump taken
 * while the stock stack was recording video.
 *
 * The golden table never carried these: every *_BASE_ADDR entry was skipped
 * when it was generated, and the whole 0x48xx block was absent, so IMGO was
 * being driven with whatever reset values happened to be there.  The vendor
 * reads
 *
 *	4820 base    (rotates every frame, low bits land on stride multiples)
 *	4828 84000400
 *	482c 0a27    <- XSIZE is 2599, NOT 5099 for 4080x3072 RAW10
 *	4830 0bff / 0   <- YSIZE 3071 in photo, 0 in video mode
 *	4834 13f0    <- 5104, the real line stride
 *	4838 80000600
 *	483c 03000300
 *	0014 0bf785  <- CTL_DMA_EN, all channels
 *	0018 00000308  <- CTL_DMA2_EN
 */
static void camraw_imgo_setup(struct camraw_dev *cr)
{
	writel(0x84000400, cr->regs + 0x4828);	/* DRS */
	writel(0x00000a27, cr->regs + 0x482c);	/* XSIZE = 2599 */
	writel(0x00000bff, cr->regs + 0x4830);	/* YSIZE = 3071 */
	writel(0x000013f0, cr->regs + 0x4834);	/* stride 5104 */
	writel(0x80000600, cr->regs + 0x4838);
	writel(0x03000300, cr->regs + 0x483c);
	wmb();
	writel((u32)cr->phys, cr->regs + 0x4820);	/* IMGO base */
	wmb();
	writel(0x000bf785, cr->regs + 0x14);	/* CTL_DMA_EN */
	writel(0x00000308, cr->regs + 0x18);	/* CTL_DMA2_EN */
	wmb();
	dev_info(cr->dev,
		 "imgo: base=%pad xs=0x%x ys=0x%x dma_en=%08x\n",
		 &cr->phys, readl(cr->regs + 0x482c),
		 readl(cr->regs + 0x4830), readl(cr->regs + 0x14));
}

/*
 * MT6895 mtk_cam-raw.c apply_cq():
 *
 *   "Break the CQ chicken-and-egg: the CQ table programs CMOS_EN/VF_CON,
 *    but the CQ only executes at a TG frame start -- which never comes
 *    while the TG is dead."
 *
 * They raise CMOS_EN / TG_VFDATA_EN on base *and* base_inner before the
 * first apply.  Our replay table carries the vendor's live values already
 * (SEN_MODE=0x00016001, VF_CON=0x00000001, both BIT(0) set), so the outer
 * page looks enabled while the frame counter still never moves -- which is
 * what the inner page is for.
 */
static void camraw_tg_enable(struct camraw_dev *cr)
{
	u32 sen, vf;

	sen = readl(cr->regs + 0x1f00) | BIT(0);	/* TG_SEN_MODE_CMOS_EN */
	vf = readl(cr->regs + 0x1f04) | BIT(0);	/* TG_VFDATA_EN */
	writel(sen, cr->regs + 0x1f00);
	writel(vf, cr->regs + 0x1f04);
	if (cr->inner) {
		writel(sen, cr->inner + 0x1f00);
		writel(vf, cr->inner + 0x1f04);
	}
	dev_info(cr->dev, "tg: SEN_MODE=%08x VF_CON=%08x inner SEN_MODE=%08x\n",
		 readl(cr->regs + 0x1f00), readl(cr->regs + 0x1f04),
		 cr->inner ? readl(cr->inner + 0x1f00) : 0);
}

static ssize_t camraw_replay_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;
	unsigned int i;
	char c;

	if (count < 1)
		return count;
	if (get_user(c, ubuf))
		return -EFAULT;

	switch (c) {
	case '1':
		for (i = 0; i < (unsigned int)MT6833_CAM_A_GOLDEN_NUM; i++)
			writel(mt6833_cam_a_golden[i].val,
			       cr->regs + mt6833_cam_a_golden[i].off);
		camraw_replay_n = i;
		/* Mirror the TG block into the inner page as well. */
		if (cr->inner)
			writel(readl(cr->regs + 0x1f10),
			       cr->inner + 0x1f10);
		camraw_tg_enable(cr);
		camraw_imgo_setup(cr);
		dev_info(cr->dev,
			 "replay: %u registers written, CTL_EN=%08x\n",
			 camraw_replay_n, readl(cr->regs + 0x04));
		break;
	case 'i':
	case 'I':
		camraw_imgo_setup(cr);
		break;
	case 's':
	case 'S':
		camraw_tg_enable(cr);
		writel(0, cr->regs + 0x74);
		writel(1, cr->regs + 0x74);
		dev_info(cr->dev, "replay: CTL_START pulsed, START_ST=%08x\n",
			 readl(cr->regs + 0x78));
		break;
	case 'c':
	case 'C':
		writel(0, cr->regs + 0x74);
		dev_info(cr->dev, "replay: CTL_START cleared\n");
		break;
	default:
		return -EINVAL;
	}
	return count;
}

static int camraw_replay_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;

	seq_printf(s, "golden=%u applied=%u\n",
		   (unsigned int)MT6833_CAM_A_GOLDEN_NUM, camraw_replay_n);
	seq_printf(s, "CTL_EN=%08x CTL_DMA_EN=%08x START_ST=%08x INT_STATUS=%08x\n",
		   readl(cr->regs + 0x04), readl(cr->regs + 0x14),
		   readl(cr->regs + 0x78), readl(cr->regs + 0x104));
	seq_printf(s, "TG_SEN_MODE=%08x TG_VF_CON=%08x TG_PATH_CFG=%08x\n",
		   readl(cr->regs + 0x1f00), readl(cr->regs + 0x1f04),
		   readl(cr->regs + 0x1f10));
	/* 0x1f3c is the TG frame counter: on ISP6S START_ST stays 0 even while
	 * the vendor streams, so this is the only usable liveness signal.
	 */
	seq_printf(s, "TG_CNT=%08x IMGO_BASE=%08x XS=%x YS=%x STRIDE=%x\n",
		   readl(cr->regs + 0x1f3c), readl(cr->regs + 0x4820),
		   readl(cr->regs + 0x482c), readl(cr->regs + 0x4830),
		   readl(cr->regs + 0x4834));
	if (cr->inner)
		seq_printf(s, "inner SEN_MODE=%08x VF_CON=%08x\n",
			   readl(cr->inner + 0x1f00),
			   readl(cr->inner + 0x1f04));
	return 0;
}

static int camraw_replay_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_replay_show, inode->i_private);
}

static const struct file_operations camraw_replay_fops = {
	.owner = THIS_MODULE,
	.open = camraw_replay_open,
	.read = seq_read,
	.write = camraw_replay_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * cqgold -- build a real CQ descriptor ring out of the captured vendor
 * program and arm CAM_A's thread 0 with it.
 *
 * CTL_START (0x74) bit 0 is CQ_THR0_START: on ISP6S the ISP is started by
 * running a command-queue thread, so writing the register file directly (what
 * replay does) is not enough on its own.  cqfill, the node built for the
 * earlier attempt, emitted 8-byte {addr, value} pairs; that encoding was a
 * guess and every ring built from it was ignored.
 *
 * The layout below comes from the vendor composer libccd.so, recovered on
 * MT6895 and confirmed there against an Android apply trace:
 *
 *   struct mt6833_cq_desc { u32 ctrl; u64 iova; } __packed;      (12 bytes)
 *     ctrl[15:0]  register address bits [15:0]
 *     ctrl[24:16] value count minus one        (runs of up to 511 registers)
 *     ctrl[26:25] descriptor type, 3 = end of table
 *     ctrl[31:27] register address bits [20:16]
 *   descriptors grow up from the start of the buffer, the u32 values are
 *   packed down from its end, each descriptor's iova pointing at the first
 *   of its own values.
 *
 * The command queue adds 0x1a000000 to the encoded address, so a CAM_A
 * register at offset N is encoded as 0x030000 + N: bits [20:16] = 3 and
 * bits [15:0] = N, which holds because N never exceeds 0x7fff here.
 */
struct mt6833_cq_desc {
	u32 ctrl;
	u64 iova;
} __packed;

#define MT6833_CQ_MAX_VALUES	511
#define MT6833_CQ_TYPE_END	0x06000000
#define MT6833_CQ_ADDR_HI	3u

/*
 * Registers that must never be replayed through the command queue.
 *
 * The golden table is a dump of the vendor's register file, so it also holds
 * things that are not programming at all:
 *
 *  - status / read-only registers.  Writing them is at best a no-op, and
 *    0x4068 (IMGO_ERR_STAT) is write-1-to-clear, so a replay can erase a real
 *    error before anyone looks at it.
 *  - the command queue's own registers.  A ring that rewrites CQ_EN or
 *    CQ_THR0_CTL while the engine is running it is undefined.
 *  - DMA addresses.  The table header deliberately omits every *_BASE_ADDR,
 *    but 0x4878 (IMGO_FH_SPARE_2, which carries a copy of the IMGO base)
 *    still holds the vendor IOVA 0xec9fd000 -- the same address that was
 *    filtered out at 0x4820.  Paired with 0x40bc, which enables the
 *    frame-header DMA, replaying it points the FH engine at an address that
 *    is not mapped in mainline's IOMMU.
 */
static bool camraw_cqgold_skip(u32 off)
{
	switch (off) {
	/* status / read-only */
	case 0x0104: case 0x0108: case 0x0154: case 0x0158:
	case 0x1f38: case 0x1f3c:
	case 0x4068: case 0x40a0: case 0x40a4: case 0x40ac: case 0x40b4:
	/* the command queue itself */
	case 0x0074: case 0x0078: case 0x007c:
	case 0x0200: case 0x0204: case 0x0208:
	case 0x0210: case 0x0214: case 0x0218: case 0x021c:
	/* DMA / frame-header addresses (vendor IOVAs) */
	case 0x4808: case 0x4820: case 0x484c: case 0x4878:
		return true;
	default:
		return false;
	}
}

static int camraw_cqgold_build(struct camraw_dev *cr)
{
	struct mt6833_cq_desc8 *d = cr->buf;
	u8 *base = cr->buf;
	u32 *vals = (u32 *)(base + CQ_SHADOW_OFF);
	u32 *vend = (u32 *)(base + CAMRAW_SIZE);
	unsigned int i = 0, nv = 0, skipped = 0;
	const unsigned int n = (unsigned int)MT6833_CAM_A_GOLDEN_NUM;

	while (i < n) {
		unsigned int j, k, cnt;

		if (camraw_cqgold_skip(mt6833_cam_a_golden[i].off)) {
			skipped++;
			i++;
			continue;
		}

		/* Coalesce into runs of consecutive registers. */
		j = i;
		while (j + 1 < n &&
		       !camraw_cqgold_skip(mt6833_cam_a_golden[j + 1].off) &&
		       mt6833_cam_a_golden[j + 1].off ==
			       mt6833_cam_a_golden[j].off + 4 &&
		       (j - i + 1) < MT6833_CQ_MAX_VALUES)
			j++;
		cnt = j - i + 1;

		if ((u8 *)(d + 1) > base + CQ_SHADOW_OFF)
			return -ENOSPC;
		if (vals + nv + cnt >= vend)
			return -ENOSPC;
		for (k = 0; k < cnt; k++)
			vals[nv + k] = mt6833_cam_a_golden[i + k].val;

		d->ctrl = (u32)(mt6833_cam_a_golden[i].off & 0xffff) |
			  ((cnt - 1) << 16) |
			  (MT6833_CQ_ADDR_HI << 27);
		d->iova = (u32)cr->phys + CQ_SHADOW_OFF + 4 * nv;
		nv += cnt;
		d++;
		i = j + 1;
	}

	if (skipped)
		dev_info(cr->dev, "cqgold: replayed %u golden entries, skipped %u "
			 "(status, CQ and DMA-address registers)\n", n - skipped, skipped);

	/* No end marker: the engine runs exactly DESC_SIZE/8 descriptors. */
	return (int)((u8 *)d - base);
}

static ssize_t camraw_cqgold_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;
	int ring;
	char c;

	if (count < 1)
		return count;
	if (get_user(c, ubuf))
		return -EFAULT;
	if (c != '1')
		return -EINVAL;
	if (!cr->buf)
		return -ENOMEM;

	ring = camraw_cqgold_build(cr);
	if (ring < 0) {
		dev_err(cr->dev, "cqgold: build failed %d\n", ring);
		return ring;
	}
	if (ring > CAMRAW_SIZE) {
		dev_err(cr->dev, "cqgold: ring overflows buffer\n");
		return -ENOSPC;
	}

	/* SIZE and BASEADDR before CTL: CTL bit 5 makes the thread run. */
	wmb();
	writel(ring, cr->regs + 0x218);
	writel((u32)cr->phys, cr->regs + 0x214);
	wmb();
	writel(0x21, cr->regs + 0x210);
	wmb();

	dev_info(cr->dev, "cqgold: ring %d bytes, base=%pad\n",
		 ring, &cr->phys);
	return count;
}

static int camraw_cqgold_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;

	seq_printf(s, "THR0_CTL=%08x BASEADDR=%08x SIZE=%08x\n",
		   readl(cr->regs + 0x210), readl(cr->regs + 0x214),
		   readl(cr->regs + 0x218));
	seq_printf(s, "CAMCQ_CQ_EN=%08x START_ST=%08x RAW_INT=%08x\n",
		   readl(cr->regs + 0x200), readl(cr->regs + 0x78),
		   readl(cr->regs + 0x104));
	return 0;
}

static int camraw_cqgold_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_cqgold_show, inode->i_private);
}

static const struct file_operations camraw_cqgold_fops = {
	.owner = THIS_MODULE,
	.open = camraw_cqgold_open,
	.read = seq_read,
	.write = camraw_cqgold_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * /sys/kernel/debug/camraw/cqmin
 *
 * Build a complete CQ ring of CQMIN_DESCS * 12 = 3240 bytes -- the smallest
 * DESC_SIZE that makes the engine retire descriptors -- and arm thread 0 for
 * immediate mode.  Trigger it afterwards with
 *
 *	echo "<subsys> 2" > gce
 *
 * Never trigger with a CPU write to CTL_START: that write blocks until the CQ
 * retires, so a ring that cannot complete wedges the caller inside writel()
 * and the register interface goes with it.  CMDQ runs the same write from the
 * GCE thread instead.
 *
 * The trailing descriptors write a constant into CQ_THR1_BASEADDR, a thread
 * that is never enabled, so the engine has real work to do without starting
 * any data path.
 *
 *	echo 1 > cqmin	CTL_EN + TG_SEN_MODE + TG_VF_CON (starts the pipeline)
 *	echo 2 > cqmin	TG_SEN_MODE + TG_VF_CON
 *	echo 3 > cqmin	padding writes only (engine self-test)
 */
#define CQMIN_DESCS	270
#define CQMIN_BYTES	(CQMIN_DESCS * 12)
#define CQMIN_PAD_REG	0x220	/* CQ_THR1_BASEADDR: never enabled */

static int camraw_cqmin_build(struct camraw_dev *cr, unsigned int sel)
{
	struct mt6833_cq_desc *d = cr->buf;
	u32 *vals = (u32 *)((u8 *)cr->buf + CQMIN_BYTES);
	u16 off[3];
	u32 val[3];
	unsigned int n = 0, i;

	switch (sel) {
	case 1:
		off[n] = 0x0004; val[n++] = 0x0516ffef;	/* CTL_EN */
		off[n] = 0x1f00; val[n++] = 0x00016001;	/* TG CMOS_EN */
		off[n] = 0x1f04; val[n++] = 0x00000001;	/* TG VFDATA_EN */
		break;
	case 2:
		off[n] = 0x1f00; val[n++] = 0x00016001;
		off[n] = 0x1f04; val[n++] = 0x00000001;
		break;
	case 3:
		break;
	default:
		return -EINVAL;
	}

	/* Values live right after the descriptor block, so nothing has to be
	 * packed down from the end of the buffer.
	 */
	vals[0] = 0x5a5a5a5a;
	for (i = 0; i < n; i++)
		vals[1 + i] = val[i];

	for (i = 0; i < n; i++) {
		d[i].ctrl = (u32)(off[i] & 0xffff) |
			    (MT6833_CQ_ADDR_HI << 27);
		d[i].iova = (u64)cr->phys + CQMIN_BYTES + 4 * (1 + i);
	}
	for (; i < CQMIN_DESCS - 1; i++) {
		d[i].ctrl = (u32)(CQMIN_PAD_REG & 0xffff) |
			    (MT6833_CQ_ADDR_HI << 27);
		d[i].iova = (u64)cr->phys + CQMIN_BYTES;
	}
	d[CQMIN_DESCS - 1].ctrl = MT6833_CQ_TYPE_END;
	d[CQMIN_DESCS - 1].iova = 0;

	return 0;
}

static ssize_t camraw_cqmin_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	/* single_open() owns file->private_data; our dev is in seq_file.private */
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;
	char buf[16];
	unsigned int sel;
	int ret;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (kstrtouint(buf, 0, &sel))
		return -EINVAL;
	if (!cr->buf)
		return -ENOMEM;

	ret = camraw_cqmin_build(cr, sel);
	if (ret)
		return ret;

	/* SIZE and BASEADDR before CTL: CTL makes the thread run. */
	wmb();
	writel(CQMIN_BYTES, cr->regs + 0x218);
	writel((u32)cr->phys, cr->regs + 0x214);
	wmb();
	writel(0x11, cr->regs + 0x210);	/* EN + MODE immediate */
	wmb();

	dev_info(cr->dev,
		 "cqmin: sel=%u ring=%d base=%pad ctl=%08x, trigger: echo \"<subsys> 2\" > gce\n",
		 sel, CQMIN_BYTES, &cr->phys, readl(cr->regs + 0x210));
	return count;
}

static int camraw_cqmin_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	struct iommu_domain *dom = iommu_get_domain_for_dev(cr->dev);
	phys_addr_t pa = 0;

	if (dom)
		pa = iommu_iova_to_phys(dom, (dma_addr_t)cr->phys);

	seq_printf(s, "iova=%pad dom=%px pa=%pa\n", &cr->phys, dom, &pa);
	seq_printf(s, "THR0_CTL=%08x BASEADDR=%08x SIZE=%08x\n",
		   readl(cr->regs + 0x210), readl(cr->regs + 0x214),
		   readl(cr->regs + 0x218));
	seq_printf(s, "CTL_EN=%08x CQ_EN=%08x START_ST=%08x INT6_ST=%08x T_INT6=%08x\n",
		   readl(cr->regs + 0x04), readl(cr->regs + 0x200),
		   readl(cr->regs + 0x78), readl(cr->regs + 0x154),
		   readl(cr->regs + 0x150));
	return 0;
}

static int camraw_cqmin_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_cqmin_show, inode->i_private);
}

static const struct file_operations camraw_cqmin_fops = {
	.owner = THIS_MODULE,
	.open = camraw_cqmin_open,
	.read = seq_read,
	.write = camraw_cqmin_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t camraw_camsys_write(struct file *file, const char __user *ubuf,
                                   size_t count, loff_t *ppos)
{
	/* single_open() owns file->private_data; our dev is in seq_file.private */
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;
	char buf[96];
	u32 off, val;

	if (!cr->camsys)
		return -ENODEV;
	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x %x", &off, &val) != 2)
		return -EINVAL;
	if (off > 0xfff || (off & 3))
		return -EINVAL;

	writel(val, cr->camsys + off);
	dev_info(cr->dev, "camsys wr %03x = %08x (CG_CON now %08x)\n",
		 off, val, readl(cr->camsys));
	return count;
}

static int camraw_camsys_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;

	if (!cr->camsys)
		return -ENODEV;
	seq_printf(s, "CG_CON=%08x\n", readl(cr->camsys));
	return 0;
}

static int camraw_camsys_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_camsys_show, inode->i_private);
}

static const struct file_operations camraw_camsys_fops = {
	.owner = THIS_MODULE,
	.open = camraw_camsys_open,
	.read = seq_read,
	.write = camraw_camsys_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t camraw_cqreset_write(struct file *file, const char __user *ubuf,
                                    size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;

	cr->cq_wr = 0;
	dev_info(cr->dev, "cqreset: descriptor pointer cleared\n");
	return count;
}

static const struct file_operations camraw_cqreset_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = camraw_cqreset_write,
	.llseek = default_llseek,
};

/* cqfill -- append one {addr, value} descriptor into the capture buffer */
static ssize_t camraw_cqfill_write(struct file *file, const char __user *ubuf,
                                   size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	char buf[96];
	u32 addr, val;
	u32 *cq = cr->buf;	/* must be the coherent block cqsched points at */
	unsigned int limit = CAMRAW_SIZE / 8;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x %x", &addr, &val) != 2)
		return -EINVAL;
	if (!cq || cr->cq_wr >= limit)
		return -ENOSPC;

	cq[cr->cq_wr * 2] = addr;
	cq[cr->cq_wr * 2 + 1] = val;
	cr->cq_wr++;
	return count;
}

static const struct file_operations camraw_cqfill_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = camraw_cqfill_write,
	.llseek = default_llseek,
};
/*
 * cqsize -- how many descriptor slots cqsched should submit.
 *
 * cqfill always appends, so there is no way to put a payload next to a
 * descriptor and submit only the descriptor.  Writing N here makes cqsched
 * program SIZE with N*8 while the buffer still holds everything cqfill wrote;
 * slots past N act as data the engine can point at, not commands.
 */
static ssize_t camraw_cqsize_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	char buf[16];
	unsigned int n;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (kstrtouint(buf, 0, &n))
		return -EINVAL;
	if (n > 439)		/* CQ_THR0_SIZE / 8 */
		return -EINVAL;
	cr->cq_ntx = n;
	return count;
}

static const struct file_operations camraw_cqsize_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = camraw_cqsize_write,
	.llseek = default_llseek,
};
static int camraw_cqdump_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	u32 *cq = cr->buf;	/* must be the coherent block cqsched points at */
	unsigned int i;

	seq_printf(s, "count=%u size_bytes=%u\n", cr->cq_wr, cr->cq_wr * 8);
	if (!cq)
		return 0;
	for (i = 0; i < cr->cq_wr; i++)
		seq_printf(s, "%08x %08x\n", cq[i * 2], cq[i * 2 + 1]);
	return 0;
}

static int camraw_cqdump_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_cqdump_show, inode->i_private);
}

static const struct file_operations camraw_cqdump_fops = {
	.owner = THIS_MODULE,
	.open = camraw_cqdump_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * regdump -- read-only window into the CAM_A register block.
 *
 * poke always writes before it reads, so it cannot observe a register
 * without disturbing it.  Write "offset words" here, then read back a
 * listing of that many u32 words.  This is the only way to look at the
 * CQ state (0x200 / 0x210 / 0x214 / 0x218) without side effects.
 */
static ssize_t camraw_regdump_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	/*
	 * open() goes through single_open(), which stores a struct seq_file in
	 * file->private_data and keeps our camraw_dev in seq_file.private.
	 * Taking file->private_data as the camraw_dev here would scribble over
	 * the seq_file instead of the driver state, leaving rd_n at zero and
	 * making reads come back empty.
	 */
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;
	char buf[32];
	unsigned int off, n;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x %u", &off, &n) != 2)
		return -EINVAL;
	if ((off & 3) || off > 0x7ff0)
		return -EINVAL;
	if (n == 0 || n > 64)
		return -EINVAL;
	if (off + n * 4 > 0x8000)
		return -EINVAL;
	cr->rd_off = off;
	cr->rd_n = n;
	return count;
}

static int camraw_regdump_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	unsigned int i;

	if (!cr->rd_n)
		return 0;
	for (i = 0; i < cr->rd_n; i++)
		seq_printf(s, "%04x %08x\n", cr->rd_off + i * 4,
			   readl(cr->regs + cr->rd_off + i * 4));
	return 0;
}

static int camraw_regdump_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_regdump_show, inode->i_private);
}

static const struct file_operations camraw_regdump_fops = {
	.owner = THIS_MODULE,
	.open = camraw_regdump_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = camraw_regdump_write,
};

static ssize_t camraw_cqsched_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	char buf[16];
	int val;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	if (val == 1) {
		/* program the CQ thread for the ring in camraw buffer */
		/*
		 * Order matters: BASEADDR and SIZE must be in place *before* CTL,
		 * because CTL bit 5 appears to make the thread run immediately.
		 * The old order wrote CTL first, so the engine started against
		 * whatever BASEADDR held (zero) and never executed anything --
		 * cqcnt stayed 0 while everything else looked healthy.
		 *
		 * Do NOT write 0x200 (CAM_REG_CAMCQ_CQ_EN).  The vendor driver
		 * only ever does read-modify-write on it, touching just bit20
		 * (SCQ mode: "SCQ does not support CQ recovery") and bit28
		 * (debug enable).  bits 1/4/8 have no definition anywhere in
		 * cam_regs.h, and a blind write has been observed to hang the
		 * block.  Drive only the per-thread registers here.
		 */
		writel(cr->cq_ntx ? cr->cq_ntx * 8 :
		       (cr->cq_wr ? cr->cq_wr * 8 : 0xDB8),
		       cr->regs + 0x218);
		writel((u32)cr->phys, cr->regs + 0x214);
		wmb();	/* descriptors are in coherent memory; order them first */
		writel(0x21, cr->regs + 0x210);
		cr->cq_armed = 1;
		cr->cq_started = 0;
		dev_info(cr->dev, "cqsched armed: base=%pad descs=%u/%u size=%u\n",
			 &cr->phys, cr->cq_ntx ? cr->cq_ntx : cr->cq_wr,
			 cr->cq_wr, (cr->cq_ntx ? cr->cq_ntx : cr->cq_wr) * 8);
	} else {
		cr->cq_armed = 0;
		dev_info(cr->dev, "cqsched disarmed\n");
	}
	return count;
}
static const struct file_operations camraw_cqsched_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = camraw_cqsched_write,
	.llseek = default_llseek,
};

static int camraw_gce_run(struct camraw_dev *cr, u8 subsys, int cq_mode)
{
	struct cmdq_pkt pkt;
	int ret;

	if (!cr->cmdq)
		return -ENODEV;

	ret = cmdq_pkt_create(cr->cmdq, &pkt, 512);
	if (ret)
		return ret;

	if (cq_mode == 1) {
		cmdq_pkt_write(&pkt, subsys, 0x200, 0x112);
		cmdq_pkt_write(&pkt, subsys, 0x218, CQMIN_BYTES);
		cmdq_pkt_write(&pkt, subsys, 0x214, (u32)cr->phys);
		/* MODE immediate: continuous (0x21) never retires without a
		 * sync event and the vendor's Set_CQ_immediate() uses mode 1.
		 */
		cmdq_pkt_write(&pkt, subsys, 0x210, 0x11);
		cmdq_pkt_write(&pkt, subsys, 0x74, 0);
		cmdq_pkt_write(&pkt, subsys, 0x74, 1);
	} else if (cq_mode == 2) {
		/* trigger only: the ring is already armed by cqmin */
		cmdq_pkt_write(&pkt, subsys, 0x74, 0);
		cmdq_pkt_write(&pkt, subsys, 0x74, 1);
	} else {
		/* single write used to probe the subsys id */
		cmdq_pkt_write(&pkt, subsys, 0x482c, 0x1234);
	}

	cmdq_pkt_eoc(&pkt);
	dma_sync_single_for_device(cr->cmdq->chan->mbox->dev, pkt.pa_base,
				   pkt.cmd_buf_size, DMA_TO_DEVICE);
	ret = mbox_send_message(cr->cmdq->chan, &pkt);
	cr->gce_send_ret = ret;
	if (ret < 0) {
		dev_err(cr->dev, "mbox_send_message failed %d\n", ret);
		cmdq_pkt_destroy(cr->cmdq, &pkt);
		return ret;
	}
	mbox_client_txdone(cr->cmdq->chan, 0);
	{
		struct device *gce = cr->cmdq->chan->mbox->dev;

		pm_runtime_get_sync(gce);
		msleep(5);
		if (cr->gce_regs) {
			void __iomem *th = cr->gce_regs + 0x100 + 12 * 0x80;

			dev_info(cr->dev,
				 "gce th12: en=%08x st=%08x cur=%08x end=%08x\n",
				 readl(th + 0x04), readl(th + 0x0c),
				 readl(th + 0x20), readl(th + 0x24));
		}
		pm_runtime_put_autosuspend(gce);
	}
	msleep(30);
	cmdq_pkt_destroy(cr->cmdq, &pkt);
	return 0;
}

static ssize_t camraw_gce_write(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	char buf[64];
	unsigned int subsys = 0, cq = 0;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%u %u", &subsys, &cq) != 2)
		return -EINVAL;
	dev_info(cr->dev, "gce run subsys=%u cq=%u\n", subsys, cq);
	return camraw_gce_run(cr, subsys, cq) ?: count;
}
static const struct file_operations camraw_gce_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = camraw_gce_write,
	.llseek = default_llseek,
};

/*
 * swp1 -- probe CTL_SW_PASS1_DONE (0x0080) / CTL_SW_SUB_CTL (0x0084).
 *
 * Neither PASS1_DONE has ever been observed on this SoC.  INT1 bit14
 * (HW_PASS1_DON_ST) and bit16 (SW_PASS1_DON_ST) have never appeared in any
 * captured STATUSX, and CAMSV's INT_STATUS never shows bit11/bit12 either.
 * Without a frame-end signal the continuous CQ thread never runs and IMGO
 * never flushes its FIFO -- which is the exact state both engines are in.
 *
 * ISP7.1 documents the mechanism for its own variant (mtk_cam-raw.c):
 *
 *   REG_CTL_SW_PASS1_DONE (0x0c8 there, 0x0080 here) is written by the
 *   per-frame SUB table.  CAMSYS_IRQ_FRAME_DONE is raised ONLY from
 *   SW_PASS1_DON_ST, so this register must keep SW_DONE_SAMPLE_EN (BIT(8))
 *   set.  The vendor programs SW_DONE_SAMPLE_EN | subsample_ratio, which is
 *   0x100 when nothing is subsampled.  Writing 0 clears the enable and
 *   FRAME_DONE is never emitted.
 *
 * But MT6833 also has an independent hardware path (bit14) that ISP7.1 does
 * not, so "bit8 must be set" cannot simply be assumed -- it has to be
 * measured.  Writing 0x100 here and watching whether p1_sw_cnt starts moving
 * is that measurement.  The vendor kernel never writes 0x0080 itself (zero
 * hits for CAM_REG_CTL_SW_PASS1_DONE in camera_isp.c), which means on the
 * stock stack this register is armed per frame by the Android HAL through CQ.
 *
 *   echo 100     > swp1	# 0x0080 <- 0x100, outer (staging) page only
 *   echo "100 i" > swp1	# both outer and inner page
 *   echo 0       > swp1	# clear again
 *   cat swp1		# state + frame-end counters
 */
static ssize_t camraw_swp1_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct camraw_dev *cr = m->private;
	char buf[32], flag = 0;
	unsigned int val, out, in = 0;
	int n, both;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	n = sscanf(buf, "%x %c", &val, &flag);
	if (n < 1)
		return -EINVAL;
	both = (n == 2 && (flag == 'i' || flag == 'I') && cr->inner);

	writel(val, cr->regs + CAM_REG_CTL_SW_PASS1_DONE);
	if (both)
		writel(val, cr->inner + CAM_REG_CTL_SW_PASS1_DONE);
	wmb();

	out = readl(cr->regs + CAM_REG_CTL_SW_PASS1_DONE);
	if (cr->inner)
		in = readl(cr->inner + CAM_REG_CTL_SW_PASS1_DONE);
	cr->swp1_last = val;
	dev_info(cr->dev,
		 "swp1: 0x0080 <- %08x%s  out=%08x in=%08x  int_en=%08x\n",
		 val, both ? " (outer+inner)" : " (outer only)", out, in,
		 readl(cr->regs + CAM_REG_RAW_INT_EN));
	return count;
}

static int camraw_swp1_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	unsigned int en = readl(cr->regs + CAM_REG_RAW_INT_EN);

	seq_printf(s, "0x0080 out=%08x in=%08x  (swp1_last=%08x)\n",
		   readl(cr->regs + CAM_REG_CTL_SW_PASS1_DONE),
		   cr->inner ? readl(cr->inner + CAM_REG_CTL_SW_PASS1_DONE) : 0,
		   cr->swp1_last);
	seq_printf(s, "0x0084 out=%08x in=%08x\n",
		   readl(cr->regs + CAM_REG_CTL_SW_SUB_CTL),
		   cr->inner ? readl(cr->inner + CAM_REG_CTL_SW_SUB_CTL) : 0);
	seq_printf(s, "int_en=%08x  vs=%u sof=%u hw_p1=%u sw_p1=%u\n", en,
		   !!(en & CAMRAW_INT1_VS), !!(en & CAMRAW_INT1_SOF),
		   !!(en & CAMRAW_INT1_HW_P1_DONE),
		   !!(en & CAMRAW_INT1_SW_P1_DONE));
	seq_printf(s, "counters irq=%u vs=%u sof=%u hw_p1_done=%u sw_p1_done=%u\n",
		   cr->irq_count, cr->p1_vs_cnt, cr->p1_sof_cnt,
		   cr->p1_hw_cnt, cr->p1_sw_cnt);
	seq_printf(s, "tg=%08x frm=%08x imgo_err=%08x cqcnt=%08x\n",
		   readl(cr->regs + CAM_REG_TG_INTER_ST),
		   readl(cr->regs + CAM_REG_TG_FRMSIZE_ST),
		   readl(cr->regs + CAM_REG_IMGO_ERR),
		   readl(cr->regs + CAM_REG_DMA_CQ_CNT));
	return 0;
}

static int camraw_swp1_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_swp1_show, inode->i_private);
}

static const struct file_operations camraw_swp1_fops = {
	.owner = THIS_MODULE,
	.open = camraw_swp1_open,
	.read = seq_read,
	.write = camraw_swp1_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static int camraw_irqstats_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	unsigned int i;

	seq_printf(s, "irq_count=%u noack=%u last_st=%08x last_st2=%08x seen_n=%u\n",
		   cr->irq_count, cr->last_noack, cr->last_st, cr->last_st2,
		   cr->status_cnt);
	for (i = 0; i < 8; i++)
		seq_printf(s, "seen[%d]=%08x\n", i, cr->status_seen[i]);
	seq_printf(s, "frame_end: vs=%u sof=%u hw_p1_done=%u sw_p1_done=%u\n",
		   cr->p1_vs_cnt, cr->p1_sof_cnt, cr->p1_hw_cnt, cr->p1_sw_cnt);
	/* 0x0104/0x0108 are deliberately NOT re-read here.  Both are
	 * destructive, so eating the status would silently corrupt the
	 * counters above on every cat.
	 */
	seq_printf(s, "int2=%08x int5=%08x\n",
		   readl(cr->regs + CAM_REG_INT2_STATUS),
		   readl(cr->regs + CAM_REG_INT5_STATUS));
	seq_printf(s, "tg=%08x imgo_err=%08x cqcnt=%08x\n",
		   readl(cr->regs + CAM_REG_TG_INTER_ST),
		   readl(cr->regs + CAM_REG_IMGO_ERR),
		   readl(cr->regs + CAM_REG_DMA_CQ_CNT));
	return 0;
}
static int camraw_irqstats_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_irqstats_show, inode->i_private);
}
static const struct file_operations camraw_irqstats_fops = {
	.owner = THIS_MODULE,
	.open = camraw_irqstats_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * larb16 is the SMI larb that CAM_A hangs off: port 0 is IMGO, port 2 is the
 * CQ descriptor fetch (CQI_R1).  This window exists because the obvious theory
 * -- "the larb never resumes, so mtk_smi_larb_resume() never runs
 * config_port() and F_MMU_EN is never written" -- needed a readback to test.
 *
 * It was tested on b518 and the theory is wrong: ports 1 and 3, which no
 * driver ever puts in larb_mmu->mmu, read back with F_MMU_EN already set, so
 * the bit is a hardware/LK default rather than something config_port()
 * establishes.  Keep this knob anyway: it is the cheapest way to prove the
 * transport is alive before blaming the CQ engine.
 */
static int camraw_larb_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	int i;

	if (!cr->larb16) {
		seq_puts(s, "larb16 not mapped\n");
		return 0;
	}

	seq_printf(s, "consumer pm: %s\n",
		   pm_runtime_active(cr->dev) ? "active" : "suspended");
	for (i = 0; i < 4; i++) {
		u32 v = readl(cr->larb16 + CAMRAW_LARB_NONSEC_CON(i));

		seq_printf(s, "port%d %03x = %08x  mmu_en=%u\n",
			   i, CAMRAW_LARB_NONSEC_CON(i), v,
			   !!(v & CAMRAW_F_MMU_EN));
	}
	seq_printf(s, "imgo/cq base = %pad  (dma_alloc_coherent result)\n",
		   &cr->phys);
	seq_printf(s, "physbuf phys  = %pa\n", &cr->pphys);
	/*
	 * If the two addresses above live in different spaces, the engines need
	 * translation and mmu_en must read 1.  If mmu_en reads 0, the value in
	 * 0x214 / IMGO_BASE_ADDR is being used as a physical address.
	 */
	return 0;
}
static int camraw_larb_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_larb_show, inode->i_private);
}
static const struct file_operations camraw_larb_fops = {
	.owner = THIS_MODULE,
	.open = camraw_larb_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t camraw_pbuf_read(struct file *file, char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	loff_t pos = *ppos;

	if (pos >= cr->psize)
		return 0;
	if (count > cr->psize - pos)
		count = cr->psize - pos;
	if (copy_to_user(ubuf, (char *)cr->pvirt + pos, count))
		return -EFAULT;
	*ppos = pos + count;
	return count;
}

static ssize_t camraw_pbuf_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	loff_t pos = *ppos;

	if (pos >= cr->psize)
		return -ENOSPC;
	if (count > cr->psize - pos)
		count = cr->psize - pos;
	if (copy_from_user((char *)cr->pvirt + pos, ubuf, count))
		return -EFAULT;
	*ppos = pos + count;
	return count;
}


static ssize_t camraw_poke_write(struct file *file, const char __user *ubuf,
                                 size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	char buf[96];
	u32 off, val;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sscanf(buf, "%x %x", &off, &val) != 2)
		return -EINVAL;
	if (off > 0xffff || (off & 3))
		return -EINVAL;

	writel(val, cr->regs + off);
	dev_info(cr->dev, "camraw poke %05x = %08x (read %08x)\n",
		 off, val, readl(cr->regs + off));
	return count;
}

static const struct file_operations camraw_poke_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = camraw_poke_write,
	.llseek = default_llseek,
};

static const struct file_operations camraw_pbuf_fops = {
	.owner = THIS_MODULE,
	.open = camraw_open,
	.read = camraw_pbuf_read,
	.write = camraw_pbuf_write,
	.llseek = default_llseek,
};

static ssize_t camraw_pphys_read(struct file *file, char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	char buf[64];
	int n = scnprintf(buf, sizeof(buf), "%pa\n", &cr->pphys);

	return simple_read_from_buffer(ubuf, count, ppos, buf, n);
}

static const struct file_operations camraw_pphys_fops = {
	.owner = THIS_MODULE,
	.open = camraw_open,
	.read = camraw_pphys_read,
	.llseek = default_llseek,
};

static ssize_t camraw_gcepa_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct camraw_dev *cr = file->private_data;
	char buf[64];
	unsigned int addr = 0, val = 0, cq = 0;
	struct cmdq_pkt pkt;
	int ret;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (sscanf(buf, "%x %x %u", &addr, &val, &cq) < 2)
		return -EINVAL;
	if (!cr->cmdq)
		return -ENODEV;

	ret = cmdq_pkt_create(cr->cmdq, &pkt, 512);
	if (ret)
		return ret;

	if (cq) {
		/* full CAM_A CQ start sequence via physical-address GCE writes */
		cmdq_pkt_write_pa(&pkt, 0, 0x1a030000, 0x200, 0x112);
		cmdq_pkt_write_pa(&pkt, 0, 0x1a030000, 0x210, 0x11);
		cmdq_pkt_write_pa(&pkt, 0, 0x1a030000, 0x218, 0xDB8);
		cmdq_pkt_write_pa(&pkt, 0, 0x1a030000, 0x214, (u32)cr->phys);
		cmdq_pkt_write_pa(&pkt, 0, 0x1a030000, 0x074, 0);
		cmdq_pkt_write_pa(&pkt, 0, 0x1a030000, 0x074, 1);
	} else {
		cmdq_pkt_write_pa(&pkt, 0, addr & ~0xffffUL, addr & 0xffff, val);
	}
	cmdq_pkt_eoc(&pkt);
	dma_sync_single_for_device(cr->cmdq->chan->mbox->dev, pkt.pa_base,
				   pkt.cmd_buf_size, DMA_TO_DEVICE);
	ret = mbox_send_message(cr->cmdq->chan, &pkt);
	cr->gce_send_ret = ret;
	if (ret < 0) {
		dev_err(cr->dev, "gcepa send failed %d\n", ret);
		cmdq_pkt_destroy(cr->cmdq, &pkt);
		return ret;
	}
	mbox_client_txdone(cr->cmdq->chan, 0);
	msleep(30);
	cmdq_pkt_destroy(cr->cmdq, &pkt);
	dev_info(cr->dev, "gcepa: addr=%x val=%x cq=%u sent\n", addr, val, cq);
	return count;
}
static const struct file_operations camraw_gcepa_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = camraw_gcepa_write,
	.llseek = default_llseek,
};

/*
 * gcedbg -- everything needed to tell whether the GCE is actually running,
 * readable without a serial console.  dmesg cannot be read over the bring-up
 * console (the log comes out at boot but later reads return nothing usable),
 * so the state the gce/gcepa knobs used to print has to be exposed here.
 */
static int camraw_gcedbg_show(struct seq_file *s, void *unused)
{
	struct camraw_dev *cr = s->private;
	void __iomem *th;

	seq_printf(s, "cmdq=%s send_ret=%d gce_regs=%s\n",
		   cr->cmdq ? "present" : "NULL", cr->gce_send_ret,
		   cr->gce_regs ? "mapped" : "NULL");
	if (!cr->gce_regs) {
		seq_puts(s, "no gce window\n");
	} else {
		th = cr->gce_regs + 0x100 + 12 * 0x80;
		seq_printf(s, "th12 en=%08x st=%08x cur=%08x end=%08x\n",
			   readl(th + 0x04), readl(th + 0x0c),
			   readl(th + 0x20), readl(th + 0x24));
	}
	seq_printf(s, "cam_a 200=%08x 210=%08x 214=%08x 218=%08x\n",
		   readl(cr->regs + 0x200), readl(cr->regs + 0x210),
		   readl(cr->regs + 0x214), readl(cr->regs + 0x218));
	seq_printf(s, "cam_a 004=%08x 014=%08x 07c=%08x cqcnt=%08x 0d8=%08x\n",
		   readl(cr->regs + 0x004), readl(cr->regs + 0x014),
		   readl(cr->regs + 0x07c), readl(cr->regs + 0x40ac),
		   readl(cr->regs + 0x0d8));
	seq_printf(s, "phys=%pad\n", &cr->phys);
	return 0;
}

static int camraw_gcedbg_open(struct inode *inode, struct file *file)
{
	return single_open(file, camraw_gcedbg_show, inode->i_private);
}

static const struct file_operations camraw_gcedbg_fops = {
	.owner = THIS_MODULE,
	.open = camraw_gcedbg_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int mtk_camraw_probe(struct platform_device *pdev)
{
	struct camraw_dev *cr;
	int ret;

	cr = devm_kzalloc(&pdev->dev, sizeof(*cr), GFP_KERNEL);
	if (!cr)
		return -ENOMEM;
	cr->dev = &pdev->dev;
	cr->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(cr->regs))
		return PTR_ERR(cr->regs);
	cr->num_clks = devm_clk_bulk_get_all(&pdev->dev, &cr->clks);
	if (cr->num_clks < 0)
		dev_warn(&pdev->dev, "no clocks: %d\n", cr->num_clks);
	else {
		ret = clk_bulk_prepare_enable(cr->num_clks, cr->clks);
		if (ret)
			dev_warn(&pdev->dev, "clk enable failed %d\n", ret);
		dev_info(&pdev->dev, "enabled %d clocks\n", cr->num_clks);
	}
	pdev->dev.dma_mask = &pdev->dev.coherent_dma_mask;
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	cr->camsys = devm_ioremap(&pdev->dev, CAMRAW_CAMSYS_BASE,
				  CAMRAW_CAMSYS_SIZE);
	if (cr->camsys)
		dev_info(&pdev->dev, "camsys mapped, CG_CON=%08x\n",
			 readl(cr->camsys));
	else
		dev_warn(&pdev->dev, "camsys ioremap failed\n");

	cr->buf = dma_alloc_coherent(&pdev->dev, CAMRAW_SIZE, &cr->phys,
				     GFP_KERNEL);
	if (!cr->buf) {
		dev_err(&pdev->dev, "dma_alloc_coherent failed\n");
		return -ENOMEM;
	}
	memset(cr->buf, 0, CAMRAW_SIZE);

	cr->irq = platform_get_irq(pdev, 0);
	if (cr->irq < 0) {
		dev_warn(&pdev->dev, "no irq: %d\n", cr->irq);
	} else {
		ret = devm_request_irq(&pdev->dev, cr->irq, mtk_camraw_irq,
				       IRQF_TRIGGER_NONE, "mtk-camraw", cr);
		if (ret)
			dev_warn(&pdev->dev, "request_irq %d failed %d\n",
				 cr->irq, ret);
		else
			dev_info(&pdev->dev, "irq %d registered\n", cr->irq);
	}

	cr->psize = 0x10000;
	cr->pvirt = (void *)__get_free_pages(GFP_KERNEL | GFP_DMA32, 4);
	if (cr->pvirt) {
		cr->pphys = virt_to_phys(cr->pvirt);
		dev_info(&pdev->dev, "physbuf virt=%p phys=%pa size=%zu\n",
			 cr->pvirt, &cr->pphys, cr->psize);
	} else {
		dev_warn(&pdev->dev, "physbuf alloc failed\n");
	}

	cr->gce_regs = devm_ioremap(&pdev->dev, 0x10228000, 0x4000);
	if (!cr->gce_regs)
		dev_warn(&pdev->dev, "gce ioremap failed\n");

	cr->larb16 = devm_ioremap(&pdev->dev, 0x1a00f000, 0x1000);
	if (!cr->larb16)
		dev_warn(&pdev->dev, "larb16 ioremap failed\n");

	/* CAM_A has a second (inner) register page at +0x8000.  The TG enable
	 * bits have to be written there too: MT6895's apply_cq() does exactly
	 * this for CMOS_EN / TG_VFDATA_EN and notes that without it the sensor
	 * streams and seninf forwards vsync while the TG never starts a frame.
	 */
	/* 0x8000, not CAMRAW_CAMSYS_SIZE (0x1000): the TG block sits at
	 * 0x1f00, well past a 4 KiB window.
	 */
	cr->inner = devm_ioremap(&pdev->dev, 0x1a038000, 0x8000);
	if (cr->inner)
		dev_info(&pdev->dev, "inner mapped, TG_SEN_MODE=%08x VF_CON=%08x\n",
			 readl(cr->inner + 0x1f00), readl(cr->inner + 0x1f04));
	else
		dev_warn(&pdev->dev, "inner ioremap failed\n");

	cr->camsys_rawa = devm_ioremap(&pdev->dev, CAMRAW_CAMSYS_RAWA_BASE,
				       CAMRAW_CAMSYS_SIZE);
	if (cr->camsys_rawa)
		dev_info(&pdev->dev, "camsys_rawa mapped, CG_CON=%08x\n",
			 readl(cr->camsys_rawa));
	else
		dev_warn(&pdev->dev, "camsys_rawa ioremap failed\n");
	cr->cs_n = 0x40;
	cr->ra_n = 8;
	/* 0 is a legal status value; a zeroed table makes the ISR think it has
	 * already reported it, which is why "irq#" never showed up in dmesg.
	 */
	memset(cr->status_seen, 0xff, sizeof(cr->status_seen));

	cr->cmdq = cmdq_mbox_create(&pdev->dev, 0);
	if (IS_ERR(cr->cmdq)) {
		dev_warn(&pdev->dev, "cmdq client failed %ld\n",
			 PTR_ERR(cr->cmdq));
		cr->cmdq = NULL;
	} else {
		dev_info(&pdev->dev, "cmdq client ready\n");
	}

	cr->dir = debugfs_create_dir("camraw", NULL);
	debugfs_create_file("size", 0444, cr->dir, cr,
					 &camraw_size_fops);
	debugfs_create_file("swp1", 0644, cr->dir, cr,
				 &camraw_swp1_fops);
	debugfs_create_file("irqstats", 0444, cr->dir, cr,
					 &camraw_irqstats_fops);
	debugfs_create_file("physbuf", 0644, cr->dir, cr,
					 &camraw_pbuf_fops);
	debugfs_create_file("physaddr", 0444, cr->dir, cr,
					 &camraw_pphys_fops);
	debugfs_create_file("poke", 0200, cr->dir, cr,
					 &camraw_poke_fops);
	debugfs_create_file("cqreset", 0200, cr->dir, cr,
					 &camraw_cqreset_fops);
	debugfs_create_file("cqfill", 0200, cr->dir, cr,
					 &camraw_cqfill_fops);
	debugfs_create_file("cqsize", 0200, cr->dir, cr,
					 &camraw_cqsize_fops);
	debugfs_create_file("cqdump", 0444, cr->dir, cr,
					 &camraw_cqdump_fops);
	debugfs_create_file("camsys", 0644, cr->dir, cr,
					 &camraw_camsys_fops);
	debugfs_create_file("camsysdump", 0644, cr->dir, cr,
					 &camraw_camsysdump_fops);
	debugfs_create_file("rawadump", 0644, cr->dir, cr,
					 &camraw_rawadump_fops);
	debugfs_create_file("rawa", 0644, cr->dir, cr,
					 &camraw_rawa_fops);
	debugfs_create_file("replay", 0644, cr->dir, cr,
					 &camraw_replay_fops);
	debugfs_create_file("cqgold", 0644, cr->dir, cr,
					 &camraw_cqgold_fops);
	debugfs_create_file("cqmin", 0644, cr->dir, cr,
					 &camraw_cqmin_fops);
	debugfs_create_file("cqsched", 0200, cr->dir, cr,
					 &camraw_cqsched_fops);
	debugfs_create_file("regdump", 0644, cr->dir, cr,
					 &camraw_regdump_fops);
	debugfs_create_file("gce", 0200, cr->dir, cr,
					 &camraw_gce_fops);
	debugfs_create_file("gcepa", 0200, cr->dir, cr,
					 &camraw_gcepa_fops);
	debugfs_create_file("gcedbg", 0444, cr->dir, cr,
					 &camraw_gcedbg_fops);
	cr->f_frame = debugfs_create_file("frame", 0644, cr->dir, cr,
					  &camraw_frame_fops);
	debugfs_create_file("larb", 0444, cr->dir, cr, &camraw_larb_fops);
	platform_set_drvdata(pdev, cr);
	dev_info(&pdev->dev, "camraw buf phys=%pad size=%u\n", &cr->phys,
		 CAMRAW_SIZE);

	/*
	 * Runtime PM exists because this device does DMA through larb16 and should
	 * hold its supplier awake while it does.  It is NOT what enables the MMU:
	 * F_MMU_EN already reads back set on larb16 ports nobody configured, i.e.
	 * it is a default.  Measured on b518 -- do not re-derive this.
	 *
	 * platform_set_drvdata() must still precede this: the resume path starts
	 * from dev_get_drvdata(), same trap as in mtk-smi.c.
	 */
	pm_runtime_enable(&pdev->dev);
	ret = pm_runtime_resume_and_get(&pdev->dev);
	if (ret)
		dev_warn(&pdev->dev,
			 "pm_runtime_resume_and_get failed %d\n", ret);
	else
		dev_info(&pdev->dev, "runtime active\n");

	return 0;
}

static void mtk_camraw_remove(struct platform_device *pdev)
{
	struct camraw_dev *cr = platform_get_drvdata(pdev);

	debugfs_remove_recursive(cr->dir);
	pm_runtime_put_sync(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	dma_free_coherent(&pdev->dev, CAMRAW_SIZE, cr->buf, cr->phys);
}

static const struct of_device_id mtk_camraw_of_match[] = {
	{ .compatible = "mediatek,mt6833-camraw" },
	{ }
};
MODULE_DEVICE_TABLE(of, mtk_camraw_of_match);

static struct platform_driver mtk_camraw_driver = {
	.probe = mtk_camraw_probe,
	.remove = mtk_camraw_remove,
	.driver = {
		.name = "mtk-camraw",
		.of_match_table = mtk_camraw_of_match,
	},
};
module_platform_driver(mtk_camraw_driver);
MODULE_LICENSE("GPL");
