/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2018 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <float.h>

#include <spa/pod/parser.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/tag-utils.h>
#include <spa/param/dict-utils.h>
#include <spa/param/peer-utils.h>
#include <spa/node/utils.h>
#include <spa/utils/names.h>
#include <spa/utils/string.h>
#include <spa/utils/json.h>
#include <spa/debug/types.h>
#include <spa/pod/filter.h>
#include <spa/pod/dynamic.h>
#include <spa/debug/pod.h>

#define PW_API_PORT_IMPL	SPA_EXPORT
#include "pipewire/impl.h"
#include "pipewire/private.h"

PW_LOG_TOPIC_EXTERN(log_port);
#define PW_LOG_TOPIC_DEFAULT log_port

/** \cond */
struct impl {
	struct pw_impl_port this;
	struct spa_node mix_node;	/**< mix node implementation */
	struct spa_node_methods mix_methods;
	struct spa_hook_list mix_hooks;

	struct {
		struct spa_list mix_list;
	} rt;

	struct spa_list param_list;
	struct spa_list pending_list;

	struct spa_hook node_listener;

	unsigned int cache_params:1;

	uint32_t buffers_used;
	int *refcounts;
};

static const char * const global_keys[] = {
	PW_KEY_OBJECT_PATH,
	PW_KEY_FORMAT_DSP,
	PW_KEY_NODE_ID,
	PW_KEY_AUDIO_CHANNEL,
	PW_KEY_PORT_ID,
	PW_KEY_PORT_NAME,
	PW_KEY_PORT_DIRECTION,
	PW_KEY_PORT_MONITOR,
	PW_KEY_PORT_PHYSICAL,
	PW_KEY_PORT_TERMINAL,
	PW_KEY_PORT_CONTROL,
	PW_KEY_PORT_ALIAS,
	PW_KEY_PORT_EXTRA,
	PW_KEY_PORT_IGNORE_LATENCY,
	PW_KEY_PORT_GROUP,
	NULL
};

#define pw_port_resource(r,m,v,...)	pw_resource_call(r,struct pw_port_events,m,v,__VA_ARGS__)
#define pw_port_resource_info(r,...)	pw_port_resource(r,info,0,__VA_ARGS__)
#define pw_port_resource_param(r,...)	pw_port_resource(r,param,0,__VA_ARGS__)

struct resource_data {
	struct pw_impl_port *port;
	struct pw_resource *resource;

	struct spa_hook resource_listener;
	struct spa_hook object_listener;

	uint32_t subscribe_ids[MAX_PARAMS];
	uint32_t n_subscribe_ids;
};

/** \endcond */

static void emit_info_changed(struct pw_impl_port *port)
{
	struct pw_resource *resource;

	if (port->info.change_mask == 0)
		return;

	pw_impl_port_emit_info_changed(port, &port->info);
	if (port->node)
		pw_impl_node_emit_port_info_changed(port->node, port, &port->info);

	if (port->global) {
		if (port->info.change_mask & PW_PORT_CHANGE_MASK_PROPS)
			pw_global_update_keys(port->global, port->info.props, global_keys);
		spa_list_for_each(resource, &port->global->resource_list, link)
			pw_port_resource_info(resource, &port->info);
	}

	port->info.change_mask = 0;
}

const char *pw_impl_port_state_as_string(enum pw_impl_port_state state)
{
	switch (state) {
	case PW_IMPL_PORT_STATE_ERROR:
		return "error";
	case PW_IMPL_PORT_STATE_INIT:
		return "init";
	case PW_IMPL_PORT_STATE_CONFIGURE:
		return "configure";
	case PW_IMPL_PORT_STATE_READY:
		return "ready";
	case PW_IMPL_PORT_STATE_PAUSED:
		return "paused";
	}
	return "invalid-state";
}

void pw_impl_port_update_state(struct pw_impl_port *port, enum pw_impl_port_state state, int res, char *error)
{
	enum pw_impl_port_state old = port->state;

	port->state = state;
	free((void*)port->error);
	port->error = error;

	if (old == state)
		return;

	pw_log(state == PW_IMPL_PORT_STATE_ERROR ?
			SPA_LOG_LEVEL_ERROR : SPA_LOG_LEVEL_DEBUG,
		"%p: state %s -> %s (%s)", port,
		pw_impl_port_state_as_string(old),
		pw_impl_port_state_as_string(state), error);

	pw_impl_port_emit_state_changed(port, old, state, error);

	if (state == PW_IMPL_PORT_STATE_ERROR && port->global) {
		struct pw_resource *resource;
		spa_list_for_each(resource, &port->global->resource_list, link)
			pw_resource_error(resource, res, error);
	}
}

static int mix_add_listener(void *object, struct spa_hook *listener,
		const struct spa_node_events *events, void *data)
{
	struct impl *impl = object;
	spa_hook_list_append(&impl->mix_hooks, listener, events, data);
	return 0;
}

static int mix_port_enum_params(void *object, int seq,
		enum spa_direction direction, uint32_t port_id,
		uint32_t id, uint32_t start, uint32_t max,
		const struct spa_pod *filter)
{
	struct impl *impl = object;
	struct spa_pod *param;
	struct spa_result_node_params result;
	struct spa_pod_builder b = { 0 };
	uint8_t buffer[1024];
	uint32_t count = 0;
	int res;

	pw_log_trace("%p: %d", impl, id);

	result.id = id;
	result.next = start;
next:
	result.index = result.next++;

	spa_pod_builder_init(&b, buffer, sizeof(buffer));

	switch (id) {
	case SPA_PARAM_IO:
		switch (result.index) {
		case 0:
			param = spa_pod_builder_add_object(&b,
				SPA_TYPE_OBJECT_ParamIO, id,
				SPA_PARAM_IO_id,   SPA_POD_Id(SPA_IO_Buffers),
				SPA_PARAM_IO_size, SPA_POD_Int(sizeof(struct spa_io_buffers)));
			break;
		case 1:
			param = spa_pod_builder_add_object(&b,
				SPA_TYPE_OBJECT_ParamIO, id,
				SPA_PARAM_IO_id,   SPA_POD_Id(SPA_IO_AsyncBuffers),
				SPA_PARAM_IO_size, SPA_POD_Int(sizeof(struct spa_io_buffers)));
			break;
		default:
			return 0;
		}
		break;
	default:
		res = -ENOTSUP;
		return res;
	}

	if (spa_pod_filter(&b, &result.param, param, filter) < 0)
		goto next;

	spa_node_emit_result(&impl->mix_hooks, seq, 0, SPA_RESULT_TYPE_NODE_PARAMS, &result);

	if (++count != max)
		goto next;

	return 0;
}

static struct pw_impl_port_mix *find_mix(struct pw_impl_port *port,
		enum spa_direction direction, uint32_t port_id)
{
	struct pw_impl_port_mix *mix;
	spa_list_for_each(mix, &port->mix_list, link) {
		if (mix->port.direction == direction && mix->port.port_id == port_id)
			return mix;
	}
	return NULL;
}

static int
do_add_mix(struct spa_loop *loop,
		 bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct pw_impl_port_mix *mix = user_data;
	struct pw_impl_port *this = mix->p;
	struct impl *impl = SPA_CONTAINER_OF(this, struct impl, this);
	pw_log_trace("%p: add mix %p", this, mix);
	if (!mix->rt.active) {
		spa_list_append(&impl->rt.mix_list, &mix->rt.link);
		mix->rt.active = true;
	}
	return 0;
}

static void mix_recycle_all(struct impl *impl, struct pw_impl_port_mix *mix)
{
	uint32_t i;
	struct pw_impl_port *this = &impl->this;

	if (mix->buffer_out == NULL)
		return;

	for (i = 0; i < this->buffers.n_buffers; i++) {
		if (mix->buffer_out[i] == 1 && --impl->refcounts[i] == 0) {
			impl->buffers_used--;
			spa_node_port_reuse_buffer(this->node->node,
					this->port_id, i);
		}
	}
}

static int
do_remove_mix(struct spa_loop *loop,
		 bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct pw_impl_port_mix *mix = user_data;
	struct pw_impl_port *this = mix->p;
	struct impl *impl = SPA_CONTAINER_OF(this, struct impl, this);

	pw_log_trace("%p: remove mix %p", this, mix);
	if (mix->rt.active) {
		spa_list_remove(&mix->rt.link);
		mix->rt.active = false;
		if (impl->this.output_mode == OUTPUT_MODE_REFCOUNTED)
			mix_recycle_all(impl, mix);
	}
	return 0;
}

static int mix_port_use_buffers(void *object,
		enum spa_direction direction, uint32_t port_id, uint32_t flags,
		struct spa_buffer **buffers, uint32_t n_buffers)
{
	struct impl *impl = object;
	struct pw_impl_port *this = &impl->this;
	struct pw_impl_port_mix *mix = NULL;
	bool refcounted = this->output_mode == OUTPUT_MODE_REFCOUNTED;

	if (direction == this->direction || port_id != 0)
		return 0;

	pw_log_debug("%p: mix %p %s.%d %p/%u", this, mix,
			pw_direction_as_string(direction), port_id, buffers, n_buffers);

	if (refcounted) {
		free(impl->refcounts);
		impl->refcounts = calloc(n_buffers, sizeof(int));
		impl->buffers_used = 0;
	}
	return 0;
}

static int mix_port_set_io(void *object,
		enum spa_direction direction, uint32_t port_id, uint32_t id,
		void *data, size_t size)
{
	struct impl *impl = object;
	struct pw_impl_port *this = &impl->this;
	struct pw_impl_port_mix *mix;
	bool refcounted = this->output_mode == OUTPUT_MODE_REFCOUNTED;

	mix = find_mix(this, direction, port_id);
	if (mix == NULL)
		return -ENOENT;

	pw_log_debug("%p: mix %p %s.%d %p/%zu", this, mix,
			pw_direction_as_string(direction), port_id, data, size);

	switch (id) {
	case SPA_IO_Buffers:
	case SPA_IO_AsyncBuffers:
		if (data == NULL || size == 0) {
			pw_loop_locked(this->node->data_loop,
			       do_remove_mix, SPA_ID_INVALID, NULL, 0, mix);
			mix->io_data = mix->io[0] = mix->io[1] = NULL;

			if (refcounted && mix->buffer_out) {
				free(mix->buffer_out);
				mix->buffer_out = NULL;
			}
		} else if (data != NULL && size >= sizeof(struct spa_io_buffers)) {
			if (size >= sizeof(struct spa_io_async_buffers)) {
				struct spa_io_async_buffers *ab = data;
				mix->io_data = data;
				mix->io[0] = &ab->buffers[this->direction];
				mix->io[1] = &ab->buffers[this->direction^1];
			} else {
				mix->io_data = mix->io[0] = mix->io[1] = data;
			}
			if (refcounted && mix->buffer_out == NULL)
				mix->buffer_out = calloc(this->buffers.n_buffers, sizeof(uint8_t));
			pw_loop_locked(this->node->data_loop,
			       do_add_mix, SPA_ID_INVALID, NULL, 0, mix);
		}
	}
	return 0;
}

