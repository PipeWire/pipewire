/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2019 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <sys/mman.h>
#include <time.h>

#include <spa/buffer/alloc.h>
#include <spa/param/props.h>
#include <spa/param/audio/format.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/video/format.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/tag-utils.h>
#include <spa/node/io.h>
#include <spa/node/utils.h>
#include <spa/utils/names.h>
#include <spa/utils/cleanup.h>
#include <spa/utils/ringbuffer.h>
#include <spa/utils/string.h>
#include <spa/pod/filter.h>
#include <spa/pod/dynamic.h>
#include <spa/debug/types.h>
#include <spa/support/cpu.h>

#include "pipewire/pipewire.h"
#include "pipewire/filter.h"
#include "pipewire/private.h"

PW_LOG_TOPIC_EXTERN(log_filter);
#define PW_LOG_TOPIC_DEFAULT log_filter

#define MAX_BUFFERS	64u

#define MASK_BUFFERS	(MAX_BUFFERS-1)

#define DEFAULT_ALIGN   16

static bool mlock_warned = false;

struct buffer {
	struct pw_buffer this;
	uint32_t id;
#define BUFFER_FLAG_MAPPED	(1 << 0)
#define BUFFER_FLAG_DEQUEUED	(1 << 1)
#define BUFFER_FLAG_ADDED	(1 << 2)
	uint32_t flags;
};

struct queue {
	uint32_t ids[MAX_BUFFERS];
	struct spa_ringbuffer ring;
	uint64_t incount;
	uint64_t outcount;
};

struct data {
	struct pw_context *context;
	struct spa_hook filter_listener;
};

struct param {
	uint32_t id;
	uint32_t stream_id;
#define PARAM_FLAG_LOCKED	(1 << 0)
#define PARAM_FLAG_USER		(1 << 1)
#define PARAM_FLAG_CONVERT	(1 << 2)
	uint32_t flags;
	struct spa_list link;
	struct spa_pod *param;
};

struct port {
	struct spa_list link;

	struct filter *filter;
	struct stream *stream;

	uint32_t id;
	uint32_t convert_id;
	enum spa_direction direction;
};

struct stream {
	struct spa_list link;

	struct filter *filter;

	uint32_t id;
	enum spa_direction direction;
	uint32_t flags;
	struct pw_port *port;

	struct pw_properties *props;

	uint64_t change_mask_all;
	struct spa_port_info info;
	struct spa_list param_list;
#define PORT_EnumFormat	0
#define PORT_Meta	1
#define PORT_IO		2
#define PORT_Format	3
#define PORT_Buffers	4
#define PORT_Latency	5
#define PORT_Tag	6
#define N_PORT_PARAMS	7
	struct spa_param_info params[N_PORT_PARAMS];
	uint32_t convert_params_flags[N_PORT_PARAMS];
	uint32_t convert_port_params_flags[N_PORT_PARAMS];

	struct spa_io_buffers *io;
	struct spa_io_rate_match *io_rate_match;
	uint32_t have_requested;
	uint64_t rate_size;

	struct buffer buffers[MAX_BUFFERS];
	uint32_t n_buffers;
	struct spa_buffer **alloc_buffers;
	uint32_t n_alloc_buffers;

	struct queue dequeued;
	struct queue queued;
	uint64_t queued_size;

	struct spa_latency_info latency[2];

	struct spa_list port_list;
	uint32_t n_ports;

	uint64_t convert_flags;
	uint64_t convert_port_flags;
	struct spa_handle *hnd_convert;
	struct spa_node *convert;
	struct spa_hook convert_listener;
	enum spa_param_port_config_mode convert_mode;
	struct spa_io_buffers conv_buffers;
	struct spa_io_rate_match conv_rate_match;

	struct spa_audio_info default_format;

	unsigned in_recalc;
	unsigned in_enum_sync;

	unsigned have_format:1;
	unsigned recheck_format:1;

	/* from here is what the caller gets as user_data */
	uint8_t user_data[0];
};

struct filter {
	struct pw_filter this;

	const char *path;

	struct pw_context *context;
	struct pw_loop *main_loop;
	struct pw_loop *data_loop;

	uint32_t quantum_limit;
	uint32_t max_align;

	enum pw_filter_flags flags;

	struct spa_node impl_node;
	struct spa_hook_list hooks;
	struct spa_callbacks callbacks;

	struct spa_list stream_list;
	uint32_t n_streams;

	struct pw_map streams;
	struct pw_map ports[2];

	uint64_t change_mask_all;
	struct spa_node_info info;
	struct spa_list param_list;
#define NODE_PropInfo		0
#define NODE_Props		1
#define NODE_ProcessLatency	2
#define NODE_EnumPortConfig     3
#define NODE_PortConfig         4
#define NODE_Tag                5
#define N_NODE_PARAMS		6
	struct spa_param_info params[N_NODE_PARAMS];

	struct spa_process_latency_info process_latency;

	struct data data;
	uintptr_t seq;
	struct pw_filter_port_info port_info;
	uint64_t base_pos;
	uint32_t clock_id;
	uint32_t quantum;

	struct spa_callbacks rt_callbacks;

	unsigned int disconnecting:1;
	unsigned int disconnect_core:1;
	unsigned int draining:1;
	unsigned int drained:1;
	unsigned int allow_mlock:1;
	unsigned int warn_mlock:1;
	unsigned int trigger:1;
	unsigned int started:1;
	unsigned int add_listener:1;
	int in_emit_param_changed;
	int pending_drain;
};

static int get_param_index(uint32_t id)
{
	switch (id) {
	case SPA_PARAM_PropInfo:
		return NODE_PropInfo;
	case SPA_PARAM_Props:
		return NODE_Props;
	case SPA_PARAM_ProcessLatency:
		return NODE_ProcessLatency;
	case SPA_PARAM_EnumPortConfig:
		return NODE_EnumPortConfig;
	case SPA_PARAM_PortConfig:
		return NODE_PortConfig;
	case SPA_PARAM_Tag:
		return NODE_Tag;
	default:
		return -1;
	}
}

static int get_stream_param_index(uint32_t id)
{
	switch (id) {
	case SPA_PARAM_EnumFormat:
		return PORT_EnumFormat;
	case SPA_PARAM_Meta:
		return PORT_Meta;
	case SPA_PARAM_IO:
		return PORT_IO;
	case SPA_PARAM_Format:
		return PORT_Format;
	case SPA_PARAM_Buffers:
		return PORT_Buffers;
	case SPA_PARAM_Latency:
		return PORT_Latency;
	case SPA_PARAM_Tag:
		return PORT_Tag;
	default:
		return -1;
	}
}

static void fix_datatype(struct spa_pod *param)
{
	const struct spa_pod_prop *pod_param;
	struct spa_pod *vals;
	uint32_t dataType, n_vals, choice;

	pod_param = spa_pod_find_prop(param, NULL, SPA_PARAM_BUFFERS_dataType);
	if (pod_param == NULL)
		return;

	vals = spa_pod_get_values(&pod_param->value, &n_vals, &choice);
	if (n_vals == 0)
		return;

	if (spa_pod_get_int(&vals[0], (int32_t*)&dataType) < 0)
		return;

	pw_log_debug("dataType: %" PRIu32, dataType);
	if (dataType & (1u << SPA_DATA_MemPtr)) {
		SPA_POD_VALUE(struct spa_pod_int, &vals[0]) =
			dataType | (1<<SPA_DATA_MemFd);
		pw_log_debug("Change dataType: %u -> %u", dataType,
				SPA_POD_VALUE(struct spa_pod_int, &vals[0]));
	}
}

static int add_param(struct filter *impl, struct stream *stream,
		uint32_t id, uint32_t flags, const struct spa_pod *param)
{
	struct param *p;
	uint32_t stream_id;
	int idx;

	if (param != NULL && !spa_pod_is_object(param))
		return -EINVAL;
	if (param == NULL || !spa_pod_object_has_props((struct spa_pod_object*)param))
		return 0;

	if (id == SPA_ID_INVALID)
		id = SPA_POD_OBJECT_ID(param);

	if (stream != NULL &&
	    (id == SPA_PARAM_EnumPortConfig || id == SPA_PARAM_PortConfig)) {
		stream_id = stream->id;
		stream = NULL;
	} else {
		stream_id = SPA_ID_INVALID;
	}

	p = malloc(sizeof(struct param) + SPA_POD_SIZE(param));
	if (p == NULL)
		return -errno;

	if (id == SPA_PARAM_ProcessLatency && stream == NULL)
		spa_process_latency_parse(param, &impl->process_latency);

	p->id = id;
	p->stream_id = stream_id;
	p->flags = flags;
	p->param = SPA_PTROFF(p, sizeof(struct param), struct spa_pod);
	memcpy(p->param, param, SPA_POD_SIZE(param));
	SPA_POD_OBJECT_ID(p->param) = id;

	if (id == SPA_PARAM_Buffers && stream != NULL &&
	    SPA_FLAG_IS_SET(stream->flags, PW_FILTER_PORT_FLAG_MAP_BUFFERS) &&
	    stream->direction == SPA_DIRECTION_INPUT)
		fix_datatype(p->param);

	pw_log_debug("%p: stream %p param %p id %d (%s)", impl, stream, p, id,
			spa_debug_type_find_name(spa_type_param, id));

	pw_log_pod(SPA_LOG_LEVEL_DEBUG, p->param);

	if (stream != NULL) {
		spa_list_append(&stream->param_list, &p->link);
		idx = get_stream_param_index(id);
		if (idx != -1) {
			stream->info.change_mask |= SPA_PORT_CHANGE_MASK_PARAMS;
			stream->params[idx].flags |= SPA_PARAM_INFO_READ;
			stream->params[idx].user++;
		}
	} else {
		spa_list_append(&impl->param_list, &p->link);
	}
	/* always check node params as well. some stream params such as PropInfo
	 * Props and Tag are exposed on the node */
	idx = get_param_index(id);
	if (idx != -1) {
		impl->info.change_mask |= SPA_NODE_CHANGE_MASK_PARAMS;
		impl->params[idx].flags |= SPA_PARAM_INFO_READ;
		impl->params[idx].user++;
	}
	return 0;
}

static void clear_params(struct filter *impl, struct stream *stream, uint32_t id, uint32_t flags)
{
	struct param *p, *t;
	struct spa_list *param_list;
	bool found = false;
	int i, idx;
	uint32_t stream_id;

	pw_log_debug("%p %s flags:%08x", stream, id == SPA_ID_INVALID ? "all" :
			spa_debug_type_find_name(spa_type_param, id), flags);

	if (stream != NULL &&
	    (id == SPA_PARAM_EnumPortConfig || id == SPA_PARAM_PortConfig)) {
		stream_id = stream->id;
		stream = NULL;
	} else {
		stream_id = SPA_ID_INVALID;
	}

	if (stream)
		param_list = &stream->param_list;
	else
		param_list = &impl->param_list;

	spa_list_for_each_safe(p, t, param_list, link) {
		if ((id == SPA_ID_INVALID ||
		    (p->id == id && !SPA_FLAG_IS_SET(p->flags, PARAM_FLAG_LOCKED))) &&
		    (p->flags & flags) &&
		    (stream_id == SPA_ID_INVALID || p->stream_id == stream_id)) {
			found = true;
			spa_list_remove(&p->link);
			free(p);
		}
	}
	if (found) {
		if (id == SPA_ID_INVALID) {
			if (stream) {
				stream->info.change_mask |= SPA_PORT_CHANGE_MASK_PARAMS;
				for (i = 0; i < N_PORT_PARAMS; i++) {
					stream->params[i].flags &= ~SPA_PARAM_INFO_READ;
					stream->params[i].user++;
				}
				impl->info.change_mask |= SPA_NODE_CHANGE_MASK_PARAMS;
				impl->params[NODE_PropInfo].user++;
				impl->params[NODE_Props].user++;
				impl->params[NODE_Tag].user++;
			} else {
				impl->info.change_mask |= SPA_NODE_CHANGE_MASK_PARAMS;
				for (i = 0; i < N_NODE_PARAMS; i++) {
					impl->params[i].flags &= ~SPA_PARAM_INFO_READ;
					impl->params[i].user++;
				}
			}
		} else {
			if (stream) {
				if ((idx = get_stream_param_index(id)) != -1) {
					stream->info.change_mask |= SPA_PORT_CHANGE_MASK_PARAMS;
					stream->params[idx].flags &= ~SPA_PARAM_INFO_READ;
					stream->params[idx].user++;
				}
				switch (id) {
				case SPA_PARAM_EnumFormat:
					clear_params(impl, stream, SPA_PARAM_EnumPortConfig, flags);
					break;
				case SPA_PARAM_Format:
					clear_params(impl, stream, SPA_PARAM_PortConfig, flags);
					break;
				case SPA_PARAM_PropInfo:
				case SPA_PARAM_Props:
				case SPA_PARAM_Tag:
					if ((idx = get_param_index(id)) != -1) {
						impl->info.change_mask |= SPA_NODE_CHANGE_MASK_PARAMS;
						impl->params[idx].user++;
					}
					break;
				}
			} else {
				if ((idx = get_param_index(id)) != -1) {
					impl->info.change_mask |= SPA_NODE_CHANGE_MASK_PARAMS;
					impl->params[idx].flags &= ~SPA_PARAM_INFO_READ;
					impl->params[idx].user++;
				}
			}
		}
	}
}

static struct port *alloc_port(struct filter *filter, struct stream *stream,
		enum spa_direction direction, uint32_t id)
{
	struct port *p;

	p = calloc(1, sizeof(struct port));
	if (p == NULL)
		return NULL;
	p->filter = filter;
	p->stream = stream;
	p->direction = direction;
	spa_list_append(&stream->port_list, &p->link);
	p->id = pw_map_insert_new(&filter->ports[p->direction], p);
	p->convert_id = id;
	return p;
}

static inline struct port *get_port(struct filter *filter, enum spa_direction direction, uint32_t port_id)
{
	if ((direction != SPA_DIRECTION_INPUT && direction != SPA_DIRECTION_OUTPUT))
		return NULL;
	return pw_map_lookup(&filter->ports[direction], port_id);
}

static inline struct port *get_convert_port(struct filter *filter, struct stream *s,
		enum spa_direction direction, uint32_t id)
{
	struct port *p;
	spa_list_for_each(p, &s->port_list, link)
		if (p->convert_id == id && p->direction == direction)
			return p;
	return NULL;
}

static inline void free_port(struct filter *filter, struct port *port)
{
	spa_list_remove(&port->link);
	spa_node_emit_port_info(&filter->hooks, port->direction, port->id, NULL);
	pw_map_remove(&filter->ports[port->direction], port->id);
	free(port);
}

