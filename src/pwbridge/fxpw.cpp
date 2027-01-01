/*
 * fxpw - SauceFX real-time PipeWire bridge, library form.
 *
 * Same machinery the saucefxrt CLI drives: a virtual "SauceFX" null sink
 * captures into the FxSound DfxDsp float path and renders to the real
 * device. pw objects live on this library's own worker thread; control
 * calls may be made from the caller's GUI thread exactly like the FxSound
 * app mutates DfxDsp from its message thread.
 *
 * Split out of saucefxrt.cpp into a reusable library (behavior-preserving).
 */
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/node/io.h>
#include <spa/utils/result.h>
#include <spa/utils/json.h>

#include <DfxDsp.h>
#include <codedefs.h>
#include <dfxpDefs.h>

#include "fxpw.h"
#include "gap_events.h"
#include "outputs.h"
#include "silence_gate.h"
#include "../shims/reg_linux.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <filesystem>
#include <signal.h>
#include <sys/types.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>

/* ------------------------------------------------------------------ */
/* Ring buffer: capture -> render (stereo interleaved floats)          */

#define RING_FRAMES 65536

struct ring {
	float buf[RING_FRAMES * 2];
	// Keep sequence numbers, wrapping only the storage index. A pause can
	// then mark the end of stale audio without moving the consumer's cursor.
	std::atomic<size_t> rd{0}; /* the current consumer owns rd, capture owns wr */
	std::atomic<size_t> wr{0};
	std::atomic<size_t> discard_before{0}; /* pause, replacement or overflow */
	std::atomic<size_t> opening_end{0}; /* first block after a pause or empty queue */
	// Normally only render advances rd. On a full, suspended stream the
	// next capture can reclaim stale frames if no read is in flight. No
	// callback may wait for the other or overwrite a read in progress.
	std::atomic_flag consuming = ATOMIC_FLAG_INIT;
	size_t last_discard = 0; /* consumer only */
	size_t wake_backlog = 0; /* fixed allowance for one large idle quantum */
};

static void ring_init(struct ring *r)
{
	r->rd.store(0);
	r->wr.store(0);
	r->discard_before.store(0);
	r->opening_end.store(0);
	r->last_discard = 0;
	r->wake_backlog = 0;
}

static size_t ring_avail(const struct ring *r)
{
	// Sequence counters distinguish full from empty. A statistics reader
	// may see both cursors advance between loads, so bound that estimate.
	const size_t rd = r->rd.load(std::memory_order_acquire);
	return std::min<size_t>(RING_FRAMES, r->wr.load(std::memory_order_acquire) - rd);
}

static size_t ring_discard_stale(struct ring *r);

static size_t ring_push(struct ring *r, const float *src, size_t frames,
			 size_t *discarded = nullptr)
{
	const size_t wr = r->wr.load(std::memory_order_relaxed);
	size_t used = wr - r->rd.load(std::memory_order_acquire);
	if (frames > RING_FRAMES - used) {
		// The first new block may arrive before render gets a chance to
		// apply the pause cutoff. Reclaim only already invalidated audio.
		if (!r->consuming.test_and_set(std::memory_order_acquire)) {
			const size_t stale = ring_discard_stale(r);
			r->consuming.clear(std::memory_order_release);
			if (discarded)
				*discarded = stale;
		}
		used = wr - r->rd.load(std::memory_order_acquire);
	}
	frames = std::min(frames, RING_FRAMES - used);
	if (!frames)
		return 0;
	const size_t offset = wr % RING_FRAMES;
	const size_t first = std::min(frames, RING_FRAMES - offset);
	memcpy(r->buf + 2 * offset, src, first * 2 * sizeof(float));
	if (frames > first)
		memcpy(r->buf, src + 2 * first, (frames - first) * 2 * sizeof(float));
	if (!used || wr == r->discard_before.load(std::memory_order_relaxed))
		r->opening_end.store(wr + frames, std::memory_order_relaxed);
	r->wr.store(wr + frames, std::memory_order_release);
	return frames;
}

static size_t ring_pop(struct ring *r, float *dst, size_t frames)
{
	const size_t rd = r->rd.load(std::memory_order_relaxed);
	frames = std::min(frames, r->wr.load(std::memory_order_acquire) - rd);
	if (!frames)
		return 0;
	const size_t offset = rd % RING_FRAMES;
	const size_t first = std::min(frames, RING_FRAMES - offset);
	memcpy(dst, r->buf + 2 * offset, first * 2 * sizeof(float));
	if (frames > first)
		memcpy(dst + 2 * first, r->buf, (frames - first) * 2 * sizeof(float));
	r->rd.store(rd + frames, std::memory_order_release);
	return frames;
}

/* Consumer only. Drop just the frames published before disconnection. */
static size_t ring_flush(struct ring *r)
{
	const size_t rd = r->rd.load(std::memory_order_relaxed);
	const size_t wr = r->wr.load(std::memory_order_acquire);
	r->wake_backlog = 0;
	r->rd.store(wr, std::memory_order_release);
	return wr - rd;
}

static void ring_invalidate(struct ring *r)
{
	// Control loop only. A concurrent overflow can advance the cutoff
	// between these loads. Retry here so capture needs only a store.
	size_t previous = r->discard_before.load(std::memory_order_acquire);
	while (!r->discard_before.compare_exchange_weak(previous,
		r->wr.load(std::memory_order_acquire), std::memory_order_acq_rel,
		std::memory_order_acquire)) {}
}

static size_t ring_discard_stale(struct ring *r)
{
	const size_t cutoff = r->discard_before.load(std::memory_order_acquire);
	if (cutoff == r->last_discard)
		return 0;
	r->last_discard = cutoff;
	r->wake_backlog = 0;
	const size_t stale = cutoff - r->rd.load(std::memory_order_relaxed);
	// A cutoff behind rd gives a large unsigned difference. Never rewind
	// a consumer that ran between the control loop's load and store.
	if (!stale || stale > ring_avail(r))
		return 0;
	r->rd.store(cutoff, std::memory_order_release);
	return stale;
}

/* ------------------------------------------------------------------ */

/* Request a ~5 ms graph quantum, without forcing the desktop's clock/rate. */
#define STREAM_LATENCY "256/48000"

/* An AppImage can run a build made with newer headers against 0.3.48.
 * In that ABI the word after pw_buffer::size is not a frame request. */
static bool supports_buffer_request(const char *version)
{
	unsigned major, minor, patch;
	return version && sscanf(version, "%u.%u.%u", &major, &minor, &patch) == 3 &&
		(major > 0 || minor > 3 || (minor == 3 && patch >= 50));
}

/* One queued preset request: the parsed snapshot plus the preset_epoch it
 * belongs to. The epoch travels with the pointer so the audio worker
 * cannot pair a newer snapshot with an older epoch (or vice versa). The
 * caller thread allocates and frees it; the audio worker only exchanges
 * pointers and moves consumed/superseded requests to the retired slots
 * for caller-side release (no file I/O and no frees on the audio path). */
struct PresetRequest {
	DfxPresetSnapshot *snapshot;
	unsigned long epoch;
	/* session_seq captured when this request was published. A request
	 * from an older session (queued across a reconnect) is due at once:
	 * retry_ms is a deadline on clock_ms, which restarts at 0 in the
	 * new session, and teardown never touches the request itself. */
	unsigned long session;
	int attempts; /* failed apply attempts on the audio path */
	double retry_ms; /* earliest clock_ms for the next attempt (worker-owned
			  * while queued; set before publication) */
};

struct SinkLease {
	std::string tag;
	std::string directory;
	int fd = -1;
	bool may_exist = false;

	~SinkLease() {
		if (fd >= 0) {
			if (!may_exist)
				unlink((directory + tag).c_str());
			close(fd);
		}
	}
};

// A stable, nonblocking wakeup across worker reconnects. Neither the
// caller nor the Pulse thread needs to borrow a live PipeWire loop.
struct WorkerWake {
	const int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	~WorkerWake() { if (fd >= 0) close(fd); }
	void signal() const
	{
		while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
	}
};

struct FXPW {
	/* pw objects (loop thread only) */
	struct pw_loop *loop;
	struct pw_context *ctx;
	struct pw_core *core;
	struct pw_registry *registry;
	struct spa_hook registry_listener;
	WorkerWake wake; // outlives the output monitor and all its callbacks
	struct spa_source *stream_event;

	std::atomic<int> state{0}; /* FXPW_STATE_* */
	/* Loop ticks for startup timeouts/statistics. Atomic because the
	 * audio callback and the GUI thread read it as a preset deadline
	 * while the loop thread advances/resets it; only the loop thread
	 * writes it. */
	std::atomic<double> clock_ms{0.0};
	int rc;

	std::thread worker;
	std::mutex mtx;
	std::condition_variable cv;
	std::atomic<bool> ready{false}; /* reached ST_RUN */
	std::atomic<bool> failed{false};
	char err_buf[128];

	std::atomic<bool> connected{false};          /* capture attached to sink */
	std::atomic<bool> stop_requested{false};     /* fxpw_stop() asked to exit */
	std::atomic<bool> reconnect_requested{false};
	struct spa_hook core_listener;
	bool core_listener_added;
	int reconnect_backoff_ms;                    /* loop thread only */

	struct pw_stream *capture;
	struct spa_hook capture_listener;
	struct pw_stream *render;
	struct spa_hook render_listener;
	std::atomic<const spa_io_rate_match *> render_rate_match{nullptr};
	std::atomic<const spa_io_position *> render_position{nullptr};
	bool has_buffer_request = supports_buffer_request(pw_get_library_version());

	/* graph */
	uint32_t sink_node_id;      /* SauceFX virtual sink */
	uint32_t owned_node_id;     /* verified object.path in this registry */
	uint32_t default_metadata_id;
	std::string sink_serial;
	bool sink_stop_attempted;
	char sink_name[48];
	std::unordered_map<uint32_t, std::string> output_nodes;
	uint32_t render_node_id; /* most recent attempt, including a failed one */
	bool render_failed;
	std::atomic<bool> has_render{false};
	std::atomic<bool> outputs_changed{true}; // outlives the monitor callback
	std::unique_ptr<saucefx::OutputMonitor> outputs;
	std::mutex output_mutex;
	FXPWOutputState output_state{};
	bool restore_pending;
	bool port_pending;
	bool output_stable = false; // worker only, false until a route is confirmed
	std::chrono::steady_clock::time_point route_retry_at;
	std::chrono::steady_clock::time_point port_retry_at;
	std::chrono::steady_clock::time_point render_retry_at;
	SinkLease lease;

	/* negotiated capture format */
	std::atomic<int> ch{0};
	std::atomic<int> rate{0};
	/* negotiated render rate; the fallback frame request converts the
	 * graph quantum with the render stream's rate, not the capture's */
	std::atomic<int> render_rate{0};

	/* dsp */
	DfxDsp *dsp;
	bool bypass;
	bool stats;
	saucefx::GapTrace *trace = nullptr; // immutable after startup, CLI-owned
	long cap_buffers;
	// Best-effort level sample, separate from gap capacity and loss counts.
	std::atomic<bool> level_pending{false};
	double level_rms;
	long level_frames;
	size_t level_ring;

	/* digital-silence decision; counters are capture/loop-thread only */
	struct saucefx_silence_gate gate;
	// The capture callback publishes only transitions. The loop thread owns
	// stream properties and keeps the graph running until effect tails end.
	std::atomic<bool> settled{false};
	std::atomic<bool> spectrum_requested{false};
	long spectrum_frames = 0; /* capture only */
	bool holding_capture = true;
	std::chrono::steady_clock::time_point silence_through;
	int gate_ch;
	int gate_rate;
	unsigned int gate_seq;
	std::atomic<unsigned int> dsp_change_seq{0};

	/* Preset/power handoff. The audio callback is lock-free: it only
	 * accesses the atomics below (all single-word and lock-free on the
	 * supported 64-bit targets; statically checked in dsp_setup()). */
	std::atomic<bool> power_on{false};   /* GUI power switch */
	std::atomic<bool> power_dirty{false}; /* tryPowerOn deferred; retry next buffer */
	std::atomic<bool> dsp_inited{false};
	/* Latest queued request, or NULL. exchanged to NULL by the worker for
	 * one attempt and compare-exchanged back on busy/failure retry. The
	 * snapshot inside was parsed on the caller thread; the audio path
	 * never reads the .fac file. */
	std::atomic<PresetRequest *> pending_preset_request{nullptr};
	/* Consumed/superseded requests awaiting caller-thread release. Under
	 * the single-caller contract at most one in-flight plus one queued
	 * request can retire between caller drains, so two slots suffice;
	 * four leaves margin. A full array (contract violation) drops the
	 * pointer, records preset_retire_overflow and the caller logs it
	 * once — never a silent leak. */
	static constexpr int kRetiredPresetSlots = 4;
	std::atomic<PresetRequest *> retired_preset_requests[kRetiredPresetSlots]{
		nullptr, nullptr, nullptr, nullptr
	};
	/* Incremented by the caller on every fxpw_load_preset() BEFORE it
	 * withdraws/applies the new request, so an audio attempt that was
	 * already in flight cannot overwrite the newer apply: tryApplyPreset()
	 * re-checks it after taking eq_control_mutex_. */
	std::atomic<unsigned long> preset_epoch{0};
	/* Bumped by session_teardown() (loop thread). Requests carry the
	 * seq they were published under, so a still-pending request from
	 * the previous session is treated as due in dsp_setup() instead of
	 * teardown reaching into a request it does not own. */
	std::atomic<unsigned long> session_seq{0};
	std::atomic<bool> preset_retire_overflow{false};