static int tee_process(void *object)
{
	struct impl *impl = object;
	struct pw_impl_port *this = &impl->this;
	struct pw_impl_port_mix *mix;
	struct spa_io_buffers *io = &this->rt.io;
	uint32_t cycle = this->node->rt.position->clock.cycle & 1;

	pw_log_trace_fp("%p: tee input status:%d id:%d/%d cycle:%d",
			this, io->status, io->buffer_id, this->buffers.n_buffers, cycle);
	spa_list_for_each(mix, &impl->rt.mix_list, rt.link) {
		pw_log_trace_fp("%p: port %d %p->%p id:%d/%d", this,
				mix->port.port_id, io, mix->io[cycle],
				mix->io[cycle]->buffer_id, this->buffers.n_buffers);
		*mix->io[cycle] = *io;
	}
	io->status = SPA_STATUS_NEED_DATA;

        return SPA_STATUS_HAVE_DATA | SPA_STATUS_NEED_DATA;
}

static int tee_process_reliable(void *object)
{
	struct impl *impl = object;
	struct pw_impl_port *this = &impl->this;
	struct pw_impl_port_mix *mix;
	struct spa_io_buffers *io = &this->rt.io;
	uint32_t cycle = this->node->rt.position->clock.cycle & 1;

	if (io->status == SPA_STATUS_HAVE_DATA) {
		uint32_t buffer_id = io->buffer_id;

		pw_log_trace_fp("%p: tee input status:%d id:%d/%d cycle:%d",
				this, io->status, buffer_id, this->buffers.n_buffers, cycle);

		spa_list_for_each(mix, &impl->rt.mix_list, rt.link) {
			struct spa_io_buffers *mio = mix->io[cycle];

			pw_log_trace_fp("%p: port %d %p->%p status:%d id:%d/%d", this,
					mix->port.port_id, io, mio, mio->status,
					mio->buffer_id, this->buffers.n_buffers);

			if (mio->status != SPA_STATUS_HAVE_DATA) {
				io->buffer_id = mio->buffer_id;
				io->status = SPA_STATUS_NEED_DATA;
				mio->buffer_id = buffer_id;
				mio->status = SPA_STATUS_HAVE_DATA;
				break;
			}
		}
	}
        return SPA_STATUS_HAVE_DATA | SPA_STATUS_NEED_DATA;
}

static int tee_process_refcount(void *object)
{
	struct impl *impl = object;
	struct pw_impl_port *this = &impl->this;
	struct pw_impl_port_mix *mix;
	struct spa_io_buffers *io = &this->rt.io;
	uint32_t cycle = this->node->rt.position->clock.cycle & 1;
	uint32_t n_buffers = this->buffers.n_buffers;

	if (io->status == SPA_STATUS_HAVE_DATA) {
		uint32_t buffer_id = io->buffer_id;

		pw_log_trace_fp("%p: output %u/%u %u", this, buffer_id, n_buffers, impl->buffers_used);

		if (buffer_id >= n_buffers)
			return io->status;

		impl->refcounts[buffer_id]++;
		impl->buffers_used++;

		spa_list_for_each(mix, &impl->rt.mix_list, rt.link) {
			struct spa_io_buffers *mio = mix->io[cycle];

			pw_log_trace_fp("%p: port %d %p->%p status:%d id:%d", this,
					mix->port.port_id, io, mio, mio->status, mio->buffer_id);

			if (mio->status != SPA_STATUS_HAVE_DATA) {
				if (mio->buffer_id < n_buffers) {
					if (mix->buffer_out[mio->buffer_id] == 1) {
						mix->buffer_out[mio->buffer_id] = 0;
						if (--impl->refcounts[mio->buffer_id] == 0) {
							impl->buffers_used--;
							pw_log_trace_fp("%p: recycle %u", this, mio->buffer_id);
							spa_node_port_reuse_buffer(this->node->node,
								this->port_id, mio->buffer_id);
						}
					}
				}
			}
		}

		if (impl->buffers_used == n_buffers) {
			pw_log_warn("%p: no buffers available for recycling, dropping %u", this, buffer_id);
		} else {
			spa_list_for_each(mix, &impl->rt.mix_list, rt.link) {
				struct spa_io_buffers *mio = mix->io[cycle];

				if (mio->status == SPA_STATUS_HAVE_DATA)
					continue;

				if (mix->buffer_out[buffer_id] == 0) {
					pw_log_trace_fp("%p: ref %u", this, buffer_id);
					impl->refcounts[buffer_id]++;
					mix->buffer_out[buffer_id] = 1;
					mio->buffer_id = buffer_id;
				} else {
					mio->buffer_id = SPA_ID_INVALID;
				}
				mio->status = SPA_STATUS_HAVE_DATA;
			}
		}
		if (--impl->refcounts[buffer_id] == 0) {
			impl->buffers_used--;
			pw_log_trace_fp("%p: recycle %u", this, buffer_id);
			spa_node_port_reuse_buffer(this->node->node,
					this->port_id, buffer_id);
		}

		io->buffer_id = SPA_ID_INVALID;
		io->status = SPA_STATUS_NEED_DATA;
	}
        return SPA_STATUS_HAVE_DATA | SPA_STATUS_NEED_DATA;
}

static int tee_reuse_buffer(void *object, uint32_t port_id, uint32_t buffer_id)
{
	struct impl *impl = object;
	struct pw_impl_port *this = &impl->this;

	pw_log_trace_fp("%p: tee reuse port %d buffer id:%d/%d",
			this, port_id, buffer_id, this->buffers.n_buffers);
	spa_node_port_reuse_buffer(this->node->node, this->port_id, buffer_id);
	return 0;
}

static int mix_process(void *object)
{
	struct impl *impl = object;
	struct pw_impl_port *this = &impl->this;
	struct spa_io_buffers *io = &this->rt.io;
	struct pw_impl_port_mix *mix;
	uint32_t cycle = this->node->rt.position->clock.cycle & 1;

	if (SPA_UNLIKELY(PW_IMPL_PORT_IS_CONTROL(this)))
		return SPA_STATUS_HAVE_DATA | SPA_STATUS_NEED_DATA;

	spa_list_for_each(mix, &impl->rt.mix_list, rt.link) {
		uint32_t buffer_id = io->buffer_id;
		pw_log_trace_fp("%p: mix input %d %p->%p status:%d id:%d/%d cycle:%d", this,
				mix->port.port_id, mix->io[cycle], io,
				mix->io[cycle]->status, mix->io[cycle]->buffer_id,
				this->buffers.n_buffers, cycle);
		*io = *mix->io[cycle];
		mix->io[cycle]->buffer_id = buffer_id;
		mix->io[cycle]->status = SPA_STATUS_NEED_DATA;
		break;
	}
        return SPA_STATUS_HAVE_DATA | SPA_STATUS_NEED_DATA;
}

static int mix_reuse_buffer(void *object, uint32_t port_id, uint32_t buffer_id)
{
	struct impl *impl = object;
	struct pw_impl_port_mix *mix;

	spa_list_for_each(mix, &impl->rt.mix_list, rt.link) {
		pw_log_trace_fp("%p: reuse port %d buffer id:%d/%d",
				impl, port_id, buffer_id, impl->this.buffers.n_buffers);
		/* FIXME send reuse buffer to peer */
		break;
	}
	return 0;
}

SPA_EXPORT
int pw_impl_port_init_mix(struct pw_impl_port *port, struct pw_impl_port_mix *mix)
{
	uint32_t port_id;
	int res = 0;

	if (port->exclusive && port->n_mix != 0)
		return -EBUSY;

	port_id = pw_map_insert_new(&port->mix_port_map, mix);
	if (port_id == SPA_ID_INVALID)
		return -errno;

	if ((res = spa_node_add_port(port->mix, port->direction, port_id, NULL)) < 0 &&
	    res != -ENOTSUP)
		goto error_remove_map;

	mix->port.direction = port->direction;
	mix->port.port_id = port_id;
	mix->p = port;

	if ((res = pw_impl_port_call_init_mix(port, mix)) < 0)
		goto error_remove_port;

	/* set the same format on the mixer as on the port if any */
	{
		uint32_t idx = 0;
		uint8_t buffer[1024];
		struct spa_pod_dynamic_builder b;
		struct spa_pod *param;

		spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 4096);

		if (spa_node_port_enum_params_sync(port->mix,
				pw_direction_reverse(port->direction), 0,
				SPA_PARAM_Format, &idx, NULL, &param, &b.b) == 1) {
			spa_node_port_set_param(port->mix,
				port->direction, port_id,
				SPA_PARAM_Format, 0, param);
		}
		spa_pod_dynamic_builder_clean(&b);
	}

	spa_list_append(&port->mix_list, &mix->link);
	port->n_mix++;

	pw_log_debug("%p: init mix %p n_mix:%d %d.%s.%d id:%d peer:%d io:%p: (%s)", port, mix,
			port->n_mix, port->port_id, pw_direction_as_string(mix->port.direction), mix->port.port_id,
			mix->id, mix->peer_id, mix->io, spa_strerror(res));

	return res;

error_remove_port:
	spa_node_remove_port(port->mix, port->direction, port_id);
error_remove_map:
	pw_map_remove(&port->mix_port_map, port_id);
	return res;
}

SPA_EXPORT
int pw_impl_port_release_mix(struct pw_impl_port *port, struct pw_impl_port_mix *mix)
{
	int res = 0;
	uint32_t port_id = mix->port.port_id;

	pw_map_remove(&port->mix_port_map, port_id);
	spa_list_remove(&mix->link);
	port->n_mix--;

	pw_log_debug("%p: release mix %p %d %d.%d", port, mix,
			port->n_mix, port->port_id, mix->port.port_id);

	res = pw_impl_port_call_release_mix(port, mix);

	if (port->destroying)
		return res;

	if ((res = spa_node_remove_port(port->mix, port->direction, port_id)) < 0 &&
	    res != -ENOTSUP)
		pw_log_warn("can't remove mix port %d: %s", port_id, spa_strerror(res));

	if (port->n_mix == 0) {
		pw_log_debug("%p: clearing port io", port);
		pw_impl_port_set_param(port, SPA_PARAM_Format, 0, NULL);
	}
	if (mix->buffer_out) {
		free(mix->buffer_out);
		mix->buffer_out = NULL;
	}
	return res;
}

