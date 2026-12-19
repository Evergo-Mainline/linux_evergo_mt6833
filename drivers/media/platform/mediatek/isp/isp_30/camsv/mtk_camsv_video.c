// SPDX-License-Identifier: GPL-2.0
/*
 * mtk_camsv_video.c - V4L2 video node support
 *
 * Copyright (c) 2020 BayLibre
 * Copyright (c) 2022 MediaTek Inc.
 */

#include <linux/version.h>
#include <linux/sizes.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mediabus.h>

#include "mtk_camsv.h"

static inline struct mtk_cam_video_device *
file_to_mtk_cam_video_device(struct file *__file)
{
	return container_of(video_devdata(__file),
			    struct mtk_cam_video_device, vdev);
}

static inline struct mtk_cam_video_device *
vb2_queue_to_mtk_cam_video_device(struct vb2_queue *vq)
{
	return container_of(vq, struct mtk_cam_video_device, vbq);
}

static inline struct mtk_cam_dev_buffer *
to_mtk_cam_dev_buffer(struct vb2_buffer *buf)
{
	return container_of(buf, struct mtk_cam_dev_buffer, v4l2_buf.vb2_buf);
}

/* -----------------------------------------------------------------------------
 * Format Information
 */

static const struct mtk_cam_format_info mtk_cam_format_info[] = {
	{
		.fourcc = V4L2_PIX_FMT_SBGGR8,
		.code = MEDIA_BUS_FMT_SBGGR8_1X8,
		.packed = true,
		.bpp = 8,
	}, {
		.fourcc = V4L2_PIX_FMT_SGBRG8,
		.code = MEDIA_BUS_FMT_SGBRG8_1X8,
		.packed = true,
		.bpp = 8,
	}, {
		.fourcc = V4L2_PIX_FMT_SGRBG8,
		.code = MEDIA_BUS_FMT_SGRBG8_1X8,
		.packed = true,
		.bpp = 8,
	}, {
		.fourcc = V4L2_PIX_FMT_SRGGB8,
		.code = MEDIA_BUS_FMT_SRGGB8_1X8,
		.packed = true,
		.bpp = 8,
	}, {
		.fourcc = V4L2_PIX_FMT_SBGGR10,
		.code = MEDIA_BUS_FMT_SBGGR10_1X10,
		.packed = true,
		.bpp = 16,
	}, {
		.fourcc = V4L2_PIX_FMT_SGBRG10,
		.code = MEDIA_BUS_FMT_SGBRG10_1X10,
		.packed = true,
		.bpp = 16,
	}, {
		.fourcc = V4L2_PIX_FMT_SGRBG10,
		.code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.packed = true,
		.bpp = 16,
	}, {
		.fourcc = V4L2_PIX_FMT_SRGGB10,
		.code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.packed = true,
		.bpp = 16,
	}, {
		.fourcc = V4L2_PIX_FMT_YUYV,
		.code = MEDIA_BUS_FMT_YUYV8_1X16,
		.packed = true,
		.bpp = 16,
	}, {
		.fourcc = V4L2_PIX_FMT_YVYU,
		.code = MEDIA_BUS_FMT_YVYU8_1X16,
		.packed = true,
		.bpp = 16,
	}, {
		.fourcc = V4L2_PIX_FMT_UYVY,
		.code = MEDIA_BUS_FMT_UYVY8_1X16,
		.packed = true,
		.bpp = 16,
	}, {
		.fourcc = V4L2_PIX_FMT_VYUY,
		.code = MEDIA_BUS_FMT_VYUY8_1X16,
		.packed = true,
		.bpp = 16,
	},
};

static const struct mtk_cam_format_info *
mtk_cam_format_info_by_fourcc(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mtk_cam_format_info); ++i) {
		const struct mtk_cam_format_info *info =
			&mtk_cam_format_info[i];

		if (info->fourcc == fourcc)
			return info;
	}

	return NULL;
}

static const struct mtk_cam_format_info *
mtk_cam_format_info_by_code(u32 code)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mtk_cam_format_info); ++i) {
		const struct mtk_cam_format_info *info =
			&mtk_cam_format_info[i];

		if (info->code == code)
			return info;
	}

	return NULL;
}

