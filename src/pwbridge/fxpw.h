/*
 * fxpw - SauceFX real-time PipeWire bridge, library form.
 *
 * Embeds the PipeWire pipeline (virtual "SauceFX" null sink -> monitor
 * capture -> DfxDsp float path -> render stream) so both the saucefxrt
 * CLI and desktop app drive the identical engine/pipeline code.
 *
 * Threading: fxpw_start() runs the PipeWire loop (and the processAudio
 * callbacks) on its own worker thread. The fxpw_* control calls are meant
 * to be made from the caller's GUI thread, exactly like the
 * Windows app (FxController mutates DfxDsp from the message thread while
 * AudioPassthru processes concurrently). Do not call fxpw_* concurrently
 * from two threads; do not call fxpw_stop twice.
 */
#ifndef FXPW_H
#define FXPW_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct FXPW FXPW;

/*
 * Bring up the virtual sink and the pw streams, then run forever until
 * fxpw_stop(). Blocks until the pipeline has actually started (or failed)
 * so callers receive the same bundled errors the CLI did. sink_name may
 * be NULL ("SauceFX"); preset_path may be NULL (no preset; engine runs in
 * its fresh registry state). Returns NULL on failure with err filled.
 */
FXPW *fxpw_start(const char *sink_name, const wchar_t *preset_path,
		 const char *out_name,
		 int make_default, int bypass, int stats, int quiet,
		 char *err, size_t errsz);

typedef int (*fxpw_cancel_fn)(void *ctx);

/* Like fxpw_start, but polls cancel(ctx) about every 100 ms while waiting
 * for the pipeline; a non-zero return aborts startup with "startup
 * cancelled" and cleans up before returning NULL. */
FXPW *fxpw_start_cancellable(const char *sink_name, const wchar_t *preset_path,
			     const char *out_name,
			     int make_default, int bypass, int stats, int quiet,
			     char *err, size_t errsz,
			     fxpw_cancel_fn cancel, void *ctx);

/* Clean shutdown: joins the worker, unloads the sink module, restores
 * the default sink if it was switched. */
void fxpw_stop(FXPW *h);

/* Engine control. effect indices follow DfxDsp::Effect (0..4). Value
 * scale is the UI's 0..10 like the Windows GUI (pushed *10 internally). */
/* Load and apply a preset. 0 = ok. On a prefetch/parse failure returns -1,
 * leaves the previous preset active, logs once, and queues nothing; call
 * again (e.g. after the file appears) to recover. The .fac is read on the
 * calling thread, never on the audio path. */
int fxpw_load_preset(FXPW *h, const wchar_t *path);   /* 0 = ok */
void fxpw_set_power(FXPW *h, int on);
int fxpw_get_power(FXPW *h);
void fxpw_set_effect_value(FXPW *h, int effect, float value);
float fxpw_get_effect_value(FXPW *h, int effect);

/* EQ band accessors (bands go 0..getNumEqBands()-1). */
int fxpw_get_num_eq_bands(FXPW *h);
float fxpw_get_eq_band_freq(FXPW *h, int band);
float fxpw_get_eq_band_boostcut(FXPW *h, int band);
void fxpw_set_eq_band(FXPW *h, int band, float freq, float gain);

/* Preset display name from a .fac file (for list boxes). Returns 0 ok. */
int fxpw_preset_name(FXPW *h, const wchar_t *path, char *out, size_t outsz);

/* Write the current live engine state as <name>.fac into directory dir.
 * (The engine appends the .fac suffix itself.) Returns 0 ok. */
int fxpw_save_preset(FXPW *h, const wchar_t *name, const wchar_t *dir);

/* Route the system default output into the virtual sink (on=1), or restore
 * the selected available physical output (on=0). Requests are asynchronous.
 * A disconnected server returns -1 and the preference is retried. */
int fxpw_route_default(FXPW *h, int on);
int fxpw_is_routed_default(FXPW *h);
/* Nonzero while awaiting the selected port/default or a routed render connection. */
int fxpw_output_pending(FXPW *h);

/* 1 while the capture stream is attached to the virtual sink. Drops to 0
 * while the worker reconnects after an audio-server restart. */
int fxpw_is_connected(FXPW *h);

/* Live physical outputs. Analog jacks are ports of one sink; USB/Bluetooth
 * devices usually have their own sink. Names, not transient numeric IDs, are
 * used for saved selections. Entries with available=0 may be shown disabled. */
typedef struct {
	char name[512];
	char description[512];
	char port[256];
	char port_description[512];
	int available;
} FXPWOutput;

typedef struct {
	char preferred_name[512]; /* empty means automatic */
	char preferred_port[256];
	char active_name[512];
	char active_port[256];
	int routed;
} FXPWOutputState;

/* Single GUI consumer. Returns 1 once at startup and after device or
 * preference changes. Call before reading outputs so a concurrent change
 * during the read leaves another refresh pending. */
int fxpw_take_outputs_changed(FXPW *h);

/* Returns total entry count; copies at most capacity entries to outputs. */
size_t fxpw_get_outputs(FXPW *h, FXPWOutput *outputs, size_t capacity);
void fxpw_get_output_state(FXPW *h, FXPWOutputState *state);
/* Empty name selects automatic output. A saved, currently missing device is
 * remembered while another connected device is used until it returns. */
int fxpw_set_output(FXPW *h, const char *name, const char *port);

/* Cheap playback check for an idle view. Does not start the analyzer. */
int fxpw_spectrum_active(FXPW *h);

/* Spectrum analyzer values from the engine (per band), like the GUI
 * visualizer on Windows. bands gets 'count' floats (linear magnitude).
 * Repeated reads keep the analyzer running. The first read after a long
 * pause can return silence until new samples arrive. */
void fxpw_get_spectrum(FXPW *h, float *bands, int count);

/* Pipeline counters for status displays. */
void fxpw_get_stats(FXPW *h, long long *frames, long long *dropped,
		    long long *underruns, int *rate, int *channels,
		    int *state, int *ring_frames);

/* Gap diagnostics: relaxed-atomic counters recorded on the audio thread
 * (never via log_info, which is inert when quiet). Any out-pointer may be
 * NULL. Capture-age fields are only set once a capture push has been seen.
 * Capture stall vs render-side discard vs consuming-flag skip is read off
 * as: underrun with large capture-age = capture stalled; underrun with
 * small capture-age plus discard_* = render-side loss; consuming_skips
 * counts render blocks dropped because capture held the ring. */
void fxpw_get_gap_stats(FXPW *h,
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
			unsigned long long *consuming_skips);

/* state codes returned via *state in fxpw_get_stats() */
#define FXPW_STATE_ERROR    0
#define FXPW_STATE_WAIT     1
#define FXPW_STATE_CONNECT  2
#define FXPW_STATE_PREFILL  3
#define FXPW_STATE_RUN      4
#define FXPW_STATE_RECONNECT 5 /* audio server connection lost; recovering */

#ifdef __cplusplus
}
#endif

#endif /* FXPW_H */
