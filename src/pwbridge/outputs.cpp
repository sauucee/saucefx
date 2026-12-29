#include "outputs.h"

#include <pulse/pulseaudio.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <tuple>

namespace saucefx {

bool OutputPort::operator==(const OutputPort &other) const
{
	return std::tie(name, description, available, priority) ==
	       std::tie(other.name, other.description, other.available,
			other.priority);
}

bool OutputDevice::operator==(const OutputDevice &other) const
{
	return std::tie(name, description, activePort, ports, priority, external) ==
	       std::tie(other.name, other.description, other.activePort,
			other.ports, other.priority, other.external);
}

bool OutputDevice::available(std::string_view port) const
{
	/* A remembered jack only applies to a device that has ports: a portless
	 * sink (USB/Bluetooth, or a device whose ports vanished) stays usable
	 * even when the old port name is stale. */
	if (!port.empty() && !ports.empty())
		return hasAvailablePort(port);
	return ports.empty() ||
	       std::any_of(ports.begin(), ports.end(), [](const auto &p) {
		       return p.available;
	       });
}

bool OutputDevice::hasAvailablePort(std::string_view port) const
{
	return !port.empty() && std::any_of(ports.begin(), ports.end(), [&](const auto &p) {
		return p.name == port && p.available;
	});
}

bool isFallbackSink(const std::string &name)
{
	return name == "auto_null" || name.find("auto_null.") == 0;
}

const OutputDevice *chooseOutput(const OutputSnapshot &snapshot,
				std::string_view preferred,
				std::string_view port)
{
	if (!snapshot.connected)
		return nullptr;
	const OutputDevice *best = nullptr;
	const OutputDevice *automatic = nullptr;
	for (const auto &device : snapshot.devices) {
		if (isFallbackSink(device.name))
			continue;
		if (!preferred.empty() && device.name == preferred &&
		    device.available(port))
			return &device;
		if (!device.available())
			continue;
		if (device.name == snapshot.automaticSink)
			automatic = &device;
		if (best == nullptr || device.priority > best->priority)
			best = &device;
	}
	return automatic != nullptr ? automatic : best;
}

struct OutputMonitor::Impl {
	pa_threaded_mainloop *loop = nullptr;
	pa_context *context = nullptr;
	/* Kept for the process lifetime: the reconnect rebuilds the context
	 * from it, so it must outlive every context generation. */
	pa_proplist *props = nullptr;
	pa_mainloop_api *api = nullptr;
	/* Pending "replace the context" timer after a server restart. */
	pa_time_event *reconnectEvent = nullptr;
	/* Retry quickly once, then back off during a sustained outage. */
	pa_usec_t reconnectDelay = PA_USEC_PER_SEC;
	bool running = false;
	bool listing = false;
	bool refreshPending = false;
	bool gotDevices = false;
	bool gotServer = false;
	bool failed = false;
	pa_usec_t shutdownDeadline = 0; // protected by the Pulse mainloop lock
	std::string requestedDefault;
	pa_usec_t recheckAfter = 0;
	uint64_t generation = 0;
	std::string virtualSink;
	std::vector<OutputDevice> pendingDevices;
	bool pendingVirtualSink = false;
	mutable std::mutex mutex;
	std::condition_variable ready;
	OutputSnapshot data;
	std::shared_ptr<const OutputSnapshot> published;

	std::function<void()> changed;
	Impl(std::string name, std::function<void()> notify)
		: virtualSink(std::move(name)), changed(std::move(notify)) {}

	void invalidate()
	{
		// A pending notification already covers any further changes up to
		// the next snapshot. Avoid waking the bridge for duplicate replies.
		if (published) {
			published.reset();
			if (changed)
				changed();
		}
	}

	void releaseContext()
	{
		if (context == nullptr)
			return;
		/* Disconnecting a live context must not schedule a new retry. */
		pa_context_set_state_callback(context, nullptr, nullptr);
		pa_context_set_subscribe_callback(context, nullptr, nullptr);
		pa_context_disconnect(context);
		pa_context_unref(context);
		context = nullptr;
	}

