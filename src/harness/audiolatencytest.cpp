/* Exercise the actual private audio callbacks with synthetic PipeWire buffers.
 * Only dequeue/queue are replaced: no daemon, device or desktop routing is used. */
#include "../pwbridge/fxpw.cpp"

#include <stdexcept>
#include <vector>

static pw_buffer *test_buffer;

// Count the DSP's C allocator calls on the capture thread only. Background
// registry writes and the test fixture's own setup must not affect this test.
static thread_local bool track_heap;
static thread_local unsigned heap_calls;
extern "C" void *__real_malloc(size_t);
extern "C" void *__real_calloc(size_t, size_t);
extern "C" void *__real_realloc(void *, size_t);
extern "C" void __real_free(void *);
extern "C" void *__wrap_malloc(size_t size)
{
	heap_calls += track_heap;
	return __real_malloc(size);
}
extern "C" void *__wrap_calloc(size_t count, size_t size)
{
	heap_calls += track_heap;
	return __real_calloc(count, size);
}
extern "C" void *__wrap_realloc(void *p, size_t size)
{
	heap_calls += track_heap;
	return __real_realloc(p, size);
}
extern "C" void __wrap_free(void *p)
{
	heap_calls += track_heap && p;
	__real_free(p);
}

extern "C" pw_buffer *pw_stream_dequeue_buffer(pw_stream *)
{
	return test_buffer;
}

extern "C" int pw_stream_queue_buffer(pw_stream *, pw_buffer *buffer)
{
	if (buffer != test_buffer)
		throw std::runtime_error("queued the wrong buffer");
	return 0;
}

static void require(bool condition, const char *message)
{
	if (!condition)
		throw std::runtime_error(message);
}

struct Buffer {
	std::vector<float> samples;
	spa_chunk chunk{};
	spa_data data{};
	spa_buffer spa{};
	pw_buffer pw{};
	spa_io_rate_match rate_match{};

	void request(uint32_t frames)
	{
#if PW_CHECK_VERSION(0, 3, 50)
		pw.requested = frames;
#endif
		rate_match.size = frames;
	}

	Buffer(FXPW &engine, size_t capacity, uint32_t requested) : samples(capacity * 2, -1.0f)
	{
		data.data = samples.data();
		data.maxsize = samples.size() * sizeof(float);
		data.chunk = &chunk;
		spa.n_datas = 1;
		spa.datas = &data;
		pw.buffer = &spa;
		request(requested);
		render_io_changed(&engine, SPA_IO_RateMatch, &rate_match, sizeof(rate_match));
		test_buffer = &pw;
	}
};

static std::vector<float> ramp(size_t frames)
{
	std::vector<float> samples(frames * 2);
	for (size_t i = 0; i < frames; ++i) {
		samples[i * 2] = static_cast<float>(i);
		samples[i * 2 + 1] = -static_cast<float>(i);
	}
	return samples;
}

static void requestedFrames()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	auto input = ramp(512);
	ring_push(&engine.ring, input.data(), 512);
	Buffer output(engine, 8192, 256);
	render_process(&engine);
	require(output.chunk.size == 256 * 2 * sizeof(float),
		"render must submit the requested frames, not buffer capacity");
	require(output.pw.size == 256, "queued frame count must be reported to PipeWire");
	require(ring_avail(&engine.ring) == 256, "normal queued audio must not be discarded");
	require(output.samples[510] == 255 && output.samples[511] == -255,
		"normal stereo audio must stay in order");
	require(output.samples[512] == -1.0f, "render must not write beyond requested frames");
	puts("PASS: requested frame count and normal stereo ordering");
}

static void cancelledStartup()
{
	FXPW engine{};
	engine.quiet = true;
	engine.state = FXPW_STATE_PREFILL;
	engine.stop_requested = true;
	engine.rate = 48000;
	timer_tick(&engine, 1);
	require(!engine.ready && engine.state != FXPW_STATE_RUN,
		"a pending Quit must win over the final startup tick");
	set_error(&engine, "startup cancelled");
	char name[16]{};
	std::thread worker([&] {
		bridge_thread_main(&engine);
		pthread_getname_np(pthread_self(), name, sizeof(name));
	});
	worker.join();
	require(strcmp(name, "saucefx-worker") == 0, "idle benchmark must identify the bridge worker");
	require(engine.session_seq == 0 && engine.loop == nullptr,
		"a cancelled worker must not open a new audio session");
	puts("PASS: cancellation before worker startup and at the final startup tick");
}

static void idleWorkerDeadlines()
{
	using namespace std::chrono_literals;
	FXPW engine{};
	engine.quiet = true;
	engine.state = FXPW_STATE_RUN;
	engine.holding_capture = false;
	engine.settled = true;
	engine.output_stable = true;
	const auto tick = std::chrono::steady_clock::now();
	const auto interval = [&] { return worker_interval(&engine, tick); };
	require(interval() >= 30s, "healthy idle graph still polls every second");
	engine.output_stable = false;
	require(interval() == 1s, "silent output failure must retry promptly");
	// A graph event advanced the worker clock 900 ms into a one-second
	// backoff. Starting another full second here would nearly double it.
	for (auto *retry : {&engine.route_retry_at, &engine.port_retry_at, &engine.render_retry_at}) {
		*retry = tick + 100ms;
		require(interval() == 100ms, "an unrelated event must not restart the output retry delay");
		*retry = tick + 1ms;
		require(interval() == 100ms, "imminent retries must still advance the worker clock");
		*retry = tick - 1ms;
		require(interval() == 1s, "expired retries must not keep polling");
		*retry = {};
	}
	engine.render_retry_at = tick + 800ms;
	engine.port_retry_at = tick + 350ms + 1us;
	require(interval() == 351ms, "service the earliest retry without rounding it down");
	engine.output_stable = true;
	require(interval() >= 30s, "a successful connection must cancel the short wait");
	engine.quiet = false;
	require(interval() <= 1s, "CLI statistics must continue while idle");
	engine.quiet = true;
	engine.settled = false;
	require(interval() <= 100ms, "audio wake must restore the active deadline");
	engine.settled = true;
	engine.holding_capture = true;
	require(interval() <= 100ms, "failed graph release must retry promptly");
	engine.holding_capture = false;
	engine.state = FXPW_STATE_PREFILL;
	require(interval() <= 100ms, "negotiation must keep the startup deadline");
	puts("PASS: only a healthy, silent desktop graph sleeps between notifications");
}

