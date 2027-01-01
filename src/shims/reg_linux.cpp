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
 *
 * Trust boundary: FXSOUND_REG_FILE is a developer/test override only.
 * The harness tests set it to arbitrary temporary paths, so it is
 * intentionally NOT confined to install or state roots. It must only
 * ever be set by the launcher or test harness to a path the caller
 * controls; never trust it from untrusted input (it selects the file
 * that holds every persisted setting).
 */

#include "reg.h"
#include "codedefs.h"
#include "dfxpDefs.h"
#include "mth.h"
#include "pt_defs.h"

#include "reg_linux.h"

#include <algorithm>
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
#include <fcntl.h>
#include <mutex>
#include <semaphore.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace {

/* A normal profile has about 50 short rows. Give legacy values and other
 * entries ample room without letting a damaged file dictate allocations
 * or the time spent holding StoreLock. */
constexpr size_t kMaxStoreBytes = 1024 * 1024;
constexpr size_t kMaxStoreRows = 4096;
constexpr size_t kMaxStoreRowBytes = 16 * 1024; // includes trailing LF

struct RegEntry {
	std::wstring key;
	std::wstring value;
};

std::wstring regFile()
{
	const char *env = getenv("FXSOUND_REG_FILE");
	if (env && *env)
		return std::wstring(env, env + strlen(env));

	std::string dir;
	env = getenv("XDG_STATE_HOME");
	if (env && *env == '/')
		dir = env;
	else {
		env = getenv("HOME");
		dir = (env && *env) ? env : ".";
		dir += "/.local/state";
	}
	return std::wstring(dir.begin(), dir.end()) + L"/saucefx/registry.txt";
}

/* Track replacements as well as edits, even when a replacement has exactly
 * the same mtime and size. A mode change must invalidate a cached read too:
 * st_ctim alone is not enough, because a file created and chmod'ed inside the
 * same timestamp tick keeps an identical ctim on coarse-timestamp filesystems
 * (overlayfs on some CI runners), letting a write through a store the process
 * can no longer read. */
struct StoreIdentity {
	std::string path;
	struct stat info{};

	bool matches(const std::string &sp, const struct stat &st) const
	{
		return !path.empty() && path == sp && info.st_dev == st.st_dev &&
		       info.st_ino == st.st_ino && info.st_size == st.st_size &&
		       (info.st_mode & 07777) == (st.st_mode & 07777) &&
		       info.st_mtim.tv_sec == st.st_mtim.tv_sec &&
		       info.st_mtim.tv_nsec == st.st_mtim.tv_nsec &&
		       info.st_ctim.tv_sec == st.st_ctim.tv_sec &&
		       info.st_ctim.tv_nsec == st.st_ctim.tv_nsec;
	}
};

enum class StoreRead { complete, retry, invalid };

StoreRead readStore(const StoreIdentity &expected, std::vector<RegEntry> *entries)
{
	if (expected.info.st_size > static_cast<off_t>(kMaxStoreBytes))
		return StoreRead::invalid;
	/* A file can be replaced between lstat and open. Never wait for a FIFO
	 * writer or accept a different descriptor as the cached file. */
	int fd = open(expected.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY);
	if (fd < 0)
		return StoreRead::retry;
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || !expected.matches(expected.path, st)) {
		close(fd);
		return StoreRead::retry;
	}
	FILE *in = fdopen(fd, "r");
	if (!in) {
		close(fd);
		return StoreRead::retry;
	}
	/* Read only the validated size, even if another process keeps appending.
	 * A one-byte probe checks EOF so a truncated prefix is never published. */
	std::string text(static_cast<size_t>(st.st_size), '\0');
	const bool complete = fread(text.data(), 1, text.size(), in) == text.size() &&
	                      fgetc(in) == EOF && !ferror(in) && fstat(fd, &st) == 0 &&
	                      expected.matches(expected.path, st);
	if (fclose(in) != 0 || !complete)
		return StoreRead::retry;

	if (text.find('\0') != std::string::npos)
		return StoreRead::invalid;
	std::vector<RegEntry> parsed;
	size_t rows = 0;
	for (size_t at = 0; at < text.size();) {
		const size_t end = std::min(text.find('\n', at), text.size());
		const size_t len = end - at;
		/* A missing final newline is valid, but its row must still fit
		 * when normalized on the next save. */
		if (len >= kMaxStoreRowBytes || ++rows > kMaxStoreRows)
			return StoreRead::invalid;
		const char *first = text.data() + at;
		const auto *tab = static_cast<const char *>(memchr(first, '\t', len));
		if (tab) {
			parsed.push_back({std::wstring(first, tab), std::wstring(tab + 1, first + len)});
		} else if (len != 0 && !(len == 1 && *first == '\r')) {
			/* A missing delimiter can indicate corruption. Do not
			 * discard an unrecognized row when saving other values. */
			return StoreRead::invalid;
		}
		at = end + 1;
	}
	entries->swap(parsed);
	return StoreRead::complete;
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