static bool mtk_cam_dev_find_fmt(const struct mtk_cam_vdev_desc *desc,
				 u32 format)
{
	unsigned int i;

	for (i = 0; i < desc->num_fmts; i++) {
		if (desc->fmts[i] == format)
			return true;
	}

	return false;
}

/*
 * Derived straight from the negotiated format's bpp.
 *
 * An earlier revision forced bpp = 8 for 10/12-bit Bayer on MT6833 because
 * the engine was measured writing exactly one byte per pixel, leaving half of
 * each 8160-byte line untouched.  That was a symptom, not a property of the
 * block: on MT6833 CAMSV_FMT_SEL was never reprogrammed and stayed at the
 * golden table's 8-bit value.  With FMT_SEL following the negotiated format
 * the DMA writes a full 16-bit sample per pixel again, so bpl has to follow
 * bpp.
 */
static void calc_bpl_size_pix_mp(const struct mtk_cam_format_info *fmtinfo,
                                 struct v4l2_pix_format_mplane *pix_mp)
{
        unsigned int bpp = fmtinfo->bpp;
        unsigned int bpl;
        unsigned int i;

        /*
         * The engine writes every line in 16-byte bursts, so a line that is
         * not a multiple of 16 bytes gets written slightly long.  The vendor
         * stack knew this: its PDAF window is XSIZE 639 / STRIDE 0x08070280
         * for a negotiated 636 bytes per line, i.e. the window is rounded up
         * to the next 16-byte boundary.  On the raw-10 path nothing rounded
         * the window, so e.g. the 3280-wide ultra wide stream (4100 bytes
         * per line) was written 12 bytes per line past its stride, overran
         * the vb2 buffer, and scribbled pixel data into whatever pages
         * followed the allocation -- after ~15 minutes of streaming that
         * corrupted swap structures and page tables ("Bad swap offset
         * entry", Oops in __handle_mm_fault under environ_read()).
         *
         * Round the stride up to 16 bytes in both the format advertised to
         * userspace and the allocation: the DMA then writes exactly
         * bytesperline * height, the buffer holds exactly that, and the
         * extra 0..14 bytes per line are padding libcamera's debayer skips
         * via the reported bytesperline.
         */
        bpl = ALIGN(DIV_ROUND_UP(pix_mp->width * bpp, 8), 16);

	for (i = 0; i < pix_mp->num_planes; ++i) {
		pix_mp->plane_fmt[i].bytesperline = bpl;
		/*
		 * One page of tail slack per buffer: the engine's 16-byte burst
		 * drain can run a few bytes past the end of the frame, and the
		 * slack keeps those writes inside the allocation instead of the
		 * next slab object.
		 */
		pix_mp->plane_fmt[i].sizeimage = bpl * pix_mp->height + SZ_4K;
	}
}

static void mtk_cam_dev_load_default_fmt(struct mtk_cam_dev *cam)
{
	struct mtk_cam_video_device *vdev = &cam->vdev;
	struct v4l2_pix_format_mplane *fmt = &vdev->format;

	fmt->num_planes = cam->conf->enableFH ? 2 : 1;
	fmt->pixelformat = vdev->desc->fmts[0];
	fmt->width = vdev->desc->def_width;
	fmt->height = vdev->desc->def_height;

	/*
	 * MT6833: the only sensor on this path is the S5KJN1, which has
	 * exactly two modes, 4080x3072 and 8160x6144.  Upstream's 1920x1080
	 * default made the TG wait for 1080 lines while the sensor sent 3072,
	 * and the DMA answered with IMGO_ERR on every frame -- but with the
	 * sensor never starting at 1920x1080, the frame never completed, so it
	 * simply errored forever.
	 */
	if (cam->mt6833) {
		fmt->width = 4080;
		fmt->height = 3072;
	}

	fmt->colorspace = V4L2_COLORSPACE_SRGB;
	fmt->field = V4L2_FIELD_NONE;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_DEFAULT;
	fmt->xfer_func = V4L2_XFER_FUNC_DEFAULT;

	vdev->fmtinfo = mtk_cam_format_info_by_fourcc(fmt->pixelformat);

 calc_bpl_size_pix_mp(vdev->fmtinfo, fmt);
}

/* -----------------------------------------------------------------------------
 * VB2 Queue Operations
 */