	~Impl()
	{
		if (running)
			pa_threaded_mainloop_stop(loop);
		/* After the thread stopped nothing can fire it any more; the api is
		 * still valid until the loop is freed. */
		if (reconnectEvent != nullptr && api != nullptr) {
			api->time_free(reconnectEvent);
			reconnectEvent = nullptr;
		}
		releaseContext();
		if (loop != nullptr)
			pa_threaded_mainloop_free(loop);
		if (props != nullptr)
			pa_proplist_free(props);
	}

	static std::string property(pa_proplist *props, const char *key)
	{
		const char *value = pa_proplist_gets(props, key);
		return value != nullptr ? value : "";
	}

	static void serverInfo(pa_context *, const pa_server_info *info, void *userdata)
	{
		auto &self = *static_cast<Impl *>(userdata);
		if (info == nullptr)
			return;
		{
			std::lock_guard<std::mutex> lock(self.mutex);
			std::string name = info->default_sink_name != nullptr
					   ? info->default_sink_name : "";
			if (name != self.data.defaultSink || self.data.connected != self.gotDevices)
				self.invalidate();
			/* Repeated info replies while SauceFX takes over must not
			 * overwrite the last physical default or a newly plugged device. */
			if (name != self.data.defaultSink && !name.empty() &&
			    name != self.virtualSink && name != "SauceFX" &&
			    !isFallbackSink(name))
				self.data.automaticSink = name;
			self.data.defaultSink = std::move(name);
			if (!self.data.pendingDefaults && self.data.defaultSink == self.requestedDefault)
				self.requestedDefault.clear();
			self.gotServer = true;
			self.data.connected = self.gotDevices;
			if (self.gotDevices)
				self.reconnectDelay = PA_USEC_PER_SEC;
		}
		self.ready.notify_all();
	}

	static void sinkInfo(pa_context *, const pa_sink_info *info, int eol,
			     void *userdata)
	{
		auto &self = *static_cast<Impl *>(userdata);
		if (eol != 0) {
			if (eol > 0) {
				std::sort(self.pendingDevices.begin(), self.pendingDevices.end(),
					  [](const auto &a, const auto &b) { return a.name < b.name; });
				std::lock_guard<std::mutex> lock(self.mutex);
				/* A wired jack is a port on an existing ALSA sink. USB and
				 * Bluetooth sinks, however, can appear after we became default.
				 * Remember a newly available external sink in automatic mode. */
				const OutputDevice *plugged = nullptr;
				if (self.gotDevices) {
					for (const auto &device : self.pendingDevices) {
						if (!device.external || !device.available())
							continue;
						auto old = std::find_if(self.data.devices.begin(),
							self.data.devices.end(), [&](const auto &d) {
								return d.name == device.name && d.available();
							});
						if (old == self.data.devices.end() &&
						    (plugged == nullptr || device.priority > plugged->priority))
							plugged = &device;
					}
				}
				if (plugged || self.data.devices != self.pendingDevices ||
				    self.data.virtualSinkPresent != self.pendingVirtualSink ||
				    self.data.connected != self.gotServer)
					self.invalidate();
				if (plugged != nullptr)
					self.data.automaticSink = plugged->name;
				self.data.devices = std::move(self.pendingDevices);
				self.data.virtualSinkPresent = self.pendingVirtualSink;
				self.gotDevices = true;
				self.data.connected = self.gotServer;
				if (self.gotServer)
					self.reconnectDelay = PA_USEC_PER_SEC;
			}
			self.listing = false;
			self.ready.notify_all();
			if (self.refreshPending) {
				self.refreshPending = false;
				self.refresh();
			}
			return;
		}
		if (info == nullptr || info->name == nullptr)
			return;
		std::string name = info->name;
		if (name == self.virtualSink) {
			self.pendingVirtualSink = true;
			return;
		}
		if (name == "SauceFX" || isFallbackSink(name) ||
		    property(info->proplist, "object.path").find("saucefx/fxpw-") == 0 ||
		    property(info->proplist, "device.description").find("(fxpw-") != std::string::npos)
			return;
		OutputDevice device;
		device.name = std::move(name);
		device.description = info->description != nullptr ? info->description : device.name;
		device.activePort = info->active_port != nullptr ? info->active_port->name : "";
		device.priority = std::atoi(property(info->proplist, "priority.session").c_str());
		auto bus = property(info->proplist, "device.bus");
		device.external = bus == "usb" || bus == "bluetooth" ||
			device.name.find("bluez_output.") == 0 ||
			device.name.find("alsa_output.usb-") == 0;
		for (uint32_t i = 0; i < info->n_ports; ++i) {
			const auto &port = *info->ports[i];
			device.ports.push_back({port.name,
				port.description != nullptr ? port.description : port.name,
				port.available != PA_PORT_AVAILABLE_NO, port.priority});
		}
		self.pendingDevices.push_back(std::move(device));
	}

