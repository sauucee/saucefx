/* Headless behavioural tests for the PipeWire bridge sources.
 *
 * No audio server, Pulse server or DSP preset is required. The test
 * translation unit includes fxpw.cpp directly so the file-static helpers
 * (ring buffer, version gate, sink-tag parsing, worker pacing) can be
 * exercised in-process; outputs.cpp is linked as its own object for the
 * output-selection logic. NULL-handle entry points are covered through
 * the public fxpw.h API.
 *
 * Every failed check prints what was expected and what was seen, then
 * exits 1. Set DEBUG_TRACE=1 to print each section as it runs. */
#include "../pwbridge/fxpw.cpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static bool debug_trace = false;

[[noreturn]] static void fail(const std::string &what, const std::string &seen)
{
	std::fprintf(stderr, "FAIL: %s (seen: %s)\n", what.c_str(), seen.c_str());
	std::exit(1);
}

static void check(bool condition, const std::string &what, const std::string &seen)
{
	if (!condition)
		fail(what, seen);
}

static void section(const char *name)
{
	if (debug_trace)
		std::printf("SECTION: %s\n", name);
}

template <typename T>
static std::string num(T v) { return std::to_string(v); }

static void make_frames(float *dst, size_t first, size_t frames)
{
	for (size_t i = 0; i < frames; ++i) {
		dst[2 * i] = static_cast<float>(first + i);
		dst[2 * i + 1] = static_cast<float>(first + i) + 0.5f;
	}
}

static bool frames_match(const float *dst, size_t first, size_t frames)
{
	for (size_t i = 0; i < frames; ++i) {
		if (dst[2 * i] != static_cast<float>(first + i) ||
		    dst[2 * i + 1] != static_cast<float>(first + i) + 0.5f)
			return false;
	}
	return true;
}

static void test_ring_fifo_and_wrap()
{
	section("ring fifo + wrap");
	static float src[RING_FRAMES * 2];
	static float dst[RING_FRAMES * 2];
	struct ring r;
	ring_init(&r);

	check(ring_avail(&r) == 0, "empty ring avail", num(ring_avail(&r)));
	check(ring_pop(&r, dst, 4) == 0, "pop from empty ring", "non-zero");

	make_frames(src, 0, 100);
	check(ring_push(&r, src, 100) == 100, "push 100", "short push");
	check(ring_avail(&r) == 100, "avail after push", num(ring_avail(&r)));
	check(ring_pop(&r, dst, 100) == 100, "pop 100", "short pop");
	check(frames_match(dst, 0, 100), "FIFO order preserved", "frame values differ");
	check(ring_avail(&r) == 0, "avail after drain", num(ring_avail(&r)));

	/* Reset both cursors so the ten-frame push actually crosses the end. */
	ring_init(&r);
	make_frames(src, 1000, RING_FRAMES - 2);
	check(ring_push(&r, src, RING_FRAMES - 2) == RING_FRAMES - 2, "fill to 2 short", "short push");
	check(ring_pop(&r, dst, RING_FRAMES - 4) == RING_FRAMES - 4, "pop to wrap point", "short pop");
	check(frames_match(dst, 1000, RING_FRAMES - 4), "pre-wrap values", "frame values differ");
	make_frames(src, 70000, 10);
	check(ring_push(&r, src, 10) == 10, "push across wrap", "short push");
	check(ring_avail(&r) == 12, "avail after wrap push", num(ring_avail(&r)));
	check(ring_pop(&r, dst, 12) == 12, "pop after wrap", "short pop");
	check(frames_match(dst, 1000 + RING_FRAMES - 4, 2), "old tail retained", "frame values differ");
	check(frames_match(dst + 4, 70000, 10), "wrap-around values", "frame values differ");
	check(ring_avail(&r) == 0, "wrapped ring drained", num(ring_avail(&r)));
}

static void test_ring_full_and_flush()
{
	section("ring full clamp + flush");
	static float src[RING_FRAMES * 2];
	static float dst[RING_FRAMES * 2];
	struct ring r;
	ring_init(&r);

	make_frames(src, 0, RING_FRAMES);
	check(ring_push(&r, src, RING_FRAMES) == RING_FRAMES, "fill ring", "short push");
	check(ring_avail(&r) == RING_FRAMES, "full avail", num(ring_avail(&r)));
	make_frames(src, 90000, 10);
	check(ring_push(&r, src, 10) == 0, "push into full ring clamps to 0", "accepted frames");
	check(ring_flush(&r) == RING_FRAMES, "flush drops full ring", num(ring_avail(&r)));
	check(ring_avail(&r) == 0, "avail after flush", num(ring_avail(&r)));
	check(ring_pop(&r, dst, 4) == 0, "pop after flush", "non-zero");
}

