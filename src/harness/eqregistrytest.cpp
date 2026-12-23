/*
 * Regression coverage for EQ control versus audio-thread registry polling.
 *
 * This test deliberately needs no PipeWire server: one thread drives the
 * real DfxDsp audio callback while the main thread performs the same 31-band
 * updates used by the GUI. It also verifies that an immediately saved preset
 * round-trips the current (not previously selected) EQ gains, that the
 * RT-side try* entry points defer instead of blocking while GUI-style threads
 * hammer the engine control lock, and that a prefetched preset snapshot still
 * applies after its .fac file has been deleted (no file access on the RT path).
 */

#include <DfxDsp.h>

#include "reg.h"
#include "reg_linux.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>
#include <sys/wait.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

constexpr int kMaxBands = 32;
constexpr int kFramesPerBuffer = 256;
constexpr int kHotKeyExpected = 46;

/* Marks the calling thread as the real-time audio thread for the registry
 * shim's locked-entry counter. */
struct RtThreadMarker {
	RtThreadMarker() { regShimSetRtThread(1); }
	~RtThreadMarker() { regShimSetRtThread(0); }
};

std::string asciiFromWide(const std::wstring &w)
{
	std::string s;
	s.reserve(w.size());
	for (wchar_t c : w)
		s.push_back(static_cast<char>(c));
	return s;
}

/* Rewrite one entry in the registry file as an external process would, so
 * the shim's stat/mtime refresh path is exercised. */
bool editRegistryFileValue(const fs::path &file, const wchar_t *suffix,
			   const wchar_t *new_value)
{
	std::string target = "4|SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\" +
			     asciiFromWide(std::wstring(suffix));
	std::string value = asciiFromWide(std::wstring(new_value));
	std::vector<std::string> lines;
	bool replaced = false;
	{
		std::ifstream in(file);
		std::string line;
		while (std::getline(in, line)) {
			size_t tab = line.find('\t');
			if (tab != std::string::npos &&
			    line.substr(0, tab) == target) {
				lines.push_back(target + "\t" + value);
				replaced = true;
			} else {
				lines.push_back(line);
			}
		}
	}
	if (!replaced)
		lines.push_back(target + "\t" + value);
	std::ofstream out(file, std::ios::trunc);
	if (!out.is_open())
		return false;
	for (const std::string &line : lines)
		out << line << '\n';
	out.flush();
	return out.good();
}

struct RtReadResult {
	int rc = -1;
	int exists = 0;
	std::wstring value;
};

RtReadResult readKeyOnRtThread(const std::wstring &key)
{
	RtReadResult result;
	std::thread reader([&result, &key]() {
		RtThreadMarker marker;
		wchar_t buf[256] = {0};
		std::wstring key_copy = key;
		int exists = 0;
		result.rc = regReadKey_Wide(REG_CURRENT_USER, &key_copy[0],
					    &exists, buf, 256);
		result.exists = exists;
		if (exists)
			result.value = buf;
	});
	reader.join();
	return result;
}

bool expectRtValue(const std::wstring &key, const wchar_t *expected,
		   const char *what)
{
	RtReadResult r = readKeyOnRtThread(key);
	if (r.rc != 0 || r.exists != 1 || r.value != expected) {
		std::fprintf(stderr,
			"FAIL %s: rc=%d exists=%d value='%ls' expected='%ls'\n",
			what, r.rc, r.exists, r.value.c_str(), expected);
		return false;
	}
	return true;
}

/* Parse the on-disk registry store into suffix -> value (the store is ASCII
 * "4|SOFTWARE\\DFX\\...\\LASTUSED_DFXP\\<suffix>	<value>" lines). */
std::map<std::string, std::string> readRegistryStore(const fs::path &file)
{
	std::map<std::string, std::string> out;
	std::ifstream in(file);
	std::string line;
	const std::string marker = "LASTUSED_DFXP\\";
	while (std::getline(in, line)) {
		size_t tab = line.find('	');
		if (tab == std::string::npos)
			continue;
		std::string key = line.substr(0, tab);
		size_t pos = key.find(marker);
		if (pos == std::string::npos)
			continue;
		out[key.substr(pos + marker.size())] = line.substr(tab + 1);
	}
	return out;
}

class AudioPump
{
public:
	explicit AudioPump(DfxDsp &dsp) : dsp_(dsp), thread_(&AudioPump::run, this) {}

	~AudioPump()
	{
		stop_.store(true, std::memory_order_release);
		pause_requested_.store(false, std::memory_order_release);
		if (thread_.joinable())
			thread_.join();
	}

	unsigned long buffers() const
	{
		return buffers_.load(std::memory_order_acquire);
	}

	bool waitForBuffers(unsigned long target)
	{
		auto deadline = std::chrono::steady_clock::now() + 3s;
		while (buffers() < target && !failed_.load(std::memory_order_acquire)) {
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(100us);
		}
		return !failed_.load(std::memory_order_acquire);
	}

	bool pause()
	{
		pause_requested_.store(true, std::memory_order_release);
		auto deadline = std::chrono::steady_clock::now() + 3s;
		while (!paused_.load(std::memory_order_acquire) &&
		       !failed_.load(std::memory_order_acquire)) {
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(100us);
		}
		return !failed_.load(std::memory_order_acquire);
	}