static void directConfirmationDuringBackoff()
{
	using namespace std::chrono;
	FXPW engine{};
	engine.restore_pending = true;
	const auto now = steady_clock::now();
	engine.route_retry_at = now + 1s;
	saucefx::OutputDevice speakers{};
	speakers.name = "speakers";
	saucefx::OutputSnapshot snapshot{};
	snapshot.defaultSink = speakers.name;
	update_default(&engine, snapshot, &speakers, now);
	require(engine.restore_pending, "a disconnected snapshot cannot confirm Direct");
	snapshot.connected = true;
	snapshot.pendingDefaults = 1;
	update_default(&engine, snapshot, &speakers, now);
	require(engine.restore_pending, "the current default can predate a queued route change");
	snapshot.pendingDefaults = 0;
	snapshot.defaultSink = "SauceFX";
	update_default(&engine, snapshot, &speakers, now);
	require(engine.restore_pending, "a stale default must not cancel a Direct retry");
	snapshot.defaultSink = speakers.name;
	update_default(&engine, snapshot, &speakers, now);
	require(!engine.restore_pending, "a retry delay must not defer confirmation of Direct");
	// A later system change belongs to the user, even with a pinned output.
	snapshot.defaultSink = "hdmi";
	update_default(&engine, snapshot, &speakers, now + 2s);
	require(!engine.restore_pending, "Direct must leave a newer system choice alone");
	puts("PASS: Direct releases the system default as soon as the server confirms the switch");
}

static void idleWorkerNotifications()
{
	using namespace std::chrono;
	pw_init(nullptr, nullptr);
	FXPW engine{};
	engine.quiet = true;
	engine.state = FXPW_STATE_RUN;
	engine.holding_capture = false;
	engine.settled = true;
	engine.outputs = std::make_unique<saucefx::OutputMonitor>("SauceFX");
	engine.loop = pw_loop_new(nullptr);
	require(engine.loop, "create local worker loop");
	// An empty eventfd alone could also mean no notification was sent.
	struct Probe {
		FXPW *engine;
		bool fired;
	} probe{&engine, false};
	engine.stream_event = pw_loop_add_io(engine.loop, engine.wake.fd, SPA_IO_IN, false,
		[](void *data, int fd, uint32_t mask) {
			auto &probe = *static_cast<Probe *>(data);
			probe.fired = true;
			stream_changed(probe.engine, fd, mask);
		}, &probe);
	require(engine.stream_event, "register the worker notification");
	// Bound a lost notification without waiting for the full idle fallback.
	bool expired = false;
	auto *watchdog = pw_loop_add_timer(engine.loop, [](void *data, uint64_t) {
		*static_cast<bool *>(data) = true;
	}, &expired);
	require(watchdog, "create worker watchdog");
	pw_loop_enter(engine.loop);
	const auto notified = [&](auto send) {
		probe.fired = expired = false;
		timespec limit{4, 0};
		require(pw_loop_update_timer(engine.loop, watchdog, &limit, nullptr, false) >= 0,
			"arm worker watchdog");
		engine.output_stable = true;
		// An old one-second fallback would return immediately here, before
		// the control thread signals the real PipeWire loop.
		auto tick = steady_clock::now() - 2s;
		std::thread control([&] {
			std::this_thread::sleep_for(50ms);
			send();
		});
		worker_iteration(&engine, tick);
		control.join();
		eventfd_t pending;
		return probe.fired && !expired && !engine.failed &&
			eventfd_read(engine.wake.fd, &pending) < 0 && errno == EAGAIN;
	};
	const bool changed = notified([&] { fxpw_set_output(&engine, "headphones", ""); });
	const bool stopped = notified([&] { request_stop(&engine); });
	pw_loop_leave(engine.loop);
	pw_loop_destroy_source(engine.loop, watchdog);
	session_teardown(&engine);
	pw_deinit();
	require(changed, "an idle worker must block until the output choice arrives and consume it");
	require(stopped && engine.stop_requested, "Quit must interrupt a long idle wait");
	puts("PASS: the sleeping PipeWire worker handles output changes and Quit");
}

static void captureOnSinkAnnouncement()
{
	// A player can already be sending to the new sink. Service only the
	// registry event and worker notification, with no 100 ms timer tick.
	// Connect to our own context so no desktop server or device is used.
	pw_init(nullptr, nullptr);
	FXPW engine{};
	engine.quiet = true;
	engine.loop = pw_loop_new(nullptr);
	require(engine.loop, "create local PipeWire loop");
	engine.ctx = pw_context_new(engine.loop, nullptr, 0);
	require(engine.ctx, "create local PipeWire context");
	engine.core = pw_context_connect_self(engine.ctx, nullptr, 0);
	require(engine.core, "connect to local PipeWire context");
	engine.state = FXPW_STATE_WAIT;
	engine.lease.tag = "test";
	strcpy(engine.sink_name, "SauceFX");
	const spa_dict_item items[] = {
		{PW_KEY_NODE_NAME, "SauceFX"}, {PW_KEY_MEDIA_CLASS, "Audio/Sink"},
		{PW_KEY_OBJECT_PATH, "saucefx/test"}, {PW_KEY_OBJECT_SERIAL, "151"},
	};
	const spa_dict props = SPA_DICT_INIT(items, 4);
	on_global(&engine, 42, PW_PERM_R, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &props);
	stream_changed(&engine, engine.wake.fd, SPA_IO_IN);
	const bool started = engine.capture && engine.state == FXPW_STATE_PREFILL;
	session_teardown(&engine);
	pw_deinit();
	require(started, "capture must start on sink announcement before the first polling tick");
	puts("PASS: capture starts as soon as the virtual sink is announced");
}

