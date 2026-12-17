/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2020 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include "manager.h"
#include "collect.h"

#include <spa/pod/iter.h>
#include <spa/pod/parser.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>
#include <pipewire/extensions/metadata.h>

#include "log.h"
#include "defs.h"
#include "module-protocol-pulse/server.h"

#define manager_emit_sync(m) spa_hook_list_call(&(m)->hooks, struct pw_manager_events, sync, 0)
#define manager_emit_added(m,o) spa_hook_list_call(&(m)->hooks, struct pw_manager_events, added, 0, o)
#define manager_emit_updated(m,o) spa_hook_list_call(&(m)->hooks, struct pw_manager_events, updated, 0, o)
#define manager_emit_removed(m,o) spa_hook_list_call(&(m)->hooks, struct pw_manager_events, removed, 0, o)
#define manager_emit_metadata(m,o,s,k,t,v) spa_hook_list_call(&(m)->hooks, struct pw_manager_events, metadata,0,o,s,k,t,v)
#define manager_emit_disconnect(m) spa_hook_list_call(&(m)->hooks, struct pw_manager_events, disconnect, 0)
#define manager_emit_object_data_timeout(m,o,k) spa_hook_list_call(&(m)->hooks, struct pw_manager_events, object_data_timeout,0,o,k)

struct object;

struct manager {
	struct pw_manager this;

	struct pw_loop *loop;
	struct pw_timer_queue *timer_queue;

	struct spa_hook core_listener;
	struct spa_hook registry_listener;
	int sync_seq;

	struct spa_hook_list hooks;

	uint32_t n_objects;
	struct spa_list object_list;
};

struct object_info {
	const char *type;
	uint32_t version;
	const void *events;
	void (*init) (struct object *object);
	void (*update_children) (struct object *object);
	void (*destroy) (struct object *object);
};

struct object_data {
	struct spa_list link;
	struct object *object;
	const char *key;
	size_t size;
	struct pw_timer timer;
};

struct object {
	struct pw_manager_object this;

	struct manager *manager;
	struct object *parent;
	struct spa_list link;           /**< link in manager object_list or parent child_list  */
	struct spa_list child_list;

	const struct object_info *object_info;

	void *info;
	unsigned int creating:1;
	unsigned int initializing:1;
	unsigned int removing:1;

	struct spa_param_info *params;
	uint32_t n_params;
	uint32_t changed;
	struct spa_list pending_list;
	struct spa_list param_list;

	struct pw_proxy *proxy;
	struct spa_hook proxy_listener;
	struct spa_hook object_listener;

	struct spa_list data_list;
};

static struct object *alloc_object(struct manager *m, uint32_t id,
		uint32_t permissions, const char *type, uint32_t version,
		const struct spa_dict *props);

static int core_sync(struct manager *m)
{
	m->sync_seq = pw_core_sync(m->this.core, PW_ID_CORE, m->sync_seq);
	pw_log_debug("sync start %u", m->sync_seq);
	return m->sync_seq;
}

static uint32_t clear_params(struct spa_list *param_list, uint32_t id)
{
	struct pw_manager_param *p, *t;
	uint32_t count = 0;

	spa_list_for_each_safe(p, t, param_list, link) {
		if (id == SPA_ID_INVALID || p->id == id) {
			spa_list_remove(&p->link);
			free(p);
			count++;
		}
	}
	return count;
}

static struct pw_manager_param *add_param(struct spa_list *params,
		int seq, uint32_t id, const struct spa_pod *param)
{
	struct pw_manager_param *p;

	if (id == SPA_ID_INVALID) {
		if (param == NULL || !spa_pod_is_object(param)) {
			errno = EINVAL;
			return NULL;
		}
		id = SPA_POD_OBJECT_ID(param);
	}

	p = malloc(sizeof(*p) + (param != NULL ? SPA_POD_SIZE(param) : 0));
	if (p == NULL)
		return NULL;

	p->id = id;
	p->seq = seq;
	if (param != NULL) {
		p->param = SPA_PTROFF(p, sizeof(*p), struct spa_pod);
		memcpy(p->param, param, SPA_POD_SIZE(param));
	} else {
		clear_params(params, id);
		p->param = NULL;
	}
	spa_list_append(params, &p->link);

	return p;
}

static bool has_param(struct spa_list *param_list, struct pw_manager_param *p)
{
	struct pw_manager_param *t;
	if (p->param == NULL)
		return false;
	spa_list_for_each(t, param_list, link) {
		if (p->id == t->id &&
		   SPA_POD_SIZE(p->param) == SPA_POD_SIZE(t->param) &&
		   memcmp(p->param, t->param, SPA_POD_SIZE(p->param)) == 0)
			return true;
	}
	return false;
}

static struct object *find_object_by_id(struct manager *m, uint32_t id)
{
	struct object *o;
	spa_list_for_each(o, &m->object_list, link) {
		if (o->this.id == id)
			return o;
	}
	return NULL;
}

