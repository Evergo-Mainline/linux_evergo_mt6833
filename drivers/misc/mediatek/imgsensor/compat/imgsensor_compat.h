/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Force-included into every file of this driver (see src/Makefile).
 */
#ifndef __MTK_IMGSENSOR_COMPAT_H__
#define __MTK_IMGSENSOR_COMPAT_H__

#include <linux/kernel.h>
#include <linux/string.h>

/*
 * strncpy() is gone from the kernel, replaced by strscpy().  These call sites
 * cannot simply switch: most of them copy a shorter string into a fixed-size
 * field and rely on the tail being zero-padded, which strscpy() does not do
 * (it only NUL-terminates).  Keep a shim with the original semantics.
 */
static inline char *imgsensor_strncpy(char *dst, const char *src, size_t len)
{
	size_t n = strnlen(src, len);

	memcpy(dst, src, n);
	memset(dst + n, 0, len - n);
	return dst;
}

#define strncpy(dst, src, len)	imgsensor_strncpy((char *)(dst), (src), (len))

#endif
