#pragma once

#include "../network_backend.h"
#include "nm_event_thread.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <pthread.h>

namespace wifigd {

class NetworkBackendLinux : public NetworkBackend {
private:
	struct Snapshot {
		bool ready = false;
		bool wifi_enabled = false;
		WifiRadioState radio;
		ConnectivityInfo connectivity;
		std::vector<NetworkAdapter> adapters;
		godot::String error;
	};

	pthread_t ctor_thread{};
	mutable std::mutex snapshot_mutex;
	mutable std::condition_variable snapshot_cv;
	Snapshot snapshot;
	NMClient *nm_client = nullptr;
	GMainContext *nm_context = nullptr;
	godot::String last_error;

	std::unique_ptr<NmEventThread> nm_thread;

	void set_error(const godot::String &message);
	void start_nm_thread();
	bool run_on_nm(const NmEventThread::Work &work, bool wait_for_client = true);
	bool on_ctor_thread() const;
	Snapshot copy_snapshot(bool wait_for_ready) const;
	void on_nm_client_ready(NMClient *client, GMainContext *context);
	void refresh_snapshot();

	static void on_nm_notify_cb(GObject *object, GParamSpec *pspec, gpointer user_data);
	static void on_nm_device_cb(NMClient *client, NMDevice *device, gpointer user_data);
	static gboolean refresh_timeout_cb(gpointer user_data);

public:
	NetworkBackendLinux();
	~NetworkBackendLinux() override;

	bool is_wifi_enabled() override;
	bool set_wifi_enabled(bool enabled) override;
	WifiRadioState get_wifi_radio_state() override;

	std::vector<WifiNetwork> scan_wifi_networks(const godot::String &adapter_id) override;
	bool connect_to_wifi(const godot::String &ssid, const godot::String &password, const godot::String &adapter_id) override;
	bool disconnect_from_wifi(const godot::String &adapter_id) override;

	ConnectivityInfo get_connectivity_info() override;
	std::vector<NetworkAdapter> get_network_adapters() override;

	godot::String get_last_error() const override;
};

} // namespace wifigd