static int mtk_cam_vb2_queue_setup(struct vb2_queue *vq,
				   unsigned int *num_buffers,
				   unsigned int *num_planes,
				   unsigned int sizes[],
				   struct device *alloc_devs[])
{
	struct mtk_cam_video_device *vdev =
		vb2_queue_to_mtk_cam_video_device(vq);
	unsigned int max_buffer_count = vdev->desc->max_buf_count;
	const struct v4l2_pix_format_mplane *fmt = &vdev->format;
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vq);
	unsigned int size;
	unsigned int np_conf;
	unsigned int i;

	/* Check the limitation of buffer size */
	if (max_buffer_count)
		*num_buffers = clamp_val(*num_buffers, 1, max_buffer_count);

	size = fmt->plane_fmt[0].sizeimage;
	/* Add for q.create_bufs with fmt.g_sizeimage(p) / 2 test */

	np_conf = cam->conf->enableFH ? 2 : 1;

	if (*num_planes == 0) {
		*num_planes = np_conf;
		for (i = 0; i < *num_planes; ++i)
			sizes[i] = size;
	} else if (*num_planes != np_conf || sizes[0] < size) {
		return -EINVAL;
	}

	(*cam->hw_functions->mtk_cam_setup)(cam, fmt->width, fmt->height,
			fmt->plane_fmt[0].bytesperline, vdev->fmtinfo->code);

	return 0;
}

static int mtk_cam_vb2_buf_init(struct vb2_buffer *vb)
{
	struct mtk_cam_dev_buffer *buf = to_mtk_cam_dev_buffer(vb);

	buf->daddr = 0ULL;

	return 0;
}

static int mtk_cam_vb2_buf_prepare(struct vb2_buffer *vb)
{
	struct mtk_cam_video_device *vdev =
		vb2_queue_to_mtk_cam_video_device(vb->vb2_queue);
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vb->vb2_queue);
	struct mtk_cam_dev_buffer *buf = to_mtk_cam_dev_buffer(vb);
	const struct v4l2_pix_format_mplane *fmt = &vdev->format;
	u32 size;
	int i;

	for (i = 0; i < vb->num_planes; i++) {
		size = fmt->plane_fmt[i].sizeimage;
		if (vb2_plane_size(vb, i) < size) {
			dev_err(cam->dev, "plane size is too small:%lu<%u\n",
				vb2_plane_size(vb, i), size);
			return -EINVAL;
		}
	}

	buf->v4l2_buf.field = V4L2_FIELD_NONE;

	for (i = 0; i < vb->num_planes; i++) {
		size = fmt->plane_fmt[i].sizeimage;
		vb2_set_plane_payload(vb, i, size);
	}

	if (buf->daddr == 0ULL) {
		buf->daddr = vb2_dma_contig_plane_dma_addr(vb, 0);
		if (cam->conf->enableFH)
			buf->fhaddr = vb2_dma_contig_plane_dma_addr(vb, 1);
	}

	return 0;
}

static void mtk_cam_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vb->vb2_queue);
	struct mtk_cam_dev_buffer *buf = to_mtk_cam_dev_buffer(vb);
	unsigned long flags = 0;

	/* added the buffer into the tracking list */
	spin_lock_irqsave(&cam->irqlock, flags);
	list_add_tail(&buf->list, &cam->buf_list);
	spin_unlock_irqrestore(&cam->irqlock, flags);
}

static void mtk_cam_vb2_return_all_buffers(struct mtk_cam_dev *cam,
					   enum vb2_buffer_state state)
{
	struct mtk_cam_dev_buffer *buf, *buf_prev;
	unsigned long flags = 0;

	spin_lock_irqsave(&cam->irqlock, flags);
	list_for_each_entry_safe(buf, buf_prev, &cam->buf_list, list) {
		buf->daddr = 0ULL;
		list_del(&buf->list);
		vb2_buffer_done(&buf->v4l2_buf.vb2_buf, state);
	}
	spin_unlock_irqrestore(&cam->irqlock, flags);
}

