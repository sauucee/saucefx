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

#include "dfxp.h"
#include "reg.h"
#include "reg_linux.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* Test-only deferred-queue controls from reg_linux.cpp, declared here
 * (not in reg_linux.h) so production callers never see them: park a
 * claimed slot in FILLING before its READY publish, count parked
 * producers, and drain synchronously without starting the background
 * flusher. */
extern "C" void regShimTestSetDeferHold(int on);
extern "C" int regShimTestDeferHeldCount(void);
extern "C" void regShimTestDrain(void);

namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Only this executable interposes pthread_create. Fail calls made on the
// designated test thread without changing process limits or other threads.
static thread_local bool refuseThreadStart = false;
static thread_local unsigned refusedStarts = 0;

extern "C" int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
			      void *(*start)(void *), void *arg) noexcept
{
	if (refuseThreadStart) {
		++refusedStarts;
		return EAGAIN;
	}
	static const auto create = reinterpret_cast<decltype(&pthread_create)>(
		dlsym(RTLD_NEXT, "pthread_create"));
	return create ? create(thread, attr, start, arg) : ENOSYS;
}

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
 * the shim's stat/mtime refresh path is exercised. Write a sibling and rename
 * it over the original: an in-place truncate can keep both the size and the
 * timestamp on a coarse-timestamp filesystem, which makes the update invisible
 * to any stat-based cache. A new inode is always observable. */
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
		lines.push_back(target + "	" + value);
	fs::path staged = file;
	staged += ".external";
	std::ofstream out(staged, std::ios::trunc);
	if (!out.is_open())
		return false;
	for (const std::string &line : lines)
		out << line << '\n';
	out.flush();
	if (!out.good()) {
		out.close();
		fs::remove(staged);
		return false;
	}
	out.close();
	std::error_code ec;
	fs::rename(staged, file, ec);
	if (ec) {
		fs::remove(staged, ec);
		return false;
	}
	return true;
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

bool writeKey(std::wstring key, std::wstring value)
{
	return regCreateKey_Wide(REG_CURRENT_USER, key.data(), value.data()) == 0;
}

bool exactValue(std::wstring key, const std::wstring &expected)
{
	int exists = 0;
	std::vector<wchar_t> text(expected.size() + 2);
	return regReadKey_Wide(REG_CURRENT_USER, key.data(), &exists, text.data(), text.size()) == 0 &&
	       exists && expected == text.data();
}

/* Count actual store replacements. Include MOVED_FROM so repeated renames
 * to the same filename cannot be coalesced into a single notification. */
template <typename Write>
int countReplacements(const fs::path &file, Write write)
{
	const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (fd < 0)
		return -1;
	int count = 0;
	if (inotify_add_watch(fd, file.parent_path().c_str(), IN_MOVED_FROM | IN_MOVED_TO) < 0 ||
	    !write()) {
		close(fd);
		return -1;
	}
	alignas(inotify_event) char buffer[4096];
	for (;;) {
		const ssize_t len = read(fd, buffer, sizeof(buffer));
		if (len < 0 && errno == EINTR)
			continue;
		if (len <= 0) {
			if (len == 0 || errno != EAGAIN)
				count = -1;
			break;
		}
		for (ssize_t at = 0; at < len; ) {
			const auto *event = reinterpret_cast<const inotify_event *>(buffer + at);
			if (event->mask & IN_Q_OVERFLOW) {
				close(fd);
				return -1;
			}
			if ((event->mask & IN_MOVED_TO) && file.filename() == event->name)
				++count;
			at += sizeof(inotify_event) + event->len;
		}
	}
	close(fd);
	return count;
}

/* Each case starts before the parent's first registry access. Use exit(),
 * not _exit(), to exercise the actual shutdown order of the lazy cache and
 * the background writer even when the last write still cannot be saved. */
template <typename Check>
bool runStoreCase(const fs::path &dir, const char *name, Check check)
{
	const auto file = dir / name;
	fflush(nullptr);
	pid_t pid = fork();
	if (pid == 0) {
		alarm(10);
		setenv("FXSOUND_REG_FILE", file.c_str(), 1);
		std::exit(check(file) ? 0 : 1);
	}
	int status = 0;
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		std::fprintf(stderr, "FAIL registry %s (status %d)\n", name, status);
		return false;
	}
	std::printf("PASS registry %s\n", name);
	return true;
}

