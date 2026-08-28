#include "nm_event_thread.h"

#include "../../console_log.h"

#include <sys/resource.h>

#include <chrono>

namespace wifigd {

namespace {

constexpr int kThreadReadyTimeoutSec = 2;
constexpr int kClientInitTimeoutSec = 10;
constexpr int kBusyWatcherDrainTimeoutSec = 5;
constexpr int kInitCancelDrainTimeoutSec = 2;
constexpr int kInFlightShutdownTimeoutSec = 35;

void raise_nofile_soft_limit() {
	struct rlimit lim;
	if (getrlimit(RLIMIT_NOFILE, &lim) != 0) {
		return;
	}
	if (lim.rlim_cur == lim.rlim_max) {
		return;
	}
	lim.rlim_cur = lim.rlim_max;
	(void)setrlimit(RLIMIT_NOFILE, &lim);
}

gboolean busy_watcher_timeout_cb(gpointer user_data) {
	gboolean *timed_out = static_cast<gboolean *>(user_data);
	*timed_out = TRUE;
	return G_SOURCE_REMOVE;
}

} // namespace

struct NmEventThread::InvokeRequest {
	NmEventThread *thread = nullptr;
	Work work;
	std::mutex mutex;
	std::condition_variable cv;
	bool done = false;
	bool ran = false;
};

NmEventThread::NmEventThread(Work on_client_ready) :
		on_client_ready(std::move(on_client_ready)) {
	raise_nofile_soft_limit();
	init_error = "NetworkManager is not available.";

	const int rc = pthread_create(&thread_handle, nullptr, thread_entry, this);
	if (rc != 0) {
		mark_failed("NetworkManager is not available.");
		return;
	}
	thread_started = true;
}

NmEventThread::~NmEventThread() {
	stopping.store(true);
	state_cv.notify_all();

	const auto deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds(kInFlightShutdownTimeoutSec);
	while (in_flight.load() > 0 && std::chrono::steady_clock::now() < deadline) {
		g_usleep(10 * 1000);
	}

	GMainContext *ctx = nullptr;
	{
		std::lock_guard<std::mutex> lock(state_mutex);
		if (thread_ready) {
			ctx = context;
		}
	}
	if (ctx != nullptr) {
		g_main_context_invoke(ctx, quit_cb, this);
	}

	if (thread_started) {
		pthread_join(thread_handle, nullptr);
		thread_started = false;
	}
}

bool NmEventThread::is_stopping() const {
	return stopping.load();
}

bool NmEventThread::on_nm_thread() const {
	return thread_started && pthread_equal(pthread_self(), thread_handle) != 0;
}

std::atomic<bool> *NmEventThread::stopping_flag() {
	return &stopping;
}

godot::String NmEventThread::get_init_error() const {
	std::lock_guard<std::mutex> lock(state_mutex);
	return init_error;
}

void NmEventThread::mark_failed(const godot::String &message) {
	{
		std::lock_guard<std::mutex> lock(state_mutex);
		thread_failed = true;
		init_done = true;
		if (!message.is_empty()) {
			init_error = message;
		}
	}
	state_cv.notify_all();
}

void *NmEventThread::thread_entry(void *arg) {
	static_cast<NmEventThread *>(arg)->thread_main();
	return nullptr;
}

void NmEventThread::thread_main() {
	pthread_setname_np(pthread_self(), "WifiGD-NM");

	context = g_main_context_new();
	if (context == nullptr) {
		mark_failed("NetworkManager is not available.");
		return;
	}
	// push_thread_default acquires the context. Do not also call
	// g_main_context_acquire — an extra owner count can keep the context
	// "acquired" across poll and stall cross-thread g_main_context_invoke.
	g_main_context_push_thread_default(context);

	loop = g_main_loop_new(context, FALSE);
	if (loop == nullptr) {
		g_main_context_pop_thread_default(context);
		g_main_context_unref(context);
		context = nullptr;
		mark_failed("NetworkManager is not available.");
		return;
	}

	init_cancellable = g_cancellable_new();
	nm_client_new_async(init_cancellable, client_new_cb, this);

	{
		std::lock_guard<std::mutex> lock(state_mutex);
		thread_ready = true;
	}
	state_cv.notify_all();

	g_main_loop_run(loop);

	stopping.store(true);
	state_cv.notify_all();

	if (init_cancellable != nullptr) {
		g_cancellable_cancel(init_cancellable);
	}

	if (!init_done) {
		gboolean timed_out = FALSE;
		GSource *timeout_source = g_timeout_source_new_seconds(kInitCancelDrainTimeoutSec);
		g_source_set_callback(timeout_source, busy_watcher_timeout_cb, &timed_out, nullptr);
		g_source_attach(timeout_source, context);
		g_source_unref(timeout_source);
		while (!init_done && !timed_out) {
			g_main_context_iteration(context, TRUE);
		}
	}

	drain_nm_client();

	if (init_cancellable != nullptr) {
		g_object_unref(init_cancellable);
		init_cancellable = nullptr;
	}

	g_main_loop_unref(loop);
	loop = nullptr;
	g_main_context_pop_thread_default(context);
	g_main_context_unref(context);
	context = nullptr;
}

void NmEventThread::client_new_cb(GObject *source, GAsyncResult *result, gpointer user_data) {
	(void)source;
	NmEventThread *self = static_cast<NmEventThread *>(user_data);

	GError *error = nullptr;
	NMClient *new_client = nm_client_new_finish(result, &error);
	if (new_client == nullptr) {
		if (error != nullptr) {
			log_to_console("[WifiGD] NetworkManager init: " + godot::String::utf8(error->message));
			g_error_free(error);
		}
		std::lock_guard<std::mutex> lock(self->state_mutex);
		self->init_error = "NetworkManager is not available.";
		self->init_done = true;
	} else {
		self->client = new_client;
		std::lock_guard<std::mutex> lock(self->state_mutex);
		self->init_error = "";
		self->init_done = true;
	}
	self->state_cv.notify_all();
	if (self->on_client_ready) {
		self->on_client_ready(self->client, self->context);
	}
}

void NmEventThread::drain_nm_client() {
	if (client == nullptr) {
		if (context == nullptr) {
			return;
		}
		const gint64 deadline =
				g_get_monotonic_time() + (gint64)kInitCancelDrainTimeoutSec * G_TIME_SPAN_SECOND;
		while (g_main_context_pending(context) && g_get_monotonic_time() < deadline) {
			g_main_context_iteration(context, FALSE);
		}
		return;
	}

	GObject *busy = nm_client_get_context_busy_watcher(client);
	if (busy != nullptr) {
		g_object_add_weak_pointer(busy, reinterpret_cast<gpointer *>(&busy));
	}

	g_object_unref(client);
	client = nullptr;

	if (busy == nullptr || context == nullptr) {
		return;
	}

	gboolean timed_out = FALSE;
	GSource *timeout_source = g_timeout_source_new_seconds(kBusyWatcherDrainTimeoutSec);
	g_source_set_callback(timeout_source, busy_watcher_timeout_cb, &timed_out, nullptr);
	g_source_attach(timeout_source, context);
	g_source_unref(timeout_source);

	while (busy != nullptr && !timed_out) {
		g_main_context_iteration(context, TRUE);
	}

	if (busy != nullptr) {
		g_object_remove_weak_pointer(busy, reinterpret_cast<gpointer *>(&busy));
		log_to_console("[WifiGD] Timed out waiting for NetworkManager context cleanup.");
	}
}

bool NmEventThread::wait_until_running() {
	std::unique_lock<std::mutex> lock(state_mutex);
	if (thread_ready) {
		return true;
	}
	if (thread_failed || stopping.load()) {
		return false;
	}
	state_cv.wait_for(lock, std::chrono::seconds(kThreadReadyTimeoutSec), [this]() {
		return thread_ready || thread_failed || stopping.load();
	});
	return thread_ready && !stopping.load();
}

bool NmEventThread::wait_until_init_done() {
	std::unique_lock<std::mutex> lock(state_mutex);
	if (init_done) {
		return true;
	}
	if (stopping.load()) {
		return false;
	}
	state_cv.wait_for(lock, std::chrono::seconds(kClientInitTimeoutSec), [this]() {
		return init_done || stopping.load();
	});
	return init_done;
}

gboolean NmEventThread::invoke_cb(gpointer data) {
	InvokeRequest *req = static_cast<InvokeRequest *>(data);
	if (req->work && req->thread != nullptr) {
		req->work(req->thread->client, req->thread->context);
		req->ran = true;
	}
	{
		std::lock_guard<std::mutex> lock(req->mutex);
		req->done = true;
	}
	req->cv.notify_one();
	return G_SOURCE_REMOVE;
}

gboolean NmEventThread::quit_cb(gpointer data) {
	NmEventThread *self = static_cast<NmEventThread *>(data);
	if (self->loop != nullptr) {
		g_main_loop_quit(self->loop);
	}
	return G_SOURCE_REMOVE;
}

bool NmEventThread::invoke(const Work &work, bool wait_for_client) {
	in_flight.fetch_add(1);
	if (stopping.load()) {
		in_flight.fetch_sub(1);
		return false;
	}
	if (!wait_until_running()) {
		in_flight.fetch_sub(1);
		return false;
	}
	if (wait_for_client) {
		(void)wait_until_init_done();
	}
	if (stopping.load() || context == nullptr) {
		in_flight.fetch_sub(1);
		return false;
	}

	if (on_nm_thread()) {
		work(client, context);
		in_flight.fetch_sub(1);
		return true;
	}

	InvokeRequest req;
	req.thread = this;
	req.work = work;

	g_main_context_invoke(context, invoke_cb, &req);

	{
		std::unique_lock<std::mutex> lock(req.mutex);
		req.cv.wait(lock, [&req]() { return req.done; });
	}

	in_flight.fetch_sub(1);
	return req.ran;
}

} // namespace wifigd
