/*
 * Regression coverage for valsRead() hardening (issue #50).
 *
 * Writes a known-good minimal .fac plus truncated and out-of-range variants
 * into a temp directory and asserts every bad file fails with a NULL handle
 * (never uninitialised counts driving allocations/loops) while the good
 * files still parse to the expected values.
 */

#include "codedefs.h"
#include "vals.h"
#include "GraphicEq.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include <unistd.h>
#include <dirent.h>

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
	char tmpl[] = "/tmp/valsreadtestXXXXXX";
	char *dir_buf = mkdtemp(tmpl);
	if (dir_buf == NULL) {
		std::fprintf(stderr, "mkdtemp failed\n");
		return 2;
	}
	std::string dir(dir_buf);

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
	                           "33: Number of EQ Bands"));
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
	expectRejected(dir, "bandcf-junk.fac",
	               replaceOnce(good_v9, "   250: CF", "   : CF"));

	/* --- Valid files still parse with identical values. --- */
	PT_HANDLE *hdl = expectAccepted(dir, "good7.fac", good7);
	if (hdl != NULL) {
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

	hdl = expectAccepted(dir, "good9.fac", good_v9);
	if (hdl != NULL) {
		PT_HANDLE *eq = NULL;
		int eq_on = 0, nb = 0;
		check(valsGetGraphicEq(hdl, &eq, &eq_on) == OKAY && eq != NULL &&
		      eq_on == 1, "good9 graphic eq handle/flag");
		if (eq != NULL)
			check(GraphicEqGetNumBands(eq, &nb) == OKAY && nb == 2,
			      "good9 eq band count");
		valsFreeUp(&hdl);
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
	const char *names[] = {
		"trunc7.fac", "trunc9.fac", "empty.fac", "header-only.fac",
		"version-only.fac", "no-count.fac", "bad-count.fac",
		"version-big.fac", "version-neg.fac", "version-nan.fac",
		"version-junk.fac", "elements-high.fac", "elements-neg.fac",
		"ints-high.fac", "ints-neg.fac", "ints-junk.fac", "reals-high.fac",
		"strings-high.fac", "strings-neg.fac", "bands-high.fac",
		"bands-zero.fac", "bands-neg.fac", "bands-junk.fac",
		"eqflag-junk.fac", "bandcf-junk.fac", "good7.fac", "good9.fac",
		"good-double.fac"
	};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		std::remove((dir + "/" + names[i]).c_str());
	rmdir(dir.c_str());

	if (g_failures != 0) {
		std::fprintf(stderr, "FAIL %d check(s)\n", g_failures);
		return 1;
	}
	std::printf("PASS valsRead hardening: truncated and out-of-range .fac rejected, valid .fac unchanged\n");
	return 0;
}