bool runStoreFailureChecks(const fs::path &dir)
{
	const std::wstring prefix = L"SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
	const auto power = prefix + L"byAll";
	const auto band = prefix + L"EQ\\Band17";
	bool ok = runStoreCase(dir, "idle-and-wake", [&](const auto &file) {
		regShimPrimeHotMirror();
		std::this_thread::sleep_for(50ms);
		// Subtract the same process without its flusher. Instrumented
		// builds may have their own periodic maintenance threads.
		auto idleSwitches = [] {
			struct rusage before{}, after{};
			getrusage(RUSAGE_SELF, &before);
			std::this_thread::sleep_for(500ms);
			getrusage(RUSAGE_SELF, &after);
			return after.ru_nvcsw - before.ru_nvcsw;
		};
		const auto running = idleSwitches();
		regShimFlushAndJoin();
		const auto sleeps = running - idleSwitches();
		std::printf("Idle flusher extra voluntary context switches in 500 ms: %ld\n", sleeps);
		// A 20 ms poll produces about 25 additional switches.
		if (sleeps > 8)
			return false;
		regShimPrimeHotMirror();
		// Repeatedly cross the drain/wait boundary, including worker
		// restarts. No explicit flush may be needed to persist a final edit.
		for (int i = 0; i < 32; ++i) {
			if (i && i % 8 == 0) {
				regShimFlushAndJoin();
				regShimPrimeHotMirror();
			}
			{
				RtThreadMarker marker;
				if (!writeKey(power, std::to_wstring(i)))
					return false;
			}
			const auto deadline = std::chrono::steady_clock::now() + 1s;
			while (readRegistryStore(file)["byAll"] != std::to_string(i)) {
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				std::this_thread::sleep_for(1ms);
			}
		}
		return regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "flusher-unavailable", [&](const auto &file) {
		refuseThreadStart = true;
		try {
			DfxDsp dsp;
			regShimPrimeHotMirror();
			if (!refusedStarts || dsp.getNumEqBands() <= 0 || !writeKey(power, L"1"))
				return false;
		} catch (const std::system_error &error) {
			std::fprintf(stderr, "Registry thread failure escaped startup: %s\n", error.what());
			return false;
		}
		const auto attempts = refusedStarts;
		{
			RtThreadMarker marker;
			if (!writeKey(band, L"2.75"))
				return false;
		}
		refuseThreadStart = false;
		auto store = readRegistryStore(file);
		if (attempts != refusedStarts || store["byAll"] != "1" || store.count("EQ\\Band17") ||
		    !expectRtValue(band, L"2.75", "live EQ without flusher"))
			return false;
		regShimFlushAndJoin();
		return readRegistryStore(file)["EQ\\Band17"] == "2.75" && regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "flusher-restart", [&](const auto &file) {
		refuseThreadStart = true;
		try {
			regShimPrimeHotMirror();
		} catch (const std::system_error &) {
			return false;
		}
		{
			RtThreadMarker marker;
			if (!writeKey(power, L"1"))
				return false;
		}
		refuseThreadStart = false;
		regShimPrimeHotMirror();
		// Re-priming should start the worker and drain the old edit on its own.
		const auto deadline = std::chrono::steady_clock::now() + 1s;
		while (readRegistryStore(file)["byAll"] != "1") {
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(1ms);
		}
		return refusedStarts && regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "unchanged-controls", [&](const auto &file) {
		if (!writeKey(power, L"1") || !writeKey(band, L"3.50") ||
		    !editRegistryFileValue(file, L"EQ\\Band17", L"4.00"))
			return false;
		// Even a no-op must pick up other controls changed on disk.
		const int unchanged = countReplacements(file, [&] {
			return writeKey(power, L"1") && expectRtValue(band, L"4.00", "unchanged control refresh");
		});
		// A matching in-memory value alone cannot prove the file matches.
		if (!editRegistryFileValue(file, L"byAll", L"0"))
			return false;
		const int changed = countReplacements(file, [&] { return writeKey(power, L"1"); });
		std::printf("Control store replacements: unchanged %d, externally changed %d\n", unchanged, changed);
		auto stored = readRegistryStore(file);
		return unchanged == 0 && changed == 1 && stored["byAll"] == "1" &&
		       stored["EQ\\Band17"] == "4.00" && regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "startup-writes", [&](const auto &file) {
		auto start = [] {
			DfxDsp dsp;
			return dsp.getNumEqBands() > 0;
		};
		const int fresh = countReplacements(file, start);
		const auto defaults = readRegistryStore(file);
		// Force a date from a previous launch, even if this test runs
		// twice in one second. Legacy metadata must remain intact.
		const std::wstring date = L"SOFTWARE\\DFX\\13\\23\\date_last_used";
		if (!writeKey(date, L"1") || !writeKey(band, L"2.75"))
			return false;
		const int repeated = countReplacements(file, start);
		std::printf("Startup store replacements: fresh %d, repeated %d\n", fresh, repeated);
		return fresh > 0 && repeated == 0 && !defaults.empty() &&
		       exactValue(date, L"1") && exactValue(band, L"2.75");
	});
	ok &= runStoreCase(dir, "tuned-track-reads", [&](const auto &file) {
		const auto key = prefix + L"dfxTunedTrackPlaying";
		wchar_t product[] = L"DFX";
		PT_HANDLE *handle = nullptr;
		if (dfxpInit(&handle, product, 23, 14, 1, 0, 0, 0, 0, 0, 0, nullptr) != 0)
			return false;
		auto check = [&](int expected) {
			RtThreadMarker marker;
			int actual = -1;
			return dfxpGetDfxTunedTrackPlaying(handle, &actual) == 0 && actual == expected;
		};
		bool matched = check(0);
		// The integer consumer runs on every audio buffer. Its legacy
		// grammar accepts a leading minus and zeroes, but no plus or blanks.
		for (const auto &[text, value] : std::vector<std::pair<std::wstring, int>>{
			     {L"00", 0}, {L"01", 1}, {L"-02", -2}, {L"+1", 0}, {L" 1", 0},
			     {L"invalid", 0}, {L"1", 1}, {L"0", 0}}) {
			matched &= writeKey(key, text) && check(value) && exactValue(key, text);
		}
		matched &= editRegistryFileValue(file, L"dfxTunedTrackPlaying", L"003");
		regShimSyncHotMirror();
		matched &= check(3) && exactValue(key, L"003");
		{
			RegShimWriteBatch batch;
			matched &= writeKey(key, L"2") && check(2);
		}
		matched &= check(2);
		std::printf("Tuned track values matched %d, RT lookups locked %llu times\n",
		            matched, regShimRtLockCount());
		return dfxpQuit(&handle) == 0 && matched && regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "preset-writes", [&](const auto &file) {
		DfxDsp dsp;
		if (dsp.setSignalFormat(32, 2, 48000, 32) != 0)
			return false;
		dsp.powerOn(true);
		dsp.setEqBandBoostCut(0, -3.0f);
		dsp.setEqBandBoostCut(16, 3.5f);
		if (dsp.savePreset(L"Batch", dir.wstring()) != 0)
			return false;
		auto *snapshot = dsp.prefetchPreset((dir / "Batch.fac").wstring());
		if (!snapshot)
			return false;
		dsp.setEqBandBoostCut(0, 0.0f);
		dsp.setEqBandBoostCut(16, 0.0f);
		auto apply = [&] {
			RegShimWriteBatch batch;
			return dsp.applyPreset(snapshot) == 0;
		};
		const int changed = countReplacements(file, apply);
		auto saved = readRegistryStore(file);
		const int repeated = countReplacements(file, apply);
		dsp.freePresetSnapshot(snapshot);
		std::printf("Preset store replacements: changed %d, repeated %d\n", changed, repeated);
		return changed == 1 && repeated == 0 && saved["EQ\\Band1"] == "-3.00" &&
		       saved["EQ\\Band17"] == "3.50" && saved["EQ\\on"] == "1" &&
		       readRegistryStore(file) == saved;
	});
	ok &= runStoreCase(dir, "batch-live-controls", [&](const auto &file) {
		if (!writeKey(power, L"1") || !writeKey(band, L"0.00"))
			return false;
		const int writes = countReplacements(file, [&] {
			RegShimWriteBatch batch;
			{
				RegShimWriteBatch inner;
				if (!writeKey(power, L"0") || !writeKey(band, L"-2.25"))
					return false;
			}
			// Each bridge setter syncs before editing. During a session
			// restore that must not publish the intermediate preset.
			regShimSyncHotMirror();
			if (!expectRtValue(band, L"-2.25", "live batched EQ"))
				return false;
			// A newer RT edit must survive the GUI drain without waking a
			// writer that publishes an incomplete set of preset controls.
			bool updated = false;
			std::thread audio([&] {
				RtThreadMarker marker;
				updated = writeKey(band, L"4.50");
			});
			audio.join();
			std::this_thread::sleep_for(50ms);
			return updated && readRegistryStore(file)["byAll"] == "1" &&
			       expectRtValue(band, L"4.50", "newer RT edit");
		});
		auto saved = readRegistryStore(file);
		return writes == 1 && saved["byAll"] == "0" && saved["EQ\\Band17"] == "4.50" &&
		       regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "batch-retry", [&](const auto &file) {
		const auto restored = dir / "restored";
		if (!editRegistryFileValue(restored, L"unrelated", L"saved"))
			return false;
		regShimPrimeHotMirror();
		std::this_thread::sleep_for(50ms);
		fs::create_directory_symlink(dir, file);
		{
			RegShimWriteBatch batch;
			if (!writeKey(power, L"1") || !writeKey(band, L"2.50"))
				return false;
		}
		if (!expectRtValue(power, L"1", "live batched power during outage") ||
		    !expectRtValue(band, L"2.50", "live batched EQ during outage"))
			return false;
		// No further edits or sync calls should be needed to merge the batch.
		fs::rename(restored, file);
		const auto deadline = std::chrono::steady_clock::now() + 2s;
		do {
			auto saved = readRegistryStore(file);
			if (saved["byAll"] == "1" && saved["EQ\\Band17"] == "2.50")
				return saved["unrelated"] == "saved" && regShimRtLockCount() == 0;
			std::this_thread::sleep_for(10ms);
		} while (std::chrono::steady_clock::now() < deadline);
		return false;
	});
	ok &= runStoreCase(dir, "gui-only-retry", [&](const auto &file) {
		regShimPrimeHotMirror();
		std::this_thread::sleep_for(50ms);
		fs::create_directory(file);
		if (!writeKey(power, L"1"))
			return false;
		std::this_thread::sleep_for(50ms);
		fs::remove(file);
		// No RT write or explicit sync should be needed after recovery.
		const auto deadline = std::chrono::steady_clock::now() + 2s;
		while (readRegistryStore(file)["byAll"] != "1") {
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(10ms);
		}
		return true;
	});
	ok &= runStoreCase(dir, "failed-write-shutdown", [&](const auto &file) {
		std::ofstream(file) << "not a directory";
		setenv("FXSOUND_REG_FILE", (file / "registry.txt").c_str(), 1);
		regShimPrimeHotMirror();
		{
			RtThreadMarker marker;
			if (!writeKey(power, L"1"))
				return false;
		}
		const auto start = std::clock();
		std::this_thread::sleep_for(500ms);
		const double cpu = double(std::clock() - start) / CLOCKS_PER_SEC;
		regShimFlushAndJoin();
		std::printf("Registry unavailable for 500 ms, used %.3f s CPU\n", cpu);
		return cpu < 0.15 && regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "failed-write-backoff", [&](const auto &file) {
		// Make writes fail after the temporary file is created. Watching
		// that private directory counts attempts even for privileged CI.
		struct rlimit normal{};
		if (getrlimit(RLIMIT_FSIZE, &normal) != 0)
			return false;
		const struct rlimit full{0, normal.rlim_max};
		std::signal(SIGXFSZ, SIG_IGN);
		regShimPrimeHotMirror();
		const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
		if (fd < 0 || inotify_add_watch(fd, dir.c_str(), IN_CREATE) < 0 ||
		    setrlimit(RLIMIT_FSIZE, &full) != 0)
			return false;
		auto nextAttempt = [&](int timeout_ms) {
			struct pollfd pfd{fd, POLLIN, 0};
			int rc = poll(&pfd, 1, timeout_ms);
			if (rc <= 0)
				return rc;
			alignas(inotify_event) char buf[4096];
			return read(fd, buf, sizeof(buf)) > 0 ? 1 : -1;
		};
		auto audioEdit = [&](const wchar_t *value) {
			RtThreadMarker marker;
			return writeKey(power, value);
		};
		// The next automatic retry after 0.5 s and 1 s should wait 2 s.
		if (!audioEdit(L"1") || nextAttempt(1500) != 1 || nextAttempt(1500) != 1 ||
		    nextAttempt(2000) != 1 || nextAttempt(750) != 0)
			return false;
		// A GUI edit saves the entire pending batch right away on recovery.
		if (setrlimit(RLIMIT_FSIZE, &normal) != 0 || !writeKey(band, L"4.25") ||
		    nextAttempt(1000) != 1 || readRegistryStore(file)["byAll"] != "1")
			return false;
		// A separate outage starts over with a short retry. A new RT edit
		// must not wait out the previous outage's delay.
		if (setrlimit(RLIMIT_FSIZE, &full) != 0 || !audioEdit(L"0") ||
		    nextAttempt(900) != 1 || nextAttempt(900) != 1)
			return false;
		close(fd);
		// Shutdown performs a final drain without waiting for the deadline.
		if (setrlimit(RLIMIT_FSIZE, &normal) != 0 || !audioEdit(L"1") || !audioEdit(L"0"))
			return false;
		const auto start = std::chrono::steady_clock::now();
		regShimFlushAndJoin();
		auto saved = readRegistryStore(file);
		return std::chrono::steady_clock::now() - start < 750ms &&
		       saved["byAll"] == "0" && saved["EQ\\Band17"] == "4.25" &&
		       regShimRtLockCount() == 0;
	});
	ok &= runStoreCase(dir, "fifo-store", [&](const auto &file) {
		alarm(3);
		if (mkfifo(file.c_str(), 0600) != 0)
			return false;
		regShimPrimeHotMirror();
		if (!writeKey(power, L"1") || writeKey(prefix + L"unknown", L"123"))
			return false;
		regShimSyncHotMirror();
		if (!fs::is_fifo(file) || !expectRtValue(power, L"1", "FIFO bypass") ||
		    regShimRtLockCount() != 0)
			return false;
		fs::remove(file);
		regShimFlushAndJoin();
		return readRegistryStore(file)["byAll"] == "1";
	});
	ok &= runStoreCase(dir, "stale-fifo", [&](const auto &file) {
		alarm(3);
		const auto stale = file.string() + ".tmp." + std::to_string(getpid());
		if (mkfifo(stale.c_str(), 0600) != 0 || !writeKey(power, L"1"))
			return false;
		regShimFlushAndJoin();
		return fs::is_fifo(stale) && readRegistryStore(file)["byAll"] == "1";
	});
	ok &= runStoreCase(dir, "stale-sibling", [&](const auto &file) {
		const auto stale = file.string() + ".tmp." + std::to_string(getpid());
		std::ofstream(stale) << "unrelated";
		if (!writeKey(power, L"1"))
			return false;
		regShimFlushAndJoin();
		std::string value;
		std::ifstream(stale) >> value;
		return value == "unrelated" && readRegistryStore(file)["byAll"] == "1";
	});
	ok &= runStoreCase(dir, "dangling-store", [&](const auto &file) {
		fs::create_symlink(dir / "missing-store", file);
		if (!writeKey(power, L"0") || writeKey(prefix + L"unknown", L"1"))
			return false;
		regShimFlushAndJoin();
		return fs::is_symlink(file) && expectRtValue(power, L"0", "dangling symlink");
	});
	ok &= runStoreCase(dir, "live-controls-and-retry", [&](const auto &file) {
		DfxDsp dsp;
		dsp.powerOn(true);
		if (!expectRtValue(power, L"0", "power on"))
			return false;
		const auto saved = dir / "saved";
		fs::rename(file, saved);
		fs::create_directory_symlink(dir, file);
		{
			RtThreadMarker marker;
			if (!writeKey(band, L"2.75") || !dsp.tryPowerOn(true))
				return false;
		}
		dsp.powerOn(false);
		regShimSyncHotMirror();
		if (!expectRtValue(power, L"1", "live bypass during outage") ||
		    !expectRtValue(band, L"2.75", "live EQ during outage") ||
		    regShimRtLockCount() != 0)
			return false;
		if (!editRegistryFileValue(saved, L"unrelated", L"saved") ||
		    !editRegistryFileValue(saved, L"byHeadphone", L"42"))
			return false;
		fs::rename(saved, file);
		const auto deadline = std::chrono::steady_clock::now() + 3s;
		do {
			auto store = readRegistryStore(file);
			if (store["EQ\\Band17"] == "2.75" && store["byAll"] == "1" &&
			    store["unrelated"] == "saved") {
				/* The rename can be observed before the worker has finished
				 * publishing the merged controls. Join before checking them. */
				regShimFlushAndJoin();
				return expectRtValue(prefix + L"byHeadphone", L"42", "recovered mirror");
			}
			std::this_thread::sleep_for(10ms);
		} while (std::chrono::steady_clock::now() < deadline);
		return false;
	});
	ok &= runStoreCase(dir, "full-store-recovery", [&](const auto &file) {
		if (!writeKey(power, L"0") || !writeKey(band, L"1.00"))
			return false;
		/* Fail actual buffered writes, including when running as root. */
		struct rlimit normal{};
		if (getrlimit(RLIMIT_FSIZE, &normal) != 0)
			return false;
		struct rlimit full{0, normal.rlim_max};
		std::signal(SIGXFSZ, SIG_IGN);
		if (setrlimit(RLIMIT_FSIZE, &full) != 0)
			return false;
		bool live = writeKey(power, L"1") && !writeKey(prefix + L"unknown", L"123");
		{
			RtThreadMarker marker;
			live &= writeKey(band, L"-4.25");
		}
		regShimFlushAndJoin();
		auto before = readRegistryStore(file);
		if (setrlimit(RLIMIT_FSIZE, &normal) != 0 || !live ||
		    before["byAll"] != "0" || before["EQ\\Band17"] != "1.00" ||
		    !expectRtValue(power, L"1", "pending bypass") ||
		    !expectRtValue(band, L"-4.25", "pending EQ"))
			return false;
		regShimPrimeHotMirror();
		regShimFlushAndJoin();
		auto after = readRegistryStore(file);
		return after["byAll"] == "1" && after["EQ\\Band17"] == "-4.25";
	});
	ok &= runStoreCase(dir, "unreadable-store", [&](const auto &file) {
		if (!writeKey(power, L"1"))
			return false;
		fs::permissions(file, fs::perms::none);
		/* A privileged test runner may still be able to read mode 000. */
		if (access(file.c_str(), R_OK) == 0)
			return true;
		bool rejected = !writeKey(prefix + L"unknown", L"123");
		fs::permissions(file, fs::perms::owner_read);
		return rejected && readRegistryStore(file)["byAll"] == "1";
	});
	ok &= runStoreCase(dir, "preserve-on-read-error", [&](const auto &file) {
		if (!writeKey(power, L"1"))
			return false;
		fs::rename(file, dir / "original");
		fs::create_directory_symlink(dir, file);
		regShimSyncHotMirror();
		return expectRtValue(power, L"1", "failed read preserves mirror") &&
		       !writeKey(prefix + L"unknown", L"123") && fs::is_symlink(file);
	});
	// A bad tail must not publish a plausible prefix or let an edit replace
	// unrelated data. Keep the pending control live until the file is fixed.
	auto rejectedStore = [&](const fs::path &file) {
		if (exactValue(L"unrelated", L"old"))
			return false;
		const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
		if (fd < 0 || inotify_add_watch(fd, file.c_str(), IN_OPEN | IN_DELETE_SELF) < 0)
			return false;
		if (writeKey(L"unrelated", L"new") || !writeKey(power, L"1"))
			return false;
		regShimFlushAndJoin();
		pollfd event{fd, POLLIN, 0};
		const int reopened = poll(&event, 1, 0);
		close(fd);
		if (reopened != 0 || !expectRtValue(power, L"1", "pending while damaged"))
			return false;
		std::ofstream(file) << "4|unrelated\tsaved\n";
		regShimSyncHotMirror();
		return exactValue(L"unrelated", L"saved") && readRegistryStore(file)["byAll"] == "1";
	};
	ok &= runStoreCase(dir, "sparse-store", [&](const auto &file) {
		std::ofstream(file) << "4|unrelated\told\n";
		fs::resize_file(file, 2 * 1024 * 1024);
		return rejectedStore(file);
	});
	ok &= runStoreCase(dir, "oversized-row", [&](const auto &file) {
		std::ofstream(file) << "4|unrelated\told\n4|large\t" << std::string(16384, 'a');
		return rejectedStore(file);
	});
	ok &= runStoreCase(dir, "too-many-rows", [&](const auto &file) {
		std::ofstream out(file);
		out << "4|unrelated\told\n";
		for (int i = 0; i < 4096; ++i)
			out << "4|" << i << "\t0\n";
		out.close();
		return rejectedStore(file);
	});
	ok &= runStoreCase(dir, "incomplete-row", [&](const auto &file) {
		std::ofstream(file) << "4|unrelated\told\nunfinished key";
		return rejectedStore(file);
	});
	ok &= runStoreCase(dir, "nul-in-row", [&](const auto &file) {
		std::ofstream(file) << "4|unrelated\told\n4|damaged\tabc" << '\0' << "def\n";
		return rejectedStore(file);
	});
	ok &= runStoreCase(dir, "row-write-limit", [&](const auto &file) {
		std::ofstream(file) << "4|unrelated\told\ttext";
		return !writeKey(L"oversize", std::wstring(16384, 'x')) &&
		       !writeKey(L"broken", L"extra\nline") &&
		       writeKey(L"legacy", std::wstring(4096, 'x')) &&
		       exactValue(L"legacy", std::wstring(4096, 'x')) &&
		       exactValue(L"unrelated", L"old\ttext");
	});
	ok &= runStoreCase(dir, "entry-write-limit", [&](const auto &file) {
		std::ofstream out(file);
		for (int i = 0; i < 4096; ++i)
			out << "4|" << i << "\t0\n";
		out.close();
		return !writeKey(L"new", L"1") && writeKey(L"0", L"1") && exactValue(L"4095", L"0");
	});
	ok &= runStoreCase(dir, "byte-write-limit", [&](const auto &file) {
		const std::string row = "4|legacy\t";
		const std::string value(16384 - row.size() - 1, 'x');
		std::ofstream out(file);
		for (int i = 0; i < 64; ++i)
			out << row << value << '\n';
		out.close();
		return !writeKey(L"new", L"1") && fs::file_size(file) == 1024 * 1024 &&
		       writeKey(L"legacy", L"shorter") && writeKey(L"new", L"1");
	});
	ok &= runStoreCase(dir, "same-size-replacement", [&](const auto &file) {
		if (!writeKey(power, L"1"))
			return false;
		const auto replacement = dir / "replacement";
		editRegistryFileValue(replacement, L"byAll", L"0");
		fs::last_write_time(replacement, fs::last_write_time(file));
		fs::rename(replacement, file);
		regShimSyncHotMirror();
		return expectRtValue(power, L"0", "same-sized atomic replacement");
	});
	ok &= runStoreCase(dir, "empty-xdg-home", [&](const auto &home) {
		setenv("HOME", home.c_str(), 1);
		setenv("XDG_STATE_HOME", "", 1);
		setenv("FXSOUND_REG_FILE", "", 1);
		return writeKey(power, L"0") &&
		       fs::exists(home / ".local/state/saucefx/registry.txt");
	});
	ok &= runStoreCase(dir, "relative-xdg-home", [&](const auto &home) {
		fs::create_directory(home);
		fs::current_path(home);
		setenv("HOME", home.c_str(), 1);
		setenv("XDG_STATE_HOME", "relative-state", 1);
		unsetenv("FXSOUND_REG_FILE");
		return writeKey(power, L"0") && !fs::exists(home / "relative-state") &&
		       fs::exists(home / ".local/state/saucefx/registry.txt");
	});
	return ok;
}

bool runShimChecks(const fs::path &registry)
{
	const std::wstring prefix = L"SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
	auto full = [&](const wchar_t *suffix) { return prefix + suffix; };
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
	 * very first registry access is a write, the
	 * whole table must be built and RT reads served lock-free. Runs in a
	 * forked child so the parent's lazy-prime state stays untouched. */
	{
		fs::path child_registry =
			registry.parent_path() / "registry-first-write.txt";
		std::string child_path = child_registry.string();
		fflush(nullptr);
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
			const wchar_t *value = (i & 1) ? L"1" : L"2";
			/* Alternate ordinary writes and a full mirror refresh. Even
			 * while an external change is published, an RT reader must
			 * never wait on the file lock. */
			if (i % 3 == 0) {
				if (!editRegistryFileValue(registry, L"byHeadphone", value)) {
					bad.store(true, std::memory_order_release);
					break;
				}
				regShimSyncHotMirror();
			} else if (!writeKey(headphone, value)) {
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

/* Concurrency stress for the 7064796 registry split (lock-free hot-key
 * mirror, deferred flusher, StoreLock fall-through). Writer threads mark
 * themselves RT so canonical hot-key writes take the deferred mirror path
 * and non-hot writes take the locked fall-through; reader threads on a
 * separate pool read the mirror. Every written value carries its writer
 * id, a sequence and a checksum digit, so a half-updated (torn) row --
 * e.g. a sequence from one write paired with a checksum from another --
 * is detectable on read. Writers 0 and 1 additionally contend on the SAME
 * hot keys (byFidelity and EQ\Band1) with distinguishable per-writer
 * encodings, exercising same-slot mirror contention that the distinct-key
 * writes never reach. A hang is bounded by the runStoreCase alarm; after
 * the writers stop, regShimFlush() must leave the file holding exactly
 * the last value written to each key. */
bool runRegistryConcurrencyStress(const fs::path &dir)
{
	const std::wstring prefix = L"SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
	const std::array<const wchar_t *, 4> int_suffixes = {
		L"byFidelity", L"byAmbience", L"bySurround", L"byBassBoost"};
	return runStoreCase(dir, "concurrency-stress", [&](const fs::path &file) {
		regShimPrimeHotMirror();
		regShimResetRtLockCount();
		constexpr int kWriters = 4;
		constexpr int kIters = 200;
		std::atomic<bool> writers_done{false};
		std::atomic<unsigned long> violations{0};
		std::atomic<unsigned long> write_failures{0};
		std::array<std::atomic<long long>, kWriters> last_int{};
		std::array<std::atomic<long long>, kWriters> last_band{};
		for (auto &v : last_int)
			v.store(-1);
		for (auto &v : last_band)
			v.store(-1);
		/* Same-key contention: writers 0 and 1 both write the shared hot
		 * keys byFidelity and EQ\Band1, so track the last value written to
		 * each shared key per writer. Record values only after writes complete
		 * to avoid the race where a writer's last write lands after another's. */
		std::atomic<long long> last_shared_int[2];
		std::atomic<long long> last_shared_band[2];
		for (auto &v : last_shared_int)
			v.store(-1);
		for (auto &v : last_shared_band)
			v.store(-1);
		std::mutex nonhot_mtx;
		std::set<std::string> nonhot_seen;

		/* Validators for the two encodings a reader can legitimately see:
		 * a writer's own value, and the shared-key value written by writers
		 * 0/1. Writer 0's own int key (byFidelity) and own band key
		 * (EQ\\Band1) are themselves the shared keys, so both encodings are
		 * legal there; writer 1's byAmbience is byFidelity's neighbour but
		 * is never the shared key, so only its own encoding is legal. */
		auto validOwnInt = [&](int w, long long enc) {
			const long long seq = (enc % 1000000) / 100;
			return enc / 1000000 == w && seq >= 1 && seq <= kIters &&
			       enc % 100 == seq % 89;
		};
		auto validSharedInt = [&](long long enc) {
			const long long owner = (enc - 10000000) / 1000000;
			const long long seq = (enc % 1000000) / 100;
			return owner >= 0 && owner <= 1 && seq >= 1 && seq <= kIters &&
			       enc % 100 == seq % 89;
		};
		auto validOwnBand = [&](long long hundredths) {
			const long long seq = hundredths / 100;
			return seq >= 1 && seq <= kIters &&
			       hundredths % 100 == seq % 97;
		};
		auto validSharedBand = [&](long long hundredths) {
			const long long owner = (hundredths - 1000000) / 1000000;
			const long long seq = (hundredths % 1000000) / 100;
			return owner >= 0 && owner <= 1 && seq >= 1 && seq <= kIters &&
			       hundredths % 100 == seq % 97;
		};
		/* byFidelity is also writer 0's own int key, so a plain
		 * writer-0 encoding (no 10000000 prefix) is legal there too. */
		auto validFidelityInt = [&](long long enc) {
			return validOwnInt(0, enc) || validOwnInt(1, enc) ||
			       validSharedInt(enc);
		};
		/* EQ\Band1 is also writer 0's own band key, so a plain
		 * writer-0 band value is legal there too. */
		auto validBand1 = [&](long long hundredths) {
			return validOwnBand(hundredths) || validSharedBand(hundredths);
		};

		auto band_value = [](long long hundredths) {
			return std::to_string(hundredths / 100) + "." +
			       (hundredths % 100 < 10 ? "0" : "") +
			       std::to_string(hundredths % 100);
		};
		auto wide_of = [](const std::string &s) {
			return std::wstring(s.begin(), s.end());
		};

		auto writer = [&](int w) {
			for (int seq = 1; seq <= kIters; ++seq) {
				/* owner | sequence | checksum(seq % 89) */
				const long long enc =
					static_cast<long long>(w) * 1000000 + seq * 100 + (seq % 89);
				last_int[w].store(enc);
				{
					RtThreadMarker marker;
					if (!writeKey(prefix + int_suffixes[w],
						      std::to_wstring(enc)))
						++write_failures;
				}
				/* Same-key contention: writers 0 and 1 both write
				 * the shared hot key byFidelity with their own
				 * owner-distinguishable encoding, so two threads
				 * race on the same mirror slot. */
				if (w < 2) {
					const long long shared_enc =
						10000000 + w * 1000000 +
						seq * 100 + (seq % 89);
					{
						RtThreadMarker marker;
						if (!writeKey(prefix + L"byFidelity",
						      std::to_wstring(shared_enc)))
							++write_failures;
					}
					last_shared_int[w].store(shared_enc);
				}
				/* sequence | checksum(seq % 97) in hundredths */
				const long long hundredths = seq * 100 + (seq % 97);
				last_band[w].store(hundredths);
				{
					RtThreadMarker marker;
					if (!writeKey(prefix + L"EQ\\Band" +
							      std::to_wstring(w + 1),
						      wide_of(band_value(hundredths))))
						++write_failures;
				}
				/* Same-key contention: writers 0 and 1 both
				 * write the shared hot key EQ\Band1 with
				 * owner-distinguishable hundredths. */
				if (w < 2) {
					const long long shared_hundredths =
						1000000 + w * 1000000 +
						seq * 100 + (seq % 97);
					{
						RtThreadMarker marker;
						if (!writeKey(prefix + L"EQ\\Band1",
						      wide_of(band_value(shared_hundredths))))
							++write_failures;
					}
					last_shared_band[w].store(shared_hundredths);
				}
				/* Non-hot key: no mirror slot, so this takes the
				 * synchronous StoreLock fall-through. Record the
				 * value before writing so a reader can never see
				 * a value the set does not know about. */
				const std::string nonhot = std::to_string(w) + "-" +
				                           std::to_string(seq);
				{
					std::lock_guard<std::mutex> lk(nonhot_mtx);
					nonhot_seen.insert(nonhot);
				}
				if (!writeKey(prefix + L"stressNonHot", wide_of(nonhot)))
					++write_failures;
			}
		};

		auto read_raw = [](const std::wstring &key, int *exists,
				   wchar_t *buf, unsigned long len) {
			return regReadKey_Wide(REG_CURRENT_USER, const_cast<wchar_t *>(key.c_str()),
					       exists, buf, len);
		};

		auto rt_reader = [&]() {
			RtThreadMarker marker;
			wchar_t buf[64];
			while (!writers_done.load(std::memory_order_acquire)) {
				for (int w = 0; w < kWriters; ++w) {
					int exists = 0;
					if (read_raw(prefix + int_suffixes[w], &exists, buf,
						     sizeof(buf) / sizeof(buf[0])) != 0) {
						++violations;
					} else if (exists) {
						const long long enc = std::wcstoll(buf, nullptr, 10);
						const bool own = validOwnInt(w, enc);
						/* w == 0 owns byFidelity, which is also the shared
						 * key; w == 1 owns byAmbience, not the shared key. */
						const bool shared = (w == 0) && validSharedInt(enc);
						if (!own && !shared)
							++violations;
					}
					/* Absent is legitimate before the first write. */
					exists = 0;
					if (read_raw(prefix + L"EQ\\Band" + std::to_wstring(w + 1),
						     &exists, buf,
						     sizeof(buf) / sizeof(buf[0])) != 0) {
						++violations;
					} else if (exists) {
						const long long hundredths =
							std::llround(std::wcstod(buf, nullptr) * 100.0);
						const bool own = validOwnBand(hundredths);
						const bool shared = (w == 0) && validSharedBand(hundredths);
						if (!own && !shared)
							++violations;
					}
				}
				/* Same-key contention reads: byFidelity and
				 * EQ\Band1 are written by writers 0 and 1 with
				 * owner-distinguishable encodings, so a torn or
				 * mixed read (an owner digit from one writer
				 * paired with the other's sequence/checksum)
				 * fails the owner-range or checksum test. */
				{
					int exists = 0;
					if (read_raw(prefix + L"byFidelity", &exists, buf,
						     sizeof(buf) / sizeof(buf[0])) != 0) {
						++violations;
					} else if (exists) {
						const long long enc = std::wcstoll(buf, nullptr, 10);
						if (!validFidelityInt(enc))
							++violations;
					}
					exists = 0;
					if (read_raw(prefix + L"EQ\\Band1", &exists, buf,
						     sizeof(buf) / sizeof(buf[0])) != 0) {
						++violations;
					} else if (exists) {
						const long long hundredths =
							std::llround(std::wcstod(buf, nullptr) * 100.0);
						if (!validBand1(hundredths))
							++violations;
					}
				}
			}
		};

		auto nonhot_reader = [&]() {
			wchar_t buf[64];
			while (!writers_done.load(std::memory_order_acquire)) {
				int exists = 0;
				if (read_raw(prefix + L"stressNonHot", &exists, buf,
					     sizeof(buf) / sizeof(buf[0])) != 0)
					++violations;
				if (exists) {
					const std::string seen(buf, buf + std::wcslen(buf));
					std::lock_guard<std::mutex> lk(nonhot_mtx);
					if (!nonhot_seen.count(seen))
						++violations;
				}
			}
		};

		const auto started = std::chrono::steady_clock::now();
		std::vector<std::thread> readers;
		for (int i = 0; i < 3; ++i)
			readers.emplace_back(rt_reader);
		readers.emplace_back(nonhot_reader);
		std::vector<std::thread> writers;
		for (int w = 0; w < kWriters; ++w)
			writers.emplace_back(writer, w);
		for (auto &t : writers)
			t.join();
		writers_done.store(true, std::memory_order_release);
		for (auto &t : readers)
			t.join();
		const auto elapsed = std::chrono::steady_clock::now() - started;
		if (write_failures.load() != 0 || violations.load() != 0 ||
		    elapsed > 8s) {
			std::fprintf(stderr,
				     "FAIL concurrency-stress: write_failures=%lu "
				     "violations=%lu elapsed=%lld ms\n",
				     write_failures.load(), violations.load(),
				     static_cast<long long>(
					     std::chrono::duration_cast<std::chrono::milliseconds>(
						     elapsed)
					     .count()));
			return false;
		}

		/* The deferred mirror writes must all land once the flusher
		 * drains, and the RT threads must never have taken StoreLock.
		 * byFidelity and EQ\Band1 are shared by writers 0 and 1, so the
		 * file holds whichever of the two wrote last: accept either
		 * writer's last value, but only for writer 0, whose own keys
		 * are exactly those shared keys. Writers >= 1 own distinct
		 * keys (byAmbience.., EQ\Band2..) and must match their exact
		 * last write. Per-writer last values are recorded only after
		 * writes complete to avoid the race. */
		regShimFlush();
		const auto store = readRegistryStore(file);
		for (int w = 0; w < kWriters; ++w) {
			const bool shared_owner = (w == 0);
			const std::string got_int =
				store.at(asciiFromWide(std::wstring(int_suffixes[w])));
			const std::string got_band =
				store.at("EQ\\Band" + std::to_string(w + 1));
			if (shared_owner) {
				/* Accept if the file matches either writer's last value. */
				const std::string int0 = std::to_string(last_shared_int[0].load());
				const std::string int1 = std::to_string(last_shared_int[1].load());
				const std::string band0 = band_value(last_shared_band[0].load());
				const std::string band1 = band_value(last_shared_band[1].load());
				if (got_int != int0 && got_int != int1) {
					std::fprintf(stderr,
						     "FAIL concurrency-stress: final file value "
						     "for shared int key does not match either "
						     "writer's last write\n");
					return false;
				}
				if (got_band != band0 && got_band != band1) {
					std::fprintf(stderr,
						     "FAIL concurrency-stress: final file value "
						     "for shared band key does not match either "
						     "writer's last write\n");
					return false;
				}
			} else {
				const std::string expect_int = std::to_string(last_int[w].load());
				const std::string expect_band = band_value(last_band[w].load());
				if (got_int != expect_int || got_band != expect_band) {
					std::fprintf(stderr,
						     "FAIL concurrency-stress: final file value "
						     "for writer %d does not match its last write\n",
						     w);
					return false;
				}
			}
		}
		{
			std::lock_guard<std::mutex> lk(nonhot_mtx);
			if (!nonhot_seen.count(store.at("stressNonHot"))) {
				std::fprintf(stderr,
					     "FAIL concurrency-stress: final non-hot "
					     "value was never written\n");
				return false;
			}
		}
		if (regShimRtLockCount() != 0) {
			std::fprintf(stderr,
				     "FAIL concurrency-stress: RT thread took StoreLock "
				     "%llu times\n",
				     regShimRtLockCount());
			return false;
		}
		std::printf("PASS registry concurrency-stress: %d writers x %d iters, "
			    "%lld ms\n",
			    kWriters, kIters,
			    static_cast<long long>(
				    std::chrono::duration_cast<std::chrono::milliseconds>(
					    elapsed)
				    .count()));
		return true;
	});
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
	/* The concurrency stress must run before any test that primes the
	 * hot-key mirror in this process: runStoreCase() forks, and a child
	 * inherits the parent's primed mirror. regShimPrimeHotMirror() is
	 * idempotent, so a child forked after the shim checks would keep the
	 * earlier test's slot values (stale "0.00" bands) instead of the
	 * empty store its own file describes. */
	if (!runRegistryConcurrencyStress(work_dir) ||
	    !runStoreFailureChecks(work_dir) || !runShimChecks(registry)) {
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


	/* RT non-hot deferred writes (the fixed-size queue the hot fast path
	 * misses). The RT thread must defer instead of taking the store
	 * lock, a full 8-slot queue must reject with NOT_OKAY rather than
	 * block, and the drain must apply writes in arrival order so the
	 * later value for a key wins. */
	if (result == 0) {
		const std::wstring prefix =
			L"SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\";
		auto fullKey = [&](const std::wstring &suffix) {
			return prefix + suffix;
		};
		/* Run one registry write on a marked RT thread; returns the
		 * regCreateKey_Wide result code. */
		auto writeOnRtThread = [&](const std::wstring &key,
					   const wchar_t *value) {
			int rc = -1;
			/* regCreateKey_Wide takes non-const pointers (the Windows
			 * contract), so the RT thread owns writable copies. */
			std::wstring key_copy = key;
			std::wstring value_copy = value;
			std::thread rt([&]() {
				RtThreadMarker marker;
				rc = regCreateKey_Wide(REG_CURRENT_USER,
						       key_copy.data(),
						       value_copy.data());
			});
			rt.join();
			return rc;
		};
		auto storedValue = [&](const std::string &suffix) {
			auto store = readRegistryStore(registry);
			auto it = store.find(suffix);
			return it == store.end() ? std::string() : it->second;
		};
		regShimFlush();
		regShimResetRtLockCount();

		/* (a) RT non-hot write, then flush: value persists, 0 locks. */
		const std::wstring non_hot = fullKey(L"longest_buffer_msecs");
		if (writeOnRtThread(non_hot, L"42") != 0 ||
		    regShimRtLockCount() != 0) {
			std::fprintf(stderr,
				"FAIL rt non-hot write: rc or rt lock count "
				"nonzero\n");
			result = 1;
		} else {
			regShimFlush();
			if (storedValue("longest_buffer_msecs") != "42") {
				std::fprintf(stderr,
					"FAIL rt non-hot write-then-flush: "
					"stored='%s' expected '42'\n",
					storedValue("longest_buffer_msecs")
						.c_str());
				result = 1;
			} else {
				std::printf("PASS rt non-hot write-then-flush "
					    "persisted\n");
			}
		}

		/* (b) Queue full: join the flusher so no background drain can
		 * free a slot mid-burst, fill all 8 slots, and require the
		 * 9th write to be rejected with NOT_OKAY. */
		if (result == 0) {
			regShimFlushAndJoin();
			regShimResetRtLockCount();
			int rcs[9];
			std::thread rt([&]() {
				RtThreadMarker marker;
				for (int i = 0; i < 9; ++i) {
					std::wstring key =
						fullKey(L"NonHotFull" +
							std::to_wstring(i));
					std::wstring value =
						L"v" + std::to_wstring(i);
					rcs[i] = regCreateKey_Wide(
						REG_CURRENT_USER, key.data(),
						value.data());
				}
			});
			rt.join();
			bool full_ok = true;
			for (int i = 0; i < 8; ++i)
				full_ok = full_ok && rcs[i] == 0;
			full_ok = full_ok && rcs[8] != 0 &&
				  regShimRtLockCount() == 0;
			if (!full_ok) {
				std::fprintf(stderr,
					"FAIL rt non-hot queue-full: "
					"rcs=%d,%d,%d,%d,%d,%d,%d,%d,%d "
					"rt_locks=%llu\n",
					rcs[0], rcs[1], rcs[2], rcs[3],
					rcs[4], rcs[5], rcs[6], rcs[7],
					rcs[8], regShimRtLockCount());
				result = 1;
			} else {
				regShimFlush();
				bool persisted = true;
				for (int i = 0; i < 8; ++i) {
					if (storedValue("NonHotFull" +
							std::to_string(i)) !=
					    "v" + std::to_string(i))
						persisted = false;
				}
				if (!persisted ||
				    !storedValue("NonHotFull8").empty()) {
					std::fprintf(stderr,
						"FAIL rt non-hot queue-full "
						"flush: persisted=%d "
						"rejected_present=%d\n",
						(int)persisted,
						(int)!storedValue("NonHotFull8")
						      .empty());
					result = 1;
				} else {
					std::printf("PASS rt non-hot queue-full: "
						    "9th write NOT_OKAY, "
						    "8 queued persisted\n");
				}
			}
		}

		/* (c) Drain order: three writes to the same non-hot key from
		 * the RT thread; the later value must win after flush, not
		 * the first queued one. */
		if (result == 0) {
			regShimFlush();
			regShimResetRtLockCount();
			bool ok = writeOnRtThread(non_hot, L"111") == 0 &&
				  writeOnRtThread(non_hot, L"222") == 0 &&
				  writeOnRtThread(non_hot, L"333") == 0 &&
				  regShimRtLockCount() == 0;
			regShimFlush();
			if (!ok ||
			    storedValue("longest_buffer_msecs") != "333") {
				std::fprintf(stderr,
					"FAIL rt non-hot drain order: ok=%d "
					"stored='%s' expected '333'\n",
					(int)ok,
					storedValue("longest_buffer_msecs")
						.c_str());
				result = 1;
			} else {
				std::printf("PASS rt non-hot drain order: "
					    "later value '333' won\n");
			}
		}

		/* (d) Sequence order must win over slot order: an older-seq
		 * write parked in a HIGHER slot than a newer-seq write.
		 * Test (c) cannot distinguish the two drains -- its writes
		 * claim slots 0, 1, 2 in arrival order, so a slot-order
		 * drain also ends on '333'. Here two filler writes claim
		 * slots 0 and 1, then a held write claims slot 2 with an
		 * older sequence and parks in FILLING. A synchronous drain
		 * (background flusher stopped) retires only the fillers,
		 * freeing slots 0 and 1. Releasing the hold publishes the
		 * older write in slot 2, and a newer write then reuses
		 * slot 0. A sequence-ordered drain applies slot 2 ('111')
		 * before slot 0 ('333') and the last write wins; a
		 * slot-ordered drain applies slot 0 first and the older
		 * '111' would overwrite it. */
		if (result == 0) {
			const std::wstring seq_key = fullKey(L"deferSeqOrder");
			const std::wstring filler_a = fullKey(L"deferSeqFillerA");
			const std::wstring filler_b = fullKey(L"deferSeqFillerB");
			bool ok = true;
			regShimFlushAndJoin();
			regShimResetRtLockCount();
			ok = writeOnRtThread(filler_a, L"fa") == 0 &&
			     writeOnRtThread(filler_b, L"fb") == 0;
			/* Hold the older write in FILLING: it claims slot 2
			 * (slots 0 and 1 are occupied by the fillers) and
			 * takes its sequence number before parking. */
			regShimTestSetDeferHold(1);
			int held_rc = -1;
			std::thread held([&]() {
				RtThreadMarker marker;
				std::wstring copy = seq_key;
				held_rc = regCreateKey_Wide(REG_CURRENT_USER,
							    copy.data(), L"111");
			});
			bool parked = false;
			for (int i = 0; i < 10000000; ++i) {
				if (regShimTestDeferHeldCount() >= 1) {
					parked = true;
					break;
				}
				std::this_thread::yield();
			}
			ok = ok && parked;
			/* The drain spins on the FILLING slot, exhausts its
			 * wait, and applies/retires only the READY fillers,
			 * freeing slots 0 and 1 while the older write stays
			 * claimed in slot 2. */
			regShimTestDrain();
			regShimTestSetDeferHold(0);
			held.join();
			ok = ok && held_rc == 0;
			/* Newer write reuses freed slot 0 with a higher
			 * sequence number than the held write in slot 2. */
			ok = ok && writeOnRtThread(seq_key, L"333") == 0;
			regShimTestDrain();
			ok = ok && regShimRtLockCount() == 0 &&
			     storedValue("deferSeqFillerA") == "fa" &&
			     storedValue("deferSeqFillerB") == "fb" &&
			     storedValue("deferSeqOrder") == "333";
			regShimFlushAndJoin();
			if (!ok) {
				std::fprintf(stderr,
					     "FAIL rt non-hot seq-over-slot "
					     "drain: stored='%s' expected "
					     "'333' (ok=%d held_rc=%d)\n",
					     storedValue("deferSeqOrder")
					       .c_str(),
					     (int)ok, held_rc);
				result = 1;
			} else {
				std::printf("PASS rt non-hot seq-over-slot "
					    "drain: older '111' in higher "
					    "slot, newer '333' won\n");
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