	void refresh()
	{
		if (context == nullptr || pa_context_get_state(context) != PA_CONTEXT_READY)
			return;
		if (listing) {
			refreshPending = true;
			return;
		}
		listing = true;
		pendingDevices.clear();
		pendingVirtualSink = false;
		if (auto *op = pa_context_get_sink_info_list(context, sinkInfo, this))
			pa_operation_unref(op);
		else
			listing = false;
		if (auto *op = pa_context_get_server_info(context, serverInfo, this))
			pa_operation_unref(op);
	}

	static void subscription(pa_context *, pa_subscription_event_type_t,
				 uint32_t, void *userdata)
	{
		static_cast<Impl *>(userdata)->refresh();
	}

	static void stateChanged(pa_context *context, void *userdata)
	{
		auto &self = *static_cast<Impl *>(userdata);
		auto state = pa_context_get_state(context);
		{
			std::lock_guard<std::mutex> lock(self.mutex);
			self.failed = state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED;
			/* A new context isn't usable until both enumeration callbacks
			 * have published fresh data from that server. */
			if (self.failed) {
				self.invalidate();
				self.data.connected = false;
				self.data.devices.clear();
				self.data.defaultSink.clear();
				self.data.virtualSinkPresent = false;
				self.data.pendingDefaults = 0;
				self.requestedDefault.clear();
				self.gotDevices = self.gotServer = false;
				self.listing = self.refreshPending = false;
			}
		}
		if (state == PA_CONTEXT_READY) {
			++self.generation;
			pa_context_set_subscribe_callback(context, subscription, &self);
			if (auto *op = pa_context_subscribe(context,
				    static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SINK |
					    PA_SUBSCRIPTION_MASK_SERVER | PA_SUBSCRIPTION_MASK_CARD),
				    nullptr, nullptr))
				pa_operation_unref(op);
			self.refresh();
		}
		/* A libpulse context never recovers by itself: after
		 * pipewire-pulse restarts it stays FAILED, which used to leave
		 * `connected` false for the rest of the session and with it
		 * every default/port re-assertion and the output list dead. */
		if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED)
			self.scheduleReconnect();
		self.ready.notify_all();
		pa_threaded_mainloop_signal(self.loop, 0);
	}

	/* Replace the dead context with a fresh one. Runs from a mainloop time
	 * event (mainloop lock held), never from inside stateChanged for the
	 * same context, so the old one is never freed under its own callback. */
	static void reconnectNow(pa_mainloop_api *api, pa_time_event *event,
				 const struct timeval *, void *userdata)
	{
		auto &self = *static_cast<Impl *>(userdata);
		self.reconnectEvent = nullptr;
		api->time_free(event);
		self.releaseContext();
		self.context = pa_context_new_with_proplist(self.api,
			"SauceFX outputs", self.props);
		if (self.context == nullptr) {
			self.scheduleReconnect();
			return;
		}
		pa_context_set_state_callback(self.context, stateChanged, &self);
		if (pa_context_connect(self.context, nullptr,
				       PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0)
			self.scheduleReconnect();
	}

	/* Retry quickly, then back off to four seconds during a sustained outage.
	 * A burst of failure callbacks must not queue a pile of contexts. */
	void scheduleReconnect()
	{
		if (reconnectEvent != nullptr || api == nullptr || shutdownDeadline)
			return;
		/* time_new takes a wall-clock deadline. A monotonic timestamp
		 * here is already in the past and causes a busy reconnect loop. */
		struct timeval tv;
		pa_gettimeofday(&tv);
		pa_timeval_add(&tv, reconnectDelay);
		reconnectEvent = api->time_new(api, &tv, reconnectNow, this);
		reconnectDelay = std::min<pa_usec_t>(reconnectDelay * 2, 4 * PA_USEC_PER_SEC);
	}

	struct Command {
		Impl *owner;
		bool done = false;
		bool success = false;
		std::vector<SinkModule> *modules = nullptr;
	};

	static void moduleInfo(pa_context *, const pa_module_info *info, int eol,
			       void *userdata)
	{
		auto &command = *static_cast<Command *>(userdata);
		if (eol) {
			command.success = eol > 0;
			command.done = true;
			pa_threaded_mainloop_signal(command.owner->loop, 0);
		} else if (info && info->name && info->argument &&
			   !strcmp(info->name, "module-null-sink")) {
			command.modules->push_back({info->index, command.owner->generation, info->argument});
		}
	}

	static void moduleLoaded(pa_context *context, uint32_t index, void *userdata)
	{
		commandDone(context, index != PA_INVALID_INDEX, userdata);
	}

	static void commandDone(pa_context *, int success, void *userdata)
	{
		auto &command = *static_cast<Command *>(userdata);
		command.success = success != 0;
		command.done = true;
		command.owner->refresh();
		pa_threaded_mainloop_signal(command.owner->loop, 0);
	}

	static void wakeCommand(pa_mainloop_api *, pa_time_event *,
				const timeval *, void *userdata)
	{
		auto &command = *static_cast<Command *>(userdata);
		pa_threaded_mainloop_signal(command.owner->loop, 0);
	}

	bool execute(StartupCancellation *cancel,
		     const std::function<pa_operation *(Command *)> &operation)
	{
		if (cancel && cancel->requested())
			return false;
		pa_threaded_mainloop_lock(loop);
		Command command{this};
		pa_operation *op = nullptr;
		auto start = pa_rtclock_now();
		const auto shutdown = shutdownDeadline;
		const auto deadline = shutdown ? shutdown : start + 3 * PA_USEC_PER_SEC;
		/* context is null for a moment while a reconnect builds a new one. */
		if (start < deadline && context != nullptr &&
		    pa_context_get_state(context) == PA_CONTEXT_READY)
			op = operation(&command);
		if (op != nullptr) {
			auto *original = pa_context_ref(context);
			pa_time_event *timer = nullptr;
			while (!command.done && shutdownDeadline == shutdown && context == original &&
			       pa_context_get_state(original) == PA_CONTEXT_READY) {
				const auto now = pa_rtclock_now();
				if (now >= deadline || (cancel && cancel->requested()))
					break;
				// Poll only the caller's startup hook. Reconnect and shutdown
				// still sleep until a reply or their original absolute deadline.
				const auto wake = cancel && cancel->poll ? std::min<pa_usec_t>(deadline,
					now + 100 * PA_USEC_PER_MSEC) : deadline;
				if (timer)
					pa_context_rttime_restart(original, timer, wake);
				else if (!(timer = pa_context_rttime_new(original, wake, wakeCommand, &command)))
					break;
				pa_threaded_mainloop_wait(loop);
			}
			if (timer != nullptr)
				pa_threaded_mainloop_get_api(loop)->time_free(timer);
			pa_operation_cancel(op);
			pa_operation_unref(op);
			pa_context_unref(original);
		}
		pa_threaded_mainloop_unlock(loop);
		return command.success;
	}

	static void requestDone(pa_context *, int, void *userdata)
	{
		static_cast<Impl *>(userdata)->refresh();
	}

	static void currentDefault(pa_context *context, const pa_server_info *info, void *userdata)
	{
		auto &command = *static_cast<Command *>(userdata);
		serverInfo(context, info, command.owner);
		command.success = info != nullptr;
		command.done = true;
		pa_threaded_mainloop_signal(command.owner->loop, 0);
	}

	static void defaultConfirmed(pa_context *context, const pa_server_info *info, void *userdata)
	{
		serverInfo(context, info, userdata);
		auto &self = *static_cast<Impl *>(userdata);
		std::lock_guard<std::mutex> lock(self.mutex);
		self.invalidate();
		if (self.data.pendingDefaults)
			--self.data.pendingDefaults;
		if (!self.data.pendingDefaults && self.data.defaultSink == self.requestedDefault)
			self.requestedDefault.clear();
	}

	static void defaultDone(pa_context *context, int success, void *userdata)
	{
		auto &self = *static_cast<Impl *>(userdata);
		self.recheckAfter = success ? pa_rtclock_now() + 500 * PA_USEC_PER_MSEC : 0;
		// A subscription snapshot can predate the switch. Confirm each
		// request with a server-info read issued after its reply.
		if (success) {
			if (auto *op = pa_context_get_server_info(context, defaultConfirmed, userdata)) {
				pa_operation_unref(op);
				return;
			}
		}
		defaultConfirmed(context, nullptr, userdata);
	}

	void markDefaultPending(const std::string &name)
	{
		std::lock_guard<std::mutex> lock(mutex);
		invalidate();
		requestedDefault = name;
		recheckAfter = 0;
		++data.pendingDefaults;
	}

	// A rapid switch back can leave a single pipewire-pulse client reporting
	// the old default indefinitely, even on new server-info queries. Give the
	// subscription time to catch up. Only renew after an acknowledged write
	// that still disagrees, never for a rejected or in-flight operation.
	bool recheckDefault(const std::string &name)
	{
		if (requestedDefault != name || !recheckAfter || pa_rtclock_now() < recheckAfter ||
		    data.pendingDefaults)
			return false;
		auto *fresh = pa_context_new_with_proplist(api, "SauceFX outputs", props);
		if (!fresh)
			return false;
		if (pa_context_connect(fresh, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
			pa_context_unref(fresh);
			return false;
		}
		// Keep the render target and device list while the new context
		// enumerates. No operation from the old listing can finish now.
		releaseContext();
		listing = refreshPending = false;
		requestedDefault.clear();
		context = fresh;
		pa_context_set_state_callback(context, stateChanged, this);
		pa_threaded_mainloop_signal(loop, 0);
		return true;
	}

	static void startupDefaultDone(pa_context *context, int success, void *userdata)
	{
		auto &command = *static_cast<Command *>(userdata);
		command.success = success != 0;
		command.done = true;
		defaultDone(context, success, command.owner);
		pa_threaded_mainloop_signal(command.owner->loop, 0);
	}
};

OutputMonitor::OutputMonitor(const std::string &virtualSink, std::function<void()> changed)
	: impl(std::make_unique<Impl>(virtualSink, std::move(changed))) {}
OutputMonitor::~OutputMonitor() = default;

bool OutputMonitor::start(std::string &error, StartupCancellation *cancel)
{
	if (cancel && cancel->requested()) {
		error = "startup cancelled";
		return false;
	}
	auto &s = *impl;
	s.loop = pa_threaded_mainloop_new();
	if (s.loop == nullptr) {
		error = "cannot create output device monitor";
		return false;
	}
	/* WirePlumber gives Flatpak playback clients read/execute access only.
	 * This connection manages defaults and jack ports, so declare its actual
	 * role just like other audio-control applications. Audio streams use
	 * their own capture/playback connection. */
	auto *properties = pa_proplist_new();
	if (properties == nullptr) {
		error = "cannot create output manager properties";
		return false;
	}
	pa_proplist_sets(properties, "media.category", "Manager");
	/* Owned by the monitor, not by the context: a reconnect builds a new
	 * context from the same properties, so they must outlive it. */
	s.props = properties;
	s.api = pa_threaded_mainloop_get_api(s.loop);
	s.context = pa_context_new_with_proplist(s.api,
		"SauceFX outputs", properties);
	if (s.context == nullptr) {
		error = "cannot create PulseAudio client";
		return false;
	}
	pa_context_set_state_callback(s.context, Impl::stateChanged, &s);
	if (pa_context_connect(s.context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0 ||
	    pa_threaded_mainloop_start(s.loop) < 0) {
		error = "cannot connect to PipeWire Pulse server";
		return false;
	}
	s.running = true;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	for (;;) {
		if (cancel && cancel->requested()) {
			error = "startup cancelled";
			return false;
		}
		std::unique_lock<std::mutex> lock(s.mutex);
		s.ready.wait_for(lock, std::chrono::milliseconds(100), [&] {
			return s.failed || s.data.connected;
		});
		if (s.data.connected)
			return true;
		if (s.failed || std::chrono::steady_clock::now() >= deadline) {
			error = "cannot enumerate audio outputs (is pipewire-pulse running?)";
			return false;
		}
	}
}

std::shared_ptr<const OutputSnapshot> OutputMonitor::snapshot() const
{
	std::lock_guard<std::mutex> lock(impl->mutex);
	if (!impl->published)
		impl->published = std::make_shared<const OutputSnapshot>(impl->data);
	return impl->published;
}

bool OutputMonitor::listNullSinks(std::vector<SinkModule> &modules, StartupCancellation *cancel)
{
	modules.clear();
	return impl->execute(cancel, [&](auto *command) {
		command->modules = &modules;
		return pa_context_get_module_info_list(impl->context, Impl::moduleInfo, command);
	});
}

bool OutputMonitor::loadNullSink(const std::string &arguments, StartupCancellation *cancel)
{
	return impl->execute(cancel, [&](auto *command) -> pa_operation * {
		// A worker can finish the module scan just as Quit interrupts
		// reconnect. Check under the same mainloop lock as beginShutdown.
		if (impl->shutdownDeadline)
			return nullptr;
		return pa_context_load_module(impl->context, "module-null-sink", arguments.c_str(),
			Impl::moduleLoaded, command);
	});
}

bool OutputMonitor::unloadNullSink(const SinkModule &module, StartupCancellation *cancel)
{
	return impl->execute(cancel, [&](auto *command) -> pa_operation * {
		if (module.generation != impl->generation)
			return nullptr;
		return pa_context_unload_module(impl->context, module.index, Impl::commandDone, command);
	});
}

bool OutputMonitor::setDefault(const std::string &name, StartupCancellation *cancel)
{
	return impl->execute(cancel, [&](auto *command) {
		// Cancelling a submitted operation only suppresses its callback.
		// Keep a startup switch pending until we see a post-reply snapshot,
		// so Quit can restore the previous default even if the reply is lost.
		auto *op = pa_context_set_default_sink(impl->context, name.c_str(),
			impl->shutdownDeadline ? Impl::commandDone : Impl::startupDefaultDone, command);
		if (op && !impl->shutdownDeadline)
			impl->markDefaultPending(name);
		return op;
	});
}

bool OutputMonitor::restoreDefault(const std::string &name)
{
	// A stalled Pulse server may resume during Quit. Check for a newer
	// system choice before queueing a write from our last subscription.
	// An unconfirmed switch of our own still needs its matching restore.
	if (!snapshot()->pendingDefaults) {
		if (!impl->execute(nullptr, [&](auto *command) {
			return pa_context_get_server_info(impl->context, Impl::currentDefault, command);
		}))
			return false;
		auto current = snapshot();
		if (current->defaultSink != impl->virtualSink && !isFallbackSink(current->defaultSink))
			return current->connected;
	}
	return setDefault(name);
}

void OutputMonitor::beginShutdown()
{
	pa_threaded_mainloop_lock(impl->loop);
	impl->shutdownDeadline = pa_rtclock_now() + 500 * PA_USEC_PER_MSEC;
	if (impl->reconnectEvent) {
		impl->api->time_free(impl->reconnectEvent);
		impl->reconnectEvent = nullptr;
	}
	pa_threaded_mainloop_signal(impl->loop, 0);
	pa_threaded_mainloop_unlock(impl->loop);
}

bool OutputMonitor::requestDefault(const std::string &name, bool retry)
{
	pa_threaded_mainloop_lock(impl->loop);
	pa_operation *op = nullptr;
	if (!impl->shutdownDeadline && impl->context && pa_context_get_state(impl->context) == PA_CONTEXT_READY &&
	    !(retry && impl->recheckDefault(name)))
		op = pa_context_set_default_sink(impl->context, name.c_str(), Impl::defaultDone, impl.get());
	const bool sent = op != nullptr;
	if (op) {
		pa_operation_unref(op);
		impl->markDefaultPending(name);
	}
	pa_threaded_mainloop_unlock(impl->loop);
	return sent;
}

bool OutputMonitor::requestPort(const std::string &name, const std::string &port)
{
	pa_threaded_mainloop_lock(impl->loop);
	pa_operation *op = nullptr;
	if (!impl->shutdownDeadline && impl->context && pa_context_get_state(impl->context) == PA_CONTEXT_READY)
		op = pa_context_set_sink_port_by_name(impl->context, name.c_str(), port.c_str(),
			Impl::requestDone, impl.get());
	const bool sent = op != nullptr;
	if (op)
		pa_operation_unref(op);
	pa_threaded_mainloop_unlock(impl->loop);
	return sent;
}

} // namespace saucefx
