// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2015 MediaTek Inc.
 *
 * Stubs for MTK's ISP QoS module (cam_qos.c in the vendor tree).
 *
 * The real implementation votes camera bandwidth into the vendor mmqos
 * interconnect provider and picks an ISP clock level out of the DT
 * operating-points table. mainline has neither, and this driver enables its
 * clocks with plain clk_prepare_enable() from DT named-clock lists, so the
 * votes are inert here. Keep them returning success so the call sites'
 * error paths stay quiet.
 */

#include <linux/kernel.h>
#include <linux/module.h>

#include "inc/cam_qos.h"

int SV_SetPMQOS(enum E_QOS_OP cmd, enum ISP_IRQ_TYPE_ENUM module,
		unsigned int *pvalue)
{
	return 0;
}
EXPORT_SYMBOL_GPL(SV_SetPMQOS);

int ISP_SetPMQOS(enum E_QOS_OP cmd, enum ISP_IRQ_TYPE_ENUM module,
		 unsigned int *pvalue)
{
	return 0;
}
EXPORT_SYMBOL_GPL(ISP_SetPMQOS);