	void resume()
	{
		pause_requested_.store(false, std::memory_order_release);
		/* Do not let the next control update outrun the worker's resume;
		 * each iteration should genuinely overlap a live audio callback. */
		while (paused_.load(std::memory_order_acquire) &&
		       !failed_.load(std::memory_order_acquire))
			std::this_thread::sleep_for(50us);
	}

private:
	void run()
	{
		RtThreadMarker rt_marker;
		std::vector<float> audio(kFramesPerBuffer * 2, 0.0f);
		while (!stop_.load(std::memory_order_acquire)) {
			if (pause_requested_.load(std::memory_order_acquire)) {
				paused_.store(true, std::memory_order_release);
				while (pause_requested_.load(std::memory_order_acquire) &&
				       !stop_.load(std::memory_order_acquire))
					std::this_thread::sleep_for(50us);
				paused_.store(false, std::memory_order_release);
				continue;
			}

			int rc = dsp_.processAudio(
				reinterpret_cast<short int *>(audio.data()),
				reinterpret_cast<short int *>(audio.data()),
				kFramesPerBuffer, false);
			if (rc != 0) {
				failed_.store(true, std::memory_order_release);
				return;
			}
			buffers_.fetch_add(1, std::memory_order_release);
			std::this_thread::yield();
		}
	}

	DfxDsp &dsp_;
	std::atomic<bool> stop_{false};
	std::atomic<bool> pause_requested_{false};
	std::atomic<bool> paused_{false};
	std::atomic<bool> failed_{false};
	std::atomic<unsigned long> buffers_{0};
	std::thread thread_;
};

bool checkGains(DfxDsp &dsp, const std::array<float, kMaxBands> &expected,
		int bands, const char *phase, int iteration)
{
	for (int band = 0; band < bands; ++band) {
		float actual = dsp.getEqBandBoostCut(band);
		if (std::fabs(actual - expected[band]) > 0.26f) {
			std::fprintf(stderr,
				"FAIL %s iteration %d band %d: expected %.2f, got %.2f\n",
				phase, iteration, band, expected[band], actual);
			return false;
		}
	}
	return true;
}

void setPattern(DfxDsp &dsp, std::array<float, kMaxBands> *expected,
		int bands, int seed)
{
	for (int band = 0; band < bands; ++band) {
		(*expected)[band] =
			static_cast<float>(((seed * 7 + band * 13) % 25) - 12) * 0.5f;
		dsp.setEqBandBoostCut(band, (*expected)[band]);
	}
}

struct HotKeyCase {
	const wchar_t *suffix;
	bool is_float2;
};

