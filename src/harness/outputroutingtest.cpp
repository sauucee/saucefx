/* Integration regression for physical output discovery, hot-plug and routing.
 * Run only through outputroutingtest.sh, on its private PipeWire/Pulse server. */
#include "fxpw.h"
#include "outputs.h"
#include <pipewire/pipewire.h>
#include <pulse/pulseaudio.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Fail selected stream connections while Pulse and the rest of the bridge
// still run normally.
static std::atomic<bool> rejectRender{false};
static std::atomic<int> rejections{0};
static std::atomic<int> captureFailuresLeft{0};
extern "C" decltype(pw_stream_connect) __real_pw_stream_connect;
extern "C" int __wrap_pw_stream_connect(pw_stream *stream, pw_direction direction,
	uint32_t target, pw_stream_flags flags, const spa_pod **params, uint32_t count)
{
	if (direction == PW_DIRECTION_OUTPUT && rejectRender) {
		++rejections;
		return -EIO;
	}
	if (direction == PW_DIRECTION_INPUT && captureFailuresLeft > 0) {
		--captureFailuresLeft;
		return -EIO;
	}
	return __real_pw_stream_connect(stream, direction, target, flags, params, count);
}

using PulseClock = std::chrono::steady_clock;
static bool recordPulseAttempts = false;
static std::mutex pulseAttemptsMutex;
static std::vector<PulseClock::time_point> pulseAttempts;
static std::atomic<bool> staleDefault{false};
static std::atomic<unsigned> staleReplies{0};
extern "C" decltype(pa_context_connect) __real_pa_context_connect;
extern "C" int __wrap_pa_context_connect(pa_context *context, const char *server,
	pa_context_flags_t flags, const pa_spawn_api *api)
{
	staleDefault = false;
	if (recordPulseAttempts) {
		std::lock_guard<std::mutex> lock(pulseAttemptsMutex);
		pulseAttempts.push_back(PulseClock::now());
	}
	return __real_pa_context_connect(context, server, flags, api);
}

// After a rapid change, one Pulse connection can keep reporting the previous
// sink even after the server accepted a write. Fresh clients see the real one.
extern "C" decltype(pa_context_get_server_info) __real_pa_context_get_server_info;
extern "C" pa_operation *__wrap_pa_context_get_server_info(pa_context *context,
	pa_server_info_cb_t callback, void *userdata)
{
	if (!staleDefault)
		return __real_pa_context_get_server_info(context, callback, userdata);
	// Keep the original reply timing and allow Pulse to cancel outstanding
	// operations when the monitor replaces this connection.
	struct Reply { pa_server_info_cb_t callback; void *userdata; };
	static thread_local std::deque<Reply> replies;
	replies.push_back({callback, userdata});
	return __real_pa_context_get_server_info(context, [](pa_context *c, const pa_server_info *info, void *data) {
		const auto &reply = *static_cast<Reply *>(data);
		if (!info)
			return reply.callback(c, nullptr, reply.userdata);
		auto copy = *info;
		copy.default_sink_name = "Test_Default";
		++staleReplies;
		reply.callback(c, &copy, reply.userdata);
	}, &replies.back());
}

static void require(bool condition, const std::string &message)
{
	if (!condition)
		throw std::runtime_error(message);
}

static std::string capture(const std::string &command)
{
	/* Fixture setup/teardown is privileged; the bridge must independently
	 * declare its manager role on its own connection. */
	FILE *pipe = popen(("env PULSE_PROP=media.category=Manager " + command).c_str(), "r");
	require(pipe != nullptr, "cannot run " + command);
	std::string result;
	char line[512];
	while (fgets(line, sizeof(line), pipe))
		result += line;
	require(pclose(pipe) == 0, "command failed: " + command);
	while (!result.empty() && (result.back() == '\n' || result.back() == '\r'))
		result.pop_back();
	return result;
}

/* Non-throwing variant for conditions polled while the fixture deliberately
 * stops Pulse. A poll that lands before the shell has resumed the server (or
 * while the daemon is being torn down) must read as "not yet", not abort the
 * whole run: the caller's waitFor deadline still decides the outcome. */