	// PipeWire can share read-only monitor samples across clients. Effects
	// need writable storage, allocated here rather than in the callback.
	float capture_scratch[RING_FRAMES * 2];
	struct ring ring;
	std::atomic<long long> frames_captured{0};
	std::atomic<long long> frames_dropped{0};
	std::atomic<long long> underruns{0};
	/* Steady-clock nanoseconds of the newest capture callback. The meter
	 * needs a direction-agnostic "is audio arriving" signal: settled alone
	 * stays true forever once the graph goes quiet, so resumed playback
	 * could never wake it back to full cadence. */
	std::atomic<long long> last_capture_ns{0};
	/* Gap instrumentation (relaxed atomics only; read unlocked via
	 * fxpw_get_stats). Distinguishes capture stalls (underrun with a
	 * stale last-capture-push) from render-side discards and
	 * consuming-flag skips. Instrumentation only: no zeroing, gate
	 * or discard behaviour is changed. */
	std::atomic<std::uint64_t> gap_underrun_max_shortfall{0};
	std::atomic<std::uint64_t> gap_underrun_last_capture_age_frames{0};
	std::atomic<std::uint64_t> gap_underrun_max_capture_age_frames{0};
	std::atomic<std::uint64_t> gap_underrun_last_capture_age_ms{0};
	std::atomic<std::uint64_t> gap_underrun_max_capture_age_ms{0};
	std::atomic<std::uint64_t> gap_invalid_empty{0};
	std::atomic<std::uint64_t> gap_invalid_corrupted{0};
	std::atomic<std::uint64_t> gap_discard_stale_events{0};
	std::atomic<std::uint64_t> gap_discard_stale_frames{0};
	std::atomic<std::uint64_t> gap_trim_backlog_events{0};
	std::atomic<std::uint64_t> gap_trim_backlog_frames{0};
	std::atomic<std::uint64_t> gap_discard_before_events{0};
	std::atomic<std::uint64_t> gap_discard_before_frames{0};
	std::atomic<std::uint64_t> gap_ring_flush_events{0};
	std::atomic<std::uint64_t> gap_ring_flush_frames{0};
	std::atomic<std::uint64_t> gap_invalidate_events{0};
	std::atomic<std::uint64_t> gap_consuming_skips{0};
	/* Capture-age bookkeeping: render frames consumed since the last
	 * successful capture push, plus that push's monotonic timestamp. */
	std::atomic<std::uint64_t> gap_render_frames_consumed{0};
	std::atomic<std::uint64_t> gap_last_capture_push_render_consumed{0};
	std::atomic<std::uint64_t> gap_last_capture_push_ns{0};
	double stats_ms;

	bool quiet;
	bool make_default;
	std::string previous_default;
};

static void log_info(FXPW *a, const char *fmt, ...)
{
	if (a->quiet)
		return;
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "fxpw: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
}

static void set_error(FXPW *a, const char *msg)
{
	/* The worker observes failed even if the loop does not exist yet. */
	{
		std::lock_guard<std::mutex> lk(a->mtx);
		a->failed = true;
		a->state.store(FXPW_STATE_ERROR, std::memory_order_release);
		if (a->err_buf[0] == '\0')
			snprintf(a->err_buf, sizeof(a->err_buf), "%s", msg);
	}
	log_info(a, "FATAL: %s", msg);
	a->cv.notify_all();
}

/* A runtime loss: take the session down and let bridge_thread_main rebuild
 * it. Never queried by the GUI thread; state/connected are what it reads. */
static void request_reconnect(FXPW *a, const char *why)
{
	{
		std::lock_guard<std::mutex> lk(a->mtx);
		if (a->state.load(std::memory_order_acquire) == FXPW_STATE_RECONNECT)
			return;
		a->state.store(FXPW_STATE_RECONNECT, std::memory_order_release);
		a->connected.store(false, std::memory_order_release);
		a->reconnect_requested.store(true, std::memory_order_release);
	}
	log_info(a, "audio connection lost (%s); reconnecting", why);
}

/* Before the pipeline ever ran this is a startup failure (fxpw_start
 * returns NULL and the Rust side retries); afterwards it is transient. */
static void bridge_failure(FXPW *a, const char *why)
{
	if (a->ready.load(std::memory_order_acquire))
		request_reconnect(a, why);
	else
		set_error(a, why);
}

/* Waits up to ms unless fxpw_stop() is called. Returns false on stop. */
static bool wait_unless_stopped(FXPW *a, double ms)
{
	std::unique_lock<std::mutex> lk(a->mtx);
	a->cv.wait_for(lk, std::chrono::milliseconds((long)ms), [&] {
		return a->stop_requested.load(std::memory_order_acquire);
	});
	return !a->stop_requested.load(std::memory_order_acquire);
}

/* ------------------------------------------------------------------ */
/* DSP control - mirrors FxController::selectPreset + AudioPassthru    */

/* Retire a request consumed or superseded by the audio worker. Takes no
 * lock: the first empty atomic slot wins, and the caller frees it later
 * via free_retired_preset_requests(). A full array means the single-caller
 * contract was violated; record it for the caller to log once, and leak
 * rather than call valsFreeUp() (malloc/free) on the audio thread. */
static void retire_preset_request(FXPW *a, PresetRequest *req)
{
	if (req == NULL)
		return;
	for (int i = 0; i < FXPW::kRetiredPresetSlots; i++) {
		PresetRequest *expected = NULL;
		if (a->retired_preset_requests[i].compare_exchange_strong(
			    expected, req, std::memory_order_acq_rel))
			return;
	}
	a->preset_retire_overflow.store(true, std::memory_order_release);
}

/* Caller-thread release of one request and its snapshot. */
static void free_preset_request(FXPW *a, PresetRequest *req)
{
	if (req == NULL)
		return;
	a->dsp->freePresetSnapshot(req->snapshot);
	delete req;
}

/* Caller-thread release of everything the audio worker retired; never
 * called from the audio path (valsFreeUp does malloc/free work). */
static void free_retired_preset_requests(FXPW *a)
{
	for (int i = 0; i < FXPW::kRetiredPresetSlots; i++) {
		PresetRequest *req =
			a->retired_preset_requests[i].exchange(NULL, std::memory_order_acq_rel);
		free_preset_request(a, req);
	}
	if (a->preset_retire_overflow.exchange(false, std::memory_order_acq_rel))
		log_info(a, "preset request retire slots full; dropped a snapshot (caller contract violated)");
}

/* Put a request the audio worker could not complete back at the head of
 * the queue, unless a newer caller request superseded its epoch or another
 * request is already queued. */
static void requeue_preset_request(FXPW *a, PresetRequest *req, double retry_ms)
{
	req->retry_ms = retry_ms;
	PresetRequest *expected = NULL;
	if (a->preset_epoch.load(std::memory_order_acquire) == req->epoch &&
	    a->pending_preset_request.compare_exchange_strong(
		    expected, req, std::memory_order_acq_rel))
		return;
	retire_preset_request(a, req);
}

/* GUI thread only. Publish the control values as they are applied, then
 * persist them together after the DSP releases its control lock. */
static int push_preset(FXPW *a, DfxPresetSnapshot *snapshot)
{
	if (snapshot == NULL)
		return -1;
	RegShimWriteBatch batch;
	return a->dsp->applyPreset(snapshot);
}

static bool dsp_setup(FXPW *a, int bps, int nch, int srate)
{
	static_assert(std::atomic<PresetRequest *>::is_always_lock_free,
		      "preset handoff pointer must be lock-free on the RT path");
	static_assert(std::atomic<unsigned long>::is_always_lock_free,
		      "preset epoch must be lock-free on the RT path");
	static_assert(std::atomic<double>::is_always_lock_free,
		      "clock_ms must be lock-free on the RT path");

	/* Lock-free preset/power handoff: no mutex is taken on the audio
	 * callback. The snapshot was parsed on the caller thread; taking it
	 * only exchanges a pointer, so the worker never reads or re-parses
	 * the .fac file. retry_ms is written by the caller before release
	 * publication and afterwards only by this (the audio) thread. */
	bool first = !a->dsp_inited.load(std::memory_order_acquire);
	bool power_retry = a->power_dirty.exchange(false, std::memory_order_acq_rel);

	/* Take ownership of the queued request first (exchange, not a
	 * load+deref): while the worker owns it the caller cannot free it,
	 * and it is only handed back through the queue or a retire slot.
	 * A request not yet at its retry deadline is put straight back. */
	PresetRequest *req =
		a->pending_preset_request.exchange(NULL, std::memory_order_acq_rel);
	unsigned long session = a->session_seq.load(std::memory_order_acquire);
	bool due = false;
	if (req != NULL &&
	    (req->session != session ||
	     a->clock_ms.load(std::memory_order_relaxed) >= req->retry_ms)) {
		/* A request published before a session teardown is due now:
		 * its deadline is on the previous session's clock_ms. */
		req->session = session;
		due = true;
	} else if (req != NULL) {
		requeue_preset_request(a, req, req->retry_ms);
		req = NULL;
	}

	/* First call commonly returns NOT_OKAY until fully_initialized
	 * (matches AudioPassthruPrivate.cpp:533); call every buffer like
	 * the Windows code does. */
	const bool format_ok = a->dsp->setSignalFormat(bps, nch, srate, bps) == 0;
	a->dsp_inited.store(format_ok, std::memory_order_release);

	if (due) {
		/* tryApplyPreset() re-checks preset_epoch after taking
		 * eq_control_mutex_ so an attempt captured before a newer
		 * caller request cannot overwrite that newer apply. */
		int rc = a->dsp->tryApplyPreset(req->snapshot, &a->preset_epoch,
						req->epoch);
		if (rc == 1) {
			/* A GUI-side control update holds the engine lock: keep
			 * the same parsed snapshot (no file read or re-parse)
			 * and retry on the very next buffer. */
			requeue_preset_request(a, req,
				a->clock_ms.load(std::memory_order_relaxed));
		} else if (rc == 2) {
			/* Superseded between capture and lock acquire: a
			 * newer caller request owns the engine now. */
			retire_preset_request(a, req);
		} else if (rc != 0) {
			/* Applying the parsed snapshot failed (not a file
			 * read; no I/O happens here). Retry on a 500 ms
			 * cadence for a bounded number of attempts, then drop
			 * with one log line. Recovering from a missing or
			 * corrupt .fac requires a caller reload
			 * (fxpw_load_preset), which re-prefetches it. */
			if (++req->attempts >= 3) {
				log_info(a, "tryApplyPreset FAILED; dropping preset request after %d attempts", req->attempts);
				retire_preset_request(a, req);
			} else {
				requeue_preset_request(a, req,
					a->clock_ms.load(std::memory_order_relaxed) + 500.0);
			}
		} else {
			/* Applied: hand the request back for caller-thread free. */
			retire_preset_request(a, req);
		}
	}

	/* Power-on defers the same way: a GUI-side control update may hold
	 * the engine lock, so try it and let a later buffer retry instead of
	 * blocking the callback. */
	if (due || first || power_retry) {
		const bool power = a->power_on.load(std::memory_order_acquire);
		if (a->dsp->tryPowerOn(power) && power == a->power_on.load(std::memory_order_acquire)) {
			if (due)
				log_info(a, "dsp powered on (with preset)");
			else
				log_info(a, "dsp powered on");
		} else {
			a->power_dirty.store(true, std::memory_order_release);
		}
	}
	return format_ok;
}

/* Invalidate the digital-silence decision after engine state changed. The
 * sequence is bumped *after* the mutation; the capture callback re-arms both
 * guard windows when it observes a new value. No lock is taken. */
static void invalidate_gate(FXPW *a)
{
	a->dsp_change_seq.fetch_add(1, std::memory_order_relaxed);
}

/* ------------------------------------------------------------------ */
/* capture stream: SauceFX sink monitor -> DSP -> ring                */

/* Relaxed-only gap-counter helpers: one atomic op per event, no locks. */
static void gap_note_max(std::atomic<std::uint64_t> *slot, std::uint64_t value)
{
	std::uint64_t current = slot->load(std::memory_order_relaxed);
	while (value > current &&
	       !slot->compare_exchange_weak(current, value,
					    std::memory_order_relaxed,
					    std::memory_order_relaxed)) {
	}
}

static void gap_note_discard(std::atomic<std::uint64_t> *events,
			     std::atomic<std::uint64_t> *frames, size_t count)
{
	if (count) {
		events->fetch_add(1, std::memory_order_relaxed);
		frames->fetch_add((std::uint64_t)count, std::memory_order_relaxed);
	}
}

