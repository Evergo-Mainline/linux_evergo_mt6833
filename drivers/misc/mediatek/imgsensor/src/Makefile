# SPDX-License-Identifier: GPL-2.0
#
# subdir-ccflags-y (not ccflags-y): every sensor subdriver and platform
# directory needs these, and ccflags-y would only reach this directory.
#
# The mt6853/ directories must come before common/v1_1/camera_hw: both ship an
# imgsensor_platform.h behind the same include guard, and only the platform
# copy defines MIPI_SWITCH, which imgsensor_cfg_table.c uses unconditionally.
# The include order also puts common/v1_1 ahead of inc/ for the few names that
# exist in both, which is how the vendor build was laid out too.

IMGSENSOR := $(srctree)/drivers/misc/mediatek/imgsensor

# Several quoted includes here collide with kernel headers - the worst is
# "regulator/regulator.h", which happily resolves to include/uapi/regulator/
# regulator.h because the kernel's -I paths come before ours.  -iquote is
# searched before any -I for "..." includes, so listing our directories that
# way makes the driver's own headers win while -I below still covers the
# angle-bracket ones.
subdir-ccflags-y += -iquote$(IMGSENSOR)/compat \
             -iquote$(IMGSENSOR)/inc \
             -iquote$(IMGSENSOR)/src/mt6853/camera_hw_mt6833 \
             -iquote$(IMGSENSOR)/src/mt6853/seninf_mt6833 \
             -iquote$(IMGSENSOR)/src/common/v1_1 \
             -iquote$(IMGSENSOR)/src/common/v1_1/camera_hw

subdir-ccflags-y += -include $(IMGSENSOR)/compat/imgsensor_compat.h
subdir-ccflags-y += -I$(IMGSENSOR)/compat
subdir-ccflags-y += -I$(IMGSENSOR)/inc
subdir-ccflags-y += -I$(IMGSENSOR)/src/mt6853/camera_hw_mt6833
subdir-ccflags-y += -I$(IMGSENSOR)/src/mt6853/seninf_mt6833
subdir-ccflags-y += -I$(IMGSENSOR)/src/common/v1_1
subdir-ccflags-y += -I$(IMGSENSOR)/src/common/v1_1/camera_hw
subdir-ccflags-y += -I$(srctree)/drivers/i2c/busses

obj-y += ../compat/
obj-y += common/v1_1/
obj-y += mt6853/
