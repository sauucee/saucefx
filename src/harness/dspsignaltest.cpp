// Offline regression signals for the same float32, interleaved, in-place API
// used by the PipeWire capture callback. Never open an audio device.
#include <DfxDsp.h>
#include "filt.h"
#include "reg_linux.h"
#include "slout.h"
#include "sos.h"
#include "spectrum.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// filtBW2ANGLE is defined with external linkage in FiltCalcBiqd.cpp but is
// not declared in filt.h; declare its prototype here so the harness can
// exercise the bandwidth clamp and asin-domain guards directly.
double filtBW2ANGLE(double a, double bandwidth);

namespace {
using Samples = std::vector<float>;
namespace fs = std::filesystem;
constexpr int rate = 48000;
constexpr double tau = 6.283185307179586;
int failures = 0;

void check(bool condition, const char *message, double measured)
{
	if (!condition) {
		std::fprintf(stderr, "FAIL %s (measured %.9g)\n", message, measured);
		++failures;
	}
}

// Link the complete logging interface even in builds that optimize out
// the DSP's optional diagnostics. The Linux vtable used to be incomplete.
void dspMessages()
{
	struct Log : CSlout {
		int line = 0;
		std::wstring message;
		int Display_Wide(int number, wchar_t *text) override
		{
			line = number;
			message = text;
			return OKAY;
		}
	} log;
	wchar_t text[] = L"Stereo";
	log.Error_Wide(FIRST_LINE, text);
	check(log.line == 1 && log.message == L"Error: Stereo", "wide DSP error", log.line);
	log.Warning_Wide(FIRST_LINE, text);
	check(log.line == 1 && log.message == L"Warning: Stereo", "wide DSP warning", log.line);
	log.Message_Wide(NEXT_LINE, text);
	check(log.line == 2 && log.message == text, "wide DSP continuation", log.line);
	std::wstring longText(SLOUT_MAX_MSG_STRLEN * 2, L'x');
	log.Error_Wide(FIRST_LINE, longText.data());
	check(log.message.size() == SLOUT_MAX_MSG_STRLEN - 1, "bounded wide DSP message", log.message.size());
}

struct Engine {
	DfxDsp dsp;
	explicit Engine(int hz = rate, const wchar_t *name = L"../presets/Factsoft/Default.fac")
	{
		if (dsp.setSignalFormat(32, 2, hz, 32))
			throw std::runtime_error("setSignalFormat failed");
		load(name);
		dsp.powerOn(true);
	}

	void load(const wchar_t *name)
	{
		auto *preset = dsp.prefetchPreset(name);
		if (!preset) throw std::runtime_error("preset failed to load");
		int result = dsp.applyPreset(preset);
		dsp.freePresetSnapshot(preset);
		if (result) throw std::runtime_error("preset failed to apply");
	}