static void object_update_params(struct object *o)
{
	struct pw_manager_param *p, *t;
	uint32_t i;

	for (i = 0; i < o->n_params; i++) {
		spa_list_for_each_safe(p, t, &o->pending_list, link) {
			if (p->id == o->params[i].id &&
			    p->seq != o->params[i].seq &&
			    p->param != NULL) {
				spa_list_remove(&p->link);
				free(p);
			}
		}
	}

	spa_list_consume(p, &o->pending_list, link) {
		spa_list_remove(&p->link);
		if (p->param == NULL) {
			clear_params(&o->param_list, p->id);
			free(p);
		} else {
			spa_list_append(&o->param_list, &p->link);
		}
	}
}
static void object_reset_params(struct object *o)
{
	uint32_t i;
	for (i = 0; i < o->n_params; i++)
		o->params[i].user = 0;
}

static void object_data_free(struct object_data *d)
{
	spa_list_remove(&d->link);
	pw_timer_queue_cancel(&d->timer);
	free(d);
}

static void object_destroy(struct object *o)
{
	struct manager *m = o->manager;
	struct object_data *d;
	struct object *c;

	spa_list_remove(&o->link);
	m->n_objects--;
	spa_list_consume(c, &o->child_list, link)
		object_destroy(c);
	if (o->proxy)
		pw_proxy_destroy(o->proxy);
	pw_properties_free(o->this.props);
	if (o->this.message_object_path)
		free(o->this.message_object_path);
	clear_params(&o->param_list, SPA_ID_INVALID);
	clear_params(&o->pending_list, SPA_ID_INVALID);
	spa_list_consume(d, &o->data_list, link)
		object_data_free(d);
	free(o);
}

/* core */
static void core_event_info(void *data, const struct pw_core_info *info)
{
	struct object *o = data;
	int changed = 0;

	pw_log_debug("object %p: id:%d change-mask:%08"PRIx64, o, o->this.id, info->change_mask);

	info = o->info = pw_core_info_merge(o->info, info, o->changed == 0);
	if (info == NULL)
		return;

	if (info->change_mask & PW_CORE_CHANGE_MASK_PROPS) {
		pw_properties_update(o->this.props, info->props);
		changed++;
	}
	if (changed) {
		o->changed += changed;
		core_sync(o->manager);
	}
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.info = core_event_info,
};

static void core_destroy(struct object *o)
{
	if (o->info) {
		pw_core_info_free(o->info);
		o->info = NULL;
	}
}

static const struct object_info core_info = {
	.type = PW_TYPE_INTERFACE_Core,
	.version = PW_VERSION_CORE,
	.events = &core_events,
	.destroy = core_destroy,
};

/* client */
static void client_event_info(void *data, const struct pw_client_info *info)
{
	struct object *o = data;
	int changed = 0;

	pw_log_debug("object %p: id:%d change-mask:%08"PRIx64, o, o->this.id, info->change_mask);

	info = o->info = pw_client_info_merge(o->info, info, o->changed == 0);
	if (info == NULL)
		return;

	if (info->change_mask & PW_CLIENT_CHANGE_MASK_PROPS) {
		pw_properties_update(o->this.props, info->props);
		changed++;
	}

	if (changed) {
		o->changed += changed;
		core_sync(o->manager);
	}
}

static const struct pw_client_events client_events = {
	PW_VERSION_CLIENT_EVENTS,
	.info = client_event_info,
};

static void client_destroy(struct object *o)
{
	if (o->info) {
		pw_client_info_free(o->info);
		o->info = NULL;
	}
}

static const struct object_info client_info = {
	.type = PW_TYPE_INTERFACE_Client,
	.version = PW_VERSION_CLIENT,
	.events = &client_events,
	.destroy = client_destroy,
};

/* module */
static void module_event_info(void *data, const struct pw_module_info *info)
{
	struct object *o = data;
	int changed = 0;

	pw_log_debug("object %p: id:%d change-mask:%08"PRIx64, o, o->this.id, info->change_mask);

	info = o->info = pw_module_info_merge(o->info, info, o->changed == 0);
	if (info == NULL)
		return;

	if (info->change_mask & PW_MODULE_CHANGE_MASK_PROPS) {
		pw_properties_update(o->this.props, info->props);
		changed++;
	}

	if (changed) {
		o->changed += changed;
		core_sync(o->manager);
	}
}

static const struct pw_module_events module_events = {
	PW_VERSION_MODULE_EVENTS,
	.info = module_event_info,
};

static void module_destroy(struct object *o)
{
	if (o->info) {
		pw_module_info_free(o->info);
		o->info = NULL;
	}
}

const char *pw_manager_module_name(struct pw_manager_object *o)
{
	const struct pw_module_info *info = ((struct object*)o)->info;
	return info->name;
}
const char *pw_manager_module_args(struct pw_manager_object *o)
{
	const struct pw_module_info *info = ((struct object*)o)->info;
	return info->args;
}

static const struct object_info module_info = {
	.type = PW_TYPE_INTERFACE_Module,
	.version = PW_VERSION_MODULE,
	.events = &module_events,
	.destroy = module_destroy,
};

static bool card_is_hidden(const struct spa_dict *props)
{
	return spa_atob(spa_dict_lookup(props, "pulse.hide"));
}

