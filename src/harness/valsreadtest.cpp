/*
 * Regression coverage for valsRead() hardening (issue #50).
 *
 * Writes a known-good minimal .fac plus truncated and out-of-range variants
 * into a temp directory and asserts every bad file fails with a NULL handle
 * (never uninitialised counts driving allocations/loops) while the good
 * files still parse to the expected values.
 */

#include <DfxDsp.h>
#include "codedefs.h"
#include "vals.h"
#include "GraphicEq.h"
#include "sos.h"

#include <cstdio>
#include <clocale>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

namespace {

int g_failures = 0;

std::wstring widen(const std::string &s)
{
	std::wstring w(s.size(), L'\0');
	for (size_t i = 0; i < s.size(); i++)
		w[i] = (wchar_t)(unsigned char)s[i];
	return w;
}

void writeFile(const std::string &path, const std::string &bytes)
{
	FILE *f = std::fopen(path.c_str(), "wb");
	if (f == NULL) {
		std::fprintf(stderr, "cannot write %s\n", path.c_str());
		std::exit(2);
	}
	if (!bytes.empty())
		std::fwrite(bytes.data(), 1, bytes.size(), f);
	std::fclose(f);
}

std::string replaceOnce(std::string s, const std::string &from,
                        const std::string &to)
{
	size_t at = s.find(from);
	if (at != std::string::npos)
		s.replace(at, from.size(), to);
	return s;
}

std::string replaceAll(std::string s, const std::string &from,
                       const std::string &to)
{
	size_t at = 0;
	while ((at = s.find(from, at)) != std::string::npos) {
		s.replace(at, from.size(), to);
		at += to.size();
	}
	return s;
}

/* Expect valsRead() to reject the bytes: not OKAY and a NULL handle. */
void expectRejected(const std::string &dir, const char *name,
                    const std::string &bytes)
{
	std::string path = dir + "/" + std::string(name);
	writeFile(path, bytes);
	std::wstring wpath = widen(path);
	PT_HANDLE *hdl = (PT_HANDLE *)0x1; /* must be overwritten with NULL */
	int rc = valsRead(&wpath[0], IS_FALSE, NULL, &hdl);
	if (rc == OKAY || hdl != NULL) {
		std::fprintf(stderr, "FAIL %s: accepted (rc=%d handle=%p)\n",
		             name, rc, (void *)hdl);
		g_failures++;
		if (hdl != NULL)
			valsFreeUp(&hdl);
	}
}

PT_HANDLE *expectAccepted(const std::string &dir, const char *name,
                          const std::string &bytes)
{
	std::string path = dir + "/" + std::string(name);
	writeFile(path, bytes);
	std::wstring wpath = widen(path);
	PT_HANDLE *hdl = NULL;
	int rc = valsRead(&wpath[0], IS_FALSE, NULL, &hdl);
	if (rc != OKAY || hdl == NULL) {
		std::fprintf(stderr, "FAIL %s: rejected valid file (rc=%d)\n",
		             name, rc);
		g_failures++;
		return NULL;
	}
	return hdl;
}

void check(bool ok, const char *what)
{
	if (!ok) {
		std::fprintf(stderr, "FAIL %s\n", what);
		g_failures++;
	}
}

const char *kHeader7 =
	"CLASS1 : Effect Type\n"
	"7: Version\n"
	"Unit Test\n"
	"0: Double Params Flag\n";

const char *kMain1 =
	"1: Total number of elements\n"
	"1: Main 0\n1: Main 1\n2: Main 2\n3: Main 3\n4: Main 4\n5: Main 5\n"
	"0: Element Number\n"
	"  1: Param 0\n  2: Param 1\n  3: Param 2\n  4: Param 3\n"
	"  5: Param 4\n  6: Param 5\n  7: Param 6\n";

const char *kAppCounts =
	"2: Number of Application Dependent Integers\n"
	"1: Number of Application Dependent Reals\n"
	"1: Number of Application Dependent Strings\n";

const char *kAppBody =
	"11: Integer[0]\n22: Integer[1]\n"
	"0.5: Real[0]\n"
	"String[0]:\nhello\n";

const char *kEqBody =
	"2: Number of EQ Bands\n"
	"1: On/Off Flag\n"
	"Band 1\n   250: CF\n   2: Boost/Cut\n"
	"Band 2\n   4000: CF\n   -1: Boost/Cut\n";

const char *kDoubleMain1 =
	"1: Total number of elements\n"
	"1: Main 0\n10: Main_2 0\n"
	"1: Main 1\n11: Main_2 1\n"
	"2: Main 2\n12: Main_2 2\n"
	"3: Main 3\n13: Main_2 3\n"
	"4: Main 4\n14: Main_2 4\n"
	"5: Main 5\n15: Main_2 5\n"
	"0: Element Number\n"
	"  1: Param 0\n101: Param_2 0\n"
	"  2: Param 1\n102: Param_2 1\n"
	"  3: Param 2\n103: Param_2 2\n"
	"  4: Param 3\n104: Param_2 3\n"
	"  5: Param 4\n105: Param_2 4\n"
	"  6: Param 5\n106: Param_2 5\n"
	"  7: Param 6\n107: Param_2 6\n";

const char *kDoubleHeader7 =
	"CLASS1 : Effect Type\n"
	"7: Version\n"
	"Unit Test\n"
	"1: Double Params Flag\n";

const char *kV9Header =
	"CLASS1 : Effect Type\n"
	"9: Version\n"
	"Unit Test\n"
	"0: Double Params Flag\n";

} /* namespace */

