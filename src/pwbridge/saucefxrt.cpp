/*
 * saucefxrt - CLI wrapper around the fxpw real-time bridge.
 *
 * The pipeline itself lives in fxpw.cpp (shared with the GUI front-end);
 * this tool is for the terminal: play audio into the "SauceFX" virtual
 * sink and it comes out of your speakers DSP-processed. Ctrl-C stops.
 */
#include "fxpw.h"

#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

#include <pthread.h>

#include <atomic>
#include <chrono>
#include <thread>

/* Take-local gap snapshot: one fxpw_get_gap_stats() read, tagged with
 * the frames captured since start and the wall-clock ms since start,
 * so a silent/empty event can be joined to a recheck failure. */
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
	long long frames = 0;
	long long underruns = 0;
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
	long long dropped = 0;
	int rate = 0, ch = 0, state = 0, ring_frames = 0;
	fxpw_get_stats(pw, &g.frames, &dropped, &g.underruns, &rate, &ch, &state,
		       &ring_frames);
}

static bool gap_changed(const GapSnapshot &a, const GapSnapshot &b)
{
	return a.underruns != b.underruns || a.invalid_empty != b.invalid_empty ||
	       a.invalid_corrupted != b.invalid_corrupted ||
	       a.discard_stale_events != b.discard_stale_events ||
	       a.trim_backlog_events != b.trim_backlog_events ||
	       a.discard_before_events != b.discard_before_events ||
	       a.ring_flush_events != b.ring_flush_events ||
	       a.invalidate_events != b.invalidate_events ||
	       a.consuming_skips != b.consuming_skips;
}

static long long elapsed_ms(std::chrono::steady_clock::time_point start)
{
	return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - start)
		.count();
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
		"  --stats         per-buffer capture level/ring stats\n"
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

	/* Block SIGINT/SIGTERM everywhere so sigwait() is the only
	 * receiver; then hand the pipeline over to the fxpw worker. */
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGINT);
	sigaddset(&sigs, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &sigs, NULL);

	const auto take_start = std::chrono::steady_clock::now();
	FXPW *pw = fxpw_start_cancellable(sink_name, have_preset ? preset_path : NULL,
		out_name, make_default, bypass, stats, quiet,
		err, sizeof(err), shutdown_pending, nullptr);
	if (pw == NULL) {
		if (shutdown_pending(nullptr))
			return 0;
		fprintf(stderr, "saucefxrt: %s\n", err);
		return 1;
	}

	/* --stats only: poll the gap counters so a silent/empty event is
	 * printed with its take-local frame and wall-clock, instead of
	 * waiting for the final summary. Reads relaxed atomics only. */
	std::atomic<bool> gap_stop{false};
	std::thread gap_poller;
	if (stats) {
		gap_poller = std::thread([&] {
			GapSnapshot prev;
			read_gap_snapshot(pw, prev);
			while (!gap_stop.load(std::memory_order_relaxed)) {
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
				if (gap_stop.load(std::memory_order_relaxed))
					break;
				GapSnapshot now;
				read_gap_snapshot(pw, now);
				if (gap_changed(prev, now)) {
					fprintf(stderr,
						"saucefxrt gap: frame=%lld t=%lldms underruns=%lld "
						"invalid_empty=%llu invalid_corrupted=%llu "
						"discard_stale=%llu/%llu trim=%llu/%llu "
						"discard_before=%llu/%llu flush=%llu/%llu "
						"invalidate=%llu consuming_skips=%llu "
						"underrun_max_shortfall=%llu "
						"capture_age=%llu fr / %llu ms (max %llu fr / %llu ms)\n",
						now.frames, elapsed_ms(take_start), now.underruns,
						now.invalid_empty, now.invalid_corrupted,
						now.discard_stale_events, now.discard_stale_frames,
						now.trim_backlog_events, now.trim_backlog_frames,
						now.discard_before_events, now.discard_before_frames,
						now.ring_flush_events, now.ring_flush_frames,
						now.invalidate_events, now.consuming_skips,
						now.underrun_max_shortfall,
						now.underrun_last_capture_age_frames,
						now.underrun_last_capture_age_ms,
						now.underrun_max_capture_age_frames,
						now.underrun_max_capture_age_ms);
				}
				prev = now;
			}
		});
	}

	int sig = 0;
	sigwait(&sigs, &sig);
	gap_stop.store(true, std::memory_order_relaxed);
	if (gap_poller.joinable())
		gap_poller.join();
	if (!quiet)
		fprintf(stderr, "saucefxrt: signal %d, stopping\n", sig);

	long long frames, dropped, underruns;
	int rate, ch, state, ring_fr;
	fxpw_get_stats(pw, &frames, &dropped, &underruns, &rate, &ch,
		       &state, &ring_fr);
	fprintf(stderr, "\nsaucefxrt: done.\n");
	fprintf(stderr, "  frames processed : %lld (%.1f s @ %d Hz)\n",
		frames, rate > 0 ? frames / (double)rate : 0.0, rate);
	fprintf(stderr, "  frames dropped   : %lld\n", dropped);
	fprintf(stderr, "  underruns        : %lld\n", underruns);
	{
		GapSnapshot gap;
		read_gap_snapshot(pw, gap);
		fprintf(stderr,
			"  gap (frame=%lld t=%lldms) : invalid empty=%llu corrupted=%llu "
			"discard_stale=%llu/%llu trim=%llu/%llu discard_before=%llu/%llu "
			"flush=%llu/%llu invalidate=%llu consuming_skips=%llu "
			"underrun_max_shortfall=%llu capture_age max=%llu fr / %llu ms\n",
			gap.frames, elapsed_ms(take_start), gap.invalid_empty,
			gap.invalid_corrupted, gap.discard_stale_events,
			gap.discard_stale_frames, gap.trim_backlog_events,
			gap.trim_backlog_frames, gap.discard_before_events,
			gap.discard_before_frames, gap.ring_flush_events,
			gap.ring_flush_frames, gap.invalidate_events, gap.consuming_skips,
			gap.underrun_max_shortfall, gap.underrun_max_capture_age_frames,
			gap.underrun_max_capture_age_ms);
	}

	fxpw_stop(pw);
	return 0;
}
