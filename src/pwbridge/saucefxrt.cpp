/*
 * saucefxrt - CLI wrapper around the fxpw real-time bridge.
 *
 * The pipeline itself lives in fxpw.cpp (shared with the GUI front-end);
 * this tool is for the terminal: play audio into the "SauceFX" virtual
 * sink and it comes out of your speakers DSP-processed. Ctrl-C stops.
 */
#include "fxpw.h"
#include "gap_events.h"

#include <inttypes.h>

#include <locale.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

#include <pthread.h>

#include <memory>
#include <new>

/* Aggregate snapshot before shutdown, not an event position. */
struct GapSnapshot {
	unsigned long long underrun_max_shortfall = 0;
	unsigned long long underrun_last_capture_age_frames = 0;
	unsigned long long underrun_max_capture_age_frames = 0;
	unsigned long long underrun_last_capture_age_ms = 0;
	unsigned long long underrun_max_capture_age_ms = 0;
	unsigned long long invalid_empty = 0;
	unsigned long long invalid_corrupted = 0;
	unsigned long long discard_stale_events = 0;
	unsigned long long discard_stale_frames = 0;
	unsigned long long trim_backlog_events = 0;
	unsigned long long trim_backlog_frames = 0;
	unsigned long long discard_before_events = 0;
	unsigned long long discard_before_frames = 0;
	unsigned long long ring_flush_events = 0;
	unsigned long long ring_flush_frames = 0;
	unsigned long long invalidate_events = 0;
	unsigned long long consuming_skips = 0;
};

static void read_gap_snapshot(FXPW *pw, GapSnapshot &g)
{
	fxpw_get_gap_stats(pw, &g.underrun_max_shortfall,
			   &g.underrun_last_capture_age_frames,
			   &g.underrun_max_capture_age_frames,
			   &g.underrun_last_capture_age_ms, &g.underrun_max_capture_age_ms,
			   &g.invalid_empty, &g.invalid_corrupted,
			   &g.discard_stale_events, &g.discard_stale_frames,
			   &g.trim_backlog_events, &g.trim_backlog_frames,
			   &g.discard_before_events, &g.discard_before_frames,
			   &g.ring_flush_events, &g.ring_flush_frames,
			   &g.invalidate_events, &g.consuming_skips);
}

// One bounded batch per source; use mono_ns, not print order, across sources.
static void drain_queue(saucefx::GapQueue &queue, const char *source,
			saucefx::GapCount start)
{
	saucefx::GapEvent e;
	for (unsigned i = 0; i < saucefx::GapQueue::capacity && queue.pop(e); ++i) {
		fprintf(stderr, "saucefxrt gap: source=%s event=%s mono_ns=%" PRIu64
			" t_ns=%" PRIu64 " observed=%" PRIu64 " enqueued=%" PRIu64
			" render=%" PRIu64 " frames=%" PRIu64 "\n",
			source, e.kind, e.ns, e.ns - start, e.observed, e.enqueued,
			e.rendered, e.frames);
	}
}

static void drain_trace(saucefx::GapTrace &trace, saucefx::GapCount start)
{
	drain_queue(trace.capture, "capture", start);
	drain_queue(trace.render, "render", start);
	drain_queue(trace.control, "control", start);
}

// Called only after all producers have stopped, including teardown flushes.
static void finish_trace(saucefx::GapTrace &trace, saucefx::GapCount start)
{
	drain_trace(trace, start);
	fprintf(stderr, "saucefxrt trace: observed=%" PRIu64 " enqueued=%" PRIu64
		" render=%" PRIu64 " lost_capture=%" PRIu64 " lost_render=%" PRIu64
		" lost_control=%" PRIu64 "\n", trace.observed.load(), trace.enqueued.load(),
		trace.rendered.load(), trace.capture.lost.load(), trace.render.lost.load(),
		trace.control.lost.load());
}

/* Signals stay blocked throughout startup. If the engine wins the race,
 * sigwait below can still consume the pending shutdown request. */
static int shutdown_pending(void *)
{
	sigset_t pending;
	return sigpending(&pending) == 0 &&
	       (sigismember(&pending, SIGINT) == 1 || sigismember(&pending, SIGTERM) == 1);
}

static void usage(void)
{
	fprintf(stderr,
		"usage: saucefxrt [options]\n"
		"  --preset FILE   load a .fac preset at startup\n"
		"  --out NAME      render to this sink's node.name (default: system default)\n"
		"  --sink-name N   virtual sink name (default: SauceFX)\n"
		"  --default       make the virtual sink the system default\n"
		"                  (previous default restored on exit)\n"
		"  --bypass        route audio through the engine with effects off\n"
		"  --stats         capture level/ring stats and timestamped gap events\n"
		"  --quiet         less logging\n");
}