static void capture_process(void *data)
{
	FXPW *a = (FXPW *)data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(a->capture);

	if (b == NULL)
		return;

	struct spa_data *d = b->buffer && b->buffer->n_datas ? b->buffer->datas : nullptr;
	if (!d || !d->data || !d->chunk || d->chunk->size == 0 ||
	    d->chunk->offset > d->maxsize || d->chunk->size > d->maxsize - d->chunk->offset ||
	    (reinterpret_cast<uintptr_t>(d->data) + d->chunk->offset) % alignof(float) != 0 ||
	    d->chunk->size > sizeof(a->capture_scratch) ||
	    d->chunk->size % (2 * sizeof(float)) != 0 ||
	    (d->chunk->stride && d->chunk->stride != 2 * sizeof(float))) {
		if (a->trace)
			a->trace->note(a->trace->capture, "invalid_layout");
		pw_stream_queue_buffer(a->capture, b);
		return;
	}

	// Both streams negotiate interleaved stereo. The ring has a fixed stride.
	constexpr int nch = 2;
	a->last_capture_ns.store(
		(long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count(),
		std::memory_order_relaxed);
	float *src = (float *)((uint8_t *)d->data + d->chunk->offset);
	long frames = (long)d->chunk->size / (long)(sizeof(float) * nch);

	// Some older SPA headers only define the corrupted flag.
	int invalid_flags = SPA_CHUNK_FLAG_CORRUPTED;
#ifdef SPA_CHUNK_FLAG_EMPTY
	invalid_flags |= SPA_CHUNK_FLAG_EMPTY;
#endif
	if (d->chunk->flags & invalid_flags) {
#ifdef SPA_CHUNK_FLAG_EMPTY
		if (d->chunk->flags & SPA_CHUNK_FLAG_EMPTY) {
			a->gap_invalid_empty.fetch_add(1, std::memory_order_relaxed);
			if (a->trace)
				a->trace->note(a->trace->capture, "invalid_empty", frames);
		}
#endif
		if (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) {
			a->gap_invalid_corrupted.fetch_add(1, std::memory_order_relaxed);
			if (a->trace)
				a->trace->note(a->trace->capture, "invalid_corrupted", frames);
		}
		src = a->capture_scratch;
		memset(src, 0, d->chunk->size);
	} else if (!(d->flags & SPA_DATA_FLAG_WRITABLE)) {
		memcpy(a->capture_scratch, src, d->chunk->size);
		src = a->capture_scratch;
	}

	if (a->bypass) {
		// The CLI's raw bypass never enters the DSP's input guard.
		for (long i = 0; i < frames * nch; ++i)
			src[i] = DfxDsp::sanitizeSample(src[i]);
	} else {
		/* Mark this callback as the real-time thread for the registry
		 * shim: RT reads are lock-free and RT writes (preset apply,
		 * power toggle) update the mirror and
		 * defer persistence to the shim flusher instead of taking
		 * storeMutex()/rewriting the store file here. */
		regShimSetRtThread(1);
		/* Unconditional, exactly as before: format, preset and first
		 * power-on still get serviced on every buffer. Only the
		 * processor call below can be skipped. */
		const int cur_rate = a->rate.load(std::memory_order_acquire);
		const bool format_ok = dsp_setup(a, 32, nch, cur_rate);
		// Each delivered draw requests a second of analysis. This covers
		// the visible meter's 500 ms idle cadence, and stops the filters
		// automatically when a compositor stops sending frames.
		if (a->spectrum_requested.load(std::memory_order_relaxed) &&
		    a->spectrum_requested.exchange(false, std::memory_order_relaxed))
			a->spectrum_frames = cur_rate;
		a->dsp->setSpectrumEnabled(a->spectrum_frames > 0 && a->power_on.load(std::memory_order_relaxed));
		a->spectrum_frames = std::max(0L, a->spectrum_frames - frames);
		// Passive links don't deliver silence buffers while suspended. Account
		// for the missing time in the level detector on the first callback
		// back. The worker can sleep too, so measure real elapsed time only
		// on the skipped path. A steady stream of zeroes is already counted.
		std::chrono::steady_clock::time_point skip_start;
		if (a->gate.skipping && cur_rate == a->gate_rate) {
			skip_start = std::chrono::steady_clock::now();
			const auto gap = std::chrono::duration<double>(skip_start - a->silence_through).count();
			if (gap > 0.1)
				a->dsp->advanceSilence((int)(std::min(gap, 60.0) * cur_rate));
		}

		/* A control mutation bumps the sequence after it changes the
		 * engine; a new negotiation changes the windows. Either way
		 * the old silence evidence is discarded. */
		unsigned int seq = a->dsp_change_seq.load(
			std::memory_order_relaxed);
		if (seq != a->gate_seq) {
			a->gate_seq = seq;
			saucefx_gate_reset(&a->gate);
		}
		if (nch != a->gate_ch || cur_rate != a->gate_rate) {
			a->gate_ch = nch;
			a->gate_rate = cur_rate;
			saucefx_gate_init(&a->gate,
				cur_rate > 0 ? cur_rate : 0);
		}

		/* Unknown rate fails open: in_zero stays false. */
		int in_zero = cur_rate > 0 &&
			saucefx_gate_zero(src, frames * nch);

		const bool skipping = a->gate.skipping;
		if (format_ok && saucefx_gate_decision(&a->gate, in_zero, frames)) {
			if (!skipping)
				skip_start = std::chrono::steady_clock::now();
			// Only a gap beyond this block is unaccounted for, even at
			// low rates where a single quantum can exceed 100 ms.
			a->silence_through = skip_start + std::chrono::nanoseconds(1000000000LL * frames / cur_rate);
			a->dsp->advanceSilence((int)frames);
			saucefx_gate_skipped(&a->gate, frames);
		} else if (!format_ok || a->dsp->processAudio((short int *)src,
							 (short int *)src, (int)frames, 0) != 0) {
			// A failed in-place operation can leave a partially processed
			// block. Preserve timing with silence and retry with fresh state.
			if (a->trace)
				a->trace->note(a->trace->capture,
					format_ok ? "dsp_process_error" : "dsp_format_error", frames);
			memset(src, 0, d->chunk->size);
			a->dsp->resetAudioHistory();
			saucefx_gate_reset(&a->gate);
		} else {
			saucefx_gate_processed(&a->gate,
				saucefx_gate_output_silent(src, frames * nch),
				frames);
		}
		regShimSetRtThread(0);
	}
	// The raw CLI bypass has no filter tail. A passive link still processes
	// every upstream buffer, including the first sample after a long pause.
	const bool settled = a->bypass || a->gate.skipping;
	if (settled != a->settled.load(std::memory_order_relaxed)) {
		a->settled.store(settled, std::memory_order_release);
		a->wake.signal();
	}

	long long cap = frames;
	const bool rendering = a->has_render.load(std::memory_order_acquire);
	size_t discarded = 0;
	size_t wrote = rendering ? ring_push(&a->ring, src, (size_t)frames, &discarded) : 0;
	if (discarded)
		gap_note_discard(&a->gap_discard_stale_events, &a->gap_discard_stale_frames, discarded);
	if (discarded && a->trace)
		a->trace->note(a->trace->capture, "discard_stale", discarded);
	if (wrote) {
		a->gap_last_capture_push_render_consumed.store(
			a->gap_render_frames_consumed.load(std::memory_order_relaxed),
			std::memory_order_relaxed);
		a->gap_last_capture_push_ns.store(
			(std::uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),
			std::memory_order_relaxed);
	}
	a->frames_captured += (long long)wrote;
	if (a->trace)
		a->trace->finish_capture(frames, wrote, rendering);
	if (discarded || wrote != (size_t)frames)
		a->frames_dropped += (long long)discarded + cap - (long long)wrote;
	// An overflow invalidates only the frames queued so far. Capture owns
	// wr, so even a delayed notification cannot erase a newer block.
	if (rendering && wrote < (size_t)frames) {
		gap_note_discard(&a->gap_discard_before_events, &a->gap_discard_before_frames,
				 (size_t)((long)frames - (long)wrote));
		a->ring.discard_before.store(a->ring.wr.load(std::memory_order_relaxed), std::memory_order_release);
	}

	if (a->stats && !a->quiet && frames > 0 && (a->cap_buffers++ % 100) == 0 &&
	    !a->level_pending.load(std::memory_order_acquire)) {
		double sum = 0;
		for (long i = 0; i < frames * nch; i++)
			sum += (double)src[i] * (double)src[i];
		a->level_rms = sqrt(sum / (frames * nch));
		a->level_frames = frames;
		a->level_ring = ring_avail(&a->ring);
		a->level_pending.store(true, std::memory_order_release);
	}

	pw_stream_queue_buffer(a->capture, b);
}

static void capture_param_changed(void *data, uint32_t id, const struct spa_pod *param);

static void capture_state_changed(void *data, enum pw_stream_state,
				  enum pw_stream_state state, const char *error)
{
	FXPW *a = (FXPW *)data;

	/* A daemon restart kills the socket before any registry removal can
	 * arrive, so the sink-lost guard never fires and the streams are the
	 * only witness. Take the session down and let the worker rebuild it:
	 * silently riding the dead core would leave a running engine that
	 * captures nothing. UNCONNECTED after startup covers the disconnect
	 * variants some PipeWire versions report instead of ERROR. */
	if (state == PW_STREAM_STATE_ERROR) {
		bridge_failure(a, error != nullptr ? error : "capture stream failed");
	} else if (state == PW_STREAM_STATE_UNCONNECTED) {
		bridge_failure(a, "capture stream disconnected");
	} else if (a->ready.load(std::memory_order_acquire) &&
		   (state == PW_STREAM_STATE_PAUSED ||
		    state == PW_STREAM_STATE_STREAMING)) {
		a->connected.store(true, std::memory_order_release);
	}
}

static const struct pw_stream_events capture_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = capture_state_changed,
	.param_changed = capture_param_changed,
	.process = capture_process,
};

static void render_unavailable(FXPW *a, const char *reason)
{
	a->render_failed = true;
	a->has_render.store(false, std::memory_order_release);
	a->gap_invalidate_events.fetch_add(1, std::memory_order_relaxed);
	if (a->trace)
		a->trace->note(a->trace->control, "invalidate");
	ring_invalidate(&a->ring);
	a->wake.signal();
	log_info(a, "output stream unavailable: %s", reason);
}

static void capture_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	FXPW *a = (FXPW *)data;

	if (param == NULL || id != SPA_PARAM_Format)
		return;

	struct spa_audio_info info;
	spa_zero(info);
	if (spa_format_parse(param, &info.media_type, &info.media_subtype) < 0)
		return;
	if (info.media_type != SPA_MEDIA_TYPE_audio ||
	    info.media_subtype != SPA_MEDIA_SUBTYPE_raw)
		return;
	if (spa_format_audio_raw_parse(param, &info.info.raw) < 0)
		return;

	/* The engine processes 16-192 kHz at up to 8 channels (u_dfxp.h) and
	 * only flags unsupported formats silently (dfxpBeginProcess's
	 * unsupported_format_flag); the virtual sink and its monitor are
	 * stereo, and the render path derives its stride from the capture
	 * channel count. Fail loudly on anything the engine would process to
	 * nothing instead of playing unprocessed audio. */
	if (info.info.raw.rate < 16000 || info.info.raw.rate > 192000 ||
	    info.info.raw.channels != 2 || info.info.raw.format != SPA_AUDIO_FORMAT_F32) {
		bridge_failure(a, "unsupported capture format from the audio server");
		return;
	}
	// The ring has no resampler. PipeWire converts at the device boundary,
	// so a capture rate change also requires a new render negotiation.
	const bool changed = (int)info.info.raw.rate != a->rate.load(std::memory_order_acquire);
	if (changed) {
		// The old retry deadline only applies to that format. A second
		// rate change during the first second would otherwise mute playback
		// until it expired, even if the new format is already usable.
		a->render_retry_at = {};
		if (a->has_render)
			render_unavailable(a, "capture sample rate changed");
	}
	a->ch.store(info.info.raw.channels, std::memory_order_release);
	a->rate.store(info.info.raw.rate, std::memory_order_release);
	// Reconnect after this callback returns, without waiting for a timer tick.
	if (changed)
		a->wake.signal();
	log_info(a, "capture negotiated: %d ch @ %d Hz, float32",
		 a->ch.load(std::memory_order_acquire),
		 a->rate.load(std::memory_order_acquire));
}

/* ------------------------------------------------------------------ */
/* render stream: ring -> real output device                           */

static void render_io_changed(void *data, uint32_t id, void *area, uint32_t size)
{
	auto *a = static_cast<FXPW *>(data);
	if (id == SPA_IO_RateMatch)
		a->render_rate_match.store(size >= sizeof(spa_io_rate_match)
			? static_cast<const spa_io_rate_match *>(area) : nullptr,
			std::memory_order_release);
	else if (id == SPA_IO_Position)
		a->render_position.store(size >= sizeof(spa_io_position)
			? static_cast<const spa_io_position *>(area) : nullptr,
			std::memory_order_release);
}

static void render_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	auto *a = static_cast<FXPW *>(data);

	if (param == NULL || id != SPA_PARAM_Format)
		return;

	struct spa_audio_info info;
	spa_zero(info);
	if (spa_format_parse(param, &info.media_type, &info.media_subtype) < 0)
		return;
	if (info.media_type != SPA_MEDIA_TYPE_audio ||
	    info.media_subtype != SPA_MEDIA_SUBTYPE_raw)
		return;
	if (spa_format_audio_raw_parse(param, &info.info.raw) < 0)
		return;

	if (info.info.raw.channels != 2 || info.info.raw.format != SPA_AUDIO_FORMAT_F32 ||
	    (int)info.info.raw.rate != a->rate.load(std::memory_order_acquire)) {
		render_unavailable(a, "incompatible render format");
		return;
	}
	a->render_rate.store(info.info.raw.rate, std::memory_order_relaxed);
	log_info(a, "render negotiated: %d ch @ %d Hz, float32",
		 info.info.raw.channels, info.info.raw.rate);
}

static uint64_t render_frame_request(FXPW *a, const pw_buffer *buffer)
{
#if PW_CHECK_VERSION(0, 3, 50)
	if (a->has_buffer_request && buffer->requested > 0)
		return buffer->requested;
#endif
	/* Ubuntu 22.04's PipeWire predates pw_buffer::requested. Its adapter
	 * exposes the same frame demand through SPA_IO_RateMatch instead. */
	const auto *match = a->render_rate_match.load(std::memory_order_acquire);
	if (match != nullptr && match->size > 0)
		return match->size;
	const auto *position = a->render_position.load(std::memory_order_acquire);
	int rate = a->render_rate.load(std::memory_order_relaxed);
	if (rate <= 0)
		rate = a->rate.load(std::memory_order_acquire);
	if (position && position->clock.rate.denom && rate > 0) {
		const auto &clock = position->clock;
		const uint64_t scale = (uint64_t)rate * clock.rate.num;
		const uint64_t denom = clock.rate.denom;
		if (scale == denom)
			return clock.duration;
		// Round the two cycle boundaries, not every duration. At 44.1 kHz
		// on a 48 kHz graph, five 256-frame cycles need 1176 frames, not
		// 1180. Reduce the position first to preserve phase after days up.
		const double start = clock.position % denom;
		return (uint64_t)(ceil((start + clock.duration) * scale / denom) -
			ceil(start * scale / denom));
	}
	return 0;
}

static bool ring_prefix_silent(const ring &r, size_t rd, size_t frames)
{
	const size_t offset = rd % RING_FRAMES;
	const size_t first = std::min(frames, RING_FRAMES - offset);
	return saucefx_gate_output_silent(r.buf + offset * 2, first * 2) &&
		saucefx_gate_output_silent(r.buf, (frames - first) * 2);
}

