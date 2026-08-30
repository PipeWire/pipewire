/* Spa BlueZ telephony HFP audio backend */
/* SPDX-FileCopyrightText: Copyright © 2026 Collabora */
/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <sys/socket.h>

#include <dbus/dbus.h>

#include <spa/support/log.h>
#include <spa/support/loop.h>
#include <spa/support/dbus.h>
#include <spa/support/plugin.h>
#include <spa/utils/string.h>
#include <spa/utils/type.h>
#include <spa/utils/result.h>
#include <spa/utils/list.h>
#include <spa/param/audio/raw.h>
#include <spa-private/dbus-helpers.h>

#include "defs.h"
#include "media-codecs.h"
#include "hfp-codec-caps.h"

SPA_LOG_TOPIC_DEFINE_STATIC(log_topic, "spa.bluez5.bluez-telephony");
#undef SPA_LOG_TOPIC_DEFAULT
#define SPA_LOG_TOPIC_DEFAULT &log_topic

#define TELEPHONY_ENDPOINT_MANAGER_PATH "/MediaEndpointTelephony"
#define TELEPHONY_ENDPOINT_PATH_CVSD    TELEPHONY_ENDPOINT_MANAGER_PATH "/CVSD"
#define TELEPHONY_ENDPOINT_PATH_MSBC    TELEPHONY_ENDPOINT_MANAGER_PATH "/MSBC"
#define TELEPHONY_ENDPOINT_PATH_LC3SWB  TELEPHONY_ENDPOINT_MANAGER_PATH "/LC3SWB"

struct impl {
	struct spa_bt_backend this;

	struct spa_bt_monitor *monitor;
	struct spa_log *log;
	struct spa_loop *main_loop;
	struct spa_system *main_system;
	struct spa_loop_utils *loop_utils;
	DBusConnection *conn;

	struct spa_list adapters;		/* struct adapter_app */
	struct spa_list remote_endpoints;	/* struct remote_endpoint */

	DBusPendingCall *scan_pending;

	const struct spa_bt_quirks *quirks;

	unsigned int active:1;			/* profiles registered (active backend) */
	unsigned int filters_added:1;
	unsigned int endpoints_registered:1;
};

struct adapter_app {
	struct spa_list link;
	struct impl *backend;
	char *path;
	bool registered;
	DBusPendingCall *pending;
};

struct remote_endpoint {
	struct spa_list link;
	struct impl *backend;
	char *path;
	struct spa_bt_device *device;
	uint8_t codec_id;
	DBusPendingCall *pending;
};

struct transport_data {
	struct spa_source sco_source;
};

static const char *endpoint_path_for_codec(uint8_t codec_id)
{
	switch (codec_id) {
	case HFP_AUDIO_CODEC_CVSD:
		return TELEPHONY_ENDPOINT_PATH_CVSD;
	case HFP_AUDIO_CODEC_MSBC:
		return TELEPHONY_ENDPOINT_PATH_MSBC;
	case HFP_AUDIO_CODEC_LC3_SWB:
		return TELEPHONY_ENDPOINT_PATH_LC3SWB;
	default:
		return NULL;
	}
}

static uint8_t codec_for_endpoint_path(const char *path)
{
	if (spa_streq(path, TELEPHONY_ENDPOINT_PATH_CVSD))
		return HFP_AUDIO_CODEC_CVSD;
	if (spa_streq(path, TELEPHONY_ENDPOINT_PATH_MSBC))
		return HFP_AUDIO_CODEC_MSBC;
	if (spa_streq(path, TELEPHONY_ENDPOINT_PATH_LC3SWB))
		return HFP_AUDIO_CODEC_LC3_SWB;
	return 0;
}

/*
 * Check whether the adapter/device is known (via quirks and USB capability
 * probing) to actually support the wideband/super-wideband HFP codecs.
 * Mirrors the quirks and ALT1/ALT6 USB transport checks done by
 * backend-native.c's device_supports_codec().
 */
static bool device_supports_hfp_codec(struct impl *backend, struct spa_bt_device *device, uint8_t codec_id)
{
	bool alt6_ok = true, alt1_ok = true;
	uint32_t bt_features = SPA_BT_FEATURE_MSBC | SPA_BT_FEATURE_MSBC_ALT1 | SPA_BT_FEATURE_MSBC_ALT1_RTL;
	int res;

	if (codec_id == HFP_AUDIO_CODEC_CVSD)
		return true;

	if (device == NULL || device->adapter == NULL)
		return true;

	if (backend->quirks && spa_bt_quirks_get_features(backend->quirks, device->adapter, device, &bt_features) == 0) {
		alt1_ok = (bt_features & (SPA_BT_FEATURE_MSBC_ALT1 | SPA_BT_FEATURE_MSBC_ALT1_RTL));
		alt6_ok = (bt_features & SPA_BT_FEATURE_MSBC);
	}

	if (codec_id != HFP_AUDIO_CODEC_MSBC && codec_id != HFP_AUDIO_CODEC_LC3_SWB)
		return true;

	if (codec_id == HFP_AUDIO_CODEC_LC3_SWB) {
		/* LC3-SWB has same transport requirements as msbc. However,
		 * ALT1/ALT5 modes don't appear to work, seem to lose frame
		 * sync so output is garbled. */
		alt1_ok = false;
	}

	if (!alt6_ok && !alt1_ok)
		return false;

	res = spa_bt_adapter_has_msbc(device->adapter);
	if (res < 0) {
		spa_log_warn(backend->log,
				"adapter %s: failed to determine msbc/esco capability (%d)",
				device->adapter->path, res);
	} else if (res == 0) {
		spa_log_info(backend->log,
				"adapter %s: no msbc/esco transport",
				device->adapter->path);
		return false;
	}

	/* Check if USB ALT6 is really available on the device */
	if (device->adapter->bus_type == BUS_TYPE_USB && !alt1_ok && alt6_ok) {
#ifdef HAVE_LIBUSB
		if (device->adapter->source_id == SOURCE_ID_USB) {
			alt6_ok = spa_bt_adapter_has_usb_altsetting_6(backend->log,
					device->adapter->vendor_id, device->adapter->product_id);
		} else {
			alt6_ok = false;
		}
		if (!alt6_ok)
			spa_log_info(backend->log, "bluetooth host adapter does not support USB ALT6");
#else
		spa_log_info(backend->log,
			"compiled without libusb; can't check if bluetooth adapter has USB ALT6, assuming no");
		alt6_ok = false;
#endif
	}
	if (device->adapter->bus_type != BUS_TYPE_USB)
		alt1_ok = false;

	return alt6_ok || alt1_ok;
}

