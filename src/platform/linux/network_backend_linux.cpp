#include "network_backend_linux.h"

#include "../../console_log.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <NetworkManager.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <vector>

namespace wifigd {

namespace {

constexpr int kScanTimeoutSec = 15;
constexpr int kConnectTimeoutSec = 30;
constexpr int kRadioSetTimeoutSec = 30;
constexpr int kConnectPollIntervalMs = 200;
constexpr const char *kWifiGdConnectionId = "WifiGD Connection";
constexpr const char *kNmUnavailable = "NetworkManager is not available.";

godot::String gbytes_to_ssid(GBytes *ssid_bytes) {
	if (ssid_bytes == nullptr) {
		return godot::String();
	}
	gsize len = 0;
	const guint8 *data = static_cast<const guint8 *>(g_bytes_get_data(ssid_bytes, &len));
	if (data == nullptr || len == 0) {
		return godot::String();
	}
	return godot::String::utf8(reinterpret_cast<const char *>(data), (int64_t)len);
}

godot::String bssid_to_string(const char *bssid) {
	return bssid != nullptr ? godot::String::utf8(bssid) : godot::String();
}

void frequency_to_band_and_channel(guint32 frequency_mhz, int &channel, godot::String &band) {
	channel = 0;
	band = "";

	if (frequency_mhz == 0) {
		return;
	}

	if (frequency_mhz >= 5925) {
		band = "6";
	} else if (frequency_mhz >= 4900) {
		band = "5";
	} else {
		band = "2.4";
	}

	if (frequency_mhz >= 2412 && frequency_mhz <= 2484) {
		if (frequency_mhz == 2484) {
			channel = 14;
		} else {
			channel = (int)((frequency_mhz - 2412) / 5) + 1;
		}
	} else if (frequency_mhz >= 5170 && frequency_mhz <= 5825) {
		channel = (int)((frequency_mhz - 5000) / 5);
	} else if (frequency_mhz >= 5955 && frequency_mhz <= 7115) {
		channel = (int)((frequency_mhz - 5950) / 5);
	}
}

godot::String security_type_from_ap(NMAccessPoint *ap) {
	if (ap == nullptr) {
		return "unknown";
	}

	const NM80211ApFlags flags = nm_access_point_get_flags(ap);
	const NM80211ApSecurityFlags wpa_flags = nm_access_point_get_wpa_flags(ap);
	const NM80211ApSecurityFlags rsn_flags = nm_access_point_get_rsn_flags(ap);

	if ((flags & NM_802_11_AP_FLAGS_PRIVACY) == 0) {
		return "open";
	}

	if (rsn_flags & (NM_802_11_AP_SEC_KEY_MGMT_SAE)) {
		return "wpa3";
	}

	if (rsn_flags & (NM_802_11_AP_SEC_KEY_MGMT_PSK)) {
		return "wpa2";
	}

	if (wpa_flags & (NM_802_11_AP_SEC_KEY_MGMT_PSK)) {
		return "wpa";
	}

	if (flags & NM_802_11_AP_FLAGS_WPS) {
		return "wps";
	}

	return "secured";
}

bool is_ap_secured(NMAccessPoint *ap) {
	const godot::String security = security_type_from_ap(ap);
	return security != "open";
}

ConnectionState map_device_state(NMDeviceState state) {
	switch (state) {
		case NM_DEVICE_STATE_ACTIVATED:
			return ConnectionState::CONNECTED;
		case NM_DEVICE_STATE_PREPARE:
		case NM_DEVICE_STATE_CONFIG:
		case NM_DEVICE_STATE_NEED_AUTH:
		case NM_DEVICE_STATE_IP_CONFIG:
		case NM_DEVICE_STATE_IP_CHECK:
		case NM_DEVICE_STATE_SECONDARIES:
			return ConnectionState::CONNECTING;
		case NM_DEVICE_STATE_FAILED:
			return ConnectionState::FAILED;
		default:
			return ConnectionState::DISCONNECTED;
	}
}

godot::String describe_nm_error(GError *err) {
	if (err == nullptr) {
		return godot::String();
	}

	const godot::String message = godot::String::utf8(err->message);
	if (g_strstr_len(err->message, -1, "org.freedesktop.NetworkManager.PermissionDenied") != nullptr ||
			g_strstr_len(err->message, -1, "Not authorized") != nullptr ||
			err->code == G_DBUS_ERROR_ACCESS_DENIED) {
		return "Permission denied. Approve the system dialog or configure polkit for your user.";
	}
	if (g_strstr_len(err->message, -1, "Secrets were required") != nullptr ||
			g_strstr_len(err->message, -1, "802-11-wireless-security") != nullptr) {
		return "Authentication failed. Check the password.";
	}
	if (g_strstr_len(err->message, -1, "No network with SSID") != nullptr) {
		return "Network not found. Scan again and retry.";
	}
	return message;
}

void log_gerror(const godot::String &operation, GError *err) {
	if (err == nullptr) {
		return;
	}
	log_to_console("[WifiGD] " + operation + ": " + godot::String::utf8(err->message));
	if (err->code != 0) {
		log_to_console("  GError domain=" + godot::String::num_int64((int64_t)err->domain) +
				" code=" + godot::String::num_int64((int64_t)err->code));
	}
}

struct AsyncWaitContext {
	GMainContext *context = nullptr;
	GMainLoop *loop = nullptr;
	GError *error = nullptr;
	bool success = false;
	NMActiveConnection *active = nullptr;
};

bool is_cancelled(std::atomic<bool> *stopping) {
	return stopping != nullptr && stopping->load();
}

bool get_effective_wifi_enabled(NMClient *client) {
	if (client == nullptr) {
		return false;
	}
	return nm_client_wireless_get_enabled(client) != FALSE &&
			nm_client_wireless_hardware_get_enabled(client) != FALSE;
}

godot::String permission_result_to_string(NMClientPermissionResult result) {
	switch (result) {
		case NM_CLIENT_PERMISSION_RESULT_YES:
			return "yes";
		case NM_CLIENT_PERMISSION_RESULT_AUTH:
			return "auth";
		case NM_CLIENT_PERMISSION_RESULT_NO:
			return "no";
		default:
			return "unknown";
	}
}

WifiRadioState read_wifi_radio_state(NMClient *client) {
	WifiRadioState state;
	if (client == nullptr) {
		return state;
	}

	state.software_enabled = nm_client_wireless_get_enabled(client) != FALSE;
	state.hardware_enabled = nm_client_wireless_hardware_get_enabled(client) != FALSE;
	state.enabled = state.software_enabled && state.hardware_enabled;

	const NMClientPermissionResult permission =
			nm_client_get_permission_result(client, NM_CLIENT_PERMISSION_ENABLE_DISABLE_WIFI);
	state.permission = permission_result_to_string(permission);
	// Hint for UI: not hard-blocked by rfkill. set_wifi_enabled still attempts the toggle
	// even when permission is no/auth; success is determined by the resulting state.
	state.can_toggle = state.hardware_enabled;
	return state;
}

bool radio_reached_requested_state(NMClient *client, bool enabled) {
	if (client == nullptr) {
		return false;
	}
	if (enabled) {
		return get_effective_wifi_enabled(client);
	}
	return nm_client_wireless_get_enabled(client) == FALSE;
}

godot::String describe_radio_set_failure(NMClient *client, bool enabled) {
	if (client == nullptr) {
		return kNmUnavailable;
	}

	const NMClientPermissionResult permission =
			nm_client_get_permission_result(client, NM_CLIENT_PERMISSION_ENABLE_DISABLE_WIFI);
	if (permission == NM_CLIENT_PERMISSION_RESULT_NO) {
		return "Permission denied by system policy for Wi-Fi radio control.";
	}
	if (permission == NM_CLIENT_PERMISSION_RESULT_AUTH) {
		return "Wi-Fi radio did not change. Authorization may be required — Godot cannot show polkit dialogs.";
	}
	return enabled
			? "Wi-Fi radio did not turn on in time. Check rfkill or try again."
			: "Wi-Fi radio did not turn off in time.";
}

void activate_ready_cb(GObject *source, GAsyncResult *result, gpointer user_data) {
	AsyncWaitContext *ctx = static_cast<AsyncWaitContext *>(user_data);
	NMClient *client = NM_CLIENT(source);
	GVariant *out_result = nullptr;
	ctx->active = nm_client_add_and_activate_connection2_finish(client, result, &out_result, &ctx->error);
	if (out_result != nullptr) {
		g_variant_unref(out_result);
	}
	ctx->success = ctx->active != nullptr && ctx->error == nullptr;
	if (ctx->loop != nullptr) {
		g_main_loop_quit(ctx->loop);
	}
}

void activate_existing_ready_cb(GObject *source, GAsyncResult *result, gpointer user_data) {
	AsyncWaitContext *ctx = static_cast<AsyncWaitContext *>(user_data);
	NMClient *client = NM_CLIENT(source);
	ctx->active = nm_client_activate_connection_finish(client, result, &ctx->error);
	ctx->success = ctx->active != nullptr && ctx->error == nullptr;
	if (ctx->loop != nullptr) {
		g_main_loop_quit(ctx->loop);
	}
}

bool delete_remote_connection(NMRemoteConnection *remote) {
	if (remote == nullptr) {
		return true;
	}

	GError *error = nullptr;
	const gboolean ok = nm_remote_connection_delete(remote, nullptr, &error);
	if (!ok) {
		log_gerror("Delete connection profile", error);
		if (error != nullptr) {
			g_error_free(error);
		}
		return false;
	}
	return true;
}

bool connection_id_is_wifigd_legacy(const char *id) {
	return id != nullptr && g_strcmp0(id, kWifiGdConnectionId) == 0;
}

void delete_wifigd_saved_connections(NMClient *client) {
	if (client == nullptr) {
		return;
	}

	// Remove leftover "WifiGD Connection" profiles from older WifiGD versions.
	for (int attempt = 0; attempt < 8; attempt++) {
		NMRemoteConnection *remote = nm_client_get_connection_by_id(client, kWifiGdConnectionId);
		if (remote == nullptr) {
			break;
		}
		if (!delete_remote_connection(remote)) {
			g_object_unref(remote);
			break;
		}
		g_object_unref(remote);
	}

	const GPtrArray *connections = nm_client_get_connections(client);
	if (connections == nullptr) {
		return;
	}

	for (guint i = 0; i < connections->len; i++) {
		NMRemoteConnection *remote = NM_REMOTE_CONNECTION(g_ptr_array_index(connections, i));
		if (remote == nullptr) {
			continue;
		}

		NMSettingConnection *setting = nm_connection_get_setting_connection(NM_CONNECTION(remote));
		if (setting == nullptr) {
			continue;
		}

		const char *id = nm_setting_connection_get_id(setting);
		if (!connection_id_is_wifigd_legacy(id)) {
			continue;
		}

		delete_remote_connection(remote);
	}
}

bool should_delete_connection_profile(NMRemoteConnection *remote) {
	if (remote == nullptr) {
		return false;
	}

	NMSettingConnection *setting = nm_connection_get_setting_connection(NM_CONNECTION(remote));
	if (setting == nullptr) {
		return false;
	}

	const char *id = nm_setting_connection_get_id(setting);
	return connection_id_is_wifigd_legacy(id);
}

void pump_main_context(GMainContext *context) {
	if (context == nullptr) {
		return;
	}
	while (g_main_context_pending(context)) {
		g_main_context_iteration(context, FALSE);
	}
}

bool wait_for_device_disconnected(
		GMainContext *context,
		NMDevice *device,
		int timeout_sec,
		std::atomic<bool> *stopping) {
	const gint64 deadline = g_get_monotonic_time() + (gint64)timeout_sec * G_TIME_SPAN_SECOND;
	while (g_get_monotonic_time() < deadline) {
		if (is_cancelled(stopping)) {
			break;
		}
		pump_main_context(context);

		const NMDeviceState state = nm_device_get_state(device);
		if (state == NM_DEVICE_STATE_DISCONNECTED || state == NM_DEVICE_STATE_UNAVAILABLE) {
			return true;
		}
		if (nm_device_get_active_connection(device) == nullptr && state != NM_DEVICE_STATE_ACTIVATED) {
			return true;
		}
		g_usleep((gulong)kConnectPollIntervalMs * 1000);
	}

	pump_main_context(context);
	return nm_device_get_active_connection(device) == nullptr &&
			nm_device_get_state(device) != NM_DEVICE_STATE_ACTIVATED;
}

bool deactivate_wifi_connection(
		NMClient *client,
		GMainContext *context,
		NMDevice *device,
		std::atomic<bool> *stopping) {
	if (client == nullptr || device == nullptr) {
		return false;
	}

	NMActiveConnection *active = nm_device_get_active_connection(device);
	if (active == nullptr) {
		return true;
	}

	NMRemoteConnection *remote = nm_active_connection_get_connection(active);
	if (remote != nullptr) {
		g_object_ref(remote);
	}

	GError *error = nullptr;
	gboolean ok = nm_client_deactivate_connection(client, active, nullptr, &error);
	if (!ok) {
		log_gerror("Deactivate Wi-Fi connection", error);
		if (error != nullptr) {
			g_error_free(error);
		}

		error = nullptr;
		ok = nm_device_disconnect(device, nullptr, &error);
		if (!ok) {
			log_gerror("Disconnect Wi-Fi device", error);
			if (error != nullptr) {
				g_error_free(error);
			}
			if (remote != nullptr) {
				g_object_unref(remote);
			}
			return false;
		}
	}

	if (remote != nullptr) {
		if (should_delete_connection_profile(remote)) {
			delete_remote_connection(remote);
		}
		g_object_unref(remote);
	}

	return wait_for_device_disconnected(context, device, kConnectTimeoutSec, stopping);
}

struct LoopTimeout {
	GMainLoop *loop = nullptr;
	std::atomic<bool> *stopping = nullptr;
	bool timed_out = false;
};

gboolean quit_loop_timeout_cb(gpointer user_data) {
	LoopTimeout *data = static_cast<LoopTimeout *>(user_data);
	data->timed_out = true;
	if (data->loop != nullptr) {
		g_main_loop_quit(data->loop);
	}
	return G_SOURCE_REMOVE;
}

gboolean stopping_poll_cb(gpointer user_data) {
	LoopTimeout *data = static_cast<LoopTimeout *>(user_data);
	if (is_cancelled(data->stopping) && data->loop != nullptr) {
		g_main_loop_quit(data->loop);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

bool run_main_loop_until(
		GMainContext *context,
		GMainLoop *loop,
		int timeout_sec,
		std::atomic<bool> *stopping) {
	LoopTimeout timeout_state;
	timeout_state.loop = loop;
	timeout_state.stopping = stopping;

	GSource *timeout_source = g_timeout_source_new_seconds((guint)timeout_sec);
	g_source_set_callback(timeout_source, quit_loop_timeout_cb, &timeout_state, nullptr);
	g_source_attach(timeout_source, context);

	GSource *stop_source = g_timeout_source_new((guint)kConnectPollIntervalMs);
	g_source_set_callback(stop_source, stopping_poll_cb, &timeout_state, nullptr);
	g_source_attach(stop_source, context);

	g_main_loop_run(loop);

	g_source_destroy(timeout_source);
	g_source_unref(timeout_source);
	g_source_destroy(stop_source);
	g_source_unref(stop_source);
	return !timeout_state.timed_out && !is_cancelled(stopping);
}

bool wait_for_wifi_radio_state(
		GMainContext *context,
		NMClient *client,
		bool enabled,
		int timeout_sec,
		std::atomic<bool> *stopping) {
	const gint64 deadline = g_get_monotonic_time() + (gint64)timeout_sec * G_TIME_SPAN_SECOND;
	while (g_get_monotonic_time() < deadline) {
		if (is_cancelled(stopping)) {
			break;
		}
		pump_main_context(context);

		if (enabled) {
			if (get_effective_wifi_enabled(client)) {
				return true;
			}
		} else if (nm_client_wireless_get_enabled(client) == FALSE) {
			return true;
		}

		g_usleep((gulong)kConnectPollIntervalMs * 1000);
	}

	pump_main_context(context);
	if (enabled) {
		return get_effective_wifi_enabled(client);
	}
	return nm_client_wireless_get_enabled(client) == FALSE;
}

bool set_wifi_enabled_on(
		NMClient *client,
		GMainContext *context,
		bool enabled,
		godot::String &error_out,
		std::atomic<bool> *stopping) {
	if (client == nullptr || context == nullptr) {
		error_out = kNmUnavailable;
		return false;
	}

	if (enabled && nm_client_wireless_hardware_get_enabled(client) == FALSE) {
		error_out = "Wi-Fi is blocked by hardware rfkill (check physical switch or BIOS).";
		return false;
	}

	if (enabled && nm_client_networking_get_enabled(client) == FALSE) {
		error_out = "Networking is disabled. Enable networking before turning on Wi-Fi.";
		return false;
	}

	// Do not gate on polkit permission before trying — NM may still apply the change for
	// session users even when the cached permission is auth/no. Success is determined by
	// the resulting radio state (same approach as the original implementation, but with
	// a pumped GMainContext so reads and async signals are reliable).
	if (radio_reached_requested_state(client, enabled)) {
		error_out = "";
		return true;
	}

	// Deprecated sync setter; requires pumping the session GMainContext to complete the
	// D-Bus write. nm_client_dbus_set_property_finish() can report failure as root even
	// when NM applies the change, so we always verify the resulting radio state.
	nm_client_wireless_set_enabled(client, enabled ? TRUE : FALSE);

	if (wait_for_wifi_radio_state(context, client, enabled, kRadioSetTimeoutSec, stopping)) {
		error_out = "";
		return true;
	}

	pump_main_context(context);
	if (radio_reached_requested_state(client, enabled)) {
		error_out = "";
		return true;
	}

	error_out = describe_radio_set_failure(client, enabled);
	return false;
}

NMDeviceWifi *resolve_wifi_device_on(NMClient *nm_client, const godot::String &adapter_id, godot::String &error_out) {
	if (nm_client == nullptr) {
		error_out = kNmUnavailable;
		return nullptr;
	}

	const godot::CharString adapter_utf8 = adapter_id.utf8();
	const char *iface_filter = adapter_utf8.length() > 0 ? adapter_utf8.get_data() : nullptr;

	if (iface_filter != nullptr) {
		NMDevice *device = nm_client_get_device_by_iface(nm_client, iface_filter);
		if (device == nullptr) {
			error_out = godot::vformat("Wi-Fi adapter '%s' was not found.", adapter_id);
			return nullptr;
		}
		if (!NM_IS_DEVICE_WIFI(device)) {
			error_out = godot::vformat("Adapter '%s' is not a Wi-Fi device.", adapter_id);
			return nullptr;
		}
		return NM_DEVICE_WIFI(device);
	}

	const GPtrArray *devices = nm_client_get_devices(nm_client);
	if (devices == nullptr) {
		error_out = "No network devices found.";
		return nullptr;
	}

	for (guint i = 0; i < devices->len; i++) {
		NMDevice *device = static_cast<NMDevice *>(g_ptr_array_index(devices, i));
		if (device != nullptr && NM_IS_DEVICE_WIFI(device)) {
			return NM_DEVICE_WIFI(device);
		}
	}

	error_out = "No Wi-Fi adapter found.";
	return nullptr;
}

bool ssid_matches_gbytes(const godot::String &ssid, GBytes *ssid_bytes) {
	return !ssid.is_empty() && ssid == gbytes_to_ssid(ssid_bytes);
}

NMRemoteConnection *find_saved_connection_by_ssid(NMClient *nm_client, const godot::String &ssid) {
	if (nm_client == nullptr || ssid.is_empty()) {
		return nullptr;
	}

	const GPtrArray *connections = nm_client_get_connections(nm_client);
	if (connections == nullptr) {
		return nullptr;
	}

	for (guint i = 0; i < connections->len; i++) {
		NMRemoteConnection *remote = NM_REMOTE_CONNECTION(g_ptr_array_index(connections, i));
		if (remote == nullptr) {
			continue;
		}

		NMSettingWireless *wireless = nm_connection_get_setting_wireless(NM_CONNECTION(remote));
		if (wireless == nullptr) {
			continue;
		}

		if (ssid_matches_gbytes(ssid, nm_setting_wireless_get_ssid(wireless))) {
			return NM_REMOTE_CONNECTION(g_object_ref(remote));
		}
	}

	return nullptr;
}

bool wait_for_device_activated(
		GMainContext *context,
		NMDevice *device,
		int timeout_sec,
		std::atomic<bool> *stopping) {
	const gint64 deadline = g_get_monotonic_time() + (gint64)timeout_sec * G_TIME_SPAN_SECOND;
	while (g_get_monotonic_time() < deadline) {
		if (is_cancelled(stopping)) {
			return false;
		}
		pump_main_context(context);

		const NMDeviceState state = nm_device_get_state(device);
		if (state == NM_DEVICE_STATE_ACTIVATED) {
			return true;
		}
		if (state == NM_DEVICE_STATE_FAILED) {
			return false;
		}
		g_usleep((gulong)kConnectPollIntervalMs * 1000);
	}
	return false;
}

bool finish_activate_attempt(
		AsyncWaitContext &ctx,
		NMDevice *device,
		godot::String &error_out,
		std::atomic<bool> *stopping) {
	if (!ctx.success) {
		log_gerror("Connect to Wi-Fi", ctx.error);
		error_out = ctx.error != nullptr ? describe_nm_error(ctx.error) : "Connection timed out.";
		if (ctx.active != nullptr) {
			g_object_unref(ctx.active);
			ctx.active = nullptr;
		}
		if (ctx.error != nullptr) {
			g_error_free(ctx.error);
			ctx.error = nullptr;
		}
		return false;
	}

	if (ctx.error != nullptr) {
		g_error_free(ctx.error);
		ctx.error = nullptr;
	}

	if (!wait_for_device_activated(ctx.context, device, kConnectTimeoutSec, stopping)) {
		if (ctx.active != nullptr) {
			g_object_unref(ctx.active);
			ctx.active = nullptr;
		}
		error_out = is_cancelled(stopping)
				? kNmUnavailable
				: "Connection timed out before the network became active.";
		return false;
	}

	if (ctx.active != nullptr) {
		g_object_unref(ctx.active);
		ctx.active = nullptr;
	}
	return true;
}

godot::String ip_config_address(NMIPConfig *ip_config) {
	if (ip_config == nullptr) {
		return godot::String();
	}

	const GPtrArray *addresses = nm_ip_config_get_addresses(ip_config);
	if (addresses == nullptr || addresses->len == 0) {
		return godot::String();
	}

	for (guint i = 0; i < addresses->len; i++) {
		NMIPAddress *addr = static_cast<NMIPAddress *>(g_ptr_array_index(addresses, i));
		if (addr == nullptr) {
			continue;
		}
		const int family = nm_ip_address_get_family(addr);
		if (family == AF_INET) {
			return godot::String::utf8(nm_ip_address_get_address(addr));
		}
	}
	return godot::String();
}

godot::String ip_config_gateway(NMIPConfig *ip_config) {
	if (ip_config == nullptr) {
		return godot::String();
	}
	const char *gateway = nm_ip_config_get_gateway(ip_config);
	return gateway != nullptr ? godot::String::utf8(gateway) : godot::String();
}

godot::String ip_config_dns(NMIPConfig *ip_config) {
	if (ip_config == nullptr) {
		return godot::String();
	}
	const char *const *dns = nm_ip_config_get_nameservers(ip_config);
	if (dns == nullptr || dns[0] == nullptr) {
		return godot::String();
	}
	return godot::String::utf8(dns[0]);
}

void fill_ip_info_from_device(NMDevice *device, godot::String &ip, godot::String &gateway, godot::String &dns) {
	NMIPConfig *ip4 = nm_device_get_ip4_config(device);
	ip = ip_config_address(ip4);
	gateway = ip_config_gateway(ip4);
	dns = ip_config_dns(ip4);
}

godot::String active_ssid_for_device(NMDevice *device) {
	NMActiveConnection *active = nm_device_get_active_connection(device);
	if (active == nullptr) {
		return godot::String();
	}

	NMRemoteConnection *remote = nm_active_connection_get_connection(active);
	if (remote == nullptr) {
		return godot::String();
	}

	NMSettingWireless *wireless = nm_connection_get_setting_wireless(NM_CONNECTION(remote));
	if (wireless == nullptr) {
		return godot::String();
	}

	return gbytes_to_ssid(nm_setting_wireless_get_ssid(wireless));
}

WifiNetwork access_point_to_network(NMAccessPoint *ap, NMDeviceWifi *device, NMAccessPoint *active_ap) {
	WifiNetwork network;
	if (ap == nullptr || device == nullptr) {
		return network;
	}

	network.ssid = gbytes_to_ssid(nm_access_point_get_ssid(ap));
	network.bssid = bssid_to_string(nm_access_point_get_bssid(ap));
	network.signal_strength = nm_access_point_get_strength(ap);
	network.frequency_mhz = (int)nm_access_point_get_frequency(ap);
	frequency_to_band_and_channel((guint32)network.frequency_mhz, network.channel, network.band);
	network.security_type = security_type_from_ap(ap);
	network.is_secured = is_ap_secured(ap);
	network.adapter_id = godot::String::utf8(nm_device_get_iface(NM_DEVICE(device)));

	if (active_ap != nullptr) {
		const char *active_bssid = nm_access_point_get_bssid(active_ap);
		const char *ap_bssid = nm_access_point_get_bssid(ap);
		if (active_bssid != nullptr && ap_bssid != nullptr && g_strcmp0(active_bssid, ap_bssid) == 0) {
			network.is_connected = true;
			network.security_type = "connected";
		}
	}

	return network;
}

void collect_network_adapters(NMClient *client, std::vector<NetworkAdapter> &adapters, godot::String &error_out) {
	const GPtrArray *devices = nm_client_get_devices(client);
	if (devices == nullptr) {
		error_out = "No network devices found.";
		return;
	}

	error_out = "";
	for (guint i = 0; i < devices->len; i++) {
		NMDevice *device = static_cast<NMDevice *>(g_ptr_array_index(devices, i));
		if (device == nullptr) {
			continue;
		}

		NetworkAdapter adapter;
		adapter.id = godot::String::utf8(nm_device_get_iface(device));
		adapter.name = adapter.id;

		const char *product = nm_device_get_product(device);
		const char *driver = nm_device_get_driver(device);
		if (product != nullptr && product[0] != '\0') {
			adapter.description = godot::String::utf8(product);
		} else if (driver != nullptr) {
			adapter.description = godot::String::utf8(driver);
		}

		const char *hw_addr = nm_device_get_hw_address(device);
		if (hw_addr != nullptr) {
			adapter.mac_address = godot::String::utf8(hw_addr);
		}

		fill_ip_info_from_device(device, adapter.ip_address, adapter.gateway, adapter.dns_primary);

		const NMDeviceState state = nm_device_get_state(device);
		adapter.is_up = state != NM_DEVICE_STATE_UNMANAGED && state != NM_DEVICE_STATE_UNAVAILABLE;
		adapter.is_connected = state == NM_DEVICE_STATE_ACTIVATED;

		if (NM_IS_DEVICE_WIFI(device)) {
			adapter.type = AdapterType::WIFI;
		} else if (NM_IS_DEVICE_ETHERNET(device)) {
			adapter.type = AdapterType::ETHERNET;
		} else {
			adapter.type = AdapterType::OTHER;
		}

		adapters.push_back(adapter);
	}

	if (adapters.empty()) {
		error_out = "No network adapters found.";
	}
}

ConnectivityInfo collect_connectivity_info(NMClient *client, godot::String &error_out) {
	ConnectivityInfo info;
	godot::String resolve_error;
	NMDeviceWifi *wifi = resolve_wifi_device_on(client, "", resolve_error);
	if (wifi == nullptr) {
		error_out = resolve_error;
		return info;
	}

	NMDevice *device = NM_DEVICE(wifi);
	const NMDeviceState state = nm_device_get_state(device);
	info.state = map_device_state(state);
	info.is_wifi_connected = state == NM_DEVICE_STATE_ACTIVATED;
	info.connected_ssid = active_ssid_for_device(device);
	fill_ip_info_from_device(device, info.local_ip, info.gateway, info.dns_primary);
	info.has_internet = info.is_wifi_connected && !info.local_ip.is_empty();
	error_out = "";
	return info;
}

} // namespace

void NetworkBackendLinux::start_nm_thread() {
	if (nm_thread) {
		return;
	}
	nm_thread = std::make_unique<NmEventThread>([this](NMClient *client, GMainContext *context) {
		on_nm_client_ready(client, context);
	});
}

NetworkBackendLinux::NetworkBackendLinux() {
	ctor_thread = pthread_self();
	// Autoloads are constructed while the editor starts. Opening a GLib/NM
	// session on that path deadlocks Godot's main thread (splash/OpenGL print,
	// then silence). Defer until a real NM operation, or until we are the
	// running game (not the editor).
	godot::Engine *engine = godot::Engine::get_singleton();
	if (engine != nullptr && engine->is_editor_hint()) {
		return;
	}
	start_nm_thread();
}

NetworkBackendLinux::~NetworkBackendLinux() = default;

bool NetworkBackendLinux::on_ctor_thread() const {
	return pthread_equal(pthread_self(), ctor_thread) != 0;
}

NetworkBackendLinux::Snapshot NetworkBackendLinux::copy_snapshot(bool wait_for_ready) const {
	std::unique_lock<std::mutex> lock(snapshot_mutex);
	(void)wait_for_ready;
	return snapshot;
}

void NetworkBackendLinux::on_nm_notify_cb(GObject *object, GParamSpec *pspec, gpointer user_data) {
	(void)object;
	(void)pspec;
	static_cast<NetworkBackendLinux *>(user_data)->refresh_snapshot();
}

void NetworkBackendLinux::on_nm_device_cb(NMClient *client, NMDevice *device, gpointer user_data) {
	(void)client;
	(void)device;
	static_cast<NetworkBackendLinux *>(user_data)->refresh_snapshot();
}

gboolean NetworkBackendLinux::refresh_timeout_cb(gpointer user_data) {
	static_cast<NetworkBackendLinux *>(user_data)->refresh_snapshot();
	return G_SOURCE_CONTINUE;
}

void NetworkBackendLinux::on_nm_client_ready(NMClient *client, GMainContext *context) {
	nm_client = client;
	nm_context = context;
	if (client != nullptr) {
		g_signal_connect(client, "notify::wireless-enabled", G_CALLBACK(on_nm_notify_cb), this);
		g_signal_connect(client, "notify::wireless-hardware-enabled", G_CALLBACK(on_nm_notify_cb), this);
		g_signal_connect(client, "device-added", G_CALLBACK(on_nm_device_cb), this);
		g_signal_connect(client, "device-removed", G_CALLBACK(on_nm_device_cb), this);

		GSource *refresh_source = g_timeout_source_new(500);
		g_source_set_callback(refresh_source, refresh_timeout_cb, this, nullptr);
		g_source_attach(refresh_source, context);
		g_source_unref(refresh_source);
	}
	refresh_snapshot();
}

void NetworkBackendLinux::refresh_snapshot() {
	Snapshot next;
	next.ready = true;
	if (nm_client == nullptr) {
		next.error = kNmUnavailable;
	} else {
		pump_main_context(nm_context);
		next.wifi_enabled = get_effective_wifi_enabled(nm_client);
		next.radio = read_wifi_radio_state(nm_client);
		godot::String conn_error;
		next.connectivity = collect_connectivity_info(nm_client, conn_error);
		godot::String adapter_error;
		collect_network_adapters(nm_client, next.adapters, adapter_error);
		if (!next.adapters.empty()) {
			next.error = "";
		} else if (!adapter_error.is_empty()) {
			next.error = adapter_error;
		} else {
			next.error = conn_error;
		}
	}

	{
		std::lock_guard<std::mutex> lock(snapshot_mutex);
		snapshot = std::move(next);
	}
	snapshot_cv.notify_all();
}

void NetworkBackendLinux::set_error(const godot::String &message) {
	last_error = message;
}

bool NetworkBackendLinux::run_on_nm(const NmEventThread::Work &work, bool wait_for_client) {
	start_nm_thread();
	if (!nm_thread) {
		set_error(kNmUnavailable);
		return false;
	}
	if (!nm_thread->invoke(work, wait_for_client)) {
		if (last_error.is_empty()) {
			const godot::String init_error = nm_thread->get_init_error();
			set_error(init_error.is_empty() ? godot::String(kNmUnavailable) : init_error);
		}
		return false;
	}
	return true;
}

bool NetworkBackendLinux::is_wifi_enabled() {
	const Snapshot snap = copy_snapshot(true);
	last_error = snap.error;
	return snap.wifi_enabled;
}

bool NetworkBackendLinux::set_wifi_enabled(bool enabled) {
	bool result = false;
	std::atomic<bool> *stopping = nm_thread ? nm_thread->stopping_flag() : nullptr;
	const bool ok = run_on_nm([&](NMClient *client, GMainContext *context) {
		if (client == nullptr) {
			set_error(kNmUnavailable);
			result = false;
			return;
		}

		godot::String error;
		if (!set_wifi_enabled_on(client, context, enabled, error, stopping)) {
			set_error(error);
			result = false;
		} else {
			last_error = "";
			result = true;
		}
		refresh_snapshot();
	});
	return ok && result;
}

WifiRadioState NetworkBackendLinux::get_wifi_radio_state() {
	const Snapshot snap = copy_snapshot(true);
	last_error = snap.error;
	return snap.radio;
}

std::vector<NetworkAdapter> NetworkBackendLinux::get_network_adapters() {
	const Snapshot snap = copy_snapshot(true);
	last_error = snap.error;
	return snap.adapters;
}

ConnectivityInfo NetworkBackendLinux::get_connectivity_info() {
	const Snapshot snap = copy_snapshot(true);
	last_error = snap.error;
	return snap.connectivity;
}

std::vector<WifiNetwork> NetworkBackendLinux::scan_wifi_networks(const godot::String &adapter_id) {
	std::vector<WifiNetwork> networks;
	std::atomic<bool> *stopping = nm_thread ? nm_thread->stopping_flag() : nullptr;
	(void)run_on_nm([&](NMClient *client, GMainContext *context) {
		if (client == nullptr) {
			set_error(kNmUnavailable);
			return;
		}
		pump_main_context(context);

		if (nm_client_wireless_get_enabled(client) == FALSE) {
			set_error("Wi-Fi radio is disabled.");
			return;
		}

		godot::String resolve_error;
		NMDeviceWifi *wifi = resolve_wifi_device_on(client, adapter_id, resolve_error);
		if (wifi == nullptr) {
			set_error(resolve_error.is_empty() ? godot::String("No Wi-Fi adapter found.") : resolve_error);
			return;
		}

		GError *scan_error = nullptr;
		const gboolean scan_ok = nm_device_wifi_request_scan(wifi, nullptr, &scan_error);
		if (!scan_ok) {
			log_gerror("Wi-Fi scan", scan_error);
			set_error(scan_error != nullptr ? describe_nm_error(scan_error) : "Wi-Fi scan failed.");
			if (scan_error != nullptr) {
				g_error_free(scan_error);
			}
			return;
		}

		for (int i = 0; i < kScanTimeoutSec; i++) {
			if (is_cancelled(stopping)) {
				set_error(kNmUnavailable);
				return;
			}
			pump_main_context(context);
			g_usleep(100 * 1000);
		}
		pump_main_context(context);

		const GPtrArray *access_points = nm_device_wifi_get_access_points(wifi);
		NMAccessPoint *active_ap = nm_device_wifi_get_active_access_point(wifi);
		if (access_points == nullptr || access_points->len == 0) {
			set_error("No Wi-Fi networks found.");
			return;
		}

		last_error = "";
		networks.reserve(access_points->len);
		for (guint i = 0; i < access_points->len; i++) {
			NMAccessPoint *ap = static_cast<NMAccessPoint *>(g_ptr_array_index(access_points, i));
			WifiNetwork network = access_point_to_network(ap, wifi, active_ap);
			if (network.ssid.is_empty()) {
				continue;
			}
			networks.push_back(network);
		}

		std::sort(networks.begin(), networks.end(), [](const WifiNetwork &a, const WifiNetwork &b) {
			return a.signal_strength > b.signal_strength;
		});

		if (networks.empty()) {
			set_error("No Wi-Fi networks found.");
		}
	});
	return networks;
}

bool NetworkBackendLinux::connect_to_wifi(
		const godot::String &ssid,
		const godot::String &password,
		const godot::String &adapter_id) {
	if (ssid.is_empty()) {
		set_error("SSID is required.");
		return false;
	}

	bool result = false;
	std::atomic<bool> *stopping = nm_thread ? nm_thread->stopping_flag() : nullptr;
	const bool ok = run_on_nm([&](NMClient *client, GMainContext *context) {
		if (client == nullptr) {
			set_error(kNmUnavailable);
			result = false;
			return;
		}

		godot::String resolve_error;
		NMDeviceWifi *wifi = resolve_wifi_device_on(client, adapter_id, resolve_error);
		if (wifi == nullptr) {
			set_error(resolve_error);
			result = false;
			return;
		}

		NMDevice *device = NM_DEVICE(wifi);
		if (nm_device_get_state(device) == NM_DEVICE_STATE_ACTIVATED &&
				active_ssid_for_device(device) == ssid) {
			last_error = "";
			result = true;
			return;
		}

		AsyncWaitContext ctx;
		ctx.context = context;
		ctx.loop = g_main_loop_new(context, FALSE);

		NMRemoteConnection *saved = find_saved_connection_by_ssid(client, ssid);
		if (saved != nullptr) {
			nm_client_activate_connection_async(
					client,
					NM_CONNECTION(saved),
					device,
					nullptr,
					nullptr,
					activate_existing_ready_cb,
					&ctx);
			run_main_loop_until(context, ctx.loop, kConnectTimeoutSec, stopping);
			g_object_unref(saved);
		} else {
			const godot::CharString ssid_utf8 = ssid.utf8();
			const godot::CharString password_utf8 = password.utf8();

			NMConnection *connection = nm_simple_connection_new();

			NMSettingConnection *setting_connection = NM_SETTING_CONNECTION(nm_setting_connection_new());
			g_object_set(
					G_OBJECT(setting_connection),
					NM_SETTING_CONNECTION_ID,
					ssid_utf8.get_data(),
					NM_SETTING_CONNECTION_TYPE,
					"802-11-wireless",
					NM_SETTING_CONNECTION_AUTOCONNECT,
					FALSE,
					nullptr);
			nm_connection_add_setting(connection, NM_SETTING(setting_connection));

			GBytes *ssid_bytes = g_bytes_new(ssid_utf8.get_data(), ssid_utf8.length());
			NMSettingWireless *setting_wireless = NM_SETTING_WIRELESS(nm_setting_wireless_new());
			g_object_set(
					G_OBJECT(setting_wireless),
					NM_SETTING_WIRELESS_SSID,
					ssid_bytes,
					NM_SETTING_WIRELESS_MODE,
					"infrastructure",
					nullptr);
			g_bytes_unref(ssid_bytes);
			nm_connection_add_setting(connection, NM_SETTING(setting_wireless));

			NMSettingIP4Config *setting_ip4 = NM_SETTING_IP4_CONFIG(nm_setting_ip4_config_new());
			g_object_set(G_OBJECT(setting_ip4), NM_SETTING_IP_CONFIG_METHOD, NM_SETTING_IP4_CONFIG_METHOD_AUTO, nullptr);
			nm_connection_add_setting(connection, NM_SETTING(setting_ip4));

			NMSettingIP6Config *setting_ip6 = NM_SETTING_IP6_CONFIG(nm_setting_ip6_config_new());
			g_object_set(G_OBJECT(setting_ip6), NM_SETTING_IP_CONFIG_METHOD, NM_SETTING_IP6_CONFIG_METHOD_AUTO, nullptr);
			nm_connection_add_setting(connection, NM_SETTING(setting_ip6));

			if (!password.is_empty()) {
				NMSettingWirelessSecurity *setting_security =
						NM_SETTING_WIRELESS_SECURITY(nm_setting_wireless_security_new());
				g_object_set(
						G_OBJECT(setting_security),
						NM_SETTING_WIRELESS_SECURITY_KEY_MGMT,
						"wpa-psk",
						NM_SETTING_WIRELESS_SECURITY_PSK,
						password_utf8.get_data(),
						nullptr);
				nm_connection_add_setting(connection, NM_SETTING(setting_security));
			}

			// persist must be disk|memory|volatile. disk: save the profile so NM can
			// reconnect later (password stored in /etc/NetworkManager/system-connections/).
			GVariant *options = g_variant_new_parsed("@a{sv} { 'persist': <'disk'> }");
			nm_client_add_and_activate_connection2(
					client,
					connection,
					device,
					nullptr,
					options,
					nullptr,
					activate_ready_cb,
					&ctx);
			g_variant_unref(options);
			run_main_loop_until(context, ctx.loop, kConnectTimeoutSec, stopping);
			g_object_unref(connection);
		}

		g_main_loop_unref(ctx.loop);
		ctx.loop = nullptr;

		godot::String connect_error;
		if (!finish_activate_attempt(ctx, device, connect_error, stopping)) {
			set_error(connect_error);
			result = false;
			return;
		}

		last_error = "";
		result = true;
		refresh_snapshot();
	});
	return ok && result;
}

bool NetworkBackendLinux::disconnect_from_wifi(const godot::String &adapter_id) {
	bool result = false;
	std::atomic<bool> *stopping = nm_thread ? nm_thread->stopping_flag() : nullptr;
	const bool ok = run_on_nm([&](NMClient *client, GMainContext *context) {
		if (client == nullptr) {
			set_error(kNmUnavailable);
			result = false;
			return;
		}

		godot::String resolve_error;
		NMDeviceWifi *wifi = resolve_wifi_device_on(client, adapter_id, resolve_error);
		if (wifi == nullptr) {
			set_error(resolve_error);
			result = false;
			return;
		}

		if (!deactivate_wifi_connection(client, context, NM_DEVICE(wifi), stopping)) {
			set_error("Failed to disconnect from Wi-Fi.");
			result = false;
			return;
		}

		delete_wifigd_saved_connections(client);
		last_error = "";
		result = true;
		refresh_snapshot();
	});
	return ok && result;
}

godot::String NetworkBackendLinux::get_last_error() const {
	if (!last_error.is_empty()) {
		return last_error;
	}
	std::lock_guard<std::mutex> lock(snapshot_mutex);
	return snapshot.error;
}

} // namespace wifigd