static size_t trim_render_backlog(FXPW *a, size_t frames)
{
	auto &r = a->ring;
	const size_t queued = ring_avail(&r);
	if (queued <= frames) {
		r.wake_backlog = 0;
		return 0;
	}
	// Capture can still deliver the idle quantum when render already asks
	// for smaller playback blocks. Keep one fixed allowance until the queue
	// drains, even if a bigger render request fits it for just one cycle.
	// Capture and render may round 44.1 kHz boundaries one frame apart.
	const size_t rd = r.rd.load(std::memory_order_relaxed);
	const size_t excess = queued - frames;
	const size_t opening = r.opening_end.load(std::memory_order_relaxed) - rd;
	if (!r.wake_backlog && opening && opening <= queued) {
		const size_t rate = a->rate.load(std::memory_order_relaxed);
		if (opening <= (1024 * rate + 47999) / 48000)
			r.wake_backlog = opening;
	}
	if (excess <= frames)
		return 0;

	// Never cut the first audible samples after a full block of silent
	// pre-roll. Discard the pre-roll alone if a second large block arrived.
	if (r.wake_backlog && excess <= 2 * r.wake_backlog + 1) {
		if (excess <= r.wake_backlog + 1 && !ring_prefix_silent(r, rd, excess))
			return 0;
		if (excess > r.wake_backlog + 1 && opening == r.wake_backlog &&
		    ring_prefix_silent(r, rd, opening)) {
			r.rd.store(rd + opening, std::memory_order_release);
			return opening;
		}
	}
	// Silence or a real stall. Consume only the prefix seen above, even
	// if capture has since published more samples.
	r.wake_backlog = 0;
	r.rd.store(rd + excess, std::memory_order_release);
	return excess;
}

static void render_process(void *data)
{
	FXPW *a = (FXPW *)data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(a->render);

	if (b == NULL)
		return;

	struct spa_data *d = b->buffer && b->buffer->n_datas ? b->buffer->datas : nullptr;
	if (!d || !d->chunk || !d->data || reinterpret_cast<uintptr_t>(d->data) % alignof(float)) {
		if (a->trace)
			a->trace->note(a->trace->render, "invalid_layout");
		if (d && d->chunk)
			d->chunk->size = 0;
		b->size = 0;
		pw_stream_queue_buffer(a->render, b);
		return;
	}

	// Both streams negotiate interleaved stereo. The ring has a fixed stride.
	constexpr int nch = 2;
	long frames = (long)d->maxsize / (long)(sizeof(float) * nch);
	/* maxsize is allocation capacity, not the current graph quantum. Filling
	 * it can queue many cycles of audio (or silence) in PipeWire's adapter. */
	const uint64_t requested = render_frame_request(a, b);
	if (requested > 0 && requested < (uint64_t)frames)
		frames = (long)requested;

	if (frames <= 0) {
		if (a->trace)
			a->trace->note(a->trace->render, "invalid_layout");
		d->chunk->size = 0;
		b->size = 0;
		pw_stream_queue_buffer(a->render, b);
		return;
	}

	size_t size_bytes = (size_t)frames * sizeof(float) * nch;
	size_t got = 0;
	if (!a->ring.consuming.test_and_set(std::memory_order_acquire)) {
		// A first fresh block can already be queued after a device change
		// or wake. Drop only the part before the cutoff, then allow two
		// cycles for capture/render ordering without accumulating latency.
		size_t discarded = ring_discard_stale(&a->ring);
		gap_note_discard(&a->gap_discard_stale_events, &a->gap_discard_stale_frames, discarded);
		if (discarded && a->trace)
			a->trace->note(a->trace->render, "discard_stale", discarded);
		const size_t trimmed = trim_render_backlog(a, (size_t)frames);
		gap_note_discard(&a->gap_trim_backlog_events, &a->gap_trim_backlog_frames, trimmed);
		if (trimmed && a->trace)
			a->trace->note(a->trace->render, "trim", trimmed);
		discarded += trimmed;
		got = ring_pop(&a->ring, (float *)d->data, (size_t)frames);
		a->ring.consuming.clear(std::memory_order_release);
		if (discarded)
			a->frames_dropped += (long long)discarded;
	} else {
		a->gap_consuming_skips.fetch_add(1, std::memory_order_relaxed);
		if (a->trace)
			a->trace->note(a->trace->render, "consuming_skip", frames);
	}

	if (a->trace)
		a->trace->finish_render(frames, got);
	if ((long)got < frames) {
		a->underruns++;
		gap_note_max(&a->gap_underrun_max_shortfall, (std::uint64_t)(frames - (long)got));
		const std::uint64_t last_push_ns =
			a->gap_last_capture_push_ns.load(std::memory_order_relaxed);
		if (last_push_ns) {
			/* Two relaxed atomics are not read atomically as a pair:
			 * capture can push between the loads, so a torn read can
			 * make the consumed counters appear to go backwards.
			 * Saturate at zero instead of wrapping. */
			const std::uint64_t consumed =
				a->gap_render_frames_consumed.load(std::memory_order_relaxed);
			const std::uint64_t at_push =
				a->gap_last_capture_push_render_consumed.load(std::memory_order_relaxed);
			const std::uint64_t age_frames = consumed >= at_push ? consumed - at_push : 0;
			a->gap_underrun_last_capture_age_frames.store(age_frames, std::memory_order_relaxed);
			gap_note_max(&a->gap_underrun_max_capture_age_frames, age_frames);
			const std::uint64_t now_ns =
				(std::uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
			const std::uint64_t age_ms = now_ns > last_push_ns ? (now_ns - last_push_ns) / 1000000 : 0;
			a->gap_underrun_last_capture_age_ms.store(age_ms, std::memory_order_relaxed);
			gap_note_max(&a->gap_underrun_max_capture_age_ms, age_ms);
		}
		memset((uint8_t *)d->data + got * sizeof(float) * nch, 0,
		       size_bytes - got * sizeof(float) * nch);
	}

	d->chunk->offset = 0;
	d->chunk->flags = 0;
	d->chunk->size = (uint32_t)size_bytes;
	d->chunk->stride = sizeof(float) * nch;
	b->size = (uint64_t)frames;
	a->gap_render_frames_consumed.fetch_add((std::uint64_t)frames, std::memory_order_relaxed);

	pw_stream_queue_buffer(a->render, b);
}

static void render_state_changed(void *data, enum pw_stream_state previous,
				 enum pw_stream_state state, const char *error)
{
	auto *a = static_cast<FXPW *>(data);
	if (previous == PW_STREAM_STATE_STREAMING && state == PW_STREAM_STATE_PAUSED) {
		a->gap_invalidate_events.fetch_add(1, std::memory_order_relaxed);
		if (a->trace)
			a->trace->note(a->trace->control, "invalidate");
		ring_invalidate(&a->ring);
	}
	if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED)
		render_unavailable(a, error != nullptr ? error : "output stream disconnected");
}

static const struct pw_stream_events render_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = render_state_changed,
	.io_changed = render_io_changed,
	.param_changed = render_param_changed,
	.process = render_process,
};

/* ------------------------------------------------------------------ */
/* registry: find our virtual sink (and optional named output device)  */

static void on_global(void *data, uint32_t id, uint32_t permissions,
		      const char *type, uint32_t version,
		      const struct spa_dict *props)
{
	FXPW *a = (FXPW *)data;

	if (props == nullptr)
		return;
	if (!strcmp(type, PW_TYPE_INTERFACE_Metadata)) {
		const auto *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
		if (name && !strcmp(name, "default") && (permissions & PW_PERM_W) &&
		    version >= PW_VERSION_METADATA)
			a->default_metadata_id = id;
		return;
	}
	if (strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
		return;

	const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
	if (name == NULL)
		return;
	const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);

	if (strcmp(name, a->sink_name) == 0 && media_class && !strcmp(media_class, "Audio/Sink")) {
		const auto *path = spa_dict_lookup(props, PW_KEY_OBJECT_PATH);
		if (path && "saucefx/" + a->lease.tag == path)
			a->owned_node_id = id;
		else if (a->sink_node_id != 0 || (path && strncmp(path, "saucefx/", 8) == 0)) {
			// Another engine still using this name owns its own route.
			a->output_nodes[id] = name;
			return;
		}
		a->sink_node_id = id;
		const auto *serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
		a->sink_serial = serial ? serial : "";
		log_info(a, "virtual sink node %u (%s)", id, name);
		// Clients can play into the sink as soon as Pulse publishes it.
		// Attach after this registry batch instead of waiting up to 100 ms.
		a->wake.signal();
	}

	if (media_class != NULL &&
	    strcmp(media_class, "Audio/Sink") == 0 &&
	    strcmp(name, a->sink_name) != 0) {
		a->output_nodes[id] = name;
		a->wake.signal();
	}
}

static void on_global_remove(void *data, uint32_t id)
{
	FXPW *a = (FXPW *)data;

	if (a->owned_node_id && id == a->owned_node_id) {
		a->owned_node_id = 0;
		a->lease.may_exist = false;
	}
	if (id == a->default_metadata_id)
		a->default_metadata_id = 0;
	if (a->output_nodes.erase(id)) {
		// The server can reuse this number before the next worker update.
		if (id == a->render_node_id)
			a->render_node_id = 0;
		a->wake.signal();
	}
	if (a->stop_requested)
		return;

	/* If our virtual sink dies out from under us (killed module, daemon
	 * restart), rebuild the session: silently riding the default-node
	 * capture would turn into a self-feedback loop through the ALSA
	 * monitor. Alongside the sink, unload our own module first so the
	 * respawn cannot stack a second one. */
	if (a->sink_node_id != 0 && id == a->sink_node_id &&
	    a->state.load(std::memory_order_acquire) != FXPW_STATE_ERROR &&
	    a->state.load(std::memory_order_acquire) != FXPW_STATE_RECONNECT) {
		a->sink_node_id = 0;
		bridge_failure(a, "virtual sink disappeared");
		return;
	}
}

/* A PipeWire (not just pipewire-pulse) restart can kill the core without
 * any global_remove arriving; the core error is the only witness then. */
static void core_error(void *data, uint32_t id, int, int result, const char *message)
{
	// Stream-local failures (e.g. an unplugged target) already reach the
	// corresponding state_changed listener. Keep the virtual sink alive.
	log_info(static_cast<FXPW *>(data), "PipeWire error on object %u (%d): %s",
		id, result, message ? message : "unknown error");
	if (result != -EPIPE && result != -ECONNRESET &&
	    (id != PW_ID_CORE || result == -ENOENT))
		return;
	bridge_failure(static_cast<FXPW *>(data),
		       message != nullptr ? message : "audio server error");
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = core_error,
};

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_global,
	.global_remove = on_global_remove,
};

/* ------------------------------------------------------------------ */
/* Virtual sink lifecycle through the monitored Pulse connection. */

/* Field 22 of /proc/<pid>/stat. Unlike the PID, it survives PID reuse,
 * including Flatpak's PID namespace where every launch becomes PID 2. */
static unsigned long long process_start_time(long pid)
{
	if (pid <= 0)
		return 0;
	char path[64];
	char buf[1024];
	snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
	FILE *f = fopen(path, "r");
	if (f == NULL)
		return 0;
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	char *r = strrchr(buf, ')');
	if (r == NULL)
		return 0;
	r++;
	while (*r == ' ')
		r++;
	if (*r == '\0')
		return 0;
	r++; /* skip state; fields 4..22 follow */
	unsigned long long value = 0;
	for (int i = 0; i < 19; ++i) {
		while (*r == ' ')
			r++;
		char *end = NULL;
		value = strtoull(r, &end, 10);
		if (end == r)
			return 0;
		r = end;
	}
	return value;
}

static bool process_alive(long pid, unsigned long long start_time)
{
	if (pid <= 0)
		return false;
	if (kill((pid_t)pid, 0) != 0 && errno != EPERM)
		return false;              /* ESRCH: gone */

	/* kill() also succeeds for unreaped zombies; /proc/<pid>/stat says
	 * state 'Z' for those. */
	char path[64];
	char buf[256];
	snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
	FILE *f = fopen(path, "r");
	if (f == NULL)
		return false;
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	const char *r = strrchr(buf, ')');
	if (r == NULL)
		return true;
	r++;
	while (*r == ' ')
		r++;
	if (*r == 'Z')
		return false;
	if (start_time != 0) {
		unsigned long long current = process_start_time(pid);
		return current != 0 && current == start_time;
	}
	return true;
}

/* A PID inside a Flatpak belongs to that sandbox. Two live instances can
 * have identical PIDs, and even start within one clock tick. The runtime
 * directory is shared with native launches. A locked, unique file there
 * lives as long as its engine, including across Pulse reconnects. */
static void init_sink_lease(FXPW *a)
{
	auto &lease = a->lease;
	lease.tag = "fxpw-" + std::to_string(getpid()) + "-" +
		std::to_string(process_start_time(getpid()));
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (!runtime || *runtime != '/')
		return;
	lease.directory = std::string(runtime) + "/app/io.github.sauucee.SauceFX/";
	std::error_code ec;
	std::filesystem::create_directories(lease.directory, ec);
	if (ec)
		return;
	std::string path = lease.directory + lease.tag + "-XXXXXX";
	int fd = mkostemp(path.data(), O_CLOEXEC);
	if (fd == -1)
		return;
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		unlink(path.c_str());
		close(fd);
		return;
	}
	lease.tag = path.substr(lease.directory.size());
	lease.fd = fd;
}

/* Recognize only the argument layout written by this bridge. A match on
 * the sink name or a tag substring alone is not evidence of ownership. */
static bool sink_tag(const std::string &arguments, const std::string &sink,
		     std::string &tag)
{
	const std::string prefix = "sink_name=" + sink + " sink_properties=";
	const auto current = prefix + "'device.description=SauceFX object.path=saucefx/";
	const auto legacy = prefix + "device.description=SauceFX (";
	if (arguments.compare(0, current.size(), current) == 0 && arguments.back() == '\'')
		tag = arguments.substr(current.size(), arguments.size() - current.size() - 1);
	else if (arguments.compare(0, legacy.size(), legacy) == 0 && arguments.back() == ')')
		tag = arguments.substr(legacy.size(), arguments.size() - legacy.size() - 1);
	else
		return false;
	return tag.compare(0, 5, "fxpw-") == 0;
}