static void outputMenuChanges()
{
	FXPW engine{};
	engine.outputs = std::make_unique<saucefx::OutputMonitor>("SauceFX");
	// A rejected saved choice can appear as Disconnected even though the
	// bridge never routed audio. Choosing Direct must still clear that row.
	require(fxpw_set_output(&engine, "auto_null", "") != 0, "reject a saved dummy output");
	require(fxpw_take_outputs_changed(&engine), "the first Open must read the output list");
	require(!fxpw_take_outputs_changed(&engine), "unchanged outputs should not rebuild the menu");
	fxpw_route_default(&engine, 0);
	require(fxpw_take_outputs_changed(&engine) && !fxpw_take_outputs_changed(&engine),
		"Direct after a rejected preference must still refresh the menu once");
	engine.output_state.routed = 1;
	require(fxpw_set_output(&engine, "Missing", "headphone") == 0 &&
		fxpw_take_outputs_changed(&engine) && !fxpw_take_outputs_changed(&engine),
		"a disconnected preference needs one menu refresh even without a Pulse event");
	fxpw_route_default(&engine, 0);
	require(fxpw_take_outputs_changed(&engine), "Direct must remove the disconnected row");
	puts("PASS: the output menu refreshes only on changes");
}

static void renderTargetLoss()
{
	FXPW engine{};
	engine.quiet = true;
	engine.state = FXPW_STATE_RUN;
	engine.ready = true;
	engine.connected = true;
	render_state_changed(&engine, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_ERROR,
		"defined target not found");
	core_error(&engine, 12, 1, -ENOENT, "defined target not found");
	core_error(&engine, PW_ID_CORE, 1, -ENOENT, "unknown resource 4 op:2");
	require(engine.render_failed && engine.connected && !engine.reconnect_requested,
		"losing a render target must not restart capture or remove the sink");
	core_error(&engine, PW_ID_CORE, 2, -EPIPE, "connection lost");
	require(!engine.connected && engine.reconnect_requested,
		"a server disconnect must still rebuild the graph");
	puts("PASS: only server failures rebuild the audio graph");
}

static void invalidAudioChunks()
{
	FXPW engine{};
	saucefx::GapTrace trace;
	engine.trace = &trace;
	engine.ch = 2;
	engine.bypass = true;
	engine.has_render = true;
	Buffer input(engine, 64, 0);
	// There are 64 frames allocated, but only the first 8 are mapped.
	input.data.maxsize = 8 * 2 * sizeof(float);
	input.chunk.offset = 4 * 2 * sizeof(float);
	input.chunk.size = 8 * 2 * sizeof(float);
	capture_process(&engine);
	require(ring_avail(&engine.ring) == 0, "a malformed chunk must not enter the ring");
	input.spa.n_datas = 0;
	input.chunk.offset = 0;
	capture_process(&engine);
	require(ring_avail(&engine.ring) == 0, "an empty buffer must not enter the ring");
	input.spa.n_datas = 1;
	input.data.chunk = nullptr;
	capture_process(&engine);
	render_process(&engine);
	require(input.pw.size == 0, "missing chunk metadata cannot yield audio");
	saucefx::GapEvent event{};
	require(trace.capture.pop(event) && !strcmp(event.kind, "invalid_layout") && trace.observed == 0,
		"invalid input must be reported without inventing observed frames");
	require(trace.render.pop(event) && !strcmp(event.kind, "invalid_layout") && trace.rendered == 0,
		"invalid output must be reported without inventing rendered frames");
	puts("PASS: transient invalid buffer metadata is ignored");
}

static void bypassRejectsInvalidSamples()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	engine.bypass = true;
	engine.has_render = true;
	Buffer input(engine, 64, 0);
	input.chunk.size = 3 * 2 * sizeof(float);
	input.samples[0] = NAN;
	input.samples[1] = INFINITY;
	input.samples[2] = -INFINITY;
	input.samples[3] = 1e30f;
	input.samples[4] = 0.125f;
	input.samples[5] = -0.25f;
	capture_process(&engine);
	Buffer output(engine, 64, 3);
	render_process(&engine);
	for (int i = 0; i < 4; ++i)
		require(output.samples[i] == 0, "invalid raw sample reached the speakers");
	require(output.samples[4] == 0.125f && output.samples[5] == -0.25f,
		"raw bypass must preserve valid stereo samples");
	puts("PASS: malformed samples do not reach the raw bypass output");
}

static void earlyCaptureLoss()
{
	FXPW engine{};
	engine.quiet = true;
	engine.state = FXPW_STATE_PREFILL;
	capture_state_changed(&engine, PW_STREAM_STATE_CONNECTING, PW_STREAM_STATE_UNCONNECTED, nullptr);
	timer_tick(&engine, 25);
	require(engine.failed && !engine.ready, "a disconnected capture cannot become ready on timeout");
	puts("PASS: lost capture during startup ends the attempt");
}

static void negotiatedFormats()
{
	FXPW engine{};
	engine.quiet = true;
	engine.rate = 44100;
	engine.has_render = true;
	uint8_t data[1024];
	auto negotiate = [&](bool render, unsigned rate, unsigned channels, spa_audio_format format) {
		spa_pod_builder builder = SPA_POD_BUILDER_INIT(data, sizeof(data));
		spa_audio_info_raw info{};
		info.format = format;
		info.channels = channels;
		info.rate = rate;
		auto *param = spa_format_audio_raw_build(&builder, SPA_PARAM_Format, &info);
		(render ? render_param_changed : capture_param_changed)(&engine, SPA_PARAM_Format, param);
	};
	negotiate(true, 48000, 2, SPA_AUDIO_FORMAT_F32);
	require(engine.render_failed && !engine.has_render, "a mismatched render rate must not drain the stereo ring");
	engine.render_failed = false;
	negotiate(true, 44100, 1, SPA_AUDIO_FORMAT_S16);
	require(engine.render_failed, "a non-stereo or non-float render cannot use the stereo ring");
	engine.render_failed = false;
	engine.has_render = true;
	negotiate(true, 44100, 2, SPA_AUDIO_FORMAT_F32);
	require(!engine.render_failed && engine.render_rate == 44100, "valid render negotiation");
	const auto retry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	engine.render_retry_at = retry;
	negotiate(false, 96000, 2, SPA_AUDIO_FORMAT_F32);
	require(engine.render_failed && !engine.has_render && engine.rate == 96000,
		"capture renegotiation must invalidate the old-rate render");
	require(engine.render_retry_at < retry,
		"a graph rate change must not wait for the previous render retry deadline");
	engine.render_retry_at = retry;
	negotiate(false, 96000, 2, SPA_AUDIO_FORMAT_F32);
	require(engine.render_retry_at == retry,
		"a repeated format announcement must not bypass a real output retry delay");
	negotiate(false, 48000, 2, SPA_AUDIO_FORMAT_F32);
	require(engine.render_retry_at < retry,
		"a new rate can arrive after the old render already failed negotiation");
	disconnect_render(&engine);
	require(engine.render_rate == 0, "stale render rate must not be reused");
	engine.render_failed = false;
	render_state_changed(&engine, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_UNCONNECTED, nullptr);
	require(engine.render_failed && !engine.failed, "a render disconnect should rebuild only the output");
	puts("PASS: output rejects the wrong format and renegotiates when capture changes");
}

