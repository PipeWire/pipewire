/* PipeWire
 *
 * Copyright © 2023 Wim Taymans
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

/*
 [title]
 Audio source using \ref pw_filter "pw_filter"
 [title]
 */

#include <stdio.h>
#include <errno.h>
#include <math.h>
#include <signal.h>

#include <spa/param/audio/format-utils.h>

#include <pipewire/pipewire.h>
#include <pipewire/filter.h>

#define M_PI_M2f (float)(M_PI+M_PI)

#define DEFAULT_CHANNELS	2
#define DEFAULT_RATE		44100

struct data;

struct stream {
	struct data *data;
};

struct data {
	struct pw_main_loop *loop;
	struct pw_filter *filter;
	struct stream *in_stream;
	struct stream *out_stream;
};

/* our data processing function is in general:
 *
 *  struct pw_buffer *b;
 *  b = pw_filter_dequeue_buffer(stream);
 *
 *  .. generate stuff in the buffer ...
 *
 *  pw_filter_queue_buffer(stream, b);
 */
static void on_process(void *userdata, struct spa_io_position *position)
{
	struct data *data = userdata;
	struct pw_buffer *inb, *outb;
	struct spa_buffer *inbuf, *outbuf;
	int n_frames, stride;
	uint8_t *inp, *outp;

	if ((inb = pw_filter_dequeue_buffer(data->in_stream)) == NULL) {
		pw_log_warn("out of input buffers: %m");
		return;
	}
	if ((outb = pw_filter_dequeue_buffer(data->out_stream)) == NULL) {
		pw_log_warn("out of output buffers: %m");
		return;
	}

	inbuf = inb->buffer;
	if ((inp = inbuf->datas[0].data) == NULL)
		return;
	outbuf = outb->buffer;
	if ((outp = outbuf->datas[0].data) == NULL)
		return;

	stride = sizeof(float) * DEFAULT_CHANNELS;
	n_frames = SPA_MIN(outb->requested, inbuf->datas[0].maxsize / stride);

	memcpy(outp, inp, n_frames * stride);

	outbuf->datas[0].chunk->offset = 0;
	outbuf->datas[0].chunk->stride = stride;
	outbuf->datas[0].chunk->size = n_frames * stride;

	pw_filter_queue_buffer(data->out_stream, outb);
	pw_filter_queue_buffer(data->in_stream, inb);
}


static const struct pw_filter_events filter_events = {
	PW_VERSION_FILTER_EVENTS,
	.process = on_process,
};

static void do_quit(void *userdata, int signal_number)
{
	struct data *data = userdata;
	pw_main_loop_quit(data->loop);
}

int main(int argc, char *argv[])
{
	struct data data = { 0, };
	const struct spa_pod *params[1];
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

	pw_init(&argc, &argv);

	/* make a main loop. If you already have another main loop, you can add
	 * the fd of this pipewire mainloop to it. */
	data.loop = pw_main_loop_new(NULL);

	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGINT, do_quit, &data);
	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGTERM, do_quit, &data);

	/* Create a simple filter, the simple filter manages the core and remote
	 * objects for you if you don't need to deal with them.
	 *
	 * Pass your events and a user_data pointer as the last arguments. This
	 * will inform you about the filter state. The most important event
	 * you need to listen to is the process event where you need to process
	 * the data.
	 */
	data.filter = pw_filter_new_simple(
			pw_main_loop_get_loop(data.loop),
			"audio-duplex-filter",
			pw_properties_new(
				PW_KEY_MEDIA_TYPE, "Audio",
				PW_KEY_MEDIA_CATEGORY, "Duplex",
				PW_KEY_MEDIA_ROLE, "Music",
				PW_KEY_NODE_AUTOCONNECT, "true",
				PW_KEY_NODE_RATE, "1/"SPA_STRINGIFY(DEFAULT_RATE),
				NULL),
			&filter_events,
			&data);

	/* Make one parameter with the supported formats. The SPA_PARAM_EnumFormat
	 * id means that this is a format enumeration (of 1 value). */
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format = SPA_AUDIO_FORMAT_F32,
				.channels = DEFAULT_CHANNELS,
				.rate = DEFAULT_RATE ));

	/* make an audio stream input port */
	data.in_stream = pw_filter_add_port(data.filter,
				PW_DIRECTION_INPUT,
				PW_FILTER_PORT_FLAG_MAP_BUFFERS |
				PW_FILTER_PORT_FLAG_AUTOCONNECT,
				sizeof(struct stream),
				pw_properties_new(
					PW_KEY_MEDIA_CLASS, "Audio/Sink",
					NULL),
				params, 1);

	/* make an audio stream output port */
	data.out_stream = pw_filter_add_port(data.filter,
				PW_DIRECTION_OUTPUT,
				PW_FILTER_PORT_FLAG_MAP_BUFFERS |
				PW_FILTER_PORT_FLAG_AUTOCONNECT,
				sizeof(struct stream),
				pw_properties_new(
					PW_KEY_MEDIA_CLASS, "Audio/Source",
					NULL),
				params, 1);

	/* Now connect this filter. We ask that our process function is
	 * called in a realtime thread. */
	if (pw_filter_connect(data.filter,
				PW_FILTER_FLAG_RT_PROCESS,
				NULL, 0) < 0) {
		fprintf(stderr, "can't connect\n");
		return -1;
	}

	/* and wait while we let things run */
	pw_main_loop_run(data.loop);

	pw_filter_destroy(data.filter);
	pw_main_loop_destroy(data.loop);
	pw_deinit();

	return 0;
}
