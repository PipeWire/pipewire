/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 Wim Taymans */
/* SPDX-License-Identifier: MIT */

/*
 [title]
 Compressed audio sink using \ref pw_filter "pw_filter", ffmpeg and ALSA
 [title]
 */

#include <stdio.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <stdlib.h>

#include <alsa/asoundlib.h>
#include <libavcodec/avcodec.h>

#include <spa/utils/ringbuffer.h>
#include <spa/param/audio/format-utils.h>

#include <pipewire/pipewire.h>
#include <pipewire/filter.h>

#define DEFAULT_RATE		44100
#define DEFAULT_CHANNELS	2

#define BUFFER_SIZE		(4*1024*1024)

struct port {
	struct spa_audio_info format;
};

struct data {
	struct pw_main_loop *loop;
	struct pw_filter *filter;
	struct port *in_port;
	struct port *out_port;

	struct spa_ringbuffer ring;
	uint8_t *buffer;
	uint32_t stride;

	const AVCodec *codec;
	AVCodecContext *codec_ctx;
	AVFrame *frame;
	AVPacket *packet;
};

static enum AVCodecID subtype_to_codec_id(uint32_t subtype)
{
	switch (subtype) {
	case SPA_MEDIA_SUBTYPE_mp3:
		return AV_CODEC_ID_MP3;
	case SPA_MEDIA_SUBTYPE_ac3:
		return AV_CODEC_ID_AC3;
	case SPA_MEDIA_SUBTYPE_aac:
		return AV_CODEC_ID_AAC;
	case SPA_MEDIA_SUBTYPE_dts:
		return AV_CODEC_ID_DTS;
	case SPA_MEDIA_SUBTYPE_vorbis:
		return AV_CODEC_ID_VORBIS;
	default:
		return AV_CODEC_ID_NONE;
	}
}

static int open_decoder(struct data *data)
{
	enum AVCodecID codec_id;
	int rate, channels, err;
	struct port *in_port = data->in_port;

	codec_id = subtype_to_codec_id(in_port->format.media_subtype);
	if (codec_id == AV_CODEC_ID_NONE)
		return -ENOTSUP;

	data->codec = avcodec_find_decoder(codec_id);
	if (data->codec == NULL) {
		fprintf(stderr, "decoder not found\n");
		return -ENOTSUP;
	}

	data->codec_ctx = avcodec_alloc_context3(data->codec);
	if (data->codec_ctx == NULL)
		return -ENOMEM;

	switch (in_port->format.media_subtype) {
	case SPA_MEDIA_SUBTYPE_mp3:
		rate = in_port->format.info.mp3.rate;
		channels = in_port->format.info.mp3.channels;
		break;
	case SPA_MEDIA_SUBTYPE_ac3:
		rate = in_port->format.info.ac3.rate;
		channels = in_port->format.info.ac3.channels;
		break;
	case SPA_MEDIA_SUBTYPE_aac:
		rate = in_port->format.info.aac.rate;
		channels = in_port->format.info.aac.channels;
		break;
	case SPA_MEDIA_SUBTYPE_dts:
		rate = in_port->format.info.dts.rate;
		channels = in_port->format.info.dts.channels;
		break;
	case SPA_MEDIA_SUBTYPE_vorbis:
		rate = in_port->format.info.vorbis.rate;
		channels = in_port->format.info.vorbis.channels;
		break;
	default:
		rate = DEFAULT_RATE;
		channels = DEFAULT_CHANNELS;
		break;
	}

	if (rate == 0)
		rate = DEFAULT_RATE;
	if (channels == 0)
		channels = DEFAULT_CHANNELS;

	data->codec_ctx->sample_rate = rate;
	av_channel_layout_default(&data->codec_ctx->ch_layout, channels);

	if ((err = avcodec_open2(data->codec_ctx, data->codec, NULL)) < 0) {
		fprintf(stderr, "could not open decoder: %d\n", err);
		goto error_context;
	}

	data->frame = av_frame_alloc();
	data->packet = av_packet_alloc();
	if (data->frame == NULL || data->packet == NULL)
		goto error;
	data->buffer = calloc(1, BUFFER_SIZE);
	if (data->buffer == NULL)
		goto error;
	spa_ringbuffer_init(&data->ring);

	return 0;

error:
	av_frame_free(&data->frame);
	av_packet_free(&data->packet);
error_context:
	avcodec_free_context(&data->codec_ctx);
	return -ENOMEM;

}

static void close_decoder(struct data *data)
{
	av_frame_free(&data->frame);
	av_packet_free(&data->packet);
	avcodec_free_context(&data->codec_ctx);
	data->codec = NULL;
}

static void write_decoded_frames(struct data *data)
{
	int ret;

	while ((ret = avcodec_receive_frame(data->codec_ctx, data->frame)) == 0) {
		int n_samples = data->frame->nb_samples;
		int channels = data->frame->ch_layout.nb_channels;
		uint32_t size = n_samples * channels * 4, index;
		float interleaved[n_samples * channels];
		void *samples;

		if (av_sample_fmt_is_planar(data->codec_ctx->sample_fmt)) {
			/* convert planar float to interleaved */
			for (int i = 0; i < n_samples; i++)
				for (int ch = 0; ch < channels; ch++)
					interleaved[i * channels + ch] =
						((float *)data->frame->extended_data[ch])[i];

			samples = interleaved;
		} else {
			samples = data->frame->data[0];
		}

		spa_ringbuffer_get_write_index(&data->ring, &index);

		spa_ringbuffer_write_data(&data->ring,
				data->buffer, BUFFER_SIZE,
				(index * data->stride) % BUFFER_SIZE,
				samples, size);
		index += n_samples;
		spa_ringbuffer_write_update(&data->ring, index);
	}
}