static void append_basic_variant_dict_entry(DBusMessageIter *dict, const char *key,
		int variant_type_int, const char *variant_type_str, void *variant)
{
	DBusMessageIter dict_entry_it, variant_it;
	dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &dict_entry_it);
	dbus_message_iter_append_basic(&dict_entry_it, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&dict_entry_it, DBUS_TYPE_VARIANT, variant_type_str, &variant_it);
	dbus_message_iter_append_basic(&variant_it, variant_type_int, variant);
	dbus_message_iter_close_container(&dict_entry_it, &variant_it);
	dbus_message_iter_close_container(dict, &dict_entry_it);
}

static void append_empty_array_variant_dict_entry(DBusMessageIter *dict, const char *key)
{
	DBusMessageIter dict_entry_it, variant_it, array_it;
	dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &dict_entry_it);
	dbus_message_iter_append_basic(&dict_entry_it, DBUS_TYPE_STRING, &key);
	dbus_message_iter_open_container(&dict_entry_it, DBUS_TYPE_VARIANT, "ay", &variant_it);
	dbus_message_iter_open_container(&variant_it, DBUS_TYPE_ARRAY, "y", &array_it);
	dbus_message_iter_close_container(&variant_it, &array_it);
	dbus_message_iter_close_container(&dict_entry_it, &variant_it);
	dbus_message_iter_close_container(dict, &dict_entry_it);
}

static struct adapter_app *adapter_app_find(struct impl *backend, const char *path)
{
	struct adapter_app *a;
	spa_list_for_each(a, &backend->adapters, link) {
		if (spa_streq(a->path, path))
			return a;
	}
	return NULL;
}

static void adapter_app_free(struct adapter_app *a)
{
	cancel_and_unref(&a->pending);
	spa_list_remove(&a->link);
	free(a->path);
	free(a);
}

static void configure_device(struct impl *backend, struct spa_bt_device *device);

static void register_application_reply(DBusPendingCall *pending, void *user_data)
{
	struct adapter_app *a = user_data;
	struct impl *backend = a->backend;
	struct remote_endpoint *ep;
	spa_autoptr(DBusMessage) r = steal_reply_and_unref(&a->pending);

	if (r == NULL)
		return;

	if (dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_ERROR) {
		spa_log_warn(backend->log, "RegisterApplication on %s failed: %s",
				a->path, dbus_message_get_error_name(r));
		return;
	}

	spa_log_debug(backend->log, "registered telephony media application on adapter %s", a->path);
	a->registered = true;

	/* Retry configuring any devices under this adapter that were waiting on us. */
	spa_list_for_each(ep, &backend->remote_endpoints, link) {
		if (ep->device && ep->device->adapter_path && spa_streq(ep->device->adapter_path, a->path))
			configure_device(backend, ep->device);
	}
}

static struct adapter_app *adapter_app_ensure(struct impl *backend, const char *path)
{
	struct adapter_app *a;
	spa_autoptr(DBusMessage) m = NULL;
	DBusMessageIter i, d;
	const char *object_manager_path = TELEPHONY_ENDPOINT_MANAGER_PATH;

	a = adapter_app_find(backend, path);
	if (a != NULL)
		return a;

	a = calloc(1, sizeof(struct adapter_app));
	if (a == NULL)
		return NULL;
	a->backend = backend;
	a->path = strdup(path);
	spa_list_append(&backend->adapters, &a->link);

	m = dbus_message_new_method_call(BLUEZ_SERVICE, path, BLUEZ_MEDIA_INTERFACE, "RegisterApplication");
	if (m == NULL)
		return a;

	dbus_message_iter_init_append(m, &i);
	dbus_message_iter_append_basic(&i, DBUS_TYPE_OBJECT_PATH, &object_manager_path);
	dbus_message_iter_open_container(&i, DBUS_TYPE_ARRAY, "{sv}", &d);
	dbus_message_iter_close_container(&i, &d);

	spa_log_debug(backend->log, "registering telephony media application on adapter %s", path);

	a->pending = send_with_reply(backend->conn, m, register_application_reply, a);
	if (!a->pending)
		spa_log_warn(backend->log, "failed to call RegisterApplication on %s", path);

	return a;
}

static void adapter_app_unregister(struct adapter_app *a)
{
	struct impl *backend = a->backend;
	spa_autoptr(DBusMessage) m = NULL;
	const char *object_manager_path = TELEPHONY_ENDPOINT_MANAGER_PATH;

	if (!a->registered)
		return;

	m = dbus_message_new_method_call(BLUEZ_SERVICE, a->path, BLUEZ_MEDIA_INTERFACE, "UnregisterApplication");
	if (m == NULL)
		return;
	dbus_message_append_args(m, DBUS_TYPE_OBJECT_PATH, &object_manager_path, DBUS_TYPE_INVALID);
	dbus_connection_send(backend->conn, m, NULL);
	a->registered = false;
}

static struct remote_endpoint *remote_endpoint_find(struct impl *backend, const char *path)
{
	struct remote_endpoint *ep;
	spa_list_for_each(ep, &backend->remote_endpoints, link) {
		if (spa_streq(ep->path, path))
			return ep;
	}
	return NULL;
}