/* Older modules used only PID and start time. New tags additionally
 * require positive evidence of an abandoned lease. A missing lease may
 * simply mean the other process has a different runtime directory. */
static bool abandoned_sink(const SinkLease &ours, const std::string &tag,
			   SinkLease &abandoned)
{
	const char *pid_text = tag.c_str() + 5;
	char *end = nullptr;
	long pid = strtol(pid_text, &end, 10);
	if (pid <= 0 || pid > INT_MAX || end == pid_text || *end != '-')
		return false;
	const char *start_text = end + 1;
	unsigned long long start = strtoull(start_text, &end, 10);
	if (end == start_text || !start)
		return false;
	if (!*end)
		return !process_alive(pid, start);
	if (*end != '-' || strlen(end + 1) != 6 || ours.directory.empty() ||
	    tag.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
		return false;
	std::string path = ours.directory + tag;
	int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return false;
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		close(fd);
		return false;
	}
	abandoned.fd = fd;
	abandoned.directory = ours.directory;
	abandoned.tag = tag;
	abandoned.may_exist = true;
	return true;
}

enum class SinkResult { Ok, Unavailable, NameConflict };

static SinkResult remove_sinks(FXPW *a, bool reap_stale,
			       saucefx::StartupCancellation *cancel = nullptr)
{
	std::vector<saucefx::SinkModule> modules;
	if (!a->outputs->listNullSinks(modules, cancel))
		return SinkResult::Unavailable;
	bool recognized = false;
	for (const auto &module : modules) {
		std::string tag;
		if (!sink_tag(module.arguments, a->sink_name, tag)) {
			// A user's own null sink with the exact name must not be
			// replaced or mistaken for our capture target.
			if (reap_stale && (" " + module.arguments + " ").find(
				" sink_name=" + std::string(a->sink_name) + " ") != std::string::npos) {
				return SinkResult::NameConflict;
			}
			continue;
		}
		recognized = true;
		SinkLease abandoned;
		if (tag != a->lease.tag && (!reap_stale || !abandoned_sink(a->lease, tag, abandoned)))
			continue;
		if (!a->outputs->unloadNullSink(module, cancel))
			return SinkResult::Unavailable;
		abandoned.may_exist = false;
		log_info(a, "unloaded virtual sink module %u (%s)", module.index, tag.c_str());
	}
	a->lease.may_exist = false;
	// A hardware device or another kind of module can also own this name.
	if (reap_stale && !recognized && a->outputs->snapshot()->virtualSinkPresent)
		return SinkResult::NameConflict;
	return SinkResult::Ok;
}

static SinkResult spawn_null_sink(FXPW *a, saucefx::StartupCancellation *cancel = nullptr)
{
	auto result = remove_sinks(a, true, cancel);
	if (result != SinkResult::Ok)
		return result;
	if (cancel && cancel->requested())
		return SinkResult::Unavailable;
	const auto args = "sink_name=" + std::string(a->sink_name) +
		" sink_properties='device.description=SauceFX object.path=saucefx/" + a->lease.tag + "'";
	// A timeout cannot tell us whether the server installed the module.
	a->lease.may_exist = true;
	if (!a->outputs->loadNullSink(args, cancel)) {
		// A reply can be lost after creation. A fresh successful listing
		// resolves ownership, otherwise keep the lease for recovery. Bound
		// this final cleanup even if Quit arrived during the load itself.
		if (cancel)
			a->outputs->beginShutdown();
		remove_sinks(a, false);
		return SinkResult::Unavailable;
	}
	log_info(a, "created virtual sink '%s' tagged '%s'", a->sink_name, a->lease.tag.c_str());
	return SinkResult::Ok;
}

/* ------------------------------------------------------------------ */
/* state machine (runs on the pw loop via timer)                       */

static const spa_pod *stream_format(spa_pod_builder &builder, uint32_t rate = 0)
{
	struct spa_audio_info_raw info{};
	info.format = SPA_AUDIO_FORMAT_F32;
	info.channels = 2;
	info.rate = rate;
	info.position[0] = SPA_AUDIO_CHANNEL_FL;
	info.position[1] = SPA_AUDIO_CHANNEL_FR;
	return spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
}

static void disconnect_render(FXPW *a)
{
	a->has_render.store(false, std::memory_order_release);
	if (a->render != nullptr) {
		spa_hook_remove(&a->render_listener);
		pw_stream_set_active(a->render, false);
		pw_stream_destroy(a->render);
		a->render = nullptr;
	}
	// There is no render consumer until we connect the next stream. Make
	// room now for its first capture, even if the old output stalled with
	// a full ring. The new connection still marks any in-flight old block.
	if (!a->ring.consuming.test_and_set(std::memory_order_acquire)) {
		const size_t dropped = ring_flush(&a->ring);
		a->ring.consuming.clear(std::memory_order_release);
		if (dropped) {
			gap_note_discard(&a->gap_ring_flush_events, &a->gap_ring_flush_frames, dropped);
			if (a->trace)
				a->trace->note(a->trace->control, "flush", dropped);
			a->frames_dropped += (long long)dropped;
		}
	}
	a->render_rate_match.store(nullptr, std::memory_order_release);
	a->render_position.store(nullptr, std::memory_order_release);
	a->render_rate.store(0, std::memory_order_relaxed);
	a->render_node_id = 0;
}

static bool connect_render(FXPW *a, const std::string &name, uint32_t id)
{
	disconnect_render(a);
	a->render_failed = false;
	/* The default is often our own virtual sink. Neither WirePlumber's
	 * default changes nor unplugging a headset may send DSP output there. */
	auto *props = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Playback",
		PW_KEY_NODE_NAME, "saucefx.render",
		PW_KEY_NODE_LATENCY, STREAM_LATENCY,
		"node.passive", "true",
		"node.group", a->lease.tag.c_str(),
		"node.link-group", a->lease.tag.c_str(),
		PW_KEY_TARGET_OBJECT, name.c_str(),
		"node.dont-move", "true",
		"node.dont-fallback", "true",
		NULL);
	a->render = props ? pw_stream_new(a->core, "SauceFX - render", props) : nullptr;
	if (a->render == nullptr) {
		log_info(a, "cannot create output stream for %s", name.c_str());
		return false;
	}
	spa_zero(a->render_listener);
	pw_stream_add_listener(a->render, &a->render_listener, &render_events, a);
	uint8_t pod[1024];
	spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const spa_pod *params[] = {stream_format(builder, a->rate.load(std::memory_order_acquire))};
	a->gap_invalidate_events.fetch_add(1, std::memory_order_relaxed);
	if (a->trace)
		a->trace->note(a->trace->control, "invalidate");
	ring_invalidate(&a->ring);
	if (pw_stream_connect(a->render, PW_DIRECTION_OUTPUT, id,
		static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
			PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
		params, 1) < 0 || a->render_failed) {
		disconnect_render(a);
		log_info(a, "cannot connect output stream to %s", name.c_str());
		return false;
	}
	a->has_render.store(true, std::memory_order_release);
	log_info(a, "render target: %s (node %u)", name.c_str(), id);
	return true;
}

static void update_default(FXPW *a, const saucefx::OutputSnapshot &snapshot,
			   const saucefx::OutputDevice *target, std::chrono::steady_clock::time_point now)
{
	if (!snapshot.connected || snapshot.pendingDefaults)
		return;
	const bool routed = a->output_state.routed;
	if (!routed && (!a->restore_pending || !target))
		return;
	// Processed audio follows a headset change. Direct restores the physical
	// output once, then leaves newer system choices alone. Back off writes
	// only, since the server can confirm a switch during a previous retry.
	const char *wanted = routed ? a->sink_name : target->name.c_str();
	if (snapshot.defaultSink == wanted) {
		a->restore_pending = false;
	} else if (now >= a->route_retry_at) {
		a->outputs->requestDefault(wanted, true);
		a->route_retry_at = now + std::chrono::seconds(1);
	}
}

static void update_output(FXPW *a)
{
	// A missed lock, incomplete snapshot or rejected operation might not
	// generate another event. Keep the short retry until all are resolved.
	a->output_stable = false;
	if (a->capture == nullptr || a->rate.load(std::memory_order_acquire) == 0)
		return;
	// Do not hold up the graph while the GUI publishes a new preference.
	std::unique_lock<std::mutex> lock(a->output_mutex, std::try_to_lock);
	if (!lock.owns_lock())
		return;
	auto snapshot = a->outputs->snapshot();
	auto &state = a->output_state;
	// The event loop can wake well after its last timer tick. Base all
	// route retries on real elapsed time, including the first call back.
	const auto now = std::chrono::steady_clock::now();
	std::string port;
	const auto *target = saucefx::chooseOutput(*snapshot, state.preferred_name,
						  state.preferred_port);
	uint32_t id = 0;
	if (target != nullptr)
		for (const auto &node : a->output_nodes)
			if (node.second == target->name) {
				id = node.first;
				break;
			}
	if (id == 0) {
		if (a->render != nullptr)
			log_info(a, "waiting for an available audio output");
		disconnect_render(a);
		state.active_name[0] = state.active_port[0] = '\0';
	} else {
		// Retry limits belong to the failing device. Do not leave the
		// fallback muted for a second after a quick plug and unplug.
		if (id != a->render_node_id || (a->render_failed && now >= a->render_retry_at)) {
			a->render_failed = !connect_render(a, target->name, id);
			a->render_node_id = id;
			a->render_retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		}
		if (a->has_render) {
			snprintf(state.active_name, sizeof(state.active_name), "%s", target->name.c_str());
			snprintf(state.active_port, sizeof(state.active_port), "%s", target->activePort.c_str());
		} else {
			state.active_name[0] = state.active_port[0] = '\0';
		}
		/* A remembered jack can return on the same ALSA sink, or after
		 * a Bluetooth profile switch recreates its sink. */
		if ((state.routed || a->port_pending) && target->name == state.preferred_name &&
		    target->hasAvailablePort(state.preferred_port)) {
			if (target->activePort == state.preferred_port)
				a->port_pending = false;
			else
				port = state.preferred_port;
		} else if (state.routed && !target->ports.empty() && !target->available(target->activePort)) {
			const saucefx::OutputPort *best = nullptr;
			for (const auto &p : target->ports)
				if (p.available && (best == nullptr || p.priority > best->priority))
					best = &p;
			if (best != nullptr)
				port = best->name;
		}
		if (!port.empty() && port != target->activePort && now >= a->port_retry_at) {
			a->outputs->requestPort(target->name, port);
			a->port_retry_at = now + std::chrono::seconds(1);
		}
	}
	update_default(a, *snapshot, target, now);
	a->output_stable = a->has_render && snapshot->connected && !snapshot->pendingDefaults &&
		port.empty() && !a->restore_pending && (!state.routed || snapshot->defaultSink == a->sink_name);
}

static void sync_capture_hold(FXPW *a)
{
	if (!a->capture)
		return;
	const bool hold = !a->settled.load(std::memory_order_acquire);
	if (hold != a->holding_capture) {
		// Releasing the latency request also asks PipeWire to recalculate
		// scheduling. Changing always-process alone can leave the graph
		// running indefinitely until an unrelated link changes.
		const spa_dict_item items[] = {
			{PW_KEY_NODE_ALWAYS_PROCESS, hold ? "true" : "false"},
			{PW_KEY_NODE_LATENCY, hold ? STREAM_LATENCY : "1024/48000"},
		};
		const spa_dict props = SPA_DICT_INIT(items, 2);
		if (pw_stream_update_properties(a->capture, &props) >= 0)
			a->holding_capture = hold;
	}
}

static void connect_streams(FXPW *a)
{
	a->state.store(FXPW_STATE_CONNECT, std::memory_order_release);
	uint8_t pod[1024];
	spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const spa_pod *params[] = {stream_format(builder)};

	/* Capture: pinned to the SauceFX sink's monitor. "node.dont-move"
	 * keeps WirePlumber's default metadata ("target.node = -1" = follow
	 * the default) from overriding our target - without it WP drops the
	 * pin and the capture rides whatever the current default is. A live
	 * sibling may have the same name, so use this node's unique serial. */
	// Link the two halves of this instance to the same driver. Both links
	// stay connected while idle, so the next player wakes them without a
	// reconnection. Hold capture initially for format negotiation, preset
	// setup and the normal silence guards, even with no player connected.
	a->holding_capture = true;
	a->settled.store(false, std::memory_order_release);
	struct pw_properties *pc = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_NODE_NAME, "saucefx.capture",
		PW_KEY_NODE_LATENCY, STREAM_LATENCY,
		"node.passive", "true",
		"node.group", a->lease.tag.c_str(),
		"node.link-group", a->lease.tag.c_str(),
		PW_KEY_NODE_ALWAYS_PROCESS, "true",
		PW_KEY_STREAM_CAPTURE_SINK, "true",
		PW_KEY_TARGET_OBJECT, a->sink_serial.empty() ? a->sink_name : a->sink_serial.c_str(),
		"node.dont-move", "true",
		"node.dont-fallback", "true",
		NULL);
	a->capture = pw_stream_new(a->core, "SauceFX - capture", pc);

	if (a->capture == NULL) {
		/* Fatal at startup; during a reconnect the server may still be
		 * coming up, so let the supervisor retry with backoff. */
		bridge_failure(a, "pw_stream_new failed");
		return;
	}

	spa_zero(a->capture_listener);
	pw_stream_add_listener(a->capture, &a->capture_listener, &capture_events, a);

	if (pw_stream_connect(a->capture, PW_DIRECTION_INPUT, a->sink_node_id,
			      (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT |
						     PW_STREAM_FLAG_MAP_BUFFERS |
						     PW_STREAM_FLAG_RT_PROCESS),
			      params, 1) < 0) {
		bridge_failure(a, "capture pw_stream_connect failed");
		return;
	}

	a->state.store(FXPW_STATE_PREFILL, std::memory_order_release);
	a->clock_ms.store(0.0, std::memory_order_relaxed);
	log_info(a, "capture connected; waiting for format negotiation...");
}

