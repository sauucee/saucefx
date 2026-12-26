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
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/node/io.h>
#include <spa/utils/result.h>

#include <DfxDsp.h>
#include <dfxpDefs.h>

#include "fxpw.h"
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
#include <signal.h>
#include <sys/types.h>

#include <chrono>
#include <condition_variable>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>

/* ------------------------------------------------------------------ */
/* Ring buffer: capture -> render (stereo interleaved floats)          */

#define RING_FRAMES 65536

struct ring {
	float buf[RING_FRAMES * 2];
	std::atomic<size_t> rd{0}; /* consumer owns rd; producer owns wr */
	std::atomic<size_t> wr{0};
};

static void ring_init(struct ring *r)
{
	r->rd.store(0);
	r->wr.store(0);
}

static size_t ring_avail(const struct ring *r)
{
	return (r->wr.load(std::memory_order_acquire) + RING_FRAMES -
		r->rd.load(std::memory_order_acquire)) % RING_FRAMES;
}

static size_t ring_push(struct ring *r, const float *src, size_t frames)
{
	size_t wr = r->wr.load(std::memory_order_relaxed);
	size_t free_frames = (r->rd.load(std::memory_order_acquire) +
		RING_FRAMES - 1 - wr) % RING_FRAMES;

	if (frames > free_frames)
		frames = free_frames;

	for (size_t f = 0; f < frames; f++) {
		r->buf[wr * 2 + 0] = *src++;
		r->buf[wr * 2 + 1] = *src++;
		wr = (wr + 1) % RING_FRAMES;
	}
	r->wr.store(wr, std::memory_order_release);

	return frames;
}

static size_t ring_pop(struct ring *r, float *dst, size_t frames)
{
	size_t rd = r->rd.load(std::memory_order_relaxed);
	size_t avail = (r->wr.load(std::memory_order_acquire) + RING_FRAMES - rd) % RING_FRAMES;

	if (frames > avail)
		frames = avail;

	for (size_t f = 0; f < frames; f++) {
		dst[f * 2 + 0] = r->buf[rd * 2 + 0];
		dst[f * 2 + 1] = r->buf[rd * 2 + 1];
		rd = (rd + 1) % RING_FRAMES;
	}
	r->rd.store(rd, std::memory_order_release);

	return frames;
}

/* Consumer only: keep recent audio after a scheduling stall. The producer
 * must never advance rd (doing so races a consumer reading those samples). */
static size_t ring_trim(struct ring *r, size_t keep)
{
	size_t rd = r->rd.load(std::memory_order_relaxed);
	size_t avail = (r->wr.load(std::memory_order_acquire) + RING_FRAMES - rd) % RING_FRAMES;
	if (avail <= keep)
		return 0;
	size_t dropped = avail - keep;
	r->rd.store((rd + dropped) % RING_FRAMES, std::memory_order_release);
	return dropped;
}

/* ------------------------------------------------------------------ */

/* Request a ~5 ms graph quantum, without forcing the desktop's clock/rate. */
#define STREAM_LATENCY "256/48000"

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

struct FXPW {
	/* pw objects (loop thread only) */
	struct pw_main_loop *loop;
	struct pw_context *ctx;
	struct pw_core *core;
	struct pw_registry *registry;
	struct spa_hook registry_listener;
	struct spa_source *timer;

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

	/* graph */
	uint32_t sink_node_id;      /* SauceFX virtual sink */
	char sink_name[48];
	std::unordered_map<uint32_t, std::string> output_nodes;
	uint32_t render_node_id;
	bool render_failed;
	std::atomic<bool> has_render{false};
	std::atomic<bool> flush_render{false};
	std::unique_ptr<saucefx::OutputMonitor> outputs;
	std::mutex output_mutex;
	FXPWOutputState output_state{};
	bool restore_pending;
	double route_retry_ms;
	double port_retry_ms;
	double render_retry_ms;
	long module_index;

	char instance_tag[32]; /* "fxpw-<pid>-<starttime>", disambiguates our sink */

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
	long cap_buffers;

	/* digital-silence decision; counters are capture/loop-thread only */
	struct saucefx_silence_gate gate;
	int gate_ch;
	int gate_rate;
	unsigned int gate_seq;
	std::atomic<unsigned int> dsp_change_seq{0};

	/* Preset/power handoff. The audio callback is lock-free: it only
	 * accesses the atomics below (all single-word and lock-free on the
	 * supported 64-bit targets; statically checked in dsp_setup()).
	 * preset_mtx is caller-side bookkeeping only (the queued path
	 * string) and no audio path takes it. */
	std::mutex preset_mtx;
	std::atomic<bool> power_on{false};   /* GUI power switch */
	std::atomic<bool> power_dirty{false}; /* tryPowerOn deferred; retry next buffer */
	std::atomic<bool> dsp_inited{false};
	std::wstring pending_preset_path;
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

	struct ring ring;
	std::atomic<long long> frames_captured{0};
	std::atomic<long long> frames_dropped{0};
	std::atomic<long long> underruns{0};
	double stats_ms;