static void test_ring_partial_transfers()
{
	section("ring partial push/pop");
	static float src[RING_FRAMES * 2];
	static float dst[RING_FRAMES * 2];
	struct ring r;
	ring_init(&r);

	/* Oversized push: with the ring only partially filled, a request
	 * larger than the free space must accept exactly the free count. */
	make_frames(src, 0, 100);
	check(ring_push(&r, src, 100) == 100, "prime ring with 100", "short push");
	const size_t free_space = RING_FRAMES - 100;
	make_frames(src, 1000, free_space + 50);
	check(ring_push(&r, src, free_space + 50) == free_space,
	      "oversized push returns free count", "wrong accepted count");
	check(ring_avail(&r) == RING_FRAMES, "ring exactly full after oversized push",
	      num(ring_avail(&r)));
	/* Drain everything: the ring must hold exactly the two source
	 * patterns in FIFO order — no frame of the rejected remainder. */
	check(ring_pop(&r, dst, RING_FRAMES) == RING_FRAMES, "drain full ring",
	      "short pop");
	check(frames_match(dst, 0, 100), "first chunk values", "frame values differ");
	check(frames_match(dst + 200, 1000, free_space), "second chunk values",
	      "frame values differ");
	check(ring_avail(&r) == 0, "avail after drain", num(ring_avail(&r)));

	/* Oversized pop: a request larger than the available count must
	 * return exactly the available count and preserve FIFO order. */
	make_frames(src, 2000, 40);
	check(ring_push(&r, src, 40) == 40, "prime 40 frames", "short push");
	for (size_t i = 0; i < RING_FRAMES * 2; ++i)
		dst[i] = -12345.0f;
	check(ring_pop(&r, dst, 50) == 40, "oversized pop returns available count",
	      "wrong returned count");
	check(frames_match(dst, 2000, 40), "partial pop FIFO order", "frame values differ");
	/* Each stereo frame contains two samples. Check both channels of
	 * the untouched tail of the requested buffer. */
	bool tail_poison_ok = true;
	for (size_t i = 2 * 40; i < 2 * 50; ++i) {
		if (dst[i] != -12345.0f) {
			tail_poison_ok = false;
			break;
		}
	}
	check(tail_poison_ok, "partial pop wrote only the available frames",
	      "destination touched beyond return count");
	check(ring_avail(&r) == 0, "avail after oversized pop", num(ring_avail(&r)));
}

static void test_ring_invalidate()
{
	section("ring invalidate / discard_stale");
	static float src[RING_FRAMES * 2];
	static float dst[RING_FRAMES * 2];
	struct ring r;
	ring_init(&r);

	make_frames(src, 0, 100);
	ring_push(&r, src, 100);
	ring_invalidate(&r);
	make_frames(src, 500, 10);
	check(ring_push(&r, src, 10) == 10, "push after invalidate", "short push");
	check(ring_discard_stale(&r) == 100, "discard_stale drops pre-cutoff", "wrong drop count");
	check(ring_avail(&r) == 10, "avail after discard", num(ring_avail(&r)));
	check(ring_pop(&r, dst, 10) == 10, "pop post-invalidate", "short pop");
	check(frames_match(dst, 500, 10), "post-invalidate values", "frame values differ");
	check(ring_discard_stale(&r) == 0, "second discard_stale is a no-op", "non-zero");
}

static void test_supports_buffer_request()
{
	section("supports_buffer_request");
	check(!supports_buffer_request(nullptr), "null version rejected", "accepted");
	check(!supports_buffer_request("0.3.48"), "0.3.48 rejected", "accepted");
	check(!supports_buffer_request("0.3.49"), "0.3.49 rejected", "accepted");
	check(supports_buffer_request("0.3.50"), "0.3.50 accepted", "rejected");
	check(supports_buffer_request("0.4.0"), "0.4.0 accepted", "rejected");
	check(supports_buffer_request("1.2.3"), "1.2.3 accepted", "rejected");
	check(!supports_buffer_request("garbage"), "unparseable version rejected", "accepted");
	check(!supports_buffer_request("0.3"), "two-component version rejected", "accepted");
}

static void test_sink_name_is_safe()
{
	section("sink_name_is_safe");
	check(sink_name_is_safe("SauceFX_1.2-x", 48), "plain name accepted", "rejected");
	check(!sink_name_is_safe("", 48), "empty name rejected", "accepted");
	check(!sink_name_is_safe("a/b", 48), "slash rejected", "accepted");
	check(!sink_name_is_safe("a b", 48), "space rejected", "accepted");
	check(!sink_name_is_safe("ok", 2), "len >= cap rejected", "accepted");
	check(sink_name_is_safe("ok", 3), "len < cap accepted", "rejected");
}

