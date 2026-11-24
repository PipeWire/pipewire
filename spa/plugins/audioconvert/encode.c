/* Spa */
/* SPDX-FileCopyrightText: Copyright © 2026 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include <stdio.h>
#include <math.h>

#include <libavcodec/avcodec.h>

#include <spa/param/audio/format-utils.h>
#include <spa/support/cpu.h>
#include <spa/support/log.h>
#include <spa/utils/defs.h>

#include "encode.h"

#define AC3_ENC_FRAME_SAMPLES	1536u

struct encoder_data {
	const AVCodec *encoder;
	AVCodecContext *context;
	AVFrame *frame;
	AVPacket *packet;
	uint32_t queued;

	uint8_t outbuf[AC3_ENC_FRAME_SAMPLES * 8 + 16];
	uint32_t outfill;
};

static void impl_encoder_free(struct encoder *enc)
{
	struct encoder_data *d = enc->data;
	enc->process = NULL;
	enc->free = NULL;
	enc->data = NULL;
	av_packet_free(&d->packet);
	av_frame_free(&d->frame);
	avcodec_free_context(&d->context);
	free(d);
}

static int process(struct encoder *enc, uint32_t offs, void *dst,
		const float * SPA_RESTRICT src[], uint32_t n_samples)
{
	struct encoder_data *d = enc->data;
	uint32_t i, p_bytes;
	int res;

	for (i = 0; i < enc->n_channels; i++) {
		memcpy(SPA_PTROFF(d->frame->extended_data[i], d->queued * sizeof(float), void),
					SPA_PTROFF(src[i], offs * sizeof(float), void),
					n_samples * sizeof(float));
	}
	d->queued += n_samples;

	if (d->queued == AC3_ENC_FRAME_SAMPLES) {
		uint8_t *b, *p;

		d->queued = 0;

		res = avcodec_send_frame(d->context, d->frame);
		if (res < 0)
			return res;

		av_packet_unref(d->packet);
		res = avcodec_receive_packet(d->context, d->packet);
		if (res < 0)
			return res;

		p = d->packet->data;
		p_bytes = d->packet->size;

		b = d->outbuf + d->outfill * 4;

#if __BYTE_ORDER == __LITTLE_ENDIAN
		b[0] = 0x72;
		b[1] = 0xf8; /* sync words */
		b[2] = 0x1f;
		b[3] = 0x4e;
		b[4] = 0x01; /* data type */
		b[5] = p[5] & 7; /* bsmod */
		b[6] = (p_bytes * 8) & 0xff;
		b[7] = ((p_bytes * 8) >> 8) & 0xff;
		for (i = 0; i < p_bytes; i+=2) {
			b[i+8] = p[i+1];
			b[i+9] = p[i];
		}
#else
		b[0] = 0xf8; /* sync words */
		b[1] = 0x72;
		b[2] = 0x4e;
		b[3] = 0x1f;
		b[4] = p[5] & 7; /* bsmod */
		b[5] = 0x01; /* data type */
		b[6] = ((p_bytes * 8) >> 8) & 0xff;
		b[7] = (p_bytes * 8) & 0xff;
		memcpy(b+8, p, p_bytes);
#endif
		memset(b+8+p_bytes, 0, AC3_ENC_FRAME_SAMPLES*4 - (p_bytes+8));

		d->outfill += AC3_ENC_FRAME_SAMPLES;
	}

	memcpy(SPA_PTROFF(dst, offs * 4, void), d->outbuf, n_samples * 4);

	if (d->outfill >= n_samples) {
		d->outfill -= n_samples;
		memmove(d->outbuf, d->outbuf + n_samples * 4, d->outfill * 4);
	}
	return n_samples;
}

static int impl_encoder_process(struct encoder *enc, void *dst,
		const float * SPA_RESTRICT src[], uint32_t n_samples)
{
	struct encoder_data *d = enc->data;
	uint32_t offs, to_process;

	offs = 0;
	while (n_samples > 0) {
		to_process = SPA_MIN(AC3_ENC_FRAME_SAMPLES - d->queued, n_samples);
		process(enc, offs, dst, src, to_process);
		n_samples -= to_process;
		offs += to_process;
	}
	return offs;
}

int encoder_init(struct encoder *enc)
{
	struct encoder_data *d;
	int64_t bit_rate;
	AVChannelLayout layout;
	int res;

	switch (enc->n_channels) {
	case 2:
		layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
		bit_rate = 192000;
		break;
	case 6:
		layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_5POINT1;
		bit_rate = 512000;
		break;
	default:
		return -EINVAL;
	}

	d = calloc(1, sizeof(*d));
	if (d == NULL)
		return -errno;

	enc->data = d;

	d->encoder = avcodec_find_encoder(AV_CODEC_ID_AC3);
	if (d->encoder == NULL) {
		impl_encoder_free(enc);
		return -ENOTSUP;
	}

	d->context = avcodec_alloc_context3(d->encoder);
	d->frame = av_frame_alloc();
	d->packet = av_packet_alloc();
	if (d->context == NULL || d->frame == NULL || d->packet == NULL) {
		impl_encoder_free(enc);
		return -ENOMEM;
	}

	d->context->bit_rate = bit_rate;
	d->context->sample_fmt = AV_SAMPLE_FMT_FLTP;
	d->context->sample_rate = enc->rate;
	d->context->time_base = (AVRational) {
		.num = 1,
		.den = enc->rate,
	};
	if ((res = av_channel_layout_copy(&d->context->ch_layout, &layout)) < 0)
		goto error;

	if ((res = avcodec_open2(d->context, d->encoder, NULL)) < 0)
		goto error;
	if (d->context->frame_size != AC3_ENC_FRAME_SAMPLES) {
		res = AVERROR(EINVAL);
		goto error;
	}

	d->frame->format = d->context->sample_fmt;
	d->frame->sample_rate = d->context->sample_rate;
	d->frame->nb_samples = d->context->frame_size;
	if ((res = av_channel_layout_copy(&d->frame->ch_layout,
			&d->context->ch_layout)) < 0)
		goto error;
	if ((res = av_frame_get_buffer(d->frame, 0)) < 0)
		goto error;

	enc->process = impl_encoder_process;
	enc->free = impl_encoder_free;
	return 0;

error:
	impl_encoder_free(enc);
	return res == AVERROR(ENOMEM) ? -ENOMEM : -EIO;
}