int main(int argc, char **argv)
{
	/* mbstowcs() for --preset is locale-dependent: under the
	 * default C locale, non-ASCII paths fail to convert. Adopt
	 * the user's locale, exactly like the Rust GUI host does. */
	setlocale(LC_CTYPE, "");

	const char *sink_name = NULL;
	const char *out_name = NULL;
	wchar_t preset_path[1024];
	int have_preset = 0;
	int make_default = 0, bypass = 0, stats = 0, quiet = 0;
	char err[192] = "";

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--preset") && i + 1 < argc) {
			constexpr size_t capacity = sizeof(preset_path) / sizeof(preset_path[0]);
			size_t n = mbstowcs(preset_path, argv[++i], capacity);
			if (n == (size_t)-1) {
				fprintf(stderr,
					"saucefxrt: --preset: cannot convert the path "
					"in the current locale\n");
				return 2;
			}
			if (n == capacity) {
				fprintf(stderr, "saucefxrt: --preset: path is too long\n");
				return 2;
			}
			have_preset = 1;
		} else if (!strcmp(argv[i], "--out") && i + 1 < argc) {
			out_name = argv[++i];
		} else if (!strcmp(argv[i], "--sink-name") && i + 1 < argc) {
			sink_name = argv[++i];
		} else if (!strcmp(argv[i], "--default")) {
			make_default = 1;
		} else if (!strcmp(argv[i], "--bypass")) {
			bypass = 1;
		} else if (!strcmp(argv[i], "--stats")) {
			stats = 1;
		} else if (!strcmp(argv[i], "--quiet")) {
			quiet = 1;
		} else {
			usage();
			return 2;
		}
	}

	/* Block termination signals on all threads; main waits synchronously. */
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGINT);
	sigaddset(&sigs, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &sigs, NULL);

	std::unique_ptr<saucefx::GapTrace> trace;
	if (stats) {
		trace.reset(new (std::nothrow) saucefx::GapTrace{});
		if (!trace) {
			fprintf(stderr, "saucefxrt: cannot allocate gap trace\n");
			return 1;
		}
	}
	const auto take_start = saucefx::gap_now_ns();
	FXPW *pw = saucefx::start_with_trace(sink_name, have_preset ? preset_path : NULL,
		out_name, make_default, bypass, stats, quiet,
		err, sizeof(err), shutdown_pending, nullptr, trace.get());
	if (pw == NULL) {
		if (trace)
			finish_trace(*trace, take_start);
		if (shutdown_pending(nullptr))
			return 0;
		fprintf(stderr, "saucefxrt: %s\n", err);
		return 1;
	}

	int sig = 0;
	if (trace) {
		const timespec timeout{0, 50000000};
		do {
			drain_trace(*trace, take_start);
			sig = sigtimedwait(&sigs, nullptr, &timeout);
		} while (sig < 0 && (errno == EAGAIN || errno == EINTR));
	} else {
		sigwait(&sigs, &sig);
	}
	if (!quiet)
		fprintf(stderr, "saucefxrt: signal %d, stopping\n", sig);

	long long frames, dropped, underruns;
	int rate, ch, state, ring_fr;
	fxpw_get_stats(pw, &frames, &dropped, &underruns, &rate, &ch,
		       &state, &ring_fr);
	fprintf(stderr, "\nsaucefxrt: done.\n");
	fprintf(stderr, "  frames enqueued  : %lld (%.1f s @ %d Hz)\n",
		frames, rate > 0 ? frames / (double)rate : 0.0, rate);
	fprintf(stderr, "  frames dropped   : %lld\n", dropped);
	fprintf(stderr, "  underruns        : %lld\n", underruns);
	{
		GapSnapshot gap;
		read_gap_snapshot(pw, gap);
		fprintf(stderr,
			"  gap totals before stop : invalid empty=%llu corrupted=%llu "
			"discard_stale=%llu/%llu trim=%llu/%llu discard_before=%llu/%llu "
			"flush=%llu/%llu invalidate=%llu consuming_skips=%llu "
			"underrun_max_shortfall=%llu capture_age max=%llu fr / %llu ms\n",
			gap.invalid_empty,
			gap.invalid_corrupted, gap.discard_stale_events,
			gap.discard_stale_frames, gap.trim_backlog_events,
			gap.trim_backlog_frames, gap.discard_before_events,
			gap.discard_before_frames, gap.ring_flush_events,
			gap.ring_flush_frames, gap.invalidate_events, gap.consuming_skips,
			gap.underrun_max_shortfall, gap.underrun_max_capture_age_frames,
			gap.underrun_max_capture_age_ms);
	}

	fxpw_stop(pw);
	if (trace)
		finish_trace(*trace, take_start);
	return 0;
}