bool writeStore(const std::string &path, const StoreIdentity &expected,
                const std::vector<RegEntry> &entries, StoreIdentity *saved)
{
	/* Validate before creating the temporary file, including the bytes
	 * introduced by framing each row. A file we save must be readable. */
	if (entries.size() > kMaxStoreRows)
		return false;
	size_t size = 0;
	for (const auto &entry : entries) {
		if (entry.key.size() > kMaxStoreRowBytes - 2 ||
		    entry.value.size() > kMaxStoreRowBytes - 2 - entry.key.size())
			return false;
		const size_t len = entry.key.size() + entry.value.size() + 2;
		if (len > kMaxStoreBytes - size)
			return false;
		size += len;
	}
	const size_t slash = path.find_last_of('/');
	if (slash != std::string::npos)
		mkdirs(path.substr(0, slash));

	/* An exclusive sibling avoids truncating an existing file or blocking
	 * on a stale FIFO. A rename exposes only a complete registry to readers. */
	std::string tmp = path.substr(0, slash == std::string::npos ? 0 : slash + 1) + ".saucefx-XXXXXX";
	int fd = mkostemp(tmp.data(), O_CLOEXEC);
	if (fd < 0)
		return false;
	FILE *out = fdopen(fd, "w");
	if (!out) {
		close(fd);
		std::remove(tmp.c_str());
		return false;
	}
	bool complete = true;
	std::string line;
	for (const auto &entry : entries) {
		line.assign(entry.key.begin(), entry.key.end());
		line += '\t';
		line.append(entry.value.begin(), entry.value.end());
		line += '\n';
		if (fwrite(line.data(), 1, line.size(), out) != line.size()) {
			complete = false;
			break;
		}
	}
	struct stat staged, current;
	complete = complete && fflush(out) == 0 && !ferror(out) && fstat(fd, &staged) == 0;
	/* If the store changed while preparing this write, retry with its new
	 * contents. A recovered store may have settings the old one lacked. */
	if (fclose(out) != 0 || !complete ||
	    (lstat(path.c_str(), &current) == 0 ? !expected.matches(path, current) :
	        (errno != ENOENT || !expected.path.empty())) ||
	    std::rename(tmp.c_str(), path.c_str()) != 0) {
		std::remove(tmp.c_str());
		return false;
	}
	if (lstat(path.c_str(), &current) == 0 && current.st_dev == staged.st_dev &&
	    current.st_ino == staged.st_ino)
		*saved = {path, current};
	return true;
}

/* regCreateKey_Wide/regReadKey_Wide are called from both the GUI thread and
 * the PipeWire audio thread, and each write is a read-modify-write of the
 * whole file. Serialize the store so those threads cannot lose each other's
 * updates. */
std::mutex g_store_mutex;

/* Only the calling GUI thread defers its synchronous writes. A startup or
 * RT notification can wake the flusher during preset application, so it too
 * must wait for the outermost drain. Never hold StoreLock across DSP calls. */
thread_local unsigned g_batch_depth = 0;
unsigned g_open_batches = 0; // protected by StoreLock

/* Test/diagnostic marker for the real-time audio thread. While set, every
 * StoreLock acquisition is counted so the harness can assert that the RT
 * callback never reaches the locked store path. Cheap (one TLS bool). */
thread_local bool g_rt_thread = false;
std::atomic<unsigned long long> g_rt_locked_entries{0};

struct StoreLock {
	std::lock_guard<std::mutex> guard;
	StoreLock() : guard(g_store_mutex)
	{
		if (g_rt_thread)
			g_rt_locked_entries.fetch_add(1, std::memory_order_relaxed);
	}
};

/* These objects must outlive the flusher's atexit callback. A function-local
 * cache first constructed after registration is destroyed before that drain. */
struct StoreCache {
	StoreIdentity identity;
	StoreIdentity rejected;
	std::vector<RegEntry> entries;
};
StoreCache g_store;
StoreIdentity g_mirror_identity;

/* All accesses to the parsed store and both identities hold StoreLock. */
bool loadStore(const std::wstring &path)
{
	std::string sp(path.begin(), path.end());
	struct stat st;
	if (lstat(sp.c_str(), &st) != 0) {
		if (errno != ENOENT)
			return false;
		g_store.identity = {};
		g_store.rejected = {};
		g_store.entries.clear();
		return true;
	}
	if (!S_ISREG(st.st_mode))
		return false;
	if (g_store.identity.matches(sp, st))
		return true;
	if (g_store.rejected.matches(sp, st))
		return false;
	switch (readStore({sp, st}, &g_store.entries)) {
	case StoreRead::retry:
		// File replacement, permission errors and I/O failures can clear.
		return false;
	case StoreRead::invalid:
		std::fprintf(stderr, "saucefx: preserving invalid or oversized registry %s\n", sp.c_str());
		g_store.rejected = {std::move(sp), st};
		return false;
	case StoreRead::complete:
		break;
	}
	g_store.rejected = {};
	g_store.identity = {std::move(sp), st};
	return true;
}

