/*
 * SauceFX Linux app. File-backed POSIX replacement for the
 * Windows registry layer (audiopassthru/src/reg/*, which is Win32-only).
 *
 * Surveyed 2026-10: the DSP core only ever calls regReadKey_Wide() and
 * regCreateKey_Wide(). The other reg.h functions are provided so the
 * library links, but they stay simple by design.
 *
 * Storage: $FXSOUND_REG_FILE, else $XDG_STATE_HOME, else $HOME in
 * ".local/state/saucefx/registry.txt". One "root\\key\t value" line per
 * entry, UTF-8 encoded. Survives restarts; behaves like HKCU.
 */

#include "reg.h"
#include "codedefs.h"

#include "reg_linux.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <errno.h>
#include <cstdio>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <time.h>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

struct RegEntry {
	std::wstring key;
	std::wstring value;
};

std::wstring regFile()
{
	const char *env = getenv("FXSOUND_REG_FILE");
	if (env != NULL)
		return std::wstring(env, env + strlen(env));

	std::string dir;
	env = getenv("XDG_STATE_HOME");
	if (env != NULL)
		dir = env;
	else {
		env = getenv("HOME");
		dir = (env != NULL) ? env : ".";
		dir += "/.local/state";
	}
	return std::wstring(dir.begin(), dir.end()) + L"/saucefx/registry.txt";
}

bool readStore(const std::wstring &path, std::vector<RegEntry> *entries)
{
	std::ifstream in(std::string(path.begin(), path.end()));
	entries->clear();
	std::string line;
	while (std::getline(in, line)) {
		size_t tab = line.find('\t');
		if (tab == std::string::npos)
			continue;
		std::string ukey = line.substr(0, tab);
		std::string uval = line.substr(tab + 1);
		entries->push_back({std::wstring(ukey.begin(), ukey.end()),
		                    std::wstring(uval.begin(), uval.end())});
	}
	return true;
}

/* mkdir only creates one level, and $HOME/.local/state may not exist yet on
 * a fresh profile; a failed directory build would silently discard every
 * registry write. */
void mkdirs(const std::string &path)
{
	size_t i = 0;
	while (i < path.size()) {
		size_t slash = path.find('/', i);
		if (slash == std::string::npos)
			slash = path.size();
		if (slash > i)
			mkdir(path.substr(0, slash).c_str(), 0755);
		i = slash + 1;
	}
}

bool writeStore(const std::wstring &path, const std::vector<RegEntry> &entries)
{
	std::string sp(path.begin(), path.end());
	size_t slash = sp.find_last_of('/');
	if (slash != std::string::npos) {
		mkdirs(sp.substr(0, slash));
	}

	/* Write a sibling file and rename it over the real one. The rename is
	 * atomic, so a reader (the DSP audio thread calls this via
	 * eqUpdateFromRegistry()) sees either the old complete file or the new
	 * complete file, never a truncated one. An in-place truncate/rewrite
	 * used to let a concurrent read miss every band still to be written;
	 * dfxpEqGetBandBoostCut_FromRegistry() treats a missing key as 0 dB and
	 * then clobbers the live gains. */
	std::string tmp = sp + ".tmp." + std::to_string((long)getpid());
	std::ofstream out(tmp, std::ios::trunc);
	if (!out.is_open())
		return false;
	for (const RegEntry &e : entries) {
		out << std::string(e.key.begin(), e.key.end()) << '\t'
		    << std::string(e.value.begin(), e.value.end()) << '\n';
	}
	out.flush();
	bool written = out.good();
	out.close();
	if (!written || std::rename(tmp.c_str(), sp.c_str()) != 0) {
		std::remove(tmp.c_str());
		return false;
	}
	return true;
}

/* regCreateKey_Wide/regReadKey_Wide are called from both the GUI thread and
 * the PipeWire audio thread, and each write is a read-modify-write of the
 * whole file. Serialize the store so those threads cannot lose each other's
 * updates. */
std::mutex &storeMutex()
{
	static std::mutex mutex;
	return mutex;
}

/* Test/diagnostic marker for the real-time audio thread. While set, every
 * storeMutex() acquisition is counted so the harness can assert that the RT
 * callback never reaches the locked store path. Cheap (one TLS bool). */
thread_local bool g_rt_thread = false;
std::atomic<unsigned long long> g_rt_locked_entries{0};

struct StoreLock {
	std::lock_guard<std::mutex> guard;
	StoreLock() : guard(storeMutex())
	{
		if (g_rt_thread)
			g_rt_locked_entries.fetch_add(1, std::memory_order_relaxed);
	}
};

struct StoreCache {
	std::vector<RegEntry> entries;
	bool valid = false;
	std::string path;
	struct timespec mtime{};
	off_t size = 0;
};

StoreCache &storeCache()
{
	static StoreCache cache;
	return cache;
}

/* Per-key registry reads happen on the audio thread inside the DSP's
 * processTimer (the EQ refresh re-reads about 33 keys at once), so a lookup
 * that re-parses the whole file also serializes the audio thread against
 * GUI-thread writes for far longer than the mutex itself needs. Cache the
 * parsed store and validate it against the file's mtime and size, so a
 * write from another process still invalidates it. */