static bool tryCapture(const std::string &command, std::string *out)
{
	FILE *pipe = popen(("env PULSE_PROP=media.category=Manager " + command +
		" 2>/dev/null").c_str(), "r");
	if (!pipe)
		return false;
	std::string result;
	char line[512];
	while (fgets(line, sizeof(line), pipe))
		result += line;
	if (pclose(pipe) != 0)
		return false;
	while (!result.empty() && (result.back() == '\n' || result.back() == '\r'))
		result.pop_back();
	*out = std::move(result);
	return true;
}

static bool defaultIs(const std::string &sink)
{
	std::string value;
	return tryCapture("pactl get-default-sink", &value) && value == sink;
}

static void waitFor(const std::string &message, const std::function<bool()> &condition)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	do {
		if (condition()) {
			printf("PASS: %s\n", message.c_str());
			return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	} while (std::chrono::steady_clock::now() < deadline);
	throw std::runtime_error("timed out: " + message);
}

static std::string addSink(const char *name, int priority, const char *bus = "pci")
{
	return capture(std::string("pactl load-module module-null-sink sink_name=") + name +
		" sink_properties='device.description=" + name + " device.bus=" + bus +
		" priority.session=" + std::to_string(priority) + "'");
}

static void removeSink(const std::string &module)
{
	capture("pactl unload-module " + module);
}

static bool listed(FXPW *engine, const char *name)
{
	std::vector<FXPWOutput> devices(32);
	const auto count = fxpw_get_outputs(engine, devices.data(), devices.size());
	for (size_t i = 0; i < count && i < devices.size(); ++i)
		if (devices[i].name == std::string(name))
			return true;
	return false;
}

static void targetIs(FXPW *engine, const std::string &name)
{
	waitFor("render links target " + (name.empty() ? std::string("no device") : name), [&] {
		FXPWOutputState state{};
		fxpw_get_output_state(engine, &state);
		if (state.active_name != name)
			return false;
		return system(("python3 ./harness/outputgraphtest.py " +
			(name.empty() ? "none" : name)).c_str()) == 0;
	});
}

static void captureRetryTest(FXPW *engine)
{
	saucefx::OutputMonitor fixture("SauceFXDeviceTest");
	std::string error;
	require(fixture.start(error), error);
	std::vector<saucefx::SinkModule> modules;
	require(fixture.listNullSinks(modules), "list virtual sinks");
	const auto sink = std::find_if(modules.begin(), modules.end(), [](const auto &m) {
		return m.arguments.find("sink_name=SauceFXDeviceTest ") == 0;
	});
	require(sink != modules.end(), "find the running engine's sink");

	// Pulse can recreate the module even when PipeWire can't attach capture.
	// The three waits of 500, 1000 and 2000 ms must add up to at least 3.5 s.
	captureFailuresLeft = 2;
	const auto start = std::chrono::steady_clock::now();
	require(fixture.unloadNullSink(*sink), "trigger a capture reconnect");
	waitFor("capture recovers after two rejected connections", [&] {
		return captureFailuresLeft == 0 && fxpw_is_connected(engine);
	});
	const auto delay = std::chrono::steady_clock::now() - start;
	printf("Capture recovered in %.3f s after two failures\n", std::chrono::duration<double>(delay).count());
	require(delay >= std::chrono::milliseconds(3500),
		"successful Pulse respawns must not reset the capture retry delay");
}

