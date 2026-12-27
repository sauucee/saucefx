/*
 * Test/diagnostic hooks for the Linux registry shim (reg_linux.cpp).
 * Phase 1 of issue #45: lock-free hot-key mirror for the RT audio path.
 */
#ifndef REG_LINUX_SHIM_H
#define REG_LINUX_SHIM_H

#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Prime the hot-key mirror from the current store file (idempotent, takes
 * storeMutex). Normally lazy-primed on the first non-RT registry access;
 * exposed so startup code / tests can force it before audio begins. */
void regShimPrimeHotMirror(void);

/* Parsed dfxTunedTrackPlaying after priming, including pending edits.
 * No string conversions, disk access or locks in the audio callback. */
int regShimTunedTrackPlaying(void);

/* Parsed EQ controls for the audio thread, including pending edits.
 * Band numbers are one-based. Preserve the full-precision live gain when
 * it already matches the saved two-decimal representation. */
int regShimEqOn(void);
float regShimEqBand(int band, float current);

/* Non-RT refresh: stat() the store like loadStore() and re-read every
 * mirrored slot. Never call from the RT audio thread. */
void regShimSyncHotMirror(void);

/* Non-RT, same-thread scopes, nestable across Rust and C++ callers.
 * The first begin refreshes the mirror, the last end drains the batch. */
void regShimBeginWriteBatch(void);
void regShimEndWriteBatch(void);

/* Mark the calling thread as the real-time audio thread. */
void regShimSetRtThread(int on);

/* Number of storeMutex() acquisitions made by RT-marked threads. */
unsigned long long regShimRtLockCount(void);
void regShimResetRtLockCount(void);

/* Phase 2: force a synchronous coalesced drain of all deferred RT writes
 * (one file rewrite under storeMutex). Non-RT callers only; tests and
 * fxpw shutdown use it. */
void regShimFlush(void);

/* Stop the flusher thread and perform a final drain so shutdown is durable.
 * Call after the audio worker has joined (non-RT); idempotent. */
void regShimFlushAndJoin(void);

/* Introspection for tests: slot count and suffix match for a full key. */
int regShimHotKeyCount(void);
int regShimIsHotKey(const wchar_t *key);

#ifdef __cplusplus
}

/* Group a non-RT preset's canonical control writes. Their live values are
 * available immediately. The outermost scope flushes before returning and
 * leaves any failed writes queued for the normal background retry. */
class RegShimWriteBatch {
public:
	RegShimWriteBatch() { regShimBeginWriteBatch(); }
	~RegShimWriteBatch() { regShimEndWriteBatch(); }
	RegShimWriteBatch(const RegShimWriteBatch &) = delete;
	RegShimWriteBatch &operator=(const RegShimWriteBatch &) = delete;
};
#endif

#endif /* REG_LINUX_SHIM_H */