static void readOnlyCapture()
{
	FXPW engine{};
	engine.rate = 48000;
	engine.ch = 2;
	engine.bypass = true;
	engine.has_render = true;
	Buffer input(engine, 64, 0);
	input.data.flags = SPA_DATA_FLAG_READABLE;
	input.chunk.size = input.data.maxsize;
	input.samples[0] = INFINITY;
	input.samples[1] = 0.25f;
	capture_process(&engine);
	require(isinf(input.samples[0]), "processing must not write to read-only capture memory");
	Buffer output(engine, 64, 64);
	render_process(&engine);
	require(output.samples[0] == 0 && output.samples[1] == 0.25f, "guarded read-only samples did not reach the output");
	test_buffer = &input.pw;
	input.chunk.flags = SPA_CHUNK_FLAG_CORRUPTED;
	capture_process(&engine);
	test_buffer = &output.pw;
	render_process(&engine);
	require(output.samples[1] == 0 && input.samples[1] == 0.25f, "a corrupt block must yield silence without mutating the input");
	puts("PASS: read-only and corrupt capture blocks");
}

static void requestBounds()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	Buffer output(engine, 128, 1024);
	render_process(&engine);
	require(output.chunk.size == 128 * 2 * sizeof(float), "request must fit buffer capacity");
	require(output.samples.front() == 0.0f && output.samples.back() == 0.0f,
		"underrun must produce silence");
	output.request(0);
	render_process(&engine);
	require(output.chunk.size == 128 * 2 * sizeof(float), "zero request must fall back to capacity");
	puts("PASS: oversized requests, absent suggestions and underrun silence");
}

static void recoverFromStall(int rate, size_t quantum)
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = rate;
	const size_t backlog = rate / 3;
	auto input = ramp(backlog);
	ring_push(&engine.ring, input.data(), backlog);
	Buffer output(engine, 8192, quantum);
	render_process(&engine);
	require(output.samples.front() >= static_cast<float>(backlog - quantum * 2),
		"a render stall must recover to recent audio instead of replaying the backlog");
	require(ring_avail(&engine.ring) <= quantum, "a render stall must not leave persistent delay");
	require(engine.frames_dropped > 0, "latency recovery drops must be counted");
	const auto resumed = ramp(quantum);
	ring_push(&engine.ring, resumed.data(), quantum);
	render_process(&engine);
	require(ring_avail(&engine.ring) <= quantum, "delay must remain bounded after recovery");
	puts("PASS: transient render stall recovers without persistent delay");
}

static void flushOnReconnect()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	auto input = ramp(8192);
	ring_push(&engine.ring, input.data(), 8192);
	ring_invalidate(&engine.ring);
	Buffer output(engine, 8192, 256);
	render_process(&engine);
	require(ring_avail(&engine.ring) == 0 && output.samples[510] == 0,
		"reconnect must discard old audio");
	puts("PASS: reconnect flush does not replay stale audio");
}

static void flushOnSuspendAndOverflow()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	engine.bypass = true;
	engine.has_render = true;
	auto input = ramp(RING_FRAMES - 1);
	ring_push(&engine.ring, input.data(), RING_FRAMES - 1);
	Buffer captured(engine, 256, 0);
	captured.chunk.size = captured.data.maxsize;
	capture_process(&engine);
	require(engine.ring.discard_before == RING_FRAMES, "ring overflow must invalidate stale queued audio");
	Buffer output(engine, 8192, 256);
	render_process(&engine);
	require(ring_avail(&engine.ring) == 0 && output.samples[510] == 0,
		"overflow recovery must not replay audio older than the ring capacity");
	ring_push(&engine.ring, input.data(), 256);
	render_state_changed(&engine, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_PAUSED, nullptr);
	render_process(&engine);
	require(ring_avail(&engine.ring) == 0 && output.samples[510] == 0,
		"output suspension must invalidate queued audio");
	puts("PASS: full-ring overflow and output suspend discard stale audio");
}

static void replaceStalledOutput()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	engine.bypass = true;
	engine.has_render = true;
	const auto backlog = ramp(RING_FRAMES);
	ring_push(&engine.ring, backlog.data(), RING_FRAMES);
	Buffer capture(engine, 256, 0);
	capture.chunk.size = capture.data.maxsize;
	capture_process(&engine);
	require(engine.ring.discard_before == RING_FRAMES, "stalled output should overflow before replacement");
	// The old target never calls render_process again. A first capture can
	// arrive before the first render on the replacement device.
	disconnect_render(&engine);
	ring_invalidate(&engine.ring);
	engine.has_render = true;
	std::fill(capture.samples.begin(), capture.samples.end(), 0.25f);
	capture_process(&engine);
	Buffer output(engine, 256, 256);
	render_process(&engine);
	require(output.samples == capture.samples && engine.frames_dropped == RING_FRAMES + 256,
		"a stale overflow must not discard the first block on a replacement output");
	puts("PASS: a replacement for a stalled output plays its first fresh block");
}

static void wraparoundAndPause()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	Buffer output(engine, 8192, 256);
	auto input = ramp(256);
	/* Enough cycles to wrap the ring repeatedly, interspersed with stalls. */
	for (size_t cycle = 0; cycle < 1500; ++cycle) {
		const size_t captures = cycle % 29 == 0 ? 20 : 1;
		for (size_t i = 0; i < captures; ++i)
			ring_push(&engine.ring, input.data(), 256);
		render_process(&engine);
		require(ring_avail(&engine.ring) <= 256, "repeated stalls must not accumulate latency");
		require(output.samples[510] == 255 && output.samples[511] == -255,
			"ring wraparound must preserve recent stereo audio");
	}
	/* No more capture: at most one pending cycle, then silence. */
	render_process(&engine);
	render_process(&engine);
	require(output.samples.front() == 0 && output.samples[510] == 0,
		"pausing capture must not leave a long audio tail");
	puts("PASS: repeated stalls, ring wraparound and prompt silence after pause");
}