static inline int push_queue(struct stream *stream, struct queue *queue, struct buffer *buffer)
{
	uint32_t index;

	if (buffer->id >= stream->n_buffers)
		return -EINVAL;

	queue->incount += buffer->this.size;

	spa_ringbuffer_get_write_index(&queue->ring, &index);
	queue->ids[index & MASK_BUFFERS] = buffer->id;
	spa_ringbuffer_write_update(&queue->ring, index + 1);

	return 0;
}

static inline struct buffer *pop_queue(struct stream *stream, struct queue *queue)
{
	uint32_t index, id;
	struct buffer *buffer;

	if (spa_ringbuffer_get_read_index(&queue->ring, &index) < 1) {
		errno = EPIPE;
		return NULL;
	}

	id = queue->ids[index & MASK_BUFFERS];
	spa_ringbuffer_read_update(&queue->ring, index + 1);

	buffer = &stream->buffers[id];
	queue->outcount += buffer->this.size;

	return buffer;
}

static inline void clear_queue(struct stream *stream, struct queue *queue)
{
	spa_ringbuffer_init(&queue->ring);
	queue->incount = queue->outcount;
}

static bool filter_set_state(struct pw_filter *filter, enum pw_filter_state state,
		int res, const char *error)
{
	enum pw_filter_state old = filter->state;
	bool changed = old != state;

	if (changed) {
		free(filter->error);
		filter->error = error ? strdup(error) : NULL;
		filter->error_res = res;

		pw_log_debug("%p: update state from %s -> %s: (%d) %s", filter,
			     pw_filter_state_as_string(old),
			     pw_filter_state_as_string(state), res, error);

		if (state == PW_FILTER_STATE_ERROR) {
			pw_log_error("%p: error (%d) %s", filter, res, error);
			errno = -res;
		}

		filter->state = state;
		pw_filter_emit_state_changed(filter, old, state, error);
	}
	return changed;
}

static struct spa_pod *find_param(struct filter *d, struct spa_list *param_list,
		uint32_t id, uint32_t start)
{
	struct param *p;
	spa_list_for_each(p, param_list, link) {
		if (p->param != NULL && p->id == id)
			return p->param;
	}
	return NULL;
}

static int enum_params(struct filter *d, struct stream *s, int seq,
		uint32_t id, uint32_t start, uint32_t num, const struct spa_pod *filter)
{
	struct spa_result_node_params result;
	uint8_t buffer[1024];
	struct spa_pod_dynamic_builder b;
	uint32_t count = 0;
	struct param *p;
	bool found = false;
	struct spa_list *param_list;

	spa_return_val_if_fail(num != 0, -EINVAL);

	result.id = id;

	if (s != NULL) {
		param_list = &s->param_list;
		result.next = s->id << 16;
	} else {
		param_list = &d->param_list;
		result.next = 0;
	}

	pw_log_debug("%p: %p param id %d (%s) start:%d num:%d", d, param_list, id,
			spa_debug_type_find_name(spa_type_param, id),
			start, num);

	spa_list_for_each(p, param_list, link) {
		struct spa_pod *param;

		param = p->param;
		if (param == NULL || p->id != id)
			continue;

		found = true;

		result.index = result.next++;
		if (result.index < start)
			continue;

		spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 4096);
		if (spa_pod_filter(&b.b, &result.param, param, filter) == 0) {
			spa_node_emit_result(&d->hooks, seq, 0, SPA_RESULT_TYPE_NODE_PARAMS, &result);
			count++;
		}
		spa_pod_dynamic_builder_clean(&b);

		if (count == num)
			break;
	}
	return found ? (int)count : -ENOENT;
}

static int streams_enum_params(struct filter *impl, int seq, uint32_t id, uint32_t start, uint32_t num,
		const struct spa_pod *filter)
{
	struct stream *s;
	int count;

	spa_list_for_each(s, &impl->stream_list, link) {
		if (num == 0)
			break;
		if (s->id != ((start >> 16) & 0xff))
			continue;

		count = enum_params(impl, s, seq, id, start, num, filter);
		if (count < 0)
			return count;

		if ((uint32_t)count >= num)
			break;

		num -= count;
		start = (start & ~0xffff) + 0x10000;
	}
	return 0;
}

static int impl_enum_params(void *object, int seq, uint32_t id, uint32_t start, uint32_t num,
				 const struct spa_pod *filter)
{
	struct filter *impl = object;

	pw_log_debug("%p: %d id:%u %u %u", impl, seq, id, start, num);

	switch (id) {
	case SPA_PARAM_Tag:
	case SPA_PARAM_PropInfo:
	case SPA_PARAM_Props:
		return streams_enum_params(impl, seq, id, start, num, filter);
	case SPA_PARAM_EnumPortConfig:
	case SPA_PARAM_PortConfig:
	case SPA_PARAM_ProcessLatency:
		return enum_params(impl, NULL, seq, id, start, num, filter);
	default:
		return -ENOENT;
	}
	return 0;
}

static void recalc_flags(struct filter *impl, uint64_t flags)
{
	struct stream *s;
	bool old, new_value = false;

	old = SPA_FLAG_IS_SET(impl->info.flags, flags);

	spa_list_for_each(s, &impl->stream_list, link) {
		if (s->convert_mode == SPA_PARAM_PORT_CONFIG_MODE_passthrough)
			continue;
		if (s->convert_flags & flags) {
			new_value = true;
			break;
		}
	}
	if (old != new_value) {
		SPA_FLAG_UPDATE(impl->info.flags, flags, new_value);
		impl->info.change_mask |= SPA_NODE_CHANGE_MASK_FLAGS;
	}
}

static struct stream *find_stream(struct filter *impl, const char *group)
{
	struct stream *s;
	spa_list_for_each(s, &impl->stream_list, link) {
		const char *g = pw_properties_get(s->props, PW_KEY_PORT_GROUP);
		if (group == NULL || g == NULL || spa_streq(g, group))
			return s;
	}
	return NULL;
}

static int update_port_config(struct filter *impl, struct stream *stream,
		uint32_t id, uint32_t config_id);
static void emit_node_info(struct filter *d, bool full);
static void emit_stream_info(struct filter *d, struct stream *s, bool full);

static int impl_set_param(void *object, uint32_t id, uint32_t flags, const struct spa_pod *param)
{
	struct filter *impl = object;
	struct pw_filter *filter = &impl->this;
	struct stream *stream = NULL;
	const char *group = NULL;
	int res = 0;

	switch (id) {
	case SPA_PARAM_Props:
		if (spa_pod_parse_object(param,
				SPA_TYPE_OBJECT_Props, NULL,
				SPA_PROP_group, SPA_POD_OPT_String(&group)) < 0)
			return -EINVAL;
		stream = find_stream(impl, group);
		break;
	case SPA_PARAM_PortConfig:
	{
		enum spa_direction dir;
		enum spa_param_port_config_mode mode;

		if (spa_pod_parse_object(param,
				SPA_TYPE_OBJECT_ParamPortConfig, NULL,
				SPA_PARAM_PORT_CONFIG_direction, SPA_POD_Id(&dir),
				SPA_PARAM_PORT_CONFIG_mode, SPA_POD_Id(&mode),
				SPA_PARAM_PORT_CONFIG_group, SPA_POD_OPT_String(&group)) < 0)
			return -EINVAL;

		stream = find_stream(impl, group);
		if (stream != NULL) {
			if (stream->direction != dir)
				return -EINVAL;
			if (stream->convert == NULL &&
			    mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough)
				return -EINVAL;
			stream->convert_mode = mode;
			if (mode == SPA_PARAM_PORT_CONFIG_MODE_passthrough) {
				clear_params(impl, stream, SPA_PARAM_EnumPortConfig, PARAM_FLAG_CONVERT);
				clear_params(impl, stream, SPA_PARAM_PortConfig, PARAM_FLAG_CONVERT);
				clear_params(impl, stream, SPA_PARAM_PropInfo, PARAM_FLAG_CONVERT);
				clear_params(impl, stream, SPA_PARAM_Props, PARAM_FLAG_CONVERT);
				clear_params(impl, stream, SPA_PARAM_Tag, PARAM_FLAG_CONVERT);
				alloc_port(impl, stream, stream->direction, 0);
				recalc_flags(impl, SPA_NODE_FLAG_NEED_CONFIGURE);
				emit_stream_info(impl, stream, true);
			}
		}
		break;
	}
	}
	if (stream != NULL && stream->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough) {
		res = spa_node_set_param(stream->convert, id, flags, param);
		if (res < 0)
			return res;
	}
	switch (id) {
	case SPA_PARAM_Props:
		pw_filter_emit_param_changed(filter, NULL, id, param);
		break;
	case SPA_PARAM_PortConfig:
		if (stream != NULL)
			update_port_config(impl, stream, SPA_PARAM_Format, id);
		break;
	}
	if (stream != NULL)
		emit_stream_info(impl, stream, false);
	emit_node_info(impl, false);

	return res;
}

static int impl_set_io(void *object, uint32_t id, void *data, size_t size)
{
	struct filter *impl = object;
	struct stream *s;

	pw_log_debug("%p: io %d %p/%zd", impl, id, data, size);

	spa_list_for_each(s, &impl->stream_list, link) {
		if (s->convert != NULL)
			spa_node_set_io(s->convert, id, data, size);
	}
	pw_filter_emit_io_changed(&impl->this, NULL, id, data, size);

	return 0;
}

static int node_enum_params_sync(struct stream *s,
		uint32_t id, uint32_t *index, const struct spa_pod *filter,
		struct spa_pod **param, struct spa_pod_builder *builder)
{
	int res;
	s->in_enum_sync++;
	res = spa_node_enum_params_sync(s->convert, id, index, filter, param, builder);
	s->in_enum_sync--;
	return res;
}
static int node_port_enum_params_sync(struct stream *s,
		enum spa_direction direction, uint32_t port_id,
		uint32_t id, uint32_t *index, const struct spa_pod *filter,
		struct spa_pod **param, struct spa_pod_builder *builder)
{
	int res;
	s->in_enum_sync++;
	res = spa_node_port_enum_params_sync(s->convert, direction, port_id, id, index,
			filter, param, builder);
	s->in_enum_sync--;
	return res;
}

#define SPA_STRNULL(str,fallback) ({ const char *s = (str); s ? s : (fallback); })

static int debug_params(struct filter *impl, struct stream *s,
		enum spa_direction direction, uint32_t port_id, uint32_t id, struct spa_pod *filter,
		const char *debug, int err)
{
	struct spa_pod_builder b = { 0 };
	uint8_t buffer[4096];
	uint32_t state;
	struct spa_pod *param;
	int res, count = 0;

	pw_log_error("params %s: %d:%d (%s) %s",
			SPA_STRNULL(spa_debug_type_find_name(spa_type_param, id), "unknown"),
			direction, port_id, debug, err ? spa_strerror(err) : "no matching params");
	if (err == -EBUSY)
		return 0;

	if (filter) {
		pw_log_error("with this filter:");
		pw_log_pod(SPA_LOG_LEVEL_DEBUG, filter);
	} else {
		pw_log_error("there was no filter");
	}

	state = 0;
	while (true) {
		spa_pod_builder_init(&b, buffer, sizeof(buffer));
		res = node_port_enum_params_sync(s, direction, port_id,
					id, &state, NULL, &param, &b);
		if (res != 1) {
			if (res < 0)
				pw_log_error("  error: %s", spa_strerror(res));
			break;
		}
		pw_log_error("unmatched %s %d:", debug, count);
		pw_log_pod(SPA_LOG_LEVEL_DEBUG, param);
		count++;
	}
	if (count == 0)
		pw_log_error("could not get any %s", debug);

	return 0;
}

static int stream_use_buffers(struct filter *impl, struct stream *stream,
		uint32_t flags, struct spa_buffer **buffers, uint32_t n_buffers);
static int stream_set_param(struct filter *impl, struct stream *stream,
			       uint32_t id, uint32_t flags,
			       const struct spa_pod *param);

static int negotiate_buffers(struct filter *impl, struct stream *s)
{
	uint8_t buffer[4096];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	uint32_t state;
	struct spa_pod *param;
	int res;
	bool follower_alloc, conv_alloc;
	uint32_t i, size, buffers, blocks, align, flags, stride = 0;
	uint32_t *aligns;
	struct spa_data *datas;
	uint32_t follower_flags, conv_flags;

	pw_log_debug("%p: n_buffers:%d", impl, s->n_buffers);

	if (s->convert_mode == SPA_PARAM_PORT_CONFIG_MODE_passthrough)
		return 0;

	if (s->n_buffers > 0)
		return 0;

	param = find_param(impl, &s->param_list, SPA_PARAM_Buffers, 0);

	state = 0;
	if ((res = node_port_enum_params_sync(s,
				SPA_DIRECTION_REVERSE(s->direction), 0,
				SPA_PARAM_Buffers, &state,
				param, &param, &b)) != 1) {
		debug_params(impl, s,
				SPA_DIRECTION_REVERSE(s->direction), 0,
				SPA_PARAM_Buffers, param, "convert buffers", res);
		return -ENOTSUP;
	}
	if (param == NULL)
		return -ENOTSUP;

	spa_pod_fixate(param);

	follower_flags = s->info.flags;
	conv_flags = s->convert_flags;

	follower_alloc = SPA_FLAG_IS_SET(follower_flags, SPA_PORT_FLAG_CAN_ALLOC_BUFFERS);
	conv_alloc = SPA_FLAG_IS_SET(conv_flags, SPA_PORT_FLAG_CAN_ALLOC_BUFFERS);

	flags = 0;
	if (conv_alloc || follower_alloc) {
		flags |= SPA_BUFFER_ALLOC_FLAG_NO_DATA;
		if (conv_alloc)
			follower_alloc = false;
	}

	align = DEFAULT_ALIGN;

	if ((res = spa_pod_parse_object(param,
			SPA_TYPE_OBJECT_ParamBuffers, NULL,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(&buffers),
			SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(&blocks),
			SPA_PARAM_BUFFERS_size,    SPA_POD_Int(&size),
			SPA_PARAM_BUFFERS_stride,  SPA_POD_Int(&stride),
			SPA_PARAM_BUFFERS_align,   SPA_POD_OPT_Int(&align))) < 0)
		return res;

	pw_log_debug("%p: buffers:%d, blocks:%d, size:%d, stride:%d align:%d %d:%d",
			s, buffers, blocks, size, stride, align, follower_alloc, conv_alloc);

	align = SPA_MAX(align, impl->max_align);

	datas = alloca(sizeof(struct spa_data) * blocks);
	memset(datas, 0, sizeof(struct spa_data) * blocks);
	aligns = alloca(sizeof(uint32_t) * blocks);
	for (i = 0; i < blocks; i++) {
		datas[i].type = SPA_DATA_MemPtr;
		datas[i].flags = SPA_DATA_FLAG_READWRITE | SPA_DATA_FLAG_DYNAMIC;
		datas[i].maxsize = size;
		aligns[i] = align;
	}

	free(s->alloc_buffers);
	s->alloc_buffers = spa_buffer_alloc_array(buffers, flags, 0, NULL, blocks, datas, aligns);
	if (s->alloc_buffers == NULL)
		return -errno;
	s->n_alloc_buffers = buffers;

	if ((res = spa_node_port_use_buffers(s->convert,
		       SPA_DIRECTION_REVERSE(s->direction), 0,
		       conv_alloc ? SPA_NODE_BUFFERS_FLAG_ALLOC : 0,
		       s->alloc_buffers, s->n_alloc_buffers)) < 0)
		return res;

	if ((res = stream_use_buffers(impl, s,
		       follower_alloc ? SPA_NODE_BUFFERS_FLAG_ALLOC : 0,
		       s->alloc_buffers, s->n_alloc_buffers)) < 0)
		return res;

	return 0;
}