bool loadStore(const std::wstring &path, std::vector<RegEntry> **entries)
{
	StoreCache &cache = storeCache();
	std::string sp(path.begin(), path.end());
	struct stat st;
	if (stat(sp.c_str(), &st) != 0) {
		/* A missing file is an empty store; the next successful write
		 * refreshes the identity. */
		cache.valid = false;
		cache.entries.clear();
		*entries = &cache.entries;
		return true;
	}
	if (cache.valid && cache.path == sp &&
	    st.st_mtim.tv_sec == cache.mtime.tv_sec &&
	    st.st_mtim.tv_nsec == cache.mtime.tv_nsec &&
	    st.st_size == cache.size) {
		*entries = &cache.entries;
		return true;
	}
	if (!readStore(path, &cache.entries))
		return false;
	cache.path = sp;
	cache.mtime = st.st_mtim;
	cache.size = st.st_size;
	cache.valid = true;
	*entries = &cache.entries;
	return true;
}

/* --- Hot-key mirror ----------------------------------------------------
 * The audio callback and its try-locked timer body only read the handful of
 * keys in g_hot[] (2 per buffer, 32 in the EQ poll, 8 in communicate, plus
 * 4 write-only val* keys touched by preset apply). Serving them from a fixed
 * atomic table keeps storeMutex()/loadStore()/stat()/std::wstring allocation
 * out of the real-time path. The mirror is keyed by the suffix after
 * LASTUSED_DFXP\, so a product-version bump does not invalidate it. */

/* Single-word slot state: the key's value, or one of the sentinels below.
 * Publishing one atomic word makes (exists, valid, raw) indivisible, so an
 * RT reader can never mix a valid flag from one write with the raw value of
 * another. Values are integers or hundredths bounded by +/-9e15, so the
 * INT64_MIN sentinels cannot collide with a real value. */
constexpr int64_t kAbsentState = INT64_MIN;
constexpr int64_t kInvalidState = INT64_MIN + 1; /* present, not canonical */
constexpr int64_t kNegZeroState = INT64_MIN + 2; /* float2 "-0.00" */

struct HotSlot {
	const wchar_t *suffix;
	std::atomic<int64_t> state;
	const bool is_float2; /* format as %.2f (band keys) */
	/* Phase 2: set when the RT thread updated this slot's mirror value but
	 * has not yet persisted it to the store file. The flusher clears it,
	 * then reads the slot's CURRENT state (never a stale RT-side copy). */
	std::atomic<bool> dirty;

	HotSlot(const wchar_t *s, bool float_key)
		: suffix(s), state(kAbsentState), is_float2(float_key),
		  dirty(false)
	{
	}
};

/* Multi-slot prime publication: odd while a prime is writing the table,
 * even when stable. An RT reader loads a slot between matching even values
 * so a cross-key snapshot is never mixed. Single-slot updates (upsertOne)
 * change only their own slot word and do not need the generation. */
std::atomic<uint64_t> g_mirror_gen{0};

/* File identity the mirror was last primed from. Guarded by storeMutex()
 * (every writer/reader of it holds StoreLock). Comparing the live file
 * against THIS identity, not against the parsed store cache's identity,
 * lets a sync/upsert detect an external edit even after a direct write
 * refreshed the cache identity. */
struct MirrorIdentity {
	bool valid = false;
	std::string path;
	dev_t dev = 0;
	ino_t ino = 0;
	struct timespec mtime{};
	off_t size = 0;
};

MirrorIdentity g_mirror_identity;

bool statMatchesIdentity(const std::string &sp, const struct stat &st,
			 const MirrorIdentity &id)
{
	return id.valid && id.path == sp && id.dev == st.st_dev &&
	       id.ino == st.st_ino &&
	       id.mtime.tv_sec == st.st_mtim.tv_sec &&
	       id.mtime.tv_nsec == st.st_mtim.tv_nsec &&
	       id.size == st.st_size;
}

/* Caller holds storeMutex(). */
void recordMirrorIdentityLocked(const std::wstring &path)
{
	std::string sp(path.begin(), path.end());
	struct stat st;
	MirrorIdentity &id = g_mirror_identity;
	if (stat(sp.c_str(), &st) != 0) {
		id.valid = false;
		return;
	}
	id.valid = true;
	id.path = sp;
	id.dev = st.st_dev;
	id.ino = st.st_ino;
	id.mtime = st.st_mtim;
	id.size = st.st_size;
}