bool runShimChecks(const fs::path &registry)
{
	const std::wstring prefix = L"SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
	auto full = [&](const wchar_t *suffix) { return prefix + suffix; };
	auto writeKey = [](const std::wstring &k, const wchar_t *v) {
		std::wstring kc = k;
		std::wstring vc = v;
		return regCreateKey_Wide(REG_CURRENT_USER, &kc[0], &vc[0]) == 0;
	};
	bool ok = true;

	if (regShimHotKeyCount() != kHotKeyExpected) {
		std::fprintf(stderr, "FAIL hot key count: %d expected %d\n",
			regShimHotKeyCount(), kHotKeyExpected);
		ok = false;
	}
	if (regShimIsHotKey(full(L"byAll").c_str()) < 0) {
		std::fprintf(stderr, "FAIL byAll not recognized as hot key\n");
		ok = false;
	}
	if (regShimIsHotKey(full(L"byAllX").c_str()) != -1 ||
	    regShimIsHotKey(full(L"EQ\\Band32").c_str()) != -1 ||
	    regShimIsHotKey(full(L"unknownKey").c_str()) != -1 ||
	    regShimIsHotKey(L"SOFTWARE\\OTHER\\13\\23\\LASTUSED_DFXP\\byAll") != -1) {
		std::fprintf(stderr, "FAIL suffix table matched a non-hot key\n");
		ok = false;
	}

	/* First-prime path: with a fresh store and nothing primed yet, when the
	 * very first registry access is a write (upsertOne first=true), the
	 * whole table must be built and RT reads served lock-free. Runs in a
	 * forked child so the parent's lazy-prime state stays untouched. */
	{
		fs::path child_registry =
			registry.parent_path() / "registry-first-write.txt";
		std::string child_path = child_registry.string();
		pid_t pid = fork();
		if (pid == 0) {
			setenv("FXSOUND_REG_FILE", child_path.c_str(), 1);
			regShimResetRtLockCount();
			std::wstring key = full(L"byAll");
			std::wstring val = L"42";
			bool wrote = regCreateKey_Wide(REG_CURRENT_USER, &key[0],
						       &val[0]) == 0;
			RtReadResult r = readKeyOnRtThread(key);
			RtReadResult missing = readKeyOnRtThread(full(L"byHeadphone"));
			bool locks = regShimRtLockCount() != 0;
			fflush(NULL);
			_exit(wrote && r.rc == 0 && r.exists == 1 &&
				      r.value == L"42" && missing.rc == 0 &&
				      missing.exists == 0 && !locks
				      ? 0
				      : 1);
		}
		int status = 0;
		if (pid < 0 || waitpid(pid, &status, 0) != pid ||
		    !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			std::fprintf(stderr,
				"FAIL first-write upsert did not prime the mirror lock-free\n");
			ok = false;
		}
	}

	/* Priming order: an RT-marked thread reading before the mirror is
	 * primed must fall back to the locked store (and must not crash),
	 * then a non-RT access primes the mirror and RT reads go lock-free. */
	regShimResetRtLockCount();
	{
		RtReadResult pre = readKeyOnRtThread(full(L"byAll"));
		if (pre.rc != 0 || pre.exists != 0) {
			std::fprintf(stderr,
				"FAIL pre-prime RT read: rc=%d exists=%d\n",
				pre.rc, pre.exists);
			ok = false;
		}
		if (regShimRtLockCount() == 0) {
			std::fprintf(stderr,
				"FAIL pre-prime RT read did not take locked fallback\n");
			ok = false;
		}
	}
	{
		/* Ordinary non-RT read on the main thread lazily primes. */
		std::wstring key = full(L"byAll");
		wchar_t buf[64] = {0};
		int exists = 0;
		regReadKey_Wide(REG_CURRENT_USER, &key[0], &exists, buf, 64);
		if (exists != 0) {
			std::fprintf(stderr, "FAIL unexpected byAll before write\n");
			ok = false;
		}
	}
	regShimResetRtLockCount();

	/* Absent mirrored key: exists=FALSE without touching the store lock. */
	RtReadResult absent = readKeyOnRtThread(full(L"dfxTunedTrackPlaying"));
	if (absent.rc != 0 || absent.exists != 0) {
		std::fprintf(stderr, "FAIL absent hot key: rc=%d exists=%d\n",
			absent.rc, absent.exists);
		ok = false;
	}
	if (regShimRtLockCount() != 0) {
		std::fprintf(stderr,
			"FAIL RT read locked the store after lazy priming (%llu)\n",
			regShimRtLockCount());
		ok = false;
	}

	/* Every claimed hot key: write through the registry API then read it
	 * back on an RT-marked thread, exact string and no lock. */
	static const HotKeyCase cases[] = {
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
	static_assert(sizeof(cases) / sizeof(cases[0]) == kHotKeyExpected,
		      "harness hot key list must match the shim table");
	for (const HotKeyCase &c : cases) {
		const std::wstring key = full(c.suffix);
		const wchar_t *value = c.is_float2 ? L"0.00" : L"0";
		std::string label = asciiFromWide(c.suffix);
		if (!writeKey(key, value) ||
		    !expectRtValue(key, value, label.c_str()))
			ok = false;
	}

	/* A write to a key outside the hot table (including an unknown key and
	 * a hot-looking band beyond the table) must leave every slot intact. */
	regShimResetRtLockCount();
	if (!writeKey(full(L"notAHotKey"), L"123") ||
	    !writeKey(full(L"EQ\\Band32"), L"0.00")) {
		std::fprintf(stderr, "FAIL non-hot key write\n");
		ok = false;
	}
	for (const HotKeyCase &c : cases) {
		const std::wstring key = full(c.suffix);
		const wchar_t *value = c.is_float2 ? L"0.00" : L"0";
		std::string label = asciiFromWide(c.suffix);
		if (!expectRtValue(key, value, label.c_str()))
			ok = false;
	}
	if (regShimRtLockCount() != 0) {
		std::fprintf(stderr,
			"FAIL non-hot write disturbed the lock-free mirror (%llu locks)\n",
			regShimRtLockCount());
		ok = false;
	}
	regShimResetRtLockCount();

	/* Negative zero written by the app (%.2f of a tiny negative band)
	 * must stay canonical and lock-free. */
	const std::wstring band_key = full(L"EQ\\Band17");
	if (!writeKey(band_key, L"-0.00") ||
	    !expectRtValue(band_key, L"-0.00", "negative zero band")) {
		ok = false;
	}
	if (regShimRtLockCount() != 0) {
		std::fprintf(stderr,
			"FAIL negative zero fell back to the locked store\n");
		ok = false;
	}

	/* Non-canonical external value: must not be rounded/precision-lost;
	 * the fallback returns the exact stored string. */
	regShimResetRtLockCount();
	if (!writeKey(band_key, L"3.505"))
		ok = false;
	if (!expectRtValue(band_key, L"3.505", "non-canonical fallback"))
		ok = false;
	if (regShimRtLockCount() == 0) {
		std::fprintf(stderr,
			"FAIL non-canonical value did not use locked fallback\n");
		ok = false;
	}
	regShimResetRtLockCount();
	if (!writeKey(band_key, L"0.00"))
		ok = false;

	/* Non-canonical integer ("01"): must fall back to the exact string,
	 * not be rewritten as "1". Also INT64_MIN, which would alias the
	 * internal absent sentinel and read back as exists=0, must be
	 * rejected into the exact-string fallback. */
	const std::wstring by_all_key = full(L"byAll");
	regShimResetRtLockCount();
	if (!writeKey(by_all_key, L"01") ||
	    !expectRtValue(by_all_key, L"01", "non-canonical integer fallback"))
		ok = false;
	if (regShimRtLockCount() == 0) {
		std::fprintf(stderr,
			"FAIL non-canonical integer did not use locked fallback\n");
		ok = false;
	}
	regShimResetRtLockCount();
	if (!writeKey(by_all_key, L"-9223372036854775808") ||
	    !expectRtValue(by_all_key, L"-9223372036854775808",
			   "int64 sentinel fallback"))
		ok = false;
	if (regShimRtLockCount() == 0) {
		std::fprintf(stderr,
			"FAIL int64 sentinel value did not use locked fallback\n");
		ok = false;
	}
	regShimResetRtLockCount();
	if (!writeKey(by_all_key, L"0"))
		ok = false;

	/* Write-through visibility and float band formatting on the RT thread. */
	const std::wstring headphone = full(L"byHeadphone");
	if (!writeKey(headphone, L"1"))
		ok = false;
	if (!expectRtValue(headphone, L"1", "write-through integer"))
		ok = false;

	if (!writeKey(band_key, L"3.50") ||
	    !expectRtValue(band_key, L"3.50", "float band formatting"))
		ok = false;
	if (!writeKey(band_key, L"-1.25") ||
	    !expectRtValue(band_key, L"-1.25", "negative float band formatting"))
		ok = false;

	/* External file edit + non-RT sync refresh. The value grows a char so
	 * the store's size/mtime key changes deterministically. */
	if (!editRegistryFileValue(registry, L"byHeadphone", L"11")) {
		std::fprintf(stderr, "FAIL could not edit registry file\n");
		ok = false;
	}
	regShimSyncHotMirror();
	if (!expectRtValue(headphone, L"11", "external edit refresh"))
		ok = false;
	if (!writeKey(headphone, L"1"))
		ok = false;

	/* External edit followed by a DIRECT hot-key write (no sync first):
	 * upsertOne must notice the file changed under the mirror and full
	 * re-prime, so the externally edited key is not stranded stale. */
	if (!editRegistryFileValue(registry, L"byHeadphone", L"11")) {
		std::fprintf(stderr, "FAIL could not edit registry file (stale probe)\n");
		ok = false;
	}
	if (!writeKey(by_all_key, L"2"))
		ok = false;
	regShimSyncHotMirror();
	if (!expectRtValue(headphone, L"11", "external edit before direct write") ||
	    !expectRtValue(by_all_key, L"2", "direct write after external edit"))
		ok = false;
	if (regShimRtLockCount() != 0) {
		std::fprintf(stderr,
			"FAIL external-edit refresh fell back to locked lookup\n");
		ok = false;
	}
	if (!writeKey(headphone, L"1") || !writeKey(by_all_key, L"0"))
		ok = false;

	if (regShimRtLockCount() != 0) {
		std::fprintf(stderr,
			"FAIL RT thread locked the registry store %llu time(s) in shim checks\n",
			regShimRtLockCount());
		ok = false;
	}

	/* Saturate the writer while an RT-marked reader loops: no lock and no
	 * torn/unexpected value. */
	regShimResetRtLockCount();
	{
		std::atomic<bool> stop{false};
		std::atomic<bool> bad{false};
		std::atomic<unsigned long> reads{0};
		std::thread reader([&]() {
			RtThreadMarker marker;
			std::wstring kc = headphone;
			wchar_t buf[256];
			while (!stop.load(std::memory_order_acquire)) {
				int exists = 0;
				int rc = regReadKey_Wide(REG_CURRENT_USER,
					&kc[0], &exists, buf, 256);
				if (rc != 0 || !exists ||
				    (std::wstring(buf) != L"1" &&
				     std::wstring(buf) != L"2")) {
					bad.store(true, std::memory_order_release);
					break;
				}
				reads.fetch_add(1, std::memory_order_relaxed);
			}
		});
		for (int i = 0; i < 100 && !bad.load(std::memory_order_acquire); ++i) {
			if (!writeKey(headphone, (i & 1) ? L"1" : L"2")) {
				bad.store(true, std::memory_order_release);
				break;
			}
		}
		stop.store(true, std::memory_order_release);
		reader.join();
		if (bad.load(std::memory_order_acquire)) {
			std::fprintf(stderr, "FAIL concurrent mirror read/write\n");
			ok = false;
		}
		if (reads.load(std::memory_order_relaxed) == 0) {
			std::fprintf(stderr, "FAIL no RT reads during concurrency test\n");
			ok = false;
		}
		if (regShimRtLockCount() != 0) {
			std::fprintf(stderr,
				"FAIL RT thread locked the store %llu time(s) during concurrent writes\n",
				regShimRtLockCount());
			ok = false;
		}
		writeKey(headphone, L"1");
	}

	if (ok)
		std::printf("PASS registry shim mirror: 46 keys, lock-free RT reads, write-through, refresh\n");
	return ok;
}

} /* namespace */