static int configure_format(struct filter *impl, struct stream *s, uint32_t flags, const struct spa_pod *format)
{
	int res;

	if (format == NULL && !s->have_format)
		return 0;

	pw_log_info("%p: configure format:", s);
	if (format)
		pw_log_format(SPA_LOG_LEVEL_INFO, format);

	if ((res = stream_set_param(impl, s, SPA_PARAM_Format, flags, format)) < 0)
		return res;

	if (res > 0) {
		/* format was changed to nearest compatible format */
		format = find_param(impl, &s->param_list, SPA_PARAM_Format, 0);
		if (format == NULL)
			return -EIO;
	}

	if ((res = spa_node_port_set_param(s->convert,
				   SPA_DIRECTION_REVERSE(s->direction), 0,
				   SPA_PARAM_Format, flags,
				   format)) < 0)
			return res;

	s->have_format = format != NULL;
	if (format == NULL) {
		s->n_buffers = 0;
	} else {
		res = negotiate_buffers(impl, s);
	}
	emit_stream_info(impl, s, false);
	emit_node_info(impl, false);

	return res;
}

static struct spa_pod *merge_objects(struct spa_pod_builder *b, uint32_t id,
			struct spa_pod_object *o1, struct spa_pod_object *o2)
{
	const struct spa_pod_prop *p1, *p2;
	struct spa_pod_frame f;
	struct spa_pod_builder_state state;
	int res = 0;

	if (o2 == NULL || SPA_POD_TYPE(o1) != SPA_POD_TYPE(o2))
		return (struct spa_pod*)o1;

	spa_pod_builder_push_object(b, &f, o1->body.type, o1->body.id);
	p2 = NULL;
	SPA_POD_OBJECT_FOREACH(o1, p1) {
		p2 = spa_pod_object_find_prop(o2, p2, p1->key);
		if (p2 != NULL) {
			spa_pod_builder_get_state(b, &state);
			res = spa_pod_filter_prop(b, p1, p2);
			if (res < 0)
		                spa_pod_builder_reset(b, &state);
		}
		if (p2 == NULL || res < 0)
			spa_pod_builder_raw_padded(b, p1, SPA_POD_PROP_SIZE(p1));
	}
	p1 = NULL;
	SPA_POD_OBJECT_FOREACH(o2, p2) {
		p1 = spa_pod_object_find_prop(o1, p1, p2->key);
		if (p1 != NULL)
			continue;
		spa_pod_builder_raw_padded(b, p2, SPA_POD_PROP_SIZE(p2));
	}
	return spa_pod_builder_pop(b, &f);
}

static int negotiate_format(struct filter *impl, struct stream *s)
{
	uint32_t state;
	struct spa_pod *format, *def;
	uint8_t buffer[4096];
	struct spa_pod_builder b = { 0 };
	int res;

	pw_log_debug("%p: %p: have_format:%d", impl, s, s->have_format);

	if (s->have_format)
		return 0;

	if (s->convert_mode == SPA_PARAM_PORT_CONFIG_MODE_passthrough)
		return 0;

	spa_pod_builder_init(&b, buffer, sizeof(buffer));

	format = find_param(impl, &s->param_list, SPA_PARAM_EnumFormat, 0);

	state = 0;
	if ((res = node_port_enum_params_sync(s,
				SPA_DIRECTION_REVERSE(s->direction), 0,
				SPA_PARAM_EnumFormat, &state,
				format, &format, &b)) != 1) {
		debug_params(impl, s,
				SPA_DIRECTION_REVERSE(s->direction), 0,
				SPA_PARAM_EnumFormat, format, "convert format", res);
		res = -ENOTSUP;
		goto done;
	}
	if (format == NULL) {
		res = -ENOTSUP;
		goto done;
	}

	def = spa_format_audio_build(&b, SPA_PARAM_Format, &s->default_format);

	format = merge_objects(&b, SPA_PARAM_Format,
			(struct spa_pod_object*)format,
			(struct spa_pod_object*)def);

	spa_pod_fixate(format);

	res = configure_format(impl, s, SPA_NODE_PARAM_FLAG_NEAREST, format);

done:
	return res;
}

static int setup_filter(struct filter *impl)
{
	struct stream *s;
	int res;
	spa_list_for_each(s, &impl->stream_list, link) {
		if ((res = negotiate_format(impl, s)) < 0)
			return res;
	}
	return 0;
}

static int impl_send_command(void *object, const struct spa_command *command)
{
	struct filter *impl = object;
	struct pw_filter *filter = &impl->this;
	uint32_t id = SPA_NODE_COMMAND_ID(command);
	struct stream *s;
	int res;

	pw_log_debug("%p: command %s", impl,
			spa_debug_type_find_name(spa_type_node_command_id, id));

	switch (id) {
	case SPA_NODE_COMMAND_Start:
		if (impl->started)
			return 0;
		if ((res = setup_filter(impl)) < 0)
			return res;
		impl->started = true;
		break;
	case SPA_NODE_COMMAND_Suspend:
		impl->started = false;
		break;
	case SPA_NODE_COMMAND_Pause:
		if ((res = setup_filter(impl)) < 0)
			return res;
		impl->started = false;
		break;
	case SPA_NODE_COMMAND_Flush:
		break;
	default:
		break;
	}
	spa_list_for_each(s, &impl->stream_list, link) {
		if (s->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough &&
		    (res = spa_node_send_command(s->convert, command)) < 0) {
			pw_log_error("%p: can't send command %d: %s",
					impl, SPA_NODE_COMMAND_ID(command),
					spa_strerror(res));
			return res;
		}
	}

	switch (id) {
	case SPA_NODE_COMMAND_Suspend:
	case SPA_NODE_COMMAND_Flush:
	case SPA_NODE_COMMAND_Pause:
		if (filter->state == PW_FILTER_STATE_STREAMING && id != SPA_NODE_COMMAND_Flush) {
			pw_log_debug("%p: pause", filter);
			filter_set_state(filter, PW_FILTER_STATE_PAUSED, 0, NULL);
		}
		break;
	case SPA_NODE_COMMAND_Start:
		if (filter->state == PW_FILTER_STATE_PAUSED) {
			pw_log_debug("%p: start", filter);
			filter_set_state(filter, PW_FILTER_STATE_STREAMING, 0, NULL);
		}
		break;
	default:
		break;
	}
	pw_filter_emit_command(filter, command);

	return 0;
}

static void emit_node_info(struct filter *d, bool full)
{
	uint32_t i;
	uint64_t old = full ? d->info.change_mask : 0;
	if (full)
		d->info.change_mask = d->change_mask_all;
	pw_log_debug("%p: %d change 0x%"PRIx64" old %"PRIx64, d, full, d->info.change_mask, old);
	if (d->info.change_mask != 0) {
		if (d->info.change_mask & SPA_NODE_CHANGE_MASK_PARAMS) {
			for (i = 0; i < d->info.n_params; i++) {
				if (d->params[i].user > 0) {
					d->params[i].flags ^= SPA_PARAM_INFO_SERIAL;
					d->params[i].user = 0;
				}
			}
		}
		spa_node_emit_info(&d->hooks, &d->info);
	}
	d->info.change_mask = old;
}
static int recalc_latency(struct filter *impl, struct stream *s)
{
	uint8_t buffer[1024];
	struct spa_pod_builder b;
	const struct spa_pod *param;
	int res;

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	param = spa_latency_build(&b,
			SPA_PARAM_Latency, &s->latency[s->direction]);

	pw_log_debug("%p: forward latency to convert", s);
	s->in_recalc++;
	res = spa_node_port_set_param(s->convert,
				   SPA_DIRECTION_REVERSE(s->direction), 0,
				   SPA_PARAM_Latency, 0, param);
	s->in_recalc--;

	return res;
}

static int handle_stream_param_update(struct filter *impl, struct stream *s, uint32_t id)
{
	switch (id) {
	case SPA_PARAM_Latency:
		recalc_latency(impl, s);
		break;
	case SPA_PARAM_Tag:
		break;
	}
	return 0;
}

static void emit_stream_info(struct filter *d, struct stream *s, bool full)
{
	uint64_t old = full ? s->info.change_mask : 0;
	struct port *p;
	if (full)
		s->info.change_mask = s->change_mask_all;

	pw_log_debug("%p: full:%d change 0x%"PRIx64" old %"PRIx64, s, full, s->info.change_mask, old);

	if (s->info.change_mask != 0) {
		if (s->info.change_mask & SPA_PORT_CHANGE_MASK_PARAMS) {
			uint32_t i;
			for (i = 0; i < s->info.n_params; i++) {
				if (s->params[i].user > 0) {
					s->params[i].flags ^= SPA_PARAM_INFO_SERIAL;
					if (s->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough &&
					    s->in_recalc == 0)
						handle_stream_param_update(d, s, s->params[i].id);
					s->params[i].user = 0;
				}
			}
		}
		spa_list_for_each(p, &s->port_list, link) {
			if (s->convert_mode == SPA_PARAM_PORT_CONFIG_MODE_passthrough)
				spa_node_emit_port_info(&d->hooks, p->direction, p->id, &s->info);
		}
	}
	s->info.change_mask = old;
}

static int impl_add_listener(void *object,
		struct spa_hook *listener,
		const struct spa_node_events *events,
		void *data)
{
	struct filter *d = object;
	struct spa_hook_list save;
	struct stream *s;

	spa_hook_list_isolate(&d->hooks, &save, listener, events, data);

	d->add_listener = true;

	emit_node_info(d, true);

	spa_list_for_each(s, &d->stream_list, link)
		emit_stream_info(d, s, true);

	spa_hook_list_join(&d->hooks, &save);

	d->add_listener = false;

	return 0;
}

static int impl_set_callbacks(void *object,
			      const struct spa_node_callbacks *callbacks, void *data)
{
	struct filter *d = object;

	d->callbacks = SPA_CALLBACKS_INIT(callbacks, data);

	return 0;
}

static int stream_set_io(struct filter *impl, struct stream *stream,
			    uint32_t id, void *data, size_t size)
{
	switch (id) {
	case SPA_IO_Buffers:
		if (data && size >= sizeof(struct spa_io_buffers))
			stream->io = data;
		else
			stream->io = NULL;
		break;
	case SPA_IO_RateMatch:
		if (data && size >= sizeof(struct spa_io_rate_match))
			stream->io_rate_match = data;
		else
			stream->io_rate_match = NULL;
		break;
	}
	pw_filter_emit_io_changed(&impl->this, stream->user_data, id, data, size);
	return 0;
}

static int impl_port_set_io(void *object, enum spa_direction direction, uint32_t port_id,
			    uint32_t id, void *data, size_t size)
{
	struct filter *impl = object;
	struct port *port;
	struct stream *stream;
	int res;

	pw_log_debug("%p: port %d:%d id:%d (%s) %p %zd", impl, direction, port_id, id,
			spa_debug_type_find_name(spa_type_io, id), data, size);

	if ((port = get_port(impl, direction, port_id)) == NULL)
		return -EINVAL;

	stream = port->stream;

	if (stream->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough) {
		res = spa_node_port_set_io(stream->convert, direction, port->convert_id,
				id, data, size);
	} else {
		res = stream_set_io(impl, stream, id, data, size);
	}
	return res;
}

static int impl_port_enum_params(void *object, int seq,
				 enum spa_direction direction, uint32_t port_id,
				 uint32_t id, uint32_t start, uint32_t num,
				 const struct spa_pod *filter)
{
	struct filter *d = object;
	struct port *port;
	struct stream *stream;
	int res;

	if ((port = get_port(d, direction, port_id)) == NULL)
		return -EINVAL;

	stream = port->stream;

	if (stream->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough) {
		res = spa_node_port_enum_params(stream->convert, seq, direction,
				port->convert_id, id, start, num, filter);
	} else {
		res = enum_params(d, stream, seq, id, start, num, filter);
	}
	return res;
}

static int add_port_config(struct filter *impl, struct stream *stream,
		uint32_t id, struct spa_pod *format)
{
	uint8_t buffer[1024];
	spa_auto(spa_pod_dynamic_builder) b = { 0 };
	const struct spa_pod *f1;;
	struct spa_pod_frame f[1];
	struct spa_pod *param = NULL;
	uint32_t start = 0;

	spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 4096);
	if (stream->convert_mode == SPA_PARAM_PORT_CONFIG_MODE_passthrough) {
		const char *group = pw_properties_get(stream->props, PW_KEY_PORT_GROUP);
		spa_pod_builder_push_object(&b.b, &f[0],
				SPA_TYPE_OBJECT_ParamPortConfig, id);
		spa_pod_builder_add(&b.b,
				SPA_PARAM_PORT_CONFIG_direction, SPA_POD_Id(stream->direction),
				SPA_PARAM_PORT_CONFIG_group, SPA_POD_String(group),
				SPA_PARAM_PORT_CONFIG_mode, SPA_POD_Id(SPA_PARAM_PORT_CONFIG_MODE_passthrough),
				SPA_PARAM_PORT_CONFIG_monitor, SPA_POD_Bool(false),
				SPA_PARAM_PORT_CONFIG_control, SPA_POD_Bool(false),
				0);
		if (format) {
			spa_pod_builder_add(&b.b,
				SPA_PARAM_PORT_CONFIG_internalFormat, SPA_POD_Pod(format),
				SPA_PARAM_PORT_CONFIG_format, SPA_POD_Pod(format),
				0);
		}
		param = spa_pod_builder_pop(&b.b, &f[0]);
		add_param(impl, stream, id, PARAM_FLAG_USER, param);
	} else {
		spa_pod_builder_push_object(&b.b, &f[0],
				SPA_TYPE_OBJECT_ParamPortConfig, id);
		spa_pod_builder_add(&b.b,
				SPA_PARAM_PORT_CONFIG_direction, SPA_POD_Id(stream->direction), 0);
		if (format) {
			spa_pod_builder_add(&b.b,
				SPA_PARAM_PORT_CONFIG_internalFormat, SPA_POD_Pod(format), 0);
		}
		f1 = spa_pod_builder_pop(&b.b, &f[0]);

		if (node_enum_params_sync(stream, id, &start, f1, &param, &b.b) > 0)
			add_param(impl, stream, id, PARAM_FLAG_USER, param);
	}
	return 0;
}