HotSlot g_hot[] = {
	{L"byAll", false},
	{L"dfxTunedTrackPlaying", false},
	{L"EQ\\on", false},
	{L"EQ\\Band1", true},
	{L"EQ\\Band2", true},
	{L"EQ\\Band3", true},
	{L"EQ\\Band4", true},
	{L"EQ\\Band5", true},
	{L"EQ\\Band6", true},
	{L"EQ\\Band7", true},
	{L"EQ\\Band8", true},
	{L"EQ\\Band9", true},
	{L"EQ\\Band10", true},
	{L"EQ\\Band11", true},
	{L"EQ\\Band12", true},
	{L"EQ\\Band13", true},
	{L"EQ\\Band14", true},
	{L"EQ\\Band15", true},
	{L"EQ\\Band16", true},
	{L"EQ\\Band17", true},
	{L"EQ\\Band18", true},
	{L"EQ\\Band19", true},
	{L"EQ\\Band20", true},
	{L"EQ\\Band21", true},
	{L"EQ\\Band22", true},
	{L"EQ\\Band23", true},
	{L"EQ\\Band24", true},
	{L"EQ\\Band25", true},
	{L"EQ\\Band26", true},
	{L"EQ\\Band27", true},
	{L"EQ\\Band28", true},
	{L"EQ\\Band29", true},
	{L"EQ\\Band30", true},
	{L"EQ\\Band31", true},
	{L"byFidelity", false},
	{L"byAmbience", false},
	{L"bySurround", false},
	{L"byBassBoost", false},
	{L"byHeadphone", false},
	{L"byDynamicBoost", false},
	{L"modeMusicMode", false},
	{L"valAmbience", false},
	{L"valFidelity", false},
	{L"valSurround", false},
	{L"valDynamicBoost", false},
	{L"valBassBoost", false},
};

const int kHotKeyCount = (int)(sizeof(g_hot) / sizeof(g_hot[0]));
static_assert(sizeof(g_hot) / sizeof(g_hot[0]) == 46, "hot-key table size");

/* Allocation-free lookup of a full registry path against the hot table.
 * Returns the slot index or -1 when the key is not mirrored; caller falls
 * back to the locked lookup() so future DSP keys stay correct. */
int matchHotKey(const wchar_t *key)
{
	if (key == NULL)
		return -1;
	/* Accept an optional leading registry-root tag ("4|...") as stored in
	 * the file, then require the SauceFX product prefix so an unrelated
	 * product/version tree that happens to use LASTUSED_DFXP\ cannot
	 * alias into these slots. */
	const wchar_t *p = key;
	while (*p >= L'0' && *p <= L'9')
		++p;
	if (p != key && *p == L'|')
		key = p + 1;
	/* The product version/vendor segments between "DFX\" and the
	 * LASTUSED_DFXP\ marker are intentionally matched with a wildcard
	 * (SOFTWARE\DFX\13\23\... and SOFTWARE\DFX\14\23\... alias the same
	 * suffix) so a DFX version bump does not invalidate the mirror. If
	 * two version trees ever coexist in one store, the last matching
	 * entry in the file wins. */
	static const wchar_t kPrefix[] = L"SOFTWARE\\DFX\\";
	const size_t prefix_len = sizeof(kPrefix) / sizeof(kPrefix[0]) - 1;
	if (wcsncmp(key, kPrefix, prefix_len) != 0)
		return -1;
	static const wchar_t kMarker[] = L"LASTUSED_DFXP\\";
	const size_t marker_len = sizeof(kMarker) / sizeof(kMarker[0]) - 1;
	const wchar_t *after_prefix = key + prefix_len;
	const wchar_t *hit = wcsstr(after_prefix, kMarker);
	if (hit == NULL || hit == after_prefix || hit[-1] != L'\\')
		return -1;
	const wchar_t *suffix = hit + marker_len;
	for (int i = 0; i < kHotKeyCount; ++i) {
		if (wcscmp(suffix, g_hot[i].suffix) == 0)
			return i;
	}
	return -1;
}

/* Format a canonical mirror value into ASCII then widen, avoiding the
 * windows.h swprintf() macro (which assumes a 1024-wchar destination).
 * Values are bounded: int64 or hundredths in [-9e15, 9e15]. */
void formatHotValue(int64_t raw, bool is_float2, wchar_t *dst, size_t dst_len)
{
	char ascii[48];
	if (is_float2 && raw == kNegZeroState)
		snprintf(ascii, sizeof(ascii), "-0.00");
	else if (is_float2)
		snprintf(ascii, sizeof(ascii), "%.2f", (double)raw / 100.0);
	else
		snprintf(ascii, sizeof(ascii), "%lld", (long long)raw);
	size_t i = 0;
	for (; ascii[i] != '\0' && i + 1 < dst_len; ++i)
		dst[i] = (wchar_t)(unsigned char)ascii[i];
	dst[i] = 0;
}

bool parseIntegerValue(const wchar_t *s, int64_t *out)
{
	if (s == NULL || *s == L'\0')
		return false;
	wchar_t *end = NULL;
	errno = 0;
	long long v = wcstoll(s, &end, 10);
	if (errno == ERANGE || end == s || *end != L'\0')
		return false;
	/* Enforce the documented +/-9e15 mirror bound: full int64 values like
	 * INT64_MIN would otherwise collide with the sentinel states above
	 * (e.g. -9223372036854775808 would read as kAbsentState/exists=0).
	 * Out-of-range values fall back to the exact stored string instead. */
	if (v < -9000000000000000LL || v > 9000000000000000LL)
		return false;
	/* Only accept values that format back to the exact stored string, so
	 * the RT path never silently rewrites the user's/pre-preset text. */
	wchar_t back[48];
	formatHotValue((int64_t)v, false, back, sizeof(back) / sizeof(back[0]));
	if (wcscmp(back, s) != 0)
		return false;
	*out = (int64_t)v;
	return true;
}

