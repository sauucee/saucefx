/*
FxSound
Copyright (C) 2025  FxSound LLC

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU Affero General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU Affero General Public License for more details.

You should have received a copy of the GNU Affero General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/
#include "codedefs.h"

/* Standard includes */
#include <dos.h>
#include <conio.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include <memory>
#ifndef _WIN32
#include <fcntl.h>
#include <locale.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "slout.h"
#include "File.h"
#include "mry.h"
#include "vals.h"
#include "midi.h"
#include "dfxpDefs.h"
#include "pt_defs.h"
#include "U_vals.h"
#include "GraphicEq.h"
#include "sos.h"

/*
 * Sanity bounds for the counts read from a .fac file. The format has no
 * explicit limit for the application-dependent arrays (they are allocated
 * from the parsed counts), so cap them far above any real preset while a
 * malformed file can no longer drive a wild calloc()/loop. Valid files are
 * untouched: the writer only ever emits values within these bounds.
 */
#define VALS_MAX_NUM_APP_DEPEND_COUNTS 1024
#define VALS_MAX_FILE_VERSION          100.0

namespace {

/* The file uses UTF-8 and a decimal point regardless of the desktop locale.
 * Only switch the calling thread, never the audio thread or the process. */
#ifndef _WIN32
struct PresetLocale {
	locale_t locale = newlocale(LC_CTYPE_MASK | LC_NUMERIC_MASK, "C.UTF-8", nullptr);
	locale_t previous = locale ? uselocale(locale) : nullptr;
	~PresetLocale()
	{
		if (previous)
			uselocale(previous);
		if (locale)
			freelocale(locale);
	}
};
#endif

static FILE *openPreset(wchar_t *path, bool writing, CSlout *slout)
{
#ifdef _WIN32
	return fileOpen_Wide(path, writing ? L"w" : L"r", slout);
#else
	/* Reject truncated paths, FIFOs and oversized input before parsing. Check
	 * the actual descriptor so replacing the path cannot race the check. */
	char file_path[PATH_MAX];
	if (wcstombs(nullptr, path, 0) >= sizeof(file_path) ||
	    wcstombs(file_path, path, sizeof(file_path)) >= sizeof(file_path))
		return nullptr;
	const int flags = writing ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY;
	const int fd = open(file_path, flags | O_CLOEXEC | O_NONBLOCK, 0666);
	if (fd < 0)
		return nullptr;
	struct stat info;
	if (!writing && (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size > 1024 * 1024))
	{
		close(fd);
		return nullptr;
	}
	FILE *stream = fdopen(fd, writing ? "w" : "r");
	if (!stream)
		close(fd);
	return stream;
#endif
}

/* A line is a complete field. Never accept a truncated prefix as the field,
 * or let a long name spill into the next control. Support both LF and CRLF. */
class PresetReader {
	FILE *stream;
	char line[PT_MAX_GENERIC_STRLEN];

	bool readLine()
	{
		size_t length = 0;
		for (;;)
		{
			int c = fgetc(stream);
			if (c == EOF && (length == 0 || ferror(stream)))
				return false;
			if (c == '\r')
			{
				if (fgetc(stream) != '\n')
					return false;
				break;
			}
			if (c == '\n' || c == EOF)
				break;
			if (c == 0 || length >= sizeof(line) - 1)
				return false;
			line[length++] = static_cast<char>(c);
		}
		line[length] = '\0';
		return true;
	}

	static const char *skipSpace(const char *p)
	{
		while (isspace(static_cast<unsigned char>(*p)))
			++p;
		return p;
	}

	static bool matches(const char *text, const char *label, int index)
	{
		char expected[64];
		if (index >= 0)
		{
			snprintf(expected, sizeof(expected), label, index);
			label = expected;
		}
		text = skipSpace(text);
		const size_t length = strlen(label);
		return strncmp(text, label, length) == 0 && *skipSpace(text + length) == '\0';
	}

	bool field(const char *end, const char *label, int index) const
	{
		if (end == line)
			return false;
		end = skipSpace(end);
		return *end == ':' && matches(end + 1, label, index);
	}

public:
	explicit PresetReader(FILE *input) : stream(input) {}