static int update_port_config(struct filter *impl, struct stream *stream,
		uint32_t id, uint32_t config_id)
{
	struct param *p;

	clear_params(impl, stream, config_id, PARAM_FLAG_USER);

	if (stream->convert == NULL)
		return 0;

	if (id == SPA_PARAM_Format) {
		struct spa_pod *format = find_param(impl, &stream->param_list, SPA_PARAM_Format, 0);
		add_port_config(impl, stream, config_id, format);
	} else {
		spa_list_for_each(p, &stream->param_list, link) {
			struct spa_pod *format;

			format = p->param;
			if (format == NULL || p->id != id)
				continue;

			add_port_config(impl, stream, config_id, format);
		}
	}
	return 0;
}

static int update_params(struct filter *impl, struct stream *stream, uint32_t id,
		const struct spa_pod **params, uint32_t n_params)
{
	uint32_t i;
	int res = 0;
	bool update_latency = false;

	if (id != SPA_ID_INVALID) {
		clear_params(impl, stream, id, PARAM_FLAG_USER);
	} else {
		for (i = 0; i < n_params; i++) {
			if (params[i] == NULL || !spa_pod_is_object(params[i]))
				continue;
			clear_params(impl, stream, SPA_POD_OBJECT_ID(params[i]), PARAM_FLAG_USER);
		}
	}
	for (i = 0; i < n_params; i++) {
		if (params[i] == NULL)
			continue;

		if (stream != NULL &&
		    spa_pod_is_object(params[i]) &&
		    SPA_POD_OBJECT_ID(params[i]) == SPA_PARAM_Latency) {
			struct spa_latency_info info;
			if (spa_latency_parse(params[i], &info) >= 0 &&
			    spa_latency_info_compare(&info, &stream->latency[info.direction])) {
				stream->latency[info.direction] = info;
				pw_log_debug("stream %p: set %s latency %f-%f %d-%d %"PRIu64"-%"PRIu64, stream,
					info.direction == SPA_DIRECTION_INPUT ? "input" : "output",
					info.min_quantum, info.max_quantum,
					info.min_rate, info.max_rate,
					info.min_ns, info.max_ns);
				update_latency = true;
			}
			continue;
		}
		if ((res = add_param(impl, stream, id, PARAM_FLAG_USER, params[i])) < 0)
			break;
	}
	if (stream != NULL) {
		if (update_latency) {
			uint8_t buffer[4096];
			struct spa_pod_builder b;

			spa_pod_builder_init(&b, buffer, sizeof(buffer));
			add_param(impl, stream, SPA_PARAM_Latency, PARAM_FLAG_USER,
					spa_latency_build(&b, SPA_PARAM_Latency, &stream->latency[0]));
			add_param(impl, stream, SPA_PARAM_Latency, PARAM_FLAG_USER,
					spa_latency_build(&b, SPA_PARAM_Latency, &stream->latency[1]));
		}
		if (stream->info.change_mask & SPA_PORT_CHANGE_MASK_PARAMS) {
			if (stream->params[PORT_EnumFormat].user > 0)
				update_port_config(impl, stream, SPA_PARAM_EnumFormat,
						SPA_PARAM_EnumPortConfig);
			if (stream->params[PORT_Format].user > 0)
				update_port_config(impl, stream, SPA_PARAM_Format,
						SPA_PARAM_PortConfig);
		}
	}
	return res;
}

static int map_data(struct filter *impl, struct spa_data *data, int prot)
{
	void *ptr;
	struct pw_map_range range;

	if (pw_map_range_init(&range, data->mapoffset, data->maxsize, impl->context->sc_pagesize) < 0) {
		pw_log_error("%p: invalid buffer map range", impl);
		return -EOVERFLOW;
	}

	ptr = mmap(NULL, range.size, prot, MAP_SHARED, data->fd, range.offset);
	if (ptr == MAP_FAILED) {
		pw_log_error("%p: failed to mmap buffer mem: %m", impl);
		return -errno;
	}
	data->data = SPA_PTROFF(ptr, range.start, void);
	pw_log_debug("%p: fd %"PRIi64" mapped %d %d %p", impl, data->fd,
			range.offset, range.size, data->data);

	if (impl->allow_mlock && mlock(data->data, data->maxsize) < 0) {
		if (errno != ENOMEM || !mlock_warned) {
			pw_log(impl->warn_mlock ? SPA_LOG_LEVEL_WARN : SPA_LOG_LEVEL_DEBUG,
					"%p: Failed to mlock memory %p %u: %s", impl,
					data->data, data->maxsize,
					errno == ENOMEM ?
					"This is not a problem but for best performance, "
					"consider increasing RLIMIT_MEMLOCK" : strerror(errno));
			mlock_warned |= errno == ENOMEM;
		}
	}
	return 0;
}

static int unmap_data(struct filter *impl, struct spa_data *data)
{
	struct pw_map_range range;

	if (pw_map_range_init(&range, data->mapoffset, data->maxsize, impl->context->sc_pagesize) < 0)
		return -EOVERFLOW;

	if (munmap(SPA_PTROFF(data->data, -range.start, void), range.size) < 0)
		pw_log_warn("%p: failed to unmap: %m", impl);

	pw_log_debug("%p: fd %"PRIi64" unmapped", impl, data->fd);
	return 0;
}

static void clear_buffers(struct stream *stream)
{
	uint32_t i, j;
	struct filter *impl = stream->filter;

	pw_log_debug("%p: clear buffers %d", impl, stream->n_buffers);

	for (i = 0; i < stream->n_buffers; i++) {
		struct buffer *b = &stream->buffers[i];

		if (SPA_FLAG_IS_SET(b->flags, BUFFER_FLAG_ADDED))
			pw_filter_emit_remove_buffer(&impl->this, stream->user_data, &b->this);

		if (SPA_FLAG_IS_SET(b->flags, BUFFER_FLAG_MAPPED)) {
			for (j = 0; j < b->this.buffer->n_datas; j++) {
				struct spa_data *d = &b->this.buffer->datas[j];
				if (SPA_FLAG_IS_SET(d->flags, SPA_DATA_FLAG_MAPPABLE)) {
					pw_log_debug("%p: clear buffer %d mem",
							impl, b->id);
					unmap_data(impl, d);
				}
			}
		}
	}
	stream->n_buffers = 0;
	clear_queue(stream, &stream->dequeued);
	clear_queue(stream, &stream->queued);
}

static int default_latency(struct filter *impl, struct stream *stream, enum spa_direction direction)
{
	struct pw_filter *filter = &impl->this;
	struct spa_latency_info info;
	struct stream *s;

	spa_latency_info_combine_start(&info, direction);
	spa_list_for_each(s, &impl->stream_list, link) {
		if (s->direction == direction)
			continue;
		spa_latency_info_combine(&info, &s->latency[direction]);
	}
	spa_latency_info_combine_finish(&info);

	spa_process_latency_info_add(&impl->process_latency, &info);

	spa_list_for_each(s, &impl->stream_list, link) {
		uint8_t buffer[4096];
		struct spa_pod_builder b;
		const struct spa_pod *params[1];

		if (s->direction != direction)
			continue;

		spa_pod_builder_init(&b, buffer, sizeof(buffer));
		params[0] = spa_latency_build(&b, SPA_PARAM_Latency, &info);
		pw_filter_update_params(filter, s->user_data, params, 1);
	}
	return 0;
}

static int handle_latency(struct filter *impl, struct stream *stream, const struct spa_pod *param)
{
	struct pw_filter *filter = &impl->this;
	struct spa_latency_info info;
	int res;

	if (param == NULL)
		return 0;

	if ((res = spa_latency_parse(param, &info)) < 0)
		return res;

	pw_log_info("stream %p: set %s latency %f-%f %d-%d %"PRIu64"-%"PRIu64, stream,
			info.direction == SPA_DIRECTION_INPUT ? "input" : "output",
			info.min_quantum, info.max_quantum,
			info.min_rate, info.max_rate,
			info.min_ns, info.max_ns);

	if (info.direction == stream->direction)
		return 0;

	if (SPA_FLAG_IS_SET(impl->flags, PW_FILTER_FLAG_CUSTOM_LATENCY)) {
		pw_filter_emit_param_changed(filter, stream->user_data,
				SPA_PARAM_Latency, param);
	} else {
		default_latency(impl, stream, info.direction);
	}
	return 0;
}

static int stream_set_param(struct filter *impl, struct stream *stream,
			       uint32_t id, uint32_t flags,
			       const struct spa_pod *param)
{
	struct pw_filter *filter = &impl->this;
	const struct spa_pod *params[1];
	uint32_t n_params = 0;
	bool emit = true;
	int res;

	params[0] = param;
	n_params = param ? 1 : 0;

	if ((res = update_params(impl, stream, id, params, n_params)) < 0)
		return res;

	switch (id) {
	case SPA_PARAM_Format:
		clear_buffers(stream);
		break;
	case SPA_PARAM_Latency:
		handle_latency(impl, stream, param);
		emit = false;
		break;
	}

	if (emit)
		pw_filter_emit_param_changed(filter, stream->user_data, id, param);

	if (filter->state == PW_FILTER_STATE_ERROR)
		return filter->error_res;

	emit_stream_info(impl, stream, false);
	emit_node_info(impl, false);

	return res;
}

static int impl_port_set_param(void *object,
			       enum spa_direction direction, uint32_t port_id,
			       uint32_t id, uint32_t flags,
			       const struct spa_pod *param)
{
	struct filter *impl = object;
	struct port *port;
	struct stream *stream;
	int res;

	pw_log_debug("%p: port:%d.%d id:%d (%s) param:%p disconnecting:%d", impl,
			direction, port_id, id,
			spa_debug_type_find_name(spa_type_param, id), param,
			impl->disconnecting);

	if (impl->disconnecting && param != NULL)
		return -EIO;

	if ((port = get_port(impl, direction, port_id)) == NULL)
		return -EINVAL;

	stream = port->stream;

	if (param)
		pw_log_pod(SPA_LOG_LEVEL_DEBUG, param);

	if (stream->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough) {
		res = spa_node_port_set_param(stream->convert, direction, port->convert_id,
				id, flags, param);
	} else {
		res = stream_set_param(impl, stream, id, flags, param);
	}
	return res;
}

static int stream_use_buffers(struct filter *impl, struct stream *stream,
		uint32_t flags, struct spa_buffer **buffers, uint32_t n_buffers)
{
	struct pw_filter *filter = &impl->this;
	uint32_t i, j, impl_flags;
	int res, size = 0;

	clear_buffers(stream);

	impl_flags = stream->flags;

	if (n_buffers > MAX_BUFFERS)
		return -ENOSPC;

	for (i = 0; i < n_buffers; i++) {
		int buf_size = 0;
		struct buffer *b = &stream->buffers[i];

		b->flags = 0;
		b->id = i;

		if (SPA_FLAG_IS_SET(impl_flags, PW_FILTER_PORT_FLAG_MAP_BUFFERS)) {
			for (j = 0; j < buffers[i]->n_datas; j++) {
				struct spa_data *d = &buffers[i]->datas[j];
				if (d->data == NULL && SPA_FLAG_IS_SET(d->flags, SPA_DATA_FLAG_MAPPABLE)) {
					int prot = 0;
					if (SPA_FLAG_IS_SET(d->flags, SPA_DATA_FLAG_READABLE))
						prot |= PROT_READ;
					if (SPA_FLAG_IS_SET(d->flags, SPA_DATA_FLAG_WRITABLE))
						prot |= PROT_WRITE;
					if ((res = map_data(impl, d, prot)) < 0)
						return res;
					SPA_FLAG_SET(b->flags, BUFFER_FLAG_MAPPED);
				}
				else if (d->type == SPA_DATA_MemPtr && d->data == NULL) {
					pw_log_error("%p: invalid buffer mem", filter);
					return -EINVAL;
				}
				buf_size += d->maxsize;
				pw_log_debug("%p:  data:%d type:%d flags:%08x size:%d", filter, j,
						d->type, d->flags, d->maxsize);
			}

			if (size > 0 && buf_size != size) {
				pw_log_error("%p: invalid buffer size %d", filter, buf_size);
				return -EINVAL;
			} else
				size = buf_size;
		}
		pw_log_debug("%p: got buffer id:%d datas:%d mapped size %d", filter, i,
				buffers[i]->n_datas, size);
	}
	stream->n_buffers = n_buffers;

	for (i = 0; i < n_buffers; i++) {
		struct buffer *b = &stream->buffers[i];

		b->this.buffer = buffers[i];

		if (stream->direction == SPA_DIRECTION_OUTPUT) {
			pw_log_trace("%p: recycle buffer %d", filter, b->id);
			push_queue(stream, &stream->dequeued, b);
		}

		SPA_FLAG_SET(b->flags, BUFFER_FLAG_ADDED);
		pw_filter_emit_add_buffer(filter, stream->user_data, &b->this);
	}
	return 0;
}

static int impl_port_use_buffers(void *object,
		enum spa_direction direction, uint32_t port_id,
		uint32_t flags,
		struct spa_buffer **buffers, uint32_t n_buffers)
{
	struct filter *impl = object;
	struct stream *stream;
	struct port *port;
	int res;

	pw_log_debug("%p: port:%d.%d buffers:%u disconnecting:%d", impl,
			direction, port_id, n_buffers, impl->disconnecting);

	if (impl->disconnecting && n_buffers > 0)
		return -EIO;

	if ((port = get_port(impl, direction, port_id)) == NULL)
		return -EINVAL;

	stream = port->stream;

	if (stream->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough) {
		res = spa_node_port_use_buffers(stream->convert, direction, port->convert_id,
				flags, buffers, n_buffers);
	} else {
		res = stream_use_buffers(impl, stream, flags, buffers, n_buffers);
	}
	return res;
}

static int impl_port_reuse_buffer(void *object, uint32_t port_id, uint32_t buffer_id)
{
	struct filter *impl = object;
	struct port *port;
	struct stream *stream;
	int res;

	if ((port = get_port(impl, SPA_DIRECTION_OUTPUT, port_id)) == NULL)
		return -EINVAL;
	stream = port->stream;
	if (buffer_id >= stream->n_buffers)
		return -EINVAL;

	pw_log_trace("%p: recycle buffer %d", impl, buffer_id);

	if (stream->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough)
		res = spa_node_port_reuse_buffer(stream->convert, port->convert_id, buffer_id);
	else
		res = push_queue(stream, &stream->dequeued, &stream->buffers[buffer_id]);

	return res;
}