bool parseFloat2Value(const wchar_t *s, int64_t *out)
{
	if (s == NULL || *s == L'\0')
		return false;
	const wchar_t *p = s;
	while (*p == L' ' || *p == L'	')
		++p;
	bool negative = (*p == L'-');
	wchar_t *end = NULL;
	errno = 0;
	double v = wcstod(s, &end);
	if (errno == ERANGE || end == s || *end != L'\0')
		return false;
	/* Keep negative zero faithful: "%.2f" of -0.0 is "-0.00", which the
	 * hundredths representation cannot distinguish from "0.00". Encode it
	 * as a sentinel so the band stays lock-free; any other spelling of
	 * negative zero falls through to the exact-string store path. */
	if (negative && v == 0.0) {
		wchar_t back[48];
		formatHotValue(kNegZeroState, true, back,
			       sizeof(back) / sizeof(back[0]));
		if (wcscmp(back, s) != 0)
			return false;
		*out = kNegZeroState;
		return true;
	}
	double hundredths = v * 100.0;
	if (hundredths > 9e15 || hundredths < -9e15)
		return false;
	int64_t raw = (int64_t)llround(hundredths);
	/* Verify the round-trip: non-canonical input (e.g. "3.505", "3.5")
	 * would otherwise be served with lost precision. Reject it so the
	 * caller falls back to the exact stored string. */
	wchar_t back[48];
	formatHotValue(raw, true, back, sizeof(back) / sizeof(back[0]));
	if (wcscmp(back, s) != 0)
		return false;
	*out = raw;
	return true;
}

bool parseHotValue(int idx, const wchar_t *value, int64_t *raw)
{
	if (g_hot[idx].is_float2)
		return parseFloat2Value(value, raw);
	return parseIntegerValue(value, raw);
}

void slotStoreState(int idx, int64_t state)
{
	g_hot[idx].state.store(state, std::memory_order_release);
}

void slotStoreValue(int idx, const wchar_t *value)
{
	int64_t raw = 0;
	int64_t state = parseHotValue(idx, value, &raw) ? raw : kInvalidState;
	slotStoreState(idx, state);
}

/* Caller holds storeMutex(). first=true resets every slot before loading;
 * otherwise only keys present in the store are updated and missing hot keys
 * are cleared afterwards, so a resync never exposes a transient absence for
 * a key that still exists. */
void primeHotMirrorLocked(const std::vector<RegEntry> &entries, bool first)
{
	/* Mark the table in flux (odd generation) while slot words are
	 * published one by one, so an RT reader sees either the whole old
	 * table or the whole new one, not a cross-key mix. */
	g_mirror_gen.fetch_add(1, std::memory_order_acq_rel);
	std::atomic_thread_fence(std::memory_order_seq_cst);

	bool seen[kHotKeyCount];
	for (int i = 0; i < kHotKeyCount; ++i)
		seen[i] = false;
	if (first) {
		for (int i = 0; i < kHotKeyCount; ++i)
			slotStoreState(i, kAbsentState);
	}
	for (const RegEntry &e : entries) {
		/* The DSP hot keys all live under HKCU (root 4); entries are
		 * stored as "root|full\\path", so filter on the root prefix. */
		if (e.key.size() < 2 || e.key.compare(0, 2, L"4|") != 0)
			continue;
		int idx = matchHotKey(e.key.c_str());
		if (idx < 0)
			continue;
		seen[idx] = true;
		/* A deferred RT write newer than the file must not be rolled
		 * back by a prime; its dirty flag keeps it pending. */
		if (g_hot[idx].dirty.load(std::memory_order_acquire))
			continue;
		slotStoreValue(idx, e.value.c_str());
	}
	if (!first) {
		for (int i = 0; i < kHotKeyCount; ++i) {
			if (!seen[i] && !g_hot[i].dirty.load(std::memory_order_acquire))
				slotStoreState(i, kAbsentState);
		}
	}

	std::atomic_thread_fence(std::memory_order_seq_cst);
	g_mirror_gen.fetch_add(1, std::memory_order_release);
	/* Remember the file identity these slots were built from. */
	recordMirrorIdentityLocked(regFile());
}

std::atomic<bool> g_mirror_primed{false};

/* --- Deferred RT writes + flusher -------------------------------------
 * A real-time thread that writes a hot key updates the slot's mirror value
 * immediately (so the next RT read sees it) and sets slot.dirty instead of
 * taking storeMutex()/rewriting the file. A shim-owned non-RT flusher
 * thread drains every dirty slot into ONE loadStore+writeStore+rename
 * under storeMutex(), reading each slot's CURRENT state so concurrent GUI
 * writes converge last-writer-wins and whole-file rewrites coalesce.
 *
 * Lock protocol:
 *  - RT writer: state.store(release); dirty.store(true, release);
 *    g_flush_requested.exchange(true, release); cv.notify_one (only when the
 *    flag changed false->true, so a preset burst wakes the flusher once).
 *  - Flusher: dirty.exchange(false, acq_rel); state.load(acquire). If the
 *    RT writer stores a newer value between the exchange and the load, the
 *    newer value is persisted (and its dirty flag stays set for a harmless
 *    extra write); if it stores after the load, its dirty flag is set and
 *    the next drain persists it. No update is lost and no stale copy can
 *    overwrite a newer mirror value.
 *  - Notification uses a condition variable the RT thread never locks
 *    (std::condition_variable::notify_one is legal without the mutex); a
 *    lost wakeup is bounded by the flusher's short timed wait.
 *  - g_flush_mtx serializes drains between the flusher and regShimFlush().
 */
