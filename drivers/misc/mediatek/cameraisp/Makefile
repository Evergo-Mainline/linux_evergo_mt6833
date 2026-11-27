# SPDX-License-Identifier: GPL-2.0
#
# MediaTek ISP6S camera ISP (mt6853/mt6833).

obj-$(CONFIG_MTK_CAMERA_ISP_RAW_SUPPORT) += mtk_camera_isp_6s.o

mtk_camera_isp_6s-y := \
	src/isp_6s/camera_isp.o \
	src/isp_6s/cam_qos_stub.o

ccflags-y += -I$(src)/src/isp_6s
ccflags-y += -I$(src)/src/isp_6s/inc
ccflags-y += -I$(src)/src/common