static int check_properties(struct pw_impl_port *port)
{
	struct impl *impl = SPA_CONTAINER_OF(port, struct impl, this);
	struct pw_impl_node *node = port->node;
	bool is_control, is_network, is_monitor, is_device, is_duplex, is_virtual, new_bool;
	const char *media_class, *override_device_prefix, *channel_names;
	const char *str, *prefix, *path, *desc, *nick, *name;
	const struct pw_properties *nprops;
	char position[256];
	int changed = 0;

	nprops = pw_impl_node_get_properties(node);
	media_class = pw_properties_get(nprops, PW_KEY_MEDIA_CLASS);
	is_network = pw_properties_get_bool(nprops, PW_KEY_NODE_NETWORK, false);

	is_control = PW_IMPL_PORT_IS_CONTROL(port);
	is_monitor = pw_properties_get_bool(port->properties, PW_KEY_PORT_MONITOR, false);

	if (!is_monitor) {
		if ((str = pw_properties_get(nprops, PW_KEY_NODE_TERMINAL)) != NULL)
			changed += pw_properties_set(port->properties, PW_KEY_PORT_TERMINAL, str);
		if ((str = pw_properties_get(nprops, PW_KEY_NODE_PHYSICAL)) != NULL)
			changed += pw_properties_set(port->properties, PW_KEY_PORT_PHYSICAL, str);
	}

	port->ignore_latency = pw_properties_get_bool(port->properties, PW_KEY_PORT_IGNORE_LATENCY, false);
	new_bool = pw_properties_get_bool(port->properties, PW_KEY_PORT_EXCLUSIVE, node->exclusive);
	if (new_bool != port->exclusive) {
		pw_log_info("%p: exclusive %d->%d", port, port->exclusive, new_bool);
		port->exclusive = new_bool;
	}

	if (port->direction == PW_DIRECTION_OUTPUT) {
		if ((str = pw_properties_get(port->properties, PW_KEY_PORT_OUTPUT_MODE)) != NULL) {
			port->output_mode = output_mode_from_string(str);
		} else {
			if (pw_properties_get_bool(port->properties, PW_KEY_PORT_RELIABLE, false))
				port->output_mode = OUTPUT_MODE_RELIABLE;
			else
				port->output_mode = node->output_mode;
		}
		switch (port->output_mode) {
		case OUTPUT_MODE_FAST:
			impl->mix_methods.process = tee_process;
			break;
		case OUTPUT_MODE_RELIABLE:
			impl->mix_methods.process = tee_process_reliable;
			break;
		case OUTPUT_MODE_REFCOUNTED:
			impl->mix_methods.process = tee_process_refcount;
			break;
		}
		pw_properties_set(port->properties, PW_KEY_PORT_OUTPUT_MODE,
				output_mode_to_string(port->output_mode));
	}

	if ((str = pw_properties_get(port->properties, PW_KEY_PORT_PASSIVE)) == NULL) {
		/* inherit passive state from parent node */
		port->passive_mode = node->passive_mode[port->direction];
	} else {
		port->passive_mode = passive_mode_from_string(str);
	}
	if ((str = pw_properties_get(port->properties, "fade.duration")) == NULL) {
		if ((str = pw_properties_get(node->properties, "fade.duration")) != NULL)
			pw_properties_set(port->properties, "fade.duration", str);
	}

	if (media_class != NULL &&
	    (strstr(media_class, "Sink") != NULL ||
	     strstr(media_class, "Source") != NULL))
		is_device = true;
	else
		is_device = false;

	is_duplex = media_class != NULL && strstr(media_class, "Duplex") != NULL;
	is_virtual = media_class != NULL && strstr(media_class, "Virtual") != NULL;

	override_device_prefix = pw_properties_get(nprops, PW_KEY_NODE_DEVICE_PORT_NAME_PREFIX);

	if (is_network) {
		prefix = port->direction == PW_DIRECTION_INPUT ?
			"send" : is_monitor ? "monitor" : "receive";
	} else if (is_duplex) {
		prefix = port->direction == PW_DIRECTION_INPUT ?
			"playback" : "capture";
	} else if (is_virtual) {
		prefix = port->direction == PW_DIRECTION_INPUT ?
			"input" : "capture";
	} else if (is_device) {
		if (override_device_prefix != NULL)
			prefix = is_monitor ? "monitor" : override_device_prefix;
		else
			prefix = port->direction == PW_DIRECTION_INPUT ?
				"playback" : is_monitor ? "monitor" : "capture";
	} else {
		prefix = port->direction == PW_DIRECTION_INPUT ?
			"input" : is_monitor ? "monitor" : "output";
	}

	path = pw_properties_get(nprops, PW_KEY_OBJECT_PATH);
	desc = pw_properties_get(nprops, PW_KEY_NODE_DESCRIPTION);
	nick = pw_properties_get(nprops, PW_KEY_NODE_NICK);
	name = pw_properties_get(nprops, PW_KEY_NODE_NAME);

	if (pw_properties_get(port->properties, PW_KEY_OBJECT_PATH) == NULL ||
	    port->auto_path) {
		if ((str = name) == NULL && (str = nick) == NULL && (str = desc) == NULL)
			str = "node";

		changed += pw_properties_setf(port->properties, PW_KEY_OBJECT_PATH, "%s:%s_%d",
			path ? path : str, prefix, pw_impl_port_get_id(port));
		port->auto_path = true;
	}

	str = pw_properties_get(port->properties, PW_KEY_AUDIO_CHANNEL);
	if (str == NULL || spa_streq(str, "UNK"))
		snprintf(position, sizeof(position), "%d", port->port_id + 1);
	else if (str != NULL)
		snprintf(position, sizeof(position), "%s", str);

	channel_names = pw_properties_get(nprops, PW_KEY_NODE_CHANNELNAMES);
	if (channel_names != NULL) {
		struct spa_json it[1];
		char v[256];
                uint32_t i;

		if (spa_json_begin_array_relax(&it[0], channel_names, strlen(channel_names)) > 0) {
			for (i = 0; i < port->port_id + 1; i++)
				if (spa_json_get_string(&it[0], v, sizeof(v)) <= 0)
					break;

			if (i == port->port_id + 1 && strlen(v) > 0)
				snprintf(position, sizeof(position), "%s", v);
		}
	}

	if (pw_properties_get(port->properties, PW_KEY_PORT_NAME) == NULL ||
	    port->auto_name) {
		if (is_control)
			changed += pw_properties_setf(port->properties, PW_KEY_PORT_NAME, "%s", prefix);
		else if (prefix == NULL || strlen(prefix) == 0)
			changed += pw_properties_setf(port->properties, PW_KEY_PORT_NAME, "%s", position);
		else
			changed += pw_properties_setf(port->properties, PW_KEY_PORT_NAME, "%s_%s", prefix, position);
		port->auto_name = true;
	}
	if (pw_properties_get(port->properties, PW_KEY_PORT_ALIAS) == NULL ||
	    port->auto_alias) {
		if ((str = nick) == NULL && (str = desc) == NULL && (str = name) == NULL)
			str = "node";

		if (is_control)
			changed += pw_properties_setf(port->properties, PW_KEY_PORT_ALIAS, "%s:%s",
				str, prefix);
		else {
			changed += pw_properties_setf(port->properties, PW_KEY_PORT_ALIAS, "%s:%s",
				str, pw_properties_get(port->properties, PW_KEY_PORT_NAME));
		}
		port->auto_alias = true;
	}
	return changed;
}

static int update_properties(struct pw_impl_port *port, const struct spa_dict *dict, bool filter)
{
	static const char * const ignored[] = {
		PW_KEY_OBJECT_ID,
		PW_KEY_PORT_DIRECTION,
		PW_KEY_PORT_CONTROL,
		PW_KEY_NODE_ID,
		PW_KEY_PORT_ID,
		NULL
	};
	int changed;

	changed = pw_properties_update_ignore(port->properties, dict, filter ? ignored : NULL);

	pw_log_debug("%p: updated %d properties", port, changed);

	if (changed) {
		/* check for explicit updates so we don't have to autogenerate */
		if (spa_dict_lookup(dict, PW_KEY_OBJECT_PATH) != NULL)
			port->auto_path = false;
		if (spa_dict_lookup(dict, PW_KEY_PORT_NAME) != NULL)
			port->auto_name = false;
		if (spa_dict_lookup(dict, PW_KEY_PORT_ALIAS) != NULL)
			port->auto_alias = false;
		check_properties(port);
		port->info.change_mask |= PW_PORT_CHANGE_MASK_PROPS;
	}
	return changed;
}

static int resource_is_subscribed(struct pw_resource *resource, uint32_t id)
{
	struct resource_data *data = pw_resource_get_user_data(resource);
	uint32_t i;

	for (i = 0; i < data->n_subscribe_ids; i++) {
		if (data->subscribe_ids[i] == id)
			return 1;
	}
	return 0;
}

static int notify_param(void *data, int seq, uint32_t id,
		uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct pw_impl_port *port = data;
	struct pw_resource *resource;

	spa_list_for_each(resource, &port->global->resource_list, link) {
		if (!resource_is_subscribed(resource, id))
			continue;

		pw_log_debug("%p: resource %p notify param %d", port, resource, id);
		pw_port_resource_param(resource, seq, id, index, next, param);
	}
	return 0;
}

static void emit_params(struct pw_impl_port *port, uint32_t *changed_ids, uint32_t n_changed_ids)
{
	uint32_t i;
	int res;

	if (port->global == NULL)
		return;

	pw_log_debug("%p: emit %d params", port, n_changed_ids);

	for (i = 0; i < n_changed_ids; i++) {
		struct pw_resource *resource;
		int subscribed = 0;

		pw_log_debug("%p: emit param %d/%d: %d", port, i, n_changed_ids,
				changed_ids[i]);

		pw_impl_port_emit_param_changed(port, changed_ids[i]);

		/* first check if anyone is subscribed */
		spa_list_for_each(resource, &port->global->resource_list, link) {
			if ((subscribed = resource_is_subscribed(resource, changed_ids[i])))
				break;
		}
		if (!subscribed)
			continue;

		if ((res = pw_impl_port_for_each_param(port, 1, changed_ids[i], 0, UINT32_MAX,
					NULL, notify_param, port)) < 0) {
			pw_log_error("%p: error %d (%s)", port, res, spa_strerror(res));
		}
	}
}

static int check_param_io(void *data, int seq, uint32_t id,
		uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct pw_impl_port *port = data;
	struct pw_impl_node *node = port->node;
	uint32_t pid, psize;

	if (spa_pod_parse_object(param,
			SPA_TYPE_OBJECT_ParamIO, NULL,
			SPA_PARAM_IO_id,   SPA_POD_Id(&pid),
			SPA_PARAM_IO_size, SPA_POD_Int(&psize)) < 0)
		return 0;

	pw_log_debug("%p: got io id:%d (%s)", port, pid,
			spa_debug_type_find_name(spa_type_io, pid));

	switch (pid) {
	case SPA_IO_Control:
	case SPA_IO_Notify:
		pw_control_new(node->context, port, pid, psize, 0);
		SPA_FLAG_SET(port->flags, PW_IMPL_PORT_FLAG_CONTROL);
		break;
	case SPA_IO_AsyncBuffers:
		SPA_FLAG_SET(port->flags, PW_IMPL_PORT_FLAG_ASYNC);
		SPA_FALLTHROUGH;
	case SPA_IO_Buffers:
		SPA_FLAG_SET(port->flags, PW_IMPL_PORT_FLAG_BUFFERS);
		break;
	default:
		break;
	}
	return 0;
}