/* device */
static void device_event_info(void *data, const struct pw_device_info *info)
{
	struct object *o = data;
	uint32_t i, changed = 0;
	bool enumerate = false;

	pw_log_debug("object %p: id:%d change-mask:%08"PRIx64, o, o->this.id, info->change_mask);

	info = o->info = pw_device_info_merge(o->info, info, o->changed == 0);
	if (info == NULL)
		return;

	o->n_params = info->n_params;
	o->params = info->params;

	if (info->change_mask & PW_DEVICE_CHANGE_MASK_PROPS) {
		bool was_card = pw_manager_object_is_card(&o->this);
		if (!o->creating && was_card && card_is_hidden(info->props))
			manager_emit_removed(o->manager, &o->this);
		pw_properties_update(o->this.props, info->props);
		if (!o->creating && !was_card && pw_manager_object_is_card(&o->this))
			manager_emit_added(o->manager, &o->this);
		changed++;
	}

	if (info->change_mask & PW_DEVICE_CHANGE_MASK_PARAMS) {
		for (i = 0; i < info->n_params; i++) {
			uint32_t id = info->params[i].id;
			int res;

			if (info->params[i].user == 0)
				continue;

			switch (id) {
			case SPA_PARAM_EnumProfile:
			case SPA_PARAM_Profile:
			case SPA_PARAM_EnumRoute:
				changed++;
				break;
			default:
				break;
			}

			enumerate = true;

			add_param(&o->pending_list, info->params[i].seq, id, NULL);
			if (!(info->params[i].flags & SPA_PARAM_INFO_READ))
				continue;

			res = pw_device_enum_params((struct pw_device*)o->proxy,
					++info->params[i].seq, id, 0, -1, NULL);
			if (SPA_RESULT_IS_ASYNC(res))
				info->params[i].seq = res;
		}
	}
	if (changed || enumerate) {
		o->changed += changed;
		core_sync(o->manager);
	}
}
static struct object *find_device(struct manager *m, uint32_t card_id, uint32_t device)
{
	struct object *o;

	spa_list_for_each(o, &m->object_list, link) {
		const char *str;

		if (!spa_streq(o->this.type, PW_TYPE_INTERFACE_Node))
			continue;

		if ((str = pw_properties_get(o->this.props, PW_KEY_DEVICE_ID)) != NULL &&
		    (uint32_t)atoi(str) == card_id &&
		    (str = pw_properties_get(o->this.props, "card.profile.device")) != NULL &&
		    (uint32_t)atoi(str) == device)
			return o;
	}
	return NULL;
}

static void device_event_param(void *data, int seq,
		uint32_t id, uint32_t index, uint32_t next,
		const struct spa_pod *param)
{
	struct object *o = data, *dev;
	struct manager *m = o->manager;
	struct pw_manager_param *p;

	p = add_param(&o->pending_list, seq, id, param);
	if (p == NULL)
		return;

	if ((id == SPA_PARAM_Route || id == SPA_PARAM_EnumRoute) &&
	    !has_param(&o->param_list, p)) {
		uint32_t idx, device;
		if (spa_pod_parse_object(param,
				SPA_TYPE_OBJECT_ParamRoute, NULL,
				SPA_PARAM_ROUTE_index, SPA_POD_Int(&idx),
				SPA_PARAM_ROUTE_device,  SPA_POD_Int(&device)) < 0)
			return;

		if ((dev = find_device(m, o->this.id, device)) != NULL) {
			dev->changed++;
			core_sync(o->manager);
		}
	}
}

static const struct pw_device_events device_events = {
	PW_VERSION_DEVICE_EVENTS,
	.info = device_event_info,
	.param = device_event_param,
};

static void device_destroy(struct object *o)
{
	if (o->info) {
		pw_device_info_free(o->info);
		o->info = NULL;
	}
}

static const struct object_info device_info = {
	.type = PW_TYPE_INTERFACE_Device,
	.version = PW_VERSION_DEVICE,
	.events = &device_events,
	.destroy = device_destroy,
};

/* node */
static void node_event_info(void *data, const struct pw_node_info *info)
{
	struct object *o = data;
	uint32_t i, changed = 0;
	bool enumerate = false;

	pw_log_debug("object %p: id:%d change-mask:%08"PRIx64, o, o->this.id, info->change_mask);

	info = o->info = pw_node_info_merge(o->info, info, o->changed == 0);
	if (info == NULL)
		return;

	o->n_params = info->n_params;
	o->params = info->params;

	if (info->change_mask & PW_NODE_CHANGE_MASK_STATE)
		changed++;

	if (info->change_mask & PW_NODE_CHANGE_MASK_PROPS) {
		pw_properties_update(o->this.props, info->props);
		changed++;
	}

	if (info->change_mask & PW_NODE_CHANGE_MASK_PARAMS) {
		for (i = 0; i < info->n_params; i++) {
			uint32_t id = info->params[i].id;
			int res;

			if (info->params[i].user == 0)
				continue;

			switch (id) {
			case SPA_PARAM_Props:
			case SPA_PARAM_PropInfo:
			case SPA_PARAM_EnumPortConfig:
			case SPA_PARAM_PortConfig:
			/* also emit changed for the Latency param because the stream might
			 * now be linked. FIXME, we should check if a new link is made for
			 * a stream and only emit a changed event in that case. */
			case SPA_PARAM_Latency:
				changed++;
				break;
			default:
				break;
			}

			enumerate = true;

			add_param(&o->pending_list, info->params[i].seq, id, NULL);
			if (!(info->params[i].flags & SPA_PARAM_INFO_READ))
				continue;

			res = pw_node_enum_params((struct pw_node*)o->proxy,
					++info->params[i].seq, id, 0, -1, NULL);
			if (SPA_RESULT_IS_ASYNC(res))
				info->params[i].seq = res;
		}
	}
	if (changed || enumerate) {
		o->changed += changed;
		core_sync(o->manager);
	}
}