bool saveStore(const std::wstring &path)
{
	/* The entries have already been modified. Force a reload on failure. */
	const auto expected = std::move(g_store.identity);
	g_store.identity = {};
	return writeStore(std::string(path.begin(), path.end()), expected,
	                  g_store.entries, &g_store.identity);
}

/* Compare against the revalidated store, never just the in-memory controls:
 * another process may have changed or replaced the file since the last edit. */
bool putEntry(const std::wstring &key, const std::wstring &value)
{
	for (RegEntry &entry : g_store.entries) {
		if (entry.key == key) {
			if (entry.value == value)
				return false;
			entry.value = value;
			return true;
		}
	}
	g_store.entries.push_back({key, value});
	return true;
}

/* --- Hot-key mirror ----------------------------------------------------
 * The audio callback and its try-locked timer body only read the handful of
 * keys in g_hot[] (2 per buffer, 32 in the EQ poll, 8 in communicate, plus
 * 4 write-only val* keys touched by preset apply). Serving them from a fixed
 * atomic table keeps StoreLock/loadStore()/stat()/std::wstring allocation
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
	std::atomic<int64_t> state[2];
	const bool is_float2; /* format as %.2f (band keys) */
	/* A pending value takes precedence over the saved value, even while a
	 * refresh is publishing disk contents or a retry is still in flight. */
	std::atomic<int64_t> pending{kAbsentState};

	HotSlot(const wchar_t *s, bool float_key)
		: suffix(s), state{kAbsentState, kAbsentState}, is_float2(float_key) {}
};

/* A full refresh fills the inactive bank before publishing it. Readers
 * can keep using the previous complete bank even if a refresh is preempted.
 * All writers of the banked values are serialized by StoreLock. */
std::atomic<unsigned> g_active_bank{0};

// Retain parsed values of noncanonical controls alongside their banks.
// The public string API still returns the exact original spelling.
constexpr int kTunedTrack = 1;
constexpr int kEqOn = 2;
constexpr int kFirstBand = 3;
constexpr int kNumBands = 31;
std::atomic<int> g_parsed_track[2]{};
std::atomic<int> g_parsed_eq_on[2]{};
std::atomic<float> g_parsed_band[kNumBands][2]{};
static_assert(std::atomic<int>::is_always_lock_free &&
              std::atomic<float>::is_always_lock_free &&
              std::atomic<int64_t>::is_always_lock_free);