std::mutex g_flush_mtx;
std::mutex g_flusher_mtx;
std::condition_variable g_flusher_cv;
std::thread g_flusher_thread;
bool g_flusher_started = false;
std::atomic<bool> g_flusher_stop{false};
std::atomic<bool> g_flush_requested{false};

bool anyHotDirty()
{
	for (int i = 0; i < kHotKeyCount; ++i) {
		if (g_hot[i].dirty.load(std::memory_order_acquire))
			return true;
	}
	return false;
}

/* RT-safe: no lock, no allocation (caller already parsed the value). */
void deferHotWrite(int idx, int64_t raw)
{
	HotSlot &slot = g_hot[idx];
	slot.state.store(raw, std::memory_order_release);
	slot.dirty.store(true, std::memory_order_release);
	if (!g_flush_requested.exchange(true, std::memory_order_acq_rel))
		g_flusher_cv.notify_one();
}

void drainDeferredWrites()
{
	std::lock_guard<std::mutex> drain_lock(g_flush_mtx);
	struct PendingWrite {
		int idx;
		int64_t state;
	};
	PendingWrite pending[kHotKeyCount];
	int count = 0;
	for (int i = 0; i < kHotKeyCount; ++i) {
		if (!g_hot[i].dirty.exchange(false, std::memory_order_acq_rel))
			continue;
		int64_t state = g_hot[i].state.load(std::memory_order_acquire);
		/* Canonical values only; an invalid/absent slot has no
		 * canonical file representation (RT writes only canonical). */
		if (state == kInvalidState || state == kAbsentState)
			continue;
		pending[count].idx = i;
		pending[count].state = state;
		++count;
	}
	if (count == 0)
		return;

	StoreLock lock;
	std::wstring path = regFile();
	std::string sp(path.begin(), path.end());
	std::vector<RegEntry> *entries = NULL;
	if (!loadStore(path, &entries) || entries == NULL) {
		/* The drain already cleared the dirty flags; re-arm them so a
		 * transient store read failure cannot drop deferred writes
		 * (same recovery as the writeStore failure path below). */
		for (int i = 0; i < count; ++i)
			g_hot[pending[i].idx].dirty.store(true,
				std::memory_order_release);
		g_flush_requested.store(true, std::memory_order_release);
		return;
	}

	bool mirror_stale = false;
	if (g_mirror_primed.load(std::memory_order_relaxed)) {
		struct stat st_before;
		mirror_stale = stat(sp.c_str(), &st_before) != 0 ||
			       !statMatchesIdentity(sp, st_before, g_mirror_identity);
	}

	/* The DSP's hot keys live under this exact path; update in place if
	 * present, append otherwise. One file rewrite for the whole batch. */
	static const wchar_t kHotPrefix[] =
		L"4|SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
	for (int i = 0; i < count; ++i) {
		int idx = pending[i].idx;
		wchar_t value_buf[48];
		formatHotValue(pending[i].state, g_hot[idx].is_float2,
			       value_buf, sizeof(value_buf) / sizeof(value_buf[0]));
		std::wstring full = std::wstring(kHotPrefix) + g_hot[idx].suffix;
		std::wstring value = value_buf;
		bool found = false;
		for (RegEntry &e : *entries) {
			if (e.key == full) {
				e.value = value;
				found = true;
				break;
			}
		}
		if (!found)
			entries->push_back({full, value});
	}

	if (!writeStore(path, *entries)) {
		storeCache().valid = false;
		for (int i = 0; i < count; ++i)
			g_hot[pending[i].idx].dirty.store(true,
				std::memory_order_release);
		g_flush_requested.store(true, std::memory_order_release);
		return;
	}
	struct stat st;
	if (stat(sp.c_str(), &st) == 0) {
		StoreCache &cache = storeCache();
		cache.path = sp;
		cache.mtime = st.st_mtim;
		cache.size = st.st_size;
		cache.valid = true;
	} else {
		storeCache().valid = false;
	}
	/* Keep the mirror's file identity in step only when the file matched
	 * it before the write. If the file had changed externally, leave the
	 * identity stale so the next non-RT sync/upsert re-primes the table
	 * from the merged store (external edits plus these deferred values). */
	if (!mirror_stale)
		recordMirrorIdentityLocked(path);
}

void flusherThreadMain()
{
	for (;;) {
		drainDeferredWrites();
		std::unique_lock<std::mutex> lk(g_flusher_mtx);
		g_flush_requested.store(false, std::memory_order_release);
		if (g_flusher_stop.load(std::memory_order_acquire))
			return;
		if (anyHotDirty())
			continue;
		g_flusher_cv.wait_for(lk, std::chrono::milliseconds(20), [] {
			return g_flusher_stop.load(std::memory_order_acquire) ||
			       g_flush_requested.load(std::memory_order_acquire);
		});
	}
}