static void stream_changed(void *data, int fd, uint32_t)
{
	eventfd_t events;
	if (eventfd_read(fd, &events) < 0)
		return;
	auto *a = static_cast<FXPW *>(data);
	if (a->stop_requested || a->failed || a->reconnect_requested)
		return;
	if (a->state == FXPW_STATE_WAIT && a->sink_node_id)
		return connect_streams(a);
	sync_capture_hold(a);
	update_output(a);
}

static void drain_level(FXPW *a)
{
	if (a->level_pending.load(std::memory_order_acquire)) {
		log_info(a, "cap rms=%.5f chunk=%ld ring=%zu", a->level_rms,
			 a->level_frames, a->level_ring);
		a->level_pending.store(false, std::memory_order_release);
	}
}
static void timer_tick(FXPW *a, uint64_t expirations)
{
	drain_level(a);
	if (a->stop_requested || a->failed || a->reconnect_requested)
		return;
	const double now = a->clock_ms.load(std::memory_order_relaxed) +
			   100.0 * (expirations > 0 ? (double)expirations : 1.0);
	a->clock_ms.store(now, std::memory_order_relaxed);

	switch (a->state.load(std::memory_order_acquire)) {
	case FXPW_STATE_WAIT:
		if (a->sink_node_id != 0) {
			connect_streams(a);
		} else if (now > 5000.0) {
			/* Fatal before the pipeline ever ran; during a reconnect the
			 * respawned node can lose the race with a still-starting
			 * audio server, so that case retries with backoff instead. */
			bridge_failure(a, "virtual sink node never appeared");
		}
		break;

	case FXPW_STATE_PREFILL: {
		// A timeout is not a usable stream. A session manager may be
		// absent, or the monitor may disappear while negotiating.
		const auto stream_state = a->capture ? pw_stream_get_state(a->capture, nullptr)
			: PW_STREAM_STATE_UNCONNECTED;
		if (a->rate.load(std::memory_order_acquire) == 0 ||
		    (stream_state != PW_STREAM_STATE_PAUSED && stream_state != PW_STREAM_STATE_STREAMING)) {
			if (now > 5000.0)
				bridge_failure(a, "capture did not negotiate an audio format");
			break;
		}
		{
			a->state.store(FXPW_STATE_RUN, std::memory_order_release);
			a->stats_ms = now;
			a->reconnect_backoff_ms = 500;
			a->connected.store(true, std::memory_order_release);
			{
				std::lock_guard<std::mutex> lk(a->mtx);
				if (a->stop_requested || a->failed)
					return;
				a->ready = true;
			}
			a->cv.notify_all();
			log_info(a, "started (no audio prefill)");
			log_info(a,
				 "ready. Play audio into sink '%s' to hear it "
				 "DSP-processed.", a->sink_name);
		}
		break;
	}

	case FXPW_STATE_RUN:
		// A transient property-update failure might not generate another
		// transition, especially when the graph has just gone to sleep.
		sync_capture_hold(a);
		if (now - a->stats_ms >= 5000.0) {
			a->stats_ms = now;
			const int cur_rate = a->rate.load(std::memory_order_acquire);
			log_info(a, "processed %.1f s of audio (dropped %lld, "
				 "underruns %lld, ring %zu fr)",
				 a->frames_captured /
				 (double)(cur_rate > 0 ? cur_rate : 48000),
				 a->frames_dropped.load(), a->underruns.load(),
				 ring_avail(&a->ring));
		}
		break;
	}
	if (a->state.load(std::memory_order_acquire) != FXPW_STATE_ERROR)
		update_output(a);
}

/* ------------------------------------------------------------------ */
/* worker thread: owns every pw object end to end                      */

/* Removing a node makes WirePlumber choose a temporary output, but leaves
 * the missing node configured as the default for the next launch. When
 * Pulse is unavailable, restore the same physical choice on the graph. */
static constexpr auto configured_sink_key = "default.configured.audio.sink";

static void set_native_default(pw_metadata *metadata, const std::string &name)
{
	if (name.empty()) {
		pw_metadata_set_property(metadata, PW_ID_CORE, configured_sink_key, nullptr, nullptr);
		return;
	}
	std::string quoted(6 * name.size() + 3, '\0');
	quoted.resize(spa_json_encode_string(quoted.data(), quoted.size(), name.c_str()));
	const std::string value = "{\"name\":" + quoted + "}";
	pw_metadata_set_property(metadata, PW_ID_CORE, configured_sink_key, "Spa:String:JSON", value.c_str());
}

/* Pulse can disappear while the native graph remains live. Release our
 * configured default before tearing down that graph, including on a
 * reconnect. A live engine reasserts its route once Pulse returns. */
static void release_native_default(FXPW *a, const saucefx::OutputDevice *target = nullptr)
{
	const auto metadata_id = a->default_metadata_id;
	if (!metadata_id || !a->ready)
		return;
	auto snapshot = a->outputs->snapshot();
	std::string preferred;
	if (target) {
		preferred = target->name;
	} else {
		std::lock_guard<std::mutex> lock(a->output_mutex);
		if (!a->output_state.routed && !a->restore_pending && !snapshot->pendingDefaults)
			return;
		preferred = a->make_default ? a->previous_default : a->output_state.preferred_name;
	}
	auto *metadata = static_cast<pw_metadata *>(pw_registry_bind(a->registry,
		metadata_id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, 0));
	if (!metadata)
		return;
	// Inspect the current configured name before writing. A stale Pulse
	// snapshot cannot establish whether the user has since changed it.
	struct ConfiguredSink {
		const char *expected;
		bool seen = false;
		bool matches = false;
	} configured{a->sink_name};
	static const pw_metadata_events events = {
		PW_VERSION_METADATA_EVENTS,
		.property = [](void *data, uint32_t subject, const char *key, const char *, const char *value) {
			if (subject != PW_ID_CORE || (key && strcmp(key, configured_sink_key)))
				return 0;
			auto &sink = *static_cast<ConfiguredSink *>(data);
			sink.seen = true;
			sink.matches = false;
			if (!key || !value)
				return 0;
			spa_json json, object;
			spa_json_init(&json, value, strlen(value));
			char field[32], name[512];
			if (spa_json_enter_object(&json, &object) > 0 &&
			    spa_json_get_string(&object, field, sizeof(field)) > 0 && !strcmp(field, "name") &&
			    spa_json_get_string(&object, name, sizeof(name)) > 0)
				sink.matches = !strcmp(name, sink.expected);
			return 0;
		},
	};
	spa_hook listener{};
	if (pw_metadata_add_listener(metadata, &listener, &events, &configured) >= 0) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
		bool sent = false;
		while (a->default_metadata_id == metadata_id && std::chrono::steady_clock::now() < deadline) {
			const int rc = pw_loop_iterate(a->loop, 25);
			if (rc < 0 && rc != -EINTR)
				break;
			if (!configured.seen)
				continue;
			if (!configured.matches || a->default_metadata_id != metadata_id)
				break;
			if (sent)
				continue;
			auto present = [&](const std::string &name) {
				for (const auto &node : a->output_nodes)
					if (node.second == name)
						return true;
				return false;
			};
			if (present(a->sink_name))
				break;
			if (!present(preferred) || saucefx::isFallbackSink(preferred))
				preferred = snapshot->automaticSink;
			set_native_default(metadata, present(preferred) ? preferred : "");
			sent = true;
		}
		spa_hook_remove(&listener);
	}
	pw_proxy_destroy(reinterpret_cast<pw_proxy *>(metadata));
}

/* The Pulse compatibility server and native graph can stall independently.
 * Give normal restore/unload a shared deadline. If Pulse is unresponsive,
 * remove only the PipeWire node carrying this launch's exact lease; a name
 * or an old Pulse module index alone does not establish ownership. */
static void stop_sink(FXPW *a)
{
	auto snapshot = a->outputs->snapshot();
	if (snapshot->pendingDefaults || a->output_state.routed || a->restore_pending) {
		// --out only selects the CLI's render target. Unlike an explicit
		// change in the app it must not replace the user's default on exit.
		const auto *restore = a->make_default ? saucefx::chooseOutput(*snapshot, a->previous_default) :
			saucefx::chooseOutput(*snapshot, a->output_state.preferred_name,
				a->output_state.preferred_port);
		// A stale Pulse client can report a physical default while WirePlumber
		// still has our sink configured. Check the native choice in that case.
		const bool usePulse = snapshot->pendingDefaults || snapshot->defaultSink == a->sink_name ||
			saucefx::isFallbackSink(snapshot->defaultSink);
		const bool restored = usePulse && restore && a->outputs->restoreDefault(restore->name);
		if (!restored && a->owned_node_id && !a->reconnect_requested)
			release_native_default(a, restore);
	}
	if (!a->lease.may_exist || remove_sinks(a, false) == SinkResult::Ok)
		return;
	/* The sink node is owned by the Pulse module that created it. Destroying
	 * the global behind the module's back leaves the module holding a freed
	 * node, and PipeWire aborts the whole daemon when the module later tears
	 * it down -- which takes down every other app's audio, not just ours.
	 * Leave the lease in place instead; the next launch reaps it. */
	log_info(a, "could not unload the virtual sink; it will be checked at next launch");
}

static void session_teardown(FXPW *a)
{
	disconnect_render(a);
	if (a->capture) {
		spa_hook_remove(&a->capture_listener);
		pw_stream_set_active(a->capture, false);
		pw_stream_destroy(a->capture);
		a->capture = NULL;
	}
	drain_level(a);
	if (a->registry) {
		spa_hook_remove(&a->registry_listener);
		pw_proxy_destroy((struct pw_proxy *)a->registry);
		a->registry = NULL;
	}
	if (a->core) {
		if (a->core_listener_added) {
			spa_hook_remove(&a->core_listener);
			a->core_listener_added = false;
		}
		pw_core_disconnect(a->core);
		a->core = NULL;
	}
	if (a->ctx) {
		pw_context_destroy(a->ctx);
		a->ctx = NULL;
	}
	if (a->loop) {
		if (a->stream_event) {
			pw_loop_destroy_source(a->loop, a->stream_event);
			a->stream_event = nullptr;
		}
		pw_loop_destroy(a->loop);
		a->loop = NULL;
	}
	/* Per-session graph state; preferences, DSP and power stay intact. */
	a->sink_node_id = 0;
	a->owned_node_id = 0;
	a->default_metadata_id = 0;
	a->render_node_id = 0;
	a->render_failed = false;
	a->output_nodes.clear();
	a->rate.store(0, std::memory_order_release);
	a->ch.store(0, std::memory_order_release);
	a->has_render.store(false, std::memory_order_release);
	a->render_rate_match.store(nullptr, std::memory_order_release);
	a->render_position.store(nullptr, std::memory_order_release);
	a->output_stable = false;
	a->route_retry_at = {};
	a->port_retry_at = {};
	a->render_retry_at = {};
	/* retry_ms is an absolute deadline on clock_ms, which restarts from 0
	 * below; a stale value from the previous session would delay a
	 * still-pending preset push (and the powerOn inside that branch) for
	 * many seconds after a reconnect. Bump session_seq instead of
	 * touching the request: it may be owned by the audio thread or
	 * freed by the GUI thread, neither of which this thread coordinates
	 * with here. dsp_setup() treats a mismatched session as due now. */
	a->session_seq.fetch_add(1, std::memory_order_acq_rel);
	if (a->dsp)
		a->dsp->resetAudioHistory();
	a->spectrum_frames = 0;
	saucefx_gate_reset(&a->gate);
	a->clock_ms.store(0.0, std::memory_order_relaxed);
	a->connected.store(false, std::memory_order_release);
}

static std::chrono::milliseconds worker_interval(const FXPW *a, std::chrono::steady_clock::time_point tick)
{
	using namespace std::chrono;
	if (a->holding_capture || !a->settled || a->state != FXPW_STATE_RUN)
		return 100ms;
	// The quiet desktop host has no periodic statistics to print. Stream
	// activity, device changes, new preferences and Quit all signal wake.
	if (a->output_stable)
		return a->quiet ? 60s : 1s;
	// An unrelated event can advance tick just short of a retry. Don't
	// start another full second then. A shorter wait than one clock tick
	// would spin without running timer_tick() to service the deadline.
	milliseconds interval = 1s;
	for (auto retry : {a->route_retry_at, a->port_retry_at, a->render_retry_at})
		if (retry > tick)
			interval = std::min(interval, ceil<milliseconds>(retry - tick));
	return std::max(100ms, interval);
}

static void worker_iteration(FXPW *a, std::chrono::steady_clock::time_point &tick)
{
	using namespace std::chrono;
	const auto next = tick + worker_interval(a, tick);
	const auto timeout = ceil<milliseconds>(next - steady_clock::now()).count();
	int rc = pw_loop_iterate(a->loop, timeout > 0 ? (int)timeout : 0);
	if (rc < 0 && rc != -EINTR)
		return bridge_failure(a, "PipeWire event loop failed");
	const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - tick).count() / 100;
	if (elapsed > 0) {
		tick += milliseconds(elapsed * 100);
		timer_tick(a, elapsed);
	}
}

/* Only the worker ever touches the PipeWire loop. An early Quit used to
 * race publication of a main loop, leaving join() stuck if the quit was
 * issued before run(). Polling the sticky flags around a bounded iterate
 * also covers the gap between the final check and entering the loop. */