static inline void copy_position(struct filter *impl)
{
	struct spa_io_position *p = impl->this.node->rt.position;

	SPA_SEQ_WRITE(impl->seq);

	if (SPA_LIKELY(p != NULL)) {
		impl->port_info.now = p->clock.nsec;
		impl->port_info.rate = p->clock.rate;
		if (SPA_UNLIKELY(impl->clock_id != p->clock.id ||
		    SPA_FLAG_IS_SET(p->clock.flags, SPA_IO_CLOCK_FLAG_DISCONT))) {
			impl->base_pos = p->clock.position - impl->port_info.ticks;
			impl->clock_id = p->clock.id;
		}
		if (SPA_FLAG_IS_SET(p->clock.flags, SPA_IO_CLOCK_FLAG_NO_RATE)) {
			if (p->clock.rate.num == 0 || p->clock.rate.denom == 0) {
				impl->port_info.ticks = p->clock.nsec;
				impl->port_info.rate.num = 1;
				impl->port_info.rate.denom = SPA_NSEC_PER_SEC;
			} else {
				impl->port_info.ticks = (p->clock.nsec * p->clock.rate.denom) /
					(SPA_NSEC_PER_SEC * p->clock.rate.num);
			}
		} else {
			impl->port_info.ticks = p->clock.position - impl->base_pos;
		}
		impl->port_info.delay = 0;
		impl->quantum = p->clock.duration;
	}
	SPA_SEQ_WRITE(impl->seq);
}

static int
do_call_drained(struct spa_loop *loop,
		bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct filter *impl = user_data;
	struct pw_filter *filter = &impl->this;
	pw_log_trace("%p: drained", filter);
	pw_filter_emit_drained(filter);
	SPA_ATOMIC_DEC(impl->pending_drain);
	return 0;
}

static void call_drained(struct filter *impl)
{
	pw_log_info("%p: drained", impl);
	if (SPA_ATOMIC_INC(impl->pending_drain) == 1) {
		pw_loop_invoke(impl->main_loop,
			do_call_drained, 1, NULL, 0, false, impl);
	} else {
		SPA_ATOMIC_DEC(impl->pending_drain);
	}
}

static inline uint32_t update_requested(struct filter *impl, struct stream *s)
{
	uint32_t index, id;
	struct buffer *buffer;

	if (spa_ringbuffer_get_read_index(&s->dequeued.ring, &index) < 1)
		return 0;

	id = s->dequeued.ids[index & MASK_BUFFERS];
	buffer = &s->buffers[id];
	buffer->this.requested = s->rate_size;

	pw_log_trace_fp("%p: update buffer:%u size:%"PRIu64, s, id, buffer->this.requested);

	return s->have_requested;
}

static int impl_node_process(void *object)
{
	struct filter *impl = object;
	struct stream *s;
	struct buffer *b;
	bool drained = true;
	int res = 0;

	pw_log_trace_fp("%p: do process %p", impl, impl->this.node->rt.position);

	copy_position(impl);

	/** first dequeue and recycle buffers */
	spa_list_for_each(s, &impl->stream_list, link) {
		struct spa_io_buffers *io = s->io;
		struct spa_io_rate_match *r = s->io_rate_match;

		if (SPA_UNLIKELY(io == NULL))
			continue;

		/* always first run convert, do process input and prepare the
		 * next requested size for output */
		if (s->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough)
			spa_node_process(s->convert);

		if (SPA_LIKELY(r != NULL)) {
			s->rate_size = r->size;
			s->have_requested = s->rate_size != 0;
		} else {
			s->rate_size = impl->quantum;
			s->have_requested = 1;
		}

		if (s->direction == SPA_DIRECTION_INPUT) {
			if (SPA_LIKELY(io->status == SPA_STATUS_HAVE_DATA &&
						io->buffer_id < s->n_buffers)) {
				/* push new buffer */
				b = &s->buffers[io->buffer_id];
				pw_log_trace_fp("%p: dequeue buffer %d", impl, b->id);
				push_queue(s, &s->dequeued, b);
				drained = false;
			}
			s->queued_size = s->dequeued.incount;
		} else {
			if (SPA_LIKELY(io->status != SPA_STATUS_HAVE_DATA &&
						io->buffer_id < s->n_buffers)) {
				/* recycle old buffer */
				b = &s->buffers[io->buffer_id];
				pw_log_trace_fp("%p: recycle buffer %d", impl, b->id);
				push_queue(s, &s->dequeued, b);
			}
			update_requested(s->filter, s);
		}
	}

	if (SPA_LIKELY(impl->rt_callbacks.funcs))
		spa_callbacks_call_fast(&impl->rt_callbacks, struct pw_filter_events,
				process, 0, impl->this.node->rt.position);

	/** recycle/push queued buffers */
	spa_list_for_each(s, &impl->stream_list, link) {
		struct spa_io_buffers *io = s->io;

		if (SPA_UNLIKELY(io == NULL))
			continue;

		if (s->direction == SPA_DIRECTION_INPUT) {
			res |= SPA_STATUS_NEED_DATA;
			if (SPA_UNLIKELY(io->status != SPA_STATUS_HAVE_DATA &&
			    io->buffer_id != SPA_ID_INVALID))
				continue;

			/* pop buffer to recycle */
			if ((b = pop_queue(s, &s->queued)) != NULL) {
				pw_log_trace_fp("%p: recycle buffer %d", impl, b->id);
				io->buffer_id = b->id;
			} else {
				io->buffer_id = SPA_ID_INVALID;
			}
			io->status = SPA_STATUS_NEED_DATA;
		} else {
			if (SPA_UNLIKELY(io->status == SPA_STATUS_HAVE_DATA)) {
				res |= SPA_STATUS_HAVE_DATA;
				continue;
			}

			if ((b = pop_queue(s, &s->queued)) != NULL) {
				pw_log_trace_fp("%p: pop %d %p", impl, b->id, io);
				io->buffer_id = b->id;
				io->status = SPA_STATUS_HAVE_DATA;
				res |= SPA_STATUS_HAVE_DATA;
				drained = false;
			} else {
				io->buffer_id = SPA_ID_INVALID;
				io->status = SPA_STATUS_NEED_DATA;
				res |= SPA_STATUS_NEED_DATA;
			}
			s->queued_size = s->queued.outcount;
			if (io->status == SPA_STATUS_HAVE_DATA &&
			    s->convert_mode != SPA_PARAM_PORT_CONFIG_MODE_passthrough)
				spa_node_process(s->convert);
		}
	}
	impl->drained = drained;
	if (SPA_UNLIKELY(drained && impl->draining))
		call_drained(impl);

	return res;
}

static const struct spa_node_methods impl_node = {
	SPA_VERSION_NODE_METHODS,
	.add_listener = impl_add_listener,
	.set_callbacks = impl_set_callbacks,
	.enum_params = impl_enum_params,
	.set_param = impl_set_param,
	.set_io = impl_set_io,
	.send_command = impl_send_command,
	.port_set_io = impl_port_set_io,
	.port_enum_params = impl_port_enum_params,
	.port_set_param = impl_port_set_param,
	.port_use_buffers = impl_port_use_buffers,
	.port_reuse_buffer = impl_port_reuse_buffer,
	.process = impl_node_process,
};

static struct stream *alloc_stream(struct filter *filter,
		enum spa_direction direction, uint32_t user_data_size)
{
	struct stream *s;

	s = calloc(1, sizeof(struct stream) + user_data_size);
	s->filter = filter;
	s->direction = direction;
	s->latency[SPA_DIRECTION_INPUT] = SPA_LATENCY_INFO(SPA_DIRECTION_INPUT);
	s->latency[SPA_DIRECTION_OUTPUT] = SPA_LATENCY_INFO(SPA_DIRECTION_OUTPUT);
	s->id = pw_map_insert_new(&filter->streams, s);

	spa_list_init(&s->port_list);
	spa_list_init(&s->param_list);
	spa_ringbuffer_init(&s->dequeued.ring);
	spa_ringbuffer_init(&s->queued.ring);

	spa_list_append(&filter->stream_list, &s->link);
	filter->n_streams++;

	return s;
}

static inline void free_stream(struct filter *filter, struct stream *stream)
{
	struct port *p;

	spa_list_remove(&stream->link);
	filter->n_streams--;

	spa_list_consume(p, &stream->port_list, link)
		free_port(filter, p);

	clear_buffers(stream);
	clear_params(filter, stream, SPA_ID_INVALID, PARAM_FLAG_USER | PARAM_FLAG_CONVERT);

	free(stream->alloc_buffers);

	if (stream->hnd_convert != NULL)
		pw_unload_spa_handle(stream->hnd_convert);

	pw_map_remove(&filter->streams, stream->id);

	pw_properties_free(stream->props);
	free(stream);
}

static void proxy_removed(void *_data)
{
	struct pw_filter *filter = _data;
	pw_log_debug("%p: removed", filter);
	spa_hook_remove(&filter->proxy_listener);
	filter->node_id = SPA_ID_INVALID;
	filter_set_state(filter, PW_FILTER_STATE_UNCONNECTED, 0, NULL);
}

static void proxy_destroy(void *_data)
{
	struct pw_filter *filter = _data;
	pw_log_debug("%p: destroy", filter);
	proxy_removed(_data);
}

static void proxy_error(void *_data, int seq, int res, const char *message)
{
	struct pw_filter *filter = _data;
	int old_errno = errno;
	/* we just emit the state change here to inform the application.
	 * If this is supposed to be a permanent error, the app should
	 * do a pw_filter_set_error() */
	errno = -res;
	pw_filter_emit_state_changed(filter, filter->state,
			PW_FILTER_STATE_ERROR, message);
	errno = old_errno;
}

static void proxy_bound_props(void *_data, uint32_t global_id, const struct spa_dict *props)
{
	struct pw_filter *filter = _data;
	filter->node_id = global_id;
	if (props)
		pw_properties_update(filter->properties, props);
	filter_set_state(filter, PW_FILTER_STATE_PAUSED, 0, NULL);
}

static const struct pw_proxy_events proxy_events = {
	PW_VERSION_PROXY_EVENTS,
	.removed = proxy_removed,
	.destroy = proxy_destroy,
	.error = proxy_error,
	.bound_props = proxy_bound_props,
};

static void on_core_error(void *_data, uint32_t id, int seq, int res, const char *message)
{
	struct pw_filter *filter = _data;

	pw_log_debug("%p: error id:%u seq:%d res:%d (%s): %s", filter,
			id, seq, res, spa_strerror(res), message);

	if (id == PW_ID_CORE && res == -EPIPE) {
		filter_set_state(filter, PW_FILTER_STATE_UNCONNECTED, res, message);
	}
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = on_core_error,
};

struct match {
	struct pw_filter *filter;
	int count;
};
#define MATCH_INIT(f) ((struct match){ .filter = (f) })

static int execute_match(void *data, const char *location, const char *action,
		const char *val, size_t len)
{
	struct match *match = data;
	struct pw_filter *this = match->filter;
	if (spa_streq(action, "update-props"))
		match->count += pw_properties_update_string(this->properties, val, len);
	return 1;
}

static struct filter *
filter_new(struct pw_context *context, const char *name,
		struct pw_properties *props, const struct pw_properties *extra)
{
	struct filter *impl;
	struct pw_filter *this;
	const char *str;
	const struct spa_support *support;
	uint32_t n_support;
	struct spa_cpu *cpu;
	int res;

	ensure_loop(context->main_loop, return NULL);

	impl = calloc(1, sizeof(struct filter));
	if (impl == NULL) {
		res = -errno;
		goto error_cleanup;
	}

	impl->main_loop = pw_context_get_main_loop(context);
	impl->quantum_limit = context->settings.clock_quantum_limit;

	this = &impl->this;
	pw_log_debug("%p: new", impl);

	support = pw_context_get_support(context, &n_support);
	cpu = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_CPU);
	if (cpu != NULL)
		impl->max_align = spa_cpu_get_max_align(cpu);

	if (props == NULL) {
		props = pw_properties_new(PW_KEY_MEDIA_NAME, name, NULL);
	} else if (pw_properties_get(props, PW_KEY_MEDIA_NAME) == NULL) {
		pw_properties_set(props, PW_KEY_MEDIA_NAME, name);
	}
	if (props == NULL) {
		res = -errno;
		goto error_properties;
	}
	spa_hook_list_init(&impl->hooks);
	this->properties = props;

	impl->change_mask_all =
		SPA_NODE_CHANGE_MASK_FLAGS |
		SPA_NODE_CHANGE_MASK_PROPS |
		SPA_NODE_CHANGE_MASK_PARAMS;
	impl->info = SPA_NODE_INFO_INIT();
	impl->info.max_input_ports = UINT32_MAX;
	impl->info.max_output_ports = UINT32_MAX;
	impl->info.flags = SPA_NODE_FLAG_RT;
	impl->info.props = &this->properties->dict;
	impl->params[NODE_PropInfo] = SPA_PARAM_INFO(SPA_PARAM_PropInfo, 0);
	impl->params[NODE_Props] = SPA_PARAM_INFO(SPA_PARAM_Props, SPA_PARAM_INFO_WRITE);
	impl->params[NODE_ProcessLatency] = SPA_PARAM_INFO(SPA_PARAM_ProcessLatency, 0);
	impl->params[NODE_EnumPortConfig] = SPA_PARAM_INFO(SPA_PARAM_EnumPortConfig, 0);
	impl->params[NODE_PortConfig] = SPA_PARAM_INFO(SPA_PARAM_PortConfig, SPA_PARAM_INFO_WRITE);
	impl->params[NODE_Tag] = SPA_PARAM_INFO(SPA_PARAM_Tag, SPA_PARAM_INFO_READ);
	impl->info.params = impl->params;
	impl->info.n_params = N_NODE_PARAMS;
	impl->info.change_mask = impl->change_mask_all;

	if ((str = pw_properties_get(props, PW_KEY_NODE_NAME)) == NULL) {
		if (extra) {
			str = pw_properties_get(extra, PW_KEY_APP_NAME);
			if (str == NULL)
				str = pw_properties_get(extra, PW_KEY_APP_PROCESS_BINARY);
		}
		if (str == NULL)
			str = name;
		pw_properties_set(props, PW_KEY_NODE_NAME, str);
	}

	if ((pw_properties_get(props, PW_KEY_NODE_WANT_DRIVER) == NULL))
		pw_properties_set(props, PW_KEY_NODE_WANT_DRIVER, "true");

	pw_context_conf_update_props(context, "filter.properties", props);

	this->name = name ? strdup(name) : NULL;
	this->node_id = SPA_ID_INVALID;

	spa_list_init(&impl->param_list);
	spa_list_init(&impl->stream_list);
	pw_map_init(&impl->streams, 32, 32);
	pw_map_init(&impl->ports[SPA_DIRECTION_INPUT], 32, 32);
	pw_map_init(&impl->ports[SPA_DIRECTION_OUTPUT], 32, 32);

	spa_hook_list_init(&this->listener_list);
	spa_list_init(&this->controls);

	this->state = PW_FILTER_STATE_UNCONNECTED;

	impl->context = context;
	impl->allow_mlock = context->settings.mem_allow_mlock;
	impl->warn_mlock = context->settings.mem_warn_mlock;

	return impl;