static void node_event_param(void *data, int seq,
		uint32_t id, uint32_t index, uint32_t next,
		const struct spa_pod *param)
{
	struct object *o = data;
	add_param(&o->pending_list, seq, id, param);
}

static const struct pw_node_events node_events = {
	PW_VERSION_NODE_EVENTS,
	.info = node_event_info,
	.param = node_event_param,
};

static void node_destroy(struct object *o)
{
	if (o->info) {
		pw_node_info_free(o->info);
		o->info = NULL;
	}
	if (spa_streq(o->this.type, PW_TYPE_INTERFACE_NODE_Stream)) {
		free (o->this.u.stream.group);
		o->this.u.stream.group = NULL;
	}
}

static int stream_type_from_media_class(const struct spa_dict *props)
{
	const char *media_class;

	media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
	if (media_class == NULL)
		return PW_MANAGER_STREAM_TYPE_NONE;

	if (spa_streq(media_class, "Audio/Sink") ||
	    spa_streq(media_class, "Audio/Duplex"))
		return PW_MANAGER_STREAM_TYPE_SINK;
	if (spa_streq(media_class, "Audio/Source") ||
	    spa_streq(media_class, "Audio/Duplex") ||
	    spa_streq(media_class, "Audio/Source/Virtual"))
		return PW_MANAGER_STREAM_TYPE_SOURCE;
	if (spa_streq(media_class, "Stream/Output/Audio"))
		return PW_MANAGER_STREAM_TYPE_SINK_INPUT;
	if (spa_streq(media_class, "Stream/Input/Audio"))
		return PW_MANAGER_STREAM_TYPE_SOURCE_OUTPUT;
	else
		return PW_MANAGER_STREAM_TYPE_NONE;
}

static struct object *find_child_stream(struct object *o, const char *group)
{
	struct object *c;

	spa_list_for_each(c, &o->child_list, link) {
		if (spa_streq(group, c->this.u.stream.group))
			return c;
	}
	return NULL;
}

static int update_stream_props(struct object *o, const struct spa_dict *props)
{
	int res, changed = 0;
	const char *group_props = NULL, *str;
	const struct spa_dict_item *it;

        spa_dict_for_each(it, props) {
		if (spa_strstartswith(it->key, "stream.props.")) {
			if (spa_streq(o->this.u.stream.group, &it->key[13]))
				group_props = it->value;
			continue;
		}
		if ((res = pw_properties_set(o->this.props, it->key, it->value)) >= 0)
                        changed += res;
	}
	if (group_props != NULL) {
		changed += pw_properties_update_string(o->this.props,
				group_props, strlen(group_props));
	}
	if (o->this.u.stream.monitor) {
		pw_properties_set(o->this.props, PW_KEY_MEDIA_CLASS, "Audio/Source");
		pw_properties_set(o->this.props, PW_KEY_DEVICE_CLASS, "monitor");

		if ((str = pw_properties_get(o->this.props, PW_KEY_NODE_NAME)) == NULL)
			str = "unknown";
		pw_properties_setf(o->this.props, PW_KEY_NODE_NAME, "%s.monitor", str);
		if ((str = pw_properties_get(o->this.props, PW_KEY_NODE_DESCRIPTION)) == NULL)
			str = "Unknown";
		pw_properties_setf(o->this.props, PW_KEY_NODE_DESCRIPTION, "Monitor of %s", str);
	}
	return changed;
}