static void firstBlockAfterPause()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	Buffer output(engine, 8192, 256);
	auto notice = ramp(256);
	ring_push(&engine.ring, notice.data(), 256);
	render_state_changed(&engine, PW_STREAM_STATE_CONNECTING, PW_STREAM_STATE_PAUSED, nullptr);
	render_process(&engine);
	require(std::equal(notice.begin(), notice.end(), output.samples.begin()),
		"the initial format negotiation must not discard the first captured block");
	std::vector<float> old(256 * 2, -0.5f);
	for (int i = 0; i < 300; ++i) {
		// On a passive link capture may run before the first render on
		// resume. Only the samples queued before suspension are stale.
		ring_push(&engine.ring, old.data(), 256);
		render_state_changed(&engine, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_PAUSED, nullptr);
		ring_push(&engine.ring, notice.data(), 256);
		render_process(&engine);
		require(std::equal(notice.begin(), notice.end(), output.samples.begin()),
			"suspension discarded the first fresh block after resume");
		require(ring_avail(&engine.ring) == 0 && engine.frames_dropped == (i + 1) * 256,
			"only pre-suspend audio should be dropped across ring wraparound");
	}
	// If the same output stalled before suspension, its last render never
	// made room for the first short notification after resume.
	engine.bypass = true;
	engine.has_render = true;
	const auto backlog = ramp(RING_FRAMES);
	ring_push(&engine.ring, backlog.data(), RING_FRAMES);
	render_state_changed(&engine, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_PAUSED, nullptr);
	render_state_changed(&engine, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_STREAMING, nullptr);
	Buffer capture(engine, 256, 0);
	capture.chunk.size = capture.data.maxsize;
	std::fill(capture.samples.begin(), capture.samples.end(), 0.25f);
	capture_process(&engine);
	Buffer resumed(engine, 256, 256);
	render_process(&engine);
	require(capture.samples == resumed.samples,
		"a full pre-suspend queue dropped the first fresh block on the same output");
	puts("PASS: first post-suspend block survives either callback order");
}

static void busyConsumer()
{
	FXPW engine{};
	saucefx::GapTrace trace;
	engine.trace = &trace;
	engine.ch = 2;
	engine.rate = 48000;
	engine.bypass = true;
	engine.has_render = true;
	const auto old = ramp(RING_FRAMES);
	ring_push(&engine.ring, old.data(), RING_FRAMES);
	ring_invalidate(&engine.ring);
	// Neither callback may wait for an in-flight reader, even when all
	// the queued samples are stale and capture needs the space.
	engine.ring.consuming.test_and_set();
	Buffer capture(engine, 256, 0);
	capture.chunk.size = capture.data.maxsize;
	std::fill(capture.samples.begin(), capture.samples.end(), 0.25f);
	capture_process(&engine);
	Buffer output(engine, 256, 256);
	render_process(&engine);
	require(engine.frames_dropped == 256 && engine.ring.rd == 0 && engine.ring.buf[0] == 0,
		"capture must leave a busy reader's full buffer intact");
	require(engine.underruns == 1 && saucefx_gate_zero(output.samples.data(), output.samples.size()),
		"a busy reader must produce silence without waiting");
	engine.ring.consuming.clear();
	test_buffer = &capture.pw;
	capture_process(&engine);
	test_buffer = &output.pw;
	render_process(&engine);
	require(output.samples == capture.samples && engine.frames_dropped == RING_FRAMES + 256 &&
		engine.frames_captured == 256 && engine.underruns == 1,
		"recovery must count stale and missed frames once and play the next block");
	saucefx::GapEvent event{};
	require(trace.capture.pop(event) && !strcmp(event.kind, "discard_before") &&
		event.observed == 0 && event.frames == 256 && trace.observed == 512 && trace.enqueued == 256,
		"trace must distinguish observed input from frames that reached the queue");
	require(trace.render.pop(event) && !strcmp(event.kind, "consuming_skip") &&
		trace.render.pop(event) && !strcmp(event.kind, "underrun") &&
		event.rendered == 0 && event.frames == 256 && trace.rendered == 512,
		"trace must locate a busy-reader gap before the recovered audio");
	puts("PASS: busy audio callbacks recover without double-counting drops");
}

static void continuousWake()
{
	// A full idle capture can precede the first small render request.
	// Its successor may already contain the entire notification.
	for (const bool preroll : {true, false}) {
		FXPW engine{};
		engine.ch = 2;
		engine.rate = 48000;
		constexpr size_t opening = 1024, quantum = 256;
		Buffer output(engine, quantum, quantum);
		const auto input = ramp(8192);
		const std::vector<float> silence(opening * 2);
		// Put the first fresh capture across the circular storage boundary.
		engine.ring.rd = engine.ring.wr = RING_FRAMES - 193;
		ring_invalidate(&engine.ring);
		ring_push(&engine.ring, preroll ? silence.data() : input.data(), opening);
		size_t received = 0;
		for (size_t i = 0; i < 16; ++i) {
			const float *source = preroll
				? (i == 0 ? input.data() : silence.data())
				: input.data() + 2 * (opening + i * quantum);
			ring_push(&engine.ring, source, quantum);
			render_process(&engine);
			if (preroll) {
				if (saucefx_gate_zero(output.samples.data(), output.samples.size()))
					continue;
				require(received == 0 && std::equal(output.samples.begin(), output.samples.end(), input.begin()),
					"wake replayed or clipped the notification after pre-roll");
			} else {
				require(std::equal(output.samples.begin(), output.samples.end(), input.begin() + received * 2),
					"the first small blocks after the idle quantum must play in order");
			}
			received += quantum;
		}
		require(!preroll || received == quantum, "wake lost the notification after silent pre-roll");
		require(ring_avail(&engine.ring) <= opening, "wake delay must never grow beyond the idle capture");
		for (int i = 0; i < 6; ++i) {
			ring_push(&engine.ring, silence.data(), quantum);
			render_process(&engine);
			if (!preroll && i < 4) {
				require(std::equal(output.samples.begin(), output.samples.end(), input.begin() + received * 2),
					"wake dropped the last audible frames while draining");
				received += quantum;
			} else {
				require(saucefx_gate_zero(output.samples.data(), output.samples.size()),
					"wake replayed audio while draining");
			}
		}
		require(ring_avail(&engine.ring) == 0, "the next silence must remove any remaining wake delay");
	}
	puts("PASS: smaller playback blocks preserve notifications and continuous audio after wake");
}

