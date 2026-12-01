/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT fsl_imx95_csi_formatter

#include <zephyr/device.h>
#include <zephyr/devicetree/port-endpoint.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/video/video.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_nxp_imx9_csi_formatter, CONFIG_VIDEO_LOG_LEVEL);

/* Camera CSR offsets, relative to the per-CSI window at 0x20 or 0x120.
 * actual address = IP base address + Register macro + cfg->offset(CSI0=0x20，CSI1=0x120).
 */
#define CSI_PIXEL_TYPE          0xc0U

#define CSI_CLOCK_GATING        0x000U
#define CSI_PIXEL_TYPE_MASK     GENMASK(23, 0)

struct imx9_formatter_config {
	const struct device *syscon;
	const struct device *source;
	const struct device *clock;
	clock_control_subsys_t clock_subsys;
	uint32_t offset;
};

struct imx9_formatter_data {
	struct k_mutex lock;
	struct video_format fmt;
	struct video_format_cap *caps;
	bool streaming;
	bool source_active;
	bool needs_cleanup;
};

struct imx9_formatter_format {
	uint32_t output;
	uint32_t input;
};

#define FORMATTER_FORMAT(out, in) {VIDEO_PIX_FMT_##out, VIDEO_PIX_FMT_##in}

static const struct imx9_formatter_format formatter_formats[] = {
	FORMATTER_FORMAT(RGB565, RGB565),
	FORMATTER_FORMAT(RGB24, RGB24),
	FORMATTER_FORMAT(YUYV, UYVY),
	FORMATTER_FORMAT(GREY, GREY),
	FORMATTER_FORMAT(SBGGR8, SBGGR8),
	FORMATTER_FORMAT(SGBRG8, SGBRG8),
	FORMATTER_FORMAT(SGRBG8, SGRBG8),
	FORMATTER_FORMAT(SRGGB8, SRGGB8),
	FORMATTER_FORMAT(SBGGR10, SBGGR10P),
	FORMATTER_FORMAT(SGBRG10, SGBRG10P),
	FORMATTER_FORMAT(SGRBG10, SGRBG10P),
	FORMATTER_FORMAT(SRGGB10, SRGGB10P),
	FORMATTER_FORMAT(SBGGR12, SBGGR12P),
	FORMATTER_FORMAT(SGBRG12, SGBRG12P),
	FORMATTER_FORMAT(SGRBG12, SGRBG12P),
	FORMATTER_FORMAT(SRGGB12, SRGGB12P),
};

K_HEAP_DEFINE(formatter_caps_heap, CONFIG_VIDEO_NXP_IMX9_CSI_FORMATTER_CAPS_HEAP_SIZE);

static const struct imx9_formatter_format *formatter_find_format(uint32_t pixelformat, bool input)
{
	for (size_t i = 0; i < ARRAY_SIZE(formatter_formats); i++) {
		uint32_t format = input ? formatter_formats[i].input : formatter_formats[i].output;

		if (format == pixelformat) {
			return &formatter_formats[i];
		}
	}

	return NULL;
}

static int formatter_estimate_format(struct video_format *fmt)
{
	uint64_t pitch = (uint64_t)fmt->width * video_bits_per_pixel(fmt->pixelformat) /
			 BITS_PER_BYTE;

	if (fmt->width == 0U || fmt->height == 0U || pitch > UINT32_MAX ||
	    pitch * fmt->height > UINT32_MAX) {
		return -EINVAL;
	}

	return video_estimate_fmt_size(fmt);
}

static int formatter_update(const struct device *dev, uint32_t reg, uint32_t mask, uint32_t value)
{
	const struct imx9_formatter_config *cfg = dev->config;
	int ret = syscon_update_bits(cfg->syscon, reg, mask, value);

	if (ret < 0) {
		LOG_ERR("%s: CSR update at 0x%x failed (%d)", dev->name, reg, ret);
	}

	return ret;
}

static int formatter_configure(const struct device *dev)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	const struct imx9_formatter_format *format = formatter_find_format(data->fmt.pixelformat,
									false);

	if (format == NULL) {
		return -ENOTSUP;
	}

	return formatter_update(dev, cfg->offset + CSI_PIXEL_TYPE, CSI_PIXEL_TYPE_MASK,
				BIT(video_mipi_data_type(format->input) -
				    VIDEO_MIPI_CSI2_DT_YUV420_8));
}