static void run_session(FXPW *a)
{
	a->loop = pw_loop_new(NULL);
	if (!a->loop)
		return bridge_failure(a, "cannot create PipeWire loop");
	a->ctx = pw_context_new(a->loop, NULL, 0);
	if (!a->ctx)
		return bridge_failure(a, "pw_context_new failed");
	a->core = pw_context_connect(a->ctx, NULL, 0);
	if (!a->core)
		return bridge_failure(a, "cannot connect to PipeWire core");
	a->registry = pw_core_get_registry(a->core, PW_VERSION_REGISTRY, 0);
	if (!a->registry)
		return bridge_failure(a, "cannot access PipeWire registry");
	spa_zero(a->registry_listener);
	pw_registry_add_listener(a->registry, &a->registry_listener, &registry_events, a);
	spa_zero(a->core_listener);
	pw_core_add_listener(a->core, &a->core_listener, &core_events, a);
	a->core_listener_added = true;

	a->stream_event = pw_loop_add_io(a->loop, a->wake.fd, SPA_IO_IN, false, stream_changed, a);
	if (!a->stream_event)
		return bridge_failure(a, "cannot schedule PipeWire stream changes");

	log_info(a, "waiting for the '%s' node...", a->sink_name);
	pw_loop_enter(a->loop);
	auto tick = std::chrono::steady_clock::now();
	while (!a->stop_requested && !a->failed && !a->reconnect_requested)
		worker_iteration(a, tick);
	if (!a->lease.may_exist)
		release_native_default(a);
	if (a->stop_requested) {
		a->sink_stop_attempted = true;
		stop_sink(a);
	}
	pw_loop_leave(a->loop);
}

static void bridge_thread_main(FXPW *a)
{
	pthread_setname_np(pthread_self(), "saucefx-worker");
	pw_init(NULL, NULL);
	a->reconnect_backoff_ms = 500;

	while (!a->stop_requested && !a->failed) {
		a->reconnect_requested.store(false, std::memory_order_release);
		a->state.store(FXPW_STATE_WAIT, std::memory_order_release);
		run_session(a);

		if (!a->failed && !a->ready)
			set_error(a, "pipeline stopped before running");

		session_teardown(a);

		if (a->failed ||
		    a->stop_requested.load(std::memory_order_acquire) ||
		    !a->reconnect_requested.load(std::memory_order_acquire))
			break;

		/* Reconnect: wait out the backoff, then make sure exactly one
		 * sink of ours exists before the next session looks for it. */
		for (;;) {
			if (!wait_unless_stopped(a, a->reconnect_backoff_ms))
				break;
			// Pulse can recreate the sink while capture still fails. Only
			// a negotiated stream entering RUN resets the retry delay.
			if (a->reconnect_backoff_ms < 4000)
				a->reconnect_backoff_ms *= 2;
			if (spawn_null_sink(a) == SinkResult::Ok)
				break;
			log_info(a, "virtual sink respawn failed; retrying");
		}
		if (a->stop_requested.load(std::memory_order_acquire))
			break;
	}

	pw_deinit();
}

/* Keep sink names unambiguous in Pulse module arguments. */
static bool sink_name_is_safe(const char *s, size_t cap)
{
	size_t len = strlen(s);

	if (len == 0 || len >= cap)
		return false;
	for (size_t i = 0; i < len; i++) {
		char c = s[i];
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')
			continue;
		return false;
	}
	return true;
}

FXPW *saucefx::start_with_trace(const char *sink_name, const wchar_t *preset_path,
			     const char *out_name, int make_default,
			     int bypass, int stats, int quiet,
			     char *err, size_t errsz,
			     fxpw_cancel_fn cancel, void *ctx, saucefx::GapTrace *trace)
{
	FXPW *a;
	saucefx::StartupCancellation startup{cancel, ctx};
	if (startup.requested()) {
		if (err && errsz > 0)
			snprintf(err, errsz, "startup cancelled");
		return nullptr;
	}

	/* Value-initialize the C fields and construct the C++ synchronization,
	 * strings and device monitor normally. calloc cannot construct them. */
	a = new (std::nothrow) FXPW{};
	if (a == NULL) {
		if (err) snprintf(err, errsz, "out of memory");
		return NULL;
	}
	if (a->wake.fd < 0) {
		if (err && errsz) snprintf(err, errsz, "cannot create audio worker notification");
		delete a;
		return nullptr;
	}
	if (sink_name != NULL && !sink_name_is_safe(sink_name, sizeof(a->sink_name))) {
		if (err && errsz > 0)
			snprintf(err, errsz,
				 "invalid sink name: use 1-%zu characters "
				 "from A-Z, a-z, 0-9, '_', '.' or '-'",
				 sizeof(a->sink_name) - 1);
		delete a;
		return NULL;
	}
	ring_init(&a->ring);
	snprintf(a->sink_name, sizeof(a->sink_name), "%s",
		 sink_name != NULL ? sink_name : "SauceFX");
	if (out_name != NULL)
		snprintf(a->output_state.preferred_name, sizeof(a->output_state.preferred_name), "%s", out_name);
	a->bypass = bypass != 0;
	a->stats = stats != 0;
	a->trace = trace;
	a->quiet = quiet != 0;
	a->power_on.store(true, std::memory_order_relaxed);
	a->power_dirty.store(false, std::memory_order_relaxed);
	a->state.store(FXPW_STATE_WAIT, std::memory_order_release);
	a->make_default = make_default != 0;
	a->dsp = new DfxDsp;
	a->outputs = std::make_unique<saucefx::OutputMonitor>(a->sink_name, [a] {
		a->outputs_changed.store(true, std::memory_order_release);
		a->wake.signal();
	});
	std::string outputError;
	if (!a->outputs->start(outputError, &startup)) {
		if (err && errsz > 0)
			snprintf(err, errsz, "%s", outputError.c_str());
		delete a->dsp;
		delete a;
		return nullptr;
	}
	if (a->make_default)
		a->previous_default = a->outputs->snapshot()->defaultSink;

	init_sink_lease(a);
	const auto sink = spawn_null_sink(a, &startup);
	if (sink != SinkResult::Ok) {
		if (err && errsz > 0) {
			if (startup.requested())
				snprintf(err, errsz, "startup cancelled");
			else if (sink == SinkResult::NameConflict)
				snprintf(err, errsz, "audio output '%s' is already in use", a->sink_name);
			else
				snprintf(err, errsz, "failed to create virtual sink (is pipewire-pulse running?)");
		}
		delete a->dsp;
		delete a;
		return NULL;
	}

	/* Parse the startup preset here, on the caller thread, so the audio
	 * worker's first dsp_setup() only installs the processed snapshot
	 * and never opens the .fac file from the audio callback. The worker
	 * does not exist yet, so no lock is needed. A failed prefetch is
	 * logged once and NOT queued: the audio path cannot retry file I/O,
	 * and recovery is a caller reload (fxpw_load_preset). */
	if (preset_path && *preset_path) {
		DfxPresetSnapshot *startup =
			a->dsp->prefetchPreset(preset_path);
		if (startup == NULL) {
			log_info(a, "prefetchPreset FAILED for startup preset; continuing without it (reload once the file exists)");
		} else {
			PresetRequest *req =
				new (std::nothrow) PresetRequest{startup, 0, 0, 0, 0.0};
			if (req == NULL) {
				a->dsp->freePresetSnapshot(startup);
			} else {
				a->pending_preset_request.store(req, std::memory_order_release);
			}
		}
	}

	/* Prime the lock-free registry mirror explicitly before the audio
	 * worker exists, so RT reads never depend on lazy-prime ordering. */
	regShimPrimeHotMirror();

	try {
		a->worker = std::thread(bridge_thread_main, a);
	} catch (const std::system_error &) {
		if (err && errsz > 0)
			snprintf(err, errsz, "cannot start audio worker");
		fxpw_stop(a);
		return nullptr;
	}

	/* Wait for the pipeline to reach the running state (or fail), polling
	 * the optional cancel hook so a desktop Quit is honoured while this
	 * call blocks (a half-alive audio server can hold it for ~15 s). */
	{
		auto deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds(15);
		std::unique_lock<std::mutex> lk(a->mtx);
		while (!a->ready && !a->failed &&
		       std::chrono::steady_clock::now() < deadline) {
			if (startup.requested())
				break;
			a->cv.wait_for(lk, std::chrono::milliseconds(100),
				[&] { return a->ready || a->failed; });
		}
		lk.unlock();
		/* The engine may reach RUN right at the timeout boundary;
		 * re-check after the unlock too, so a late PREFILL tick is
		 * not torn down by a "timed out" failure. set_error locks
		 * the state mutex itself. */
		if (startup.requested()) {
			set_error(a, "startup cancelled");
		} else if (!a->ready.load(std::memory_order_acquire) && !a->failed &&
			   std::chrono::steady_clock::now() >= deadline) {
			set_error(a, "timed out starting the pipeline");
		}
	}

	if (a->failed) {
		if (err && errsz > 0)
			snprintf(err, errsz, "%s",
				 a->err_buf[0] != '\0' ? a->err_buf : "startup failed");
		fxpw_stop(a);
		return NULL;
	}
	// The CLI asks for a confirmed route before reporting startup success.
	// Interactive requests below never wait on a Pulse round trip.
	if (a->make_default) {
		std::lock_guard<std::mutex> lock(a->output_mutex);
		a->output_state.routed = a->outputs->setDefault(a->sink_name, &startup);
	}
	if (startup.requested() || (a->make_default && !a->output_state.routed)) {
		if (err && errsz > 0)
			snprintf(err, errsz, "%s", startup.cancelled ? "startup cancelled" :
				 "cannot route system audio to SauceFX");
		fxpw_stop(a);
		return nullptr;
	}

	return a;
}

extern "C" FXPW *fxpw_start(const char *sink_name, const wchar_t *preset_path,
			    const char *out_name, int make_default,
			    int bypass, int stats, int quiet,
			    char *err, size_t errsz)
{
	return saucefx::start_with_trace(sink_name, preset_path, out_name, make_default,
			       bypass, stats, quiet, err, errsz, NULL, NULL, nullptr);
}

extern "C" FXPW *fxpw_start_cancellable(const char *sink_name,
					const wchar_t *preset_path,
					const char *out_name, int make_default,
					int bypass, int stats, int quiet,
					char *err, size_t errsz,
					fxpw_cancel_fn cancel, void *ctx)
{
	return saucefx::start_with_trace(sink_name, preset_path, out_name, make_default,
			       bypass, stats, quiet, err, errsz, cancel, ctx, nullptr);
}

static void request_stop(FXPW *h)
{
	{
		std::lock_guard<std::mutex> lk(h->mtx);
		h->stop_requested.store(true, std::memory_order_release);
	}
	h->cv.notify_all();
	h->wake.signal();
}

extern "C" void fxpw_stop(FXPW *h)
{
	if (h == NULL)
		return;

	h->outputs->beginShutdown();
	request_stop(h);
	if (h->worker.joinable())
		h->worker.join();
	/* Persist any deferred registry writes and stop the shim flusher
	 * thread now that the audio callback can no longer run. */
	regShimFlushAndJoin();
	// A worker that never reached its loop or was between sessions has
	// no live graph. Still perform the same bounded Pulse cleanup.
	if (!h->sink_stop_attempted)
		stop_sink(h);
	/* Free any prefetched preset snapshots on the caller thread; the
	 * worker is already joined, so no audio callback can touch them. */
	{
		PresetRequest *pending = h->pending_preset_request.exchange(
			NULL, std::memory_order_acq_rel);
		free_preset_request(h, pending);
		free_retired_preset_requests(h);
	}
	delete h->dsp;
	delete h;
}

extern "C" int fxpw_load_preset(FXPW *h, const wchar_t *path)
{
	if (h == NULL || path == NULL)
		return -1;
	/* Release requests the audio worker retired since the last call,
	 * on this caller thread. */
	free_retired_preset_requests(h);

	/* Read and parse the .fac here, on the caller thread: the RT path
	 * only installs this immutable snapshot, never the file. */
	std::wstring local(path);
	DfxPresetSnapshot *snapshot = h->dsp->prefetchPreset(local);

	if (snapshot == NULL) {
		/* Prefetch failed: do not queue a NULL snapshot for the audio
		 * worker to retry forever (it cannot re-read the .fac there,
		 * so it could never recover and would log every 500 ms). Keep
		 * the previous preset in effect, log once here, and let the
		 * user/UI recover by loading the preset again once the file
		 * exists. The epoch is not bumped and any queued request for
		 * the previous preset is left in place, so "unchanged" holds
		 * even when that request is still pending (retry/!inited). */
		log_info(h, "prefetchPreset FAILED; preset unchanged (reload once the file exists)");
		invalidate_gate(h);
		return -1;
	}

	/* Bump the epoch BEFORE withdrawing the old request or applying
	 * anything: an in-flight audio attempt captured with an older epoch
	 * is rejected inside tryApplyPreset() after it takes the engine
	 * lock, and the queued request (if any) is withdrawn below. */
	h->preset_epoch.fetch_add(1, std::memory_order_acq_rel);
	PresetRequest *superseded =
		h->pending_preset_request.exchange(NULL, std::memory_order_acq_rel);
	free_preset_request(h, superseded);

	/* applyPreset takes the control lock. A failure here is final: the
	 * caller keeps showing the previous selection, so a later callback
	 * must not silently install the rejected preset over newer edits. */
	int rc = push_preset(h, snapshot);
	h->dsp->freePresetSnapshot(snapshot);
	invalidate_gate(h);
	return rc;
}

extern "C" void fxpw_set_power(FXPW *h, int on)
{
	if (h == NULL)
		return;
	/* Non-RT refresh of the hot-key mirror: stat() short-circuits when the
	 * store file is unchanged, so external edits stay visible. */
	regShimSyncHotMirror();
	bool power = on != 0;
	h->power_on.store(power, std::memory_order_release);
	h->dsp->powerOn(power);
	invalidate_gate(h);
}

extern "C" int fxpw_get_power(FXPW *h)
{
	if (h == NULL)
		return 0;
	return h->power_on.load(std::memory_order_acquire);
}

extern "C" void fxpw_set_effect_value(FXPW *h, int effect, float value)
{
	if (h == NULL || effect < 0 || effect >= (int)DfxDsp::Effect::NumEffects || !isfinite(value))
		return;
	// A single slider move can update both bypass and effect strength.
	RegShimWriteBatch batch;
	if (value < 0.0f)
		value = 0.0f;
	if (value > 10.0f)
		value = 10.0f;
	h->dsp->setEffectValue(static_cast<DfxDsp::Effect>(effect), value);
	invalidate_gate(h);
}