static void node_update_children(struct object *o)
{
	struct manager *m = o->manager;
	struct pw_node_info *info = o->info;
	struct spa_list *param_list = pw_manager_object_get_param_list(&o->this);
	struct pw_manager_param *p;

	spa_list_for_each(p, param_list, link) {
		enum spa_direction dir;
		enum spa_param_port_config_mode mode;
		bool monitor = false, control = false, valid = false;
		struct spa_pod *format = NULL;
		const char *group = NULL;
		struct object *c;

		if (p->id != SPA_PARAM_PortConfig)
			continue;

		o->initializing = false;

		if (spa_pod_parse_object(p->param,
				SPA_TYPE_OBJECT_ParamPortConfig, NULL,
				SPA_PARAM_PORT_CONFIG_direction,	SPA_POD_Id(&dir),
				SPA_PARAM_PORT_CONFIG_mode,		SPA_POD_Id(&mode),
				SPA_PARAM_PORT_CONFIG_monitor,		SPA_POD_OPT_Bool(&monitor),
				SPA_PARAM_PORT_CONFIG_control,		SPA_POD_OPT_Bool(&control),
				SPA_PARAM_PORT_CONFIG_format,		SPA_POD_OPT_Pod(&format),
				SPA_PARAM_PORT_CONFIG_group,		SPA_POD_OPT_String(&group)) < 0) {
			pw_log_error("%p: cannot parse PortConfig param", m);
			continue;
		}
		c = find_child_stream(o, group);
		if (c == NULL) {
			if ((c = alloc_object(m, o->this.id, o->this.permissions,
							PW_TYPE_INTERFACE_NODE_Stream, 0,
							NULL)) == NULL) {
				pw_log_error("can't alloc object for %u %s/%d: %m",
						o->this.id, o->this.type, o->this.version);
				continue;
			}
			c->parent = o;
			c->this.serial = o->this.serial;
			c->this.index = o->this.index;
			c->this.u.stream.monitor = false;
			c->this.u.stream.group = group ? strdup(group) : NULL;

			update_stream_props(c, &o->this.props->dict);

			c->this.u.stream.type = stream_type_from_media_class(&c->this.props->dict);
			spa_list_append(&o->child_list, &c->link);
			update_device_info(&m->this, &c->this, NULL, &valid);
			c->initializing = !valid;

			pw_log_debug("%p new %p group %s %d", o, c, group, c->this.u.stream.type);

			if (monitor && c->this.u.stream.type == PW_MANAGER_STREAM_TYPE_SINK) {
				if ((c = alloc_object(m, o->this.id, o->this.permissions,
								PW_TYPE_INTERFACE_NODE_Stream, 0,
								NULL)) == NULL) {
					pw_log_error("can't alloc object for %u %s/%d: %m",
							o->this.id, o->this.type, o->this.version);
					continue;
				}
				c->parent = o;
				c->this.serial = o->this.serial;
				c->this.index = o->this.index;
				c->this.u.stream.monitor = true;
				c->this.u.stream.group = group ? strdup(group) : NULL;

				update_stream_props(c, &o->this.props->dict);

				c->this.u.stream.type = PW_MANAGER_STREAM_TYPE_SOURCE;
				spa_list_append(&o->child_list, &c->link);
				update_device_info(&m->this, &c->this, NULL, &valid);
				c->initializing = !valid;
			}
		}
		else if (o->changed > 0) {
			int changed = 0;
			if (info->change_mask & PW_NODE_CHANGE_MASK_PROPS)
				changed += update_stream_props(c, info->props);
			changed += update_device_info(&m->this, &c->this, NULL, &valid);
			c->initializing = !valid;
			c->changed = changed;
		}
	}
}

int pw_manager_node_state(struct pw_manager_object *obj)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	const struct pw_node_info *info;
	while (o->parent)
		o = o->parent;
	info = o->info;
	return node_state(info->state);
}

static void node_init(struct object *object)
{
	object->initializing = true;
}

static const struct object_info node_info = {
	.type = PW_TYPE_INTERFACE_Node,
	.version = PW_VERSION_NODE,
	.events = &node_events,
	.update_children = node_update_children,
	.destroy = node_destroy,
	.init = node_init,
};

/* link */
static void link_init(struct object *object)
{
	struct object *o = object;
	struct manager *m = o->manager;
	o->creating = false;
	manager_emit_added(m, &o->this);
}

static const struct object_info link_info = {
	.type = PW_TYPE_INTERFACE_Link,
	.version = PW_VERSION_LINK,
	.init = link_init,
};

/* metadata */
static int metadata_property(void *data,
			uint32_t subject,
			const char *key,
			const char *type,
			const char *value)
{
	struct object *o = data;
	struct manager *m = o->manager;
	manager_emit_metadata(m, &o->this, subject, key, type, value);
	return 0;
}

static const struct pw_metadata_events metadata_events = {
	PW_VERSION_METADATA_EVENTS,
	.property = metadata_property,
};

static void metadata_init(struct object *object)
{
	struct object *o = object;
	struct manager *m = o->manager;
	o->creating = false;
	manager_emit_added(m, &o->this);
}

static const struct object_info metadata_info = {
	.type = PW_TYPE_INTERFACE_Metadata,
	.version = PW_VERSION_METADATA,
	.events = &metadata_events,
	.init = metadata_init,
};

static const struct object_info *objects[] =
{
	&core_info,
	&module_info,
	&client_info,
	&device_info,
	&node_info,
	&link_info,
	&metadata_info,
};

static const struct object_info *find_info(const char *type, uint32_t version)
{
	SPA_FOR_EACH_ELEMENT_VAR(objects, i) {
		if (spa_streq((*i)->type, type) &&
		    (*i)->version <= version)
			return *i;
	}
	return NULL;
}

static void
destroy_removed(void *data)
{
	struct object *o = data;
	pw_proxy_destroy(o->proxy);
}

static void
destroy_proxy(void *data)
{
	struct object *o = data;

	spa_assert(o->object_info);

	if (o->object_info->events)
		spa_hook_remove(&o->object_listener);
	spa_hook_remove(&o->proxy_listener);

	if (o->object_info->destroy)
                o->object_info->destroy(o);

        o->proxy = NULL;
}