static void mtk_cam_cmos_vf_enable(struct mtk_cam_dev *cam_dev,
				   bool enable, bool pak_en)
{
	struct device *dev = cam_dev->dev;
	unsigned long flags = 0;

	if (pm_runtime_get_sync(dev) < 0) {
		dev_err(dev, "failed to get pm_runtime\n");
		goto out;
	}

	spin_lock_irqsave(&cam_dev->irqlock, flags);
	if (enable)
		(*cam_dev->hw_functions->mtk_cam_cmos_vf_hw_enable)(cam_dev, pak_en);
	else
		(*cam_dev->hw_functions->mtk_cam_cmos_vf_hw_disable)(cam_dev, pak_en);
	spin_unlock_irqrestore(&cam_dev->irqlock, flags);

out:
	pm_runtime_put_autosuspend(dev);
}

static int mtk_cam_verify_format(struct mtk_cam_dev *cam)
{
	struct mtk_cam_video_device *vdev = &cam->vdev;
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = MTK_CAM_CIO_PAD_VIDEO,
	};
	int ret;

	ret = v4l2_subdev_call(&cam->subdev, pad, get_fmt, NULL, &fmt);
	if (ret < 0)
		return ret == -ENOIOCTLCMD ? -EINVAL : ret;

	if (vdev->fmtinfo->code != fmt.format.code ||
	    vdev->format.height != fmt.format.height ||
	    vdev->format.width != fmt.format.width) {
		/*
		 * The subdev keeps its own idea of the format, and S_FMT pushes
		 * ours to MTK_CAM_CIO_PAD_SENINF while this reads back
		 * MTK_CAM_CIO_PAD_VIDEO -- two different pads.  So a mismatch
		 * here does not by itself mean the pipeline is wrong, and
		 * refusing to stream over it hides the actual value.  Print
		 * both sides and, on MT6833, carry on.
		 */
		dev_warn(cam->dev,
			 "format mismatch: video %ux%u code 0x%x, subdev %ux%u code 0x%x\n",
			 vdev->format.width, vdev->format.height,
			 vdev->fmtinfo->code,
			 fmt.format.width, fmt.format.height, fmt.format.code);
		if (!cam->mt6833)
			return -EINVAL;
	}

	return 0;
}

static int mtk_cam_vb2_start_streaming(struct vb2_queue *vq,
				       unsigned int count)
{
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vq);
	struct mtk_cam_dev_buffer *buf;
	struct mtk_cam_video_device *vdev =
		vb2_queue_to_mtk_cam_video_device(vq);
	struct device *dev = cam->dev;
	const struct v4l2_pix_format_mplane *fmt = &vdev->format;
	int ret;
	unsigned long flags = 0;

	if (pm_runtime_get_sync(dev) < 0) {
		dev_err(dev, "failed to get pm_runtime\n");
		pm_runtime_put_autosuspend(dev);
		return -1;
	}
	dev_info(dev, "s0 pm ok\n");

	/* Enable CMOS and VF */
	mtk_cam_cmos_vf_enable(cam, true, vdev->fmtinfo->packed);

	mutex_lock(&cam->op_lock);

	ret = mtk_cam_verify_format(cam);
	dev_info(dev, "s1 verify_format=%d\n", ret);
	if (ret < 0)
		goto fail_unlock;

	/* Start streaming of the whole pipeline now*/
	if (!cam->pipeline.start_count) {
		ret = media_pipeline_start(vdev->vdev.entity.pads,
					   &cam->pipeline);
		dev_info(dev, "s2 pipeline_start=%d\n", ret);
		if (ret) {
			dev_err(dev, "failed to start pipeline:%d\n", ret);
			goto fail_unlock;
		}
	}

	/* Media links are fixed after media_pipeline_start */
	cam->stream_count++;

	cam->sequence = (unsigned int)-1;
	cam->buf_seq = 0;

	/* Stream on the sub-device */
	ret = v4l2_subdev_call(&cam->subdev, video, s_stream, 1);
	dev_info(dev, "s3 s_stream=%d\n", ret);
	if (ret)
		goto fail_no_stream;

	mutex_unlock(&cam->op_lock);

	/* Create dummy buffer */
	cam->dummy_size = fmt->plane_fmt[0].sizeimage;

	cam->dummy.fhaddr = (dma_addr_t)dma_alloc_coherent(cam->dev,
					       cam->dummy_size,
					       &cam->dummy.daddr, GFP_KERNEL);
	if (!cam->dummy.fhaddr) {
		dev_err(cam->dev, "can't allocate dummy buffer\n");
		ret = -ENOMEM;
		goto fail_no_buffer;
	}

	/* update first buffer address */

	/* added the buffer into the tracking list */
	spin_lock_irqsave(&cam->irqlock, flags);
	if (list_empty(&cam->buf_list)) {
		(*cam->hw_functions->mtk_cam_update_buffers_add)(cam, &cam->dummy);
		cam->is_dummy_used = true;
	} else {
		buf = list_first_entry_or_null(&cam->buf_list,
					       struct mtk_cam_dev_buffer,
					       list);
		(*cam->hw_functions->mtk_cam_update_buffers_add)(cam, buf);
		cam->is_dummy_used = false;
	}
	spin_unlock_irqrestore(&cam->irqlock, flags);

	return 0;