error_properties:
	free(impl);
error_cleanup:
	pw_properties_free(props);
	errno = -res;
	return NULL;
}

SPA_EXPORT
struct pw_filter * pw_filter_new(struct pw_core *core, const char *name,
	      struct pw_properties *props)
{
	struct filter *impl;
	struct pw_filter *this;
	struct pw_context *context = core->context;

	impl = filter_new(context, name, props, core->properties);
	if (impl == NULL)
		return NULL;

	this = &impl->this;
	this->core = core;
	spa_list_append(&this->core->filter_list, &this->link);
	pw_core_add_listener(core,
			&this->core_listener, &core_events, this);

	return this;
}

SPA_EXPORT
struct pw_filter *
pw_filter_new_simple(struct pw_loop *loop,
		     const char *name,
		     struct pw_properties *props,
		     const struct pw_filter_events *events,
		     void *data)
{
	struct pw_filter *this;
	struct filter *impl;
	struct pw_context *context;
	int res;

	if (props == NULL)
		props = pw_properties_new(NULL, NULL);
	if (props == NULL)
		return NULL;

	context = pw_context_new(loop, pw_properties_copy(props), 0);
	if (context == NULL) {
		res = -errno;
		goto error_cleanup;
	}

	impl = filter_new(context, name, props, props);
	if (impl == NULL) {
		props = NULL;
		res = -errno;
		goto error_cleanup;
	}

	this = &impl->this;

	impl->data.context = context;
	pw_filter_add_listener(this, &impl->data.filter_listener, events, data);

	return this;

error_cleanup:
	if (context)
		pw_context_destroy(context);
	pw_properties_free(props);
	errno = -res;
	return NULL;
}

SPA_EXPORT
const char *pw_filter_state_as_string(enum pw_filter_state state)
{
	switch (state) {
	case PW_FILTER_STATE_ERROR:
		return "error";
	case PW_FILTER_STATE_UNCONNECTED:
		return "unconnected";
	case PW_FILTER_STATE_CONNECTING:
		return "connecting";
	case PW_FILTER_STATE_PAUSED:
		return "paused";
	case PW_FILTER_STATE_STREAMING:
		return "streaming";
	}
	return "invalid-state";
}

static int filter_disconnect(struct filter *impl)
{
	struct pw_filter *filter = &impl->this;
	pw_log_debug("%p: disconnect", impl);

	if (impl->disconnecting)
		return -EBUSY;

	impl->disconnecting = true;
	if (filter->node)
		pw_impl_node_set_active(filter->node, false);

	if (filter->proxy) {
		pw_proxy_destroy(filter->proxy);
		filter->proxy = NULL;
	}

	if (filter->node)
		pw_impl_node_destroy(filter->node);

	if (impl->disconnect_core) {
		impl->disconnect_core = false;
		spa_hook_remove(&filter->core_listener);
		spa_list_remove(&filter->link);
		pw_core_disconnect(filter->core);
		filter->core = NULL;
	}
	return 0;
}

static void filter_free(struct pw_filter *filter)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);

	pw_log_debug("%p: free", filter);
	clear_params(impl, NULL, SPA_ID_INVALID, PARAM_FLAG_USER|PARAM_FLAG_CONVERT);

	free(filter->error);

	pw_properties_free(filter->properties);

	pw_map_clear(&impl->ports[SPA_DIRECTION_INPUT]);
	pw_map_clear(&impl->ports[SPA_DIRECTION_OUTPUT]);

	free(filter->name);

	if (impl->data.context)
		pw_context_destroy(impl->data.context);

	free(impl);
}

SPA_EXPORT
void pw_filter_destroy(struct pw_filter *filter)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	struct stream *s;

	ensure_loop(impl->main_loop, return);

	pw_log_debug("%p: destroy", filter);

	pw_filter_emit_destroy(filter);

	if (!impl->disconnecting)
		filter_disconnect(impl);

	spa_list_consume(s, &impl->stream_list, link)
		free_stream(impl, s);

	if (filter->core) {
		spa_hook_remove(&filter->core_listener);
		spa_list_remove(&filter->link);
	}
	spa_hook_list_clean(&impl->hooks);
	spa_hook_list_clean(&filter->listener_list);

	pw_map_clear(&impl->streams);
	pw_map_clear(&impl->ports[SPA_DIRECTION_INPUT]);
	pw_map_clear(&impl->ports[SPA_DIRECTION_OUTPUT]);

	filter_free(filter);
}

static int
do_remove_callbacks(struct spa_loop *loop,
		bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct filter *impl = user_data;
	spa_zero(impl->rt_callbacks);
	return 0;
}

static void hook_removed(struct spa_hook *hook)
{
	struct filter *impl = hook->priv;
	if (impl->data_loop)
		pw_loop_locked(impl->data_loop, do_remove_callbacks, 1, NULL, 0, impl);
	else
		spa_zero(impl->rt_callbacks);
	hook->priv = NULL;
	hook->removed = NULL;
}

SPA_EXPORT
void pw_filter_add_listener(struct pw_filter *filter,
			    struct spa_hook *listener,
			    const struct pw_filter_events *events,
			    void *data)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);

	ensure_loop(impl->main_loop);

	spa_hook_list_append(&filter->listener_list, listener, events, data);
	if (events->process && impl->rt_callbacks.funcs == NULL) {
		impl->rt_callbacks = SPA_CALLBACKS_INIT(events, data);
		listener->removed = hook_removed;
		listener->priv = impl;
	}
}

SPA_EXPORT
enum pw_filter_state pw_filter_get_state(struct pw_filter *filter, const char **error)
{
	if (error)
		*error = filter->error;
	if (filter->state == PW_FILTER_STATE_ERROR)
		errno = -filter->error_res;
	return filter->state;
}

SPA_EXPORT
struct pw_core *pw_filter_get_core(struct pw_filter *filter)
{
	return filter->core;
}

SPA_EXPORT
const char *pw_filter_get_name(struct pw_filter *filter)
{
	return filter->name;
}

SPA_EXPORT
const struct pw_properties *pw_filter_get_properties(struct pw_filter *filter, void *port_data)
{
	struct stream *stream = SPA_CONTAINER_OF(port_data, struct stream, user_data);

	if (port_data) {
		return stream->props;
	} else {
		return filter->properties;
	}
	return NULL;
}

static int update_stream_properties(struct pw_filter *filter, struct stream *stream)
{
	char name[1024];
	spa_autofree char *value = NULL;
	spa_autoptr(FILE) f = NULL;
	size_t size = 0;

	spa_scnprintf(name, sizeof(name), "stream.props.%d", stream->id);

	if ((f = open_memstream(&value, &size)) == NULL)
		return -errno;

	pw_properties_serialize_dict(f, &stream->props->dict,
			PW_PROPERTIES_FLAG_ENCLOSE | PW_PROPERTIES_FLAG_SIMPLE);

	if (fflush(f) != 0)
		return -errno;

	return pw_filter_update_properties(filter, NULL,
			&SPA_DICT_ITEMS(
				SPA_DICT_ITEM(name, value)));
}

SPA_EXPORT
int pw_filter_update_properties(struct pw_filter *filter, void *port_data, const struct spa_dict *dict)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	int changed = 0;

	ensure_loop(impl->main_loop, return -EIO);

	if (port_data) {
		struct stream *stream = SPA_CONTAINER_OF(port_data, struct stream, user_data);

		changed = pw_properties_update(stream->props, dict);
		stream->info.props = &stream->props->dict;
		if (changed > 0) {
			stream->info.change_mask |= SPA_PORT_CHANGE_MASK_PROPS;
			emit_stream_info(impl, stream, false);

			update_stream_properties(filter, stream);
		}
	} else {
		struct match match;

		changed = pw_properties_update(filter->properties, dict);

		if (changed > 0) {
			match = MATCH_INIT(filter);
			pw_context_conf_section_match_rules(impl->context, "filter.rules",
				&filter->properties->dict, execute_match, &match);
		}
		impl->info.props = &filter->properties->dict;
		if (changed > 0 || match.count > 0) {
			impl->info.change_mask |= SPA_NODE_CHANGE_MASK_PROPS;
			emit_node_info(impl, false);
		}
	}
	return changed;
}

static void node_event_destroy(void *data)
{
	struct pw_filter *filter = data;
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	spa_hook_remove(&filter->node_listener);
	filter->node = NULL;
	impl->data_loop = NULL;
}

static const struct pw_impl_node_events node_events = {
	PW_VERSION_IMPL_NODE_EVENTS,
	.destroy = node_event_destroy,
};

SPA_EXPORT int
pw_filter_connect(struct pw_filter *filter,
		  enum pw_filter_flags flags,
		  const struct spa_pod **params,
		  uint32_t n_params)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	struct pw_properties *props = NULL;
	const char *str;
	struct match match;
	int res;
	uint32_t i;

	ensure_loop(impl->main_loop, return -EIO);

	if (filter->proxy != NULL || filter->state != PW_FILTER_STATE_UNCONNECTED)
		return -EBUSY;

	pw_log_debug("%p: connect", filter);
	impl->flags = flags;

	impl->warn_mlock = pw_properties_get_bool(filter->properties, "mem.warn-mlock", impl->warn_mlock);

	impl->impl_node.iface = SPA_INTERFACE_INIT(
			SPA_TYPE_INTERFACE_Node,
			SPA_VERSION_NODE,
			&impl_node, impl);

	if (SPA_FLAG_IS_SET(flags, PW_FILTER_FLAG_ASYNC))
		impl->info.flags |= SPA_NODE_FLAG_ASYNC;

	for (i = 0; i < n_params; i++)
		add_param(impl, NULL, SPA_ID_INVALID, PARAM_FLAG_USER, params[i]);

	impl->disconnecting = false;
	impl->draining = false;
	filter_set_state(filter, PW_FILTER_STATE_CONNECTING, 0, NULL);

	if (!SPA_FLAG_IS_SET(flags, PW_FILTER_FLAG_RT_PROCESS)) {
		if (pw_properties_get(filter->properties, PW_KEY_NODE_LOOP_CLASS) == NULL)
			pw_properties_set(filter->properties, PW_KEY_NODE_LOOP_CLASS, "main");
		pw_properties_set(filter->properties, PW_KEY_NODE_ASYNC, "true");
	}
	if (flags & PW_FILTER_FLAG_DRIVER)
		pw_properties_set(filter->properties, PW_KEY_NODE_DRIVER, "true");
	if (flags & PW_FILTER_FLAG_TRIGGER) {
		pw_properties_set(filter->properties, PW_KEY_NODE_TRIGGER, "true");
		impl->trigger = true;
	}

	match = MATCH_INIT(filter);
	pw_context_conf_section_match_rules(impl->context, "filter.rules",
		&filter->properties->dict, execute_match, &match);

	if ((str = getenv("PIPEWIRE_PROPS")) != NULL)
		pw_properties_update_string(filter->properties, str, strlen(str));
	if ((str = getenv("PIPEWIRE_QUANTUM")) != NULL) {
		struct spa_fraction q;
		if (sscanf(str, "%u/%u", &q.num, &q.denom) == 2 && q.denom != 0) {
			pw_properties_setf(filter->properties, PW_KEY_NODE_FORCE_RATE,
					"%u", q.denom);
			pw_properties_setf(filter->properties, PW_KEY_NODE_FORCE_QUANTUM,
					"%u", q.num);
		}
	}
	if ((str = getenv("PIPEWIRE_LATENCY")) != NULL)
		pw_properties_set(filter->properties, PW_KEY_NODE_LATENCY, str);
	if ((str = getenv("PIPEWIRE_RATE")) != NULL)
		pw_properties_set(filter->properties, PW_KEY_NODE_RATE, str);

	if (filter->core == NULL) {
		filter->core = pw_context_connect(impl->context,
				pw_properties_copy(filter->properties), 0);
		if (filter->core == NULL) {
			res = -errno;
			goto error_connect;
		}
		spa_list_append(&filter->core->filter_list, &filter->link);
		pw_core_add_listener(filter->core,
				&filter->core_listener, &core_events, filter);
		impl->disconnect_core = true;
	}

	pw_log_debug("%p: creating node", filter);
	props = pw_properties_copy(filter->properties);
	if (props == NULL) {
		res = -errno;
		goto error_node;
	}

	filter->node = pw_context_create_node(impl->context, props, 0);
	props = NULL;
	if (filter->node == NULL) {
		res = -errno;
		goto error_node;
	}
	pw_impl_node_set_implementation(filter->node, &impl->impl_node);

	impl->data_loop = filter->node->data_loop;

	pw_log_debug("%p: export node %p", filter, filter->node);

	filter->proxy = pw_core_export(filter->core,
			PW_TYPE_INTERFACE_Node, NULL, filter->node, 0);
	if (filter->proxy == NULL) {
		res = -errno;
		goto error_proxy;
	}

	pw_proxy_add_listener(filter->proxy, &filter->proxy_listener, &proxy_events, filter);

	pw_impl_node_add_listener(filter->node, &filter->node_listener, &node_events, filter);

	pw_impl_node_set_active(filter->node,
			!SPA_FLAG_IS_SET(impl->flags, PW_FILTER_FLAG_INACTIVE));

	return 0;

error_connect:
	pw_log_error("%p: can't connect: %s", filter, spa_strerror(res));
	goto exit_cleanup;
error_node:
	pw_log_error("%p: can't make node: %s", filter, spa_strerror(res));
	goto exit_cleanup;
error_proxy:
	pw_log_error("%p: can't make proxy: %s", filter, spa_strerror(res));
	goto exit_cleanup;
exit_cleanup:
	pw_properties_free(props);
	return res;
}

SPA_EXPORT
uint32_t pw_filter_get_node_id(struct pw_filter *filter)
{
	return filter->node_id;
}

SPA_EXPORT
int pw_filter_disconnect(struct pw_filter *filter)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	ensure_loop(impl->main_loop, return -EIO);
	return filter_disconnect(impl);
}

static int link_io(struct filter *impl, struct stream *s)
{
	int res;

	spa_zero(s->conv_rate_match);
	s->conv_rate_match.rate = 1.0;

	if ((res = stream_set_io(impl, s, SPA_IO_RateMatch,
			&s->conv_rate_match, sizeof(s->conv_rate_match))) < 0) {
		pw_log_debug("%p: set RateMatch on stream disabled %d %s", s,
			res, spa_strerror(res));
	}
	else if ((res = spa_node_port_set_io(s->convert,
					SPA_DIRECTION_REVERSE(s->direction), 0,
					SPA_IO_RateMatch,
					&s->conv_rate_match, sizeof(s->conv_rate_match))) < 0) {
		pw_log_warn("%p: set RateMatch on convert failed %d %s", s,
				res, spa_strerror(res));
	}

	s->conv_buffers = SPA_IO_BUFFERS_INIT;

	if ((res = stream_set_io(impl, s, SPA_IO_Buffers,
					&s->conv_buffers, sizeof(s->conv_buffers))) < 0) {
		pw_log_debug("%p: set Buffers on stream disabled %d %s", s,
				res, spa_strerror(res));
	}
	else if ((res = spa_node_port_set_io(s->convert,
					SPA_DIRECTION_REVERSE(s->direction), 0,
					SPA_IO_Buffers,
					&s->conv_buffers, sizeof(s->conv_buffers))) < 0) {
		pw_log_warn("%p: set Buffers on convert failed %d %s", s,
				res, spa_strerror(res));
	}
	return 0;
}