void flushAndJoinFlusher()
{
	bool join = false;
	{
		std::lock_guard<std::mutex> lk(g_flusher_mtx);
		if (g_flusher_started) {
			g_flusher_stop.store(true, std::memory_order_release);
			g_flusher_cv.notify_all();
			join = true;
		}
	}
	/* Join WITHOUT holding g_flusher_mtx: the flusher takes that same mutex
	 * between drains, so joining under it would deadlock at shutdown. */
	if (join && g_flusher_thread.joinable())
		g_flusher_thread.join();
	if (join) {
		std::lock_guard<std::mutex> lk(g_flusher_mtx);
		g_flusher_started = false;
		g_flusher_stop.store(false, std::memory_order_release);
	}
	/* Final drain on this (non-RT) thread so shutdown is durable even for
	 * a write that raced the worker's join. */
	drainDeferredWrites();
}

void ensureFlusherStarted()
{
	std::lock_guard<std::mutex> lk(g_flusher_mtx);
	if (g_flusher_started)
		return;
	static bool atexit_registered = false;
	if (!atexit_registered) {
		/* A joinable std::thread static would std::terminate at exit;
		 * stop and drain the flusher before static destruction. */
		std::atexit(flushAndJoinFlusher);
		atexit_registered = true;
	}
	g_flusher_stop.store(false, std::memory_order_release);
	g_flush_requested.store(false, std::memory_order_release);
	g_flusher_thread = std::thread(flusherThreadMain);
	g_flusher_started = true;
}

void ensureMirrorPrimed()
{
	ensureFlusherStarted();
	if (g_mirror_primed.load(std::memory_order_acquire))
		return;
	StoreLock lock;
	if (g_mirror_primed.load(std::memory_order_relaxed))
		return;
	std::vector<RegEntry> *entries = NULL;
	if (!loadStore(regFile(), &entries) || entries == NULL)
		return;
	primeHotMirrorLocked(*entries, true);
	g_mirror_primed.store(true, std::memory_order_release);
}

int upsertOne(int root, const std::wstring &key, const std::wstring &value)
{
	StoreLock lock;
	std::wstring path = regFile();
	std::string sp(path.begin(), path.end());
	std::vector<RegEntry> *entries;
	if (!loadStore(path, &entries))
		return NOT_OKAY;

	/* Did the file change outside the mirror since it was last primed?
	 * Checked after loadStore() so a reloaded file is compared fairly. */
	bool mirror_stale = false;
	if (g_mirror_primed.load(std::memory_order_relaxed)) {
		struct stat st_before;
		mirror_stale = stat(sp.c_str(), &st_before) != 0 ||
			       !statMatchesIdentity(sp, st_before, g_mirror_identity);
	}

	std::wstring full = std::to_wstring(root) + L"|" + key;
	bool found = false;
	for (RegEntry &e : *entries) {
		if (e.key == full) {
			e.value = value;
			found = true;
			break;
		}
	}
	if (!found)
		entries->push_back({full, value});
	if (!writeStore(path, *entries)) {
		/* The cache now differs from the file; force a reload. */
		storeCache().valid = false;
		return NOT_OKAY;
	}
	/* The file now holds exactly the cache content; refresh the stat
	 * identity so subsequent lookups keep hitting the cache. */
	struct stat st;
	if (stat(sp.c_str(), &st) == 0) {
		StoreCache &cache = storeCache();
		cache.path = sp;
		cache.mtime = st.st_mtim;
		cache.size = st.st_size;
		cache.valid = true;
	} else {
		storeCache().valid = false;
	}

	/* Write-through: a GUI/preset write becomes visible to the RT reader
	 * immediately. When the file was unchanged under the mirror, only the
	 * written key's slot needs updating; the other slots are refreshed by
	 * the non-RT sync hook (fxpw setters) and start-up prime. first=true
	 * builds the table for the first time. If the file HAD changed
	 * externally, updating only our slot would strand the other keys'
	 * edits forever (the cache identity was just refreshed, so later
	 * syncs would short-circuit), so re-prime the whole table instead. */
	bool first = !g_mirror_primed.load(std::memory_order_relaxed);
	if (first) {
		primeHotMirrorLocked(*entries, true);
		g_mirror_primed.store(true, std::memory_order_release);
	} else if (mirror_stale) {
		primeHotMirrorLocked(*entries, false);
	} else {
		if (root == REG_CURRENT_USER) {
			int idx = matchHotKey(full.c_str());
			if (idx >= 0)
				slotStoreValue(idx, value.c_str());
		}
		/* Our own write advanced the file identity; keep the mirror's
		 * identity in step so later syncs still short-circuit. */
		recordMirrorIdentityLocked(path);
	}
	return OKAY;
}

bool lookup(int root, const std::wstring &key, std::wstring *value)
{
	StoreLock lock;
	std::vector<RegEntry> *entries;
	if (!loadStore(regFile(), &entries))
		return false;

	std::wstring full = std::to_wstring(root) + L"|" + key;
	for (const RegEntry &e : *entries) {
		if (e.key == full) {
			*value = e.value;
			return true;
		}
	}
	return false;
}

} /* namespace */