static void test_sink_tag()
{
	section("sink_tag");
	std::string tag;
	const std::string current =
	    "sink_name=SauceFX sink_properties='device.description=SauceFX "
	    "object.path=saucefx/fxpw-123-456'";
	check(sink_tag(current, "SauceFX", tag), "current layout parsed", "rejected");
	check(tag == "fxpw-123-456", "current tag value", tag);

	const std::string legacy =
	    "sink_name=SauceFX sink_properties=device.description=SauceFX (fxpw-42-7)";
	check(sink_tag(legacy, "SauceFX", tag), "legacy layout parsed", "rejected");
	check(tag == "fxpw-42-7", "legacy tag value", tag);

	check(!sink_tag("sink_name=Other sink_properties='device.description=SauceFX "
			"object.path=saucefx/fxpw-1-2'", "SauceFX", tag),
	      "foreign sink name rejected", "accepted");
	check(!sink_tag("sink_name=SauceFX sink_properties='device.description=SauceFX "
			"object.path=saucefx/user-1-2'", "SauceFX", tag),
	      "non-fxpw tag rejected", "accepted");
	check(!sink_tag("sink_name=SauceFX sink_properties='device.description=SauceFX "
			"object.path=saucefx/fxpw-1-2", "SauceFX", tag),
	      "unterminated current layout rejected", "accepted");
	check(!sink_tag("sink_name=SauceFX sink_properties=device.description=SauceFX "
			"(fxpw-1-2", "SauceFX", tag),
	      "unterminated legacy layout rejected", "accepted");
}

static void test_process_alive()
{
	section("process_alive / process_start_time");
	check(process_start_time(0) == 0, "start_time(0) is 0", "non-zero");
	check(process_start_time(-1) == 0, "start_time(-1) is 0", "non-zero");
	check(!process_alive(0, 0), "pid 0 is not alive", "alive");
	check(!process_alive(-1, 0), "negative pid is not alive", "alive");
	const unsigned long long start = process_start_time(getpid());
	check(start != 0, "own start time readable", "0");
	check(process_alive(getpid(), start), "self is alive", "dead");
	check(!process_alive(getpid(), start + 1), "stale start time rejected", "alive");
}

static void test_abandoned_sink_legacy()
{
	section("abandoned_sink legacy tags");
	SinkLease ours;
	SinkLease abandoned;
	const unsigned long long start = process_start_time(getpid());
	check(start != 0, "own start time readable (abandoned)", "0");
	const std::string live = "fxpw-" + std::to_string(getpid()) + "-" + std::to_string(start);
	check(!abandoned_sink(ours, live, abandoned), "live process tag not abandoned", "abandoned");
	const std::string stale = "fxpw-" + std::to_string(getpid()) + "-" + std::to_string(start + 1);
	check(abandoned_sink(ours, stale, abandoned), "stale start-time tag abandoned", "not abandoned");
	check(!abandoned_sink(ours, "fxpw-0-1", abandoned), "pid 0 rejected", "abandoned");
	check(!abandoned_sink(ours, "fxpw-abc-1", abandoned), "non-numeric pid rejected", "abandoned");
	check(!abandoned_sink(ours, "fxpw-123-0", abandoned), "zero start time rejected", "abandoned");
	check(!abandoned_sink(ours, "other-123-456", abandoned), "foreign tag rejected", "abandoned");
}

static std::chrono::milliseconds interval_for(FXPW &a,
					      std::chrono::steady_clock::time_point tick)
{
	return worker_interval(&a, tick);
}

static void test_worker_interval()
{
	section("worker_interval");
	using namespace std::chrono;
	const auto tick = steady_clock::now();

	FXPW a{};
	a.holding_capture = true;
	check(interval_for(a, tick) == 100ms, "holding capture polls at 100ms",
	      num(interval_for(a, tick).count()));

	a.holding_capture = false;
	a.settled.store(false);
	a.state.store(FXPW_STATE_RUN);
	check(interval_for(a, tick) == 100ms, "unsettled polls at 100ms", "other");

	a.settled.store(true);
	a.state.store(FXPW_STATE_WAIT);
	check(interval_for(a, tick) == 100ms, "non-RUN polls at 100ms", "other");

	a.state.store(FXPW_STATE_RUN);
	a.output_stable = true;
	a.quiet = true;
	check(interval_for(a, tick) == 60s, "stable quiet host waits 60s", "other");
	a.quiet = false;
	check(interval_for(a, tick) == 1s, "stable host waits 1s", "other");

	a.output_stable = false;
	a.route_retry_at = tick + 250ms;
	check(interval_for(a, tick) == 250ms, "retry deadline bounds the wait",
	      num(interval_for(a, tick).count()));
	a.route_retry_at = tick + 50ms;
	check(interval_for(a, tick) == 100ms, "sub-tick retry clamps to 100ms",
	      num(interval_for(a, tick).count()));
	a.route_retry_at = tick - 1s;
	check(interval_for(a, tick) == 1s, "past retry falls back to 1s", "other");
}