static int formatter_stop(const struct device *dev)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	int ret;

	if (!data->streaming && !data->source_active && !data->needs_cleanup) {
		return 0;
	}

	if (data->source_active) {
		ret = video_stream_stop(cfg->source, VIDEO_BUF_TYPE_OUTPUT);
		if (ret < 0) {
			LOG_ERR("%s: failed to stop source (%d)", dev->name, ret);
			return ret;
		}
		data->source_active = false;
	}

	ret = formatter_update(dev, cfg->offset + CSI_PIXEL_TYPE, CSI_PIXEL_TYPE_MASK, 0);
	data->needs_cleanup = ret < 0;
	data->streaming = false;

	return ret;
}

static int formatter_start(const struct device *dev)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	int ret;
	int err;

	if (data->streaming) {
		return 0;
	}
	if (data->source_active || data->needs_cleanup) {
		return -EBUSY;
	}
	if (data->fmt.pixelformat == 0U) {
		return -ENOTSUP;
	}

	ret = formatter_configure(dev);
	if (ret == 0) {
		/* Even a failed start may have enabled part of the upstream pipeline. */
		data->source_active = true;
		ret = video_stream_start(cfg->source, VIDEO_BUF_TYPE_OUTPUT);
	}
	if (ret < 0) {
		LOG_ERR("%s: failed to start stream (%d)", dev->name, ret);
		data->needs_cleanup = true;
		err = formatter_stop(dev);
		if (err < 0) {
			LOG_ERR("%s: failed to clean up stream (%d)", dev->name, err);
		}
		return ret;
	}

	data->streaming = true;
	return 0;
}

static int formatter_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	int ret;

	if (type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = enable ? formatter_start(dev) : formatter_stop(dev);
	k_mutex_unlock(&data->lock);

	return ret;
}

static int formatter_set_format(const struct device *dev, struct video_format *fmt)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	const struct imx9_formatter_format *format;
	struct video_format previous = {.type = VIDEO_BUF_TYPE_OUTPUT};
	struct video_format input = *fmt;
	struct video_format output;
	int ret;
	int err;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	format = formatter_find_format(fmt->pixelformat, false);
	if (format == NULL) {
		return -ENOTSUP;
	}
	if (fmt->width == 0U || fmt->height == 0U) {
		return -EINVAL;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->streaming || data->source_active || data->needs_cleanup) {
		ret = -EBUSY;
		goto out;
	}

	ret = video_get_format(cfg->source, &previous);
	if (ret < 0) {
		goto out;
	}
	input.pixelformat = format->input;
	ret = formatter_estimate_format(&input);
	if (ret < 0) {
		goto out;
	}
	ret = video_set_format(cfg->source, &input);
	if (ret < 0) {
		goto out;
	}

	output = input;
	output.pixelformat = format->output;
	ret = formatter_estimate_format(&output);
	if (input.type != VIDEO_BUF_TYPE_OUTPUT || input.pixelformat != format->input) {
		ret = -ENOTSUP;
	}
	if (ret < 0) {
		struct video_format restored = previous;

		LOG_ERR("%s: source selected an incompatible format (%d)", dev->name, ret);
		err = video_set_format(cfg->source, &restored);
		if (err == 0 &&
		    (restored.pixelformat != previous.pixelformat ||
		     restored.width != previous.width || restored.height != previous.height ||
		     restored.type != previous.type)) {
			err = -EIO;
		}
		if (err < 0) {
			LOG_ERR("%s: failed to restore source format (%d)", dev->name, err);
			data->fmt.pixelformat = 0;
		}
		goto out;
	}

	data->fmt = output;
	*fmt = output;
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int formatter_get_format(const struct device *dev, struct video_format *fmt)
{
	struct imx9_formatter_data *data = dev->data;
	int ret = 0;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->fmt.pixelformat == 0U) {
		ret = -ENOTSUP;
	} else {
		*fmt = data->fmt;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int formatter_get_caps(const struct device *dev, struct video_caps *caps)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	struct video_caps source_caps = {.type = VIDEO_BUF_TYPE_OUTPUT};
	const struct video_format_cap *source;
	struct video_format_cap *formats;
	size_t count = 0;
	int ret;

	if (caps->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = video_get_caps(cfg->source, &source_caps);
	if (ret < 0) {
		goto out;
	}

	for (source = source_caps.format_caps; source->pixelformat != 0U; source++) {
		if (formatter_find_format(source->pixelformat, true) != NULL) {
			count++;
		}
	}
	if (count == 0U) {
		ret = -ENOTSUP;
		goto out;
	}

	formats = k_heap_alloc(&formatter_caps_heap, (count + 1U) * sizeof(*formats), K_NO_WAIT);
	if (formats == NULL) {
		ret = -ENOMEM;
		goto out;
	}

	count = 0;
	for (source = source_caps.format_caps; source->pixelformat != 0U; source++) {
		const struct imx9_formatter_format *format =
			formatter_find_format(source->pixelformat, true);

		if (format != NULL) {
			formats[count] = *source;
			formats[count++].pixelformat = format->output;
		}
	}
	formats[count] = (struct video_format_cap){0};
	k_heap_free(&formatter_caps_heap, data->caps);
	data->caps = formats;
	*caps = source_caps;
	caps->format_caps = formats;
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int formatter_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->streaming || data->source_active || data->needs_cleanup) {
		ret = -EBUSY;
	} else {
		ret = video_set_frmival(cfg->source, frmival);
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int formatter_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct imx9_formatter_config *cfg = dev->config;

	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}
	return video_get_frmival(cfg->source, frmival);
}