static void add_stream_params(struct filter *impl, struct stream *stream)
{
	uint8_t buffer[4096];
	struct spa_pod_builder b;

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	add_param(impl, stream, SPA_PARAM_IO, PARAM_FLAG_USER | PARAM_FLAG_LOCKED,
		spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_ParamIO, SPA_PARAM_IO,
			SPA_PARAM_IO_id,   SPA_POD_Id(SPA_IO_Buffers),
			SPA_PARAM_IO_size, SPA_POD_Int(sizeof(struct spa_io_buffers))));
}

static void add_audio_dsp_stream_params(struct filter *impl, struct stream *stream)
{
	uint8_t buffer[4096];
	struct spa_pod_builder b;

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	add_param(impl, stream, SPA_PARAM_EnumFormat, PARAM_FLAG_USER | PARAM_FLAG_LOCKED,
		spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
			SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_audio),
			SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_dsp),
			SPA_FORMAT_AUDIO_format,   SPA_POD_Id(SPA_AUDIO_FORMAT_DSP_F32)));

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	add_param(impl, stream, SPA_PARAM_Buffers, PARAM_FLAG_USER,
		spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(1, 1, MAX_BUFFERS),
			SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
			SPA_PARAM_BUFFERS_size,    SPA_POD_CHOICE_STEP_Int(
								impl->quantum_limit * sizeof(float),
								sizeof(float),
								impl->quantum_limit * sizeof(float),
								sizeof(float)),
			SPA_PARAM_BUFFERS_stride,  SPA_POD_Int(4)));
}

static void add_video_dsp_stream_params(struct filter *impl, struct stream *stream)
{
	uint8_t buffer[4096];
	struct spa_pod_builder b;

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	add_param(impl, stream, SPA_PARAM_EnumFormat, PARAM_FLAG_USER | PARAM_FLAG_LOCKED,
		spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
			SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_video),
			SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_dsp),
			SPA_FORMAT_VIDEO_format,   SPA_POD_Id(SPA_VIDEO_FORMAT_DSP_F32)));
}

static void add_control_dsp_stream_params(struct filter *impl, struct stream *stream, uint32_t types)
{
	uint8_t buffer[4096];
	struct spa_pod_builder b;
	struct spa_pod_frame f[1];

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	spa_pod_builder_push_object(&b, &f[0],
		SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
	spa_pod_builder_add(&b,
		SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_application),
		SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_control),
		0);
#if 0
	if (types != 0) {
		spa_pod_builder_add(&b,
			SPA_FORMAT_CONTROL_types, SPA_POD_CHOICE_FLAGS_Int(types),
			0);
	}
#endif
	add_param(impl, stream, SPA_PARAM_EnumFormat, PARAM_FLAG_USER | PARAM_FLAG_LOCKED,
			spa_pod_builder_pop(&b, &f[0]));
}

static void copy_convert_params(struct filter *impl, struct stream *s, uint32_t id)
{
	spa_auto(spa_pod_dynamic_builder) b = { 0 };
	struct spa_pod_builder_state bstate;
	uint8_t buffer[2048];
	uint32_t state = 0;

	spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 2048);
	spa_pod_builder_get_state(&b.b, &bstate);

	while (true) {
		int res;
		struct spa_pod *param = NULL;

		spa_pod_builder_reset(&b.b, &bstate);
		res = node_enum_params_sync(s, id, &state, NULL, &param, &b.b);
		if (res != 1) {
			if (res < 0)
				pw_log_error("  error: %s", spa_strerror(res));
			break;
		}
		add_param(impl, s, id, PARAM_FLAG_CONVERT, param);
	}
}

static void convert_event(void *data, const struct spa_node_info *info)
{
	struct stream *s = data;
	struct filter *impl = s->filter;
	uint32_t i;

	pw_log_debug("%p: %p: %"PRIx64, impl, s, info->change_mask);

	if (info->change_mask & SPA_NODE_CHANGE_MASK_FLAGS) {
		s->convert_flags = info->flags;
		recalc_flags(impl, SPA_NODE_FLAG_NEED_CONFIGURE);
	}
	if (info->change_mask & SPA_NODE_CHANGE_MASK_PROPS) {
		if (info->props)
			pw_properties_update(s->props, info->props);
	}
	if (info->change_mask & SPA_NODE_CHANGE_MASK_PARAMS) {
		for (i = 0; i < info->n_params; i++) {
			uint32_t idx;

			switch (info->params[i].id) {
			case SPA_PARAM_EnumPortConfig:
				idx = NODE_EnumPortConfig;
				break;
			case SPA_PARAM_PortConfig:
				idx = NODE_PortConfig;
				break;
			case SPA_PARAM_PropInfo:
				idx = NODE_PropInfo;
				break;
			case SPA_PARAM_Props:
				idx = NODE_Props;
				break;
			default:
				continue;
			}
			if (!impl->add_listener &&
			    s->convert_params_flags[idx] == info->params[i].flags)
				continue;

			impl->info.change_mask |= SPA_NODE_CHANGE_MASK_PARAMS;
			s->convert_params_flags[idx] = info->params[i].flags;
			impl->params[idx].flags =
				(impl->params[idx].flags & SPA_PARAM_INFO_SERIAL) |
				(info->params[i].flags & SPA_PARAM_INFO_READWRITE);

			if (impl->add_listener)
				continue;

			switch (info->params[i].id) {
			case SPA_PARAM_PropInfo:
			case SPA_PARAM_Props:
				clear_params(impl, s, info->params[i].id, PARAM_FLAG_CONVERT);
				if (info->params[i].flags & SPA_PARAM_INFO_READ)
					copy_convert_params(impl, s, info->params[i].id);
				break;
			}

			impl->params[idx].user++;
			pw_log_debug("param %d changed", info->params[i].id);
		}
	}
	emit_node_info(impl, false);
}

static int recalc_stream_latency(struct filter *impl, struct stream *s,
		enum spa_direction direction, uint32_t port_id)
{
	struct spa_pod_builder b = { 0 };
	uint8_t buffer[1024];
	struct spa_pod *param;
	uint32_t index = 0;
	struct spa_latency_info latency;
	int res;

	pw_log_debug("%p: %d:%d", s, direction, port_id);

	while (true) {
		spa_pod_builder_init(&b, buffer, sizeof(buffer));
		res = node_port_enum_params_sync(s, direction, port_id, SPA_PARAM_Latency,
						&index, NULL, &param, &b);
		if (res != 1) {
			param = NULL;
			break;
		}
		if ((res = spa_latency_parse(param, &latency)) < 0)
			return res;
		if (latency.direction == direction)
			break;
	}
	return stream_set_param(impl, s, SPA_PARAM_Latency, 0, param);
}

static int recalc_stream_tag(struct filter *impl, struct stream *s,
		enum spa_direction direction, uint32_t port_id)
{
	spa_auto(spa_pod_dynamic_builder) b = { 0 };
	struct spa_pod_builder_state state;
	uint8_t buffer[2048];
	struct spa_pod *param;
	uint32_t index = 0;
	struct spa_tag_info info;
	int res;

	pw_log_info("%p: %d:%d", s, direction, port_id);

	spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 2048);
	spa_pod_builder_get_state(&b.b, &state);

	while (true) {
		void *tag_state = NULL;
		spa_pod_builder_reset(&b.b, &state);
		res = node_port_enum_params_sync(s, direction, port_id, SPA_PARAM_Tag,
						&index, NULL, &param, &b.b);
		if (res != 1) {
			param = NULL;
			break;
		}
		if ((res = spa_tag_parse(param, &info, &tag_state)) < 0)
			return res;
		if (info.direction == direction)
			break;
	}
	return stream_set_param(impl, s, SPA_PARAM_Tag, 0, param);
}

static void convert_port_info(struct filter *impl, struct stream *s,
		enum spa_direction direction, uint32_t port_id,
		const struct spa_port_info *info)
{
	uint32_t i;
	int res;

	if (info == NULL)
		return;

	pw_log_debug("%p: convert port info %s %p %08"PRIx64, s,
			s->direction == SPA_DIRECTION_INPUT ?
				"Input" : "Output", info, info->change_mask);

	s->convert_port_flags = info->flags;

	if (info->change_mask & SPA_PORT_CHANGE_MASK_PARAMS) {
		for (i = 0; i < info->n_params; i++) {
			uint32_t idx;

			switch (info->params[i].id) {
			case SPA_PARAM_Latency:
				idx = PORT_Latency;
				break;
			case SPA_PARAM_Tag:
				idx = PORT_Tag;
				break;
			case SPA_PARAM_EnumFormat:
				idx = PORT_EnumFormat;
				break;
			default:
				continue;
			}
			pw_log_debug("%p %d %d %08x %08x", info, i, info->params[i].id,
					info->params[i].flags, s->convert_port_params_flags[idx]);

			if (!impl->add_listener &&
			    s->convert_port_params_flags[idx] == info->params[i].flags)
				continue;

			s->convert_port_params_flags[idx] = info->params[i].flags;

			if (impl->add_listener)
				continue;

			switch (idx) {
			case PORT_Latency:
				s->in_recalc++;
				res = recalc_stream_latency(impl, s, direction, port_id);
				s->in_recalc--;
				pw_log_debug("%p: latency: %d (%s)", s, res, spa_strerror(res));
				break;
			case PORT_Tag:
				s->in_recalc++;
				res = recalc_stream_tag(impl, s, direction, port_id);
				s->in_recalc--;
				pw_log_debug("%p: tag: %d (%s)", s, res, spa_strerror(res));
				break;
			case PORT_EnumFormat:
				pw_log_info("%p: new EnumFormat from converter", s);
				/* we will renegotiate when restarting */
				s->recheck_format = true;
				break;
			}
			pw_log_debug("%p: param %d changed", s, info->params[i].id);
		}
	}
}

static void convert_port_event(void *data, enum spa_direction direction, uint32_t port,
		const struct spa_port_info *info)
{
	struct stream *s = data;
	struct filter *impl = s->filter;
	struct port *p;

	if (direction != s->direction && port == 0) {
		convert_port_info(impl, s, direction, port, info);
		return;
	}

	p = get_convert_port(impl, s, direction, port);

	if (info) {
		if (p == NULL)
			p = alloc_port(impl, s, direction, port);
		if (p != NULL)
			spa_node_emit_port_info(&impl->hooks, p->direction, p->id, info);
	} else {
		if (p != NULL)
			free_port(impl, p);
	}
}

static void convert_result(void *data, int seq, int res, uint32_t type, const void *result)
{
	struct stream *s = data;
	struct filter *impl = s->filter;
	if (s->in_enum_sync)
		return;
	spa_node_emit_result(&impl->hooks, seq, res, type, result);
}

static const struct spa_node_events convert_events = {
	.version = SPA_VERSION_NODE_EVENTS,
	.info = convert_event,
	.port_info = convert_port_event,
	.result = convert_result,
};

static int find_format(struct filter *impl,
		const struct spa_pod **params, uint32_t n_params,
		uint32_t *media_type, uint32_t *media_subtype)
{
	int res = -ENOENT;
	uint32_t i;

	for (i = 0; i < n_params; i++) {
		if ((res = spa_format_parse(params[i], media_type, media_subtype)) < 0)
			continue;

		pw_log_info("%p: %s/%s", impl,
			spa_debug_type_find_name(spa_type_media_type, *media_type),
			spa_debug_type_find_name(spa_type_media_subtype, *media_subtype));
		break;
	}
	if (res < 0)
		pw_log_warn("%p: can't get format: %s", impl, spa_strerror(res));
	return res;
}