	bool header(const char *label, int index = -1)
	{
		return readLine() && matches(line, label, index);
	}

	bool integer(int &value, const char *label, int index = -1)
	{
		if (!readLine())
			return false;
		char *end;
		errno = 0;
		const long parsed = strtol(line, &end, 10);
		if (errno == ERANGE || parsed < INT_MIN || parsed > INT_MAX || !field(end, label, index))
			return false;
		value = static_cast<int>(parsed);
		return true;
	}

	bool midi(int &value, const char *label, int index)
	{
		return integer(value, label, index) && value >= MIDI_MIN_VALUE && value <= MIDI_MAX_VALUE;
	}

	bool flag(int &value, const char *label)
	{
		return integer(value, label) && (value == IS_FALSE || value == IS_TRUE);
	}

	bool real(realtype &value, const char *label, int index = -1)
	{
		if (!readLine())
			return false;
		char *end;
		value = strtof(line, &end);
		return isfinite(value) && field(end, label, index);
	}

	bool text(wchar_t (&value)[PT_MAX_GENERIC_STRLEN])
	{
		return readLine() && mbstowcs(value, line, PT_MAX_GENERIC_STRLEN) < PT_MAX_GENERIC_STRLEN;
	}

	bool finished()
	{
		int c;
		while ((c = fgetc(stream)) != EOF)
		{
			if (ungetc(c, stream) == EOF || !readLine() || *skipSpace(line))
				return false;
		}
		return !ferror(stream);
	}
};

} // namespace

/*
 * FUNCTION: valsSave()
 * DESCRIPTION:
 *   Save the handle to the passed file in the passed fullpath directory.
 */