int main(int argc, char **argv)
{
	int iterations = argc > 1 ? std::atoi(argv[1]) : 250;
	if (iterations < 1)
		iterations = 1;

	char temp_pattern[] = "/tmp/saucefx-eq-registry-test-XXXXXX";
	char *temp_dir = mkdtemp(temp_pattern);
	if (temp_dir == nullptr) {
		std::perror("mkdtemp");
		return 1;
	}
	fs::path work_dir(temp_dir);
	fs::path registry = work_dir / "registry.txt";
	if (setenv("FXSOUND_REG_FILE", registry.c_str(), 1) != 0) {
		std::perror("setenv");
		fs::remove_all(work_dir);
		return 1;
	}

	int result = 0;
	if (!runShimChecks(registry)) {
		fs::remove_all(work_dir);
		return 1;
	}
	{
		DfxDsp dsp;
		if (dsp.setSignalFormat(32, 2, 48000, 32) != 0) {
			std::fprintf(stderr, "FAIL setSignalFormat\n");
			fs::remove_all(work_dir);
			return 1;
		}
		dsp.powerOn(true);

		int bands = dsp.getNumEqBands();
		if (bands < 1 || bands > kMaxBands) {
			std::fprintf(stderr, "FAIL invalid EQ band count: %d\n", bands);
			fs::remove_all(work_dir);
			return 1;
		}

		regShimResetRtLockCount();
		AudioPump pump(dsp);
		std::array<float, kMaxBands> expected{};
		int mismatches = 0;
		if (!pump.waitForBuffers(1)) {
			std::fprintf(stderr, "FAIL audio pump did not start\n");
			fs::remove_all(work_dir);
			return 1;
		}

		for (int iteration = 0; iteration < iterations; ++iteration) {
			unsigned long before = pump.buffers();
			setPattern(dsp, &expected, bands, iteration);
			if (!pump.waitForBuffers(before + 3) || !pump.pause()) {
				std::fprintf(stderr, "FAIL audio pump stalled during race test\n");
				result = 1;
				break;
			}
			if (!checkGains(dsp, expected, bands, "registry race", iteration))
				++mismatches;
			pump.resume();
		}

		if (mismatches != 0) {
			std::fprintf(stderr, "FAIL mismatched iterations: %d/%d\n",
				mismatches, iterations);
			result = 1;
		} else if (result == 0) {
			std::printf("PASS registry race: 0/%d mismatched iterations\n",
				iterations);
		}

		/* Capture freshly edited gains immediately, then prove that loading
		 * the generated preset restores exactly that coherent snapshot. */
		pump.resume();
		setPattern(dsp, &expected, bands, iterations + 17);
		std::wstring preset_name = L"EQ roundtrip";
		std::string preset_dir_utf8 = work_dir.string();
		std::wstring preset_dir(preset_dir_utf8.begin(), preset_dir_utf8.end());
		if (dsp.savePreset(preset_name, preset_dir) != 0) {
			std::fprintf(stderr, "FAIL savePreset\n");
			result = 1;
		} else {
			fs::path preset_path = work_dir / "EQ roundtrip.fac";
			if (!fs::exists(preset_path) || fs::file_size(preset_path) == 0) {
				std::fprintf(stderr, "FAIL saved preset is missing or empty\n");
				result = 1;
			} else {
				std::array<float, kMaxBands> changed{};
				setPattern(dsp, &changed, bands, iterations + 41);
				std::string preset_path_utf8 = preset_path.string();
				std::wstring wide_path(preset_path_utf8.begin(),
					preset_path_utf8.end());
				if (dsp.loadPreset(wide_path) != 0) {
					std::fprintf(stderr, "FAIL loadPreset roundtrip\n");
					result = 1;
				} else {
					unsigned long before = pump.buffers();
					if (!pump.waitForBuffers(before + 3) || !pump.pause()) {
						std::fprintf(stderr,
							"FAIL audio pump stalled during preset roundtrip\n");
						result = 1;
					} else {
						if (!checkGains(dsp, expected, bands,
								"preset roundtrip", 0))
							result = 1;
						DfxPreset info = dsp.getPresetInfo(wide_path);
						if (info.name != preset_name) {
							std::fprintf(stderr,
								"FAIL preset name did not round-trip\n");
							result = 1;
						}
						pump.resume();
					}
				}
			}
		}

		if (result == 0)
			std::printf("PASS preset save/load preserved all %d EQ gains\n", bands);

		/* The RT-side entry points must defer, never block. Hammer the
		 * blocking setters from GUI-style threads while this thread plays
		 * the audio callback: the busy codes must be observable (a
		 * blocking implementation could never return them), the busy
		 * returns must be near-instant, and once the hammering stops the
		 * deferred operations must land. The pump pauses so the only
		 * lock contenders are the hammers. */
		if (result == 0 && !pump.pause()) {
			std::fprintf(stderr, "FAIL audio pump did not pause for the rt lock test\n");
			result = 1;
		}
		if (result == 0) {
			std::wstring rt_preset_name = L"RT lock probe";
			std::string rt_dir_utf8 = work_dir.string();
			std::wstring rt_dir(rt_dir_utf8.begin(), rt_dir_utf8.end());
			fs::path rt_preset_path = work_dir / "RT lock probe.fac";
			std::string rt_path_utf8 = rt_preset_path.string();
			std::wstring wide_rt_path(rt_path_utf8.begin(), rt_path_utf8.end());
			fs::path missing_path = work_dir / "no-such-preset.fac";
			std::string missing_utf8 = missing_path.string();
			std::wstring wide_missing(missing_utf8.begin(), missing_utf8.end());

			if (dsp.savePreset(rt_preset_name, rt_dir) != 0) {
				std::fprintf(stderr, "FAIL savePreset for the rt lock probe\n");
				result = 1;
			} else if (dsp.prefetchPreset(wide_missing) != NULL) {
				std::fprintf(stderr,
					"FAIL prefetchPreset on a missing preset did not fail\n");
				result = 1;
			} else if (dsp.tryApplyPreset(NULL) != -1) {
				std::fprintf(stderr,
					"FAIL tryApplyPreset(NULL) did not report -1\n");
				result = 1;
			} else {
				DfxPresetSnapshot *snapshot = dsp.prefetchPreset(wide_rt_path);
				if (snapshot == NULL) {
					std::fprintf(stderr,
						"FAIL prefetchPreset on a valid preset failed\n");
					result = 1;
				} else {
					/* Pin "no file access on the RT path": parse the
					 * preset on this (caller) thread, then delete the
					 * .fac before every tryApplyPreset() call. The RT
					 * entry point only receives the parsed snapshot,
					 * so a surviving apply proves it never reopened the
					 * file. */
					std::error_code ec;
					fs::remove(rt_preset_path, ec);
					if (ec || fs::exists(rt_preset_path)) {
						std::fprintf(stderr,
							"FAIL could not delete the preset before the "
							"rt apply (%s)\n", ec.message().c_str());
						result = 1;
					} else {
						std::array<float, kMaxBands> changed{};
						setPattern(dsp, &changed, bands, iterations + 73);
						std::atomic<unsigned long> epoch{5};
						int stale_rc =
							dsp.tryApplyPreset(snapshot, &epoch, 4);
						if (stale_rc != 2) {
							std::fprintf(stderr,
								"FAIL superseded tryApplyPreset returned %d "
								"(expected 2)\n", stale_rc);
							result = 1;
						} else if (!checkGains(dsp, changed, bands,
								   "superseded preset", 0)) {
							result = 1;
						} else if (dsp.tryApplyPreset(snapshot, &epoch, 5) != 0) {
							std::fprintf(stderr,
								"FAIL tryApplyPreset on a prefetched "
								"snapshot failed after deleting the .fac\n");
							result = 1;
						} else if (!checkGains(dsp, expected, bands,
								   "prefetched preset", 0)) {
							result = 1;
						} else if (!dsp.tryPowerOn(true)) {
							std::fprintf(stderr,
								"FAIL tryPowerOn failed while uncontended\n");
							result = 1;
						} else {
							std::atomic<bool> hammer_stop{false};
							auto hammer = [&]() {
								while (!hammer_stop.load(std::memory_order_relaxed)) {
									for (int band = 0; band < bands; ++band)
										dsp.setEqBandBoostCut(band, 0.25f);
									for (int effect = 0;
									     effect < static_cast<int>(DfxDsp::Effect::NumEffects);
									     ++effect)
										dsp.setEffectValue(
											static_cast<DfxDsp::Effect>(effect), 2.0f);
								}
							};
							std::thread gui1(hammer), gui2(hammer);

							bool saw_busy_power = false;
							bool saw_busy_preset = false;
							unsigned long power_tries = 0, power_busy = 0;
							unsigned long preset_tries = 0, preset_busy = 0;
							long long worst_busy_power_us = 0;
							long long worst_power_us = 0;
							long long worst_preset_ms = 0;
							auto deadline = std::chrono::steady_clock::now() + 10s;
							while ((!saw_busy_power || !saw_busy_preset) &&
							       std::chrono::steady_clock::now() < deadline) {
								auto t0 = std::chrono::steady_clock::now();
								bool powered = dsp.tryPowerOn(true);
								long long power_us = std::chrono::duration_cast<
									std::chrono::microseconds>(
									std::chrono::steady_clock::now() - t0).count();
								++power_tries;
								if (power_us > worst_power_us)
									worst_power_us = power_us;
								if (!powered) {
									saw_busy_power = true;
									++power_busy;
									if (power_us > worst_busy_power_us)
										worst_busy_power_us = power_us;
								}

								t0 = std::chrono::steady_clock::now();
								int rc = dsp.tryApplyPreset(snapshot);
								long long preset_ms = std::chrono::duration_cast<
									std::chrono::milliseconds>(
									std::chrono::steady_clock::now() - t0).count();
								++preset_tries;
								if (preset_ms > worst_preset_ms)
									worst_preset_ms = preset_ms;
								if (rc == 1) {
									saw_busy_preset = true;
									++preset_busy;
								} else if (rc != 0) {
									std::fprintf(stderr,
										"FAIL tryApplyPreset under contention returned %d\n",
										rc);
									result = 1;
									break;
								}
							}

							hammer_stop.store(true, std::memory_order_release);
							gui1.join();
							gui2.join();

							if (!saw_busy_power || !saw_busy_preset) {
								std::fprintf(stderr,
									"FAIL rt lock deferral never observed the busy code "
									"(power %lu/%lu, preset %lu/%lu)\n",
									power_busy, power_tries, preset_busy, preset_tries);
								result = 1;
							} else if (worst_busy_power_us > 5000) {
								std::fprintf(stderr,
									"FAIL a busy tryPowerOn took %lld us\n",
									worst_busy_power_us);
								result = 1;
							} else if (worst_power_us > 1000000 || worst_preset_ms > 1000) {
								std::fprintf(stderr,
									"FAIL an rt try* call blocked (power %lld us, "
									"preset %lld ms)\n",
									worst_power_us, worst_preset_ms);
								result = 1;
							} else {
								/* With the hammers gone the deferred operations must
								 * land; the resumed pump's registry poll can still
								 * hold the lock briefly, so retry within a bound. */
								pump.resume();
								bool power_landed = false;
								bool preset_landed = false;
								auto land_deadline = std::chrono::steady_clock::now() + 5s;
								while (std::chrono::steady_clock::now() < land_deadline &&
								       (!power_landed || !preset_landed)) {
									if (!power_landed && dsp.tryPowerOn(true))
										power_landed = true;
									if (!preset_landed) {
										int rc = dsp.tryApplyPreset(snapshot);
										if (rc == 0)
											preset_landed = true;
										else if (rc == -1) {
											std::fprintf(stderr,
												"FAIL tryApplyPreset failed after "
												"contention\n");
											result = 1;
											break;
										}
									}
									if (!power_landed || !preset_landed)
										std::this_thread::sleep_for(1ms);
								}
								if (!power_landed || !preset_landed) {
									if (result == 0) {
										std::fprintf(stderr,
											"FAIL deferred rt operations never "
											"landed\n");
										result = 1;
									}
								} else if (result == 0) {
									std::printf("PASS rt lock deferral: %lu busy power "
										"and %lu busy preset deferrals observed, "
										"worst %lld us busy / %lld ms preset\n",
										power_busy, preset_busy,
										worst_busy_power_us, worst_preset_ms);
								}
							}
						}
					}
					dsp.freePresetSnapshot(snapshot);
				}
			}
		}
		/* Phase 2: an RT-marked thread applies a prefetched preset and toggles
		 * power. The shim must defer every registry write (zero storeMutex
		 * acquisitions on the RT thread), the RT-visible mirror must show the
		 * applied values immediately, and the background flusher must persist
		 * the surviving values to the store file within a bounded wait. */
		if (result == 0) {
			if (!pump.pause()) {
				std::fprintf(stderr,
					"FAIL audio pump did not pause for the deferred write test\n");
				result = 1;
			} else {
				std::array<float, kMaxBands> deferred_expected{};
				setPattern(dsp, &deferred_expected, bands, iterations + 101);
				for (int effect = 0;
				     effect < static_cast<int>(DfxDsp::Effect::NumEffects);
				     ++effect)
					dsp.setEffectValue(
						static_cast<DfxDsp::Effect>(effect), 2.0f);
				std::wstring deferred_name = L"Deferred write";
				std::string wd_utf8 = work_dir.string();
				std::wstring wd(wd_utf8.begin(), wd_utf8.end());
				fs::path deferred_path = work_dir / "Deferred write.fac";
				std::string dp_utf8 = deferred_path.string();
				std::wstring wide_dp(dp_utf8.begin(), dp_utf8.end());
				DfxPresetSnapshot *deferred_snap = NULL;
				if (dsp.savePreset(deferred_name, wd) != 0) {
					std::fprintf(stderr,
						"FAIL savePreset for deferred write test\n");
					result = 1;
				} else if ((deferred_snap = dsp.prefetchPreset(wide_dp)) ==
					   NULL) {
					std::fprintf(stderr,
						"FAIL prefetchPreset for deferred write test\n");
					result = 1;
				}
				/* Change live values so the apply must overwrite them. */
				std::array<float, kMaxBands> changed_again{};
				setPattern(dsp, &changed_again, bands, iterations + 131);
				for (int effect = 0;
				     effect < static_cast<int>(DfxDsp::Effect::NumEffects);
				     ++effect)
					dsp.setEffectValue(
						static_cast<DfxDsp::Effect>(effect), 0.0f);
				regShimFlush();
				regShimResetRtLockCount();

				int apply_rc = -1;
				bool power_off = false, power_on = false;
				if (deferred_snap != NULL) {
					std::thread rt_apply([&]() {
						RtThreadMarker marker;
						apply_rc = dsp.tryApplyPreset(deferred_snap);
						power_off = dsp.tryPowerOn(false);
						power_on = dsp.tryPowerOn(true);
					});
					rt_apply.join();
				}
				unsigned long long rt_locks = regShimRtLockCount();
				if (apply_rc != 0 || !power_off || !power_on) {
					std::fprintf(stderr,
						"FAIL deferred rt apply: rc=%d off=%d on=%d\n",
						apply_rc, (int)power_off, (int)power_on);
					result = 1;
				} else if (rt_locks != 0) {
					std::fprintf(stderr,
						"FAIL audio thread took the registry store lock "
						"%llu time(s) during preset apply/power toggle\n",
						rt_locks);
					result = 1;
				} else if (!checkGains(dsp, deferred_expected, bands,
						       "deferred preset", 0)) {
					result = 1;
				} else {
					const std::wstring prefix =
						L"SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
					auto fullKey = [&](const std::wstring &suffix) {
						return prefix + suffix;
					};
					/* RT-visible mirror shows every applied band now. */
					for (int band = 0; band < bands; ++band) {
						std::wstring suffix = L"EQ\\Band" + std::to_wstring(band + 1);
						RtReadResult r = readKeyOnRtThread(
							fullKey(suffix));
						double got = r.exists == 1
							? wcstod(r.value.c_str(), NULL) : -999.0;
						if (r.rc != 0 || r.exists != 1 ||
						    std::fabs(got - (double)deferred_expected[band]) > 0.011) {
							std::fprintf(stderr,
								"FAIL deferred apply mirror band %d: "
								"value='%ls' expected %.2f\n",
								band + 1, r.value.c_str(),
								(double)deferred_expected[band]);
							result = 1;
							break;
						}
					}
					/* Bounded wait for the background flusher to
					 * persist the applied bands to the store file. */
					bool converged = false;
					auto deadline =
						std::chrono::steady_clock::now() + 2s;
					while (result == 0 &&
					       std::chrono::steady_clock::now() < deadline) {
						std::map<std::string, std::string> store =
							readRegistryStore(registry);
						bool all = store.count("byAll") != 0 &&
							   store.count("EQ\\on") != 0;
						for (int band = 0; all && band < bands; ++band) {
							char suffix[32];
							snprintf(suffix, sizeof(suffix),
								 "EQ\\Band%d", band + 1);
							auto it = store.find(suffix);
							if (it == store.end()) {
								all = false;
								break;
							}
							double got = strtod(it->second.c_str(), NULL);
							if (std::fabs(got -
								(double)deferred_expected[band]) > 0.011)
								all = false;
						}
						if (all) {
							converged = true;
							break;
						}
						std::this_thread::sleep_for(2ms);
					}
					if (!converged) {
						std::fprintf(stderr,
							"FAIL background flusher did not persist "
							"applied preset within 2s\n");
						result = 1;
					} else {
						/* Synchronous drain: persisted store must
						 * match the mirror for every hot key. */
						regShimFlush();
						std::map<std::string, std::string> store =
							readRegistryStore(registry);
						static const wchar_t *hot_keys[] = {
							L"byAll", L"EQ\\on",
							L"byFidelity", L"byAmbience",
							L"bySurround", L"byBassBoost",
							L"byHeadphone", L"byDynamicBoost",
							L"valAmbience", L"valFidelity",
							L"valSurround", L"valDynamicBoost",
							L"valBassBoost",
						};
						for (const wchar_t *hk : hot_keys) {
							RtReadResult r = readKeyOnRtThread(
								fullKey(hk));
							std::string suffix = asciiFromWide(hk);
							auto it = store.find(suffix);
							if (r.rc != 0 || r.exists != 1 ||
							    it == store.end() ||
							    it->second !=
								    asciiFromWide(r.value)) {
								std::fprintf(stderr,
									"FAIL flushed store vs mirror "
									"for %s: exists=%d mirror='%ls' "
									"file='%s'\n",
									suffix.c_str(), r.exists,
									r.value.c_str(),
									it == store.end()
										? "<missing>"
										: it->second.c_str());
								result = 1;
								break;
							}
						}
						for (int band = 0; result == 0 && band < bands;
						     ++band) {
							std::wstring wsuffix = L"EQ\\Band" + std::to_wstring(band + 1);
							RtReadResult r = readKeyOnRtThread(
								fullKey(wsuffix));
							std::string suffix =
								asciiFromWide(wsuffix);
							auto it = store.find(suffix);
							if (r.rc != 0 || r.exists != 1 ||
							    it == store.end() ||
							    it->second !=
								    asciiFromWide(r.value)) {
								std::fprintf(stderr,
									"FAIL flushed store vs mirror "
									"for %s\n",
									suffix.c_str());
								result = 1;
							}
						}
						if (result == 0)
							std::printf(
								"PASS deferred rt writes: 0 store "
								"locks on audio thread, %d applied "
								"bands persisted by flusher\n",
								bands);
					}
				}
				if (deferred_snap != NULL)
					dsp.freePresetSnapshot(deferred_snap);
			}
		}
	}

	{
		unsigned long long rt_locks = regShimRtLockCount();
		if (rt_locks != 0) {
			std::fprintf(stderr,
				"FAIL audio thread took the registry store lock %llu time(s)\n",
				rt_locks);
			result = 1;
		} else if (result == 0) {
			std::printf("PASS audio thread took 0 locked registry lookups\n");
		}
	}

	fs::remove_all(work_dir);
	return result;
}