static void remote_endpoint_free(struct remote_endpoint *ep)
{
	cancel_and_unref(&ep->pending);
	spa_list_remove(&ep->link);
	free(ep->path);
	free(ep);
}

static struct remote_endpoint *best_remote_endpoint_for_device(struct impl *backend,
		struct spa_bt_device *device)
{
	static const uint8_t priority[] = {
		HFP_AUDIO_CODEC_LC3_SWB, HFP_AUDIO_CODEC_MSBC, HFP_AUDIO_CODEC_CVSD,
	};
	size_t i;

	for (i = 0; i < SPA_N_ELEMENTS(priority); i++) {
		struct remote_endpoint *ep;

		if (!spa_bt_get_hfp_codec(backend->monitor, priority[i]))
			continue;
		if (!device_supports_hfp_codec(backend, device, priority[i]))
			continue;

		spa_list_for_each(ep, &backend->remote_endpoints, link) {
			if (ep->device == device && ep->codec_id == priority[i])
				return ep;
		}
	}

	return NULL;
}

static void set_configuration_reply(DBusPendingCall *pending, void *user_data)
{
	struct remote_endpoint *ep = user_data;
	struct impl *backend = ep->backend;
	spa_autoptr(DBusMessage) r = NULL;

	spa_assert(ep->pending == pending);
	r = steal_reply_and_unref(&ep->pending);

	if (r == NULL)
		return;

	if (dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_ERROR)
		spa_log_warn(backend->log, "telephony endpoint SetConfiguration failed: %s",
				dbus_message_get_error_name(r));
	else
		spa_log_debug(backend->log, "telephony endpoint SetConfiguration succeeded");
}

static bool set_configuration_on_remote(struct impl *backend, struct remote_endpoint *ep)
{
	spa_autoptr(DBusMessage) m = NULL;
	DBusMessageIter iter, d;
	const char *local_endpoint = endpoint_path_for_codec(ep->codec_id);

	if (local_endpoint == NULL)
		return false;

	m = dbus_message_new_method_call(BLUEZ_SERVICE, ep->path, BLUEZ_MEDIA_ENDPOINT_INTERFACE, "SetConfiguration");
	if (m == NULL)
		return false;

	spa_log_info(backend->log, "configuring telephony endpoint %s with codec %u, local endpoint %s",
			ep->path, ep->codec_id, local_endpoint);

	dbus_message_iter_init_append(m, &iter);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &local_endpoint);
	dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &d);
	append_empty_array_variant_dict_entry(&d, "Capabilities");
	dbus_message_iter_close_container(&iter, &d);

	/* Cancel any earlier, still in-flight SetConfiguration for this endpoint;
	 * only the most recent one matters. */
	cancel_and_unref(&ep->pending);

	ep->pending = send_with_reply(backend->conn, m, set_configuration_reply, ep);
	if (!ep->pending) {
		spa_log_warn(backend->log, "failed to call SetConfiguration on %s", ep->path);
		return false;
	}

	return true;
}

static void configure_device(struct impl *backend, struct spa_bt_device *device)
{
	struct adapter_app *a;
	struct remote_endpoint *ep;

	if (!backend->active || device == NULL || device->adapter_path == NULL)
		return;

	a = adapter_app_ensure(backend, device->adapter_path);
	if (a == NULL || !a->registered)
		return; /* will retry from register_application_reply() */

	ep = best_remote_endpoint_for_device(backend, device);
	if (ep == NULL)
		return;

	set_configuration_on_remote(backend, ep);
}

static bool find_device_property(DBusMessageIter *props, const char **device_path)
{
	*device_path = NULL;

	while (dbus_message_iter_get_arg_type(props) != DBUS_TYPE_INVALID) {
		DBusMessageIter entry, value;
		const char *key;

		dbus_message_iter_recurse(props, &entry);
		dbus_message_iter_get_basic(&entry, &key);
		dbus_message_iter_next(&entry);
		dbus_message_iter_recurse(&entry, &value);

		if (spa_streq(key, "Device") &&
		    dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_OBJECT_PATH) {
			dbus_message_iter_get_basic(&value, device_path);
			break;
		}

		dbus_message_iter_next(props);
	}

	return *device_path != NULL;
}

static int telephony_transport_acquire(void *data, bool optional);
static int telephony_transport_release(void *data);

static const struct spa_bt_transport_implementation telephony_transport_impl = {
	SPA_VERSION_BT_TRANSPORT_IMPLEMENTATION,
	.acquire = telephony_transport_acquire,
	.release = telephony_transport_release,
};

static void sco_source_event(struct spa_source *source)
{
	struct spa_bt_transport *t = source->data;
	struct impl *backend = SPA_CONTAINER_OF(t->backend, struct impl, this);

	if (source->rmask & (SPA_IO_HUP | SPA_IO_ERR)) {
		spa_log_info(backend->log, "transport %p: SCO socket closed by peer", t);
		telephony_transport_release(t);
	}
}