static void wakeAfterIdleSilence()
{
	for (const bool render_silence : {true, false}) {
		FXPW engine{};
		engine.ch = 2;
		engine.rate = 48000;
		const auto input = ramp(2048);
		const std::vector<float> silence(1024 * 2);
		Buffer output(engine, 1024, 1024);
		for (int i = 0; i < 3; ++i) {
			ring_push(&engine.ring, silence.data(), 1024);
			if (i < 2 || render_silence)
				render_process(&engine);
		}
		ring_push(&engine.ring, input.data(), 1024);
		output.request(256);
		render_process(&engine);
		require(std::equal(output.samples.begin(), output.samples.begin() + 512, input.begin()),
			"large silent idle blocks must not hide the start of the first audible block");
		// One callback swaps order as the graph switches quantum.
		ring_push(&engine.ring, input.data() + 2048, 512);
		for (int i = 1; i < 6; ++i) {
			render_process(&engine);
			require(std::equal(output.samples.begin(), output.samples.begin() + 512, input.begin() + i * 512),
				"changing callback order during wake clipped the notification");
		}
		require(engine.frames_dropped == (render_silence ? 0 : 1024) && !ring_avail(&engine.ring),
			"only unplayed idle silence may be discarded");
	}
	puts("PASS: idle silence and callback ordering preserve the first large audible block");
}

static void variableQuantumWake()
{
	// Capture and render can round opposite boundaries of a 48 kHz graph
	// at 44.1 kHz. A larger render cycle can also temporarily fit the
	// original backlog within the ordinary two-cycle budget.
	for (const int rate : {44100, 48000}) {
		for (const bool capture_first : {false, true}) {
			FXPW engine{};
			engine.ch = 2;
			engine.rate = rate;
			const size_t opening = rate == 44100 ? 941 : 1024;
			const auto input = ramp(16384);
			Buffer output(engine, 1024, 256);
			engine.ring.rd = engine.ring.wr = SIZE_MAX - 192;
			ring_invalidate(&engine.ring);
			ring_push(&engine.ring, input.data(), opening);
			size_t sent = opening, received = 0;
			for (int i = 0; i < 20; ++i) {
				const size_t quantum = i == 5 ? 1024 : 256;
				const size_t capture = rate == 44100 ? 235 + (i % 5 == 0) : quantum;
				const size_t render = rate == 44100 ? 235 + (i % 5 == 1) : quantum;
				if (i || capture_first) {
					ring_push(&engine.ring, input.data() + sent * 2, capture);
					sent += capture;
				}
				output.request(render);
				render_process(&engine);
				require(std::equal(output.samples.begin(), output.samples.begin() + render * 2,
					input.begin() + received * 2), "changing quantum clipped a wake in progress");
				received += render;
				require(ring_avail(&engine.ring) == sent - received && engine.frames_dropped == 0,
					"ordinary frame rounding should not count as a render stall");
			}
			// Now actually miss two render cycles while the delayed audio
			// remains audible. Resume from the latest cycle exactly once.
			ring_push(&engine.ring, input.data() + sent * 2, 3 * 256);
			output.request(256);
			render_process(&engine);
			require(std::equal(output.samples.begin(), output.samples.begin() + 256 * 2,
					input.begin() + (sent + 512) * 2) &&
				engine.frames_dropped == (long long)(sent - received + 512) &&
				!ring_avail(&engine.ring) && !engine.ring.wake_backlog,
				"a stall during wake must recover promptly and count each lost frame once");
		}
	}
	puts("PASS: wake survives rate rounding and quantum changes, then recovers from a real stall");
}

static void smallerQuantumAfterPause()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	auto first = ramp(1024);
	std::vector<float> silence(256 * 2);
	Buffer output(engine, 256, 256);
	for (size_t quantum : {64, 128, 256}) {
		output.request(quantum);
		const size_t opening = quantum * 4;
		const auto dropped = engine.frames_dropped.load();
		ring_push(&engine.ring, silence.data(), quantum);
		render_state_changed(&engine, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_PAUSED, nullptr);
		render_state_changed(&engine, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_STREAMING, nullptr);
		ring_push(&engine.ring, first.data(), opening);
		// A second capture may arrive before the first render. Continue
		// supplying a full quantum while the opening block plays out.
		for (size_t offset = 0; offset < opening; offset += quantum) {
			ring_push(&engine.ring, silence.data(), quantum);
			render_process(&engine);
			require(std::equal(first.begin() + offset * 2, first.begin() + (offset + quantum) * 2,
					output.samples.begin()), "a smaller render quantum clipped the opening block");
		}
		// Equal production and consumption must not retain the extra
		// wake latency for the entire session.
		ring_push(&engine.ring, silence.data(), quantum);
		render_process(&engine);
		require(ring_avail(&engine.ring) == 0 && engine.frames_dropped == dropped + quantum + opening,
			"the two-cycle latency budget must resume once the opening block has played");
		// A slower renderer should count only the missed cycles.
		for (int i = 0; i < 20; ++i)
			ring_push(&engine.ring, silence.data(), quantum);
		render_process(&engine);
		require(ring_avail(&engine.ring) == 0 && engine.frames_dropped == dropped + opening + 20 * quantum,
			"wake tolerance must not mask a later stall or double count discarded frames");
	}
	puts("PASS: smaller render requests preserve the opening after a pause");
}

