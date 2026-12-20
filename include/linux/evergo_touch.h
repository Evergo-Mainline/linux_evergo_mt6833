/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_EVERGO_TOUCH_H
#define _LINUX_EVERGO_TOUCH_H

#include <linux/kconfig.h>

/*
 * The K16A panel and the Novatek NT36672C touch controller share one TDDI
 * module.  Putting the panel into sleep / removing its rails also resets the
 * touch core, which loses the application firmware downloaded by
 * nt36xxx.c.  Tell the touch driver about panel power transitions so it can
 * stop the interrupt handler before the panel goes down and reload the
 * firmware once the panel is up again.
 */
#if IS_ENABLED(CONFIG_TOUCHSCREEN_NOVATEK_NVT36672C)
void evergo_touch_display_off(void);
void evergo_touch_display_on(void);
#else
static inline void evergo_touch_display_off(void) { }
static inline void evergo_touch_display_on(void) { }
#endif

#endif /* _LINUX_EVERGO_TOUCH_H */
