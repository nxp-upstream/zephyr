/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "video_mcux_isi.c"

static ISI_Type registers;
static struct video_mcux_isi_channel_data channel_data;
static struct video_buffer *buffers[4];
static uint8_t frames[4][640 * 480 * 2] __aligned(64);
static int source_start_ret;
static int source_stop_ret;
static struct video_format source_format;
static uint32_t source_next_width;
static uint32_t source_format_calls;

static int source_set_format(const struct device *dev, struct video_format *fmt)
{
	int ret;

	ARG_UNUSED(dev);

	source_format_calls++;
	if (source_next_width != 0U) {
		fmt->width = source_next_width;
		source_next_width = 0U;
	}
	ret = video_estimate_fmt_size(fmt);
	if (ret == 0) {
		source_format = *fmt;
	}
	return ret;
}

static int source_get_format(const struct device *dev, struct video_format *fmt)
{
	ARG_UNUSED(dev);

	*fmt = source_format;
	return 0;
}

static int source_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(type);

	return enable ? source_start_ret : source_stop_ret;
}

static DEVICE_API(video, source_api) = {
	.set_format = source_set_format,
	.get_format = source_get_format,
	.set_stream = source_set_stream,
};

DEVICE_DEFINE(test_source, "test-source", NULL, NULL, NULL, NULL, POST_KERNEL, 58, &source_api);

static const struct video_mcux_isi_core_config core_config;

DEVICE_DEFINE(test_core, "test-core", video_mcux_isi_core_init, NULL, NULL, &core_config,
	      POST_KERNEL, 58, NULL);

static void irq_config(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static const struct video_mcux_isi_channel_config channel_config = {
	.isi = {.addr = (uintptr_t)&registers},
	.core_dev = DEVICE_GET(test_core),
	.source_dev = DEVICE_GET(test_source),
	.channel = 2,
	.irq = 30,
	.irq_config_func = irq_config,
};

DEVICE_DEFINE(test_channel, "test-channel", video_mcux_isi_init, NULL, &channel_data,
	      &channel_config, POST_KERNEL, CONFIG_VIDEO_INIT_PRIORITY, &video_mcux_isi_driver_api);
VIDEO_DEVICE_DEFINE(test_video, DEVICE_GET(test_channel), DEVICE_GET(test_source));

static const struct device *const channel = DEVICE_GET(test_channel);

static void before(void *fixture)
{
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.pixelformat = VIDEO_PIX_FMT_RGB565,
		.width = 640,
		.height = 480,
	};

	ARG_UNUSED(fixture);

	memset(&registers, 0, sizeof(registers));
	k_queue_init(&channel_data.q_in);
	k_queue_init(&channel_data.q_out);
	channel_data.streaming = false;
	channel_data.source_pending_stop = false;
	channel_data.drop_vbuf = NULL;
	channel_data.active_vbuf[0] = NULL;
	channel_data.active_vbuf[1] = NULL;
	channel_data.compose_en = false;
	channel_data.crop_en = false;
	source_start_ret = 0;
	source_stop_ret = 0;
	source_next_width = 0U;
	source_format_calls = 0U;
	zassert_true(device_is_ready(channel));
	zassert_ok(video_set_format(channel, &fmt));

	for (size_t i = 0; i < ARRAY_SIZE(buffers); i++) {
		buffers[i] = video_import_buffer(frames[i], sizeof(frames[i]));
		zassert_not_null(buffers[i]);
		buffers[i]->type = VIDEO_BUF_TYPE_OUTPUT;
	}
}

static void after(void *fixture)
{
	struct video_buffer *buffer;

	ARG_UNUSED(fixture);

	source_stop_ret = 0;
	zassert_ok(video_stream_stop(channel, VIDEO_BUF_TYPE_OUTPUT));
	while (video_dequeue(channel, &buffer, K_NO_WAIT) == 0) {
	}
	for (size_t i = 0; i < ARRAY_SIZE(buffers); i++) {
		zassert_ok(video_buffer_release(buffers[i]));
	}
}

static void enqueue_buffers(size_t count)
{
	for (size_t i = 0; i < count; i++) {
		zassert_ok(video_enqueue(channel, buffers[i]));
	}
}