HotSlot g_hot[] = {
	{L"byAll", false},
	{DFXP_REGISTRY_DFX_TUNED_TRACK_PLAYING_WIDE, false}, // kTunedTrack
	{L"EQ\\on", false}, // kEqOn
	{L"EQ\\Band1", true}, // kFirstBand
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
	if (!std::isfinite(hundredths) || hundredths > 9e15 || hundredths < -9e15)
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

void slotStoreValue(int idx, const wchar_t *value, unsigned bank)
{
	int64_t raw = 0;
	int64_t state = parseHotValue(idx, value, &raw) ? raw : kInvalidState;
	const bool is_band = idx >= kFirstBand && idx < kFirstBand + kNumBands;
	if (state == kInvalidState && (idx == kTunedTrack || idx == kEqOn || is_band)) {
		// Match the fixed-size buffers, parsers and defaults used by
		// dfxp_SessionReadIntegerValue and the legacy EQ registry readers.
		wchar_t text[DFXP_REGISTRY_BUFFER_LENGTH];
		const size_t n = wcsnlen(value, DFXP_REGISTRY_BUFFER_LENGTH - 1);
		wmemcpy(text, value, n);
		text[n] = 0;
		if (is_band) {
			float gain;
			if (swscanf(text, L"%g\n", &gain) != 1 || !std::isfinite(gain))
				gain = 0;
			g_parsed_band[idx - kFirstBand][bank].store(gain, std::memory_order_release);
		} else {
			int valid = 0;
			const int fallback = idx == kEqOn ? 1 : 0;
			const int parsed = mthIsLong_Wide(text, &valid) == OKAY && valid ? _wtoi(text) : fallback;
			auto &slot = idx == kEqOn ? g_parsed_eq_on : g_parsed_track;
			slot[bank].store(parsed, std::memory_order_release);
		}
	}
	g_hot[idx].state[bank].store(state, std::memory_order_release);
}

struct LiveState {
	int64_t value;
	unsigned bank; // only needed for a noncanonical saved value
};

LiveState liveState(int idx)
{
	const auto &slot = g_hot[idx];
	const auto pending = slot.pending.load(std::memory_order_acquire);
	if (pending != kAbsentState)
		return {pending, 0};
	const auto bank = g_active_bank.load(std::memory_order_acquire);
	return {slot.state[bank].load(std::memory_order_acquire), bank};
}

int liveInteger(int idx, const std::atomic<int> parsed[2], int fallback)
{
	const auto [state, bank] = liveState(idx);
	if (state == kInvalidState)
		return parsed[bank].load(std::memory_order_acquire);
	return state == kAbsentState ? fallback : static_cast<int>(state);
}

/* Pending controls are separate from the disk snapshot so even an RT edit
 * made during the refresh remains visible. */
void primeHotMirrorLocked()
{
	const unsigned next = 1 - g_active_bank.load(std::memory_order_relaxed);
	bool seen[kHotKeyCount]{};
	for (const auto &entry : g_store.entries) {
		if (entry.key.compare(0, 2, L"4|") != 0)
			continue;
		int idx = matchHotKey(entry.key.c_str());
		if (idx >= 0) {
			seen[idx] = true;
			slotStoreValue(idx, entry.value.c_str(), next);
		}
	}
	for (int i = 0; i < kHotKeyCount; ++i)
		if (!seen[i])
			g_hot[i].state[next].store(kAbsentState, std::memory_order_release);
	g_active_bank.store(next, std::memory_order_release);
	g_mirror_identity = g_store.identity;
}

std::atomic<bool> g_mirror_primed{false};

/* Canonical DSP controls can run entirely from memory when the store is
 * unavailable. On recovery the writer merges them with the newly read file. */
constexpr wchar_t kHotPrefix[] = L"4|SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
std::mutex g_flusher_mtx;
std::condition_variable g_flusher_cv;
std::thread g_flusher_thread;
std::mutex g_flusher_lifecycle;
std::atomic<bool> g_flusher_stop{false};
std::atomic<bool> g_retrying{false};

/* The audio callback cannot take the worker's mutex. A condition variable
 * alone can lose a notification between the last check and entering wait.
 * A semaphore retains the notification across that gap, so a clean store
 * can sleep indefinitely. At most one token is outstanding across restarts. */
struct FlushSignal {
	sem_t token;
	const bool initialized = sem_init(&token, 0, 0) == 0;
	std::atomic<bool> posted{false};

	~FlushSignal()
	{
		if (initialized)
			sem_destroy(&token);
	}

	void post()
	{
		if (initialized && !posted.exchange(true, std::memory_order_acq_rel))
			sem_post(&token);
	}

	void wait()
	{
		if (!initialized) {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			return;
		}
		while (sem_wait(&token) < 0 && errno == EINTR) {}
		// Acquire edits coalesced after sem_post, including those made
		// between consuming the token and clearing the posted flag.
		posted.exchange(false, std::memory_order_acq_rel);
	}
};
FlushSignal g_flush_signal;

bool anyHotDirty()
{
	for (int i = 0; i < kHotKeyCount; ++i) {
		if (g_hot[i].pending.load(std::memory_order_acquire) != kAbsentState)
			return true;
	}
	return false;
}

/* RT-safe: no lock, no allocation (caller already parsed the value). */
void deferHotWrite(int idx, int64_t raw)
{
	g_hot[idx].pending.store(raw, std::memory_order_release);
	g_flush_signal.post();
}

/* Generic RT deferral for writes that miss the hot fast path: non-hot keys
 * (e.g. longest_buffer_msecs) and non-canonical hot values. The audio thread
 * must never take StoreLock or touch the file, so the entry is copied into a
 * fixed-size slot and the flusher applies it off the RT thread. Slots are
 * claimed with a CAS from EMPTY to FILLING, so producers never race the
 * consumer, which only retires READY slots. A full queue or an oversized
 * key/value reports NOT_OKAY instead of blocking.
 *
 * Slot index is not arrival order: a stale entry can sit in a high slot
 * (e.g. a previous drain failed or was deferred) while a newer write takes
 * a low slot. Each claim therefore takes the next value from the global
 * sequence counter, and the drain applies READY slots lowest-sequence-first
 * so the last write to a key always wins. */
struct DeferredRawWrite {
	std::atomic<int> state{0}; /* 0 empty, 1 filling, 2 ready */
	uint64_t seq = 0; /* arrival order; written before the READY release store */
	int root = 0;
	wchar_t key[256] = {};
	wchar_t value[64] = {};
};
DeferredRawWrite g_deferred_raw[8];
std::atomic<uint64_t> g_deferred_seq{0};

bool anyDeferredDirty()
{
	for (const auto &slot : g_deferred_raw)
		if (slot.state.load(std::memory_order_acquire) == 2)
			return true;
	return false;
}

/* Test-only publish hold: when armed, deferRawWrite parks between the
 * FILLING claim and the READY publish so a test can observe a slot held
 * in FILLING while a drain retires lower slots. Inert (one atomic load)
 * unless a test arms it via regShimTestSetDeferHold; never armed in
 * production, so production behaviour is unchanged. */
std::atomic<bool> g_test_defer_hold{false};
std::atomic<int> g_test_defer_held{0};
std::mutex g_test_defer_mtx;
std::condition_variable g_test_defer_cv;

void deferPublishHold()
{
	if (!g_test_defer_hold.load(std::memory_order_acquire))
		return;
	g_test_defer_held.fetch_add(1, std::memory_order_acq_rel);
	std::unique_lock<std::mutex> lk(g_test_defer_mtx);
	g_test_defer_cv.wait(lk, [] {
		return !g_test_defer_hold.load(std::memory_order_acquire);
	});
	g_test_defer_held.fetch_sub(1, std::memory_order_acq_rel);
}

bool deferRawWrite(int root, const wchar_t *key, const wchar_t *value)
{
	if (key == NULL || value == NULL ||
	    wcsnlen(key, sizeof(g_deferred_raw[0].key) / sizeof(wchar_t)) ==
		    sizeof(g_deferred_raw[0].key) / sizeof(wchar_t) ||
	    wcsnlen(value, sizeof(g_deferred_raw[0].value) / sizeof(wchar_t)) ==
		    sizeof(g_deferred_raw[0].value) / sizeof(wchar_t))
		return false;
	/* Mirror upsertOne's row-safety checks so a deferred entry can never
	 * corrupt the text store when the flusher applies it. */
	for (const wchar_t *p = key; *p; ++p)
		if (*p == L'\n' || *p == L'	')
			return false;
	for (const wchar_t *p = value; *p; ++p)
		if (*p == L'\n')
			return false;
	for (auto &slot : g_deferred_raw) {
		int expected = 0;
		if (!slot.state.compare_exchange_strong(expected, 1,
						std::memory_order_acq_rel))
			continue;
		/* Stamp arrival order at claim time, before the fill: a claim
		 * that loses the race to publish READY still keeps its place
		 * behind earlier claims. */
		slot.seq = g_deferred_seq.fetch_add(1, std::memory_order_acq_rel);
		slot.root = root;
		wcsncpy(slot.key, key, sizeof(slot.key) / sizeof(wchar_t) - 1);
		slot.key[sizeof(slot.key) / sizeof(wchar_t) - 1] = 0;
		wcsncpy(slot.value, value, sizeof(slot.value) / sizeof(wchar_t) - 1);
		slot.value[sizeof(slot.value) / sizeof(wchar_t) - 1] = 0;
		deferPublishHold();
		slot.state.store(2, std::memory_order_release);
		g_flush_signal.post();
		return true;
	}
	return false;
}

bool drainDeferredWrites(bool background = false)
{
	if (!anyHotDirty() && !anyDeferredDirty())
		return true;
	/* Serialize the snapshot with GUI writes and other drains. RT writers
	 * can keep replacing a pending value throughout the disk operation. */
	StoreLock lock;
	if ((background && g_open_batches) ||
	    (!anyHotDirty() && !anyDeferredDirty()))
		return true;
	// Mark failures before releasing StoreLock so a successful GUI save
	// cannot race past the worker's transition into its retry wait.
	auto failed = [background] {
		if (background)
			g_retrying.store(true, std::memory_order_release);
		return false;
	};
	const auto path = regFile();
	if (!loadStore(path))
		return failed();
	const bool changed = !g_mirror_identity.matches(g_store.identity.path,
		g_store.identity.info);
	bool modified = false;
	int64_t pending[kHotKeyCount];
	for (int i = 0; i < kHotKeyCount; ++i) {
		pending[i] = g_hot[i].pending.load(std::memory_order_acquire);
		if (pending[i] == kAbsentState)
			continue;
		wchar_t value[48];
		formatHotValue(pending[i], g_hot[i].is_float2, value, 48);
		modified |= putEntry(std::wstring(kHotPrefix) + g_hot[i].suffix, value);
	}
	/* Deferred RT writes that missed the hot fast path. A claim still in
	 * FILLING has already taken its sequence number; applying a later
	 * READY slot first would let its earlier sibling overwrite it, so let
	 * in-flight fills settle (two bounded copies) before collecting.
	 * Producers never take StoreLock, so this cannot deadlock. */
	for (int spin = 0; spin < 100000; ++spin) {
		bool filling = false;
		for (const auto &slot : g_deferred_raw)
			if (slot.state.load(std::memory_order_acquire) == 1) {
				filling = true;
				break;
			}
		if (!filling)
			break;
		std::this_thread::yield();
	}
	/* Copy the READY slots now; they stay claimed until the save below
	 * succeeds, so a producer cannot overwrite an entry being applied.
	 * Apply lowest-sequence-first: slot order is not arrival order, and
	 * putEntry upserts, so the last write to a key must be applied last. */
	struct RawPending {
		DeferredRawWrite *slot;
		uint64_t seq;
		int root;
		std::wstring key;
		std::wstring value;
	};
	std::vector<RawPending> raw_pending;
	for (auto &slot : g_deferred_raw) {
		if (slot.state.load(std::memory_order_acquire) != 2)
			continue;
		raw_pending.push_back({&slot, slot.seq, slot.root,
				       std::wstring(slot.key),
				       std::wstring(slot.value)});
	}
	std::sort(raw_pending.begin(), raw_pending.end(),
		  [](const RawPending &a, const RawPending &b) {
			  return a.seq < b.seq;
		  });
	for (const auto &entry : raw_pending)
		modified |= putEntry(std::to_wstring(entry.root) + L"|" + entry.key,
				     entry.value);
	if (modified && !saveStore(path))
		return failed();
	/* Retire only after the save succeeded (or was unnecessary because
	 * every entry already matched). A failed save leaves the slots READY
	 * for the next drain. */
	for (const auto &entry : raw_pending)
		entry.slot->state.store(0, std::memory_order_release);
	/* Recovery may have brought back a different registry. Refresh its
	 * other controls too, without overwriting newer in-memory edits. */
	if (changed)
		primeHotMirrorLocked();
	else
		g_mirror_identity = g_store.identity;
	for (int i = 0; i < kHotKeyCount; ++i) {
		if (pending[i] == kAbsentState)
			continue;
		const unsigned bank = g_active_bank.load(std::memory_order_relaxed);
		g_hot[i].state[bank].store(pending[i], std::memory_order_release);
		/* Only retire the exact value that reached disk. A newer write
		 * remains visible and will be included in the next drain. */
		g_hot[i].pending.compare_exchange_strong(pending[i], kAbsentState,
			std::memory_order_acq_rel);
	}
	if (!background && g_retrying.load(std::memory_order_acquire)) {
		// A synchronous control edit has already recovered the store.
		// Let the next audio edit wake the worker immediately.
		std::lock_guard<std::mutex> lk(g_flusher_mtx);
		g_retrying.store(false, std::memory_order_release);
		g_flusher_cv.notify_one();
	}
	return true;
}

void flusherThreadMain()
{
	constexpr auto first_retry = std::chrono::milliseconds(500);
	constexpr auto max_retry = std::chrono::milliseconds(30000);
	auto delay = first_retry;
	while (!g_flusher_stop.load(std::memory_order_acquire)) {
		if (drainDeferredWrites(true)) {
			g_retrying.store(false, std::memory_order_release);
			delay = first_retry;
			g_flush_signal.wait();
		} else {
			// A sustained outage should not wake twice per second all day.
			// RT edits coalesce while waiting. Quit and GUI recovery wake us.
			std::unique_lock<std::mutex> lk(g_flusher_mtx);
			const bool reset = g_flusher_cv.wait_for(lk, delay, [] {
				return g_flusher_stop.load(std::memory_order_acquire) ||
				       !g_retrying.load(std::memory_order_acquire);
			});
			delay = reset ? first_retry : std::min(delay * 2, max_retry);
		}
	}
}

void flushAndJoinFlusher()
{
	/* Serialize stop and restart without holding the worker's wait mutex
	 * across the join. The exit callback may follow an explicit shutdown. */
	std::lock_guard<std::mutex> lifecycle(g_flusher_lifecycle);
	if (g_flusher_thread.joinable()) {
		{
			std::lock_guard<std::mutex> lk(g_flusher_mtx);
			g_flusher_stop.store(true, std::memory_order_release);
			g_flush_signal.post();
			g_flusher_cv.notify_one();
		}
		g_flusher_thread.join();
	}
	/* RT edits can be pending even if no worker could start. */
	drainDeferredWrites();
}

void ensureFlusherStarted()
{
	std::lock_guard<std::mutex> lifecycle(g_flusher_lifecycle);
	if (g_flusher_thread.joinable())
		return;
	static bool atexit_registered = false;
	if (!atexit_registered) {
		/* A joinable std::thread static would std::terminate at exit;
		 * stop and drain the flusher before static destruction. */
		if (std::atexit(flushAndJoinFlusher) != 0)
			return;
		atexit_registered = true;
	}
	g_flusher_stop.store(false, std::memory_order_release);
	try {
		g_flusher_thread = std::thread(flusherThreadMain);
	} catch (const std::system_error &) {
		/* Keep the mirror live and retry on the next non-RT start.
		 * GUI saves and shutdown can drain edits synchronously. */
	}
}

void ensureMirrorPrimed()
{
	ensureFlusherStarted();
	if (g_mirror_primed.load(std::memory_order_acquire))
		return;
	StoreLock lock;
	if (g_mirror_primed.load(std::memory_order_relaxed))
		return;
	/* If startup cannot read the store, the empty mirror still lets the
	 * audio thread run without file I/O. A later sync can retry the read. */
	if (loadStore(regFile()))
		primeHotMirrorLocked();
	g_mirror_primed.store(true, std::memory_order_release);
}

int upsertOne(int root, const std::wstring &key, const std::wstring &value)
{
	const auto tag = std::to_wstring(root) + L"|";
	if (key.size() > kMaxStoreRowBytes - 2 - tag.size() ||
	    value.size() > kMaxStoreRowBytes - 2 - tag.size() - key.size())
		return NOT_OKAY;
	const std::wstring full = tag + key;
	/* Preserve original file bytes while rejecting new strings whose
	 * narrowed forms could split or invalidate a row. */
	const auto disallowed = [](wchar_t ch) {
		const auto byte = static_cast<char>(ch);
		return byte == '\0' || byte == '\n';
	};
	if (std::any_of(key.begin(), key.end(), [&](wchar_t ch) {
		    return disallowed(ch) || static_cast<char>(ch) == '\t';
	    }) || std::any_of(value.begin(), value.end(), disallowed))
		return NOT_OKAY;
	const int idx = root == REG_CURRENT_USER ? matchHotKey(key.c_str()) : -1;
	int64_t raw = 0;
	if (!g_rt_thread && !g_batch_depth)
		ensureMirrorPrimed();
	/* Publish canonical GUI controls immediately and attempt a synchronous
	 * save. Failure leaves the latest value queued for the background retry.
	 * Unknown keys and noncanonical strings still report storage errors. */
	if (!g_rt_thread && idx >= 0 && full == std::wstring(kHotPrefix) + g_hot[idx].suffix &&
	    parseHotValue(idx, value.c_str(), &raw)) {
		g_hot[idx].pending.store(raw, std::memory_order_release);
		if (!g_batch_depth && !drainDeferredWrites())
			g_flush_signal.post();
		return OKAY;
	}
	StoreLock lock;
	const auto path = regFile();
	if (!loadStore(path))
		return NOT_OKAY;
	const bool refresh = !g_mirror_primed.load(std::memory_order_relaxed) ||
		!g_mirror_identity.matches(g_store.identity.path, g_store.identity.info);
	if (putEntry(full, value) && !saveStore(path))
		return NOT_OKAY;

	if (refresh) {
		primeHotMirrorLocked();
		g_mirror_primed.store(true, std::memory_order_release);
	} else {
		if (idx >= 0)
			slotStoreValue(idx, value.c_str(), g_active_bank.load(std::memory_order_relaxed));
		g_mirror_identity = g_store.identity;
	}
	/* The published GUI value supersedes a still-pending older value. */
	if (idx >= 0)
		g_hot[idx].pending.store(kAbsentState, std::memory_order_release);
	return OKAY;
}

bool lookup(int root, const std::wstring &key, std::wstring *value)
{
	StoreLock lock;
	if (!loadStore(regFile()))
		return false;

	std::wstring full = std::to_wstring(root) + L"|" + key;
	for (const RegEntry &e : g_store.entries) {
		if (e.key == full) {
			*value = e.value;
			return true;
		}
	}
	return false;
}

} /* namespace */