static int process_capability_param(void *data, int seq,
		uint32_t id, uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct pw_impl_port *this = data;
	struct spa_param_dict_info info;
	struct spa_pod *old;

	if (id != SPA_PARAM_Capability || param == NULL)
		return -EINVAL;
	if (spa_param_dict_parse(param, &info, sizeof(info)) < 0)
		return 0;

	old = this->cap[this->direction];
	if (spa_param_dict_compare(old, param) == 0)
		return 0;

	pw_log_debug("port %p: got %s capability %p", this,
			pw_direction_as_string(this->direction), param);
	if (param)
		pw_log_pod(SPA_LOG_LEVEL_DEBUG, param);

	free(old);
	this->cap[this->direction] = spa_pod_copy(param);

	pw_impl_port_emit_capability_changed(this);

	return 0;
}

static int process_latency_param(void *data, int seq,
		uint32_t id, uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct pw_impl_port *this = data;
	struct spa_latency_info latency;

	if (id != SPA_PARAM_Latency || param == NULL)
		return -EINVAL;

	if (spa_latency_parse(param, &latency) < 0)
		return 0;
	if (spa_latency_info_compare(&this->latency[latency.direction], &latency) == 0)
		return 0;

	pw_log_debug("port %p: got %s latency %f-%f %d-%d %"PRIu64"-%"PRIu64, this,
			pw_direction_as_string(latency.direction),
			latency.min_quantum, latency.max_quantum,
			latency.min_rate, latency.max_rate,
			latency.min_ns, latency.max_ns);

	this->latency[latency.direction] = latency;
	if (latency.direction == this->direction)
		pw_impl_port_emit_latency_changed(this);

	return 0;
}
static int process_tag_param(void *data, int seq,
		uint32_t id, uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct pw_impl_port *this = data;
	struct spa_tag_info info;
	struct spa_pod *old;
	void *state = NULL;

	if (id != SPA_PARAM_Tag || param == NULL)
		return -EINVAL;
	if (spa_tag_parse(param, &info, &state) < 0)
		return 0;

	old = this->tag[info.direction];

	if (spa_tag_compare(old, param) == 0)
		return 0;

	pw_log_debug("port %p: got %s tag %p", this,
			pw_direction_as_string(info.direction), param);
	if (param)
		pw_log_pod(SPA_LOG_LEVEL_DEBUG, param);

	free(old);
	this->tag[info.direction] = spa_pod_copy(param);

	if (info.direction == this->direction)
		pw_impl_port_emit_tag_changed(this);

	return 0;
}

static void check_params(struct pw_impl_port *port)
{
	uint32_t i;
	for (i = 0; i < port->info.n_params; i++)
		port->info.params[i].user = 0;

	port->flags &= ~(PW_IMPL_PORT_FLAG_CONTROL |
			PW_IMPL_PORT_FLAG_ASYNC |
			PW_IMPL_PORT_FLAG_BUFFERS);

	pw_impl_port_for_each_param(port, 0, SPA_PARAM_IO, 0, 0, NULL, check_param_io, port);
	pw_impl_port_for_each_param(port, 0, SPA_PARAM_Capability, 0, 0, NULL, process_capability_param, port);
	pw_impl_port_for_each_param(port, 0, SPA_PARAM_Latency, 0, 0, NULL, process_latency_param, port);
	pw_impl_port_for_each_param(port, 0, SPA_PARAM_Tag, 0, 0, NULL, process_tag_param, port);
}

static void update_info(struct pw_impl_port *port, const struct spa_port_info *info)
{
	uint32_t changed_ids[MAX_PARAMS], n_changed_ids = 0;

	pw_log_debug("%p: %p flags:%08"PRIx64" change_mask:%08"PRIx64,
			port, info, info->flags, info->change_mask);

	if (info->change_mask & SPA_PORT_CHANGE_MASK_FLAGS) {
		port->spa_flags = info->flags;
	}
	if (info->change_mask & SPA_PORT_CHANGE_MASK_PROPS) {
		if (info->props) {
			update_properties(port, info->props, true);
		} else {
			pw_log_warn("%p: port PROPS update but no properties", port);
		}
	}
	if (info->change_mask & SPA_PORT_CHANGE_MASK_PARAMS) {
		uint32_t i;

		port->info.change_mask |= PW_PORT_CHANGE_MASK_PARAMS;
		port->info.n_params = SPA_MIN(info->n_params, SPA_N_ELEMENTS(port->params));

		for (i = 0; i < port->info.n_params; i++) {
			uint32_t id = info->params[i].id;

			pw_log_debug("%p: param %d id:%d (%s) %08x:%08x", port, i,
					id, spa_debug_type_find_name(spa_type_param, id),
					port->info.params[i].flags, info->params[i].flags);

			port->info.params[i].id = info->params[i].id;
			if (port->info.params[i].flags == info->params[i].flags)
				continue;

			pw_log_debug("%p: update param %d", port, id);
			port->info.params[i] = info->params[i];
			port->info.params[i].user = 0;

			if (info->params[i].flags & SPA_PARAM_INFO_READ)
				changed_ids[n_changed_ids++] = id;

			switch (id) {
			case SPA_PARAM_PeerCapability:
				port->have_peer_capability_param =
					SPA_FLAG_IS_SET(info->params[i].flags, SPA_PARAM_INFO_WRITE);
				break;
			case SPA_PARAM_Capability:
				if (port->node != NULL)
					pw_impl_port_for_each_param(port, 0, id, 0, UINT32_MAX,
							NULL, process_capability_param, port);
				break;
			case SPA_PARAM_Latency:
				port->have_latency_param =
					SPA_FLAG_IS_SET(info->params[i].flags, SPA_PARAM_INFO_WRITE);
				if (port->node != NULL)
					pw_impl_port_for_each_param(port, 0, id, 0, UINT32_MAX,
							NULL, process_latency_param, port);
				break;
			case SPA_PARAM_Tag:
				port->have_tag_param =
					SPA_FLAG_IS_SET(info->params[i].flags, SPA_PARAM_INFO_WRITE);
				if (port->node != NULL)
					pw_impl_port_for_each_param(port, 0, id, 0, UINT32_MAX,
							NULL, process_tag_param, port);
				break;
			default:
				break;
			}
		}
	}

	if (n_changed_ids > 0)
		emit_params(port, changed_ids, n_changed_ids);
}

SPA_EXPORT
struct pw_impl_port *pw_context_create_port(
		struct pw_context *context,
		enum pw_direction direction,
		uint32_t port_id,
		const struct spa_port_info *info,
		size_t user_data_size)
{
	struct impl *impl;
	struct pw_impl_port *this;
	struct pw_properties *properties;
	int res;

	impl = calloc(1, sizeof(struct impl) + user_data_size);
	if (impl == NULL)
		return NULL;

	spa_list_init(&impl->param_list);
	spa_list_init(&impl->pending_list);
	impl->cache_params = true;
	spa_list_init(&impl->rt.mix_list);

	this = &impl->this;

	pw_log_debug("%p: new %s %d", this,
			pw_direction_as_string(direction), port_id);

	if (info && info->change_mask & SPA_PORT_CHANGE_MASK_PROPS && info->props)
		properties = pw_properties_new_dict(info->props);
	else
		properties = pw_properties_new(NULL, NULL);

	if (properties == NULL) {
		res = -errno;
		goto error_no_mem;
	}
	pw_properties_setf(properties, PW_KEY_PORT_ID, "%u", port_id);

	if (info) {
		if (SPA_FLAG_IS_SET(info->flags, SPA_PORT_FLAG_PHYSICAL))
			pw_properties_set(properties, PW_KEY_PORT_PHYSICAL, "true");
		if (SPA_FLAG_IS_SET(info->flags, SPA_PORT_FLAG_TERMINAL))
			pw_properties_set(properties, PW_KEY_PORT_TERMINAL, "true");
		this->spa_flags = info->flags;
	}

	this->direction = direction;
	this->port_id = port_id;
	this->properties = properties;
	this->state = PW_IMPL_PORT_STATE_INIT;
	this->rt.io = SPA_IO_BUFFERS_INIT;

        if (user_data_size > 0)
		this->user_data = SPA_PTROFF(impl, sizeof(struct impl), void);

	this->info.direction = direction;
	this->info.params = this->params;
	this->info.change_mask = PW_PORT_CHANGE_MASK_PROPS;
	this->info.props = &this->properties->dict;

	spa_list_init(&this->links);
	spa_list_init(&this->mix_list);
	spa_list_init(&this->control_list[0]);
	spa_list_init(&this->control_list[1]);

	spa_hook_list_init(&this->listener_list);
	spa_hook_list_init(&impl->mix_hooks);

	pw_map_init(&this->mix_port_map, 64, 64);

	this->latency[SPA_DIRECTION_INPUT] = SPA_LATENCY_INFO(SPA_DIRECTION_INPUT);
	this->latency[SPA_DIRECTION_OUTPUT] = SPA_LATENCY_INFO(SPA_DIRECTION_OUTPUT);

	impl->mix_methods = (struct spa_node_methods) {
		SPA_VERSION_NODE_METHODS,
		.add_listener = mix_add_listener,
		.port_enum_params = mix_port_enum_params,
		.port_set_io = mix_port_set_io,
		.port_use_buffers = mix_port_use_buffers,
	};
	if (this->direction == PW_DIRECTION_INPUT) {
		impl->mix_methods.port_reuse_buffer = mix_reuse_buffer;
		impl->mix_methods.process = mix_process;
	}
	else {
		impl->mix_methods.port_reuse_buffer = tee_reuse_buffer;
		impl->mix_methods.process = tee_process;
	}

	impl->mix_node.iface = SPA_INTERFACE_INIT(
			SPA_TYPE_INTERFACE_Node,
			SPA_VERSION_NODE,
			&impl->mix_methods, impl);

	pw_impl_port_set_mix(this, NULL, 0);

	if (info)
		update_info(this, info);

	return this;

error_no_mem:
	pw_log_warn("%p: new failed", impl);
	free(impl);
	errno = -res;
	return NULL;
}