static void on_process(void *userdata, struct spa_io_position *position)
{
	struct data *data = userdata;
	struct pw_buffer *bin, *bout;
	struct spa_buffer *buf;
	uint8_t *p;
	uint32_t size, index, req;
	int32_t avail;

	if ((bin = pw_filter_dequeue_buffer(data->in_port)) == NULL)
		return;
	if ((bout = pw_filter_dequeue_buffer(data->out_port)) == NULL)
		return;

	buf = bin->buffer;
	p = buf->datas[0].data;
	size = buf->datas[0].chunk->size;
	if (p != NULL && size > 0) {
		data->packet->data = p;
		data->packet->size = size;

		if (avcodec_send_packet(data->codec_ctx, data->packet) == 0)
			write_decoded_frames(data);
	}

	buf = bout->buffer;
	if ((req = bout->requested) == 0)
		req = position->clock.duration;

	avail = spa_ringbuffer_get_read_index(&data->ring, &index);
	if (avail >= (int32_t)req) {
		spa_ringbuffer_read_data(&data->ring,
                         data->buffer, BUFFER_SIZE,
                         (index * data->stride) % BUFFER_SIZE,
			 buf->datas[0].data, req * data->stride);
		index += req;
		spa_ringbuffer_read_update(&data->ring, index);
	}
	else {
		pw_log_warn("%d %d", avail, req);
		memset(buf->datas[0].data, 0, req * data->stride);
	}
	buf->datas[0].chunk->size = req * data->stride;

	pw_filter_queue_buffer(data->out_port, bout);
	pw_filter_queue_buffer(data->in_port, bin);
}

static void on_param_changed(void *userdata, void *port_data,
		uint32_t id, const struct spa_pod *param)
{
	struct data *data = userdata;
	struct port *port = port_data;

	if (port_data == NULL || id != SPA_PARAM_Format || param == NULL)
		return;

	if (spa_format_audio_parse(param, &port->format) < 0) {
		fprintf(stderr, "failed to parse format\n");
		return;
	}

	fprintf(stderr, "format: subtype %u, rate %u, channels %u\n",
			port->format.media_subtype,
			port->format.media_subtype == SPA_MEDIA_SUBTYPE_mp3
				? port->format.info.mp3.rate
				: port->format.info.aac.rate,
			port->format.media_subtype == SPA_MEDIA_SUBTYPE_mp3
				? port->format.info.mp3.channels
				: port->format.info.aac.channels);

	if (port == data->in_port) {
		if (open_decoder(data) < 0) {
			fprintf(stderr, "failed to open decoder\n");
			return;
		}
		data->stride = 4 * DEFAULT_CHANNELS;
	}
}

static const struct pw_filter_events filter_events = {
	PW_VERSION_FILTER_EVENTS,
	.process = on_process,
	.param_changed = on_param_changed,
};

static void do_quit(void *userdata, int signal_number)
{
	struct data *data = userdata;
	pw_main_loop_quit(data->loop);
}

int main(int argc, char *argv[])
{
	struct data data = { 0, };
	const struct spa_pod *params[5];
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

	pw_init(&argc, &argv);

	data.loop = pw_main_loop_new(NULL);

	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGINT, do_quit, &data);
	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGTERM, do_quit, &data);

	data.filter = pw_filter_new_simple(
			pw_main_loop_get_loop(data.loop),
			"compressed-audio-sink",
			pw_properties_new(
				PW_KEY_MEDIA_TYPE, "Audio",
				PW_KEY_MEDIA_CATEGORY, "Playback",
				PW_KEY_MEDIA_ROLE, "Music",
				NULL),
			&filter_events,
			&data);

	/* advertise MP3 and AAC formats */
	params[0] = spa_format_audio_mp3_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_MP3_INIT());
	params[1] = spa_format_audio_ac3_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_AC3_INIT());
	params[2] = spa_format_audio_dts_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_DTS_INIT());
	params[3] = spa_format_audio_aac_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_AAC_INIT());
	params[4] = spa_format_audio_vorbis_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_VORBIS_INIT());

	data.in_port = pw_filter_add_port(data.filter,
			PW_DIRECTION_INPUT,
			PW_FILTER_PORT_FLAG_MAP_BUFFERS,
			sizeof(struct port),
			pw_properties_new(
				PW_KEY_PORT_NAME, "input",
				PW_KEY_MEDIA_CLASS, "Audio/Sink",
				NULL),
			params, SPA_N_ELEMENTS(params));

	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format = SPA_AUDIO_FORMAT_F32,
				.rate = DEFAULT_RATE,
				.channels = DEFAULT_CHANNELS,
				.position = {
					SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR,
					SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE,
					SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR,
				}));

	data.out_port = pw_filter_add_port(data.filter,
			PW_DIRECTION_OUTPUT,
			PW_FILTER_PORT_FLAG_MAP_BUFFERS |
			PW_FILTER_PORT_FLAG_AUTOCONNECT,
			sizeof(struct port),
			pw_properties_new(
				PW_KEY_PORT_NAME, "output",
				PW_KEY_PORT_PASSIVE, "follow-suspend",
				NULL),
			params, 1);


	if (pw_filter_connect(data.filter,
				PW_FILTER_FLAG_RT_PROCESS,
				NULL, 0) < 0) {
		fprintf(stderr, "can't connect\n");
		return 1;
	}

	fprintf(stderr, "running compressed audio sink\n");

	pw_main_loop_run(data.loop);

	close_decoder(&data);

	pw_filter_destroy(data.filter);
	pw_main_loop_destroy(data.loop);
	pw_deinit();

	return 0;
}