	Samples run(Samples data, int block = 256)
	{
		regShimSetRtThread(1);
		for (int frame = 0, n = data.size() / 2; frame < n; frame += block) {
			auto *p = reinterpret_cast<short *>(data.data() + 2 * frame);
			if (dsp.processAudio(p, p, std::min(n - frame, block), 0)) {
				regShimSetRtThread(0);
				throw std::runtime_error("processAudio failed");
			}
		}
		regShimSetRtThread(0);
		for (float x : data)
			if (!std::isfinite(x)) throw std::runtime_error("non-finite output");
		return data;
	}
};

Samples tone(int frames, float amplitude, int channel = 0, double freq = 1000,
	     int hz = rate)
{
	Samples data(2 * frames);
	for (int i = 0; i < frames; ++i)
		data[2 * i + channel] = amplitude * std::sin(tau * freq * i / hz);
	return data;
}

double peak(const Samples &data, int start = 0, int channel = 0)
{
	double result = 0;
	for (size_t i = 2 * start + channel; i < data.size(); i += 2)
		result = std::max(result, std::fabs(double(data[i])));
	return result;
}

void startup(const fs::path &dir)
{
	// Damaged registry values can be encountered before the host has had a
	// chance to restore a preset. They must not prevent engine construction.
	std::ofstream file(dir / "registry.txt");
	for (const char *line : {"valFidelity\t128", "valAmbience\t-1", "valBassBoost\t255",
	                         "valSurround\t9999", "valDynamicBoost\t-4", "EQ\\Band2\tnan",
	                         "EQ\\Band17\t1e99", "EQ\\Band5\t2.50",
	                         "EQ\\Band7\t3.505", "EQ\\on\t01"})
		file << "4|SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\" << line << '\n';
	file.close();
	regShimPrimeHotMirror();
	DfxDsp dsp;
	auto audio = tone(4096, 0.05f);
	auto *p = reinterpret_cast<short *>(audio.data());
	check(dsp.processAudio(p, p, 4096, 0) != 0, "wait for a negotiated format", 0);
	check(dsp.setSignalFormat(0, 0, 0, 0) != 0, "reject an empty format", 0);
	for (int i = 0; i < 2; ++i) {
		check(dsp.setSignalFormat(32, 2, 0, 32) != 0, "reject missing sample rate on every attempt", i);
		check(dsp.setSignalFormat(32, 0, rate, 32) != 0, "reject missing channel count", i);
	}
	if (dsp.setSignalFormat(32, 2, rate, 32) != 0)
		throw std::runtime_error("invalid saved controls prevented startup");
	dsp.powerOn(true);
	regShimSetRtThread(1);
	check(dsp.processAudio(p, p, 4096, 0) == 0, "process after failed format negotiation", 0);
	regShimSetRtThread(0);
	check(regShimRtLockCount() == 0, "malformed EQ is read before starting audio", regShimRtLockCount());
	check(std::all_of(audio.begin(), audio.end(), [](float x) { return std::isfinite(x); }) &&
	      peak(audio) > 0.001, "malformed settings still produce finite audio", peak(audio));
	check(dsp.getEqBandBoostCut(1) == 0 && dsp.getEqBandBoostCut(16) == 0,
	      "malformed EQ settings fall back to flat", dsp.getEqBandBoostCut(1));
	check(dsp.getEqBandBoostCut(4) == 2.5f, "other saved bands survive", dsp.getEqBandBoostCut(4));

	// An unrelated edit polls every saved band again on the next callback.
	// Include valid spellings that do not round-trip through "%.2f" or "%d".
	dsp.setEqBandBoostCut(4, -1.2345f);
	regShimSetRtThread(1);
	check(dsp.processAudio(p, p, 256, 0) == 0, "apply EQ edit after malformed settings", 0);
	regShimSetRtThread(0);
	check(regShimRtLockCount() == 0, "EQ edit never locks on malformed settings", regShimRtLockCount());
	check(dsp.getEqBandBoostCut(1) == 0 && dsp.getEqBandBoostCut(16) == 0,
	      "malformed bands remain flat after an edit", dsp.getEqBandBoostCut(1));
	check(dsp.getEqBandBoostCut(6) == 3.505f, "keep extra saved precision", dsp.getEqBandBoostCut(6));
	check(dsp.getEqBandBoostCut(4) == -1.2345f, "keep extra control precision", dsp.getEqBandBoostCut(4));

	// Refresh a different bank with a disabled EQ, a valid exponent and
	// an out-of-range gain. The callback must see the new parsed values.
	file.open(dir / "registry.txt", std::ios::trunc);
	for (const char *line : {"on\t00", "Band2\t-2.25e0", "Band17\t123", "Band7\tinf"})
		file << "4|SOFTWARE\\DFX\\13\\23\\LASTUSED_DFXP\\EQ\\" << line << '\n';
	file.close();
	regShimSyncHotMirror();
	dsp.setEqBandFrequency(4, dsp.getEqBandFrequency(4));
	regShimSetRtThread(1);
	check(dsp.processAudio(p, p, 256, 0) == 0, "refresh external EQ values", 0);
	regShimSetRtThread(0);
	check(regShimRtLockCount() == 0, "refreshed EQ stays lock-free", regShimRtLockCount());
	check(regShimEqOn() == 0, "honor a saved EQ disable with leading zeros", regShimEqOn());
	check(dsp.getEqBandBoostCut(1) == -2.25f, "parse saved exponents", dsp.getEqBandBoostCut(1));
	check(dsp.getEqBandBoostCut(16) == 12, "clamp excessive saved gains", dsp.getEqBandBoostCut(16));
	check(dsp.getEqBandBoostCut(6) == 0, "clear a newly damaged band", dsp.getEqBandBoostCut(6));
}

void boost()
{
	double previous = 0;
	for (int knob = 0; knob <= 10; ++knob) {
		Engine e;
		e.dsp.setEffectValue(DfxDsp::DynamicBoost, knob);
		double gain = peak(e.run(tone(4096, 0.01f)), 512) / 0.01;
		check(gain > previous + 0.01, "each Boost step increases quiet gain", gain);
		previous = gain;
	}
	check(std::abs(previous - 3.673) < 0.01, "Boost preserves its original ceiling", previous);
	double panned[2];
	for (int ch = 0; ch < 2; ++ch) {
		Engine e;
		e.dsp.setEffectValue(DfxDsp::DynamicBoost, 10);
		panned[ch] = peak(e.run(tone(6 * rate, 0.2f, ch)), 5 * rate, ch);
	}
	check(std::abs(panned[0] - panned[1]) < 1e-5, "Boost respects channel swaps", panned[1] - panned[0]);
	Engine flat;
	double hot = peak(flat.run(tone(3 * rate, 0.8f)), 2 * rate);
	check(std::abs(hot - 0.8 * 0.966051) < 1e-5, "Boost zero does not jump at high RMS", hot);
}

void limiterRamp()
{
	// A 1 kHz tone has an absolute peak every 24 frames. Each new peak
	// arrives before the limiter's 36-frame lookahead has finished.
	Engine e;
	auto rising = tone(rate, 1.0f);
	for (int i = 0; i < rate; ++i) {
		rising[2 * i] *= 0.1f + 0.25f * i / rate;
		rising[2 * i + 1] = -0.5f * rising[2 * i];
	}
	const auto out = e.run(rising, 257);
	for (int channel : {0, 1}) {
		double error = 0;
		for (int i = 36; i < rate; ++i)
			error = std::max(error, std::abs(double(out[2 * i + channel]) -
			                 0.966051 * rising[2 * (i - 36) + channel]));
		check(error < 1e-6, "rising peaks below the limiter ceiling retain their gain", error);
	}
	auto hot = tone(rate, 2.0f);
	const auto limited = peak(e.run(hot));
	check(limited > 0.96 && limited <= 0.966052, "limiter still catches hot peaks", limited);
	// The middle peak is still in the delay line when a lower peak starts
	// a new attack. It must not slip above the ceiling on its way out.
	e.dsp.resetAudioHistory();
	Samples overlap(2 * 128);
	for (int ch : {0, 1}) {
		overlap[ch] = 2.0f;
		overlap[2 * 37 + ch] = -1.99f;
		overlap[2 * 68 + ch] = 1.89f;
	}
	const auto peaks = e.run(overlap, 31);
	for (int ch : {0, 1})
		check(peak(peaks, 0, ch) <= 0.966052, "overlapping peaks stay limited", peak(peaks, 0, ch));
}

void ambience()
{
	double previous = 0;
	for (int knob = 0; knob <= 10; ++knob) {
		Engine e;
		e.dsp.setEffectValue(DfxDsp::Ambience, knob);
		Samples impulse(4096);
		impulse[0] = 0.1f;
		auto out = e.run(impulse);
		// The first right-channel reflection precedes feedback. Its gain
		// should rise with the knob and keep the same polarity as at 10.
		double tap = 0;
		for (size_t i = 1; i < out.size(); i += 2) {
			if (std::abs(out[i]) > 1e-10) { tap = out[i]; break; }
		}
		if (knob == 0) check(tap == 0, "Ambience zero is dry", tap);
		else check(tap < previous, "Ambience reflection grows without polarity reversal", tap);
		previous = tap;
	}
}

void history()
{
	Engine power;
	power.dsp.setEffectValue(DfxDsp::Ambience, 10);
	power.run(tone(4096, 0.1f));
	power.dsp.powerOn(false);
	check(!power.dsp.isPowerOn(), "power getter reports bypass", power.dsp.isPowerOn());
	const auto bypass = tone(4096, 0.2f);
	check(power.run(bypass) == bypass, "power off passes dry samples", 0);
	power.dsp.powerOn(true);
	check(power.dsp.isPowerOn(), "power getter reports enabled", power.dsp.isPowerOn());
	double stale = peak(power.run(Samples(2 * rate)));
	check(stale < 1e-8, "power cycle discards delay and reverb history", stale);

	for (auto effect : {DfxDsp::Ambience, DfxDsp::Bass, DfxDsp::Fidelity}) {
		Engine e;
		e.dsp.setEffectValue(effect, 10);
		e.run(tone(8192, 0.2f, 0, 90));
		e.dsp.setEffectValue(effect, 0);
		e.run(Samples(2 * rate));
		e.dsp.setEffectValue(effect, 10);
		stale = peak(e.run(Samples(2 * rate)));
		check(stale < 1e-8, "re-enabling an effect cannot replay old audio", stale);
	}
	Engine eq;
	eq.dsp.setEqBandBoostCut(0, 12);
	eq.run(tone(8192, 0.1f, 0, eq.dsp.getEqBandFrequency(0)));
	eq.dsp.setEqBandBoostCut(0, 0);
	eq.run(Samples(2 * rate));
	eq.dsp.setEqBandBoostCut(0, 12);
	stale = peak(eq.run(Samples(2 * rate)));
	check(stale < 1e-8, "zeroed EQ band forgets old resonances", stale);
	eq.run(tone(8192, 0.1f, 0, eq.dsp.getEqBandFrequency(0)));
	eq.dsp.eqOn(false);
	eq.run(Samples(2 * rate));
	eq.dsp.eqOn(true);
	stale = peak(eq.run(Samples(2 * rate)));
	check(stale < 1e-8, "disabled EQ forgets old resonances", stale);
}

void disabledEq()
{
	Engine e;
	e.dsp.setEqBandBoostCut(0, 6);
	e.dsp.eqOn(false);
	e.run(Samples(1024));
	auto input = tone(rate, 0.05f, 0, e.dsp.getEqBandFrequency(0));
	e.dsp.setEqBandBoostCut(0, 6);
	double restored = peak(e.run(input), rate / 2);
	check(restored < 0.051, "unchanged session restore preserves EQ off", restored);
	e.dsp.setEqBandBoostCut(0, 12);
	double edited = peak(e.run(input), rate / 2);
	check(edited > 0.15, "editing a disabled EQ makes the new gain audible", edited);
	Engine bass;
	bass.dsp.setEffectValue(DfxDsp::Bass, 10);
	bass.dsp.eqOn(false);
	double low = peak(bass.run(tone(rate, 0.05f, 0, 90)), rate / 2);
	check(low > 0.15, "disabling EQ leaves the independent Bass effect active", low);
}

void flatEq()
{
	// Bypassing all zero-gain filters must leave the other controls live.
	auto input = tone(rate, 0.1f);
	for (size_t i = 0; i < input.size(); i += 2) input[i + 1] = input[i];
	Engine gain;
	gain.dsp.setMasterGain(-6);
	const auto quiet = gain.run(input);
	check(std::abs(peak(quiet) - 0.0484) < 0.001, "flat EQ applies master gain", peak(quiet));
	Engine balance;
	balance.dsp.setBalance(6);
	const auto panned = balance.run(input);
	const double ratio = peak(panned) / peak(panned, 0, 1);
	check(std::abs(ratio - 0.501) < 0.001, "flat EQ applies balance", ratio);
	Engine normalized;
	normalized.dsp.setNormalization(-40);
	const double reduced = peak(normalized.run(input), rate / 2);
	check(reduced > 0 && reduced < 0.025, "flat EQ applies normalization", reduced);
	Engine leveled;
	leveled.dsp.setVolumeLeveling(4);
	const double lifted = peak(leveled.run(input), rate / 2);
	check(lifted > 0.1, "flat EQ applies volume leveling", lifted);
}

void graphAndIdle()
{
	Engine graph;
	graph.run(tone(4096, 0.2f));
	graph.dsp.resetAudioHistory();
	if (graph.dsp.setSignalFormat(32, 2, rate, 32)) throw std::runtime_error("reconnect failed");
	double tail = peak(graph.run(Samples(2048)));
	check(tail < 1e-8, "a new graph at the same rate gets no stale audio", tail);

	// Only the first four seconds of digital silence reach processAudio.
	// Compare the quiet onset after a further eight skipped seconds against
	// an otherwise identical always-processing reference.
	double wake[2];
	for (int skipped = 0; skipped < 2; ++skipped) {
		Engine e;
		e.dsp.setEffectValue(DfxDsp::DynamicBoost, 10);
		auto loud = tone(8 * rate, 0.8f);
		for (size_t i = 0; i < loud.size(); i += 2) loud[i+1] = loud[i];
		e.run(loud);
		e.run(Samples(2 * 4 * rate));
		if (!skipped) e.run(Samples(2 * 8 * rate));
		else for (int i = 0; i < 8 * rate; i += 256) e.dsp.advanceSilence(256);
		wake[skipped] = peak(e.run(tone(512, 0.001f)));
	}
	check(std::abs(wake[0] - wake[1]) < 1e-7, "Boost recovers during suspended processing", wake[1] - wake[0]);
}

void saveFlags(const fs::path &dir)
{
	Engine e;
	e.dsp.setEffectValue(DfxDsp::Fidelity, 0);
	e.dsp.setEffectValue(DfxDsp::Ambience, 5);
	e.dsp.setEffectValue(DfxDsp::Surround, 0);
	e.dsp.setEffectValue(DfxDsp::DynamicBoost, 0);
	e.dsp.setEffectValue(DfxDsp::Bass, 0);
	if (e.dsp.savePreset(L"Edited", dir.wstring())) throw std::runtime_error("savePreset failed");
	std::ifstream file(dir / "Edited.fac");
	int seen = 0;
	for (std::string line; std::getline(file, line);) {
		int flag, index;
		if (std::sscanf(line.c_str(), "%d: Integer[%d]", &flag, &index) == 2 && index < 5) {
			check(flag == (index == 2), "export flags match edited effects", index);
			++seen;
		}
	}
	check(seen == 5, "export contains five effect flags", seen);
}

void presetCompatibility(const fs::path &dir)
{
	// The factory files have ten bands. Loading one after a custom 31-band
	// file must sound the same as selecting it in a fresh process.
	Engine custom;
	custom.dsp.setEqBandFrequency(7, 4700);
	custom.dsp.setEqBandFrequency(17, 1000.001f);
	custom.dsp.setEqBandFrequency(18, 1000.002f);
	custom.dsp.setEqBandBoostCut(17, 3.1234567f);
	if (custom.dsp.savePreset(L"Custom centres", dir.wstring()))
		throw std::runtime_error("custom preset export failed");
	Engine switched(rate, (dir / "Custom centres.fac").wstring().c_str());
	check(switched.dsp.getEqBandFrequency(7) == 4700, "custom preset restores its centre", switched.dsp.getEqBandFrequency(7));
	for (int i : {17, 18})
		check(switched.dsp.getEqBandFrequency(i) == custom.dsp.getEqBandFrequency(i),
		      "preset export keeps distinct nearby centres", switched.dsp.getEqBandFrequency(i));
	check(switched.dsp.getEqBandBoostCut(17) == custom.dsp.getEqBandBoostCut(17),
	      "preset export round-trips fractional gains", switched.dsp.getEqBandBoostCut(17));
	switched.load(L"../presets/Factsoft/2.fac");
	check(switched.dsp.getEqBandFrequency(7) == 100, "factory preset restores the ISO centre", switched.dsp.getEqBandFrequency(7));
	const auto bass = tone(rate / 2, 0.02f, 0, 100);
	Engine fresh(rate, L"../presets/Factsoft/2.fac");
	check(switched.run(bass) == fresh.run(bass), "factory sound is independent of previous custom centres", 0);

	// Round-trip a real Music preset with EQ disabled. The host reasserts
	// frequency and gain together when restoring the session.
	Engine source(rate, L"../presets/Factsoft/2.fac");
	source.dsp.eqOn(false);
	if (source.dsp.savePreset(L"Disabled", dir.wstring()))
		throw std::runtime_error("disabled preset export failed");
	Engine restored(rate, (dir / "Disabled.fac").wstring().c_str());
	for (int i = 0; i < restored.dsp.getNumEqBands(); ++i) {
		const float gain = restored.dsp.getEqBandBoostCut(i);
		restored.dsp.setEqBandFrequency(i, restored.dsp.getEqBandFrequency(i));
		restored.dsp.setEqBandBoostCut(i, gain);
	}
	const auto input = tone(rate / 2, 0.02f, 0, 125);
	const auto bypassed = restored.run(input);
	restored.dsp.resetAudioHistory();
	restored.dsp.eqOn(false);
	check(restored.run(input) == bypassed, "preset/session restore keeps EQ bypassed", 0);
	restored.dsp.resetAudioHistory();
	restored.dsp.eqOn(true);
	check(restored.run(input) != bypassed, "loaded EQ has audible nonzero bands", 0);

	for (int i = 1; i <= 12; ++i) {
		const auto path = L"../presets/Factsoft/" + std::to_wstring(i) + L".fac";
		Engine preset(rate, path.c_str());
		auto first = preset.run(input, 257);
		preset.dsp.powerOn(false);
		check(preset.run(input) == input, "factory preset bypass passes clean audio", i);
		preset.dsp.powerOn(true);
		check(preset.run(input, 257) == first, "power cycle restores the original preset response", i);
	}
}

void eqCenters()
{
	// Imported presets can use centres down to 10 Hz. A bass-only curve
	// must not turn into a full-band gain control below the first ISO band.
	for (int hz : {48000, 192000}) {
		Engine e(hz);
		e.dsp.setEqBandFrequency(0, 10);
		e.dsp.setEqBandBoostCut(0, 12);
		double mid = peak(e.run(tone(hz, 0.01f, 0, 1000, hz)), hz / 2);
		check(std::abs(mid - 0.00966051) < 0.0001, "10 Hz boost leaves 1 kHz alone", mid);
		double bass = peak(e.run(tone(hz * 2, 0.01f, 0, 10, hz)), hz);
		check(std::abs(bass - 0.03846) < 0.0005, "10 Hz boost reaches its target", bass);
	}

	for (int hz : {44100, 48000, 96000, 176400, 192000}) {
		Engine e(hz);
		for (int i = 0; i < e.dsp.getNumEqBands(); ++i) {
			double freq = e.dsp.getEqBandFrequency(i);
			// At high rates a single 20 Hz cycle spans nearly ten thousand
			// samples. Probe the low bands where coefficient rounding matters.
			if (hz > 96000 && freq > 63) break;
			const int gain = hz == 192000 && i == 1 ? 3 : i % 2 ? -6 : 6;
			e.dsp.setEqBandBoostCut(i, gain);
			const auto out = e.run(tone(hz + hz / 2, 0.01f, 0, freq, hz));
			// The last second contains whole or half cycles for every
			// ISO band, so RMS also works at frequencies near Nyquist.
			double power = 0;
			for (size_t j = hz; j < out.size(); j += 2)
				power += double(out[j]) * out[j];
			double measured = 20 * std::log10(std::sqrt(2 * power / hz) / 0.00966051);
			if (std::abs(measured - gain) >= 0.25)
				std::fprintf(stderr, "EQ %d Hz, %.1f Hz center, %+d dB expected\n", hz, freq, gain);
			check(std::abs(measured - gain) < 0.25, "EQ gain at band center (dB)", measured);
			e.dsp.setEqBandBoostCut(i, 0);
		}
	}
}

double spectrumPeak(DfxDsp &dsp)
{
	float bands[10] = {};
	dsp.getSpectrumBandValues(bands, 10);
	double max = 0;
	for (float value : bands) {
		check(std::isfinite(value) && value >= 0 && value <= 1, "spectrum range", value);
		max = std::max(max, double(value));
	}
	return max;
}

void malformedAudio()
{
	// A bad sample must never poison the IIR state or other channels. Hit
	// both sides of the 16,384-frame split and keep real over-unity peaks.
	using Limits = std::numeric_limits<float>;
	const int frames = 16384 + 257;
	const auto cleanTone = tone(rate / 2, 0.1f);
	for (const auto *path : {L"../presets/Factsoft/Default.fac", L"../presets/Factsoft/2.fac"}) {
		for (bool powered : {false, true}) {
			Engine e(rate, path);
			e.dsp.powerOn(powered);
			auto input = tone(frames, 0.1f);
			input[4] = 2.0f;
			input[9] = -1.5f;
			auto clean = input;
			for (int start : {21, 2 * 16384 + 14}) {
				for (float bad : {Limits::quiet_NaN(), Limits::infinity(), -Limits::infinity(), Limits::max(), -Limits::max()}) {
					input[start] = bad;
					clean[start++] = 0;
				}
			}
			const auto expected = e.run(clean, frames);
			const auto recovery = e.run(cleanTone);
			if (!powered) check(expected == clean, "bypass preserves valid over-unity peaks", 0);
			for (bool inPlace : {false, true}) {
				e.dsp.resetAudioHistory();
				auto output = input;
				auto *source = reinterpret_cast<short *>((inPlace ? output : input).data());
				regShimSetRtThread(1);
				int result = e.dsp.processAudio(source, reinterpret_cast<short *>(output.data()), frames, 0);
				regShimSetRtThread(0);
				check(!result && output == expected, "malformed samples alone become silence", result);
				check(e.run(cleanTone) == recovery, "malformed samples leave no persistent damage", inPlace);
				spectrumPeak(e.dsp);
			}
		}
	}
}

void spectrum()
{
	Engine e;
	e.run(Samples(2 * rate));
	check(spectrumPeak(e.dsp) == 0, "idle spectrum is exactly zero", spectrumPeak(e.dsp));
	e.run(tone(rate, 0.1f));
	check(spectrumPeak(e.dsp) > 0.05, "spectrum responds to audio", spectrumPeak(e.dsp));
	e.dsp.setSpectrumEnabled(false);
	check(spectrumPeak(e.dsp) == 0, "disabling the meter clears its display", spectrumPeak(e.dsp));
	e.run(tone(rate, 0.1f));
	check(spectrumPeak(e.dsp) == 0, "hidden meter stays silent during playback", spectrumPeak(e.dsp));
	e.dsp.setSpectrumEnabled(true);
	check(spectrumPeak(e.dsp) == 0, "resumed meter begins empty", spectrumPeak(e.dsp));
	e.run(Samples(2 * 256));
	check(spectrumPeak(e.dsp) < 0.05, "resumed meter discards old levels", spectrumPeak(e.dsp));
	e.run(tone(rate, 0.1f));
	check(spectrumPeak(e.dsp) > 0.05, "resumed meter shows new playback", spectrumPeak(e.dsp));
	e.run(Samples(2 * 4 * rate));
	e.dsp.advanceSilence(8 * rate);
	check(spectrumPeak(e.dsp) == 0, "suspended spectrum drains to zero", spectrumPeak(e.dsp));
	e.run(tone(rate, 0.1f));
	e.dsp.powerOn(false);
	e.run(tone(4096, 0.1f));
	check(spectrumPeak(e.dsp) == 0, "bypass clears previous spectrum", spectrumPeak(e.dsp));
	e.dsp.powerOn(true);
	e.run(tone(rate, 0.1f));
	e.dsp.resetAudioHistory();
	check(spectrumPeak(e.dsp) == 0, "disconnect clears spectrum even with no callback", spectrumPeak(e.dsp));

	// Window visibility must never reset or interrupt an audible effect tail.
	Engine reference(rate, L"../presets/Factsoft/2.fac");
	Engine hidden(rate, L"../presets/Factsoft/2.fac");
	for (Engine *engine : {&reference, &hidden}) {
		engine->dsp.setEffectValue(DfxDsp::Ambience, 10);
		engine->run(tone(8192, 0.1f));
	}
	for (bool enabled : {false, false, true}) {
		hidden.dsp.setSpectrumEnabled(enabled);
		const Samples silence(2 * 2048);
		const auto tail = reference.run(silence);
		check(peak(tail) > 0 && hidden.run(silence) == tail,
		      "meter visibility leaves playing audio unchanged", enabled);
	}

	// The GUI polls these bands independently of the PipeWire callback.
	// Exercise publication and reset together under ThreadSanitizer.
	auto audio = std::async(std::launch::async, [&e] {
		const auto input = tone(rate / 4, 0.1f);
		for (int i = 0; i < 16; ++i) {
			e.dsp.setSpectrumEnabled(i % 2 != 0);
			e.dsp.resetAudioHistory();
			e.run(input, 127);
		}
	});
	do {
		spectrumPeak(e.dsp);
		std::this_thread::yield();
	} while (audio.wait_for(std::chrono::seconds(0)) != std::future_status::ready);
	audio.get();
	check(spectrumPeak(e.dsp) > 0.05, "meter recovers after repeated graph resets", spectrumPeak(e.dsp));
}

void meterDelay()
{
	// At the host's 40 ms refresh, the maximum delay spans 125 rows.
	// Compare against an immediate meter across two complete ring wraps.
	PT_HANDLE *live = nullptr, *delayed = nullptr;
	if (spectrumNew(&live, 10, 0, 0.04f, nullptr, 0) ||
	    spectrumNew(&delayed, 10, 5, 0.04f, nullptr, 0))
		throw std::runtime_error("meter creation failed");
	constexpr int frames = rate / 25;
	float history[260][10] = {}, displayed[10], zero[10] = {};
	for (int row = 0; row < 260; ++row) {
		auto input = tone(frames, 0.01f + row * 0.0001f);
		for (auto *meter : {live, delayed})
			if (spectrumProcess(meter, input.data(), frames, 2, rate, 1))
				throw std::runtime_error("meter update failed");
		spectrumGetBandValues(live, history[row], 10);
		spectrumGetBandValues(delayed, displayed, 10);
		check(std::equal(displayed, displayed + 10, row < 125 ? zero : history[row - 125]),
		      "maximum meter delay survives wraparound", row);
	}
	check(spectrumSetDelay(delayed, std::numeric_limits<float>::quiet_NaN()) != 0,
	      "invalid meter delay is rejected", 0);
	check(spectrumReset(delayed) == 0, "meter delay can be reset", 0);
	auto input = tone(frames, 0.1f);
	spectrumProcess(delayed, input.data(), frames, 2, rate, 1);
	spectrumGetBandValues(delayed, displayed, 10);
	check(std::equal(displayed, displayed + 10, zero), "reset clears delayed meter rows", 0);
	spectrumFreeUp(&live);
	spectrumFreeUp(&delayed);
}

void channelLayouts()
{
	Engine e(rate, L"../presets/Factsoft/11.fac");
	constexpr int frames = 257;
	constexpr float sentinel = 7.5f;
	for (int channels : {1, 2, 4, 6, 8, 4, 2, 1}) {
		if (e.dsp.setSignalFormat(32, channels, rate, 32))
			throw std::runtime_error("channel layout change failed");
		e.dsp.resetAudioHistory();
		// A 64-bit read of the 32-bit mono flag included the reverb's mute
		// parameter and made the effect read and write a second channel.
		Samples data(frames * (channels + 1), sentinel);
		std::fill_n(data.begin(), frames * channels, 0.1f);
		auto *samples = reinterpret_cast<short *>(data.data());
		regShimSetRtThread(1);
		int result = e.dsp.processAudio(samples, samples, frames, 0);
		regShimSetRtThread(0);
		check(result == 0, "process the negotiated channel layout", channels);
		check(std::all_of(data.begin() + frames * channels, data.end(),
		                  [](float sample) { return sample == sentinel; }),
		      "effects respect channel boundaries", channels);
		for (int channel = 0; channel < channels; ++channel) {
			float high = 0;
			for (int i = 0; i < frames; ++i)
				high = std::max(high, std::abs(data[i * channels + channel]));
			check(high > 1e-4f && high <= 1.0f, "active channel has audible output", high);
		}
	}

	// The WAV harness converts integer audio before processing. Exercise
	// both conversion and channel reordering across the 16,384-frame split.
	Engine pcm;
	for (int channels : {1, 2, 4, 6, 8, 4, 2}) {
		if (pcm.dsp.setSignalFormat(16, channels, rate, 16))
			throw std::runtime_error("PCM format change failed");
		pcm.dsp.resetAudioHistory();
		constexpr int count = 16384 + 257;
		std::vector<short> data(count * channels), expected(data.size());
		// The last impulse must emerge in the otherwise silent next block.
		for (int frame : {0, 16380}) {
			for (int ch = 0; ch < channels; ++ch) {
				data[frame * channels + ch] = 1000 * (ch + 1);
				expected[(frame + 36) * channels + ch] = 966 * (ch + 1);
			}
		}
		regShimSetRtThread(1);
		const int result = pcm.dsp.processAudio(data.data(), data.data(), count, 0);
		regShimSetRtThread(0);
		check(result == 0 && data == expected, "PCM channel order and limiter delay", channels);
	}
}

void concurrentControls()
{
	Engine e(rate, L"../presets/Factsoft/2.fac");
	const auto signal = tone(2 * rate, 0.1f);
	const auto reference = e.run(signal, 127);
	const float frequency = e.dsp.getEqBandFrequency(17);
	const float gain = e.dsp.getEqBandBoostCut(17);
	e.dsp.resetAudioHistory();
	// Reasserting identical controls cannot drop dry blocks into the stream,
	// stall playback or reset the active filters while a slider is busy.
	std::atomic<bool> running{false};
	auto audio = std::async(std::launch::async, [&] {
		running.store(true);
		return e.run(signal, 127);
	});
	while (!running.load()) std::this_thread::yield();
	do {
		e.dsp.setEqBandFrequency(17, frequency);
		e.dsp.setEqBandBoostCut(17, gain);
	} while (audio.wait_for(std::chrono::seconds(0)) != std::future_status::ready);
	check(audio.get() == reference, "concurrent unchanged settings preserve every sample", gain);

	// Exercise actual edits and preset replacement while the audio callback
	// runs, including fresh format negotiation after a graph change.
	auto *preset = e.dsp.prefetchPreset(L"../presets/Factsoft/2.fac");
	if (!preset) throw std::runtime_error("stress preset failed to load");
	running.store(false);
	auto changes = std::async(std::launch::async, [&] {
		const auto input = tone(4096, 0.05f);
		running.store(true);
		for (int i = 0; i < 32; ++i) {
			if (i % 8 == 0 && e.dsp.setSignalFormat(32, 2, i % 16 ? rate : 44100, 32))
				throw std::runtime_error("concurrent format change failed");
			regShimSetRtThread(1);
			int applied = e.dsp.tryApplyPreset(preset);
			regShimSetRtThread(0);
			if (applied != 0 && applied != 1) throw std::runtime_error("audio-side preset failed");
			e.run(input, 127);
		}
	});
	while (!running.load()) std::this_thread::yield();
	int i = 0;
	do {
		e.dsp.setEffectValue(static_cast<DfxDsp::Effect>(i % DfxDsp::NumEffects), i % 11);
		e.dsp.setEqBandBoostCut(i % 31, i % 13 - 6);
		e.dsp.powerOn(i % 7 != 3);
		check(std::isfinite(e.dsp.getEffectValue(DfxDsp::Ambience)) &&
		      std::isfinite(e.dsp.getEqBandFrequency(17)) && std::isfinite(e.dsp.getEqBandBoostCut(17)),
		      "concurrent control readback", i);
		if (e.dsp.getTotalAudioProcessedTime() > 1000) e.dsp.resetTotalAudioProcessedTime();
		if (i % 8 == 0) check(e.dsp.applyPreset(preset) == 0, "concurrent preset applies", i);
		i++;
	} while (changes.wait_for(std::chrono::seconds(0)) != std::future_status::ready);
	changes.get();
	e.dsp.freePresetSnapshot(preset);
}

double amplitude(const Samples &out, int hz, int freq)
{
	double real = 0, imag = 0;
	for (int i = hz / 10; i < hz / 5; ++i) {
		real += out[2*i] * std::cos(tau * freq * i / hz);
		imag += out[2*i] * std::sin(tau * freq * i / hz);
	}
	return 20 * std::hypot(real, imag) / hz;
}

void highRates()
{
	for (int hz : {88200, 96000, 176400, 192000}) {
		Engine e(hz);
		const int freq = hz == 192000 ? 56000 : hz == 176400 ? 70000 : 30000;
		const int alias = std::abs((hz == 192000 ? hz / 4 : hz / 2) - freq);
		for (int block : {256, 257}) {
			auto out = e.run(tone(hz / 5, 0.05f, 0, freq, hz), block);
			double folded = amplitude(out, hz, alias);
			check(folded < 1e-5, "high-rate playback does not alias into the audible band", folded);
			double preserved = amplitude(out, hz, freq);
			check(preserved > 0.047 && preserved < 0.05, "high-rate playback preserves the input tone", preserved);
		}
		double audible = peak(e.run(tone(hz / 10, 0.05f, 0, 1000, hz)), hz / 20);
		check(audible > 0.047 && audible < 0.05, "high-rate audible tone survives", audible);
		for (int block : {1, 2, 3}) {
			e.dsp.resetAudioHistory();
			Samples impulse(1024);
			impulse[0] = 0.1f;
			auto out = e.run(impulse, block);
			int delay = int(hz * 0.00075);
			check(std::abs(out[2 * delay] - 0.0966051) < 1e-6,
			      "tiny blocks keep the exact limiter delay", out[2 * delay]);
		}
	}

	// Exercise reconfiguration of the same live processor, including the
	// full reverb buffer and lookahead line at their maximum supported rate.
	Engine music(rate, L"../presets/Factsoft/2.fac");
	for (int hz : {44100, 192000, 88200, 176400, 96000, 48000}) {
		if (music.dsp.setSignalFormat(32, 2, hz, 32))
			throw std::runtime_error("rate switch failed");
		for (auto effect : {DfxDsp::Ambience, DfxDsp::Surround, DfxDsp::DynamicBoost,
		                    DfxDsp::Bass, DfxDsp::Fidelity})
			music.dsp.setEffectValue(effect, 10);
		auto out = music.run(tone(hz, 0.05f, 0, 90, hz), 257);
		double level = peak(out, hz / 2);
		check(level > 0.1 && level <= 1, "active effects work after a rate change", level);
		music.dsp.resetAudioHistory();
		double tail = peak(music.run(Samples(2 * hz), 257));
		check(tail < 1e-8, "reset clears active filters at every rate", tail);
	}
}
// --- sos-level coefficient / recurrence regressions -------------------------
// Fresh handle per run so filter state starts clean; volume leveling is
// off by default (target_rms == 0), so sosProcessBuffer output is the
// pure section response.
struct SosLog : CSlout {
	int Display_Wide(int, wchar_t *) override { return OKAY; }
};

struct SectionCoeffs {
	float b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
	int type = 0, on = 0;
};

SectionCoeffs getSection(PT_HANDLE *h, int section)
{
	SectionCoeffs c;
	float a1_old = 0, a2_old = 0;
	if (sosGetSection(h, section, &c.b0, &c.b1, &c.b2, &c.a1, &c.a2,
	                  &a1_old, &a2_old, &c.type, &c.on) != OKAY)
		throw std::runtime_error("sosGetSection failed");
	return c;
}

Samples sosRunParametric(int hz, const Samples &input, SectionCoeffs *coeffs)
{
	SosLog log;
	PT_HANDLE *h = nullptr;
	if (sosNew(&h, &log, 2) != OKAY)
		throw std::runtime_error("sosNew failed");
	if (filtSosParametric(h, 0, (realtype)hz, 1000.0f, 6.0f, 1.0f) != OKAY)
		throw std::runtime_error("filtSosParametric failed");
	if (coeffs) *coeffs = getSection(h, 0);
	Samples out = input;
	if (sosProcessBuffer(h, out.data(), out.data(), (int)out.size(), 1,
	                     (realtype)hz) != OKAY)
		throw std::runtime_error("sosProcessBuffer failed");
	sosFreeUp(&h);
	return out;
}

void rateSwitchStability()
{
	// Deterministic input: a 1 kHz tone plus a decaying impulse train.
	Samples input(4800);
	for (int i = 0; i < (int)input.size(); ++i)
		input[i] = 0.5f * (float)std::sin(tau * 1000.0 * i / rate) +
		           (i % 240 == 0 ? 0.25f : 0.0f);

	SectionCoeffs c48, c441;
	Samples first = sosRunParametric(rate, input, &c48);
	Samples again = sosRunParametric(rate, input, nullptr);
	check(first.size() == again.size() &&
	          std::equal(first.begin(), first.end(), again.begin()),
	      "48k re-derivation is bit-identical", 0.0);
	Samples at441 = sosRunParametric(44100, input, &c441);
	double coeffShift = std::max({std::abs(c48.b0 - c441.b0),
	                              std::abs(c48.b1 - c441.b1),
	                              std::abs(c48.a1 - c441.a1),
	                              std::abs(c48.a2 - c441.a2)});
	check(coeffShift > 1e-6, "44.1k re-derives different coefficients", coeffShift);
	double outDiff = 0.0;
	bool finite = true;
	for (std::size_t i = 0; i < first.size(); ++i) {
		outDiff = std::max(outDiff, std::abs(static_cast<double>(first[i]) - at441[i]));
		finite = finite && std::isfinite(at441[i]);
	}
	check(finite, "44.1k output is finite", outDiff);
	check(outDiff > 1e-6, "44.1k output differs from 48k (rate really applied)", outDiff);

	// Unity path: a boosted section must record response 0 and flag off
	// once sosSetSectionUnityGain runs, so a later re-derivation cannot
	// resurrect the stale boost.
	SosLog log;
	PT_HANDLE *h = nullptr;
	if (sosNew(&h, &log, 2) != OKAY)
		throw std::runtime_error("sosNew failed");
	if (filtSosParametric(h, 0, (realtype)rate, 1000.0f, 6.0f, 1.0f) != OKAY)
		throw std::runtime_error("filtSosParametric failed");
	realtype *response = nullptr;
	if (sosGetCenterFreqResponseArray(h, &response) != OKAY || response == nullptr)
		throw std::runtime_error("sosGetCenterFreqResponseArray failed");
	check(response[0] == 6.0f, "boost recorded before unity", response[0]);
	if (sosSetSectionUnityGain(h, 0, IS_TRUE) != OKAY)
		throw std::runtime_error("sosSetSectionUnityGain failed");
	check(response[0] == 0.0f, "unity clears stored response", response[0]);
	check(getSection(h, 0).on == IS_FALSE, "unity clears section_on_flag", 0.0);
	sosFreeUp(&h);
}

void shelfRecurrence()
{
	// A shelf section has a1 != b1, unlike a peaking section. The old
	// generic processSection used b1 for both terms; this test fails
	// against that recurrence and passes with s1 <- b1*x - a1*y + s2.
	SosLog log;
	PT_HANDLE *h = nullptr;
	if (sosNew(&h, &log, 2) != OKAY)
		throw std::runtime_error("sosNew failed");
	if (filtSosShelf(h, 0, FILT_HI_SHELF, (realtype)rate, 1000.0f, 6.0f) != OKAY)
		throw std::runtime_error("filtSosShelf failed");
	SectionCoeffs c = getSection(h, 0);
	check(std::abs(c.a1 - c.b1) > 1e-4, "shelf section has a1 != b1",
	      std::abs(c.a1 - c.b1));

	Samples input(512);
	unsigned state = 12345;
	for (int i = 0; i < (int)input.size(); ++i) {
		state = state * 1664525u + 1013904223u;
		input[i] = (float)((state >> 8) & 0xFFFF) / 32768.0f - 1.0f;
	}
	input[0] = 1.0f;
	Samples out = input;
	if (sosProcessBuffer(h, out.data(), out.data(), (int)out.size(), 1,
	                     (realtype)rate) != OKAY)
		throw std::runtime_error("sosProcessBuffer failed");
	sosFreeUp(&h);

	double s1 = 0.0, s2 = 0.0, maxErr = 0.0;
	for (std::size_t i = 0; i < input.size(); ++i) {
		const double x = input[i];
		const double y = s1 + (double)c.b0 * x;
		s1 = (double)c.b1 * x - (double)c.a1 * y + s2;
		s2 = (double)c.b2 * x - (double)c.a2 * y;
		maxErr = std::max(maxErr, std::abs(y - out[i]));
	}
	check(maxErr < 1e-4, "shelf output matches corrected DF-II transposed recurrence", maxErr);
}

// --- coefficient-design boundary inputs (2a65a28 guards) -------------------
int nonFiniteCount(const SectionCoeffs &c)
{
	int bad = 0;
	if (!std::isfinite(c.b0)) ++bad;
	if (!std::isfinite(c.b1)) ++bad;
	if (!std::isfinite(c.b2)) ++bad;
	if (!std::isfinite(c.a1)) ++bad;
	if (!std::isfinite(c.a2)) ++bad;
	return bad;
}

double peakOf(const Samples &s, std::size_t first, std::size_t count)
{
	double peak = 0.0;
	for (std::size_t i = first; i < first + count && i < s.size(); ++i)
		peak = std::max(peak, (double)std::abs(s[i]));
	return peak;
}

// Run a unit impulse through the handle's section and require a stable,
// bounded response: finite everywhere, peak below the +-15 dB linear
// gain headroom, and the tail (last 256 samples) decaying well below the
// first 256. A pole on or outside the unit circle would show up as a
// non-decaying or growing tail.
void checkImpulseDecays(PT_HANDLE *h, const char *label)
{
	Samples input(1024, 0.0f);
	input[0] = 1.0f;
	if (sosProcessBuffer(h, input.data(), input.data(), (int)input.size(), 1,
	                     (realtype)rate) != OKAY)
		throw std::runtime_error("sosProcessBuffer failed");
	int bad = 0;
	for (float x : input)
		if (!std::isfinite(x)) ++bad;
	check(bad == 0, (std::string(label) + ": impulse stays finite").c_str(), bad);
	double global = peakOf(input, 0, input.size());
	check(global < 10.0, (std::string(label) + ": impulse bounded").c_str(), global);
	double first = peakOf(input, 0, 256);
	double tail = peakOf(input, input.size() - 256, 256);
	check(tail < 0.1 * first && tail < 1.0,
	      (std::string(label) + ": impulse decays").c_str(), tail);
}

void checkBoundaryParametric(float fc, float boost, float q, const char *label)
{
	SosLog log;
	PT_HANDLE *h = nullptr;
	if (sosNew(&h, &log, 2) != OKAY)
		throw std::runtime_error("sosNew failed");
	if (filtSosParametric(h, 0, (realtype)rate, fc, boost, q) != OKAY)
		throw std::runtime_error("filtSosParametric failed");
	SectionCoeffs c = getSection(h, 0);
	check(nonFiniteCount(c) == 0,
	      (std::string(label) + ": coefficients finite").c_str(), nonFiniteCount(c));
	checkImpulseDecays(h, label);
	sosFreeUp(&h);
}

void checkBoundaryShelf(int high_or_low, float fc, float boost, const char *label)
{
	SosLog log;
	PT_HANDLE *h = nullptr;
	if (sosNew(&h, &log, 2) != OKAY)
		throw std::runtime_error("sosNew failed");
	if (filtSosShelf(h, 0, high_or_low, (realtype)rate, fc, boost) != OKAY)
		throw std::runtime_error("filtSosShelf failed");
	SectionCoeffs c = getSection(h, 0);
	check(nonFiniteCount(c) == 0,
	      (std::string(label) + ": coefficients finite").c_str(), nonFiniteCount(c));
	checkImpulseDecays(h, label);
	sosFreeUp(&h);
}

void boundaryInputs()
{
	// Parametric: freq -> 0 / fs/2, boost at +-15 dB, Q -> 0 / max. The
	// double-precision coefficient math and the relative-threshold /
	// fmax(0, ...) radicand guards in filtCalcParametric must keep every
	// coefficient finite and the section stable at these extremes.
	checkBoundaryParametric(0.0f, 6.0f, 6.0f, "parametric fc=0");
	checkBoundaryParametric(0.0f, 15.0f, 20.0f, "parametric fc=0 boost=+15 Q=20");
	checkBoundaryParametric(0.0f, -15.0f, 1.0f, "parametric fc=0 boost=-15");
	checkBoundaryParametric((float)rate / 2.0f, 6.0f, 6.0f, "parametric fc=fs/2");
	checkBoundaryParametric((float)rate / 2.0f, 15.0f, 0.36f,
	                        "parametric fc=fs/2 boost=+15 Q=0.36");
	checkBoundaryParametric((float)rate / 2.0f, -15.0f, 20.0f,
	                        "parametric fc=fs/2 boost=-15 Q=20");
	checkBoundaryParametric((float)rate / 2.0f, 15.0f, 1.0e6f,
	                        "parametric fc=fs/2 Q->max");
	checkBoundaryParametric(1000.0f, 15.0f, 1.0e-6f, "parametric Q->0 boost=+15");
	checkBoundaryParametric(1000.0f, -15.0f, 1.0e-6f, "parametric Q->0 boost=-15");
	checkBoundaryParametric(1000.0f, 15.0f, 20.0f, "parametric Q=20 boost=+15");
	checkBoundaryParametric(1000.0f, -15.0f, 20.0f, "parametric Q=20 boost=-15");
	checkBoundaryParametric(1000.0f, 0.001f, 6.0f, "parametric tiny boost");
	// A*A - F2 is dominated by rounding at a 1e-12 dB boost; the relative
	// threshold must take over instead of sqrt(negative) producing NaN.
	checkBoundaryParametric(0.5f, 1.0e-12f, 6.0f, "parametric boost->0 (A*A ~= F2)");

	// Shelf: freq -> 0 / fs/2, boost at +-15 dB. Same relative-threshold
	// and fmax(0, ...) pow() guard as the parametric path.
	checkBoundaryShelf(FILT_LO_SHELF, 0.0f, 15.0f, "low shelf fc=0 boost=+15");
	checkBoundaryShelf(FILT_LO_SHELF, 0.0f, -15.0f, "low shelf fc=0 boost=-15");
	checkBoundaryShelf(FILT_HI_SHELF, (float)rate / 2.0f, 15.0f,
	                   "high shelf fc=fs/2 boost=+15");
	checkBoundaryShelf(FILT_HI_SHELF, (float)rate / 2.0f, -15.0f,
	                   "high shelf fc=fs/2 boost=-15");
	checkBoundaryShelf(FILT_LO_SHELF, 0.5f, 15.0f, "low shelf fc->0 boost=+15");
	checkBoundaryShelf(FILT_HI_SHELF, 1000.0f, 6.0001f,
	                   "high shelf boost just past 6 dB");
	checkBoundaryShelf(FILT_LO_SHELF, 1000.0f, -1.0e-12f,
	                   "low shelf boost->0 (A*A ~= F2)");

	// filtBW2ANGLE: bandwidth 0, 0.5 and > 0.5 must all return a finite
	// normalized bandedge in [0, 0.5]; the clamp must pin out-of-range
	// inputs to the edges instead of driving asin/atan2 into invalid
	// arguments.
	for (double fc : {0.0, 1000.0, (double)rate / 2.0}) {
		const double a = std::tan((tau / 2.0) * (fc / rate - 0.25));
		for (double bw : {0.0, 0.5, 2.0}) {
			const double v = filtBW2ANGLE(a, bw);
			check(std::isfinite(v) && v >= 0.0 && v <= 0.5,
			      "filtBW2ANGLE returns finite bandedge", v);
		}
		check(filtBW2ANGLE(a, 2.0) == filtBW2ANGLE(a, 0.5),
		      "filtBW2ANGLE clamps bandwidth > 0.5", 0.0);
		check(filtBW2ANGLE(a, -1.0) == filtBW2ANGLE(a, 0.0),
		      "filtBW2ANGLE clamps bandwidth < 0", 0.0);
	}
}
} // namespace