SPA_EXPORT
int pw_impl_port_set_mix(struct pw_impl_port *port, struct spa_node *node, uint32_t flags)
{
	struct impl *impl = SPA_CONTAINER_OF(port, struct impl, this);
	struct pw_impl_port_mix *mix;

	if (node == NULL) {
		node = &impl->mix_node;
		flags = 0;
	}

	pw_log_debug("%p: mix node %p->%p", port, port->mix, node);

	if (port->mix != NULL && port->mix != node) {
		spa_list_for_each(mix, &port->mix_list, link)
			spa_node_remove_port(port->mix, mix->port.direction, mix->port.port_id);

		spa_node_port_set_io(port->mix,
			     pw_direction_reverse(port->direction), 0,
			     SPA_IO_Buffers, NULL, 0);
	}

	if (port->mix_handle != NULL) {
		pw_unload_spa_handle(port->mix_handle);
		port->mix_handle = NULL;
	}

	port->mix_flags = flags;
	port->mix = node;

	if (port->mix && !port->destroying) {
		spa_list_for_each(mix, &port->mix_list, link)
			spa_node_add_port(port->mix, mix->port.direction, mix->port.port_id, NULL);

		if (port->node && port->node->rt.position) {
			spa_node_set_io(port->mix,
				     SPA_IO_Position,
				     port->node->rt.position,
				     sizeof(struct spa_io_position));
		}
		check_params(port);
	}
	return 0;
}

static int setup_mixer(struct pw_impl_port *port, const struct spa_pod *param)
{
	uint32_t media_type, media_subtype, n_items;
	int res;
	const char *fallback_lib, *factory_name, *str;
	struct spa_handle *handle;
	struct spa_dict_item items[5];
	char quantum_limit[16];
	void *iface;
	struct pw_context *context = port->node->context;

	if ((res = spa_format_parse(param, &media_type, &media_subtype)) < 0)
		goto invalid_format;

	pw_log_debug("%p/%p: parsed %s/%s", port->node, port,
			spa_debug_type_find_name(spa_type_media_type, media_type),
			spa_debug_type_find_name(spa_type_media_subtype, media_subtype));

	switch (media_type) {
	case SPA_MEDIA_TYPE_audio:
		switch (media_subtype) {
		case SPA_MEDIA_SUBTYPE_dsp:
		{
			struct spa_audio_info_dsp info;
			if ((res = spa_format_audio_dsp_parse(param, &info)) < 0)
				return res;

			if (info.format != SPA_AUDIO_FORMAT_DSP_F32)
				goto not_supported;

			fallback_lib = "audiomixer/libspa-audiomixer";
			factory_name = SPA_NAME_AUDIO_MIXER_DSP;
			break;
		}
		case SPA_MEDIA_SUBTYPE_raw:
			fallback_lib = "audiomixer/libspa-audiomixer";
			factory_name = SPA_NAME_AUDIO_MIXER;
			break;
		default:
			goto not_supported;
		}
		break;

	case SPA_MEDIA_TYPE_application:
		switch (media_subtype) {
		case SPA_MEDIA_SUBTYPE_control:
			fallback_lib = "control/libspa-control";
			factory_name = SPA_NAME_CONTROL_MIXER;
			break;
		default:
			goto not_supported;
		}
		break;

	default:
		goto not_supported;
	}

	n_items = 0;
	items[n_items++] = SPA_DICT_ITEM_INIT(SPA_KEY_LIBRARY_NAME, fallback_lib);
	spa_scnprintf(quantum_limit, sizeof(quantum_limit), "%u",
			context->settings.clock_quantum_limit);
	items[n_items++] = SPA_DICT_ITEM_INIT("clock.quantum-limit", quantum_limit);
	items[n_items++] = SPA_DICT_ITEM_INIT(PW_KEY_NODE_LOOP_NAME, port->node->data_loop->name);
	if ((str = pw_properties_get(port->properties, "control.ump")) != NULL)
		items[n_items++] = SPA_DICT_ITEM_INIT("control.ump", str);
	if ((str = pw_properties_get(port->properties, "fade.duration")) != NULL)
		items[n_items++] = SPA_DICT_ITEM_INIT("fade.duration", str);

	handle = pw_context_load_spa_handle(context, factory_name,
			&SPA_DICT_INIT(items, n_items));
	if (handle == NULL)
		goto load_failed;

	if ((res = spa_handle_get_interface(handle,
					SPA_TYPE_INTERFACE_Node, &iface)) < 0) {
		pw_unload_spa_handle(handle);
		goto interface_failed;
	}

	pw_log_debug("mix node %s (%s) handle:%p iface:%p", factory_name, fallback_lib,
			handle, iface);
	pw_impl_port_set_mix(port, (struct spa_node*)iface,
			PW_IMPL_PORT_MIX_FLAG_MULTI |
			PW_IMPL_PORT_MIX_FLAG_NEGOTIATE);
	port->mix_handle = handle;
	return 0;

invalid_format:
	pw_log_warn("%p: can't parse format: %s", port, spa_strerror(res));
	return res;
not_supported:
	pw_log_info("%p: mixer not supported for format %s/%s", port,
			spa_debug_type_find_name(spa_type_media_type, media_type),
			spa_debug_type_find_name(spa_type_media_subtype, media_subtype));
	return -ENOTSUP;
load_failed:
	res = -errno;
	pw_log_warn("%p: failed to load SPA handle for %s: %s", port,
			factory_name, spa_strerror(res));
	return res;
interface_failed:
	pw_log_warn("%p: failed to load SPA node interface: %s", port,
			spa_strerror(res));
	return res;
}

SPA_EXPORT
enum pw_direction pw_impl_port_get_direction(struct pw_impl_port *port)
{
	return port->direction;
}

SPA_EXPORT
uint32_t pw_impl_port_get_id(struct pw_impl_port *port)
{
	return port->port_id;
}

SPA_EXPORT
const struct pw_properties *pw_impl_port_get_properties(struct pw_impl_port *port)
{
	return port->properties;
}

SPA_EXPORT
int pw_impl_port_update_properties(struct pw_impl_port *port, const struct spa_dict *dict)
{
	int changed = update_properties(port, dict, false);
	emit_info_changed(port);
	return changed;
}

void pw_impl_port_update_info(struct pw_impl_port *port, const struct spa_port_info *info)
{
	update_info(port, info);
	emit_info_changed(port);
}

SPA_EXPORT
struct pw_impl_node *pw_impl_port_get_node(struct pw_impl_port *port)
{
	return port->node;
}

SPA_EXPORT
void pw_impl_port_add_listener(struct pw_impl_port *port,
			  struct spa_hook *listener,
			  const struct pw_impl_port_events *events,
			  void *data)
{
	spa_hook_list_append(&port->listener_list, listener, events, data);
}

SPA_EXPORT
const struct pw_port_info *pw_impl_port_get_info(struct pw_impl_port *port)
{
	return &port->info;
}

SPA_EXPORT
void * pw_impl_port_get_user_data(struct pw_impl_port *port)
{
	return port->user_data;
}

static int do_add_port(struct spa_loop *loop,
		       bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
        struct pw_impl_port *this = user_data;

	pw_log_trace("%p: add port, added:%d", this, this->rt.added);

	if (this->rt.added)
		return 0;

	if (this->direction == PW_DIRECTION_INPUT)
		spa_list_append(&this->node->rt.input_mix, &this->rt.node_link);
	else
		spa_list_append(&this->node->rt.output_mix, &this->rt.node_link);
	this->rt.added = true;

	return 0;
}

static int reply_param(void *data, int seq, uint32_t id,
		uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct resource_data *d = data;
	struct pw_resource *resource = d->resource;
	pw_log_debug("%p: resource %p reply param %u %u %u", d->port,
			resource, id, index, next);
	pw_port_resource_param(resource, seq, id, index, next, param);
	return 0;
}

static int port_enum_params(void *object, int seq, uint32_t id, uint32_t index, uint32_t num,
		const struct spa_pod *filter)
{
	struct resource_data *data = object;
	struct pw_resource *resource = data->resource;
	struct pw_impl_port *port = data->port;
	int res;

	pw_log_debug("%p: resource %p enum params seq:%d id:%d (%s) index:%u num:%u", port,
			resource, seq, id, spa_debug_type_find_name(spa_type_param, id),
			index, num);

	if ((res = pw_impl_port_for_each_param(port, seq, id, index, num, filter,
			reply_param, data)) < 0)
		pw_resource_errorf(resource, res,
				"enum params id:%d (%s) failed", id,
				spa_debug_type_find_name(spa_type_param, id));
	return res;
}

static int port_subscribe_params(void *object, uint32_t *ids, uint32_t n_ids)
{
	struct resource_data *data = object;
	struct pw_resource *resource = data->resource;
	uint32_t i;

	n_ids = SPA_MIN(n_ids, SPA_N_ELEMENTS(data->subscribe_ids));
	data->n_subscribe_ids = n_ids;

	for (i = 0; i < n_ids; i++) {
		data->subscribe_ids[i] = ids[i];
		pw_log_debug("%p: resource %p subscribe param id:%d (%s)", data->port,
				resource, ids[i],
				spa_debug_type_find_name(spa_type_param, ids[i]));
		port_enum_params(data, 1, ids[i], 0, UINT32_MAX, NULL);
	}
	return 0;
}

static const struct pw_port_methods port_methods = {
	PW_VERSION_PORT_METHODS,
	.subscribe_params = port_subscribe_params,
	.enum_params = port_enum_params
};

static void resource_destroy(void *data)
{
	struct resource_data *d = data;
	spa_hook_remove(&d->resource_listener);
	spa_hook_remove(&d->object_listener);
}

static const struct pw_resource_events resource_events = {
	PW_VERSION_RESOURCE_EVENTS,
	.destroy = resource_destroy,
};

static int
global_bind(void *object, struct pw_impl_client *client, uint32_t permissions,
	       uint32_t version, uint32_t id)
{
	struct pw_impl_port *this = object;
	struct pw_global *global = this->global;
	struct pw_resource *resource;
	struct resource_data *data;
	int res;

	resource = pw_resource_new(client, id, permissions, global->type, version, sizeof(*data));
	if (resource == NULL) {
		res = -errno;
		goto error_resource;
	}

	data = pw_resource_get_user_data(resource);
	data->port = this;
	data->resource = resource;

	pw_resource_add_listener(resource,
			&data->resource_listener,
			&resource_events, data);
	pw_resource_add_object_listener(resource,
			&data->object_listener,
			&port_methods, data);

	pw_log_debug("%p: bound to %d", this, resource->id);
	pw_global_add_resource(global, resource);

	this->info.change_mask = PW_PORT_CHANGE_MASK_ALL;
	pw_port_resource_info(resource, &this->info);
	this->info.change_mask = 0;
	return 0;

error_resource:
	pw_log_error("%p: can't create port resource: %m", this);
	return res;
}

static void global_destroy(void *data)
{
	struct pw_impl_port *port = data;
	spa_hook_remove(&port->global_listener);
	port->global = NULL;
	pw_impl_port_destroy(port);
}

static const struct pw_global_events global_events = {
	PW_VERSION_GLOBAL_EVENTS,
	.destroy = global_destroy,
};