SPA_EXPORT
void *pw_filter_add_port(struct pw_filter *filter,
		enum pw_direction direction,
		enum pw_filter_port_flags flags,
		size_t port_data_size,
		struct pw_properties *props,
		const struct spa_pod **params, uint32_t n_params)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	struct stream *s;
	const char *str, *factory_name = NULL, *class = NULL;
	int res;

	ensure_loop(impl->main_loop, return NULL);

	if (props == NULL)
		props = pw_properties_new(NULL, NULL);
	if (props == NULL)
		return NULL;

	if ((s = alloc_stream(impl, direction, port_data_size)) == NULL)
		goto error_cleanup;

	if (pw_properties_get(props, PW_KEY_PORT_GROUP) == NULL)
		pw_properties_setf(props, PW_KEY_PORT_GROUP, "%u", s->id);

	if (SPA_FLAG_IS_SET(flags, PW_FILTER_PORT_FLAG_AUTOCONNECT))
		if (pw_properties_get(props, PW_KEY_STREAM_AUTOCONNECT) == NULL)
			pw_properties_set(props, PW_KEY_STREAM_AUTOCONNECT, "true");
	if (SPA_FLAG_IS_SET(flags, PW_FILTER_PORT_FLAG_DONT_REMIX))
		if (pw_properties_get(props, PW_KEY_STREAM_DONT_REMIX) == NULL)
			pw_properties_set(props, PW_KEY_STREAM_DONT_REMIX, "true");
	if (SPA_FLAG_IS_SET(flags, PW_FILTER_PORT_FLAG_DONT_RECONNECT))
		if (pw_properties_get(props, PW_KEY_STREAM_DONT_RECONNECT) == NULL)
			pw_properties_set(props, PW_KEY_STREAM_DONT_RECONNECT, "true");
	if (SPA_FLAG_IS_SET(flags, PW_FILTER_PORT_FLAG_MONITOR))
		if (pw_properties_get(props, PW_KEY_STREAM_MONITOR) == NULL)
			pw_properties_set(props, PW_KEY_STREAM_MONITOR, "true");
	if (SPA_FLAG_IS_SET(flags, PW_FILTER_PORT_FLAG_CAPTURE_SINK))
		if (pw_properties_get(props, PW_KEY_STREAM_CAPTURE_SINK) == NULL)
			pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
	if (SPA_FLAG_IS_SET(flags, PW_FILTER_PORT_FLAG_EXCLUSIVE))
		if (pw_properties_get(props, PW_KEY_STREAM_EXCLUSIVE) == NULL)
			pw_properties_set(props, PW_KEY_STREAM_EXCLUSIVE, "true");

	s->props = props;
	s->flags = flags;

	s->change_mask_all = SPA_PORT_CHANGE_MASK_FLAGS |
		SPA_PORT_CHANGE_MASK_PROPS;
	s->info = SPA_PORT_INFO_INIT();
	s->info.flags = 0;
	if (SPA_FLAG_IS_SET(flags, PW_FILTER_PORT_FLAG_ALLOC_BUFFERS))
		s->info.flags |= SPA_PORT_FLAG_CAN_ALLOC_BUFFERS;
	s->info.props = &s->props->dict;
	s->change_mask_all |= SPA_PORT_CHANGE_MASK_PARAMS;
	s->params[PORT_EnumFormat] = SPA_PARAM_INFO(SPA_PARAM_EnumFormat, 0);
	s->params[PORT_Meta] = SPA_PARAM_INFO(SPA_PARAM_Meta, 0);
	s->params[PORT_IO] = SPA_PARAM_INFO(SPA_PARAM_IO, 0);
	s->params[PORT_Format] = SPA_PARAM_INFO(SPA_PARAM_Format, SPA_PARAM_INFO_WRITE);
	s->params[PORT_Buffers] = SPA_PARAM_INFO(SPA_PARAM_Buffers, 0);
	s->params[PORT_Latency] = SPA_PARAM_INFO(SPA_PARAM_Latency, SPA_PARAM_INFO_WRITE);
	s->params[PORT_Tag] = SPA_PARAM_INFO(SPA_PARAM_Tag, 0);
	s->info.params = s->params;
	s->info.n_params = N_PORT_PARAMS;

	/* first configure default params */
	add_stream_params(impl, s);
	if ((str = pw_properties_get(props, PW_KEY_FORMAT_DSP)) != NULL) {
		/* we have a filter port. Make one real port for it that
		 * we manage. */
		if (spa_streq(str, "32 bit float mono audio"))
			add_audio_dsp_stream_params(impl, s);
		else if (spa_streq(str, "32 bit float RGBA video"))
			add_video_dsp_stream_params(impl, s);
		else if (spa_streq(str, "8 bit raw midi"))
			add_control_dsp_stream_params(impl, s, 1u << SPA_CONTROL_Midi);
		else if (spa_streq(str, "8 bit raw control")) {
			add_control_dsp_stream_params(impl, s, 0);
			pw_properties_set(props, "control.ump", "false");
		}
		else if (spa_streq(str, "32 bit raw UMP")) {
			add_control_dsp_stream_params(impl, s, 1u << SPA_CONTROL_UMP);
			pw_properties_set(props, "control.ump", "true");
			pw_properties_set(props, PW_KEY_FORMAT_DSP, "8 bit raw midi");
		}
		else
			goto error_free;

	} else {
		uint32_t media_type, media_subtype;

		res = find_format(impl, params, n_params, &media_type, &media_subtype);
		if (res >= 0) {
			switch (media_type) {
			case SPA_MEDIA_TYPE_audio:
				if (pw_properties_get(props, "resample.prefill") == NULL)
					pw_properties_set(props, "resample.prefill", "true");
				factory_name = SPA_NAME_AUDIO_CONVERT;
				class = "Audio";
				break;
			case SPA_MEDIA_TYPE_video:
				factory_name = pw_properties_get(props, "video.converter");
				class = "Video";
				break;
			default:
				break;
			}
		}
	}
	if (factory_name != NULL) {
		void *iface;
		/* we are a stream, make a converter */
		if (((str = pw_properties_get(props, PW_KEY_MEDIA_CLASS)) == NULL)) {
			pw_properties_setf(props, PW_KEY_MEDIA_CLASS, "Stream/%s/%s",
					direction == PW_DIRECTION_INPUT ? "Input" : "Output",
					class);
		}
		pw_properties_set(props, "convert.direction",
				direction == SPA_DIRECTION_INPUT ? "output" : "input");
		pw_properties_setf(props, "clock.quantum-limit", "%u",
			impl->context->settings.clock_quantum_limit);

		s->hnd_convert = pw_context_load_spa_handle(impl->context,
				factory_name, &props->dict);

		pw_properties_set(props, "clock.quantum-limit", NULL);

		if (s->hnd_convert == NULL)
			goto error_free;

		if ((res = spa_handle_get_interface(s->hnd_convert,
						SPA_TYPE_INTERFACE_Node, &iface)) < 0) {
			pw_log_error("can't get node interface %d", res);
			goto error_free;
		}
		if (iface == NULL)
			goto error_free;

		s->convert = iface;
		s->convert_mode = SPA_PARAM_PORT_CONFIG_MODE_none;
		spa_node_add_listener(s->convert, &s->convert_listener,
				&convert_events, s);

		link_io(impl, s);
	} else {
		s->convert_mode = SPA_PARAM_PORT_CONFIG_MODE_passthrough;
		alloc_port(impl, s, direction, 0);
	}

	/* then override with user provided if any */
	if (update_params(impl, s, SPA_ID_INVALID, params, n_params) < 0)
		goto error_free;

	update_stream_properties(filter, s);
	update_port_config(impl, s, SPA_PARAM_Format, SPA_PARAM_PortConfig);

	emit_stream_info(impl, s, true);
	emit_node_info(impl, false);

	return s->user_data;


error_free:
	clear_params(impl, s, SPA_ID_INVALID, PARAM_FLAG_USER|PARAM_FLAG_CONVERT);
	free(s);
error_cleanup:
	pw_properties_free(props);
	return NULL;
}

SPA_EXPORT
int pw_filter_remove_port(void *port_data)
{
	struct stream *stream = SPA_CONTAINER_OF(port_data, struct stream, user_data);
	struct filter *impl = stream->filter;

	ensure_loop(impl->main_loop, return -EIO);

	free_stream(impl, stream);
	return 0;
}

SPA_EXPORT
int pw_filter_set_error(struct pw_filter *filter,
			int res, const char *error, ...)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);

	ensure_loop(impl->main_loop, return -EIO);

	if (res < 0) {
		spa_autofree char *value = NULL;
		va_list args;
		int r;

		va_start(args, error);
		r = vasprintf(&value, error, args);
		va_end(args);
		if (r <  0)
			return -errno;

		if (filter->proxy)
			pw_proxy_error(filter->proxy, res, value);
		filter_set_state(filter, PW_FILTER_STATE_ERROR, res, value);
	}
	return res;
}

SPA_EXPORT
int pw_filter_update_params(struct pw_filter *filter,
		void *port_data,
		const struct spa_pod **params,
		uint32_t n_params)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	struct stream *stream;
	int res;

	ensure_loop(impl->main_loop, return -EIO);

	pw_log_debug("%p: update params", filter);

	stream = port_data ? SPA_CONTAINER_OF(port_data, struct stream, user_data) : NULL;

	res = update_params(impl, stream, SPA_ID_INVALID, params, n_params);
	if (res < 0)
		return res;

	if (stream != NULL)
		emit_stream_info(impl, stream, false);
	emit_node_info(impl, false);

	return res;
}

SPA_EXPORT
int pw_filter_set_active(struct pw_filter *filter, bool active)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);

	ensure_loop(impl->main_loop, return -EIO);

	pw_log_debug("%p: active:%d", filter, active);
	if (filter->node == NULL)
		return -EIO;

	pw_impl_node_set_active(filter->node, active);

	if (!active || impl->drained)
		impl->drained = impl->draining = false;
	return 0;
}

SPA_EXPORT
int pw_filter_get_time(struct pw_filter *filter, struct pw_time *time)
{
	struct pw_filter_port_info info;
	int res;

	res = pw_filter_get_port_info(filter, NULL, &info, sizeof(info));
	time->now = info.now;
	time->rate = info.rate;
	time->ticks = info.ticks;

	return res;
}

SPA_EXPORT
int pw_filter_get_port_info(struct pw_filter *filter, void *port_data,
		struct pw_filter_port_info *info, size_t info_size)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	struct stream *s = SPA_CONTAINER_OF(port_data, struct stream, user_data);
	uintptr_t seq1, seq2;
	uint32_t quantum, index, rate_size;
	int32_t avail_buffers;
	uint64_t queued_size;
	struct spa_latency_info *latency;

	latency = s ? &s->latency[s->direction] : NULL;

	do {
		seq1 = SPA_SEQ_READ(impl->seq);
		memcpy(info, &impl->port_info, SPA_MIN(info_size, sizeof(struct pw_filter_port_info)));
		quantum = impl->quantum;
		if (s) {
			rate_size = s->rate_size;
			queued_size = s->queued_size;
		}
		seq2 = SPA_SEQ_READ(impl->seq);
	} while (!SPA_SEQ_READ_SUCCESS(seq1, seq2));

	pw_log_info("%p: %"PRIi64" %"PRIi64" %"PRIu64" %d/%d %"PRIu64, s,
			info->now, info->delay, info->ticks,
			info->rate.num, info->rate.denom, info->queued);

	if (s) {
		if (s->direction == SPA_DIRECTION_INPUT)
			info->queued = (int64_t)(queued_size - s->dequeued.outcount);
		else
			info->queued = (int64_t)(s->queued.incount - queued_size);

		info->delay += (int64_t)(((latency->min_quantum + latency->max_quantum) / 2.0f) * quantum);
		info->delay += (latency->min_rate + latency->max_rate) / 2;
		if (info->rate.num != 0)
			info->delay += ((latency->min_ns + latency->max_ns) / 2) *
				(int64_t)info->rate.denom / ((int64_t)SPA_NSEC_PER_SEC * info->rate.num);

		avail_buffers = spa_ringbuffer_get_read_index(&s->dequeued.ring, &index);
		avail_buffers = SPA_CLAMP(avail_buffers, 0, (int32_t)s->n_buffers);

		info->queued_buffers = s->n_buffers - avail_buffers;
		info->avail_buffers = avail_buffers;
		info->size = rate_size;

		pw_log_trace_fp("%p: %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" %d/%d", s,
				s->dequeued.outcount, s->dequeued.incount,
				s->queued.outcount, s->queued.incount,
				avail_buffers, s->n_buffers);
	}
	return filter->state == PW_FILTER_STATE_STREAMING ? 0 : -EIO;
}

SPA_EXPORT
uint64_t pw_filter_get_nsec(struct pw_filter *filter)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return SPA_TIMESPEC_TO_NSEC(&ts);
}

SPA_EXPORT
struct pw_loop *pw_filter_get_data_loop(struct pw_filter *filter)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	return impl->data_loop;
}

SPA_EXPORT
struct pw_buffer *pw_filter_dequeue_buffer(void *port_data)
{
	struct stream *s = SPA_CONTAINER_OF(port_data, struct stream, user_data);
	struct buffer *b;
	int res;

	if (SPA_UNLIKELY((b = pop_queue(s, &s->dequeued)) == NULL)) {
		res = -errno;
		pw_log_trace_fp("%p: no more buffers: %m", s->filter);
		errno = -res;
		return NULL;
	}
	pw_log_trace_fp("%p: dequeue buffer %d", s->filter, b->id);
	SPA_FLAG_SET(b->flags, BUFFER_FLAG_DEQUEUED);

	return &b->this;
}

SPA_EXPORT
int pw_filter_queue_buffer(void *port_data, struct pw_buffer *buffer)
{
	struct stream *s = SPA_CONTAINER_OF(port_data, struct stream, user_data);
	struct buffer *b = SPA_CONTAINER_OF(buffer, struct buffer, this);

	if (!SPA_FLAG_IS_SET(b->flags, BUFFER_FLAG_DEQUEUED)) {
		pw_log_warn("%p: tried to queue cleared buffer %d", s->filter, b->id);
		return -EINVAL;
	}
	SPA_FLAG_CLEAR(b->flags, BUFFER_FLAG_DEQUEUED);

	pw_log_trace_fp("%p: queue buffer %d", s->filter, b->id);
	return push_queue(s, &s->queued, b);
}

SPA_EXPORT
void *pw_filter_get_dsp_buffer(void *port_data, uint32_t n_samples)
{
	struct stream *s = SPA_CONTAINER_OF(port_data, struct stream, user_data);
	struct pw_buffer *buf;
	struct spa_data *d;

	if (SPA_UNLIKELY((buf = pw_filter_dequeue_buffer(port_data)) == NULL))
		return NULL;

	d = &buf->buffer->datas[0];

	if (s->direction == SPA_DIRECTION_OUTPUT) {
		d->chunk->offset = 0;
		d->chunk->size = n_samples * sizeof(float);
		d->chunk->stride = sizeof(float);
		d->chunk->flags = 0;
	}

	pw_filter_queue_buffer(port_data, buf);

	return d->data;
}

static int
do_flush(struct spa_loop *loop,
		bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
#if 0
	struct filter *impl = user_data;
	struct buffer *b;

	pw_log_trace("%p: flush", impl);
	do {
		b = pop_queue(impl, &impl->queued);
		if (b != NULL)
			push_queue(impl, &impl->dequeued, b);
	}
	while (b);

	impl->time.queued = impl->queued.outcount = impl->dequeued.incount =
		impl->dequeued.outcount = impl->queued.incount;

#endif
	return 0;
}
static int
do_drain(struct spa_loop *loop,
		bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct filter *impl = user_data;
	impl->draining = true;
	impl->drained = false;
	return 0;
}

SPA_EXPORT
int pw_filter_flush(struct pw_filter *filter, bool drain)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	pw_loop_locked(impl->data_loop,
			drain ? do_drain : do_flush, 1, NULL, 0, impl);
	return 0;
}

SPA_EXPORT
bool pw_filter_is_driving(struct pw_filter *filter)
{
	return filter->node->driving;
}

SPA_EXPORT
bool pw_filter_is_lazy(struct pw_filter *filter)
{
	return filter->node->lazy;
}

static int
do_trigger_process(struct spa_loop *loop,
		bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct filter *impl = user_data;
	int res = impl_node_process(impl);
	return spa_node_call_ready(&impl->callbacks, res);
}

static int do_emit_event(struct spa_loop *loop,
		bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct filter *impl = user_data;
	const struct spa_event *event = data;
	spa_node_emit_event(&impl->hooks, event);
	return 0;
}

SPA_EXPORT
int pw_filter_emit_event(struct pw_filter *filter, const struct spa_event *event)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	return pw_loop_invoke(impl->main_loop,
		do_emit_event, 1, event, SPA_POD_SIZE(&event->pod), false, impl);
}

SPA_EXPORT
int pw_filter_trigger_process(struct pw_filter *filter)
{
	struct filter *impl = SPA_CONTAINER_OF(filter, struct filter, this);
	int res = 0;

	pw_log_trace_fp("%p: driving:%d", impl, filter->node->driving);

	if (impl->trigger) {
		res = pw_impl_node_trigger(filter->node);
	} else if (filter->node->driving) {
		res = pw_loop_invoke(impl->data_loop,
			do_trigger_process, 1, NULL, 0, false, impl);
	} else {
		pw_filter_emit_event(filter,
				&SPA_NODE_EVENT_INIT(SPA_NODE_EVENT_RequestProcess));
	}
	return res;
}