static void test_null_handle_entry_points()
{
	section("NULL-handle entry points");
	check(fxpw_get_power(nullptr) == 0, "get_power(NULL)", "non-zero");
	check(fxpw_get_effect_value(nullptr, 0) == 0.0f, "get_effect_value(NULL)", "non-zero");
	check(fxpw_get_effect_value(nullptr, -1) == 0.0f, "get_effect_value bad index", "non-zero");
	check(fxpw_get_num_eq_bands(nullptr) == 0, "num_eq_bands(NULL)", "non-zero");
	check(fxpw_get_eq_band_freq(nullptr, 0) == 0.0f, "eq_band_freq(NULL)", "non-zero");
	check(fxpw_get_eq_band_boostcut(nullptr, 0) == 0.0f, "eq_band_boostcut(NULL)", "non-zero");
	check(fxpw_load_preset(nullptr, nullptr) == -1, "load_preset(NULL)", "non--1");
	fxpw_set_power(nullptr, 1);
	fxpw_set_effect_value(nullptr, 0, 1.0f);
	fxpw_set_eq_band(nullptr, 0, 100.0f, 1.0f);
	fxpw_stop(nullptr);

	long long frames = -7, dropped = -7, underruns = -7;
	int rate = -7, channels = -7, state = -7, ring_frames = -7;
	fxpw_get_stats(nullptr, &frames, &dropped, &underruns, &rate, &channels, &state,
		       &ring_frames);
	/* fxpw_get_stats(NULL) returns before touching any output, so every
	 * caller-supplied field must still hold its pre-set sentinel. */
	check(frames == -7 && dropped == -7 && underruns == -7 && rate == -7 &&
	      channels == -7 && state == -7 && ring_frames == -7,
	      "get_stats(NULL) leaves every output at its sentinel", "outputs written");

	char out[64] = {};
	check(fxpw_preset_name(nullptr, L"dir/Preset.fac", out, sizeof(out)) == 0 &&
		      std::string(out) == "Preset",
	      "preset_name fallback strips .fac", out);
	check(fxpw_preset_name(nullptr, L"noext", out, sizeof(out)) == 0 &&
		      std::string(out) == "noext",
	      "preset_name fallback keeps stem", out);
	check(fxpw_preset_name(nullptr, L"a/b/c.FAC", out, sizeof(out)) == 0 &&
		      std::string(out) == "c.FAC",
	      "preset_name fallback only strips lowercase .fac", out);
	check(fxpw_preset_name(nullptr, nullptr, out, sizeof(out)) == -1,
	      "preset_name null path rejected", "non--1");
	check(fxpw_preset_name(nullptr, L"x.fac", nullptr, sizeof(out)) == -1,
	      "preset_name null out rejected", "non--1");
	check(fxpw_preset_name(nullptr, L"x.fac", out, 0) == -1,
	      "preset_name zero size rejected", "non--1");
}

static saucefx::OutputDevice device(const std::string &name, int priority,
				    std::vector<saucefx::OutputPort> ports = {})
{
	saucefx::OutputDevice d;
	d.name = name;
	d.priority = priority;
	d.ports = std::move(ports);
	return d;
}

static saucefx::OutputPort port(const std::string &name, bool available)
{
	saucefx::OutputPort p;
	p.name = name;
	p.available = available;
	return p;
}

static void test_output_availability()
{
	section("OutputDevice::available");
	check(device("USB", 0).available(), "portless device is available", "unavailable");
	check(device("USB", 0).available("stale-port"), "stale port on portless device ignored",
	      "unavailable");
	check(!device("HDMI", 0, {port("a", false)}).available(), "all ports unavailable",
	      "available");
	check(device("HDMI", 0, {port("a", false), port("b", true)}).available(),
	      "one available port suffices", "unavailable");
	check(device("HDMI", 0, {port("a", false), port("b", true)}).available("b"),
	      "named available port", "unavailable");
	check(!device("HDMI", 0, {port("a", false), port("b", true)}).available("a"),
	      "named unavailable port", "available");
	check(!device("HDMI", 0, {port("a", true)}).available("missing"),
	      "missing port", "available");
	check(!device("HDMI", 0, {port("a", true)}).hasAvailablePort(""),
	      "empty port name never matches", "matched");
}