int main(int argc, char **argv)
{
	// The file format is UTF-8 even in a process using the C locale.
	std::setlocale(LC_CTYPE, "C");
	char tmpl[] = "/tmp/valsreadtestXXXXXX";
	char *dir_buf = mkdtemp(tmpl);
	if (dir_buf == NULL) {
		std::fprintf(stderr, "mkdtemp failed\n");
		return 2;
	}
	std::string dir(dir_buf);
	setenv("FXSOUND_REG_FILE", (dir + "/registry.txt").c_str(), 1);

	const std::string header7(kHeader7), main1(kMain1),
		app_counts(kAppCounts), app_body(kAppBody), eq_body(kEqBody),
		double_header7(kDoubleHeader7), double_main1(kDoubleMain1),
		v9_header(kV9Header);

	const std::string good7 = header7 + main1 + app_counts + app_body;
	const std::string good_v9 = v9_header + main1 + app_counts + app_body + eq_body;
	const std::string good_double =
		double_header7 + double_main1 + app_counts + app_body;

	/* --- Truncated files: every whole-line prefix must be rejected. --- */
	for (size_t pos = good7.find('\n'); pos != std::string::npos;
	     pos = good7.find('\n', pos + 1)) {
		if (pos + 1 < good7.size())
			expectRejected(dir, "trunc7.fac", good7.substr(0, pos + 1));
	}
	for (size_t pos = good_v9.find('\n'); pos != std::string::npos;
	     pos = good_v9.find('\n', pos + 1)) {
		if (pos + 1 < good_v9.size())
			expectRejected(dir, "trunc9.fac", good_v9.substr(0, pos + 1));
	}

	/* --- Empty / header-only / non-numeric fields. --- */
	expectRejected(dir, "empty.fac", "");
	expectRejected(dir, "wrong-header.fac",
	               replaceOnce(good7, "CLASS1 : Effect Type", "CLASS2 : Effect Type"));
	expectRejected(dir, "embedded-nul.fac",
	               replaceOnce(good7, "Unit Test", std::string("Bad\0name", 8)));
	expectRejected(dir, "invalid-utf8.fac", replaceOnce(good7, "Unit Test", "bad\xff"));
	expectRejected(dir, "long-line.fac",
	               replaceOnce(good7, "Unit Test", std::string(512, 'a')));
	expectRejected(dir, "extra-fields.fac", good_v9 + "Band 3\n");
	expectRejected(dir, "bad-double-flag.fac",
	               replaceOnce(good_double, "1: Double Params Flag", "2: Double Params Flag"));
	expectRejected(dir, "bad-main2.fac",
	               replaceOnce(good_double, "10: Main_2 0", "128: Main_2 0"));
	expectRejected(dir, "bad-string-index.fac",
	               replaceOnce(good7, "String[0]:", "String[2]:"));
	expectRejected(dir, "header-only.fac", "CLASS1 : Effect Type\n");
	expectRejected(dir, "version-only.fac",
	               "CLASS1 : Effect Type\n9: Version\n");
	expectRejected(dir, "no-count.fac",
	               replaceOnce(good7, "1: Total number of elements",
	                           "abc: Total number of elements"));
	expectRejected(dir, "bad-count.fac",
	               replaceOnce(good7, "1: Total number of elements",
	                           "1x: Total number of elements"));

	/* --- Version sanity. --- */
	expectRejected(dir, "version-big.fac",
	               replaceOnce(good7, "7: Version", "1000: Version"));
	expectRejected(dir, "version-neg.fac",
	               replaceOnce(good7, "7: Version", "-2: Version"));
	expectRejected(dir, "version-nan.fac",
	               replaceOnce(good7, "7: Version", "nan: Version"));
	expectRejected(dir, "version-junk.fac",
	               replaceOnce(good7, "7: Version", "seven: Version"));
	expectRejected(dir, "version-inf.fac",
	               replaceOnce(good7, "7: Version", "inf: Version"));
	expectRejected(dir, "version-overflow.fac",
	               replaceOnce(good7, "7: Version", "1e999: Version"));

	/* --- Element count out of range (element_params has 8 slots). --- */
	expectRejected(dir, "elements-high.fac",
	               replaceOnce(good7, "1: Total number of elements",
	                           "9: Total number of elements"));
	expectRejected(dir, "elements-neg.fac",
	               replaceOnce(good7, "1: Total number of elements",
	                           "-1: Total number of elements"));

	/* --- App-dependent counts out of range / malformed. --- */
	expectRejected(dir, "ints-high.fac",
	               replaceOnce(good7, "2: Number of Application Dependent Integers",
	                           "100000: Number of Application Dependent Integers"));
	expectRejected(dir, "ints-neg.fac",
	               replaceOnce(good7, "2: Number of Application Dependent Integers",
	                           "-2: Number of Application Dependent Integers"));
	expectRejected(dir, "ints-junk.fac",
	               replaceOnce(good7, "2: Number of Application Dependent Integers",
	                           "two: Number of Application Dependent Integers"));
	expectRejected(dir, "reals-high.fac",
	               replaceOnce(good7, "1: Number of Application Dependent Reals",
	                           "99999: Number of Application Dependent Reals"));
	expectRejected(dir, "strings-high.fac",
	               replaceOnce(good7, "1: Number of Application Dependent Strings",
	                           "5000: Number of Application Dependent Strings"));
	expectRejected(dir, "strings-neg.fac",
	               replaceOnce(good7, "1: Number of Application Dependent Strings",
	                           "-1: Number of Application Dependent Strings"));

	/* --- EQ band count / flag sanity (v9). --- */
	expectRejected(dir, "bands-high.fac",
	               replaceOnce(good_v9, "2: Number of EQ Bands",
	                           std::to_string(SOS_MAX_NUM_SOS_SECTIONS + 1) +
	                               ": Number of EQ Bands"));
	expectRejected(dir, "bands-zero.fac",
	               replaceOnce(good_v9, "2: Number of EQ Bands",
	                           "0: Number of EQ Bands"));
	expectRejected(dir, "bands-neg.fac",
	               replaceOnce(good_v9, "2: Number of EQ Bands",
	                           "-1: Number of EQ Bands"));
	expectRejected(dir, "bands-junk.fac",
	               replaceOnce(good_v9, "2: Number of EQ Bands",
	                           "eq: Number of EQ Bands"));
	expectRejected(dir, "eqflag-junk.fac",
	               replaceOnce(good_v9, "1: On/Off Flag",
	                           "on: On/Off Flag"));
	expectRejected(dir, "missing-flag.fac",
	               replaceOnce(good_v9, "1: On/Off Flag\n", ""));
	expectRejected(dir, "eqflag-out-of-range.fac",
	               replaceOnce(good_v9, "1: On/Off Flag", "2: On/Off Flag"));
	expectRejected(dir, "wrong-flag.fac",
	               replaceOnce(good_v9, "1: On/Off Flag", "1: Something Else"));
	expectRejected(dir, "midi-overflow.fac",
	               replaceOnce(good_v9, "3: Main 3", "128: Main 3"));
	expectRejected(dir, "midi-underflow.fac",
	               replaceOnce(good_v9, "3: Main 3", "-1: Main 3"));
	expectRejected(dir, "shifted-bands.fac",
	               replaceOnce(good_v9, "Band 2", "Band 1"));
	expectRejected(dir, "wrong-label.fac",
	               replaceOnce(good_v9, "250: CF", "250: Boost/Cut"));
	expectRejected(dir, "bad-gain.fac",
	               replaceOnce(good_v9, "2: Boost/Cut", "21: Boost/Cut"));
	expectRejected(dir, "bad-frequency.fac",
	               replaceOnce(good_v9, "250: CF", "25000: CF"));
	expectRejected(dir, "bandcf-junk.fac",
	               replaceOnce(good_v9, "   250: CF", "   : CF"));

	/* --- Non-finite / overflowing reals on every real line. --- */
	expectRejected(dir, "app-real-nan.fac",
	               replaceOnce(good7, "0.5: Real[0]", "nan: Real[0]"));
	expectRejected(dir, "app-real-inf.fac",
	               replaceOnce(good7, "0.5: Real[0]", "inf: Real[0]"));
	expectRejected(dir, "app-real-neginf.fac",
	               replaceOnce(good7, "0.5: Real[0]", "-inf: Real[0]"));
	expectRejected(dir, "app-real-infinity.fac",
	               replaceOnce(good7, "0.5: Real[0]", "infinity: Real[0]"));
	expectRejected(dir, "app-real-overflow.fac",
	               replaceOnce(good7, "0.5: Real[0]", "1e999: Real[0]"));
	expectRejected(dir, "cf-nan.fac",
	               replaceOnce(good_v9, "   250: CF", "   nan: CF"));
	expectRejected(dir, "cf-inf.fac",
	               replaceOnce(good_v9, "   250: CF", "   inf: CF"));
	expectRejected(dir, "cf-overflow.fac",
	               replaceOnce(good_v9, "   250: CF", "   1e999: CF"));
	expectRejected(dir, "boost-nan.fac",
	               replaceOnce(good_v9, "   2: Boost/Cut",
	                           "   nan: Boost/Cut"));
	expectRejected(dir, "boost-neginf.fac",
	               replaceOnce(good_v9, "   2: Boost/Cut",
	                           "   -inf: Boost/Cut"));
	expectRejected(dir, "boost-overflow.fac",
	               replaceOnce(good_v9, "   2: Boost/Cut",
	                           "   1e999: Boost/Cut"));

	/* --- Integer overflow must reject, never wrap. --- */
	expectRejected(dir, "main-int-overflow.fac",
	               replaceOnce(good7, "1: Main 0",
	                           "2147483648: Main 0"));
	expectRejected(dir, "main-int-underflow.fac",
	               replaceOnce(good7, "1: Main 0",
	                           "-2147483649: Main 0"));
	expectRejected(dir, "app-int-overflow.fac",
	               replaceOnce(good7, "11: Integer[0]",
	                           "2147483648: Integer[0]"));
	expectRejected(dir, "count-overflow.fac",
	               replaceOnce(good7,
	                           "2: Number of Application Dependent Integers",
	                           "4294967296: Number of Application Dependent Integers"));

	/* --- Mid-line truncation (value cut before its ':' separator). --- */
	expectRejected(dir, "mid-main-trunc.fac",
	               replaceOnce(good7, "1: Main 0\n", "1\n"));
	expectRejected(dir, "mid-int-trunc.fac",
	               replaceOnce(good7, "11: Integer[0]\n", "11\n"));
	expectRejected(dir, "mid-real-trunc.fac",
	               replaceOnce(good7, "0.5: Real[0]\n", "0.5\n"));
	expectRejected(dir, "mid-band-trunc.fac",
	               replaceOnce(good_v9, "2: Number of EQ Bands\n", "2\n"));

	/* --- Legal-but-unusual forms must stay accepted. --- */
	{
		/* CRLF: the writer emits LF, but Windows-authored presets use
		 * CRLF. Numeric parsing stops at the ':', so CRLF is accepted
		 * and the name must not retain a carriage return. */
		std::string crlf7 = replaceAll(good7, "\n", "\r\n");
		std::string crlf9 = replaceAll(good_v9, "\n", "\r\n");
		PT_HANDLE *ch = expectAccepted(dir, "crlf7.fac", crlf7);
		if (ch != NULL) {
			int main0 = -1;
			wchar_t *name = nullptr;
			check(valsGetComment(ch, &name) == OKAY && name &&
			      std::wcscmp(name, L"Unit Test") == 0, "clean CRLF name");
			check(valsGetMainParamValue(ch, 0, &main0) == OKAY &&
			      main0 == 1, "crlf7 main param 0");
			valsFreeUp(&ch);
		}
		ch = expectAccepted(dir, "crlf9.fac", crlf9);
		if (ch != NULL) {
			PT_HANDLE *eq = NULL;
			int eq_on = 0;
			check(valsGetGraphicEq(ch, &eq, &eq_on) == OKAY &&
			      eq != NULL && eq_on == 1,
			      "crlf9 graphic eq handle/flag");
			valsFreeUp(&ch);
		}
	}

	/* Exponent notation and a leading '+' on reals (writer uses %g). */
	PT_HANDLE *eh = expectAccepted(
		dir, "real-exp.fac",
		replaceOnce(good7, "0.5: Real[0]", "5e-01: Real[0]"));
	if (eh != NULL) {
		realtype rv = 0;
		check(valsGetAppDependentReal(eh, 0, &rv) == OKAY &&
		      rv == 0.5f, "real-exp value");
		valsFreeUp(&eh);
	}
	eh = expectAccepted(
		dir, "real-exp-upper.fac",
		replaceOnce(good7, "0.5: Real[0]", "5E-01: Real[0]"));
	if (eh != NULL) {
		realtype rv = 0;
		check(valsGetAppDependentReal(eh, 0, &rv) == OKAY &&
		      rv == 0.5f, "real-exp-upper value");
		valsFreeUp(&eh);
	}
	eh = expectAccepted(
		dir, "real-plus.fac",
		replaceOnce(good7, "0.5: Real[0]", "+0.5: Real[0]"));
	if (eh != NULL) {
		realtype rv = 0;
		check(valsGetAppDependentReal(eh, 0, &rv) == OKAY &&
		      rv == 0.5f, "real-plus value");
		valsFreeUp(&eh);
	}
	eh = expectAccepted(
		dir, "version-exp.fac",
		replaceOnce(good7, "7: Version", "7.0e+00: Version"));
	if (eh != NULL) {
		check(true, "version-exp accepted");
		valsFreeUp(&eh);
	}
	eh = expectAccepted(
		dir, "cf-exp.fac",
		replaceOnce(good_v9, "   250: CF", "   2.5e+02: CF"));
	if (eh != NULL) {
		check(true, "cf-exp accepted");
		valsFreeUp(&eh);
	}

	/* --- Valid files still parse with identical values. --- */
	PT_HANDLE *hdl = expectAccepted(dir, "good7.fac", good7);
	if (hdl != NULL) {
		int proper = 0;
		check(valsCheckFileType(widen(dir + "/good7.fac").data(), &proper, nullptr) == OKAY &&
		      proper, "valid header check");
		int total = -1, main0 = -1, iv = -1;
		realtype rv = 0;
		wchar_t *comment = NULL;
		check(valsGetTotalNumElements(hdl, &total) == OKAY && total == 1,
		      "good7 total elements");
		check(valsGetMainParamValue(hdl, 0, &main0) == OKAY && main0 == 1,
		      "good7 main param 0");
		check(valsGetComment(hdl, &comment) == OKAY && comment != NULL &&
		      std::wcscmp(comment, L"Unit Test") == 0, "good7 comment");
		check(valsGetAppDependentInt(hdl, 1, &iv) == OKAY && iv == 22,
		      "good7 app int 1");
		check(valsGetAppDependentReal(hdl, 0, &rv) == OKAY && rv == 0.5f,
		      "good7 app real 0");
		valsFreeUp(&hdl);
	}
	{
		const auto fifo = dir + "/pipe.fac";
		check(mkfifo(fifo.c_str(), 0600) == 0, "create preset FIFO");
		alarm(3);
		check(valsRead(widen(fifo).data(), 0, nullptr, &hdl) != OKAY && !hdl,
		      "a preset FIFO must fail without waiting for a writer");
		int proper = 1;
		check(valsCheckFileType(widen(fifo).data(), &proper, nullptr) == OKAY && !proper,
		      "reject a FIFO during header checks");
		alarm(0);
	}

	hdl = expectAccepted(dir, "good9.fac", good_v9);
	if (hdl != NULL) {
		PT_HANDLE *eq = NULL;
		int eq_on = 0, nb = 0;
		check(valsGetGraphicEq(hdl, &eq, &eq_on) == OKAY && eq != NULL &&
		      eq_on == 1, "good9 graphic eq handle/flag");
		if (eq != NULL)
			check(GraphicEqGetNumBands(eq, &nb) == OKAY && nb == 2,
			      "good9 eq band count");
		std::filesystem::create_symlink("/dev/full", dir + "/full.fac");
		wchar_t full[] = L"full.fac";
		check(valsSave(hdl, widen(dir).data(), full) != OKAY,
		      "buffered write/close failure must reach caller");
		valsFreeUp(&hdl);
	}

	/* A late bad parameter used to replace the first effect even though the
	 * overall preset failed. No knob or EQ gain may change on rejection. */
	{
		DfxDsp dsp;
		dsp.setEffectValue(DfxDsp::Fidelity, 8.0f);
		dsp.setEqBandBoostCut(3, 3.0f);
		const float effect = dsp.getEffectValue(DfxDsp::Fidelity);
		const float gain = dsp.getEqBandBoostCut(3);
		const std::string settings = v9_header + main1 +
			"7: Number of Application Dependent Integers\n"
			"0: Number of Application Dependent Reals\n"
			"0: Number of Application Dependent Strings\n"
			"1: Integer[0]\n1: Integer[1]\n1: Integer[2]\n1: Integer[3]\n"
			"1: Integer[4]\n0: Integer[5]\n2: Integer[6]\n" + eq_body;
		const auto path = dir + "/candidate.fac";
		for (const auto &bad : {replaceOnce(settings, "3: Main 3", "128: Main 3"),
		                        replaceOnce(settings, "0: Integer[5]", "2: Integer[5]"), good_v9}) {
			writeFile(path, bad);
			auto *snapshot = dsp.prefetchPreset(widen(path));
			check(snapshot == nullptr, "invalid controls must not be queued for RT apply");
			dsp.freePresetSnapshot(snapshot);
			check(dsp.loadPreset(widen(path)) != OKAY, "invalid controls accepted by DSP");
			check(dsp.getEffectValue(DfxDsp::Fidelity) == effect &&
			      dsp.getEqBandBoostCut(3) == gain, "rejected preset changed live state");
		}
		writeFile(path, settings);
		check(dsp.exportPreset(widen(path), L"Copy", widen(dir)) == OKAY &&
		      dsp.getEffectValue(DfxDsp::Fidelity) == effect &&
		      dsp.getEqBandBoostCut(3) == gain, "export changed live state");
		writeFile(path, replaceOnce(settings, "1: Integer[0]", "0: Integer[0]"));
		auto *disabled = dsp.prefetchPreset(widen(path));
		check(disabled != nullptr && dsp.applyPreset(disabled) == OKAY &&
		      dsp.getEffectValue(DfxDsp::Fidelity) == 0.0f,
		      "a disabled stored effect must stay off on apply");
		dsp.freePresetSnapshot(disabled);
		const std::wstring name = std::wstring(70, L'音') + L" 🎧 (2)";
		const auto wide = widen(dir);
		check(dsp.savePreset(name, wide) == OKAY, "save long Unicode name");
		const auto saved = wide + L"/" + name + L".fac";
		check(dsp.getPresetInfo(saved).name == name && dsp.loadPreset(saved) == OKAY,
		      "Unicode preset with suffix must round-trip");
	}

	hdl = expectAccepted(dir, "good-double.fac", good_double);
	if (hdl != NULL) {
		int main1 = -1;
		int double_set = 0;
		check(valsGetDoubleSetType(hdl, &double_set) == OKAY &&
		      double_set == 1, "good-double double-params flag");
		check(valsGetMainParamValue(hdl, 1, &main1) == OKAY && main1 == 1,
		      "good-double main param 1 (set 1)");
		check(valsSetParamSet(hdl, VALS_PARAM_SET_2) == OKAY,
		      "good-double select set 2");
		main1 = -1;
		check(valsGetMainParamValue(hdl, 1, &main1) == OKAY && main1 == 11,
		      "good-double main param 1 (set 2)");
		valsFreeUp(&hdl);
	}

	/*
	 * Every shipped factory preset must still load: the hardening gates
	 * must never reject a real file. Default path is relative to `make -C
	 * src test-vals-read`; argv[1] overrides it.
	 */
	const char *presets_dir =
		(argc > 1) ? argv[1] : "../presets/Factsoft";
	DIR *pd = opendir(presets_dir);
	if (pd == NULL) {
		std::fprintf(stderr, "FAIL cannot open presets dir %s\n",
		             presets_dir);
		g_failures++;
	} else {
		int preset_count = 0;
		struct dirent *entry;
		while ((entry = readdir(pd)) != NULL) {
			size_t len = std::strlen(entry->d_name);
			if (len < 5 || std::strcmp(entry->d_name + len - 4, ".fac") != 0)
				continue;
			std::string path = std::string(presets_dir) + "/" + entry->d_name;
			std::wstring wpath = widen(path);
			PT_HANDLE *phdl = NULL;
			int rc = valsRead(&wpath[0], IS_FALSE, NULL, &phdl);
			if (rc != OKAY || phdl == NULL) {
				std::fprintf(stderr, "FAIL shipped preset %s: rejected (rc=%d)\n",
				             path.c_str(), rc);
				g_failures++;
				if (phdl != NULL)
					valsFreeUp(&phdl);
			} else {
				valsFreeUp(&phdl);
				preset_count++;
			}
		}
		closedir(pd);
		if (preset_count == 0) {
			std::fprintf(stderr, "FAIL no shipped presets loaded from %s\n",
			             presets_dir);
			g_failures++;
		} else {
			std::printf("Loaded %d shipped preset(s) from %s\n",
			            preset_count, presets_dir);
		}
	}

	/* Clean up the temp files. */
	std::filesystem::remove_all(dir);

	if (g_failures != 0) {
		std::fprintf(stderr, "FAIL %d check(s)\n", g_failures);
		return 1;
	}
	std::printf("PASS valsRead hardening: truncated and out-of-range .fac rejected, valid .fac unchanged\n");
	return 0;
}