	bool quiet;
	bool make_default;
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
	/* The loop pointer is destroyed on the worker after run() returns;
	 * every quit takes the state mutex so it can never observe the freed
	 * loop in the destroy-to-NULL window. */
	{
		std::lock_guard<std::mutex> lk(a->mtx);
		a->failed = true;
		a->state.store(FXPW_STATE_ERROR, std::memory_order_release);
		if (a->err_buf[0] == '\0')
			snprintf(a->err_buf, sizeof(a->err_buf), "%s", msg);
		if (a->loop != nullptr)
			pw_main_loop_quit(a->loop);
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
		if (a->loop != nullptr)
			pw_main_loop_quit(a->loop);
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

/* Push a preset into the live engine the way FxController::selectPreset
 * does after loadPreset: values, then EQ band positions/gains. Safe to
 * call before the engine is initialized (calls just no-op then). */
static int push_preset(FXPW *a, DfxPresetSnapshot *snapshot)
{
	if (snapshot == NULL)
		return -1;
	return a->dsp->applyPreset(snapshot);
}

static void dsp_setup(FXPW *a, int bps, int nch, int srate)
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
	bool power = a->power_on.load(std::memory_order_acquire);
	bool power_retry = a->power_dirty.load(std::memory_order_acquire);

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
	a->dsp->setSignalFormat(bps, nch, srate, bps);
	a->dsp_inited.store(true, std::memory_order_release);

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
		if (a->dsp->tryPowerOn(power)) {
			a->power_dirty.store(false, std::memory_order_release);
			if (due)
				log_info(a, "dsp powered on (with preset)");
			else
				log_info(a, "dsp powered on");
		} else {
			a->power_dirty.store(true, std::memory_order_release);
		}
	}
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

static void capture_process(void *data)
{
	FXPW *a = (FXPW *)data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(a->capture);

	if (b == NULL)
		return;

	struct spa_data *d = &b->buffer->datas[0];

	if (d->data == NULL || d->chunk->size == 0) {
		pw_stream_queue_buffer(a->capture, b);
		return;
	}

	const int nch = a->ch.load(std::memory_order_acquire) > 0
		? a->ch.load(std::memory_order_acquire) : 2;
	float *src = (float *)((uint8_t *)d->data + d->chunk->offset);
	long frames = (long)d->chunk->size / (long)(sizeof(float) * nch);

	if (frames > 0 && !a->bypass) {
		/* Mark this callback as the real-time thread for the registry
		 * shim: RT reads are lock-free and RT writes (preset apply,
		 * power toggle, EQ-off bass-boost write) update the mirror and
		 * defer persistence to the shim flusher instead of taking
		 * storeMutex()/rewriting the store file here. */
		regShimSetRtThread(1);
		/* Unconditional, exactly as before: format, preset and first
		 * power-on still get serviced on every buffer. Only the
		 * processor call below can be skipped. */
		dsp_setup(a, 32, nch, a->rate.load(std::memory_order_acquire));

		/* A control mutation bumps the sequence after it changes the
		 * engine; a new negotiation changes the windows. Either way
		 * the old silence evidence is discarded. */
		unsigned int seq = a->dsp_change_seq.load(
			std::memory_order_relaxed);
		if (seq != a->gate_seq) {
			a->gate_seq = seq;
			saucefx_gate_reset(&a->gate);
		}
		const int cur_rate = a->rate.load(std::memory_order_acquire);
		if (nch != a->gate_ch || cur_rate != a->gate_rate) {
			a->gate_ch = nch;
			a->gate_rate = cur_rate;
			saucefx_gate_init(&a->gate,
				cur_rate > 0 ? cur_rate : 0);
		}

		/* Unknown rate fails open: in_zero stays false. */
		int in_zero = cur_rate > 0 &&
			saucefx_gate_zero(src, frames * nch);

		if (saucefx_gate_decision(&a->gate, in_zero, frames)) {
			saucefx_gate_skipped(&a->gate, frames);
		} else {
			a->dsp->processAudio((short int *)src,
					     (short int *)src,
					     (int)frames, 0);
			/* The engine writes in place. Its output decides
			 * whether the tail can be considered finished: a
			 * block at or above the 1e-20f output floor, or one
			 * holding NaN/Inf, restarts the output window and is
			 * queued as-is. The residual filter bias below that
			 * floor lets the window advance on truly silent input. */
			saucefx_gate_processed(&a->gate,
				saucefx_gate_output_silent(src, frames * nch),
				frames);
		}
		regShimSetRtThread(0);
	}

	long long cap = frames;
	size_t wrote = a->has_render.load(std::memory_order_acquire)
		? ring_push(&a->ring, src, (size_t)frames) : 0;
	a->frames_captured += (long long)wrote;
	a->frames_dropped += cap - (long long)wrote;
	/* If the output stalls longer than the ring capacity, even its newest
	 * samples are stale. Drop the whole queue on the next render callback. */
	if (a->has_render.load(std::memory_order_acquire) && wrote < (size_t)frames)
		a->flush_render.store(true, std::memory_order_release);

	if (a->stats && frames > 0 && (a->cap_buffers++ % 100) == 0) {
		double sum = 0;
		for (long i = 0; i < frames * nch; i++)
			sum += (double)src[i] * (double)src[i];
		double rms = sqrt(sum / (frames * nch));
		log_info(a, "cap rms=%.5f chunk=%ld ring=%zu", rms, frames,
			 ring_avail(&a->ring));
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
	} else if (a->ready.load(std::memory_order_acquire) &&
		   state == PW_STREAM_STATE_UNCONNECTED) {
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

	a->ch.store(info.info.raw.channels, std::memory_order_release);
	a->rate.store(info.info.raw.rate, std::memory_order_release);
	/* The engine processes 16-192 kHz at up to 8 channels (u_dfxp.h) and
	 * only flags unsupported formats silently (dfxpBeginProcess's
	 * unsupported_format_flag); the virtual sink and its monitor are
	 * stereo, and the render path derives its stride from the capture
	 * channel count. Fail loudly on anything the engine would process to
	 * nothing instead of playing unprocessed audio. */
	if (a->rate.load(std::memory_order_acquire) < 16000 ||
	    a->rate.load(std::memory_order_acquire) > 192000 ||
	    a->ch.load(std::memory_order_acquire) != 2) {
		bridge_failure(a, "unsupported capture format from the audio server");
		return;
	}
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

	a->render_rate.store(info.info.raw.rate, std::memory_order_relaxed);
	log_info(a, "render negotiated: %d ch @ %d Hz, float32",
		 info.info.raw.channels, info.info.raw.rate);
}

static uint64_t render_frame_request(FXPW *a, const pw_buffer *buffer)
{
#if PW_CHECK_VERSION(0, 3, 50)
	if (buffer->requested > 0)
		return buffer->requested;
#endif
	/* Ubuntu 22.04's PipeWire predates pw_buffer::requested. Its adapter
	 * exposes the same frame demand through SPA_IO_RateMatch instead. */
	const auto *match = a->render_rate_match.load(std::memory_order_acquire);
	if (match != nullptr && match->size > 0)
		return match->size;
	const auto *position = a->render_position.load(std::memory_order_acquire);
	int rate = a->render_rate.load(std::memory_order_relaxed) > 0
		? a->render_rate.load(std::memory_order_relaxed)
		: a->rate.load(std::memory_order_acquire);
	if (position != nullptr && position->clock.rate.denom > 0 && rate > 0)
		return (uint64_t)ceil((double)position->clock.duration * rate *
			position->clock.rate.num / position->clock.rate.denom);
	return 0;
}

static void render_process(void *data)
{
	FXPW *a = (FXPW *)data;
	/* Discard queued audio on a device change. A reconnect must never play
	 * seconds of old audio accumulated while a headset was disconnected. */
	if (a->flush_render.exchange(false, std::memory_order_acq_rel))
		a->frames_dropped += (long long)ring_trim(&a->ring, 0);
	struct pw_buffer *b = pw_stream_dequeue_buffer(a->render);

	if (b == NULL)
		return;

	struct spa_data *d = &b->buffer->datas[0];

	if (d->data == NULL) {
		d->chunk->size = 0;
		b->size = 0;
		pw_stream_queue_buffer(a->render, b);
		return;
	}

	const int nch = a->ch.load(std::memory_order_acquire) > 0
		? a->ch.load(std::memory_order_acquire) : 2;
	long frames = (long)d->maxsize / (long)(sizeof(float) * nch);
	/* maxsize is allocation capacity, not the current graph quantum. Filling
	 * it can queue many cycles of audio (or silence) in PipeWire's adapter. */
	const uint64_t requested = render_frame_request(a, b);
	if (requested > 0 && requested < (uint64_t)frames)
		frames = (long)requested;

	if (frames <= 0) {
		d->chunk->size = 0;
		b->size = 0;
		pw_stream_queue_buffer(a->render, b);
		return;
	}

	/* Allow two cycles for capture/render callback ordering. A transient
	 * stall must not become permanent lip-sync drift: resume from the newest
	 * cycle rather than replaying hundreds of milliseconds of old audio. */
	if (ring_avail(&a->ring) > (size_t)frames * 2)
		a->frames_dropped += (long long)ring_trim(&a->ring, (size_t)frames);

	size_t size_bytes = (size_t)frames * sizeof(float) * nch;
	size_t got = ring_pop(&a->ring, (float *)d->data, (size_t)frames);

	if ((long)got < frames) {
		a->underruns++;
		memset((uint8_t *)d->data + got * sizeof(float) * nch, 0,
		       size_bytes - got * sizeof(float) * nch);
	}

	d->chunk->offset = 0;
	d->chunk->size = (uint32_t)size_bytes;
	d->chunk->stride = sizeof(float) * nch;
	b->size = (uint64_t)frames;

	pw_stream_queue_buffer(a->render, b);
}

static void render_state_changed(void *data, enum pw_stream_state,
				 enum pw_stream_state state, const char *error)
{
	auto *a = static_cast<FXPW *>(data);
	if (state == PW_STREAM_STATE_PAUSED)
		a->flush_render.store(true, std::memory_order_release);
	if (state == PW_STREAM_STATE_ERROR) {
		a->render_failed = true;
		log_info(a, "output stream unavailable: %s", error != nullptr ? error : "unknown error");
	}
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

	if (props == NULL || strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
		return;

	const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
	if (name == NULL)
		return;
	const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);

	if (a->sink_node_id == 0 && strcmp(name, a->sink_name) == 0) {
		a->sink_node_id = id;
		log_info(a, "virtual sink node %u (%s)", id, name);
	}

	if (media_class != NULL &&
	    strcmp(media_class, "Audio/Sink") == 0 &&
	    strcmp(name, a->sink_name) != 0) {
		a->output_nodes[id] = name;
	}
}

static void on_global_remove(void *data, uint32_t id)
{
	FXPW *a = (FXPW *)data;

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
	a->output_nodes.erase(id);
}

/* A PipeWire (not just pipewire-pulse) restart can kill the core without
 * any global_remove arriving; the core error is the only witness then. */
static void core_error(void *data, uint32_t, int, int, const char *message)
{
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
/* virtual sink lifecycle (pactl / pipewire-pulse)                     */

/*
 * Our pulse module rows look like:
 *   <idx>\tmodule-null-sink\t sink_name=SauceFX sink_properties='device.description=SauceFX (fxpw-1234)'
 * The tag ties a module to its owning PID so that (a) stale-sink reaps
 * never hit a LIVE sibling instance and (b) the on-exit unload only ever
 * frees a module that still carries our own tag (pulse module indexes
 * get REUSED - a naive unload once killed a live peer's sink).
 */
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

/* Parse "fxpw-<pid>[-<starttime>]" out of a module argument. */
static long tag_pid_of(const char *args)
{
	const char *pat = strstr(args, "fxpw-");
	if (pat == NULL)
		return -1;
	pat += strlen("fxpw-");
	char *end = NULL;
	long pid = strtol(pat, &end, 10);
	return end == pat ? -1 : pid;
}

static unsigned long long tag_start_of(const char *args)
{
	const char *pat = strstr(args, "fxpw-");
	if (pat == NULL)
		return 0;
	pat += strlen("fxpw-");
	char *end = NULL;
	(void)strtol(pat, &end, 10);
	if (end == pat || *end != '-')
		return 0;
	++end;
	char *start_end = NULL;
	unsigned long long start = strtoull(end, &start_end, 10);
	return start_end == end ? 0 : start;
}

/* A foreign module-null-sink may legitimately mention our sink name anywhere
 * in its row (a user-created "SauceFX-Speaker" or a description containing
 * it), so a reaping candidate is identified only by an exact
 * sink_name=<name> argument, never by a substring elsewhere in the row. */
static bool row_names_sink(const char *line, const char *sink_name)
{
	size_t len = strlen(sink_name);
	for (const char *p = strstr(line, "sink_name="); p != NULL;
	     p = strstr(p + 1, "sink_name=")) {
		const char *value = p + strlen("sink_name=");
		if (strncmp(value, sink_name, len) == 0 &&
		    (value[len] == '\0' || value[len] == ' ' || value[len] == '\t' ||
		     value[len] == '\n' || value[len] == '\''))
			return true;
	}
	return false;
}

static long unload_stale_sinks(const char *sink_name, const char *our_tag_unused)
{
	(void)our_tag_unused;
	FILE *p = popen("pactl list short modules", "r");
	if (p == NULL)
		return 0;
	long reaped = 0;
	char line[768];
	while (fgets(line, sizeof(line), p)) {
		if (strstr(line, "module-null-sink") == NULL)
			continue;
		if (!row_names_sink(line, sink_name))
			continue;
		long idx = strtol(line, NULL, 10);
		if (idx <= 0)
			continue;
		if (strstr(line, "fxpw-") == NULL) {
			/* legacy, pre-tagging leftover */
			char cmd[96];
			snprintf(cmd, sizeof(cmd), "pactl unload-module %ld", idx);
			if (system(cmd) == 0)
				reaped++;
			continue;
		}
		long pid = tag_pid_of(line);
		unsigned long long started = tag_start_of(line);
		if (started != 0 && process_alive(pid, started))
			continue;          /* a live sibling instance */
		if (started == 0 && pid == (long)getpid()) {
			/* Pre-starttime tag in a PID namespace: every launch
			 * reuses this PID, so the module is from a previous
			 * incarnation even though /proc now shows it alive. */
		} else if (started == 0 && process_alive(pid, 0)) {
			continue;          /* a live sibling instance */
		}
		char cmd[96];
		snprintf(cmd, sizeof(cmd), "pactl unload-module %ld", idx);
		if (system(cmd) == 0)
			reaped++;
	}
	pclose(p);
	return reaped;
}

/* Remove a module carrying THIS instance's tag. unload_stale_sinks() skips
 * rows whose owning process is alive, so it never removes our own module
 * during a reconnect; without this a failed retry stacks a second sink. */
static void unload_own_sink(FXPW *a)
{
	if (a->instance_tag[0] == '\0')
		return;
	FILE *p = popen("pactl list short modules", "r");
	if (p == NULL)
		return;
	char line[1024];
	while (fgets(line, sizeof(line), p)) {
		if (strstr(line, "module-null-sink") == NULL ||
		    strstr(line, a->instance_tag) == NULL)
			continue;
		long idx = strtol(line, NULL, 10);
		if (idx <= 0)
			continue;
		char cmd[96];
		snprintf(cmd, sizeof(cmd), "pactl unload-module %ld", idx);
		if (system(cmd) == 0) {
			log_info(a, "unloaded own sink module %ld", idx);
			if (a->module_index == idx)
				a->module_index = 0;
		}
	}
	pclose(p);
}

static int spawn_null_sink(FXPW *a)
{
	unload_own_sink(a);
	unload_stale_sinks(a->sink_name, a->instance_tag);

	char cmd[512];
	snprintf(cmd, sizeof(cmd),
		 "pactl load-module module-null-sink sink_name=%s "
		 "sink_properties='device.description=SauceFX (%s)' "
		 "2>/dev/null",
		 a->sink_name, a->instance_tag);

	FILE *p = popen(cmd, "r");
	if (p == NULL)
		return -1;

	char line[128] = "";
	bool got = fgets(line, sizeof(line), p) != NULL;
	pclose(p);
	if (!got)
		return -1;

	char *end = NULL;
	long idx = strtol(line, &end, 10);
	if (line == end || idx <= 0)
		return -1;

	a->module_index = idx;
	log_info(a, "created virtual sink '%s' tagged '%s' (pulse module %ld)",
		 a->sink_name, a->instance_tag, idx);
	return 0;
}

/* ------------------------------------------------------------------ */
/* state machine (runs on the pw loop via timer)                       */

static const spa_pod *stream_format(spa_pod_builder &builder)
{
	struct spa_audio_info_raw info{};
	info.format = SPA_AUDIO_FORMAT_F32;
	info.channels = 2;
	info.rate = 0;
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
	a->render_rate_match.store(nullptr, std::memory_order_release);
	a->render_position.store(nullptr, std::memory_order_release);
	a->render_node_id = 0;
}

static void connect_render(FXPW *a, const std::string &name, uint32_t id)
{
	disconnect_render(a);
	a->render_failed = false;
	a->render_retry_ms = a->clock_ms.load(std::memory_order_relaxed) + 1000.0;
	/* The default is often our own virtual sink. Neither WirePlumber's
	 * default changes nor unplugging a headset may send DSP output there. */
	auto *props = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Playback",
		PW_KEY_NODE_NAME, "saucefx.render",
		PW_KEY_NODE_LATENCY, STREAM_LATENCY,
		PW_KEY_TARGET_OBJECT, name.c_str(),
		"node.dont-move", "true",
		"node.dont-fallback", "true",
		NULL);
	a->render = pw_stream_new(a->core, "SauceFX - render", props);
	if (a->render == nullptr)
		return;
	spa_zero(a->render_listener);
	pw_stream_add_listener(a->render, &a->render_listener, &render_events, a);
	uint8_t pod[1024];
	spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const spa_pod *params[] = {stream_format(builder)};
	a->flush_render.store(true, std::memory_order_release);
	if (pw_stream_connect(a->render, PW_DIRECTION_OUTPUT, id,
		static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
			PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
		params, 1) < 0) {
		disconnect_render(a);
		return;
	}
	a->render_node_id = id;
	a->has_render.store(true, std::memory_order_release);
	log_info(a, "render target: %s (node %u)", name.c_str(), id);
}

static void update_output(FXPW *a)
{
	if (a->capture == nullptr)
		return;
	/* The GUI thread holds output_mutex across its blocking
	 * default/port commands, and this timer shares the PipeWire loop
	 * thread with the audio callbacks; skip the tick instead of ever
	 * making the audio path wait behind a UI command. */
	std::unique_lock<std::mutex> lock(a->output_mutex, std::try_to_lock);
	if (!lock.owns_lock())
		return;
	auto snapshot = a->outputs->snapshot();
	auto &state = a->output_state;
	const auto *target = saucefx::chooseOutput(snapshot, state.preferred_name,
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
		if (id != a->render_node_id || a->render_failed) {
			if (!a->render_failed ||
			    a->clock_ms.load(std::memory_order_relaxed) >= a->render_retry_ms)
				connect_render(a, target->name, id);
		}
		if (a->render_node_id != 0) {
			snprintf(state.active_name, sizeof(state.active_name), "%s", target->name.c_str());
			snprintf(state.active_port, sizeof(state.active_port), "%s", target->activePort.c_str());
		}
		/* A remembered jack can return on the same ALSA sink, or after
		 * a Bluetooth profile switch recreates its sink. */
		std::string port;
		if (target->name == state.preferred_name &&
		    state.preferred_port[0] != '\0' && target->available(state.preferred_port))
			port = state.preferred_port;
		else if (!target->ports.empty() && !target->available(target->activePort)) {
			const saucefx::OutputPort *best = nullptr;
			for (const auto &p : target->ports)
				if (p.available && (best == nullptr || p.priority > best->priority))
					best = &p;
			if (best != nullptr)
				port = best->name;
		}
		if (!port.empty() && port != target->activePort &&
		    a->clock_ms.load(std::memory_order_relaxed) >= a->port_retry_ms) {
			a->outputs->requestPort(target->name, port);
			a->port_retry_ms =
				a->clock_ms.load(std::memory_order_relaxed) + 1000.0;
		}
	}
	if (snapshot.connected &&
	    a->clock_ms.load(std::memory_order_relaxed) >= a->route_retry_ms) {
		if (state.routed && snapshot.defaultSink != a->sink_name) {
			/* An OS headset/default change updates automaticSink. Keep
			 * system streams going through the processor after retargeting. */
			a->outputs->requestDefault(a->sink_name);
			a->route_retry_ms =
				a->clock_ms.load(std::memory_order_relaxed) + 1000.0;
		} else if (!state.routed && a->restore_pending && target != nullptr) {
			a->outputs->requestDefault(target->name);
			a->route_retry_ms =
				a->clock_ms.load(std::memory_order_relaxed) + 1000.0;
			if (snapshot.defaultSink != a->sink_name)
				a->restore_pending = false;
		}
	}
}

static void connect_streams(FXPW *a)
{
	uint8_t pod[1024];
	spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
	const spa_pod *params[] = {stream_format(builder)};

	/* Capture: pinned to the SauceFX sink's monitor. "node.dont-move"
	 * keeps WirePlumber's default metadata ("target.node = -1" = follow
	 * the default) from overriding our target - without it WP drops the
	 * pin and the capture rides whatever the current default is. */
	struct pw_properties *pc = pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_NODE_NAME, "saucefx.capture",
		PW_KEY_NODE_LATENCY, STREAM_LATENCY,
		PW_KEY_STREAM_CAPTURE_SINK, "true",
		PW_KEY_TARGET_OBJECT, a->sink_name,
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

static void timer_tick(FXPW *a, uint64_t expirations)
{
	const double now = a->clock_ms.load(std::memory_order_relaxed) +
			   100.0 * (expirations > 0 ? (double)expirations : 1.0);
	a->clock_ms.store(now, std::memory_order_relaxed);

	switch (a->state.load(std::memory_order_acquire)) {
	case FXPW_STATE_WAIT:
		if (a->sink_node_id != 0) {
			a->state.store(FXPW_STATE_CONNECT, std::memory_order_release);
			connect_streams(a);
		} else if (now > 5000.0) {
			/* Fatal before the pipeline ever ran; during a reconnect the
			 * respawned node can lose the race with a still-starting
			 * audio server, so that case retries with backoff instead. */
			bridge_failure(a, "virtual sink node never appeared");
		}
		break;

	case FXPW_STATE_PREFILL:
		/* Retain the public startup state code, but do not build an audio
		 * prefill. Capture intentionally drops audio until an output exists. */
		if (a->rate.load(std::memory_order_acquire) > 0 || now > 2000.0) {
			a->state.store(FXPW_STATE_RUN, std::memory_order_release);
			a->stats_ms = now;
			/* A session that reaches RUN clears the reconnect backoff:
			 * the next loss should recover quickly, not at the cap. */
			a->reconnect_backoff_ms = 500;
			/* The stream may already have gone PAUSED/STREAMING before
			 * `ready` was raised (state_changed is gated on ready), and
			 * no further state change would ever report it. */
			if (a->capture != nullptr) {
				enum pw_stream_state st = pw_stream_get_state(a->capture, NULL);
				if (st == PW_STREAM_STATE_PAUSED ||
				    st == PW_STREAM_STATE_STREAMING)
					a->connected.store(true, std::memory_order_release);
			}
			{
				std::lock_guard<std::mutex> lk(a->mtx);
				a->ready = true;
			}
			a->cv.notify_all();
			log_info(a, "started (no audio prefill)");
			log_info(a,
				 "ready. Play audio into sink '%s' to hear it "
				 "DSP-processed.", a->sink_name);
		}
		break;

	case FXPW_STATE_RUN:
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

	/* ------------------------------------------------------------------ */

static void session_teardown(FXPW *a)
{
	disconnect_render(a);
	if (a->capture) {
		pw_stream_set_active(a->capture, false);
		pw_stream_destroy(a->capture);
		a->capture = NULL;
	}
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
		std::lock_guard<std::mutex> lk(a->mtx);
		pw_main_loop_destroy(a->loop);
		a->loop = NULL;
	}
	/* Per-session graph state; preferences, DSP and power stay intact. */
	a->sink_node_id = 0;
	a->render_node_id = 0;
	a->render_failed = false;
	a->output_nodes.clear();
	a->rate.store(0, std::memory_order_release);
	a->ch.store(0, std::memory_order_release);
	a->has_render.store(false, std::memory_order_release);
	a->render_rate_match.store(nullptr, std::memory_order_release);
	a->render_position.store(nullptr, std::memory_order_release);
	a->route_retry_ms = 0.0;
	a->port_retry_ms = 0.0;
	a->render_retry_ms = 0.0;
	/* retry_ms is an absolute deadline on clock_ms, which restarts from 0
	 * below; a stale value from the previous session would delay a
	 * still-pending preset push (and the powerOn inside that branch) for
	 * many seconds after a reconnect. Bump session_seq instead of
	 * touching the request: it may be owned by the audio thread or
	 * freed by the GUI thread, neither of which this thread coordinates
	 * with here. dsp_setup() treats a mismatched session as due now. */
	a->session_seq.fetch_add(1, std::memory_order_acq_rel);
	a->clock_ms.store(0.0, std::memory_order_relaxed);
	a->timer = NULL; /* destroyed with the loop */
	a->connected.store(false, std::memory_order_release);
}

static void bridge_thread_main(FXPW *a)
{
	pw_init(NULL, NULL);
	a->reconnect_backoff_ms = 500;

	for (;;) {
		a->reconnect_requested.store(false, std::memory_order_release);
		if (a->state.load(std::memory_order_acquire) != FXPW_STATE_ERROR)
			a->state.store(FXPW_STATE_WAIT, std::memory_order_release);

		a->loop = pw_main_loop_new(NULL);
		a->ctx = pw_context_new(pw_main_loop_get_loop(a->loop), NULL, 0);
		if (a->ctx == NULL) {
			bridge_failure(a, "pw_context_new failed");
		} else if ((a->core = pw_context_connect(a->ctx, NULL, 0)) == NULL) {
			bridge_failure(a, "cannot connect to PipeWire core");
		} else {
			a->registry = pw_core_get_registry(a->core, PW_VERSION_REGISTRY, 0);
			spa_zero(a->registry_listener);
			pw_registry_add_listener(a->registry, &a->registry_listener,
						 &registry_events, a);
			spa_zero(a->core_listener);
			pw_core_add_listener(a->core, &a->core_listener, &core_events, a);
			a->core_listener_added = true;

			/* registry global events only dispatch inside the loop, so
			 * the whole bring-up runs as a state machine on this timer
			 * (100 ms ticks). */
			a->timer = pw_loop_add_timer(pw_main_loop_get_loop(a->loop),
						     [](void *data, uint64_t expirations) {
							     timer_tick((FXPW *)data, expirations);
						     }, a);
			struct timespec iv;
			iv.tv_sec = 0;
			iv.tv_nsec = 100 * 1000 * 1000;
			pw_loop_update_timer(pw_main_loop_get_loop(a->loop), a->timer,
					     &iv, &iv, false);

			log_info(a, "waiting for the '%s' node...", a->sink_name);

			pw_main_loop_run(a->loop);
		}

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
			if (spawn_null_sink(a) == 0)
				break;
			log_info(a, "virtual sink respawn failed; retrying");
			if (a->reconnect_backoff_ms < 4000)
				a->reconnect_backoff_ms *= 2;
		}
		if (a->stop_requested.load(std::memory_order_acquire))
			break;
	}

	pw_deinit();

	{
		std::lock_guard<std::mutex> lk(a->mtx);
		a->ready = true;   /* release a possibly-waiting start() */
	}
	a->cv.notify_all();
}

/* Virtual sink names accepted at the fxpw_start() boundary: 1..cap-1
 * characters from [A-Za-z0-9_.-]. spawn_null_sink() interpolates the
 * name unquoted into the pactl command line it hands to popen(), so
 * anything that could split the shell word or start a second argument
 * is rejected here, before the name is copied or a shell is spawned. */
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

static FXPW *fxpw_start_impl(const char *sink_name, const wchar_t *preset_path,
			     const char *out_name, int make_default,
			     int bypass, int stats, int quiet,
			     char *err, size_t errsz,
			     fxpw_cancel_fn cancel, void *ctx)
{
	FXPW *a;

	/* Value-initialize the C fields and construct the C++ synchronization,
	 * strings and device monitor normally. calloc cannot construct them. */
	a = new (std::nothrow) FXPW{};
	if (a == NULL) {
		if (err) snprintf(err, errsz, "out of memory");
		return NULL;
	}
	/* sink_name reaches the popen()'d pactl command line in
	 * spawn_null_sink() unquoted; reject anything that is not a
	 * single safe shell word before it is copied into the struct. */
	if (sink_name != NULL && !sink_name_is_safe(sink_name, sizeof(a->sink_name))) {
		if (err && errsz > 0)
			snprintf(err, errsz,
				 "invalid sink name: use 1-%zu characters "
				 "from A-Z, a-z, 0-9, '_', '.' or '-'",
				 sizeof(a->sink_name) - 1);
		delete a;
		return NULL;
	}
	snprintf(a->instance_tag, sizeof(a->instance_tag),
		 "fxpw-%d-%llu", (int)getpid(),
		 process_start_time((long)getpid()));
	ring_init(&a->ring);
	snprintf(a->sink_name, sizeof(a->sink_name), "%s",
		 sink_name != NULL ? sink_name : "SauceFX");
	if (out_name != NULL)
		snprintf(a->output_state.preferred_name, sizeof(a->output_state.preferred_name), "%s", out_name);
	a->bypass = bypass != 0;
	a->stats = stats != 0;
	a->quiet = quiet != 0;
	a->power_on.store(true, std::memory_order_relaxed);
	a->power_dirty.store(false, std::memory_order_relaxed);
	a->state.store(FXPW_STATE_WAIT, std::memory_order_release);
	a->make_default = make_default != 0;
	/* Pre-spawn cluster writes (power_on and power_dirty above, the
	 * pending path here): no other thread exists yet and the worker is
	 * created below, so thread-create's happens-before orders them
	 * ahead of every dsp_setup() read. */
	if (preset_path != NULL)
		a->pending_preset_path.assign(preset_path);

	a->dsp = new DfxDsp;
	a->outputs = std::make_unique<saucefx::OutputMonitor>(a->sink_name);
	std::string outputError;
	if (!a->outputs->start(outputError)) {
		if (err && errsz > 0)
			snprintf(err, errsz, "%s", outputError.c_str());
		delete a->dsp;
		delete a;
		return nullptr;
	}
	a->output_state.routed = a->outputs->snapshot().defaultSink == a->sink_name;

	if (spawn_null_sink(a) != 0) {
		if (err) snprintf(err, errsz,
				  "failed to create virtual sink (is pipewire-pulse running?)");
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
	if (!a->pending_preset_path.empty()) {
		DfxPresetSnapshot *startup =
			a->dsp->prefetchPreset(a->pending_preset_path);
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

	a->worker = std::thread(bridge_thread_main, a);

	/* Wait for the pipeline to reach the running state (or fail), polling
	 * the optional cancel hook so a desktop Quit is honoured while this
	 * call blocks (a half-alive audio server can hold it for ~15 s). */
	{
		auto deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds(15);
		std::unique_lock<std::mutex> lk(a->mtx);
		bool cancelled = false;
		while (!a->ready && !a->failed &&
		       std::chrono::steady_clock::now() < deadline) {
			if (cancel != NULL && cancel(ctx)) {
				cancelled = true;
				break;
			}
			a->cv.wait_for(lk, std::chrono::milliseconds(100),
				[&] { return a->ready || a->failed; });
		}
		lk.unlock();
		/* The engine may reach RUN right at the timeout boundary;
		 * re-check after the unlock too, so a late PREFILL tick is
		 * not torn down by a "timed out" failure. set_error locks
		 * the state mutex itself. */
		if (cancelled && !a->ready.load(std::memory_order_acquire)) {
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
	if (a->make_default && fxpw_route_default(a, 1) != 0) {
		if (err && errsz > 0)
			snprintf(err, errsz, "cannot route system audio to SauceFX");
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
	return fxpw_start_impl(sink_name, preset_path, out_name, make_default,
			       bypass, stats, quiet, err, errsz, NULL, NULL);
}

extern "C" FXPW *fxpw_start_cancellable(const char *sink_name,
					const wchar_t *preset_path,
					const char *out_name, int make_default,
					int bypass, int stats, int quiet,
					char *err, size_t errsz,
					fxpw_cancel_fn cancel, void *ctx)
{
	return fxpw_start_impl(sink_name, preset_path, out_name, make_default,
			       bypass, stats, quiet, err, errsz, cancel, ctx);
}

extern "C" void fxpw_stop(FXPW *h)
{
	if (h == NULL)
		return;

	{
		std::lock_guard<std::mutex> lk(h->mtx);
		h->stop_requested.store(true, std::memory_order_release);
		if (h->loop != nullptr)
			pw_main_loop_quit(h->loop);
	}
	h->cv.notify_all();
	if (h->worker.joinable())
		h->worker.join();
	/* Persist any deferred registry writes and stop the shim flusher
	 * thread now that the audio callback can no longer run. */
	regShimFlushAndJoin();
	/* Restore a still-connected device, not a stale Bluetooth sink name.
	 * A default the user picked mid-session stays untouched; the fallback
	 * check covers the case where PulseAudio already moved the default to
	 * auto_null after a sink loss, which would otherwise leave the system
	 * on Dummy Output after SauceFX exits. */
	auto snapshot = h->outputs->snapshot();
	if (h->output_state.routed &&
	    (snapshot.defaultSink == h->sink_name ||
	     strncmp(snapshot.defaultSink.c_str(), "auto_null", 9) == 0))
		if (const auto *target = saucefx::chooseOutput(snapshot,
			h->output_state.preferred_name, h->output_state.preferred_port))
			h->outputs->setDefault(target->name);

	if (h->module_index > 0) {
		/* Only unload if the module row still carries OUR tag:
		 * pulse module indexes are reused, so a blind unload can
		 * nuke a live sibling's sink. */
		bool ours = false;
		char cmd[128];
		snprintf(cmd, sizeof(cmd), "pactl list short modules");
		FILE *p = popen(cmd, "r");
		if (p != NULL) {
			char line[1024];
			while (fgets(line, sizeof(line), p)) {
				if (strtol(line, NULL, 10) == h->module_index &&
				    strstr(line, "module-null-sink") != NULL &&
				    h->instance_tag[0] != '\0' &&
				    strstr(line, h->instance_tag) != NULL) {
					ours = true;
					break;
				}
			}
			pclose(p);
		}
		if (ours) {
			snprintf(cmd, sizeof(cmd),
				 "pactl unload-module %ld", h->module_index);
			(void)!system(cmd);
			log_info(h, "virtual sink unloaded");
		} else {
			log_info(h, "sink module %ld no longer ours; not unloading",
				 h->module_index);
		}
	}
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
	/* Non-RT refresh before the preset apply: the DSP reads hot keys
	 * through the mirror, so pick up any external registry edits first. */
	regShimSyncHotMirror();

	/* Release requests the audio worker retired since the last call,
	 * on this caller thread. */
	free_retired_preset_requests(h);

	/* Read and parse the .fac here, on the caller thread: the RT path
	 * only installs this immutable snapshot, never the file. */
	std::wstring local(path);
	DfxPresetSnapshot *snapshot = h->dsp->prefetchPreset(local);

	bool inited;
	{
		std::lock_guard<std::mutex> lk(h->preset_mtx);
		h->pending_preset_path.assign(path);
		inited = h->dsp_inited.load(std::memory_order_acquire);
	}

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
	unsigned long epoch =
		h->preset_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
	PresetRequest *superseded =
		h->pending_preset_request.exchange(NULL, std::memory_order_acq_rel);
	free_preset_request(h, superseded);

	if (inited) {
		/* The engine is already running in the normal GUI case. Applying
		 * the preset now is enough; leaving a request queued would make
		 * dsp_setup() push the preset a second time on the next buffer
		 * and overwrite restored session values. Only queue when the
		 * immediate apply did not land. */
		int rc = push_preset(h, snapshot);
		if (rc != 0) {
			/* Busy or failed: hand the parsed snapshot to the audio
			 * worker (no file I/O there) to retry on a 500 ms
			 * cadence. */
			PresetRequest *req = new (std::nothrow) PresetRequest{
				snapshot, epoch,
				h->session_seq.load(std::memory_order_acquire), 0,
				h->clock_ms.load(std::memory_order_relaxed) + 500.0
			};
			if (req == NULL) {
				h->dsp->freePresetSnapshot(snapshot);
				invalidate_gate(h);
				return -1;
			}
			PresetRequest *replaced =
				h->pending_preset_request.exchange(
					req, std::memory_order_acq_rel);
			free_preset_request(h, replaced);
		} else {
			h->dsp->freePresetSnapshot(snapshot);
		}
		invalidate_gate(h);
		return rc;
	}

	/* Not initialized yet: try immediately (the call no-ops engine-side
	 * when not ready). If it applied, do not queue the same snapshot --
	 * dsp_setup() would apply it a second time. Otherwise leave the
	 * parsed snapshot queued for the next buffer without file access. */
	int rc = push_preset(h, snapshot);
	if (rc == 0) {
		h->dsp->freePresetSnapshot(snapshot);
		invalidate_gate(h);
		return 0;
	}
	PresetRequest *req = new (std::nothrow) PresetRequest{
		snapshot, epoch, h->session_seq.load(std::memory_order_acquire), 0,
		h->clock_ms.load(std::memory_order_relaxed)
	};
	if (req == NULL) {
		h->dsp->freePresetSnapshot(snapshot);
		invalidate_gate(h);
		return -1;
	}
	PresetRequest *replaced =
		h->pending_preset_request.exchange(req, std::memory_order_acq_rel);
	free_preset_request(h, replaced);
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
	if (h == NULL || effect < 0 || effect >= (int)DfxDsp::Effect::NumEffects)
		return;
	regShimSyncHotMirror();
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
	if (h == NULL)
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
		/* getPresetInfo frees a stack-garbage handle when a file does not
		 * parse (upstream leaves its out-parameter uninitialized on the
		 * failure paths). Gate on the CLASS1 header here — implemented
		 * inline because upstream's own valsCheckFileType() closes its
		 * stream twice for exactly the valid CLASS1 files we would feed
		 * it (Valsfile.cpp). The Rust scan already rejects structurally
		 * invalid files, so this is the second gate. */
		char header_path[1024];
		if (wcstombs(header_path, path, sizeof(header_path) - 1) != (size_t)-1) {
			header_path[sizeof(header_path) - 1] = '\0';
			FILE *header = fopen(header_path, "r");
			if (header != NULL) {
				char first_line[16] = "";
				const char *read = fgets(first_line, sizeof(first_line), header);
				fclose(header);
				if (read != NULL && strncmp(first_line, "CLASS1", 6) == 0) {
					DfxPreset info = h->dsp->getPresetInfo(path);
					if (!info.name.empty()) {
						size_t n = wcstombs(out, info.name.c_str(), outsz - 1);
						if (n != (size_t)-1) {
							out[n] = '\0';
							return 0;
						}
					}
				}
			}
		}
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
	if (h == NULL)
		return -1;
	std::lock_guard<std::mutex> lock(h->output_mutex);
	auto snapshot = h->outputs->snapshot();
	if (on != 0) {
		bool ok = snapshot.defaultSink == h->sink_name ||
			  h->outputs->setDefault(h->sink_name);
		/* Remember the intent even when setDefault fails during an
		 * outage: the reconnect re-asserts the default from this flag. */
		h->output_state.routed = 1;
		h->restore_pending = false;
		return ok ? 0 : -1;
	}
	const auto *target = saucefx::chooseOutput(snapshot,
		h->output_state.preferred_name, h->output_state.preferred_port);
	bool ok = target == nullptr || snapshot.defaultSink == target->name ||
		  h->outputs->setDefault(target->name);
	h->output_state.routed = 0;
	h->restore_pending = target == nullptr;
	return ok ? 0 : -1;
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

extern "C" size_t fxpw_get_outputs(FXPW *h, FXPWOutput *outputs, size_t capacity)
{
	if (h == nullptr)
		return 0;
	auto snapshot = h->outputs->snapshot();
	size_t count = 0;
	for (const auto &device : snapshot.devices) {
		auto add = [&](const saucefx::OutputPort *port) {
			if (outputs != nullptr && count < capacity) {
				auto &entry = outputs[count];
				entry = {};
				snprintf(entry.name, sizeof(entry.name), "%s", device.name.c_str());
				snprintf(entry.description, sizeof(entry.description), "%s", device.description.c_str());
				entry.available = snapshot.connected && (port == nullptr || port->available);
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
}

extern "C" int fxpw_set_output(FXPW *h, const char *name, const char *port)
{
	if (h == nullptr)
		return -1;
	std::string wanted = name != nullptr ? name : "";
	std::string wantedPort = port != nullptr ? port : "";
	if (wanted == h->sink_name || wanted == "SauceFX" || wanted == "auto_null" ||
	    wanted.find_first_of("\r\n") != std::string::npos ||
	    wantedPort.find_first_of("\r\n") != std::string::npos ||
	    wanted.size() >= sizeof(h->output_state.preferred_name) ||
	    wantedPort.size() >= sizeof(h->output_state.preferred_port))
		return -1;
	if (wanted.empty())
		wantedPort.clear();
	std::lock_guard<std::mutex> lock(h->output_mutex);
	auto snapshot = h->outputs->snapshot();
	for (const auto &device : snapshot.devices)
		if (device.name == wanted && !wantedPort.empty() &&
		    device.available(wantedPort) && device.activePort != wantedPort)
			if (!h->outputs->setPort(wanted, wantedPort))
				return -1;
	snprintf(h->output_state.preferred_name, sizeof(h->output_state.preferred_name), "%s", wanted.c_str());
	snprintf(h->output_state.preferred_port, sizeof(h->output_state.preferred_port), "%s", wantedPort.c_str());
	return 0;
}

extern "C" void fxpw_get_spectrum(FXPW *h, float *bands, int count)
{
	if (bands == NULL || count <= 0)
		return;
	if (h == NULL)
	{
		for (int i = 0; i < count; i++)
			bands[i] = 0.0f;
		return;
	}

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