static void check_returned_buffers(size_t count)
{
	struct video_buffer *buffer;
	uint32_t returned = 0;

	for (size_t i = 0; i < count; i++) {
		size_t index;

		zassert_ok(video_dequeue(channel, &buffer, K_NO_WAIT));
		for (index = 0; index < count; index++) {
			if (buffer == buffers[index]) {
				break;
			}
		}
		zassert_true(index < count);
		zassert_equal(returned & BIT(index), 0);
		returned |= BIT(index);
	}
	zassert_equal(returned, BIT_MASK(count));
	zassert_equal(video_dequeue(channel, &buffer, K_NO_WAIT), -EAGAIN);
}

ZTEST(mcux_isi, test_partial_start_preserves_buffers)
{
	enqueue_buffers(2);
	zassert_equal(video_stream_start(channel, VIDEO_BUF_TYPE_OUTPUT), -ENOMEM);
	zassert_ok(video_driver_flush(channel, true));
	check_returned_buffers(2);
}

ZTEST(mcux_isi, test_default_format_allows_capture_sample_configuration)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};

	channel_data.fmt.pixelformat = 0;
	channel_data.in_fmt.pixelformat = 0;
	zassert_ok(video_get_format(channel, &fmt));
	zassert_equal(fmt.pixelformat, VIDEO_PIX_FMT_RGB565);
	zassert_equal(fmt.width, 640);
	zassert_equal(fmt.size, 640 * 480 * 2);
	zassert_equal(source_format_calls, 1);

	fmt.width = 320;
	fmt.height = 240;
	zassert_ok(video_set_compose_format(channel, &fmt));
	zassert_equal(fmt.size, 320 * 240 * 2);
}

ZTEST(mcux_isi, test_invalid_source_default_is_not_cached)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};

	channel_data.fmt.pixelformat = 0;
	channel_data.in_fmt.pixelformat = 0;
	source_format.width = 8192;
	zassert_equal(video_get_format(channel, &fmt), -EINVAL);
	zassert_equal(channel_data.fmt.pixelformat, 0);
	zassert_equal(channel_data.in_fmt.pixelformat, 0);
}

ZTEST(mcux_isi, test_source_start_failure_returns_all_buffers)
{
	enqueue_buffers(ARRAY_SIZE(buffers));
	source_start_ret = -EIO;
	zassert_equal(video_stream_start(channel, VIDEO_BUF_TYPE_OUTPUT), -EIO);
	zassert_false(channel_data.streaming);
	zassert_ok(video_stream_stop(channel, VIDEO_BUF_TYPE_OUTPUT));
	check_returned_buffers(ARRAY_SIZE(buffers));
}

ZTEST(mcux_isi, test_source_stop_failure_stops_dma_and_returns_buffers)
{
	enqueue_buffers(ARRAY_SIZE(buffers));
	zassert_ok(video_stream_start(channel, VIDEO_BUF_TYPE_OUTPUT));
	zassert_not_equal(registers.CHNL[2].CTRL & ISI_CTRL_CHNL_EN_MASK, 0);
	zassert_equal(registers.CHNL[0].CTRL, 0);

	source_stop_ret = -EIO;
	zassert_equal(video_stream_stop(channel, VIDEO_BUF_TYPE_OUTPUT), -EIO);
	zassert_false(channel_data.streaming);
	zassert_true(channel_data.source_pending_stop);
	zassert_equal(registers.CHNL[2].CTRL & ISI_CTRL_CHNL_EN_MASK, 0);
	check_returned_buffers(ARRAY_SIZE(buffers));
	zassert_equal(video_stream_start(channel, VIDEO_BUF_TYPE_OUTPUT), -EBUSY);
	source_stop_ret = 0;
	zassert_ok(video_stream_stop(channel, VIDEO_BUF_TYPE_OUTPUT));
	zassert_false(channel_data.source_pending_stop);
	check_returned_buffers(0);
}

ZTEST(mcux_isi, test_failed_start_cleanup_can_be_retried)
{
	enqueue_buffers(ARRAY_SIZE(buffers));
	source_start_ret = -EIO;
	source_stop_ret = -ETIMEDOUT;
	zassert_equal(video_stream_start(channel, VIDEO_BUF_TYPE_OUTPUT), -EIO);
	zassert_true(channel_data.source_pending_stop);
	zassert_equal(registers.CHNL[2].CTRL & ISI_CTRL_CHNL_EN_MASK, 0);
	check_returned_buffers(ARRAY_SIZE(buffers));
	source_stop_ret = 0;
	zassert_ok(video_stream_stop(channel, VIDEO_BUF_TYPE_OUTPUT));
	zassert_false(channel_data.source_pending_stop);
	check_returned_buffers(0);
}