static DBusHandlerResult endpoint_set_configuration(struct impl *backend, DBusConnection *conn,
		DBusMessage *m, uint8_t codec_id)
{
	const char *transport_path, *device_path;
	DBusMessageIter it[2];
	spa_autoptr(DBusMessage) r = NULL;
	struct spa_bt_transport *transport;
	struct spa_bt_device *device;
	const struct media_codec *codec;
	struct spa_audio_info info;

	if (!dbus_message_has_signature(m, "oa{sv}"))
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	codec = spa_bt_get_hfp_codec(backend->monitor, codec_id);
	if (codec == NULL)
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	dbus_message_iter_init(m, &it[0]);
	dbus_message_iter_get_basic(&it[0], &transport_path);
	dbus_message_iter_next(&it[0]);
	dbus_message_iter_recurse(&it[0], &it[1]);

	if (!find_device_property(&it[1], &device_path)) {
		spa_log_warn(backend->log, "telephony endpoint SetConfiguration: no Device property");
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	device = spa_bt_device_find(backend->monitor, device_path);
	if (device == NULL) {
		spa_log_warn(backend->log, "telephony endpoint SetConfiguration: unknown device %s", device_path);
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	if (!device_supports_hfp_codec(backend, device, codec_id)) {
		spa_log_warn(backend->log,
				"telephony endpoint SetConfiguration: device %s does not support codec %s",
				device_path, codec->name);
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
	}

	transport = spa_bt_transport_find(backend->monitor, transport_path);
	if (transport == NULL) {
		char *tpath = strdup(transport_path);

		transport = spa_bt_transport_create(backend->monitor, tpath, sizeof(struct transport_data));
		if (transport == NULL) {
			free(tpath);
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		}
		spa_bt_transport_set_implementation(transport, &telephony_transport_impl, transport);
		transport->device = device;
		spa_list_append(&device->transport_list, &transport->device_link);
	}

	transport->backend = &backend->this;
	transport->profile = SPA_BT_PROFILE_HFP_AG;
	transport->media_codec = codec;

	if (codec->validate_config &&
	    codec->validate_config(codec, 0, NULL, 0, &info) == 0 &&
	    info.info.raw.channels <= MAX_CHANNELS) {
		transport->n_channels = info.info.raw.channels;
		memcpy(transport->channels, info.info.raw.position,
				transport->n_channels * sizeof(uint32_t));
	} else {
		transport->n_channels = 1;
		transport->channels[0] = SPA_AUDIO_CHANNEL_MONO;
	}

	spa_bt_device_add_profile(device, transport->profile);
	spa_bt_device_connect_profile(device, transport->profile);

	spa_bt_transport_set_state(transport, SPA_BT_TRANSPORT_STATE_PENDING);

	spa_log_info(backend->log, "telephony transport %s configured, codec %s", transport_path,
			codec->description);

	if ((r = dbus_message_new_method_return(m)) == NULL)
		return DBUS_HANDLER_RESULT_NEED_MEMORY;
	if (!dbus_connection_send(conn, r, NULL))
		return DBUS_HANDLER_RESULT_NEED_MEMORY;
	return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult endpoint_clear_configuration(struct impl *backend, DBusConnection *conn, DBusMessage *m)
{
	const char *transport_path;
	spa_auto(DBusError) err = DBUS_ERROR_INIT;
	spa_autoptr(DBusMessage) r = NULL;
	struct spa_bt_transport *transport;

	if (!dbus_message_get_args(m, &err, DBUS_TYPE_OBJECT_PATH, &transport_path, DBUS_TYPE_INVALID))
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	transport = spa_bt_transport_find(backend->monitor, transport_path);
	if (transport != NULL) {
		spa_log_debug(backend->log, "telephony transport %s cleared", transport_path);
		spa_bt_transport_free(transport);
	}

	if ((r = dbus_message_new_method_return(m)) == NULL)
		return DBUS_HANDLER_RESULT_NEED_MEMORY;
	if (!dbus_connection_send(conn, r, NULL))
		return DBUS_HANDLER_RESULT_NEED_MEMORY;
	return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult endpoint_handler(DBusConnection *c, DBusMessage *m, void *userdata)
{
	struct impl *backend = userdata;
	const char *path = dbus_message_get_path(m);
	uint8_t codec_id = codec_for_endpoint_path(path);

	if (dbus_message_is_method_call(m, "org.freedesktop.DBus.Introspectable", "Introspect")) {
		const char *xml = ENDPOINT_INTROSPECT_XML;
		spa_autoptr(DBusMessage) r = NULL;

		if ((r = dbus_message_new_method_return(m)) == NULL)
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		if (!dbus_message_append_args(r, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		if (!dbus_connection_send(c, r, NULL))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		return DBUS_HANDLER_RESULT_HANDLED;
	} else if (dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get") ||
	           dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "GetAll")) {
		spa_autoptr(DBusMessage) r = NULL;
		DBusMessageIter iter, d;
		const char *uuid = SPA_BT_UUID_HFP_AG;

		if ((r = dbus_message_new_method_return(m)) == NULL)
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		dbus_message_iter_init_append(r, &iter);

		if (dbus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "GetAll")) {
			dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &d);
			append_basic_variant_dict_entry(&d, "UUID", DBUS_TYPE_STRING, "s", &uuid);
			append_basic_variant_dict_entry(&d, "Codec", DBUS_TYPE_BYTE, "y", &codec_id);
			append_empty_array_variant_dict_entry(&d, "Capabilities");
			dbus_message_iter_close_container(&iter, &d);
		} else {
			DBusMessageIter variant;
			dbus_message_iter_open_container(&iter, DBUS_TYPE_VARIANT, "s", &variant);
			dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &uuid);
			dbus_message_iter_close_container(&iter, &variant);
		}
		if (!dbus_connection_send(c, r, NULL))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		return DBUS_HANDLER_RESULT_HANDLED;
	} else if (dbus_message_is_method_call(m, BLUEZ_MEDIA_ENDPOINT_INTERFACE, "SetConfiguration")) {
		return endpoint_set_configuration(backend, c, m, codec_id);
	} else if (dbus_message_is_method_call(m, BLUEZ_MEDIA_ENDPOINT_INTERFACE, "ClearConfiguration")) {
		return endpoint_clear_configuration(backend, c, m);
	} else if (dbus_message_is_method_call(m, BLUEZ_MEDIA_ENDPOINT_INTERFACE, "SelectConfiguration")) {
		spa_autoptr(DBusMessage) r = NULL;
		const uint8_t *caps = NULL;
		int caps_len = 0;

		if (!dbus_message_get_args(m, NULL, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE, &caps, &caps_len,
				DBUS_TYPE_INVALID))
			return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
		if ((r = dbus_message_new_method_return(m)) == NULL)
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		dbus_message_append_args(r, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE, &caps, caps_len, DBUS_TYPE_INVALID);
		if (!dbus_connection_send(c, r, NULL))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		return DBUS_HANDLER_RESULT_HANDLED;
	} else if (dbus_message_is_method_call(m, BLUEZ_MEDIA_ENDPOINT_INTERFACE, "Release")) {
		spa_autoptr(DBusMessage) r = NULL;
		if ((r = dbus_message_new_method_return(m)) == NULL)
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		if (!dbus_connection_send(c, r, NULL))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void append_telephony_endpoint(DBusMessageIter *array, const char *path, uint8_t codec_id)
{
	const char *interface_name = BLUEZ_MEDIA_ENDPOINT_INTERFACE;
	const char *uuid = SPA_BT_UUID_HFP_AG;
	DBusMessageIter object, iface_array, entry, dict;

	dbus_message_iter_open_container(array, DBUS_TYPE_DICT_ENTRY, NULL, &object);
	dbus_message_iter_append_basic(&object, DBUS_TYPE_OBJECT_PATH, &path);
	dbus_message_iter_open_container(&object, DBUS_TYPE_ARRAY, "{sa{sv}}", &iface_array);

	dbus_message_iter_open_container(&iface_array, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
	dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &interface_name);
	dbus_message_iter_open_container(&entry, DBUS_TYPE_ARRAY, "{sv}", &dict);
	append_basic_variant_dict_entry(&dict, "UUID", DBUS_TYPE_STRING, "s", &uuid);
	append_basic_variant_dict_entry(&dict, "Codec", DBUS_TYPE_BYTE, "y", &codec_id);
	append_empty_array_variant_dict_entry(&dict, "Capabilities");
	dbus_message_iter_close_container(&entry, &dict);
	dbus_message_iter_close_container(&iface_array, &entry);

	dbus_message_iter_close_container(&object, &iface_array);
	dbus_message_iter_close_container(array, &object);
}

static DBusHandlerResult object_manager_handler(DBusConnection *c, DBusMessage *m, void *userdata)
{
	struct impl *backend = userdata;

	if (dbus_message_is_method_call(m, "org.freedesktop.DBus.Introspectable", "Introspect")) {
		const char *xml = OBJECT_MANAGER_INTROSPECT_XML;
		spa_autoptr(DBusMessage) r = NULL;

		if ((r = dbus_message_new_method_return(m)) == NULL)
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		if (!dbus_message_append_args(r, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		if (!dbus_connection_send(c, r, NULL))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		return DBUS_HANDLER_RESULT_HANDLED;
	} else if (dbus_message_is_method_call(m, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects")) {
		spa_autoptr(DBusMessage) r = NULL;
		DBusMessageIter iter, array;
		static const struct { const char *path; uint8_t codec_id; } endpoints[] = {
			{ TELEPHONY_ENDPOINT_PATH_CVSD, HFP_AUDIO_CODEC_CVSD },
			{ TELEPHONY_ENDPOINT_PATH_MSBC, HFP_AUDIO_CODEC_MSBC },
			{ TELEPHONY_ENDPOINT_PATH_LC3SWB, HFP_AUDIO_CODEC_LC3_SWB },
		};
		size_t i;

		if ((r = dbus_message_new_method_return(m)) == NULL)
			return DBUS_HANDLER_RESULT_NEED_MEMORY;

		dbus_message_iter_init_append(r, &iter);
		dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{oa{sa{sv}}}", &array);

		for (i = 0; i < SPA_N_ELEMENTS(endpoints); i++) {
			if (!spa_bt_get_hfp_codec(backend->monitor, endpoints[i].codec_id))
				continue;
			append_telephony_endpoint(&array, endpoints[i].path, endpoints[i].codec_id);
		}

		dbus_message_iter_close_container(&iter, &array);
		if (!dbus_connection_send(c, r, NULL))
			return DBUS_HANDLER_RESULT_NEED_MEMORY;
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void telephony_transport_acquire_reply(DBusPendingCall *pending, void *user_data)
{
	struct spa_bt_transport *t = user_data;
	struct transport_data *td = t->user_data;
	struct impl *backend = SPA_CONTAINER_OF(t->backend, struct impl, this);
	spa_autoptr(DBusMessage) r = NULL;
	spa_auto(DBusError) err = DBUS_ERROR_INIT;
	int fd;
	uint16_t read_mtu, write_mtu;

	spa_assert(t->acquire_call == pending);
	r = steal_reply_and_unref(&t->acquire_call);

	if (r == NULL) {
		spa_log_error(backend->log, "transport %p: Acquire() failed", t);
		return;
	}
	if (dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_ERROR) {
		spa_log_error(backend->log, "transport %p: Acquire() returned error: %s", t,
				dbus_message_get_error_name(r));
		return;
	}
	if (!dbus_message_get_args(r, &err,
			DBUS_TYPE_UNIX_FD, &fd,
			DBUS_TYPE_UINT16, &read_mtu,
			DBUS_TYPE_UINT16, &write_mtu,
			DBUS_TYPE_INVALID)) {
		spa_log_error(backend->log, "transport %p: bad Acquire() reply: %s", t, err.message);
		return;
	}

	t->fd = fd;
	t->read_mtu = read_mtu;
	t->write_mtu = write_mtu;

	td->sco_source.func = sco_source_event;
	td->sco_source.data = t;
	td->sco_source.fd = t->fd;
	td->sco_source.mask = SPA_IO_HUP | SPA_IO_ERR;
	td->sco_source.rmask = 0;
	spa_loop_add_source(backend->main_loop, &td->sco_source);

	spa_bt_transport_set_state(t, SPA_BT_TRANSPORT_STATE_ACTIVE);
}

static int telephony_transport_acquire(void *data, bool optional)
{
	struct spa_bt_transport *t = data;
	struct impl *backend = SPA_CONTAINER_OF(t->backend, struct impl, this);
	spa_autoptr(DBusMessage) m = NULL;

	if (t->fd >= 0)
		return 0;

	if (t->acquire_call)
		return -EBUSY;

	m = dbus_message_new_method_call(BLUEZ_SERVICE, t->path, BLUEZ_MEDIA_TRANSPORT_INTERFACE,
			"Acquire");
	if (m == NULL)
		return -ENOMEM;

	t->acquire_call = send_with_reply(backend->conn, m, telephony_transport_acquire_reply, t);
	if (!t->acquire_call) {
		spa_log_error(backend->log, "transport %p: failed to call Acquire()", t);
		return -EIO;
	}

	return 0;
}

static int telephony_transport_release(void *data)
{
	struct spa_bt_transport *t = data;
	struct transport_data *td = t->user_data;
	struct impl *backend = SPA_CONTAINER_OF(t->backend, struct impl, this);
	spa_autoptr(DBusMessage) m = NULL;

	cancel_and_unref(&t->acquire_call);

	spa_bt_transport_set_state(t, SPA_BT_TRANSPORT_STATE_IDLE);

	if (td->sco_source.loop)
		spa_loop_remove_source(td->sco_source.loop, &td->sco_source);

	if (t->sco_io) {
		spa_bt_sco_io_destroy(t->sco_io);
		t->sco_io = NULL;
	}

	if (t->fd >= 0) {
		shutdown(t->fd, SHUT_RDWR);
		close(t->fd);
		t->fd = -1;
	}

	m = dbus_message_new_method_call(BLUEZ_SERVICE, t->path, BLUEZ_MEDIA_TRANSPORT_INTERFACE, "Release");
	if (m != NULL)
		dbus_connection_send(backend->conn, m, NULL);

	return 0;
}

static void endpoint_found(struct impl *backend, const char *path, const char *uuid,
		uint8_t codec_id, const char *device_path)
{
	struct spa_bt_device *device;
	struct remote_endpoint *ep;

	if (!spa_streq(uuid, SPA_BT_UUID_HFP_HF))
		return;
	if (device_path == NULL)
		return;

	device = spa_bt_device_find(backend->monitor, device_path);
	if (device == NULL) {
		spa_log_debug(backend->log, "telephony sep %s: unknown device %s", path, device_path);
		return;
	}

	ep = remote_endpoint_find(backend, path);
	if (ep == NULL) {
		ep = calloc(1, sizeof(struct remote_endpoint));
		if (ep == NULL)
			return;
		ep->backend = backend;
		ep->path = strdup(path);
		spa_list_append(&backend->remote_endpoints, &ep->link);
	}
	ep->device = device;
	ep->codec_id = codec_id;

	spa_log_debug(backend->log, "found telephony sep %s (codec %u) for device %s", path, codec_id,
			device_path);

	configure_device(backend, device);
}

static void endpoint_removed(struct impl *backend, const char *path)
{
	struct remote_endpoint *ep = remote_endpoint_find(backend, path);

	if (ep != NULL) {
		spa_log_debug(backend->log, "telephony sep %s removed", path);
		remote_endpoint_free(ep);
	}
}

static bool parse_endpoint_properties(DBusMessageIter *props_i, char **uuid, uint8_t *codec_id,
		char **device_path)
{
	*uuid = NULL;
	*codec_id = 0;
	*device_path = NULL;

	while (dbus_message_iter_get_arg_type(props_i) != DBUS_TYPE_INVALID) {
		DBusMessageIter entry, value;
		const char *key;

		dbus_message_iter_recurse(props_i, &entry);
		dbus_message_iter_get_basic(&entry, &key);
		dbus_message_iter_next(&entry);
		dbus_message_iter_recurse(&entry, &value);

		if (spa_streq(key, "UUID") && dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
			const char *s;
			dbus_message_iter_get_basic(&value, &s);
			*uuid = strdup(s);
		} else if (spa_streq(key, "Codec") && dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BYTE) {
			dbus_message_iter_get_basic(&value, codec_id);
		} else if (spa_streq(key, "Device") &&
		           dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_OBJECT_PATH) {
			const char *s;
			dbus_message_iter_get_basic(&value, &s);
			*device_path = strdup(s);
		}

		dbus_message_iter_next(props_i);
	}

	return *uuid != NULL;
}

static void scan_interfaces(struct impl *backend, const char *path, DBusMessageIter *ifaces_i)
{
	while (dbus_message_iter_get_arg_type(ifaces_i) != DBUS_TYPE_INVALID) {
		DBusMessageIter entry, props_i;
		const char *iface;

		dbus_message_iter_recurse(ifaces_i, &entry);
		dbus_message_iter_get_basic(&entry, &iface);

		if (spa_streq(iface, BLUEZ_ADAPTER_INTERFACE)) {
			adapter_app_ensure(backend, path);
		} else if (spa_streq(iface, BLUEZ_MEDIA_ENDPOINT_INTERFACE)) {
			spa_autofree char *uuid = NULL;
			spa_autofree char *device_path = NULL;
			uint8_t codec_id = 0;

			dbus_message_iter_next(&entry);
			dbus_message_iter_recurse(&entry, &props_i);

			if (parse_endpoint_properties(&props_i, &uuid, &codec_id, &device_path))
				endpoint_found(backend, path, uuid, codec_id, device_path);
		}

		dbus_message_iter_next(ifaces_i);
	}
}

static void get_managed_objects_reply(DBusPendingCall *pending, void *user_data)
{
	struct impl *backend = user_data;
	DBusMessageIter i, array_i;
	spa_autoptr(DBusMessage) r = NULL;

	spa_assert(backend->scan_pending == pending);
	r = steal_reply_and_unref(&backend->scan_pending);

	if (r == NULL)
		return;
	if (dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_ERROR) {
		spa_log_warn(backend->log, "GetManagedObjects failed: %s", dbus_message_get_error_name(r));
		return;
	}
	if (!dbus_message_iter_init(r, &i) || !spa_streq(dbus_message_get_signature(r), "a{oa{sa{sv}}}"))
		return;

	dbus_message_iter_recurse(&i, &array_i);
	while (dbus_message_iter_get_arg_type(&array_i) != DBUS_TYPE_INVALID) {
		DBusMessageIter entry, ifaces_i;
		const char *path;

		dbus_message_iter_recurse(&array_i, &entry);
		dbus_message_iter_get_basic(&entry, &path);
		dbus_message_iter_next(&entry);
		dbus_message_iter_recurse(&entry, &ifaces_i);

		scan_interfaces(backend, path, &ifaces_i);

		dbus_message_iter_next(&array_i);
	}
}

static int scan_existing_endpoints(struct impl *backend)
{
	spa_autoptr(DBusMessage) m = NULL;

	m = dbus_message_new_method_call(BLUEZ_SERVICE, "/", "org.freedesktop.DBus.ObjectManager",
			"GetManagedObjects");
	if (m == NULL)
		return -ENOMEM;

	/* Cancel any earlier, still in-flight scan; only the most recent one matters. */
	cancel_and_unref(&backend->scan_pending);

	backend->scan_pending = send_with_reply(backend->conn, m, get_managed_objects_reply, backend);
	if (!backend->scan_pending)
		return -EIO;

	return 0;
}

static void transport_update_state(struct impl *backend, struct spa_bt_transport *transport,
		DBusMessageIter *props_i)
{
	while (dbus_message_iter_get_arg_type(props_i) != DBUS_TYPE_INVALID) {
		DBusMessageIter entry, value;
		const char *key;

		dbus_message_iter_recurse(props_i, &entry);
		dbus_message_iter_get_basic(&entry, &key);
		dbus_message_iter_next(&entry);
		dbus_message_iter_recurse(&entry, &value);

		if (spa_streq(key, "State") &&
		    dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
			const char *s;
			enum spa_bt_transport_state state;

			dbus_message_iter_get_basic(&value, &s);
			state = spa_bt_transport_state_from_string(s);

			spa_log_debug(backend->log, "telephony transport %s: State=%s", transport->path, s);

			if (state != SPA_BT_TRANSPORT_STATE_ACTIVE)
				spa_bt_transport_set_state(transport, state);
		}

		dbus_message_iter_next(props_i);
	}
}

static DBusHandlerResult bluez_telephony_filter_cb(DBusConnection *bus, DBusMessage *m, void *user_data)
{
	struct impl *backend = user_data;

	if (dbus_message_is_signal(m, "org.freedesktop.DBus.ObjectManager", "InterfacesAdded")) {
		DBusMessageIter i, ifaces_i;
		const char *path;

		if (!dbus_message_iter_init(m, &i) ||
		    !spa_streq(dbus_message_get_signature(m), "oa{sa{sv}}"))
			return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

		dbus_message_iter_get_basic(&i, &path);
		dbus_message_iter_next(&i);
		dbus_message_iter_recurse(&i, &ifaces_i);

		scan_interfaces(backend, path, &ifaces_i);

		return DBUS_HANDLER_RESULT_HANDLED;
	} else if (dbus_message_is_signal(m, "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved")) {
		DBusMessageIter i, array_i;
		const char *path;

		if (!dbus_message_iter_init(m, &i) ||
		    !spa_streq(dbus_message_get_signature(m), "oas"))
			return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

		dbus_message_iter_get_basic(&i, &path);
		dbus_message_iter_next(&i);
		dbus_message_iter_recurse(&i, &array_i);

		while (dbus_message_iter_get_arg_type(&array_i) != DBUS_TYPE_INVALID) {
			const char *iface;
			dbus_message_iter_get_basic(&array_i, &iface);
			if (spa_streq(iface, BLUEZ_MEDIA_ENDPOINT_INTERFACE))
				endpoint_removed(backend, path);
			dbus_message_iter_next(&array_i);
		}

		return DBUS_HANDLER_RESULT_HANDLED;
	} else if (dbus_message_is_signal(m, "org.freedesktop.DBus.Properties", "PropertiesChanged")) {
		DBusMessageIter i, props_i;
		const char *iface, *path;

		if (!dbus_message_iter_init(m, &i) ||
		    !spa_streq(dbus_message_get_signature(m), "sa{sv}as"))
			return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

		path = dbus_message_get_path(m);
		dbus_message_iter_get_basic(&i, &iface);
		dbus_message_iter_next(&i);
		dbus_message_iter_recurse(&i, &props_i);

		if (spa_streq(iface, BLUEZ_MEDIA_TRANSPORT_INTERFACE)) {
			struct spa_bt_transport *transport = spa_bt_transport_find(backend->monitor, path);

			if (transport != NULL && transport->backend == &backend->this)
				transport_update_state(backend, transport, &props_i);
		}

		return DBUS_HANDLER_RESULT_HANDLED;
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static int add_filters(struct impl *backend)
{
	spa_auto(DBusError) err = DBUS_ERROR_INIT;

	if (backend->filters_added)
		return 0;

	if (!dbus_connection_add_filter(backend->conn, bluez_telephony_filter_cb, backend, NULL)) {
		spa_log_error(backend->log, "failed to add filter function");
		return -EIO;
	}

	dbus_bus_add_match(backend->conn,
			"type='signal',sender='" BLUEZ_SERVICE "',"
			"interface='org.freedesktop.DBus.ObjectManager',member='InterfacesAdded'", &err);
	dbus_bus_add_match(backend->conn,
			"type='signal',sender='" BLUEZ_SERVICE "',"
			"interface='org.freedesktop.DBus.ObjectManager',member='InterfacesRemoved'", &err);
	dbus_bus_add_match(backend->conn,
			"type='signal',sender='" BLUEZ_SERVICE "',"
			"interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',"
			"arg0='" BLUEZ_MEDIA_TRANSPORT_INTERFACE "'", &err);

	backend->filters_added = true;
	return 0;
}

static void remove_filters(struct impl *backend)
{
	if (!backend->filters_added)
		return;
	dbus_connection_remove_filter(backend->conn, bluez_telephony_filter_cb, backend);
	backend->filters_added = false;
}

static int register_endpoints(struct impl *backend)
{
	static const DBusObjectPathVTable vtable_endpoint = { .message_function = endpoint_handler };
	static const DBusObjectPathVTable vtable_manager = { .message_function = object_manager_handler };

	if (backend->endpoints_registered)
		return 0;

	if (!dbus_connection_register_object_path(backend->conn, TELEPHONY_ENDPOINT_PATH_CVSD,
			&vtable_endpoint, backend))
		goto fail;
	if (!dbus_connection_register_object_path(backend->conn, TELEPHONY_ENDPOINT_PATH_MSBC,
			&vtable_endpoint, backend))
		goto fail;
	if (!dbus_connection_register_object_path(backend->conn, TELEPHONY_ENDPOINT_PATH_LC3SWB,
			&vtable_endpoint, backend))
		goto fail;
	if (!dbus_connection_register_object_path(backend->conn, TELEPHONY_ENDPOINT_MANAGER_PATH,
			&vtable_manager, backend))
		goto fail;

	backend->endpoints_registered = true;
	return 0;

fail:
	spa_log_error(backend->log, "failed to register telephony media endpoint object paths");
	return -EIO;
}

static void unregister_endpoints(struct impl *backend)
{
	if (!backend->endpoints_registered)
		return;

	dbus_connection_unregister_object_path(backend->conn, TELEPHONY_ENDPOINT_PATH_CVSD);
	dbus_connection_unregister_object_path(backend->conn, TELEPHONY_ENDPOINT_PATH_MSBC);
	dbus_connection_unregister_object_path(backend->conn, TELEPHONY_ENDPOINT_PATH_LC3SWB);
	dbus_connection_unregister_object_path(backend->conn, TELEPHONY_ENDPOINT_MANAGER_PATH);

	backend->endpoints_registered = false;
}

static int backend_bluez_telephony_free(void *data)
{
	struct impl *backend = data;
	struct adapter_app *a;
	struct remote_endpoint *ep;

	remove_filters(backend);
	unregister_endpoints(backend);

	cancel_and_unref(&backend->scan_pending);

	spa_list_consume(a, &backend->adapters, link) {
		adapter_app_unregister(a);
		adapter_app_free(a);
	}
	spa_list_consume(ep, &backend->remote_endpoints, link)
		remote_endpoint_free(ep);

	free(backend);
	return 0;
}

static int backend_bluez_telephony_register_profiles(void *data)
{
	struct impl *backend = data;
	int res;

	if (backend->active)
		return 0;

	if ((res = register_endpoints(backend)) < 0)
		return res;
	if ((res = add_filters(backend)) < 0)
		return res;

	backend->active = true;

	scan_existing_endpoints(backend);

	return 0;
}

static int backend_bluez_telephony_unregister_profiles(void *data)
{
	struct impl *backend = data;
	struct adapter_app *a;

	if (!backend->active)
		return 0;

	backend->active = false;

	remove_filters(backend);
	unregister_endpoints(backend);

	spa_list_consume(a, &backend->adapters, link) {
		adapter_app_unregister(a);
		adapter_app_free(a);
	}

	return 0;
}

static int backend_bluez_telephony_ensure_codec(void *data, struct spa_bt_device *device, unsigned int codec)
{
	struct impl *backend = data;
	struct remote_endpoint *ep;

	spa_list_for_each(ep, &backend->remote_endpoints, link) {
		if (ep->device == device && ep->codec_id == codec) {
			if (!spa_bt_get_hfp_codec(backend->monitor, codec))
				return -ENOTSUP;
			if (!device_supports_hfp_codec(backend, device, codec))
				return -ENOTSUP;
			return set_configuration_on_remote(backend, ep) ? 0 : -EIO;
		}
	}

	return -ENOTSUP;
}

static int backend_bluez_telephony_supports_codec(void *data, struct spa_bt_device *device, unsigned int codec)
{
	struct impl *backend = data;
	struct remote_endpoint *ep;

	if (!spa_bt_get_hfp_codec(backend->monitor, codec))
		return 0;
	if (!device_supports_hfp_codec(backend, device, codec))
		return 0;

	spa_list_for_each(ep, &backend->remote_endpoints, link) {
		if (ep->device == device && ep->codec_id == codec)
			return 1;
	}

	return 0;
}

static const struct spa_bt_backend_implementation backend_impl = {
	SPA_VERSION_BT_BACKEND_IMPLEMENTATION,
	.free = backend_bluez_telephony_free,
	.register_profiles = backend_bluez_telephony_register_profiles,
	.unregister_profiles = backend_bluez_telephony_unregister_profiles,
	.ensure_codec = backend_bluez_telephony_ensure_codec,
	.supports_codec = backend_bluez_telephony_supports_codec,
};

struct spa_bt_backend *backend_bluez_telephony_new(struct spa_bt_monitor *monitor,
		void *dbus_connection,
		const struct spa_dict *info,
		const struct spa_bt_quirks *quirks,
		const struct spa_support *support,
		uint32_t n_support)
{
	struct impl *backend;

	backend = calloc(1, sizeof(struct impl));
	if (backend == NULL)
		return NULL;

	spa_bt_backend_set_implementation(&backend->this, &backend_impl, backend);

	backend->this.name = "bluez-telephony";
	backend->this.exclusive = true;
	backend->this.available = false;

	backend->monitor = monitor;
	backend->log = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_Log);
	backend->main_loop = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_Loop);
	backend->main_system = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_System);
	backend->loop_utils = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_LoopUtils);
	backend->conn = dbus_connection;
	backend->quirks = quirks;

	spa_list_init(&backend->adapters);
	spa_list_init(&backend->remote_endpoints);

	spa_log_topic_init(backend->log, &log_topic);

	return &backend->this;
}