/* regWithoutKeyname.cpp */

int PT_DECLSPEC regCreateKey_Wide(int root, wchar_t *wcp_key_path, wchar_t *wcp_value)
{
	if (wcp_key_path == NULL)
		return NOT_OKAY;
	/* Phase 2: on the RT audio thread, a write to a primed hot key updates
	 * the mirror slot atomically and marks it dirty for the non-RT flusher
	 * -- no storeMutex(), no file I/O, no allocation. The next RT read sees
	 * the new value immediately. Non-canonical values (never produced by
	 * the DSP) and non-hot keys keep the synchronous locked path so exact
	 * strings and unknown keys stay correct. */
	if (g_rt_thread && root == REG_CURRENT_USER &&
	    g_mirror_primed.load(std::memory_order_acquire)) {
		int idx = matchHotKey(wcp_key_path);
		if (idx >= 0) {
			int64_t raw = 0;
			if (parseHotValue(idx, wcp_value ? wcp_value : L"", &raw)) {
				deferHotWrite(idx, raw);
				return OKAY;
			}
		}
	}
	return upsertOne(root, std::wstring(wcp_key_path), wcp_value ? std::wstring(wcp_value) : L"");
}

int PT_DECLSPEC regReadKey_Wide(int root, wchar_t *wcp_key, int *ip_value_exists,
                                wchar_t *wcp_value, unsigned long ul_value_buffer_length)
{
	if (ip_value_exists == NULL || wcp_key == NULL)
		return NOT_OKAY;
	*ip_value_exists = FALSE;
	if (wcp_value != NULL && ul_value_buffer_length > 0)
		wcp_value[0] = 0;

	/* Prime on the first non-RT registry access (DfxDsp construction /
	 * dfxpInit runs on the starting thread before the audio worker). */
	if (!g_rt_thread && !g_mirror_primed.load(std::memory_order_acquire))
		ensureMirrorPrimed();

	/* Lock-free, allocation-free fast path for the mirrored hot keys. */
	int idx = g_mirror_primed.load(std::memory_order_acquire)
		? matchHotKey(wcp_key) : -1;
	if (idx >= 0 && root != REG_CURRENT_USER)
		idx = -1;
	if (idx >= 0) {
		HotSlot &slot = g_hot[idx];
		/* Seqlock read: a slot word is individually atomic, and the
		 * generation check around it rejects a cross-key torn snapshot
		 * while a multi-slot prime is in flight. Bounded retries: a
		 * writer preempted/stopped mid-prime leaves the generation odd,
		 * and the RT thread must never spin forever; on exhaustion fall
		 * through to the locked lookup (correctness over lock-freeness). */
		constexpr int kMirrorSpinRetries = 16;
		int64_t state = kInvalidState;
		bool stable = false;
		for (int attempt = 0; attempt < kMirrorSpinRetries; ++attempt) {
			uint64_t gen = g_mirror_gen.load(std::memory_order_acquire);
			if (gen & 1)
				continue;
			state = slot.state.load(std::memory_order_acquire);
			std::atomic_thread_fence(std::memory_order_acquire);
			if (g_mirror_gen.load(std::memory_order_acquire) == gen) {
				stable = true;
				break;
			}
		}
		if (stable) {
			if (state == kAbsentState)
				return OKAY;
			if (state != kInvalidState) {
				wchar_t buf[64];
				formatHotValue(state, slot.is_float2,
					       buf, sizeof(buf) / sizeof(buf[0]));
				*ip_value_exists = TRUE;
				if (wcp_value != NULL && ul_value_buffer_length > 0) {
					unsigned long n = ul_value_buffer_length - 1;
					size_t len = wcslen(buf);
					if (n > len)
						n = (unsigned long)len;
					wmemcpy(wcp_value, buf, n);
					wcp_value[n] = 0;
				}
				return OKAY;
			}
			/* Non-canonical external value: fall through to locked
			 * lookup so the caller receives the exact stored string. */
		}
		/* Spin exhausted (prime stuck in flight): locked fallback. */
	}

	std::wstring value;
	if (!lookup(root, std::wstring(wcp_key), &value))
		return OKAY;

	*ip_value_exists = TRUE;
	if (wcp_value != NULL && ul_value_buffer_length > 0) {
		unsigned long n = ul_value_buffer_length - 1;
		if (n > value.size())
			n = value.size();
		wmemcpy(wcp_value, value.c_str(), n);
		wcp_value[n] = 0;
	}
	return OKAY;
}

/* --- Shim hooks (reg_linux.h) ------------------------------------------ */

extern "C" void regShimPrimeHotMirror(void)
{
	ensureMirrorPrimed();
}