ZTEST(mcux_isi, test_completed_buffer_is_not_returned_again_on_stop)
{
	struct video_buffer *buffer;

	enqueue_buffers(ARRAY_SIZE(buffers));
	zassert_ok(video_stream_start(channel, VIDEO_BUF_TYPE_OUTPUT));
	registers.CHNL[2].STS = kISI_FrameReceivedInterrupt;
	video_mcux_isi_isr(channel);
	zassert_ok(video_dequeue(channel, &buffer, K_NO_WAIT));
	zassert_equal_ptr(buffer, buffers[1]);
	zassert_ok(video_stream_stop(channel, VIDEO_BUF_TYPE_OUTPUT));

	for (size_t i = 0; i < ARRAY_SIZE(buffers) - 1; i++) {
		zassert_ok(video_dequeue(channel, &buffer, K_NO_WAIT));
		zassert_true(buffer != buffers[1]);
	}
	zassert_equal(video_dequeue(channel, &buffer, K_NO_WAIT), -EAGAIN);
}

ZTEST(mcux_isi, test_selection_bounds_and_output_size)
{
	struct video_selection sel = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.target = VIDEO_SEL_TGT_COMPOSE,
		.rect = {.width = 320, .height = 240},
	};
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};

	zassert_ok(video_set_selection(channel, &sel));
	zassert_ok(video_get_format(channel, &fmt));
	zassert_equal(fmt.size, 320 * 240 * 2);

	sel.target = VIDEO_SEL_TGT_CROP;
	sel.rect = (struct video_rect){.left = UINT32_MAX, .width = 2, .height = 2};
	zassert_equal(video_set_selection(channel, &sel), -EINVAL);
	sel.rect = (struct video_rect){.width = 0, .height = 2};
	zassert_equal(video_set_selection(channel, &sel), -EINVAL);
	sel.rect = (struct video_rect){.left = 10, .top = 20, .width = 100, .height = 80};
	zassert_ok(video_set_selection(channel, &sel));
	zassert_ok(video_get_format(channel, &fmt));
	zassert_equal(fmt.pitch, 200);
	zassert_equal(fmt.size, 16000);

	sel.target = VIDEO_SEL_TGT_CROP_BOUND;
	zassert_ok(video_get_selection(channel, &sel));
	zassert_equal(sel.rect.width, 320);
	zassert_equal(sel.rect.height, 240);
	sel.target = VIDEO_SEL_TGT_COMPOSE_BOUND;
	zassert_ok(video_get_selection(channel, &sel));
	zassert_equal(sel.rect.width, 640);
	zassert_equal(sel.rect.height, 480);
}

ZTEST(mcux_isi, test_small_buffer_is_not_owned_by_driver)
{
	buffers[0]->size--;
	zassert_equal(video_enqueue(channel, buffers[0]), -ENOMEM);
	zassert_is_null(channel_data.drop_vbuf);
	zassert_ok(video_driver_flush(channel, true));
	check_returned_buffers(0);
}

ZTEST(mcux_isi, test_invalid_format_preserves_source)
{
	struct video_selection sel = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.target = VIDEO_SEL_TGT_COMPOSE,
		.rect = {.width = 320, .height = 240},
	};
	struct video_format fmt = source_format;

	zassert_ok(video_set_selection(channel, &sel));
	fmt.height = 8191;
	zassert_equal(video_set_format(channel, &fmt), -EINVAL);
	zassert_equal(source_format_calls, 1);
	zassert_equal(source_format.height, 480);

	fmt = source_format;
	fmt.width = 160;
	zassert_equal(video_set_format(channel, &fmt), -EINVAL);
	zassert_equal(source_format_calls, 1);
	zassert_equal(source_format.width, 640);
}

ZTEST(mcux_isi, test_incompatible_source_format_is_restored)
{
	struct video_selection sel = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.target = VIDEO_SEL_TGT_COMPOSE,
		.rect = {.width = 320, .height = 240},
	};
	struct video_format fmt = source_format;

	zassert_ok(video_set_selection(channel, &sel));
	source_next_width = 160;
	zassert_equal(video_set_format(channel, &fmt), -EINVAL);
	zassert_equal(source_format_calls, 3);
	zassert_equal(source_format.width, 640);
	zassert_ok(video_get_format(channel, &fmt));
	zassert_equal(fmt.width, 320);
	zassert_equal(fmt.height, 240);
}

ZTEST_SUITE(mcux_isi, NULL, NULL, before, after, NULL);