static void splitRingBlocks()
{
	ring r{};
	// Exercise both a split copy and the unsigned sequence wrap. An old
	// pause marker cannot advance the read cursor past the producer.
	r.rd = SIZE_MAX - 150;
	r.wr = SIZE_MAX - 150;
	require(ring_discard_stale(&r) == 0, "empty ring at sequence wrap");
	auto input = ramp(300);
	std::vector<float> output(input.size());
	// The control loop reads wr before the consumer catches up, then
	// publishes that old cutoff after a newer block has been queued.
	ring_push(&r, input.data(), 100);
	const auto delayed = r.wr.load();
	ring_push(&r, input.data(), 100);
	ring_pop(&r, output.data(), 200);
	ring_push(&r, input.data(), 300);
	r.discard_before = delayed;
	require(ring_discard_stale(&r) == 0 && ring_pop(&r, output.data(), 300) == 300 && input == output,
		"a delayed pause marker must not rewind the consumer across sequence wrap");
	for (int i = 0; i < 1000; ++i) {
		input[0] = i;
		require(ring_push(&r, input.data(), 300) == 300, "unaligned stereo ring write");
		require(ring_pop(&r, output.data(), 300) == 300 && input == output,
			"a block crossing the ring boundary must keep both channels in order");
	}
	puts("PASS: non-power-of-two stereo blocks across ring boundaries");
}

static void fullCaptureBlock()
{
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 48000;
	engine.bypass = true;
	engine.has_render = true;
	Buffer input(engine, RING_FRAMES, 0);
	input.chunk.size = input.data.maxsize;
	input.samples.front() = 0.125f;
	input.samples.back() = -0.25f;
	capture_process(&engine);
	require(engine.ring.discard_before == 0 && ring_avail(&engine.ring) == RING_FRAMES,
		"one maximum-sized capture block must fit in an empty ring");
	require(ring_push(&engine.ring, input.samples.data(), 1) == 0,
		"a full ring must not overwrite the oldest frame");
	Buffer output(engine, RING_FRAMES, RING_FRAMES);
	render_process(&engine);
	require(output.samples == input.samples && ring_avail(&engine.ring) == 0,
		"the largest supported stereo block must play in full");
	puts("PASS: the full capture capacity is usable");
}

static void captureFormatChanges()
{
	FXPW engine{};
	engine.ch = 2;
	engine.power_on = true;
	engine.quiet = true;
	DfxDsp dsp;
	engine.dsp = &dsp;
	regShimPrimeHotMirror();
	Buffer capture(engine, 256, 0);
	capture.chunk.size = capture.data.maxsize;
	capture.data.flags = SPA_DATA_FLAG_READWRITE;
	for (int rate : {48000, 44100, 16000, 96000, 192000, 48000}) {
		engine.rate = rate;
		heap_calls = 0;
		float peak = 0;
		for (int block = 0; block < 8; ++block) {
			for (int i = 0; i < 256; ++i)
				capture.samples[i*2] = capture.samples[i*2+1] = 0.125f * sinf((256*block + i) * 0.05f);
			track_heap = true;
			capture_process(&engine);
			track_heap = false;
			for (float sample : capture.samples) {
				require(std::isfinite(sample), "invalid audio after a format change");
				peak = std::max(peak, std::abs(sample));
			}
		}
		require(engine.dsp_inited && peak > 0.01f, "format changes must preserve playback");
		if (heap_calls)
			fprintf(stderr, "capture at %d Hz used the allocator %u times\n", rate, heap_calls);
		require(!heap_calls, "capture must reuse the DSP tables on first format and rate changes");
	}
	puts("PASS: first capture and sample rate changes reuse preallocated DSP tables");
}

static void spectrumDemand()
{
	FXPW engine{};
	engine.rate = 48000;
	engine.ch = 2;
	engine.power_on = true;
	engine.connected = true;
	engine.quiet = true;
	DfxDsp dsp;
	engine.dsp = &dsp;
	Buffer capture(engine, 256, 0);
	capture.chunk.size = capture.data.maxsize;
	capture.data.flags = SPA_DATA_FLAG_READWRITE;
	float bands[DFXP_SPECTRUM_NUM_BANDS]{};
	auto play = [&](int count) {
		for (int i = 0; i < count; ++i) {
			for (int j = 0; j < 256; ++j)
				capture.samples[j*2] = capture.samples[j*2+1] = 0.25f * sinf(j * 0.11f);
			capture_process(&engine);
		}
		dsp.getSpectrumBandValues(bands, DFXP_SPECTRUM_NUM_BANDS);
		return *std::max_element(std::begin(bands), std::end(bands));
	};
	require(play(80) == 0, "a headless session must not calculate the display spectrum");
	fxpw_get_spectrum(&engine, bands, DFXP_SPECTRUM_NUM_BANDS);
	require(play(80) > 0.01f, "visible meter must respond after its first request");
	require(play(380) == 0, "meter must sleep once frames stop arriving from the window");
	require(fxpw_spectrum_active(&engine) && !engine.spectrum_requested,
		"checking for playback must not request spectrum calculations");
	engine.power_on = false;
	require(!fxpw_spectrum_active(&engine), "power off must let the view sleep");
	engine.power_on = true;
	engine.connected = false;
	require(!fxpw_spectrum_active(&engine), "disconnected audio must let the view sleep");
	engine.connected = true;
	// The raw effect settings can ring for more than five seconds. Allow
	// the same eight-second silence window as the waveform comparison.
	for (int i = 0; i < 8 * engine.rate / 256 && !engine.settled; ++i) {
		std::fill(capture.samples.begin(), capture.samples.end(), 0.0f);
		capture_process(&engine);
	}
	require(!fxpw_spectrum_active(&engine) && !engine.spectrum_requested,
		"settled audio must not require silent frames to be redrawn");
	std::fill(std::begin(bands), std::end(bands), 1.0f);
	fxpw_get_spectrum(&engine, bands, DFXP_SPECTRUM_NUM_BANDS);
	require(!engine.spectrum_requested && saucefx_gate_zero(bands, DFXP_SPECTRUM_NUM_BANDS),
		"exposing a silent window must clear the meter without requesting analysis");
	play(1);
	require(fxpw_spectrum_active(&engine), "the first nonzero block must wake an idle meter");
	fxpw_get_spectrum(&engine, bands, DFXP_SPECTRUM_NUM_BANDS);
	require(play(80) > 0.01f, "meter must resume on the next display request");
	puts("PASS: spectrum analysis follows visible requests and stops while hidden");
}