int PT_DECLSPEC valsSave(PT_HANDLE *hp_vals, wchar_t *wcp_dir_path, wchar_t *wcp_filename)
{
	FILE *stream;
	struct valsHdlType *cast_handle;
	int param_index;
	int element_index;
	int index;
	wchar_t fullpath_str[PT_MAX_PATH_STRLEN];
	int i_num_bands;
	realtype r_center_freq;
	realtype r_boost_cut;
	int i_band_num;

	cast_handle = (struct valsHdlType *)(hp_vals);

	if (cast_handle == NULL)
		return(NOT_OKAY);

	if (!wcp_dir_path || !wcp_filename ||
	    wcslen(wcp_dir_path) + wcslen(wcp_filename) + 2 > PT_MAX_PATH_STRLEN)
		return(NOT_OKAY);

	/* Construct the fullpath. The Windows build separates with a
	 * backslash; on POSIX that is a literal filename character, so
	 * use the native separator there. */
#ifdef _WIN32
	swprintf(fullpath_str, L"%ls\\%ls", wcp_dir_path, wcp_filename);
#else
	PresetLocale locale;
	swprintf(fullpath_str, L"%ls/%ls", wcp_dir_path, wcp_filename);
#endif

	/* Open the file for writing */
	stream = openPreset(fullpath_str, true, cast_handle->slout_hdl);
	if (stream == NULL)
		return(NOT_OKAY);

	std::unique_ptr<FILE, int (*)(FILE *)> owner(stream, fclose);
	bool failed = false;
	auto writeLine = [&](const wchar_t *format, auto... args) {
		if (!failed && fwprintf(stream, format, args...) < 0)
			failed = true;
	};

	writeLine(L"CLASS1 : Effect Type\n");

	writeLine(L"%g: Version\n", cast_handle->file_version);

	/* Write the comment (preset name) with the same wide orientation
	 * as the rest of the file. Mixing fwprintf() and fprintf() on one
	 * stream is undefined (glibc drops the narrow write), which used
	 * to silently omit the preset name on Linux. */
	if (cast_handle->wcp_comment == NULL)
		writeLine(L"\n");
	else
		writeLine(L"%ls\n", cast_handle->wcp_comment);

    /* Write the double params flags. (Old presets don't have it) */
    if (cast_handle->file_version > 1.0)
    {
       writeLine(L"%d: Double Params Flag\n", cast_handle->double_params);
    }

	writeLine(L"%d: Total number of elements\n", cast_handle->total_num_elements);

	/* Write the main params */
	for (param_index = 0; param_index < VALS_NUM_MAIN_PARAMS; param_index++)
	{
	   writeLine(L"%d: Main %d\n", cast_handle->main_params[param_index],
	                                    param_index);
	   if (cast_handle->double_params)
	   {
	      writeLine(L"%d: Main_2 %d\n", cast_handle->main_params_2[param_index],
	                                       param_index);
	   }
	}

	/* Write the element params */
	for (element_index = 0; element_index < cast_handle->total_num_elements;
	     element_index++)
	{
	    writeLine(L"%d: Element Number\n", element_index);

		for (param_index = 0; param_index < VALS_NUM_ELEMENT_PARAMS; param_index++)
	    {
	       writeLine(L"   %d: Param %d\n",
	               cast_handle->element_params[element_index][param_index], param_index);

           if (cast_handle->double_params)
           {
              writeLine(L"   %d: Param_2 %d\n",
	                  cast_handle->element_params_2[element_index][param_index],
	                  param_index);
           }
	    }
	}

	/* Write the application dependent info */
	writeLine(L"%d: Number of Application Dependent Integers\n",
	        cast_handle->app_depend.num_ints);
	writeLine(L"%d: Number of Application Dependent Reals\n",
	        cast_handle->app_depend.num_reals);
	writeLine(L"%d: Number of Application Dependent Strings\n",
	        cast_handle->app_depend.num_strings);

    for (index = 0; index < cast_handle->app_depend.num_ints; index++)
    {
		 writeLine(L"%d: Integer[%d]\n",
               cast_handle->app_depend.int_vals[index], index);
    }

    for (index = 0; index < cast_handle->app_depend.num_reals; index++)
    {
       writeLine(L"%g: Real[%d]\n",
               cast_handle->app_depend.real_vals[index], index);
    }

    for (index = 0; index < cast_handle->app_depend.num_strings; index++)
    {
       writeLine(L"String[%d]:\n", index);
       if (cast_handle->app_depend.wcpp_strings[index] == NULL)
          writeLine(L"\n");
       else
          writeLine(L"%ls\n", cast_handle->app_depend.wcpp_strings[index]);
    }

	/* Write the Graphic EQ settings */
	if (cast_handle->hp_graphicEq != NULL)
	{
		if (GraphicEqGetNumBands(cast_handle->hp_graphicEq, &i_num_bands) != OKAY)
			return(NOT_OKAY);

		writeLine(L"%d: Number of EQ Bands\n", i_num_bands);

		writeLine(L"%d: On/Off Flag\n", cast_handle->i_eq_on);

		for (i_band_num = 1; i_band_num <= i_num_bands; i_band_num++)
		{
			if (GraphicEqGetBandCenterFrequency(cast_handle->hp_graphicEq, i_band_num, &r_center_freq) != OKAY)
				return(NOT_OKAY);
			if (GraphicEqGetBandBoostCut(cast_handle->hp_graphicEq, i_band_num, &r_boost_cut) != OKAY)
				return(NOT_OKAY);

			writeLine(L"Band %d\n", i_band_num);
			// Nine significant digits round-trip a float. The default six can
			// collapse distinct imported centres and lose a band's gain on restore.
			writeLine(L"   %.9g: CF\n", r_center_freq);
			writeLine(L"   %.9g: Boost/Cut\n", r_boost_cut);
		}
	}

	/* Buffered writes can succeed until the last flush or close. */
	if (fflush(stream) != 0 || ferror(stream))
		failed = true;
	if (fclose(owner.release()) != 0 || failed)
		return(NOT_OKAY);
	return(OKAY);
}

/*
 * FUNCTION: valsCalcDateStrings()
 * DESCRIPTION:
 *   Fills in the first passed sting with an 11 character unique filename
 *   based on the current date and time.  The format is as follows:
 *
 *   DDMMYYSS.SSS  (The SS.SSS part is the number of seconds since
 *                  midnight.  It will befrom 0 - 86400)
 *
 *   The second string is filled in with a formatted representation of
 *   the date and time (eg. Sun Jan 3 15:14:13 1988)
 */