static const struct pw_proxy_events proxy_events = {
        PW_VERSION_PROXY_EVENTS,
        .removed = destroy_removed,
        .destroy = destroy_proxy,
};

static struct object *alloc_object(struct manager *m, uint32_t id,
		uint32_t permissions, const char *type, uint32_t version,
		const struct spa_dict *props)
{
	struct object *o;
	const char *str;

	if ((o = calloc(1, sizeof(*o))) == NULL)
		return NULL;

	str = props ? spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL) : NULL;
	if (!spa_atou64(str, &o->this.serial, 0))
		o->this.serial = SPA_ID_INVALID;

	o->this.id = id;
	o->this.permissions = permissions;
	o->this.type = type;
	o->this.version = version;
	o->this.index = o->this.serial < (1ULL<<32) ? o->this.serial : SPA_ID_INVALID;
	o->this.props = props ? pw_properties_new_dict(props) : pw_properties_new(NULL, NULL);
	o->creating = true;
	spa_list_init(&o->param_list);
	spa_list_init(&o->pending_list);
	spa_list_init(&o->data_list);
	spa_list_init(&o->child_list);

	o->manager = m;

	return o;
}

static void registry_event_global(void *data, uint32_t id,
			uint32_t permissions, const char *type, uint32_t version,
			const struct spa_dict *props)
{
	struct manager *m = data;
	struct object *o;
	const struct object_info *object_info;
	struct pw_proxy *proxy;

	if ((object_info = find_info(type, version)) == NULL)
		return;

	if ((proxy = pw_registry_bind(m->this.registry,
			id, type, object_info->version, 0)) == NULL)
		return;

	if ((o = alloc_object(m, id, permissions, object_info->type, version, props)) == NULL) {
		pw_log_error("can't alloc object for %u %s/%d: %m", id, type, version);
		pw_proxy_destroy(proxy);
		return;
	}
	o->object_info = object_info;
	o->proxy = proxy;

	spa_list_append(&m->object_list, &o->link);
	m->n_objects++;

	if (object_info->events)
		pw_proxy_add_object_listener(proxy,
				&o->object_listener,
				o->object_info->events, o);
	pw_proxy_add_listener(proxy,
			&o->proxy_listener,
			&proxy_events, o);

	if (object_info->init)
		object_info->init(o);

	core_sync(m);
}

static void manager_do_emit_removed(struct manager *m, struct object *o)
{
	struct object *c;

	o->removing = true;
	spa_list_for_each(c, &o->child_list, link) {
		c->removing = true;
		manager_do_emit_removed(m, c);
	}
	manager_emit_removed(m, &o->this);
}

static void registry_event_global_remove(void *data, uint32_t id)
{
	struct manager *m = data;
	struct object *o;

	if ((o = find_object_by_id(m, id)) == NULL)
		return;

	if (!o->creating)
		manager_do_emit_removed(m, o);

	object_destroy(o);
}

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = registry_event_global,
	.global_remove = registry_event_global_remove,
};

static void manager_do_emit(struct manager *m, struct object *o)
{
	struct object *c;

	if (o->object_info && o->object_info->update_children)
		o->object_info->update_children(o);

	if (o->creating) {
		if (!o->initializing) {
			o->creating = false;
			manager_emit_added(m, &o->this);
		}
	} else if (o->changed > 0) {
		manager_emit_updated(m, &o->this);
	}
	spa_list_for_each(c, &o->child_list, link)
		manager_do_emit(m, c);
	o->changed = 0;
}

static void on_core_done(void *data, uint32_t id, int seq)
{
	struct manager *m = data;
	struct object *o;

	if (id == PW_ID_CORE) {
		if (m->sync_seq != seq)
			return;

		pw_log_debug("sync end %u/%u", m->sync_seq, seq);

		manager_emit_sync(m);

		spa_list_for_each(o, &m->object_list, link)
			object_update_params(o);

		spa_list_for_each(o, &m->object_list, link) {
			manager_do_emit(m, o);
			object_reset_params(o);
		}
	}
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	struct manager *m = data;

	if (id == PW_ID_CORE && (res == -EPIPE || res == -EPROTO)) {
		pw_log_debug("connection error: %d, %s", res, message);
		manager_emit_disconnect(m);
	}
}

static const struct pw_core_events core_manager_events = {
	PW_VERSION_CORE_EVENTS,
	.done = on_core_done,
	.error = on_core_error
};

struct pw_manager *pw_manager_new(struct pw_core *core)
{
	struct manager *m;
	struct pw_context *context;

	m = calloc(1, sizeof(*m));
	if (m == NULL)
		return NULL;

	m->this.core = core;
	m->this.registry = pw_core_get_registry(m->this.core,
			PW_VERSION_REGISTRY, 0);
	if (m->this.registry == NULL) {
		free(m);
		return NULL;
	}

	context = pw_core_get_context(core);
	m->loop = pw_context_get_main_loop(context);
	m->timer_queue = pw_context_get_timer_queue(context);

	spa_hook_list_init(&m->hooks);

	spa_list_init(&m->object_list);