extern "C" float fxpw_get_effect_value(FXPW *h, int effect)
{
	if (h == NULL || effect < 0 || effect >= (int)DfxDsp::Effect::NumEffects)
		return 0.0f;
	float v = h->dsp->getEffectValue(static_cast<DfxDsp::Effect>(effect));
	return v * 10.0f;
}

extern "C" int fxpw_get_num_eq_bands(FXPW *h)
{
	return h != NULL ? h->dsp->getNumEqBands() : 0;
}

extern "C" float fxpw_get_eq_band_freq(FXPW *h, int band)
{
	return h != NULL ? h->dsp->getEqBandFrequency(band) : 0.0f;
}

extern "C" float fxpw_get_eq_band_boostcut(FXPW *h, int band)
{
	return h != NULL ? h->dsp->getEqBandBoostCut(band) : 0.0f;
}

extern "C" void fxpw_set_eq_band(FXPW *h, int band, float freq, float gain)
{
	if (h == NULL || band < 0 || band >= h->dsp->getNumEqBands() ||
	    !isfinite(freq) || !isfinite(gain))
		return;
	regShimSyncHotMirror();
	h->dsp->setEqBandFrequency(band, freq);
	h->dsp->setEqBandBoostCut(band, gain);
	invalidate_gate(h);
}

extern "C" int fxpw_preset_name(FXPW *h, const wchar_t *path, char *out, size_t outsz)
{
	if (out == NULL || outsz == 0 || path == NULL)
		return -1;

	if (h != NULL) {
		DfxPreset info;
		/* Checked overload: distinguishes "unreadable file / no comment"
		 * (NOT_OKAY) from "preset with a real name" (OKAY). The by-value
		 * form returned an empty name for both failure kinds, which this
		 * function mapped to the path-stem fallback below. */
		if (h->dsp->getPresetInfo(path, &info) == OKAY && !info.name.empty()) {
			size_t n = wcstombs(out, info.name.c_str(), outsz - 1);
			if (n != (size_t)-1) {
				out[n] = '\0';
				return 0;
			}
		}
		/* NOT_OKAY means the .fac could not be read or had no comment.
		 * OKAY with an empty name should not occur (the checked overload
		 * only sets *out on success, and a successful read with a real
		 * comment populates info.name), but we fall through anyway to
		 * preserve the old behaviour. */
	}

	/* Fallback: file stem. */
	const wchar_t *slash = wcsrchr(path, L'/');
	const wchar_t *stem = slash != NULL ? slash + 1 : path;
	size_t n = wcstombs(out, stem, outsz - 1);
	if (n == (size_t)-1)
		return -1;
	out[n] = '\0';
	char *dot = strrchr(out, '.');
	if (dot != NULL && strcmp(dot, ".fac") == 0)
		*dot = '\0';
	return 0;
}

extern "C" int fxpw_save_preset(FXPW *h, const wchar_t *name, const wchar_t *dir)
{
	if (h == NULL || name == NULL || dir == NULL || name[0] == L'\0')
		return -1;

	std::wstring preset_name(name);
	std::wstring preset_dir(dir);
	return h->dsp->savePreset(preset_name, preset_dir) == 0 ? 0 : -1;
}

extern "C" int fxpw_route_default(FXPW *h, int on)
{
	if (h == nullptr)
		return -1;
	std::lock_guard<std::mutex> lock(h->output_mutex);
	auto snapshot = h->outputs->snapshot();
	auto &state = h->output_state;
	// A previous request can still be in flight. Send a changed intention
	// even if the last published default already matches the new choice.
	const bool changed = (on != 0) != (state.routed != 0);
	state.routed = on != 0;
	// Direct also clears a saved, rejected output that was shown as
	// disconnected even when the bridge never managed to route to it.
	h->outputs_changed.store(true, std::memory_order_release);
	h->restore_pending = !state.routed;
	// A failed submission produces no Pulse callback. Wake the worker so
	// it can retry even if the desktop has been silent for a long time.
	const auto request = [&](const std::string &sink) {
		if (h->outputs->requestDefault(sink))
			return 0;
		h->wake.signal();
		return -1;
	};
	if (state.routed) {
		if (!changed && snapshot->defaultSink == h->sink_name)
			return 0;
		return request(h->sink_name);
	}
	const auto *target = saucefx::chooseOutput(*snapshot, state.preferred_name, state.preferred_port);
	if (target == nullptr)
		return snapshot->connected ? 0 : -1; // a late device is restored by update_output
	if (!changed && snapshot->defaultSink == target->name) {
		h->restore_pending = snapshot->pendingDefaults != 0;
		return 0;
	}
	return request(target->name);
}

extern "C" int fxpw_output_pending(FXPW *h)
{
	if (h == nullptr)
		return 0;
	std::lock_guard<std::mutex> lock(h->output_mutex);
	const auto snapshot = h->outputs->snapshot();
	const auto &state = h->output_state;
	if (!snapshot->connected || snapshot->pendingDefaults ||
	    (state.routed && snapshot->defaultSink != h->sink_name))
		return 1;
	const auto *target = saucefx::chooseOutput(*snapshot, state.preferred_name, state.preferred_port);
	if (target == nullptr)
		return 0;
	if (state.routed && (!h->has_render || target->name != state.active_name))
		return 1;
	if (!state.routed && h->restore_pending && snapshot->defaultSink != target->name)
		return 1;
	return (state.routed || h->port_pending) && target->name == state.preferred_name &&
		target->hasAvailablePort(state.preferred_port) && target->activePort != state.preferred_port;
}

extern "C" int fxpw_is_routed_default(FXPW *h)
{
	if (h == NULL)
		return 0;
	std::lock_guard<std::mutex> lock(h->output_mutex);
	return h->output_state.routed;
}

extern "C" int fxpw_is_connected(FXPW *h)
{
	return h != NULL && h->connected.load(std::memory_order_acquire);
}

extern "C" int fxpw_take_outputs_changed(FXPW *h)
{
	return h && h->outputs_changed.exchange(false, std::memory_order_acq_rel);
}

extern "C" size_t fxpw_get_outputs(FXPW *h, FXPWOutput *outputs, size_t capacity)
{
	if (h == nullptr)
		return 0;
	auto snapshot = h->outputs->snapshot();
	size_t count = 0;
	for (const auto &device : snapshot->devices) {
		auto add = [&](const saucefx::OutputPort *port) {
			if (outputs != nullptr && count < capacity) {
				auto &entry = outputs[count];
				entry = {};
				snprintf(entry.name, sizeof(entry.name), "%s", device.name.c_str());
				snprintf(entry.description, sizeof(entry.description), "%s", device.description.c_str());
				entry.available = snapshot->connected && (port == nullptr || port->available);
				if (port != nullptr) {
					snprintf(entry.port, sizeof(entry.port), "%s", port->name.c_str());
					snprintf(entry.port_description, sizeof(entry.port_description), "%s", port->description.c_str());
				}
			}
			++count;
		};
		if (device.ports.empty())
			add(nullptr);
		else
			for (const auto &port : device.ports)
				add(&port);
	}
	return count;
}

extern "C" void fxpw_get_output_state(FXPW *h, FXPWOutputState *state)
{
	if (state == nullptr)
		return;
	*state = {};
	if (h == nullptr)
		return;
	std::lock_guard<std::mutex> lock(h->output_mutex);
	*state = h->output_state;
	if (!h->has_render)
		state->active_name[0] = state->active_port[0] = '\0';
}

extern "C" int fxpw_set_output(FXPW *h, const char *name, const char *port)
{
	if (h == nullptr)
		return -1;
	std::string wanted = name != nullptr ? name : "";
	std::string wantedPort = port != nullptr ? port : "";
	if (wanted == h->sink_name || wanted == "SauceFX" || saucefx::isFallbackSink(wanted) ||
	    wanted.find_first_of("\r\n") != std::string::npos ||
	    wantedPort.find_first_of("\r\n") != std::string::npos ||
	    wanted.size() >= sizeof(h->output_state.preferred_name) ||
	    wantedPort.size() >= sizeof(h->output_state.preferred_port))
		return -1;
	if (wanted.empty())
		wantedPort.clear();
	std::unique_lock<std::mutex> lock(h->output_mutex);
	auto snapshot = h->outputs->snapshot();
	h->port_pending = false;
	for (const auto &device : snapshot->devices) {
		if (device.name != wanted || !device.hasAvailablePort(wantedPort))
			continue;
		// Queue the newest selection behind any earlier request. On a
		// failed submission the loop retries it from the saved preference.
		if (device.activePort != wantedPort || wantedPort != h->output_state.preferred_port) {
			h->port_pending = true;
			h->outputs->requestPort(wanted, wantedPort);
		}
		break;
	}
	snprintf(h->output_state.preferred_name, sizeof(h->output_state.preferred_name), "%s", wanted.c_str());
	snprintf(h->output_state.preferred_port, sizeof(h->output_state.preferred_port), "%s", wantedPort.c_str());
	// The menu includes a disconnected preference even when there was no
	// device change. Switching back to Automatic must remove that row.
	h->outputs_changed.store(true, std::memory_order_release);
	lock.unlock();
	h->wake.signal();
	return 0;
}

extern "C" int fxpw_spectrum_active(FXPW *h)
{
	if (!h || !h->power_on.load(std::memory_order_acquire) ||
	    !h->connected.load(std::memory_order_acquire) ||
	    h->settled.load(std::memory_order_acquire))
		return 0;
	// Both signals are needed. settled alone never flips when the upstream
	// client disappears and no buffer is delivered at all, so the meter
	// would poll at 50 ms forever; a recent-capture stamp alone keeps it
	// awake through the gate's silent tail. Require both: buffers arriving
	// and the gate not yet settled.
	const long long last = h->last_capture_ns.load(std::memory_order_acquire);
	if (last <= 0)
		return 0;
	const long long now = std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
	return now - last < 1000000000LL;
}

extern "C" void fxpw_get_spectrum(FXPW *h, float *bands, int count)
{
	if (bands == NULL || count <= 0)
		return;
	// A suspended graph has no more blocks to decay the last published
	// magnitudes. Return silence so an exposed view can drain its history.
	if (!fxpw_spectrum_active(h)) {
		for (int i = 0; i < count; i++)
			bands[i] = 0.0f;
		return;
	}

	h->spectrum_requested.store(true, std::memory_order_relaxed);
	/* The engine's analyzer requires the array size to match its
	 * configured band count exactly (spectrumGetBandValues returns
	 * NOT_OKAY otherwise), so stage internally with the real size.
	 * Zero-init so a missing engine/handle yields silence, not stack
	 * garbage, to the visualizer. */
	float stage[DFXP_SPECTRUM_NUM_BANDS] = {};
	h->dsp->getSpectrumBandValues(stage, DFXP_SPECTRUM_NUM_BANDS);

	int n = count < DFXP_SPECTRUM_NUM_BANDS ? count : DFXP_SPECTRUM_NUM_BANDS;
	for (int i = 0; i < n; i++)
		bands[i] = stage[i];
	for (int i = n; i < count; i++)
		bands[i] = 0.0f;
}

extern "C" void fxpw_get_stats(FXPW *h, long long *frames, long long *dropped,
			       long long *underruns, int *rate, int *channels,
			       int *state, int *ring_frames)
{
	if (h == NULL)
		return;
	if (frames) *frames = h->frames_captured;
	if (dropped) *dropped = h->frames_dropped;
	if (underruns) *underruns = h->underruns;
	if (rate) *rate = h->rate.load(std::memory_order_acquire);
	if (channels) *channels = h->ch.load(std::memory_order_acquire);
	if (state) *state = h->state.load(std::memory_order_acquire);
	if (ring_frames) *ring_frames = (int)ring_avail(&h->ring);
}

extern "C" void fxpw_get_gap_stats(FXPW *h,
				   unsigned long long *underrun_max_shortfall,
				   unsigned long long *underrun_last_capture_age_frames,
				   unsigned long long *underrun_max_capture_age_frames,
				   unsigned long long *underrun_last_capture_age_ms,
				   unsigned long long *underrun_max_capture_age_ms,
				   unsigned long long *invalid_empty,
				   unsigned long long *invalid_corrupted,
				   unsigned long long *discard_stale_events,
				   unsigned long long *discard_stale_frames,
				   unsigned long long *trim_backlog_events,
				   unsigned long long *trim_backlog_frames,
				   unsigned long long *discard_before_events,
				   unsigned long long *discard_before_frames,
				   unsigned long long *ring_flush_events,
				   unsigned long long *ring_flush_frames,
				   unsigned long long *invalidate_events,
				   unsigned long long *consuming_skips)
{
	if (h == NULL)
		return;
	#define GAP_LOAD(slot, out) \
		if (out) *out = (unsigned long long)h->slot.load(std::memory_order_relaxed)
	GAP_LOAD(gap_underrun_max_shortfall, underrun_max_shortfall);
	GAP_LOAD(gap_underrun_last_capture_age_frames, underrun_last_capture_age_frames);
	GAP_LOAD(gap_underrun_max_capture_age_frames, underrun_max_capture_age_frames);
	GAP_LOAD(gap_underrun_last_capture_age_ms, underrun_last_capture_age_ms);
	GAP_LOAD(gap_underrun_max_capture_age_ms, underrun_max_capture_age_ms);
	GAP_LOAD(gap_invalid_empty, invalid_empty);
	GAP_LOAD(gap_invalid_corrupted, invalid_corrupted);
	GAP_LOAD(gap_discard_stale_events, discard_stale_events);
	GAP_LOAD(gap_discard_stale_frames, discard_stale_frames);
	GAP_LOAD(gap_trim_backlog_events, trim_backlog_events);
	GAP_LOAD(gap_trim_backlog_frames, trim_backlog_frames);
	GAP_LOAD(gap_discard_before_events, discard_before_events);
	GAP_LOAD(gap_discard_before_frames, discard_before_frames);
	GAP_LOAD(gap_ring_flush_events, ring_flush_events);
	GAP_LOAD(gap_ring_flush_frames, ring_flush_frames);
	GAP_LOAD(gap_invalidate_events, invalidate_events);
	GAP_LOAD(gap_consuming_skips, consuming_skips);
	#undef GAP_LOAD
}