extern "C" void regShimBeginWriteBatch(void)
{
	if (!g_batch_depth) {
		regShimSyncHotMirror();
		if (!g_mirror_primed.load(std::memory_order_acquire))
			ensureMirrorPrimed();
		StoreLock lock;
		++g_open_batches;
	}
	++g_batch_depth;
}

extern "C" void regShimEndWriteBatch(void)
{
	if (!g_batch_depth || --g_batch_depth)
		return;
	{
		StoreLock lock;
		--g_open_batches;
	}
	if (!drainDeferredWrites())
		g_flush_signal.post();
}

/* regWithoutKeyname.cpp */

int PT_DECLSPEC regCreateKey_Wide(int root, wchar_t *wcp_key_path, wchar_t *wcp_value)
{
	if (wcp_key_path == NULL)
		return NOT_OKAY;
	/* Phase 2: on the RT audio thread, a write to a primed hot key updates
	 * the mirror slot atomically and marks it dirty for the non-RT flusher
	 * -- no StoreLock, no file I/O, no allocation. The next RT read sees
	 * the new value immediately. A non-hot key is deferred into a
	 * fixed-size slot for the flusher instead of taking the synchronous
	 * locked path, so the audio callback never blocks on the store.
	 * Non-canonical hot values (never produced by the DSP) still take the
	 * locked path so the exact string is stored. */
	if (g_rt_thread &&
	    g_mirror_primed.load(std::memory_order_acquire)) {
		const int idx = root == REG_CURRENT_USER
					? matchHotKey(wcp_key_path)
					: -1;
		if (idx >= 0) {
			int64_t raw = 0;
			if (parseHotValue(idx, wcp_value ? wcp_value : L"", &raw)) {
				deferHotWrite(idx, raw);
				return OKAY;
			}
		} else {
			return deferRawWrite(root, wcp_key_path,
					     wcp_value ? wcp_value : L"")
				       ? OKAY
				       : NOT_OKAY;
		}
	}
	if (wcsnlen(wcp_key_path, kMaxStoreRowBytes) == kMaxStoreRowBytes ||
	    (wcp_value && wcsnlen(wcp_value, kMaxStoreRowBytes) == kMaxStoreRowBytes))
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
		const auto state = liveState(idx).value;
		if (state == kAbsentState)
			return OKAY;
		if (state != kInvalidState) {
			wchar_t buf[64];
			formatHotValue(state, g_hot[idx].is_float2,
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

	/* RT confinement for non-hot keys: once the mirror is primed, the
	 * audio thread never takes StoreLock for a key outside the hot
	 * table. Such reads return OKAY with the value marked absent
	 * WITHOUT looking the key up, so an absent return does not mean
	 * "key never set" — it means "not mirrored for the RT path".
	 * Session readers that miss fall back to their defaults, as they
	 * did when the key was absent. (The only RT-reachable non-hot
	 * key, byBand gains, is statically dead, so this path is a
	 * safety net, not a data source.) Non-canonical hot values keep
	 * the locked exact-string fallback below. */
	if (g_rt_thread && idx < 0 &&
	    g_mirror_primed.load(std::memory_order_acquire))
		return OKAY;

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

extern "C" int regShimTunedTrackPlaying(void)
{
	return liveInteger(kTunedTrack, g_parsed_track, 0);
}

extern "C" int regShimEqOn(void)
{
	return liveInteger(kEqOn, g_parsed_eq_on, 1);
}

extern "C" float regShimEqBand(int band, float current)
{
	if (band < 1 || band > kNumBands)
		return 0;
	const auto [state, bank] = liveState(kFirstBand + band - 1);
	if (state == kInvalidState)
		return g_parsed_band[band - 1][bank].load(std::memory_order_acquire);
	// Compare the same way as "%.2f", including "-0.00". Promoting the
	// float before multiplication keeps ties at half a hundredth exact.
	const auto hundredths = state == kAbsentState || state == kNegZeroState ? 0 : state;
	if (std::nearbyint(static_cast<double>(current) * 100) == hundredths &&
	    (hundredths != 0 || std::signbit(current) == (state == kNegZeroState)))
		return current;
	return state == kNegZeroState ? -0.0f : static_cast<float>(hundredths / 100.0);
}

extern "C" void regShimPrimeHotMirror(void)
{
	ensureMirrorPrimed();
}

extern "C" void regShimSyncHotMirror(void)
{
	// The outer batch already refreshed the mirror. A per-control sync
	// here would write each intermediate state of a session to disk.
	if (g_batch_depth)
		return;
	ensureFlusherStarted();
	/* A failed drain leaves the pending controls live. Avoid refreshing
	 * from disk until we can merge them successfully. */
	if (!drainDeferredWrites())
		return;
	StoreLock lock;
	if (!loadStore(regFile()))
		return;
	if (g_mirror_primed.load(std::memory_order_relaxed) &&
	    g_mirror_identity.matches(g_store.identity.path, g_store.identity.info))
		return;
	primeHotMirrorLocked();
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

/* Test-only deferred-queue controls. Inert unless a test arms the hold;
 * never called from production code. */
extern "C" void regShimTestSetDeferHold(int on)
{
	g_test_defer_hold.store(on != 0, std::memory_order_release);
	if (!on) {
		std::lock_guard<std::mutex> lk(g_test_defer_mtx);
		g_test_defer_cv.notify_all();
	}
}

extern "C" int regShimTestDeferHeldCount(void)
{
	return g_test_defer_held.load(std::memory_order_acquire);
}

/* Synchronous drain without (re)starting the background flusher, so a
 * test can drain at a controlled point with no concurrent background
 * drain racing slot assignment. */
extern "C" void regShimTestDrain(void)
{
	drainDeferredWrites();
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