	pw_core_add_listener(m->this.core,
			&m->core_listener,
			&core_manager_events, m);
	pw_registry_add_listener(m->this.registry,
			&m->registry_listener,
			&registry_events, m);

	return &m->this;
}

void pw_manager_add_listener(struct pw_manager *manager,
		struct spa_hook *listener,
		const struct pw_manager_events *events, void *data)
{
	struct manager *m = SPA_CONTAINER_OF(manager, struct manager, this);
	spa_hook_list_append(&m->hooks, listener, events, data);
	core_sync(m);
}

int pw_manager_set_metadata(struct pw_manager *manager,
		struct pw_manager_object *metadata,
		uint32_t subject, const char *key, const char *type,
		const char *format, ...)
{
	struct manager *m = SPA_CONTAINER_OF(manager, struct manager, this);
	struct object *o = SPA_CONTAINER_OF(metadata, struct object, this);
	struct object *s;
	va_list args;
	char buf[1024];
	char *value;

	if ((s = find_object_by_id(m, subject)) == NULL)
		return -ENOENT;
	if (!SPA_FLAG_IS_SET(s->this.permissions, PW_PERM_M))
		return -EACCES;

	if (metadata == NULL)
		return -ENOTSUP;
	if (!SPA_FLAG_IS_SET(metadata->permissions, PW_PERM_W|PW_PERM_X))
		return -EACCES;
	if (o->proxy == NULL)
		return -ENOENT;

	if (type != NULL) {
		va_start(args, format);
		vsnprintf(buf, sizeof(buf), format, args);
		va_end(args);
		value = buf;
	} else {
		spa_assert(format == NULL);
		value = NULL;
	}

	pw_metadata_set_property((struct pw_metadata*)o->proxy,
			subject, key, type, value);
	return 0;
}

static int manager_callback(struct manager *m,
		struct object *o,
		int (*callback) (void *data, struct pw_manager_object *object),
		void *data)
{
	struct object *c;
	int res;

	if (o->creating || o->removing)
		return 0;
	if ((res = callback(data, &o->this)) != 0)
		return res;

	spa_list_for_each(c, &o->child_list, link)
		if ((res = manager_callback(m, c, callback, data)) != 0)
			return res;
	return 0;
}

int pw_manager_for_each_object(struct pw_manager *manager,
		int (*callback) (void *data, struct pw_manager_object *object),
		void *data)
{
	struct manager *m = SPA_CONTAINER_OF(manager, struct manager, this);
	struct object *o;
	int res;

	spa_list_for_each(o, &m->object_list, link) {
		if ((res = manager_callback(m, o, callback, data)) != 0)
			return res;
	}
	return 0;
}

uint32_t pw_manager_id_to_index(struct pw_manager *manager, uint32_t id)
{
	struct manager *m = SPA_CONTAINER_OF(manager, struct manager, this);
	struct object *o;
	spa_list_for_each(o, &m->object_list, link) {
		if (o->this.id == id)
			return o->this.index;
	}
	return SPA_ID_INVALID;
}

void pw_manager_destroy(struct pw_manager *manager)
{
	struct manager *m = SPA_CONTAINER_OF(manager, struct manager, this);
	struct object *o;

	spa_hook_list_clean(&m->hooks);

	spa_hook_remove(&m->core_listener);

	spa_list_consume(o, &m->object_list, link)
		object_destroy(o);

	spa_hook_remove(&m->registry_listener);
	pw_proxy_destroy((struct pw_proxy*)m->this.registry);

	free(m);
}

uint32_t pw_manager_core_cookie(struct pw_manager *manager)
{
	struct manager *m = SPA_CONTAINER_OF(manager, struct manager, this);
	struct object *core;
	struct pw_core_info *info;

	core = find_object_by_id(m, PW_ID_CORE);
	if (core == NULL)
		return 0;

	if ((info = core->info) == NULL)
		return 0;

	return info->cookie;
}

static struct object_data *object_find_data(struct object *o, const char *key)
{
	struct object_data *d;
	spa_list_for_each(d, &o->data_list, link) {
		if (spa_streq(d->key, key))
			return d;
	}
	return NULL;
}

void *pw_manager_object_add_data(struct pw_manager_object *obj, const char *key, size_t size)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	struct object_data *d;

	d = object_find_data(o, key);
	if (d != NULL) {
		if (d->size == size)
			goto done;
		object_data_free(d);
	}

	d = calloc(1, sizeof(struct object_data) + size);
	if (d == NULL)
		return NULL;

	d->object = o;
	d->key = key;
	d->size = size;

	spa_list_append(&o->data_list, &d->link);

done:
	return SPA_PTROFF(d, sizeof(struct object_data), void);
}

static void object_data_timeout(void *data)
{
	struct object_data *d = data;
	struct object *o = d->object;
	struct manager *m = o->manager;

	pw_log_debug("manager:%p object id:%d data '%s' lifetime ends",
			m, o->this.id, d->key);

	manager_emit_object_data_timeout(m, &o->this, d->key);
}

