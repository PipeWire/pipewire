/* Spa */
/* SPDX-FileCopyrightText: Copyright © 2026 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include <stdio.h>
#include <math.h>
#include <errno.h>

#include <spa/utils/defs.h>

#include "encode.h"

#ifdef HAVE_AUDIOCONVERT_FFMPEG
#include <libavcodec/avcodec.h>

#include <spa/param/audio/format-utils.h>
#include <spa/support/cpu.h>
#include <spa/support/log.h>

#define AC3_ENC_FRAME_SAMPLES	1536u
#define DTS_ENC_FRAME_SAMPLES	512u

struct encoder_data {
	const AVCodec *encoder;
	AVCodecContext *context;
	AVFrame *frame;
	AVPacket *packet;
	int frame_size;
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
	uint32_t i, p_bytes, frame_size = d->frame_size;
	int res;
#if __BYTE_ORDER == __LITTLE_ENDIAN
	int o0 = 1, o1 = 0, o2 = 3, o3 = 2, o4 = 5, o5 = 4, o6 = 7, o7 = 6;
#else
	int o0 = 0, o1 = 1, o2 = 2, o3 = 3, o4 = 4, o5 = 5, o6 = 6, o7 = 7;
#endif

	switch (enc->codec) {
	case ENCODER_CODEC_AC3:
		/* wants F32P */
		for (i = 0; i < enc->n_channels; i++) {
			float *s = SPA_PTROFF(src[i], offs * sizeof(float), float);
			void *t = SPA_PTROFF(d->frame->extended_data[i], d->queued * sizeof(float), void);
			memcpy(t, s, n_samples * sizeof(float));
		}
		break;
	case ENCODER_CODEC_DTS:
	{
		/* wants S32 */
		int32_t *t = SPA_PTROFF(d->frame->data[0],
				d->queued * sizeof(int32_t) * enc->n_channels, int32_t);
		int32_t *s = SPA_PTROFF(src[0], offs * sizeof(int32_t) * enc->n_channels, int32_t);
		memcpy(t, s, n_samples * sizeof(int32_t) * enc->n_channels);
		break;
	}
	default:
		return -EINVAL;
	}

	d->queued += n_samples;

	if (d->queued == frame_size) {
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

		b[o0] = 0xf8; /* sync words */
		b[o1] = 0x72;
		b[o2] = 0x4e;
		b[o3] = 0x1f;

		switch (enc->codec) {
		case ENCODER_CODEC_AC3:
			b[o4] = p[5] & 7; /* bsmod */
			b[o5] = 0x01; /* data type */
			break;
		case ENCODER_CODEC_DTS:
			b[o4] = 0;
			b[o5] = 11 + (d->frame_size / 1024);
			break;
		}
		b[o6] = ((p_bytes * 8) >> 8) & 0xff;
		b[o7] = (p_bytes * 8) & 0xff;

#if __BYTE_ORDER == __LITTLE_ENDIAN
		for (i = 0; i < p_bytes; i+=2) {
			b[i+8] = p[i+1];
			b[i+9] = p[i];
		}
#else
		memcpy(b+8, p, p_bytes);
#endif
		memset(b+8+p_bytes, 0, frame_size*4 - (p_bytes+8));

		d->outfill += frame_size;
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
	uint32_t offs, to_process, frame_size = d->frame_size;

	offs = 0;
	while (n_samples > 0) {
		to_process = SPA_MIN(frame_size - d->queued, n_samples);
		process(enc, offs, dst, src, to_process);
		n_samples -= to_process;
		offs += to_process;
	}
	return offs;
}

static inline uint32_t calc_gcd(uint32_t a, uint32_t b)
{
        while (b != 0) {
                uint32_t temp = a;
                a = b;
                b = temp % b;
        }
        return a;
}

int encoder_init(struct encoder *enc)
{
	struct encoder_data *d;
	int64_t bit_rate;
	AVChannelLayout layout;
	int res, codec, sample_fmt;

	d = calloc(1, sizeof(*d));
	if (d == NULL)
		return -errno;

	enc->data = d;

	switch (enc->codec) {
	case ENCODER_CODEC_AC3:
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
			goto invalid;
		}
		d->frame_size = AC3_ENC_FRAME_SAMPLES;
		sample_fmt = AV_SAMPLE_FMT_FLTP;
		codec = AV_CODEC_ID_AC3;
		break;
	case ENCODER_CODEC_DTS:
		switch (enc->n_channels) {
		case 2:
			layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
			bit_rate = 512000;
			break;
		case 6:
			layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_5POINT1;
			bit_rate = 1411200;
			break;
		default:
			goto invalid;
		}
		d->frame_size = DTS_ENC_FRAME_SAMPLES;
		sample_fmt = AV_SAMPLE_FMT_S32;
		codec = AV_CODEC_ID_DTS;
		break;
	default:
		goto invalid;
	}


	d->encoder = avcodec_find_encoder(codec);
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

	if (enc->bit_rate > 0)
		bit_rate = enc->bit_rate;
	/* IEC 61937 sends each encoded frame, after an 8 byte preamble, in
	 * the space of frame_size stereo S16 samples */
	bit_rate = SPA_MIN(bit_rate, (int64_t)(d->frame_size * 4 - 8) * 8 * enc->rate / d->frame_size);
	d->context->bit_rate = bit_rate;
	d->context->sample_fmt = sample_fmt;
	d->context->sample_rate = enc->rate;
	d->context->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
	d->context->time_base = (AVRational) {
		.num = 1,
		.den = enc->rate,
	};
	if ((res = av_channel_layout_copy(&d->context->ch_layout, &layout)) < 0)
		goto error;

	if ((res = avcodec_open2(d->context, d->encoder, NULL)) < 0)
		goto error;
	if (d->context->frame_size != d->frame_size) {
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
invalid:
	res = -EINVAL;
	impl_encoder_free(enc);
	return res;
}
uint32_t encoder_recalc_latency(struct encoder *enc, uint32_t in_samples, bool adjust)
{
	struct encoder_data *d = enc->data;
	uint32_t max_block_latency;

	max_block_latency = d->context->frame_size -
			calc_gcd(d->context->frame_size, in_samples);
	if (adjust)
		d->queued = max_block_latency;
	return max_block_latency + d->context->initial_padding;
}
bool encoder_enabled(uint32_t codec)
{
	return true;
}
#else
bool encoder_enabled(uint32_t codec)
{
	return false;
}
int encoder_init(struct encoder *enc)
{
	return -ENOTSUP;
}
uint32_t encoder_recalc_latency(struct encoder *enc, uint32_t in_samples, bool adjust)
{
	return 0;
}
#endif
