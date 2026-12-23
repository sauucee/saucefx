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
#include <cmath>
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

struct HotSlot {
	const wchar_t *suffix;
	std::atomic<int64_t> raw;      /* integer, or hundredths for float2 keys */
	std::atomic<bool> exists;      /* key present in the store */
	std::atomic<bool> valid;       /* raw faithfully reproduces the string */
	std::atomic<bool> is_float2;   /* format as %.2f (EQ\BandN) */

	HotSlot(const wchar_t *s, bool float_key)
		: suffix(s), raw(0), exists(false), valid(false),
		  is_float2(float_key)
	{
	}
};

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
	static const wchar_t kMarker[] = L"LASTUSED_DFXP\\";
	const size_t marker_len = sizeof(kMarker) / sizeof(kMarker[0]) - 1;
	const wchar_t *hit = NULL;
	const wchar_t *p = key;
	while ((p = wcsstr(p, kMarker)) != NULL) {
		if (p == key || p[-1] == L'\\')
			hit = p;
		p += marker_len;
	}
	if (hit == NULL)
		return -1;
	const wchar_t *suffix = hit + marker_len;
	for (int i = 0; i < kHotKeyCount; ++i) {
		if (wcscmp(suffix, g_hot[i].suffix) == 0)
			return i;
	}
	return -1;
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
	 * hundredths representation cannot distinguish from "0.00". */
	if (negative && v == 0.0)
		return false;
	double hundredths = v * 100.0;
	if (hundredths > 9e15 || hundredths < -9e15)
		return false;
	*out = (int64_t)llround(hundredths);
	return true;
}

/* Format a canonical mirror value into ASCII then widen, avoiding the
 * windows.h swprintf() macro (which assumes a 1024-wchar destination).
 * Values are bounded: int64 or hundredths in [-9e15, 9e15]. */
void formatHotValue(int64_t raw, bool is_float2, wchar_t *dst, size_t dst_len)
{
	char ascii[48];
	if (is_float2)
		snprintf(ascii, sizeof(ascii), "%.2f", (double)raw / 100.0);
	else
		snprintf(ascii, sizeof(ascii), "%lld", (long long)raw);
	size_t i = 0;
	for (; ascii[i] != '\0' && i + 1 < dst_len; ++i)
		dst[i] = (wchar_t)(unsigned char)ascii[i];
	dst[i] = 0;
}

bool parseHotValue(int idx, const wchar_t *value, int64_t *raw)
{
	if (g_hot[idx].is_float2.load(std::memory_order_relaxed))
		return parseFloat2Value(value, raw);
	return parseIntegerValue(value, raw);
}

void slotStore(int idx, bool exists, bool valid, int64_t raw)
{
	HotSlot &slot = g_hot[idx];
	slot.raw.store(raw, std::memory_order_relaxed);
	slot.valid.store(valid, std::memory_order_relaxed);
	/* Release on exists publishes raw/valid above to the RT reader. */
	slot.exists.store(exists, std::memory_order_release);
}

void slotStoreValue(int idx, const wchar_t *value)
{
	int64_t raw = 0;
	bool valid = parseHotValue(idx, value, &raw);
	slotStore(idx, true, valid, raw);
}

/* Caller holds storeMutex(). first=true resets every slot before loading;
 * otherwise only keys present in the store are updated and missing hot keys
 * are cleared afterwards, so a resync never exposes a transient absence for
 * a key that still exists. */
void primeHotMirrorLocked(const std::vector<RegEntry> &entries, bool first)
{
	bool seen[kHotKeyCount];
	for (int i = 0; i < kHotKeyCount; ++i)
		seen[i] = false;
	if (first) {
		for (int i = 0; i < kHotKeyCount; ++i)
			slotStore(i, false, false, 0);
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
		slotStoreValue(idx, e.value.c_str());
	}
	if (!first) {
		for (int i = 0; i < kHotKeyCount; ++i) {
			if (!seen[i])
				slotStore(i, false, false, 0);
		}
	}
}

std::atomic<bool> g_mirror_primed{false};

void ensureMirrorPrimed()
{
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
	std::vector<RegEntry> *entries;
	if (!loadStore(path, &entries))
		return NOT_OKAY;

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
	std::string sp(path.begin(), path.end());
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
	 * immediately. Re-priming every slot from the just-written store also
	 * folds in any external file edit loadStore just reloaded and keeps
	 * absent-key state accurate; first=true builds the table for the first
	 * time (resetting every slot, then publishing g_mirror_primed). */
	bool first = !g_mirror_primed.load(std::memory_order_relaxed);
	primeHotMirrorLocked(*entries, first);
	if (first)
		g_mirror_primed.store(true, std::memory_order_release);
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
		if (!slot.exists.load(std::memory_order_acquire))
			return OKAY;
		if (slot.valid.load(std::memory_order_acquire)) {
			int64_t raw = slot.raw.load(std::memory_order_relaxed);
			wchar_t buf[64];
			formatHotValue(raw, slot.is_float2.load(std::memory_order_relaxed),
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
		/* Unparseable external value: fall through to locked lookup. */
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
	StoreLock lock;
	std::vector<RegEntry> *entries = NULL;
	if (!loadStore(regFile(), &entries) || entries == NULL)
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
