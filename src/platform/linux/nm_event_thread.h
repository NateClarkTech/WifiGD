#pragma once

#include <NetworkManager.h>

#include <godot_cpp/variant/string.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <pthread.h>

namespace wifigd {

// One GLib thread, one GMainContext, one asynchronously created NMClient.
// All libnm access must run on this thread via invoke() or the ready callback.
class NmEventThread {
public:
	using Work = std::function<void(NMClient *client, GMainContext *context)>;

	explicit NmEventThread(Work on_client_ready = {});
	~NmEventThread();

	NmEventThread(const NmEventThread &) = delete;
	NmEventThread &operator=(const NmEventThread &) = delete;

	// Hop onto the NM thread and run work. Blocks the caller until work returns.
	// If wait_for_client is true, waits (bounded) for async NMClient init first.
	// Returns false if the thread is not running or work never ran.
	bool invoke(const Work &work, bool wait_for_client = true);

	bool is_stopping() const;
	std::atomic<bool> *stopping_flag();
	godot::String get_init_error() const;

private:
	struct InvokeRequest;

	void thread_main();
	void mark_failed(const godot::String &message);
	void drain_nm_client();
	bool wait_until_running();
	bool wait_until_init_done();
	bool on_nm_thread() const;

	static void *thread_entry(void *arg);
	static gboolean invoke_cb(gpointer data);
	static gboolean quit_cb(gpointer data);
	static void client_new_cb(GObject *source, GAsyncResult *result, gpointer user_data);

	pthread_t thread_handle{};
	bool thread_started = false;
	mutable std::mutex state_mutex;
	std::condition_variable state_cv;

	std::atomic<bool> stopping{ false };
	std::atomic<int> in_flight{ 0 };

	bool thread_ready = false;
	bool thread_failed = false;
	bool init_done = false;

	GMainContext *context = nullptr;
	GMainLoop *loop = nullptr;
	NMClient *client = nullptr;
	GCancellable *init_cancellable = nullptr;
	godot::String init_error;
	Work on_client_ready;
};

} // namespace wifigd
