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

/* Non-RT refresh: stat() the store like loadStore() and re-read every
 * mirrored slot. Never call from the RT audio thread. */
void regShimSyncHotMirror(void);

/* Mark the calling thread as the real-time audio thread. */
void regShimSetRtThread(int on);

/* Number of storeMutex() acquisitions made by RT-marked threads. */
unsigned long long regShimRtLockCount(void);
void regShimResetRtLockCount(void);

/* Introspection for tests: slot count and suffix match for a full key. */
int regShimHotKeyCount(void);
int regShimIsHotKey(const wchar_t *key);

#ifdef __cplusplus
}
#endif

#endif /* REG_LINUX_SHIM_H */