int pw_impl_port_register(struct pw_impl_port *port,
		     struct pw_properties *properties)
{
	struct pw_impl_node *node = port->node;

	if (node == NULL || node->global == NULL)
		return -EIO;

	port->global = pw_global_new(node->context,
				PW_TYPE_INTERFACE_Port,
				PW_VERSION_PORT,
				PW_PORT_PERM_MASK,
				properties,
				global_bind,
				port);
	if (port->global == NULL)
		return -errno;

	pw_global_add_listener(port->global, &port->global_listener, &global_events, port);

	port->info.id = port->global->id;
	pw_properties_setf(port->properties, PW_KEY_NODE_ID, "%u", node->global->id);
	pw_properties_setf(port->properties, PW_KEY_OBJECT_ID, "%u", port->info.id);
	pw_properties_setf(port->properties, PW_KEY_OBJECT_SERIAL, "%"PRIu64,
			pw_global_get_serial(port->global));

	pw_global_update_keys(port->global, &port->properties->dict, global_keys);

	pw_impl_port_emit_initialized(port);

	return pw_global_register(port->global);
}

static void node_info_changed(void *data, const struct pw_node_info *info)
{
	struct pw_impl_port *port = data;
	if (info->change_mask & PW_NODE_CHANGE_MASK_PROPS) {
		if (check_properties(port) > 0) {
			port->info.change_mask |= PW_PORT_CHANGE_MASK_PROPS;
			emit_info_changed(port);
		}
	}

}
static const struct pw_impl_node_events node_events = {
	PW_VERSION_IMPL_NODE_EVENTS,
	.info_changed = node_info_changed,
};

SPA_EXPORT
int pw_impl_port_add(struct pw_impl_port *port, struct pw_impl_node *node)
{
	struct impl *impl = SPA_CONTAINER_OF(port, struct impl, this);
	uint32_t port_id = port->port_id;
	struct spa_list *ports;
	struct pw_map *portmap;
	struct pw_impl_port *find;
	const char *dir;
	bool is_control;
	int res;

	if (port->node != NULL)
		return -EEXIST;

	if (port->direction == PW_DIRECTION_INPUT) {
		ports = &node->input_ports;
		portmap = &node->input_port_map;
	} else {
		ports = &node->output_ports;
		portmap = &node->output_port_map;
	}

	find = pw_map_lookup(portmap, port_id);
	if (find != NULL)
		return -EEXIST;

	if ((res = pw_map_insert_at(portmap, port_id, port)) < 0)
		return res;

	port->node = node;
	pw_impl_node_add_listener(node, &impl->node_listener, &node_events, port);

	pw_impl_node_emit_port_init(node, port);

	check_params(port);

	check_properties(port);

	is_control = PW_IMPL_PORT_IS_CONTROL(port);
	if (is_control) {
		dir = port->direction == PW_DIRECTION_INPUT ?  "control" : "notify";
		pw_log_debug("%p: setting node control", port);
		pw_properties_set(port->properties, PW_KEY_PORT_CONTROL, "true");
	} else {
		dir = port->direction == PW_DIRECTION_INPUT ? "in" : "out";
		pw_log_debug("%p: setting mixer position io", port);
		spa_node_set_io(port->mix,
			     SPA_IO_Position,
			     node->rt.position,
			     sizeof(struct spa_io_position));
	}
	pw_properties_set(port->properties, PW_KEY_PORT_DIRECTION, dir);

	pw_log_debug("%p: %d add to node %p", port, port_id, node);

	spa_list_append(ports, &port->link);

	if (port->direction == PW_DIRECTION_INPUT) {
		node->info.n_input_ports++;
		node->info.change_mask |= PW_NODE_CHANGE_MASK_INPUT_PORTS;
	} else {
		node->info.n_output_ports++;
		node->info.change_mask |= PW_NODE_CHANGE_MASK_OUTPUT_PORTS;
	}

	if (node->global)
		pw_impl_port_register(port, NULL);

	if (port->state <= PW_IMPL_PORT_STATE_INIT)
		pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_CONFIGURE, 0, NULL);

	pw_impl_node_emit_port_added(node, port);
	emit_info_changed(port);

	return 0;
}

static int do_destroy_link(void *data, struct pw_impl_link *link)
{
	pw_impl_link_destroy(link);
	return 0;
}

static void pw_impl_port_unlink(struct pw_impl_port *port)
{
	struct pw_context *context;

	if (port->node == NULL)
		return;

	context = port->node->context;
	pw_context_freeze_recalc_graph(context);
	pw_impl_port_for_each_link(port, do_destroy_link, port);
	pw_context_thaw_recalc_graph(context, "port unlink");
}

static int do_remove_port(struct spa_loop *loop,
			  bool async, uint32_t seq, const void *data, size_t size, void *user_data)
{
	struct pw_impl_port *this = user_data;

	pw_log_trace("%p: remove port, added:%d", this, this->rt.added);
	if (this->rt.added) {
		spa_list_remove(&this->rt.node_link);
		this->rt.added = false;
	}

	return 0;
}

static void pw_impl_port_remove(struct pw_impl_port *port)
{
	struct impl *impl = SPA_CONTAINER_OF(port, struct impl, this);
	struct pw_impl_node *node = port->node;
	int res;

	if (node == NULL)
		return;

	pw_log_debug("%p: remove", port);

	pw_loop_locked(node->data_loop, do_remove_port, SPA_ID_INVALID, NULL, 0, port);

	if (SPA_FLAG_IS_SET(port->flags, PW_IMPL_PORT_FLAG_TO_REMOVE)) {
		if ((res = spa_node_remove_port(node->node, port->direction, port->port_id)) < 0)
			pw_log_warn("%p: can't remove: %s", port, spa_strerror(res));
	}

	if (port->direction == PW_DIRECTION_INPUT) {
		if ((res = pw_map_insert_at(&node->input_port_map, port->port_id, NULL)) < 0)
			pw_log_warn("%p: can't remove input port: %s", port, spa_strerror(res));
		node->info.n_input_ports--;
	} else {
		if ((res = pw_map_insert_at(&node->output_port_map, port->port_id, NULL)) < 0)
			pw_log_warn("%p: can't remove output port: %s", port, spa_strerror(res));
		node->info.n_output_ports--;
	}

	pw_impl_port_set_mix(port, NULL, 0);

	spa_list_remove(&port->link);
	pw_impl_node_emit_port_removed(node, port);
	spa_hook_remove(&impl->node_listener);
	port->node = NULL;
}

void pw_impl_port_destroy(struct pw_impl_port *port)
{
	struct impl *impl = SPA_CONTAINER_OF(port, struct impl, this);
	struct pw_control *control;

	pw_log_debug("%p: destroy", port);

	port->destroying = true;
	pw_impl_port_emit_destroy(port);

	pw_impl_port_unlink(port);

	pw_log_debug("%p: control destroy", port);
	spa_list_consume(control, &port->control_list[0], port_link)
		pw_control_destroy(control);
	spa_list_consume(control, &port->control_list[1], port_link)
		pw_control_destroy(control);

	pw_impl_port_remove(port);

	if (port->global) {
		spa_hook_remove(&port->global_listener);
		pw_global_destroy(port->global);
	}

	pw_log_debug("%p: free", port);
	pw_impl_port_emit_free(port);

	spa_hook_list_clean(&port->listener_list);

	pw_buffers_clear(&port->buffers);
	pw_buffers_clear(&port->mix_buffers);
	free((void*)port->error);

	pw_param_clear(&impl->param_list, SPA_ID_INVALID);
	pw_param_clear(&impl->pending_list, SPA_ID_INVALID);
	free(port->tag[SPA_DIRECTION_INPUT]);
	free(port->tag[SPA_DIRECTION_OUTPUT]);
	free(port->cap[SPA_DIRECTION_INPUT]);
	free(port->cap[SPA_DIRECTION_OUTPUT]);
	free(impl->refcounts);

	pw_map_clear(&port->mix_port_map);

	pw_properties_free(port->properties);

	free(port);
}

void pw_impl_port_suspend(struct pw_impl_port *port)
{
	int res;
	if ((res = pw_impl_port_set_param(port, SPA_PARAM_Format, 0, NULL)) < 0)
		pw_log_warn("%p: error unset format: %s", port, spa_strerror(res));
	port->state = PW_IMPL_PORT_STATE_INIT;
	/* force CONFIGURE in case of async, use update_state to
	 * notify links so they can cancel pending work */
	pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_CONFIGURE, 0, NULL);
}

struct result_port_params_data {
	struct impl *impl;
	void *data;
	int (*callback) (void *data, int seq,
			uint32_t id, uint32_t index, uint32_t next,
			struct spa_pod *param);
	int seq;
	unsigned int cache:1;
};

static void result_port_params(void *data, int seq, int res, uint32_t type, const void *result)
{
	struct result_port_params_data *d = data;
	struct impl *impl = d->impl;
	switch (type) {
	case SPA_RESULT_TYPE_NODE_PARAMS:
	{
		const struct spa_result_node_params *r = result;
		if (d->seq == seq) {
			if (d->callback)
				d->callback(d->data, seq, r->id, r->index, r->next, r->param);
			if (d->cache)
				pw_param_add(&impl->pending_list, seq, r->id, r->param);
		}
		break;
	}
	default:
		break;
	}
}

int pw_impl_port_enum_param(struct pw_impl_port *port,
			   uint32_t param_id,
			   uint32_t *index,
			   const struct spa_pod *filter,
			   struct spa_pod **param,
			   struct spa_pod_builder *builder)
{
	struct impl *impl = SPA_CONTAINER_OF(port, struct impl, this);
	struct spa_param_info *pi;
	struct pw_param *p;
	uint32_t idx = 0;
	int res;

	pi = pw_param_info_find(port->info.params, port->info.n_params, param_id);
	if (pi == NULL)
		return -ENOENT;

	if (pi->user != 1) {
		/* fill the cache with one full enumeration; node errors such as
		 * -ENOENT for an unreadable param are returned as before */
		res = pw_impl_port_for_each_param(port, 0, param_id, 0, 0, NULL,
				NULL, NULL);
		if (res < 0)
			return res;
		if (pi->user != 1)
			return -EIO;
	}

	spa_list_for_each(p, &impl->param_list, link) {
		if (p->id != param_id)
			continue;

		if (idx++ < *index)
			continue;

		if (spa_pod_filter(builder, param, p->param, filter) >= 0) {
			pw_log_debug("%p: param %u", port, idx);
			*index = idx;
			return 1;
		}
	}
	return 0;
}

void pw_impl_port_invalidate_param(struct pw_impl_port *port, uint32_t param_id)
{
	struct spa_param_info *pi;

	pi = pw_param_info_find(port->info.params, port->info.n_params, param_id);
	if (pi != NULL)
		pi->user = 0;
}