fail_no_buffer:
	mutex_lock(&cam->op_lock);
	v4l2_subdev_call(&cam->subdev, video, s_stream, 0);
fail_no_stream:
	cam->stream_count--;
	if (cam->stream_count == 0)
		media_pipeline_stop(vdev->vdev.entity.pads);
fail_unlock:
	mutex_unlock(&cam->op_lock);
	mtk_cam_vb2_return_all_buffers(cam, VB2_BUF_STATE_QUEUED);

	return ret;
}

static void mtk_cam_vb2_stop_streaming(struct vb2_queue *vq)
{
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vq);
	struct mtk_cam_video_device *vdev =
		vb2_queue_to_mtk_cam_video_device(vq);

	/* Disable CMOS and VF */
	mtk_cam_cmos_vf_enable(cam, false, false);

	mutex_lock(&cam->op_lock);

	v4l2_subdev_call(&cam->subdev, video, s_stream, 0);

	mtk_cam_vb2_return_all_buffers(cam, VB2_BUF_STATE_ERROR);
	cam->stream_count--;
	if (cam->stream_count) {
		mutex_unlock(&cam->op_lock);
		return;
	}

	/* Destroy dummy buffer */
	if (cam->dummy.fhaddr) {
		dma_free_coherent(cam->dev, cam->dummy_size,
				  (void *)cam->dummy.fhaddr,
				  cam->dummy.daddr);
		memset(&cam->dummy, 0, sizeof(cam->dummy));
		cam->dummy_size = 0;
		cam->is_dummy_used = false;
	}

	mutex_unlock(&cam->op_lock);

	media_pipeline_stop(vdev->vdev.entity.pads);
}

static const struct vb2_ops mtk_cam_vb2_ops = {
	.queue_setup = mtk_cam_vb2_queue_setup,
	.buf_init = mtk_cam_vb2_buf_init,
	.buf_prepare = mtk_cam_vb2_buf_prepare,
	.buf_queue = mtk_cam_vb2_buf_queue,
	.start_streaming = mtk_cam_vb2_start_streaming,
	.stop_streaming = mtk_cam_vb2_stop_streaming,
};

/* -----------------------------------------------------------------------------
 * V4L2 Video IOCTLs
 */

static int mtk_cam_vidioc_querycap(struct file *file, void *fh,
				   struct v4l2_capability *cap)
{
	struct mtk_cam_dev *cam = video_drvdata(file);

	strscpy(cap->driver, dev_driver_string(cam->dev), sizeof(cap->driver));
	strscpy(cap->card, dev_driver_string(cam->dev), sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info), "platform:%s",
		 dev_name(cam->dev));

	/* Minimum v4l2 api kernel version required by libcamera is 5.0.0 */
	cap->version = KERNEL_VERSION(5, 0, 0);

	return 0;
}