int PT_DECLSPEC valsCalcDateStrings(wchar_t *wcp_filename, wchar_t *wcp_formatted)
{
	time_t time_structure;
	struct tm *tm_struct_ptr;
	long seconds;
	wchar_t wcp_short_sec_str[8];
	wchar_t wcp_sec_str[8];
	wchar_t wcp_date_str[8];
	int length;

	/* Get the current time */
	time(&time_structure);
	tm_struct_ptr = localtime(&time_structure);
	mktime(tm_struct_ptr);

	/* Fill in formatted string */
	if (wcsftime(wcp_formatted, 24, L"%m/%d/%y %H:%M:%S", tm_struct_ptr) == 0)
		return(NOT_OKAY);

	/* Calculate number of seconds since midnight */
	seconds = (long)(tm_struct_ptr->tm_hour * 3600L) +
				 (long)(tm_struct_ptr->tm_min * 60L) +
				 (long)(tm_struct_ptr->tm_sec);

	if (wcsftime(wcp_date_str, 16, L"%m%d%y", tm_struct_ptr) == 0)
		return(NOT_OKAY);

	/*
	 * Fill in the five characters of the seconds portion of the string.
	 * This is tricky because we want to fill in leading 0's.  For example
	 * If seconds are only 12 we want it to be 00012.
	 */
	swprintf(wcp_short_sec_str, L"%ld", seconds);
	length = (int)wcslen(wcp_short_sec_str);
	if (length == 5)
		swprintf(wcp_sec_str, L"%c%c.%c%c%c",
			wcp_short_sec_str[0], wcp_short_sec_str[1],
			wcp_short_sec_str[2], wcp_short_sec_str[3], wcp_short_sec_str[4]);
	else if (length == 4)
		swprintf(wcp_sec_str, L"0%c.%c%c%c",
			wcp_short_sec_str[0], wcp_short_sec_str[1],
			wcp_short_sec_str[2], wcp_short_sec_str[3]);
	else if (length == 3)
		swprintf(wcp_sec_str, L"00.%c%c%c",
			wcp_short_sec_str[0], wcp_short_sec_str[1],
			wcp_short_sec_str[2]);
	else if (length == 2)
		swprintf(wcp_sec_str, L"00.0%c%c",
			wcp_short_sec_str[0], wcp_short_sec_str[1]);
	else if (length == 1)
		swprintf(wcp_sec_str, L"00.00%c",
			wcp_short_sec_str[0]);
	else if (length == 0)
		swprintf(wcp_sec_str, L"00.000");

	swprintf(wcp_filename, L"%ls%ls", wcp_date_str, wcp_sec_str);

	return(OKAY);
}

/* Parse into a private handle. The caller publishes it only once all fields
 * and the end of the file have been checked. */