int pw_impl_port_for_each_param(struct pw_impl_port *port,
			   int seq,
			   uint32_t param_id,
			   uint32_t index, uint32_t max,
			   const struct spa_pod *filter,
			   int (*callback) (void *data, int seq,
					    uint32_t id, uint32_t index, uint32_t next,
					    struct spa_pod *param),
			   void *data)
{
	int res;
	struct impl *impl = SPA_CONTAINER_OF(port, struct impl, this);
	struct result_port_params_data user_data = { impl, data, callback, seq, false };
	struct spa_hook listener;
	struct spa_param_info *pi;
	static const struct spa_node_events node_events = {
		SPA_VERSION_NODE_EVENTS,
		.result = result_port_params,
	};

	pi = pw_param_info_find(port->info.params, port->info.n_params, param_id);
	if (pi == NULL)
		return -ENOENT;

	if (max == 0)
		max = UINT32_MAX;

	pw_log_debug("%p: params id:%d (%s) index:%u max:%u cached:%d", port, param_id,
			spa_debug_type_find_name(spa_type_param, param_id),
			index, max, pi->user);

	if (pi->user == 1) {
		struct pw_param *p;
		uint8_t buffer[1024];
		struct spa_pod_dynamic_builder b;
	        struct spa_result_node_params result;
		uint32_t count = 0;

		result.id = param_id;
		result.next = 0;

		spa_list_for_each(p, &impl->param_list, link) {
			if (p->id != param_id)
				continue;

			result.index = result.next++;
			if (result.index < index)
				continue;

			spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 4096);

			if (spa_pod_filter(&b.b, &result.param, p->param, filter) >= 0) {
				pw_log_debug("%p: %d param %u", port, seq, result.index);
				result_port_params(&user_data, seq, 0, SPA_RESULT_TYPE_NODE_PARAMS, &result);
				count++;
			}
			spa_pod_dynamic_builder_clean(&b);

			if (count == max)
				break;
		}
		res = 0;
	} else {
		struct spa_node *qnode;
		uint32_t qport;

		user_data.cache = impl->cache_params &&
			(filter == NULL && index == 0 && max == UINT32_MAX);

		if (user_data.cache)
			pw_param_add(&impl->pending_list, seq, param_id, NULL);

		spa_zero(listener);
		switch (param_id) {
		case SPA_PARAM_IO:
			qnode = port->mix;
			qport = SPA_ID_INVALID;
			break;
		default:
			qnode = port->node->node;
			qport = port->port_id;
			break;
		}
		spa_node_add_listener(qnode, &listener, &node_events, &user_data);
		res = spa_node_port_enum_params(qnode, seq,
				port->direction, qport,
				param_id, index, max, filter);
		spa_hook_remove(&listener);

		if (user_data.cache) {
			if (SPA_RESULT_IS_OK(res) && !SPA_RESULT_IS_ASYNC(res)) {
				pw_param_update(&impl->param_list, &impl->pending_list, 0, NULL);
				pi->user = 1;
			}
			else {
				pw_param_clear(&impl->pending_list, SPA_ID_INVALID);
			}
		}
	}

	pw_log_debug("%p: res %d: (%s)", port, res, spa_strerror(res));
	return res;
}

struct param_filter {
	struct pw_impl_port *in_port;
	struct pw_impl_port *out_port;
	int seq;
	uint32_t in_param_id;
	uint32_t out_param_id;
	int (*callback) (void *data, int seq, uint32_t id, uint32_t index,
			uint32_t next, struct spa_pod *param);
	void *data;
	uint32_t n_params;
};

static int do_filter(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct param_filter *f = data;
	f->n_params++;
	return pw_impl_port_for_each_param(f->out_port, seq, f->out_param_id, 0, 0, param, f->callback, f->data);
}

int pw_impl_port_for_each_filtered_param(struct pw_impl_port *in_port,
				    struct pw_impl_port *out_port,
				    int seq,
				    uint32_t in_param_id,
				    uint32_t out_param_id,
				    const struct spa_pod *filter,
				    int (*callback) (void *data, int seq,
						     uint32_t id, uint32_t index, uint32_t next,
						     struct spa_pod *param),
				    void *data)
{
	int res;
	struct param_filter fd = { in_port, out_port, seq, in_param_id, out_param_id, callback, data, 0 };

	if ((res = pw_impl_port_for_each_param(in_port, seq, in_param_id, 0, 0, filter, do_filter, &fd)) < 0)
		return res;

	if (fd.n_params == 0)
		res = do_filter(&fd, seq, 0, 0, 0, NULL);

	return res;
}

int pw_impl_port_for_each_link(struct pw_impl_port *port,
			  int (*callback) (void *data, struct pw_impl_link *link),
			  void *data)
{
	struct pw_impl_link *l, *t;
	int res = 0;

	if (port->direction == PW_DIRECTION_OUTPUT) {
		spa_list_for_each_safe(l, t, &port->links, output_link)
			if ((res = callback(data, l)) != 0)
				break;
	} else {
		spa_list_for_each_safe(l, t, &port->links, input_link)
			if ((res = callback(data, l)) != 0)
				break;
	}
	return res;
}

int pw_impl_port_recalc_latency(struct pw_impl_port *port)
{
	struct pw_impl_link *l;
	struct spa_latency_info latency, *current, other_latency;
	struct pw_impl_port *other;
	struct spa_pod *param;
	struct spa_pod_builder b = { 0 };
	uint8_t buffer[1024];
	bool changed;
	int count = 0;

	if (port->destroying)
		return 0;

	/* given an output port, we calculate the total latency to the sinks or the input
	 * latency. */
	spa_latency_info_combine_start(&latency, SPA_DIRECTION_REVERSE(port->direction));

	if (port->direction == PW_DIRECTION_OUTPUT) {
		spa_list_for_each(l, &port->links, output_link) {
			other = l->input;
			if (other->ignore_latency) {
				pw_log_debug("port %d: peer %d: peer latency ignored",
						port->info.id, other->info.id);
				continue;
			}
			other_latency = other->latency[other->direction];
			if (l->async && other->node->driver_node != port->node) {
				/* we add 1 cycle delay from async links */
				other_latency.min_quantum++;
				other_latency.max_quantum++;
			}
			spa_latency_info_combine(&latency, &other_latency);

			pw_log_debug("port %d: peer %d: latency %f-%f %d-%d %"PRIu64"-%"PRIu64,
					port->info.id, other->info.id,
					latency.min_quantum, latency.max_quantum,
					latency.min_rate, latency.max_rate,
					latency.min_ns, latency.max_ns);
			count++;
		}
	} else {
		spa_list_for_each(l, &port->links, input_link) {
			other = l->output;
			if (other->ignore_latency) {
				pw_log_debug("port %d: peer %d: peer latency ignored",
						port->info.id, other->info.id);
				continue;
			}
			other_latency = other->latency[other->direction];
			if (l->async && other->node != port->node->driver_node) {
				/* we only add 1 cycle delay for async links that
				 * are not from our driver */
				other_latency.min_quantum++;
				other_latency.max_quantum++;
			}
			spa_latency_info_combine(&latency, &other_latency);

			pw_log_debug("port %d: peer %d: latency %f-%f %d-%d %"PRIu64"-%"PRIu64,
					port->info.id, other->info.id,
					latency.min_quantum, latency.max_quantum,
					latency.min_rate, latency.max_rate,
					latency.min_ns, latency.max_ns);
			count++;
		}
	}
	spa_latency_info_combine_finish(&latency);

	current = port->have_latency ? &port->latency[latency.direction] : NULL;
	if (current == NULL)
		changed = count > 0;
	else
		changed = spa_latency_info_compare(current, &latency) != 0;

	pw_log_debug("port %d: %s %s latency %f-%f %d-%d %"PRIu64"-%"PRIu64,
			port->info.id, changed ? "set" : "keep",
			pw_direction_as_string(latency.direction),
			latency.min_quantum, latency.max_quantum,
			latency.min_rate, latency.max_rate,
			latency.min_ns, latency.max_ns);

	if (!changed)
		return 0;

	port->latency[latency.direction] = latency;
	port->have_latency = count > 0;

	if (!port->have_latency_param)
		return 0;

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	param = port->have_latency ? spa_latency_build(&b, SPA_PARAM_Latency, &latency) : NULL;
	return pw_impl_port_set_param(port, SPA_PARAM_Latency, 0, param);
}

int pw_impl_port_recalc_tag(struct pw_impl_port *port)
{
	struct pw_impl_link *l;
	struct pw_impl_port *other;
	struct spa_pod *param, *tag, *old;
	struct spa_pod_dynamic_builder b = { 0 };
	struct spa_pod_frame f;
	struct spa_tag_info info;
	enum spa_direction direction;
	uint8_t buffer[1024];
	bool changed;

	if (port->destroying)
		return 0;

	direction = SPA_DIRECTION_REVERSE(port->direction);

	spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 4096);
	spa_tag_build_start(&b.b, &f, SPA_PARAM_Tag, direction);

	if (port->direction == PW_DIRECTION_OUTPUT) {
		spa_list_for_each(l, &port->links, output_link) {
			other = l->input;
			tag = other->tag[other->direction];
			if (tag) {
				void *state = NULL;
				while (spa_tag_parse(tag, &info, &state) == 1)
					spa_tag_build_add_info(&b.b, info.info);
			}
		}
	} else {
		spa_list_for_each(l, &port->links, input_link) {
			other = l->output;
			tag = other->tag[other->direction];
			if (tag) {
				void *state = NULL;
				while (spa_tag_parse(tag, &info, &state) == 1)
					spa_tag_build_add_info(&b.b, info.info);
			}
		}
	}
	param = spa_tag_build_end(&b.b, &f);

	old = port->tag[direction];

	changed = spa_tag_compare(old, param);

	pw_log_debug("port %d: %p %s %s tag %p",
			port->info.id, port, changed ? "set" : "keep",
			pw_direction_as_string(direction), param);

	if (changed) {
		free(old);
		port->tag[direction] = param ? spa_pod_copy(param) : NULL;
		if (param)
			pw_log_pod(SPA_LOG_LEVEL_DEBUG, param);
	}
	spa_pod_dynamic_builder_clean(&b);

	if (!changed)
		return 0;

	if (!port->have_tag_param)
		return 0;

	return pw_impl_port_set_param(port, SPA_PARAM_Tag, 0, port->tag[direction]);
}