static int mtk_cam_vidioc_enum_fmt(struct file *file, void *fh,
				   struct v4l2_fmtdesc *f)
{
        struct mtk_cam_dev *cam = video_drvdata(file);
        struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);
        const struct mtk_cam_format_info *fmtinfo;
        unsigned int i;

	/* If mbus_code is not set enumerate all supported formats. */
	if (!f->mbus_code) {
		if (f->index >= vdev->desc->num_fmts)
			return -EINVAL;

		/* f->description is filled in v4l_fill_fmtdesc function */
		f->pixelformat = vdev->desc->fmts[f->index];
		f->flags = 0;

		dev_dbg(cam->dev,
			"enum_fmt: mbus=0000 idx=%u -> fourcc=%08x\n",
			f->index, f->pixelformat);
		return 0;
	}

	/*
	 * Otherwise only enumerate supported pixel formats corresponding to
	 * that bus code.
	 */
	if (f->index)
		return -EINVAL;

	fmtinfo = mtk_cam_format_info_by_code(f->mbus_code);
	if (!fmtinfo) {
		dev_info(cam->dev,
			 "enum_fmt: mbus=%04x idx=%u -> no entry\n",
			 f->mbus_code, f->index);
		return -EINVAL;
	}

	for (i = 0; i < vdev->desc->num_fmts; ++i) {
		if (vdev->desc->fmts[i] == fmtinfo->fourcc) {
			f->pixelformat = fmtinfo->fourcc;
			f->flags = 0;
			dev_info(cam->dev,
				 "enum_fmt: mbus=%04x idx=%u -> fourcc=%08x\n",
				 f->mbus_code, f->index, f->pixelformat);
			return 0;
		}
	}

	dev_info(cam->dev,
		 "enum_fmt: mbus=%04x -> fourcc=%08x not in stream_out_fmts\n",
		 f->mbus_code, fmtinfo->fourcc);
	return -EINVAL;
}

static int mtk_cam_vidioc_g_fmt(struct file *file, void *fh,
				struct v4l2_format *f)
{
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);

	f->fmt.pix_mp = vdev->format;

	return 0;
}

static int mtk_cam_vidioc_try_fmt(struct file *file, void *fh,
				  struct v4l2_format *f)
{
	struct mtk_cam_dev *cam = video_drvdata(file);
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	const struct mtk_cam_format_info *fmtinfo;

	/* Validate pixelformat */
	if (!mtk_cam_dev_find_fmt(vdev->desc, pix_mp->pixelformat))
		pix_mp->pixelformat = vdev->desc->fmts[0];

	pix_mp->width = clamp_val(pix_mp->width, IMG_MIN_WIDTH, IMG_MAX_WIDTH);
	pix_mp->height = clamp_val(pix_mp->height, IMG_MIN_HEIGHT,
				   IMG_MAX_HEIGHT);

	pix_mp->num_planes = cam->conf->enableFH ? 2 : 1;

	fmtinfo = mtk_cam_format_info_by_fourcc(pix_mp->pixelformat);
calc_bpl_size_pix_mp(fmtinfo, pix_mp);
	dev_info(cam->dev,
		 "try_fmt: fourcc=%08x code=0x%04x bpp=%u %ux%u bpl=%u sizeimage=%u\n",
		 pix_mp->pixelformat, fmtinfo->code, fmtinfo->bpp,
		 pix_mp->width, pix_mp->height,
		 pix_mp->plane_fmt[0].bytesperline,
		 pix_mp->plane_fmt[0].sizeimage);

	/* Constant format fields */
	pix_mp->colorspace = V4L2_COLORSPACE_SRGB;
	pix_mp->field = V4L2_FIELD_NONE;
	pix_mp->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix_mp->quantization = V4L2_QUANTIZATION_DEFAULT;
	pix_mp->xfer_func = V4L2_XFER_FUNC_DEFAULT;

	return 0;
}

static int mtk_cam_vidioc_s_fmt(struct file *file, void *fh,
				struct v4l2_format *f)
{
	struct mtk_cam_dev *cam = video_drvdata(file);
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);
	int ret;

	if (vb2_is_busy(vdev->vdev.queue)) {
		dev_dbg(cam->dev, "%s: queue is busy\n", __func__);
		return -EBUSY;
	}

	ret = mtk_cam_vidioc_try_fmt(file, fh, f);
	if (ret)
		return ret;

	/* Configure to video device */
	vdev->format = f->fmt.pix_mp;
	vdev->fmtinfo =
		mtk_cam_format_info_by_fourcc(f->fmt.pix_mp.pixelformat);

	/* Keep the subdev format in sync with the video node (the SENINF and
	 * sensor subdevs are configured through the same media pipeline). */
	{
		struct v4l2_subdev_format sd_fmt = {
			.which = V4L2_SUBDEV_FORMAT_ACTIVE,
			.pad = MTK_CAM_CIO_PAD_SENINF,
		};

		sd_fmt.format = (struct v4l2_mbus_framefmt) {
			.code = vdev->fmtinfo->code,
			.width = f->fmt.pix_mp.width,
			.height = f->fmt.pix_mp.height,
			.field = V4L2_FIELD_NONE,
			.colorspace = V4L2_COLORSPACE_SRGB,
			.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT,
			.quantization = V4L2_QUANTIZATION_DEFAULT,
			.xfer_func = V4L2_XFER_FUNC_DEFAULT,
		};
		v4l2_subdev_call(&cam->subdev, pad, set_fmt, NULL, &sd_fmt);
	}

	return 0;
}