static void policyTests()
{
	saucefx::OutputSnapshot snapshot;
	snapshot.connected = true;
	saucefx::OutputDevice internal;
	internal.name = "built-in";
	internal.ports = {{"lineout", "Line Out", true, 9000},
		{"headphones", "Headphones", false, 9900}};
	internal.activePort = "lineout";
	require(internal.available() && !internal.available("headphones"),
		"unplugged headphone jack must be unavailable");
	internal.ports[1].available = true;
	require(internal.hasAvailablePort("headphones") && !internal.hasAvailablePort(""),
		"only an existing plugged jack may be activated");
	snapshot.devices = {internal};
	snapshot.automaticSink = internal.name;
	require(saucefx::chooseOutput(snapshot, "missing-headset")->name == internal.name,
		"missing preferred headset must fall back");
	snapshot.devices[0].ports[0].available = false;
	snapshot.devices[0].ports[1].available = false;
	require(saucefx::chooseOutput(snapshot, "built-in") == nullptr,
		"sink with no available ports must not be rendered to");
	snapshot.devices[0].ports.clear();
	require(saucefx::chooseOutput(snapshot, "built-in") != nullptr,
		"portless USB/Bluetooth sinks must be usable");
	require(saucefx::chooseOutput(snapshot, "built-in", "stale-jack") != nullptr,
		"a portless sink stays selectable with a stale remembered port");
	require(!snapshot.devices[0].hasAvailablePort("stale-jack"),
		"never request a remembered port on a portless device");
	snapshot.devices[0].name = "auto_null.2";
	require(saucefx::chooseOutput(snapshot, "auto_null.2") == nullptr,
		"a numbered dummy sink must not become the render target");
	snapshot.devices[0].name = internal.name;
	snapshot.connected = false;
	require(saucefx::chooseOutput(snapshot, "built-in") == nullptr,
		"disconnected monitor must not expose a render target");
	puts("PASS: wired jack availability and missing-device fallback policy");
}

static int cancelAtDeadline(void *ctx)
{
	using Clock = std::chrono::steady_clock;
	return Clock::now() >= *static_cast<Clock::time_point *>(ctx);
}

static void cancelStartupTest()
{
	using Clock = std::chrono::steady_clock;
	for (int delay : {0, 150}) {
		auto start = Clock::now();
		auto deadline = start + std::chrono::milliseconds(delay);
		saucefx::StartupCancellation cancel{cancelAtDeadline, &deadline};
		std::string error;
		saucefx::OutputMonitor monitor("SauceFXDeviceTest");
		require(!monitor.start(error, &cancel) && error == "startup cancelled" &&
			Clock::now() - start < std::chrono::seconds(1),
			"startup cancellation must interrupt a stalled Pulse connection");
	}
	puts("PASS: cancel startup before and during Pulse enumeration");
}