int pw_impl_port_recalc_capability(struct pw_impl_port *port)
{
	struct pw_impl_link *l;
	struct pw_impl_port *other;
	struct spa_pod *param, *old;
	struct spa_pod_dynamic_builder b = { 0 };
	struct spa_pod_frame f;
	enum spa_direction direction;
	uint8_t buffer[1024];
	int count = 0;
	bool changed;

	if (port->destroying)
		return 0;

	direction = SPA_DIRECTION_REVERSE(port->direction);

	spa_pod_dynamic_builder_init(&b, buffer, sizeof(buffer), 4096);
	spa_peer_param_build_start(&b.b, &f, SPA_PARAM_PeerCapability);

	if (port->direction == PW_DIRECTION_OUTPUT) {
		spa_list_for_each(l, &port->links, output_link) {
			other = l->input;
			spa_peer_param_build_add_param(&b.b, other->info.id, other->cap[other->direction]);
			count++;
		}
	} else {
		spa_list_for_each(l, &port->links, input_link) {
			other = l->output;
			spa_peer_param_build_add_param(&b.b, other->info.id, other->cap[other->direction]);
			count++;
		}
	}
	param = count == 0 ? NULL : spa_peer_param_build_end(&b.b, &f);

	old = port->cap[direction];

	changed = spa_pod_memcmp(old, param);

	pw_log_debug("port %d: %p %s %s cap %p %d",
			port->info.id, port, changed ? "set" : "keep",
			pw_direction_as_string(direction), param, port->have_peer_capability_param);

	if (changed) {
		free(old);
		port->cap[direction] = param ? spa_pod_copy(param) : NULL;
		if (param)
			pw_log_pod(SPA_LOG_LEVEL_DEBUG, param);
	}
	spa_pod_dynamic_builder_clean(&b);

	if (!changed)
		return 0;

	if (!port->have_peer_capability_param)
		return 0;

	return pw_impl_port_set_param(port, SPA_PARAM_PeerCapability, 0, port->cap[direction]);
}

SPA_EXPORT
int pw_impl_port_is_linked(struct pw_impl_port *port)
{
	return spa_list_is_empty(&port->links) ? 0 : 1;
}

SPA_EXPORT
int pw_impl_port_set_param(struct pw_impl_port *port, uint32_t id, uint32_t flags,
		      const struct spa_pod *param)
{
	int res;
	struct pw_impl_node *node = port->node;

	pw_log_debug("%p: %d set param %d %p", port, port->state, id, param);

	if (id == SPA_PARAM_Format) {
		pw_loop_locked(node->data_loop, do_remove_port, SPA_ID_INVALID, NULL, 0, port);
		spa_node_port_set_io(node->node,
				port->direction, port->port_id,
				SPA_IO_Buffers, NULL, 0);
	}

	/* set parameter on node */
	res = spa_node_port_set_param(node->node,
			port->direction, port->port_id,
			id, flags, param);

	pw_log_debug("%p: %d set param on node %s.%d id:%d (%s): %d (%s)", port, port->state,
			pw_direction_as_string(port->direction), port->port_id, id,
			spa_debug_type_find_name(spa_type_param, id),
			res, res <= 0 ? spa_strerror(res) : "modified");

	/* set the parameters on all ports of the mixer node if possible */
	if (res >= 0) {
		struct pw_impl_port_mix *mix;

		if (port->direction == PW_DIRECTION_INPUT &&
		    id == SPA_PARAM_Format && param != NULL &&
		    !SPA_FLAG_IS_SET(port->flags, PW_IMPL_PORT_FLAG_NO_MIXER)) {
			if (setup_mixer(port, param) < 0)
				pw_log_debug("can't setup mixer");
		}

		spa_list_for_each(mix, &port->mix_list, link) {
			spa_node_port_set_param(port->mix,
				mix->port.direction, mix->port.port_id,
				id, flags, param);
		}
		spa_node_port_set_param(port->mix,
				pw_direction_reverse(port->direction), 0,
				id, flags, param);
	}

	if (id == SPA_PARAM_Format) {
		/* setting the format always destroys the negotiated buffers */
		if (port->direction == PW_DIRECTION_OUTPUT) {
			struct pw_impl_link *l;
			/* remove all buffers shared with an output port peer */
			spa_list_for_each(l, &port->links, output_link)
				pw_impl_port_use_buffers(l->input, &l->rt.in_mix, 0, NULL, 0);
		}
		pw_buffers_clear(&port->buffers);
		pw_buffers_clear(&port->mix_buffers);

		if (param == NULL || res < 0) {
			pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_CONFIGURE, 0, NULL);
		}
		else if (spa_pod_is_fixated(param) <= 0) {
			pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_CONFIGURE, 0, NULL);
			pw_impl_port_emit_param_changed(port, id);
		}
		else if (!SPA_RESULT_IS_ASYNC(res)) {
			pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_READY, 0, NULL);
		}
	}
	return res;
}

static int negotiate_mixer_buffers(struct pw_impl_port *port, uint32_t flags,
                struct spa_buffer **buffers, uint32_t n_buffers)
{
	int res, res2;
	struct pw_impl_node *node = port->node;
	struct pw_buffers mix_buffers;

	if (SPA_FLAG_IS_SET(port->mix_flags, PW_IMPL_PORT_MIX_FLAG_MIX_ONLY))
		return 0;

	spa_zero(mix_buffers);

	if (SPA_FLAG_IS_SET(port->mix_flags, PW_IMPL_PORT_MIX_FLAG_NEGOTIATE)) {
		int alloc_flags;

		alloc_flags = 0;
		if (SPA_FLAG_IS_SET(port->spa_flags, SPA_PORT_FLAG_DYNAMIC_DATA))
			alloc_flags |= PW_BUFFERS_FLAG_DYNAMIC;
		if (SPA_FLAG_IS_SET(node->spa_flags, SPA_NODE_FLAG_ASYNC))
			alloc_flags |= PW_BUFFERS_FLAG_ASYNC;
		if (SPA_FLAG_IS_SET(port->spa_flags, SPA_PORT_FLAG_CAN_ALLOC_BUFFERS)) {
			alloc_flags |= PW_BUFFERS_FLAG_NO_MEM;
			flags |= SPA_NODE_BUFFERS_FLAG_ALLOC;
		}

		pw_log_debug("%p: %s.%d negotiate %d buffers on node: %p flags:%08x",
				port, pw_direction_as_string(port->direction), port->port_id,
				n_buffers, node->node, alloc_flags);

		spa_node_port_set_io(node->node,
				port->direction, port->port_id,
				SPA_IO_Buffers, NULL, 0);
		pw_loop_locked(node->data_loop, do_remove_port, SPA_ID_INVALID, NULL, 0, port);

		if (n_buffers > 0) {
			if ((res = pw_buffers_negotiate(node->context, alloc_flags,
					port->mix, 0,
					node->node, port->port_id,
					&mix_buffers)) < 0) {
				pw_log_warn("%p: can't negotiate buffers: %s",
						port, spa_strerror(res));
				return res;
			}
			buffers = mix_buffers.buffers;
			n_buffers = mix_buffers.n_buffers;
			flags = 0;
		}
	}

	pw_log_debug("%p: %s.%d use %d buffers on node: %p",
			port, pw_direction_as_string(port->direction), port->port_id,
			n_buffers, node->node);

	res = spa_node_port_use_buffers(node->node,
			port->direction, port->port_id,
			flags, buffers, n_buffers);

	if (SPA_RESULT_IS_OK(res)) {
		pw_log_debug("%p mix %s.0 %p/%d", port,
				pw_direction_as_string(pw_direction_reverse(port->direction)),
				buffers, n_buffers);
		res2 = spa_node_port_use_buffers(port->mix,
			     pw_direction_reverse(port->direction), 0,
			     0, buffers, n_buffers);
		if (res2 < 0) {
			if (res2 != -ENOTSUP && n_buffers > 0) {
				pw_log_warn("%p: mix use buffers failed: %d (%s)",
						port, res2, spa_strerror(res2));
				if (mix_buffers.n_buffers)
					pw_buffers_clear(&mix_buffers);
				return res2;
			}
		}
	}
	if (mix_buffers.n_buffers) {
		pw_buffers_clear(&port->mix_buffers);
		port->mix_buffers = mix_buffers;
	}

	if (n_buffers > 0) {
		spa_node_port_set_io(node->node,
				port->direction, port->port_id,
				SPA_IO_Buffers,
				&port->rt.io, sizeof(port->rt.io));
		spa_node_port_set_io(port->mix,
				pw_direction_reverse(port->direction), 0,
				SPA_IO_Buffers,
				&port->rt.io, sizeof(port->rt.io));
		pw_loop_locked(node->data_loop, do_add_port, SPA_ID_INVALID, NULL, 0, port);
	}
	return res;
}


SPA_EXPORT
int pw_impl_port_use_buffers(struct pw_impl_port *port, struct pw_impl_port_mix *mix, uint32_t flags,
		struct spa_buffer **buffers, uint32_t n_buffers)
{
	int res = 0, res2;

	pw_log_debug("%p: mix %p %s:%d.%d: %d buffers flags:%d state:%d n_mix:%d", port, mix,
			pw_direction_as_string(port->direction), port->port_id, mix->port.port_id,
			n_buffers, flags, port->state, port->n_mix);

	if (n_buffers == 0 && port->state <= PW_IMPL_PORT_STATE_READY)
		return 0;

	if (n_buffers > 0 && port->state < PW_IMPL_PORT_STATE_READY)
		return -EIO;

	if (n_buffers == 0) {
		mix->have_buffers = false;
		if (port->n_mix == 1)
			pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_READY, 0, NULL);

		spa_node_port_set_io(port->mix,
				mix->port.direction, mix->port.port_id,
				SPA_IO_Buffers, NULL, 0);
	}

	/* first negotiate with the node, this makes it possible to let the
	 * node allocate buffer memory if needed */
	if (port->state == PW_IMPL_PORT_STATE_READY && !port->destroying) {
		res = negotiate_mixer_buffers(port, flags, buffers, n_buffers);

		if (res < 0) {
			pw_log_error("%p: negotiate buffers on node: %d (%s)",
				port, res, spa_strerror(res));
			pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_ERROR, res,
					strdup("can't negotiate buffers on port"));
		} else if (n_buffers > 0 && !SPA_RESULT_IS_ASYNC(res)) {
			pw_impl_port_update_state(port, PW_IMPL_PORT_STATE_PAUSED, 0, NULL);
		}
	}

	/* then use the buffers on the mixer */
	if (!SPA_FLAG_IS_SET(port->mix_flags, PW_IMPL_PORT_MIX_FLAG_MIX_ONLY))
		flags &= ~SPA_NODE_BUFFERS_FLAG_ALLOC;

	pw_log_debug("%p mix %p %s.%d %p/%d", port, mix,
			pw_direction_as_string(mix->port.direction), mix->port.port_id,
			buffers, n_buffers);

	res2 = spa_node_port_use_buffers(port->mix,
			mix->port.direction, mix->port.port_id, flags,
			buffers, n_buffers);
	if (res2 < 0) {
		if (res2 != -ENOTSUP && n_buffers > 0) {
			pw_log_warn("%p: mix use buffers failed: %d (%s)",
					port, res2, spa_strerror(res2));
			return res2;
		}
	}
	else if (SPA_RESULT_IS_ASYNC(res2))
		res = res2;

	return res;
}