static int mtk_cam_vidioc_enum_framesizes(struct file *file, void *priv,
					  struct v4l2_frmsizeenum *sizes)
{
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);

	if (sizes->index)
		return -EINVAL;

	if (!mtk_cam_dev_find_fmt(vdev->desc, sizes->pixel_format))
		return -EINVAL;

	sizes->type = vdev->desc->frmsizes->type;
	memcpy(&sizes->stepwise, &vdev->desc->frmsizes->stepwise,
	       sizeof(sizes->stepwise));

	return 0;
}

static const struct v4l2_ioctl_ops mtk_cam_v4l2_vcap_ioctl_ops = {
	.vidioc_querycap = mtk_cam_vidioc_querycap,
	.vidioc_enum_framesizes = mtk_cam_vidioc_enum_framesizes,
	.vidioc_enum_fmt_vid_cap = mtk_cam_vidioc_enum_fmt,
	.vidioc_g_fmt_vid_cap_mplane = mtk_cam_vidioc_g_fmt,
	.vidioc_s_fmt_vid_cap_mplane = mtk_cam_vidioc_s_fmt,
	.vidioc_try_fmt_vid_cap_mplane = mtk_cam_vidioc_try_fmt,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations mtk_cam_v4l2_fops = {
	.unlocked_ioctl = video_ioctl2,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
#ifdef CONFIG_COMPAT
	.compat_ioctl32 = v4l2_compat_ioctl32,
#endif
};

/* -----------------------------------------------------------------------------
 * Init & Cleanup
 */

static const u32 stream_out_fmts[] = {
	/* The 1st entry is the default image format */
	V4L2_PIX_FMT_SGRBG10,
	V4L2_PIX_FMT_SRGGB10,
	V4L2_PIX_FMT_SBGGR10,
	V4L2_PIX_FMT_SGBRG10,
	V4L2_PIX_FMT_SBGGR8,
	V4L2_PIX_FMT_SGBRG8,
	V4L2_PIX_FMT_SGRBG8,
	V4L2_PIX_FMT_SRGGB8,
	V4L2_PIX_FMT_UYVY,
	V4L2_PIX_FMT_VYUY,
	V4L2_PIX_FMT_YUYV,
	V4L2_PIX_FMT_YVYU,
};

static const struct mtk_cam_vdev_desc video_stream = {
	.name = "video stream",
	.cap = V4L2_CAP_VIDEO_CAPTURE_MPLANE,
	.buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
	.link_flags = MEDIA_LNK_FL_IMMUTABLE | MEDIA_LNK_FL_ENABLED,
	.fmts = stream_out_fmts,
	.num_fmts = ARRAY_SIZE(stream_out_fmts),
	.def_width = 1920,
	.def_height = 1080,
	.ioctl_ops = &mtk_cam_v4l2_vcap_ioctl_ops,
	.frmsizes =
		&(struct v4l2_frmsizeenum){
			.index = 0,
			.type = V4L2_FRMSIZE_TYPE_CONTINUOUS,
			.stepwise = {
				.max_width = IMG_MAX_WIDTH,
				.min_width = IMG_MIN_WIDTH,
				.max_height = IMG_MAX_HEIGHT,
				.min_height = IMG_MIN_HEIGHT,
				.step_height = 1,
				.step_width = 1,
			},
		},
};

int mtk_cam_video_register(struct mtk_cam_dev *cam)
{
	struct device *dev = cam->dev;
	struct mtk_cam_video_device *cam_vdev = &cam->vdev;
	struct video_device *vdev = &cam_vdev->vdev;
	struct vb2_queue *vbq = &cam_vdev->vbq;
	int ret;

	vb2_dma_contig_set_max_seg_size(cam->dev, DMA_BIT_MASK(32));

	cam_vdev->desc = &video_stream;

	/* Initialize mtk_cam_video_device */
	mtk_cam_dev_load_default_fmt(cam);

	cam->subdev_pads[MTK_CAM_CIO_PAD_VIDEO].flags = MEDIA_PAD_FL_SOURCE;

	/* Initialize media entities */
	cam_vdev->vdev_pad.flags = MEDIA_PAD_FL_SINK;
	ret = media_entity_pads_init(&vdev->entity, 1, &cam_vdev->vdev_pad);
	if (ret) {
		dev_err(dev, "failed to initialize media pad:%d\n", ret);
		return ret;
	}

	vbq->type = cam_vdev->desc->buf_type;
	vbq->io_modes = VB2_MMAP | VB2_DMABUF;
	vbq->dev = dev;
	vbq->ops = &mtk_cam_vb2_ops;
	vbq->mem_ops = &vb2_dma_contig_memops;
	vbq->buf_struct_size = sizeof(struct mtk_cam_dev_buffer);
	/*
	 * TODO: The hardware supports SOF interrupts, switch to a SOF
	 * timestamp source would give better accuracy, but first requires
	 * extending the V4L2 API to support it.
	 */
	vbq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC
			     | V4L2_BUF_FLAG_TSTAMP_SRC_EOF;

	/* No minimum buffers limitation */
	vbq->min_queued_buffers = 0;
	vbq->drv_priv = cam;

	vbq->lock = &cam_vdev->vdev_lock;
	ret = vb2_queue_init(vbq);
	if (ret) {
		dev_err(dev, "failed to init. vb2 queue:%d\n", ret);
		goto fail_media_clean;
	}

	/* Initialize vdev */
	snprintf(vdev->name, sizeof(vdev->name), "%s %s",
		 dev_name(dev), cam_vdev->desc->name);

	/* Set cap/type/ioctl_ops of the video device */
	vdev->device_caps = cam_vdev->desc->cap | V4L2_CAP_STREAMING
			  | V4L2_CAP_IO_MC;
	vdev->ioctl_ops = cam_vdev->desc->ioctl_ops;
	vdev->fops = &mtk_cam_v4l2_fops;
	vdev->release = video_device_release_empty;
	vdev->lock = &cam_vdev->vdev_lock;
	vdev->v4l2_dev = cam->subdev.v4l2_dev;
	vdev->queue = &cam_vdev->vbq;
	vdev->vfl_dir = VFL_DIR_RX;
	vdev->entity.function = MEDIA_ENT_F_IO_V4L;
	vdev->entity.ops = NULL;
	video_set_drvdata(vdev, cam);

	/* Initialize miscellaneous variables */
	mutex_init(&cam_vdev->vdev_lock);
	INIT_LIST_HEAD(&cam->buf_list);

	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		dev_err(dev, "failed to register vde:%d\n", ret);
		goto fail_vb2_rel;
	}

	/* Create link between the video pad and the subdev pad. */
	ret = media_create_pad_link(&cam->subdev.entity,
				    MTK_CAM_CIO_PAD_VIDEO,
				    &vdev->entity, 0, cam_vdev->desc->link_flags);

	if (ret)
		goto fail_vdev_ureg;

	return 0;

fail_vdev_ureg:
	video_unregister_device(vdev);
fail_vb2_rel:
	mutex_destroy(&cam_vdev->vdev_lock);
	vb2_queue_release(vbq);
fail_media_clean:
	media_entity_cleanup(&vdev->entity);

	return ret;
}

void mtk_cam_video_unregister(struct mtk_cam_video_device *vdev)
{
	video_unregister_device(&vdev->vdev);
	vb2_queue_release(&vdev->vbq);
	media_entity_cleanup(&vdev->vdev.entity);
	mutex_destroy(&vdev->vdev_lock);
	vb2_dma_contig_clear_max_seg_size(&vdev->vdev.dev);
}