static bool readValues(PresetReader &reader, valsHdlType &vals)
{
	auto *handle = reinterpret_cast<PT_HANDLE *>(&vals);
	wchar_t text[PT_MAX_GENERIC_STRLEN];
	if (!reader.header("CLASS1 : Effect Type") ||
	    !reader.real(vals.file_version, "Version") ||
	    vals.file_version < 0 || vals.file_version > VALS_MAX_FILE_VERSION ||
	    !reader.text(text) || valsSetComment(handle, text) != OKAY)
		return false;

	/* Files up to version 1 contain a single set without a flag. */
	if (vals.file_version > 1 && !reader.flag(vals.double_params, "Double Params Flag"))
		return false;
	vals.param_set = VALS_PARAM_SET_1;
	if (!reader.integer(vals.total_num_elements, "Total number of elements") ||
	    vals.total_num_elements < 0 || vals.total_num_elements > VALS_MAX_NUM_ELEMENTS)
		return false;

	for (int i = 0; i < VALS_NUM_MAIN_PARAMS; ++i)
	{
		if (!reader.midi(vals.main_params[i], "Main %d", i) ||
		    (vals.double_params && !reader.midi(vals.main_params_2[i], "Main_2 %d", i)))
			return false;
	}
	for (int element = 0; element < vals.total_num_elements; ++element)
	{
		int number;
		if (!reader.integer(number, "Element Number") || number != element)
			return false;
		for (int i = 0; i < VALS_NUM_ELEMENT_PARAMS; ++i)
		{
			if (!reader.integer(vals.element_params[element][i], "Param %d", i) ||
			    (vals.double_params && !reader.integer(vals.element_params_2[element][i], "Param_2 %d", i)))
				return false;
		}
	}

	int integers, reals, strings;
	auto count = [&](int &value, const char *label) {
		return reader.integer(value, label) && value >= 0 && value <= VALS_MAX_NUM_APP_DEPEND_COUNTS;
	};
	if (!count(integers, "Number of Application Dependent Integers") ||
	    !count(reals, "Number of Application Dependent Reals") ||
	    !count(strings, "Number of Application Dependent Strings") ||
	    valsInitAppDependentInfo(handle, integers, reals, strings) != OKAY)
		return false;
	for (int i = 0; i < integers; ++i)
		if (!reader.integer(vals.app_depend.int_vals[i], "Integer[%d]", i))
			return false;
	for (int i = 0; i < reals; ++i)
		if (!reader.real(vals.app_depend.real_vals[i], "Real[%d]", i))
			return false;
	for (int i = 0; i < strings; ++i)
	{
		if (!reader.header("String[%d]:", i) || !reader.text(text) ||
		    valsSetAppDependentString(handle, i, text) != OKAY)
			return false;
	}

	if (vals.file_version >= 9)
	{
		int bands;
		if (!reader.integer(bands, "Number of EQ Bands") || bands < 1 ||
		    bands > SOS_MAX_NUM_SOS_SECTIONS || !reader.flag(vals.i_eq_on, "On/Off Flag") ||
		    GraphicEqNew(&vals.hp_graphicEq, bands, vals.i_trace_mode, vals.slout_hdl) != OKAY)
			return false;
		for (int i = 1; i <= bands; ++i)
		{
			realtype frequency, gain;
			if (!reader.header("Band %d", i) || !reader.real(frequency, "CF") ||
			    frequency < GRAPHIC_EQ_MIN_BAND_FREQ || frequency > GRAPHIC_EQ_MAX_BAND_FREQ ||
			    !reader.real(gain, "Boost/Cut") || gain < DFXP_GRAPHIC_EQ_MIN_BOOST_OR_CUT_DB ||
			    gain > DFXP_GRAPHIC_EQ_MAX_BOOST_OR_CUT_DB ||
			    GraphicEqSetBandBoostCut(vals.hp_graphicEq, i, gain) != OKAY ||
			    GraphicEqSetBandFreq(vals.hp_graphicEq, i, frequency) != OKAY)
				return false;
		}
	}
	return reader.finished();
}

int PT_DECLSPEC valsRead(wchar_t *path, int trace, CSlout *slout, PT_HANDLE **result)
{
	if (!result)
		return(NOT_OKAY);
	*result = nullptr;
	if (!path)
		return(NOT_OKAY);
#ifndef _WIN32
	PresetLocale locale;
#endif
	std::unique_ptr<FILE, int (*)(FILE *)> stream(openPreset(path, false, slout), fclose);
	if (!stream)
		return(NOT_OKAY);
	auto *vals = static_cast<valsHdlType *>(calloc(1, sizeof(valsHdlType)));
	if (!vals)
		return(NOT_OKAY);
	vals->slout_hdl = slout;
	vals->i_trace_mode = trace && slout;
	PresetReader reader(stream.get());
	auto *handle = reinterpret_cast<PT_HANDLE *>(vals);
	if (!readValues(reader, *vals) || fclose(stream.release()) != 0)
	{
		valsFreeUp(&handle);
		return(NOT_OKAY);
	}
	*result = handle;
	return(OKAY);
}

int PT_DECLSPEC valsCheckFileType(wchar_t *path, int *proper_type, CSlout *slout)
{
	if (!proper_type)
		return(NOT_OKAY);
	*proper_type = IS_FALSE;
	if (!path)
		return(NOT_OKAY);
#ifndef _WIN32
	PresetLocale locale;
#endif
	std::unique_ptr<FILE, int (*)(FILE *)> stream(openPreset(path, false, slout), fclose);
	if (stream && PresetReader(stream.get()).header("CLASS1 : Effect Type"))
		*proper_type = IS_TRUE;
	return(OKAY);
}