static void stalledPulseTest(const std::string &base)
{
	using Clock = std::chrono::steady_clock;
	auto sink = addSink("Test_Peripheral", 2000);
	capture("pactl set-default-sink Test_Peripheral");
	auto waitDefault = [](const std::string &sink) {
		waitFor("default is " + sink, [&] { return defaultIs(sink); });
	};
	auto pause = [&](const std::string &step) {
		std::ofstream(base + step) << "pause\n";
		waitFor("fixture stalled Pulse for " + step, [&] {
			return std::ifstream(base + step + ".paused").good();
		});
	};
	auto resume = [&](const std::string &step) {
		std::ofstream(base + step + ".done") << "resume\n";
	};
	{
		saucefx::OutputMonitor startup("SauceFXDeviceTest");
		std::string error;
		require(startup.start(error), error);
		pause("scan");
		std::vector<saucefx::SinkModule> modules;
		const auto scan = Clock::now();
		auto deadline = scan + std::chrono::milliseconds(150);
		saucefx::StartupCancellation cancel{cancelAtDeadline, &deadline};
		require(!startup.listNullSinks(modules, &cancel) && cancel.cancelled &&
			Clock::now() - scan < std::chrono::seconds(1),
			"Quit must interrupt a module scan after initial Pulse enumeration");
		resume("scan");
		require(startup.listNullSinks(modules) && !modules.empty(),
			"the cancelled module scan must not interfere with subsequent requests");
		puts("PASS: interrupt startup module scan and discard its late reply");
	}
	char error[256]{};
	std::unique_ptr<FXPW, decltype(&fxpw_stop)> engine(
		fxpw_start("SauceFXStallTest", nullptr, "Test_Peripheral", 1, 0, 0, 0,
			error, sizeof(error)), fxpw_stop);
	require(engine != nullptr, error);
	waitDefault("SauceFXStallTest");
	pause("switch");
	const auto start = Clock::now();
	// The second request sees a stale snapshot. The last choice must win.
	for (int on : {0, 1, 0})
		fxpw_route_default(engine.get(), on);
	const auto switchDuration = Clock::now() - start;
	resume("switch");
	require(switchDuration < std::chrono::milliseconds(400),
		"a stopped Pulse server blocked the output selector");
	waitDefault("Test_Peripheral");
	waitFor("Direct switch confirmed", [&] { return !fxpw_output_pending(engine.get()); });
	pause("reverse");
	// The final Direct request matches the old snapshot. It is still in
	// flight until the server consumes the queued switch to processed audio.
	for (int on : {1, 0})
		require(fxpw_route_default(engine.get(), on) == 0, "switch to Direct");
	std::this_thread::sleep_for(std::chrono::milliseconds(150));
	const bool pending = fxpw_output_pending(engine.get());
	for (int on : {1, 0, 1})
		require(fxpw_route_default(engine.get(), on) == 0, "switch back to processed audio");
	resume("reverse");
	waitDefault("SauceFXStallTest");
	waitFor("latest processed switch confirmed", [&] { return !fxpw_output_pending(engine.get()); });
	require(pending, "an old snapshot reported an unprocessed command as complete");
	pause("stop");
	const auto stop = Clock::now();
	engine.reset();
	const auto stopDuration = Clock::now() - stop;
	resume("stop");
	require(stopDuration < std::chrono::seconds(2), "Quit waited for a stalled Pulse server");
	waitDefault("Test_Peripheral");
	waitFor("stalled Quit does not leave the next launch as the default", [] {
		return system("python3 ./harness/outputgraphtest.py --default Test_Peripheral") == 0;
	});
	engine.reset(fxpw_start("SauceFXStallTest", nullptr, "Test_Peripheral", 0, 0, 0, 0,
		error, sizeof(error)));
	require(engine != nullptr, error);
	// The stalled Quit could not unload its module, so the abandoned sink
	// must be reaped by this launch rather than left behind.
	waitFor("the next launch reaps the sink the stalled Quit abandoned", [] {
		std::string modules;
		return tryCapture("pactl list short modules", &modules) &&
		       modules.find("sink_name=SauceFXStallTest ") != std::string::npos;
	});
	pause("immediate");
	require(fxpw_route_default(engine.get(), 1) == 0, "enable before Quit");
	// Pulse resumes during cleanup, after the last pre-switch snapshot.
	resume("immediate");
	engine.reset();
	waitFor("immediate Quit restores both active and configured hardware defaults", [] {
		return system("python3 ./harness/outputgraphtest.py --default Test_Peripheral") == 0;
	});
	removeSink(sink);
	auto launch = [&](bool routed) {
		engine.reset(fxpw_start("SauceFXStallTest", nullptr, nullptr, routed, 0, 0, 0,
			error, sizeof(error)));
		require(engine != nullptr, error);
		if (routed)
			waitDefault("SauceFXStallTest");
	};
	launch(true);
	engine.reset();
	waitFor("Quit with no hardware clears the missing configured sink", [] {
		return capture("pw-metadata -n default").find("SauceFXStallTest") == std::string::npos;
	});

	// Native devices survive a Pulse daemon exit, as physical outputs do.
	for (const auto *name : {"Test_Native", "Test_Conference"}) {
		capture(std::string("pw-cli create-node adapter '{ factory.name=support.null-audio-sink "
			"node.name=") + name + " media.class=Audio/Sink object.linger=true audio.position=[ FL FR ] }'");
		waitFor(std::string("native device visible: ") + name, [&] {
			return capture("pactl list short sinks").find(name) != std::string::npos;
		});
	}
	// Preserve the user's newer output choice both when Pulse stays
	// stopped through Quit and when it processes queued commands mid-Quit.
	for (bool waking : {false, true}) {
		capture("pactl set-default-sink Test_Native");
		waitDefault("Test_Native");
		launch(true);
		const auto *step = waking ? "waking" : "external";
		pause(step);
		capture("pw-metadata -n default 0 default.configured.audio.sink "
			"'{\"name\":\"Test_Conference\"}' Spa:String:JSON");
		waitFor("native output choice bypassed the stalled Pulse connection", [] {
			return system("python3 ./harness/outputgraphtest.py --default Test_Conference") == 0;
		});
		if (waking)
			resume(step);
		engine.reset();
		if (!waking)
			resume(step);
		waitDefault("Test_Conference");
	}
	launch(true);
	pause("loss");
	waitFor("engine detects Pulse shutdown", [&] { return !fxpw_is_connected(engine.get()); });
	engine.reset();
	waitFor("Quit while reconnecting releases the missing configured sink", [] {
		return system("python3 ./harness/outputgraphtest.py --default Test_Conference") == 0;
	});
	resume("loss");
	waitFor("Pulse restarted", [&] { return std::ifstream(base + "loss.restart").good(); });
	launch(false);
	targetIs(engine.get(), "Test_Conference");
	waitDefault("Test_Conference");
}