// --- volume-leveling ceiling: soft, not hard, limiting ----------------------
// The leveling stage must not let a peak exceed its ceiling, but a hard clip
// at the ceiling folds energy into harmonics that were not in the input. A
// pure tone driven past the ceiling must therefore gain no measurable
// harmonic distortion: the stage is a safety limit, not an effect.
double harmonicRatio(const Samples &s, int hz, double fundamental, int harmonic)
{
	// Goertzel both bins; the ratio is insensitive to absolute level.
	auto goertzel = [&](double f) {
		const double coeff = 2.0 * std::cos(tau * f / rate);
		double s1 = 0, s2 = 0;
		for (float x : s) {
			const double s0 = (double)x + coeff * s1 - s2;
			s2 = s1;
			s1 = s0;
		}
		return std::sqrt(s1 * s1 + s2 * s2 - coeff * s1 * s2) * 2.0 / (double)s.size();
	};
	(void)fundamental;
	return goertzel(hz * harmonic) / std::max(goertzel(hz), 1e-12);
}

void levelingCeilingIsSoft()
{
	// Drive a tone well past the leveling ceiling so the limiter engages.
	SosLog log;
	PT_HANDLE *h = nullptr;
	if (sosNew(&h, &log, 2) != OKAY) throw std::runtime_error("sosNew failed");
	// Ask for a normalization target far above unity to force upward gain.
	if (sosSetVolumeLeveling(h, (realtype)1.0) != OKAY)
		throw std::runtime_error("sosSetVolumeLeveling failed");

	const int hz = 1000;
	Samples out(rate / 2);
	for (int i = 0; i < (int)out.size(); ++i)
		out[i] = 0.95f * (float)std::sin(tau * hz * i / rate);
	if (sosProcessBuffer(h, out.data(), out.data(), (int)out.size(), 1,
	                     (realtype)rate) != OKAY)
		throw std::runtime_error("sosProcessBuffer failed");
	sosFreeUp(&h);

	// Measure on the settled second half, after the gain has converged.
	Samples tail(out.begin() + out.size() / 2, out.end());
	double peakAfter = 0.0;
	for (float x : tail) peakAfter = std::max(peakAfter, (double)std::fabs(x));
	check(peakAfter <= 1.0001, "leveling keeps peaks inside the ceiling", peakAfter);

	const double third = harmonicRatio(tail, hz, 1.0, 3);
	const double fifth = harmonicRatio(tail, hz, 1.0, 5);
	// A hard clip at 0.95+ folds several percent into the 3rd harmonic; a
	// soft knee stays under one percent.
	check(third < 0.01, "leveling ceiling adds no third-harmonic distortion", third);
	check(fifth < 0.01, "leveling ceiling adds no fifth-harmonic distortion", fifth);
}

int main()
{
	char pattern[] = "/tmp/saucefx-dsp-signals-XXXXXX";
	if (!mkdtemp(pattern)) return 1;
	fs::path dir(pattern);
	if (setenv("FXSOUND_REG_FILE", (dir / "registry.txt").c_str(), 1)) return 1;
	try {
		dspMessages();
		startup(dir);
		regShimResetRtLockCount();
		malformedAudio();
		concurrentControls();
		boost();
		limiterRamp();
		ambience();
		history();
		disabledEq();
		flatEq();
		graphAndIdle();
		saveFlags(dir);
		presetCompatibility(dir);
		eqCenters();
		channelLayouts();
		spectrum();
		meterDelay();
		highRates();
		rateSwitchStability();
		shelfRecurrence();
		boundaryInputs();
		levelingCeilingIsSoft();
		check(regShimRtLockCount() == 0, "processing never locks the registry", regShimRtLockCount());
	} catch (const std::exception &error) {
		std::fprintf(stderr, "FAIL %s\n", error.what());
		++failures;
	}
	regShimFlushAndJoin();
	fs::remove_all(dir);
	if (!failures) std::puts("PASS DSP signal regressions");
	return failures ? 1 : 0;
}