void *pw_manager_object_add_temporary_data(struct pw_manager_object *obj, const char *key,
		size_t size, uint64_t lifetime_nsec)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	struct object_data *d;
	void *data;

	data = pw_manager_object_add_data(obj, key, size);
	if (data == NULL)
		return NULL;

	d = SPA_PTROFF(data, -sizeof(struct object_data), void);

	pw_timer_queue_add(o->manager->timer_queue, &d->timer, NULL,
			lifetime_nsec, object_data_timeout, d);

	return data;
}

void *pw_manager_object_get_data(struct pw_manager_object *obj, const char *id)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	struct object_data *d = object_find_data(o, id);

	return d ? SPA_PTROFF(d, sizeof(*d), void) : NULL;
}

struct pw_proxy *pw_manager_object_get_proxy(struct pw_manager_object *obj)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	while (o->parent)
		o = o->parent;
	return o->proxy;
}
struct spa_param_info *pw_manager_object_get_param_info(struct pw_manager_object *obj, uint32_t *n_params)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	while (o->parent)
		o = o->parent;
	*n_params = o->n_params;
	return o->params;
}

struct spa_list *pw_manager_object_get_param_list(struct pw_manager_object *obj)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	while (o->parent)
		o = o->parent;
	return &o->param_list;
}

int pw_manager_sync(struct pw_manager *manager)
{
	struct manager *m = SPA_CONTAINER_OF(manager, struct manager, this);
	return core_sync(m);
}

bool pw_manager_object_is_client(struct pw_manager_object *o)
{
	return spa_streq(o->type, PW_TYPE_INTERFACE_Client);
}

bool pw_manager_object_is_module(struct pw_manager_object *o)
{
	return spa_streq(o->type, PW_TYPE_INTERFACE_Module);
}

bool pw_manager_object_is_card(struct pw_manager_object *o)
{
	const char *str;
	return spa_streq(o->type, PW_TYPE_INTERFACE_Device) &&
		(str = pw_properties_get(o->props, PW_KEY_MEDIA_CLASS)) != NULL &&
		spa_streq(str, "Audio/Device") && !card_is_hidden(&o->props->dict);
}

static int manager_object_stream_type(struct pw_manager_object *o)
{
	if (spa_streq(o->type, PW_TYPE_INTERFACE_NODE_Stream))
		return o->u.stream.type;
	return PW_MANAGER_STREAM_TYPE_NONE;
}

bool pw_manager_object_is_sink(struct pw_manager_object *o)
{
	return manager_object_stream_type(o) == PW_MANAGER_STREAM_TYPE_SINK;
}

bool pw_manager_object_is_source(struct pw_manager_object *o)
{
	return manager_object_stream_type(o) == PW_MANAGER_STREAM_TYPE_SOURCE;
}

bool pw_manager_object_is_monitor(struct pw_manager_object *o)
{
	return manager_object_stream_type(o) == PW_MANAGER_STREAM_TYPE_SOURCE &&
		o->u.stream.monitor;
}

bool pw_manager_object_is_source_not_monitor(struct pw_manager_object *o)
{
	return manager_object_stream_type(o) == PW_MANAGER_STREAM_TYPE_SOURCE &&
		!o->u.stream.monitor;
}

bool pw_manager_object_is_virtual(struct pw_manager_object *o)
{
	const char *str;
	return spa_streq(o->type, PW_TYPE_INTERFACE_NODE_Stream) &&
		(str = pw_properties_get(o->props, PW_KEY_NODE_VIRTUAL)) != NULL &&
		pw_properties_parse_bool(str);
}

bool pw_manager_object_is_network(struct pw_manager_object *o)
{
	const char *str;
	return spa_streq(o->type, PW_TYPE_INTERFACE_NODE_Stream) &&
		(str = pw_properties_get(o->props, PW_KEY_NODE_NETWORK)) != NULL &&
		pw_properties_parse_bool(str);
}

bool pw_manager_object_is_sink_input(struct pw_manager_object *o)
{
	return manager_object_stream_type(o) == PW_MANAGER_STREAM_TYPE_SINK_INPUT;
}

bool pw_manager_object_is_source_output(struct pw_manager_object *o)
{
	return manager_object_stream_type(o) == PW_MANAGER_STREAM_TYPE_SOURCE_OUTPUT;
}

bool pw_manager_object_is_recordable(struct pw_manager_object *o)
{
	return pw_manager_object_is_source(o) || pw_manager_object_is_sink_input(o);
}

bool pw_manager_object_is_link(struct pw_manager_object *o)
{
	return spa_streq(o->type, PW_TYPE_INTERFACE_Link);
}

struct pw_manager_object *pw_manager_sink_get_monitor(struct pw_manager_object *obj)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	struct object *p, *c;
	if ((p = o->parent) != NULL) {
		spa_list_for_each(c, &p->child_list, link) {
			if (pw_manager_object_is_source(&c->this))
				return &c->this;
		}
	}
	return NULL;
}
struct pw_manager_object *pw_manager_monitor_get_sink(struct pw_manager_object *obj)
{
	struct object *o = SPA_CONTAINER_OF(obj, struct object, this);
	struct object *p, *c;
	if ((p = o->parent) != NULL) {
		spa_list_for_each(c, &p->child_list, link) {
			if (pw_manager_object_is_sink(&c->this))
				return &c->this;
		}
	}
	return NULL;
}