static void pulseRestartTest(const char *readyFile)
{
	using namespace std::chrono_literals;
	recordPulseAttempts = true;
	std::string error;
	auto monitor = std::make_unique<saucefx::OutputMonitor>("SauceFXDeviceTest");
	require(monitor->start(error), error);
	const auto original = monitor->snapshot();
	auto waitForAttempt = [](size_t index) {
		PulseClock::time_point attempt;
		waitFor("Pulse connection attempt " + std::to_string(index + 1), [&] {
			std::lock_guard<std::mutex> lock(pulseAttemptsMutex);
			if (pulseAttempts.size() <= index)
				return false;
			attempt = pulseAttempts[index];
			return true;
		});
		return attempt;
	};
	auto checkInterval = [](PulseClock::duration elapsed, std::chrono::milliseconds expected) {
		require(elapsed >= expected - 100ms && elapsed < expected + 1s,
			"Pulse reconnect interval expected " + std::to_string(expected.count()) +
			" ms, observed " +
			std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()) + " ms");
	};

	auto previous = PulseClock::now();
	std::ofstream(readyFile) << "ready\n";
	waitFor("monitor detects private Pulse shutdown", [&] {
		return !monitor->snapshot()->connected;
	});
	const auto disconnected = monitor->snapshot();
	require(original->connected && disconnected != original, "a published snapshot changed in place");
	const auto start = std::clock();
	size_t nextAttempt = 1; // The initial connection has index 0.
	for (auto expected : {1000ms, 2000ms, 4000ms, 4000ms}) {
		const auto attempt = waitForAttempt(nextAttempt++);
		checkInterval(attempt - previous, expected);
		previous = attempt;
	}
	const double cpu = double(std::clock() - start) / CLOCKS_PER_SEC;
	printf("Pulse unavailable through four retries, used %.3f s CPU\n", cpu);
	require(!monitor->snapshot()->connected && cpu < 0.3,
		"a disconnected output monitor must back off between retries");
	std::ofstream(std::string(readyFile) + ".restart") << "restart\n";
	waitFor("monitor enumerates the replacement Pulse server", [&] {
		auto snapshot = monitor->snapshot();
		auto *target = saucefx::chooseOutput(*snapshot, "Test_Recovery");
		return target != nullptr && target->name == "Test_Recovery";
	});
	require(!disconnected->connected && monitor->snapshot() == monitor->snapshot(),
		"unchanged device lists should reuse an immutable snapshot");
	{
		saucefx::OutputMonitor shuttingDown("SauceFXDeviceTest");
		require(shuttingDown.start(error), error);
		shuttingDown.beginShutdown();
		require(!shuttingDown.loadNullSink("sink_name=Test_TooLate"),
			"a reconnect must not create a new sink after shutdown begins");
	}
	{
		std::lock_guard<std::mutex> lock(pulseAttemptsMutex);
		nextAttempt = pulseAttempts.size();
	}
	const auto secondOutage = PulseClock::now();
	std::ofstream(std::string(readyFile) + ".stop") << "stop\n";
	waitFor("replacement Pulse server stops", [&] { return !monitor->snapshot()->connected; });
	checkInterval(waitForAttempt(nextAttempt) - secondOutage, 1000ms);
	const auto shutdown = PulseClock::now();
	monitor->beginShutdown();
	monitor.reset();
	require(PulseClock::now() - shutdown < 1s, "pending Pulse retry must not delay shutdown");
	puts("PASS: Pulse retry delay resets after enumeration and shutdown stays prompt");
}