static void test_choose_output()
{
	section("chooseOutput");
	using namespace saucefx;
	OutputSnapshot snap;
	snap.connected = true;
	check(chooseOutput(snap, {}) == nullptr, "no devices -> nullptr", "device returned");

	snap.devices = {device("auto_null", 99), device("auto_null.1", 98)};
	check(chooseOutput(snap, {}) == nullptr, "fallback sinks only -> nullptr", "device returned");

	snap.devices = {device("Low", 1), device("High", 5), device("Auto", 2)};
	snap.automaticSink = "Auto";
	check(chooseOutput(snap, {}) && chooseOutput(snap, {})->name == "Auto",
	      "automatic sink beats higher priority", "wrong device");
	check(chooseOutput(snap, "Low") && chooseOutput(snap, "Low")->name == "Low",
	      "preferred device wins", "wrong device");
	snap.automaticSink.clear();
	check(chooseOutput(snap, {}) && chooseOutput(snap, {})->name == "High",
	      "highest priority wins without automatic", "wrong device");
	snap.devices = {device("Off", 9, {port("a", false)}), device("On", 1)};
	check(chooseOutput(snap, {}) && chooseOutput(snap, {})->name == "On",
	      "unavailable device skipped", "wrong device");
	check(chooseOutput(snap, "Off") && chooseOutput(snap, "Off")->name == "On",
	      "unavailable preferred falls back", "wrong device");
	snap.connected = false;
	check(chooseOutput(snap, "On") == nullptr, "disconnected snapshot -> nullptr", "device");

	OutputSnapshot ported;
	ported.connected = true;
	ported.devices = {device("Jack", 3, {port("front", false), port("rear", true)}),
			  device("Other", 1)};
	// With no automatic sink, the usable rear port keeps Jack eligible.
	check(chooseOutput(ported, "Jack", "front") == &ported.devices[0],
	      "another port on the top-priority sink remains usable", "wrong device");
	ported.automaticSink = "Other";
	check(chooseOutput(ported, "Jack", "front") && chooseOutput(ported, "Jack", "front")->name == "Other",
	      "preferred with unavailable port falls back", "wrong device");
	check(chooseOutput(ported, "Jack", "rear") && chooseOutput(ported, "Jack", "rear")->name == "Jack",
	      "preferred with available port wins", "wrong device");
}

static void test_fallback_and_cancellation()
{
	section("isFallbackSink / StartupCancellation");
	check(saucefx::isFallbackSink("auto_null"), "auto_null is fallback", "not fallback");
	check(saucefx::isFallbackSink("auto_null.2"), "auto_null.N is fallback", "not fallback");
	check(!saucefx::isFallbackSink("auto_nullx"), "auto_nullx is not fallback", "fallback");
	check(!saucefx::isFallbackSink("SauceFX"), "SauceFX is not fallback", "fallback");

	int polls = 0;
	auto poll = [](void *ctx) { return ++*static_cast<int *>(ctx) == 2 ? 1 : 0; };
	saucefx::StartupCancellation cancel{poll, &polls};
	check(!cancel.requested(), "first poll not cancelled", "cancelled");
	check(cancel.requested(), "second poll cancels", "not cancelled");
	check(cancel.requested(), "third request stays cancelled", "not cancelled");
	check(polls == 2, "cancellation latches without re-polling", num(static_cast<size_t>(polls)));
	saucefx::StartupCancellation never{nullptr, nullptr};
	check(!never.requested(), "no poll callback never cancels", "cancelled");
}

int main()
{
	debug_trace = std::getenv("DEBUG_TRACE") != nullptr &&
		      std::strcmp(std::getenv("DEBUG_TRACE"), "0") != 0;
	test_ring_fifo_and_wrap();
	test_ring_full_and_flush();
	test_ring_partial_transfers();
	test_ring_invalidate();
	test_supports_buffer_request();
	test_sink_name_is_safe();
	test_sink_tag();
	test_process_alive();
	test_abandoned_sink_legacy();
	test_worker_interval();
	test_null_handle_entry_points();
	test_output_availability();
	test_choose_output();
	test_fallback_and_cancellation();
	std::printf("pwbridgetest: all checks passed\n");
	return 0;
}
