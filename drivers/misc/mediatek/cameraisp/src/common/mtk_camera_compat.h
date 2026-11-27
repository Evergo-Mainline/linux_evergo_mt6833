/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2015 MediaTek Inc.
 *
 * Shims for the handful of vendor-only kernel services that MTK's ISP6S
 * driver calls but that mainline does not provide.
 *
 * Everything here is deliberately a no-op rather than an emulation: none of
 * it is on the path between "userspace arms CQ thread 0" and "IMGO writes a
 * frame", so leaving it inert keeps the register-level behaviour identical
 * to the vendor driver while letting the file build.
 */

#ifndef _MTK_CAMERA_COMPAT_H
#define _MTK_CAMERA_COMPAT_H

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/types.h>

/*
 * Make the driver take its own pm_wakeup branches. It guards every wakelock
 * use with IS_ENABLED(CONFIG_PM_WAKELOCKS) and already has a complete
 * wakeup_source implementation on that side; the other side is the old
 * Android wake_lock API, which no longer exists.
 */
#define CONFIG_PM_WAKELOCKS 1

/*
 * mainline dropped strncpy(). Keep its exact semantics instead of aliasing
 * strscpy(): several call sites pass an explicit length shorter than the
 * source (deliberate truncation) and some cast the destination to void *,
 * neither of which strscpy()'s array checks accept.
 */
static inline char *mtk_strncpy(char *dst, const char *src, size_t len)
{
	size_t n = strnlen(src, len);

	memcpy(dst, src, n);
	memset(dst + n, 0, len - n);
	return dst;
}

#define strncpy(dst, src, len)	\
	mtk_strncpy((char *)(dst), (src), (len))

/*
 * Vendor SMI has a hang-detect dump that walks the larb state and prints it.
 * mainline's mtk-smi exposes no equivalent, and the driver only calls it on
 * error paths that print their own diagnostics anyway.
 */
static inline void mtk_smi_dbg_hang_detect(const char *user_string)
{
}

/*
 * Vendor cam_timesync converts the ISP's arch counter into "monotonic" and
 * "boot" timelines. This tree has no cam_timesync, so treat the hardware
 * tick as already being in the timeline the caller wants. The value is only
 * used for the per-frame timestamp that goes back to userspace; it does not
 * influence when a frame is captured.
 */
static inline void archcounter_timesync_init(u32 enable)
{
}

static inline u64 archcounter_timesync_to_monotonic(u64 hw_tick)
{
	return hw_tick;
}

static inline u64 archcounter_timesync_to_boot(u64 hw_tick)
{
	return hw_tick;
}

#endif /* _MTK_CAMERA_COMPAT_H */