int main(int argc, char **argv)
{
	try {
		require(getenv("SAUCEFX_TEST_ISOLATED") != nullptr,
			"use outputroutingtest.sh to isolate audio from the desktop");
		if (argc == 3 && std::string(argv[1]) == "--stalled") {
			stalledPulseTest(argv[2]);
			return 0;
		}
		if (argc == 2) {
			if (std::string(argv[1]) == "--cancel")
				cancelStartupTest();
			else
				pulseRestartTest(argv[1]);
			return 0;
		}
		policyTests();
		auto first = addSink("Test_First", 2000);
		auto second = addSink("Test_Default", 1000);
		capture("pactl set-default-sink Test_Default");
		require(system("pactl --client-name='SauceFX outputs' set-default-sink Test_First >/dev/null 2>&1") != 0,
			"test server must deny default changes to a non-manager client");
		puts("PASS: sandbox-style restrictions reject non-manager output control");
		char error[256]{};
		using Engine = std::unique_ptr<FXPW, decltype(&fxpw_stop)>;
		Engine engine(fxpw_start("SauceFXDeviceTest", nullptr, "Test_First",
			1, 0, 0, 0, error, sizeof(error)), fxpw_stop);
		require(engine != nullptr, error);
		targetIs(engine.get(), "Test_First");
		waitFor("CLI made the virtual sink default", [] {
			return capture("pactl get-default-sink") == "SauceFXDeviceTest";
		});
		waitFor("initial default confirmed", [&] { return !fxpw_output_pending(engine.get()); });
		staleDefault = true;
		capture("pactl set-default-sink Test_Default");
		waitFor("a stale monitor reports the old default after the switch", [&] {
			return staleReplies >= 2 && capture("pactl get-default-sink") == "SauceFXDeviceTest";
		});
		waitFor("accepted default confirmed despite stale replies on the first connection", [&] {
			return !fxpw_output_pending(engine.get()) &&
				capture("pactl get-default-sink") == "SauceFXDeviceTest";
		});
		targetIs(engine.get(), "Test_First");
		// Quit before the next retry can replace a second stale connection.
		staleReplies = 0;
		staleDefault = true;
		capture("pactl set-default-sink Test_Default");
		waitFor("second switch took effect with a stale monitor", [&] {
			return staleReplies >= 2 && capture("pactl get-default-sink") == "SauceFXDeviceTest";
		});
		require(staleDefault && fxpw_output_pending(engine.get()), "quit during stale confirmation");
		engine.reset();
		waitFor("CLI --default restores the previous default even with --out", [] {
			return system("python3 ./harness/outputgraphtest.py --default Test_Default") == 0;
		});
		engine.reset(fxpw_start("SauceFXDeviceTest", nullptr, nullptr,
			1, 0, 0, 0, error, sizeof(error)));
		require(engine != nullptr, error);
		targetIs(engine.get(), "Test_Default");
		require(listed(engine.get(), "Test_First") && listed(engine.get(), "Test_Default") &&
			!listed(engine.get(), "SauceFXDeviceTest"), "live output list must exclude its virtual sink");
		require(fxpw_set_output(engine.get(), "SauceFXDeviceTest", "") != 0,
			"self-feedback selection must be rejected");
		require(fxpw_set_output(engine.get(), "auto_null.2", "") != 0,
			"numbered dummy outputs must be rejected");
		rejectRender = true;
		require(fxpw_set_output(engine.get(), "Test_First", "") == 0, "submit failed output");
		waitFor("render connection rejected", [] { return rejections.load() > 0; });
		for (int i = 0; i < 4; ++i) {
			fxpw_set_output(engine.get(), "Test_First", "");
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
		}
		require(rejections == 1, "a failing render connection must back off across worker events");
		FXPWOutputState failed{};
		fxpw_get_output_state(engine.get(), &failed);
		require(!failed.active_name[0] && !failed.active_port[0] && fxpw_output_pending(engine.get()),
			"a successful Pulse default must not mask an unavailable render stream");
		rejectRender = false;
		targetIs(engine.get(), "Test_First");
		waitFor("retry restored the processed route", [&] { return !fxpw_output_pending(engine.get()); });
		fxpw_set_eq_band(engine.get(), 17, fxpw_get_eq_band_freq(engine.get(), 17), 3.25f);
		fxpw_set_effect_value(engine.get(), 0, 4.0f);
		require(fxpw_set_output(engine.get(), "Test_First", "stale-jack") == 0,
			"select a portless output with a stale jack preference");
		targetIs(engine.get(), "Test_First");
		fxpw_take_outputs_changed(engine.get());
		auto usb = addSink("Test_USB", 3000, "usb");
		waitFor("USB hot-plug notifies the output menu", [&] {
			return fxpw_take_outputs_changed(engine.get()) && listed(engine.get(), "Test_USB");
		});
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		targetIs(engine.get(), "Test_First");
		require(fxpw_set_output(engine.get(), "", "") == 0, "switch to automatic mode");
		targetIs(engine.get(), "Test_USB");
		capture("pactl set-default-sink Test_Default");
		targetIs(engine.get(), "Test_Default");
		waitFor("OS default change keeps system audio processed", [&] {
			return capture("pactl get-default-sink") == "SauceFXDeviceTest";
		});
		removeSink(usb);
		auto bluetooth = addSink("Test_Bluetooth", 4000, "bluetooth");
		targetIs(engine.get(), "Test_Bluetooth");
		require(fxpw_set_output(engine.get(), "Test_Bluetooth", "") == 0, "remember headset");
		fxpw_take_outputs_changed(engine.get());
		removeSink(bluetooth);
		waitFor("headset loss notifies the output menu", [&] {
			return fxpw_take_outputs_changed(engine.get()) && !listed(engine.get(), "Test_Bluetooth");
		});
		targetIs(engine.get(), "Test_First");
		FXPWOutputState state{};
		fxpw_get_output_state(engine.get(), &state);
		require(std::string(state.preferred_name) == "Test_Bluetooth", "retain headset preference");
		bluetooth = addSink("Test_Bluetooth", 4000, "bluetooth");
		targetIs(engine.get(), "Test_Bluetooth");
		require(std::fabs(fxpw_get_eq_band_boostcut(engine.get(), 17) - 3.25f) < 0.01f &&
			std::fabs(fxpw_get_effect_value(engine.get(), 0) - 4.0f) < 0.1f,
			"output changes must preserve DSP settings");
		puts("PASS: EQ and effects survive output switches and headset reconnect");
		removeSink(first);
		removeSink(second);
		removeSink(bluetooth);
		targetIs(engine.get(), "");
		require(fxpw_route_default(engine.get(), 0) == 0, "disable routing with no hardware");
		second = addSink("Test_Default", 1000);
		targetIs(engine.get(), "Test_Default");
		waitFor("route-off restores a newly available physical output", [&] {
			return capture("pactl get-default-sink") == "Test_Default";
		});
		require(fxpw_route_default(engine.get(), 1) == 0, "reenable routing");
		engine.reset();
		waitFor("shutdown restores connected output", [&] {
			return capture("pactl get-default-sink") == "Test_Default";
		});
		removeSink(second);
		engine.reset(fxpw_start("SauceFXDeviceTest", nullptr, nullptr,
			1, 0, 0, 0, error, sizeof(error)));
		require(engine != nullptr, error);
		targetIs(engine.get(), "");
		usb = addSink("Test_LateUSB", 3000, "usb");
		targetIs(engine.get(), "Test_LateUSB");
		captureRetryTest(engine.get());
		targetIs(engine.get(), "Test_LateUSB");
		engine.reset();
		removeSink(usb);
		puts("PASS: start without hardware, then connect a late output");
		return 0;
	} catch (const std::exception &error) {
		fprintf(stderr, "FAIL: %s\n", error.what());
		return 1;
	}
}