extern "C" void regShimSyncHotMirror(void)
{
	ensureFlusherStarted();
	/* Flush any deferred RT write first: it is newer than the file, and the
	 * re-prime below must see it already merged (otherwise the old file
	 * value would be loaded over the pending mirror value). */
	drainDeferredWrites();
	StoreLock lock;
	std::wstring path = regFile();
	std::string sp(path.begin(), path.end());
	struct stat st;
	/* Short-circuit only when the live file identity matches the one the
	 * mirror was last PRIMED from (not the parsed cache's identity: a
	 * direct write refreshes the cache identity, which would otherwise
	 * mask an earlier external edit and strand its key in the mirror).
	 * The fxpw setters call this on every control update. */
	if (g_mirror_primed.load(std::memory_order_acquire) &&
	    stat(sp.c_str(), &st) == 0 &&
	    statMatchesIdentity(sp, st, g_mirror_identity))
		return;
	std::vector<RegEntry> *entries = NULL;
	if (!loadStore(path, &entries) || entries == NULL)
		return;
	primeHotMirrorLocked(*entries, false);
	g_mirror_primed.store(true, std::memory_order_release);
}

extern "C" void regShimSetRtThread(int on)
{
	g_rt_thread = (on != 0);
}

extern "C" unsigned long long regShimRtLockCount(void)
{
	return g_rt_locked_entries.load(std::memory_order_relaxed);
}

extern "C" void regShimResetRtLockCount(void)
{
	g_rt_locked_entries.store(0, std::memory_order_relaxed);
}

extern "C" void regShimFlush(void)
{
	ensureFlusherStarted();
	drainDeferredWrites();
}

extern "C" void regShimFlushAndJoin(void)
{
	flushAndJoinFlusher();
}

extern "C" int regShimHotKeyCount(void)
{
	return kHotKeyCount;
}

extern "C" int regShimIsHotKey(const wchar_t *key)
{
	return matchHotKey(key);
}

/* --- Low-usage reg.h surface: compile-compatible thin versions ------- */

int PT_DECLSPEC regReadTopDir_Wide(wchar_t *wcp_dir, int i_num_dirs, int io_major,
                                   int io_minor, CSlout *hp_slout)
{
	return NOT_OKAY;
}

int PT_DECLSPEC regReadRegisteredOwner(char *cp_owner, int i_flag) { return NOT_OKAY; }
int PT_DECLSPEC regReadRegisteredOwner_Wide(wchar_t *wcp_owner, int i_flag) { return NOT_OKAY; }

int PT_DECLSPEC regRemoveKey(int root, char *cp_key) { return OKAY; }
int PT_DECLSPEC regRemoveKey_Wide(int root, wchar_t *wcp_key) { return OKAY; }

int PT_DECLSPEC regCreateKeyTest_Wide(int root, wchar_t *wcp_key, wchar_t *wcp_value, int *ip_test_result)
{
	if (ip_test_result != NULL)
		*ip_test_result = 1;
	(void)root;
	(void)wcp_key;
	(void)wcp_value;
	return OKAY;
}

int PT_DECLSPEC regCreateKeyWithKeyname_Dword_Wide(int root, wchar_t *wcp_key_path,
                                                   wchar_t *wcp_keyname, unsigned long ul_value)
{
	std::wstring full = std::wstring(wcp_key_path ? wcp_key_path : L"") + L"\\" +
	                    std::wstring(wcp_keyname ? wcp_keyname : L"");
	return upsertOne(root, full, std::to_wstring((long long)ul_value));
}

int PT_DECLSPEC regCreateKeyWithKeyname_String_Wide(int root, wchar_t *wcp_key_path,
                                                    wchar_t *wcp_keyname, wchar_t *wcp_value)
{
	std::wstring full = std::wstring(wcp_key_path ? wcp_key_path : L"") + L"\\" +
	                    std::wstring(wcp_keyname ? wcp_keyname : L"");
	return upsertOne(root, full, wcp_value ? std::wstring(wcp_value) : L"");
}

int PT_DECLSPEC regReadKeyWithKeyname_String_Wide(int root, wchar_t *wcp_key_path,
                                                  wchar_t *wcp_keyname, int *ip_value_exists,
                                                  wchar_t *wcp_value, unsigned long ul_buffer_length)
{
	std::wstring full = std::wstring(wcp_key_path ? wcp_key_path : L"") + L"\\" +
	                    std::wstring(wcp_keyname ? wcp_keyname : L"");
	return regReadKey_Wide(root, full.empty() ? NULL : &full[0], ip_value_exists,
	                       wcp_value, ul_buffer_length);
}

int PT_DECLSPEC regReadKeyWithKeyname_Dword_Wide(int root, wchar_t *wcp_key_path,
                                                 wchar_t *wcp_keyname, int *ip_value_exists,
                                                 unsigned long *rp_value)
{
	std::wstring full = std::wstring(wcp_key_path ? wcp_key_path : L"") + L"\\" +
	                    std::wstring(wcp_keyname ? wcp_keyname : L"");
	if (ip_value_exists != NULL)
		*ip_value_exists = FALSE;

	std::wstring value;
	if (!lookup(root, full, &value))
		return OKAY;
	*ip_value_exists = TRUE;
	if (rp_value != NULL) {
		try {
			*rp_value = (unsigned long)std::stoll(value);
		} catch (...) {
			*rp_value = 0;
		}
	}
	return OKAY;
}

int PT_DECLSPEC regRecursiveDeleteFolder_Wide(int root, wchar_t *wcp_folder)
{
	/* The file store has no hierarchy to recurse; treat as no-op. */
	(void)root;
	(void)wcp_folder;
	return OKAY;
}