static void legacyFrameRequest()
{
	require(!supports_buffer_request("0.3.48") && !supports_buffer_request("0.3.49") &&
		!supports_buffer_request(nullptr) && !supports_buffer_request("unknown"),
		"old libraries have no requested field even when built with new headers");
	require(supports_buffer_request("0.3.50") && supports_buffer_request("1.0.5"),
		"current PipeWire versions expose per-buffer requests");
	FXPW engine{};
	engine.ch = 2;
	engine.rate = 44100;
	Buffer output(engine, 8192, 0);
#if PW_CHECK_VERSION(0, 3, 50)
	// Simulate a newer build running with the AppImage's older library.
	// The word after pw_buffer::size belongs to other storage there.
	output.pw.requested = 16384;
	engine.has_buffer_request = false;
#endif
	output.rate_match.size = 300;
	render_process(&engine);
	require(output.pw.size == 300, "legacy resampler demand must override capacity");
	output.rate_match.size = 0;
	spa_io_position position{};
	position.clock.duration = 256;
	position.clock.rate = {1, 48000};
	render_io_changed(&engine, SPA_IO_Position, &position, sizeof(position));
	render_process(&engine);
	require(output.pw.size == 236, "graph quantum must be converted to stream rate");
	// 256 graph frames correspond to 235.2 stream frames. Rounding up
	// each callback independently adds 1,500 frames of silence in 10 s.
	const auto block = ramp(236);
	size_t total = 0;
	for (size_t i = 0; i < 1875; ++i) {
		position.clock.position = 256 * (i + 1);
		const size_t frames = i % 5 == 4 ? 236 : 235;
		ring_push(&engine.ring, block.data(), frames);
		render_process(&engine);
		require(output.pw.size == frames && output.samples[(frames - 1) * 2] == frames - 1,
			"legacy clock conversion must preserve the fractional frame phase");
		total += output.pw.size;
	}
	require(total == 441000 && engine.underruns == 2, "legacy conversion must not drift over time");
	render_io_changed(&engine, SPA_IO_Position, nullptr, 0);
	render_io_changed(&engine, SPA_IO_RateMatch, nullptr, 0);
	require(render_frame_request(&engine, &output.pw) == 0, "removed IO must not be retained");
	puts("PASS: legacy PipeWire resampler and graph quantum frame requests");
}

static void idleTransitions()
{
	FXPW engine{};
	engine.rate = 48000;
	engine.ch = 2;
	engine.power_on = true;
	engine.quiet = true;
	DfxDsp dsp;
	engine.dsp = &dsp;
	Buffer capture(engine, 256, 0);
	capture.chunk.size = capture.data.maxsize;
	capture.data.flags = SPA_DATA_FLAG_READWRITE;
	for (int i = 0; i < 1000; ++i) {
		std::fill(capture.samples.begin(), capture.samples.end(), 0.0f);
		capture_process(&engine);
		if (i < 749)
			require(!engine.settled, "must hold the audio graph until the DSP settles");
	}
	require(engine.settled, "release the graph once both silence guards have passed");
	eventfd_t events;
	require(eventfd_read(engine.wake.fd, &events) == 0 && events == 1,
		"silent buffers must notify the worker only once on release");
	engine.silence_through -= std::chrono::minutes(2);
	capture.samples.front() = 0.125f;
	capture_process(&engine);
	require(!engine.settled && !engine.gate.skipping, "the first sample must resume processing");
	require(eventfd_read(engine.wake.fd, &events) == 0 && events == 1,
		"the first nonzero sample must wake the sleeping worker");
	std::fill(capture.samples.begin(), capture.samples.end(), 0.0f);
	capture_process(&engine);
	require(!engine.settled, "a brief tone must re-arm the tail guard");
	puts("PASS: idle suspension follows the DSP gate and wakes on the first sample");
}

static void slowSilentBlocks()
{
	FXPW engine{};
	engine.rate = 16000;
	engine.ch = 2;
	engine.power_on = true;
	engine.quiet = true;
	DfxDsp dsp;
	engine.dsp = &dsp;
	Buffer capture(engine, 2048, 0);
	capture.chunk.size = capture.data.maxsize;
	capture.data.flags = SPA_DATA_FLAG_READWRITE;
	for (int i = 0; i < 64; ++i) {
		std::fill(capture.samples.begin(), capture.samples.end(), 0.0f);
		const auto start = std::chrono::steady_clock::now();
		capture_process(&engine);
		if (engine.settled)
			require(engine.silence_through >= start + std::chrono::milliseconds(128),
				"a 128 ms block is already credited, not an additional suspension gap");
	}
	require(engine.settled, "large silent blocks must also let the graph sleep");
	puts("PASS: slow silence blocks do not count twice toward detector release");
}

int main()
{
	// Even the synthetic callback tests construct the real DSP, whose
	// startup and power controls write the registry.
	char dir[] = "/tmp/saucefx-latency-XXXXXX";
	if (!mkdtemp(dir)) {
		perror("mkdtemp");
		return 1;
	}
	const std::string registry = std::string(dir) + "/registry.txt";
	int result = 0;
	try {
		require(setenv("FXSOUND_REG_FILE", registry.c_str(), 1) == 0, "isolate DSP registry");
		requestedFrames();
		requestBounds();
		recoverFromStall(48000, 256);
		recoverFromStall(44100, 512);
		recoverFromStall(96000, 2048);
		flushOnReconnect();
		flushOnSuspendAndOverflow();
		replaceStalledOutput();
		wraparoundAndPause();
		firstBlockAfterPause();
		busyConsumer();
		smallerQuantumAfterPause();
		continuousWake();
		wakeAfterIdleSilence();
		variableQuantumWake();
		splitRingBlocks();
		fullCaptureBlock();
		captureFormatChanges();
		spectrumDemand();
		legacyFrameRequest();
		idleTransitions();
		slowSilentBlocks();
		cancelledStartup();
		idleWorkerDeadlines();
		directConfirmationDuringBackoff();
		idleWorkerNotifications();
		captureOnSinkAnnouncement();
		outputMenuChanges();
		renderTargetLoss();
		invalidAudioChunks();
		bypassRejectsInvalidSamples();
		earlyCaptureLoss();
		negotiatedFormats();
		readOnlyCapture();
	} catch (const std::exception &error) {
		fprintf(stderr, "FAIL: %s\n", error.what());
		result = 1;
	}
	regShimFlushAndJoin();
	unlink(registry.c_str());
	rmdir(dir);
	return result;
}