static int formatter_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct imx9_formatter_config *cfg = dev->config;
	const struct imx9_formatter_format *format;
	const struct video_format *original = fie->format;
	struct video_frmival_enum input_fie = *fie;
	struct video_format input;
	int ret;

	if (original == NULL || original->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -EINVAL;
	}
	format = formatter_find_format(original->pixelformat, false);
	if (format == NULL) {
		return -ENOTSUP;
	}
	if (!device_is_ready(cfg->source)) {
		return -ENODEV;
	}

	input = *original;
	input.pixelformat = format->input;
	ret = formatter_estimate_format(&input);
	if (ret < 0) {
		return ret;
	}
	input_fie.format = &input;
	ret = video_enum_frmival(cfg->source, &input_fie);
	if (ret == 0) {
		*fie = input_fie;
		fie->format = original;
	}
	return ret;
}

static DEVICE_API(video, imx9_formatter_api) = {
	.set_format = formatter_set_format,
	.get_format = formatter_get_format,
	.get_caps = formatter_get_caps,
	.set_stream = formatter_set_stream,
	.set_frmival = formatter_set_frmival,
	.get_frmival = formatter_get_frmival,
	.enum_frmival = formatter_enum_frmival,
};

static int imx9_formatter_init(const struct device *dev)
{
	const struct imx9_formatter_config *cfg = dev->config;
	struct imx9_formatter_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);
	if (!device_is_ready(cfg->syscon)) {
		LOG_ERR("%s: Camera CSR syscon not ready", dev->name);
		return -ENODEV;
	}
	if (cfg->clock != NULL) {
		if (!device_is_ready(cfg->clock)) {
			return -ENODEV;
		}
		ret = clock_control_on(cfg->clock, cfg->clock_subsys);
		if (ret < 0) {
			return ret;
		}
	}

	ret = formatter_update(dev, CSI_CLOCK_GATING, BIT(cfg->offset / 0x100U), 0);
	if (ret < 0) {
		return ret;
	}

	return formatter_update(dev, cfg->offset + CSI_PIXEL_TYPE, CSI_PIXEL_TYPE_MASK, 0);
}

#define FORMATTER_ENDPOINT(inst, port) DT_INST_ENDPOINT_BY_ID(inst, port, 0)
#define FORMATTER_REMOTE(ep) DT_NODELABEL(DT_STRING_TOKEN(ep, remote_endpoint_label))
#define FORMATTER_SOURCE(inst) DT_NODE_REMOTE_DEVICE(FORMATTER_ENDPOINT(inst, 0))
#define FORMATTER_OFFSET(inst) (DT_INST_REG_ADDR(inst) - DT_REG_ADDR(DT_INST_PARENT(inst)))
#define FORMATTER_SAME_WINDOW(node_id, inst)						\
	+ (DT_SAME_NODE(DT_PARENT(node_id), DT_INST_PARENT(inst)) &&			\
	   DT_REG_ADDR(node_id) == DT_INST_REG_ADDR(inst))

#define IMX9_FORMATTER_DEFINE(inst)								\
	static const struct imx9_formatter_config formatter_config_##inst = {		\
		.syscon = DEVICE_DT_GET(DT_INST_PARENT(inst)),				\
		.source = DEVICE_DT_GET(FORMATTER_SOURCE(inst)),				\
		.clock = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),				\
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, name),	\
		.offset = FORMATTER_OFFSET(inst),						\
	};										\
	static struct imx9_formatter_data formatter_data_##inst;				\
	DEVICE_DT_INST_DEFINE(inst, imx9_formatter_init, NULL, &formatter_data_##inst,	\
			      &formatter_config_##inst, POST_KERNEL,			\
			      CONFIG_VIDEO_NXP_IMX9_CSI_FORMATTER_INIT_PRIORITY,		\
			      &imx9_formatter_api);					\
	VIDEO_DEVICE_DEFINE(imx9_formatter_##inst, DEVICE_DT_INST_GET(inst),		\
			    DEVICE_DT_GET(FORMATTER_SOURCE(inst)));

DT_INST_FOREACH_STATUS_OKAY(IMX9_FORMATTER_DEFINE)
