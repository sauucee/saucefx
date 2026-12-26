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
#include <wctype.h>

#include "slout.h"
#include "File.h"
#include "mry.h"
#include "vals.h"
#include "pstr.h"
#include "pt_defs.h"
#include "U_vals.h"
#include "GraphicEq.h"
#include "sos.h"

#define LINE_LENGTH 128

/*
 * Sanity bounds for the counts read from a .fac file. The format has no
 * explicit limit for the application-dependent arrays (they are allocated
 * from the parsed counts), so cap them far above any real preset while a
 * malformed file can no longer drive a wild calloc()/loop. Valid files are
 * untouched: the writer only ever emits values within these bounds.
 */
#define VALS_MAX_NUM_APP_DEPEND_COUNTS 1024
#define VALS_MAX_FILE_VERSION          100.0

/*
 * Helpers for valsRead(): each consumes one line and requires both the
 * fgetws() and the swscanf() to succeed before the caller uses the value.
 * A truncated file therefore bails to cleanup instead of feeding an
 * uninitialised or stale value into the handle, an allocation size or a
 * loop bound. "%d"/"%g" without the old trailing "\n" parse the same lines
 * identically (the newline is only trailing whitespace).
 */
/* After the numeric value the line must hold only whitespace and the
 * "value: label" separator. Every numeric line written by valsSave() is
 * "<value>: <label>", so requiring the ':' also rejects trailing junk such
 * as "1x:" and mid-line truncated values such as "11: Integer[0]" cut to
 * "1" that swscanf() would otherwise silently truncate to a value.
 * CRLF lines still pass: the check stops at the ':' before the label. */
static int valsLineEndsAfterValue(const wchar_t *wcp_buf, int consumed)
{
	const wchar_t *p = wcp_buf + consumed;

	while (*p != L'\0' && iswspace(*p))
		p++;
	return(*p == L':');
}

static int valsReadIntLine(FILE *stream, wchar_t *wcp_buf, int *ip_val)
{
	int consumed = 0;
	long l_val = 0;

	if (fgetws(wcp_buf, LINE_LENGTH, stream) == NULL)
		return(NOT_OKAY);
	/* Scan into long so an overflowing %d cannot silently wrap into
	 * range; anything outside int rejects. */
	if (swscanf(wcp_buf, L"%ld%n", &l_val, &consumed) != 1)
		return(NOT_OKAY);
	if (l_val < INT_MIN || l_val > INT_MAX)
		return(NOT_OKAY);
	if (!valsLineEndsAfterValue(wcp_buf, consumed))
		return(NOT_OKAY);
	*ip_val = (int)l_val;
	return(OKAY);
}

static int valsReadRealLine(FILE *stream, wchar_t *wcp_buf, realtype *rp_val)
{
	int consumed = 0;
	realtype r_val = 0;

	if (fgetws(wcp_buf, LINE_LENGTH, stream) == NULL)
		return(NOT_OKAY);
	if (swscanf(wcp_buf, L"%g%n", &r_val, &consumed) != 1)
		return(NOT_OKAY);
	/* %g accepts nan, inf and overflowing forms like 1e999; none are
	 * valid presets and non-finite values would poison the DSP state. */
	if (!isfinite((double)r_val))
		return(NOT_OKAY);
	if (!valsLineEndsAfterValue(wcp_buf, consumed))
		return(NOT_OKAY);
	*rp_val = r_val;
	return(OKAY);
}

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
	int i_cp_string_utf8_length;
	char *cp_string_utf8;
	wchar_t fullpath_str[PT_MAX_PATH_STRLEN];
	int i_num_bands;
	realtype r_center_freq;
	realtype r_boost_cut;
	int i_band_num;

	cast_handle = (struct valsHdlType *)(hp_vals);

	if (cast_handle == NULL)
		return(NOT_OKAY);

	if (wcp_dir_path == NULL)
		return(NOT_OKAY);

	/* Construct the fullpath. The Windows build separates with a
	 * backslash; on POSIX that is a literal filename character, so
	 * use the native separator there. */
#ifdef _WIN32
	swprintf(fullpath_str, L"%ls\\%ls", wcp_dir_path, wcp_filename);
#else
	swprintf(fullpath_str, L"%ls/%ls", wcp_dir_path, wcp_filename);
#endif

	/* Open the file for writing */
	stream = fileOpen_Wide(fullpath_str, L"w", cast_handle->slout_hdl);
	if (stream == NULL)
		return(NOT_OKAY);

	fwprintf(stream, L"CLASS1 : Effect Type\n");

	fwprintf(stream, L"%g: Version\n", cast_handle->file_version);

	/* Write the comment (preset name) with the same wide orientation
	 * as the rest of the file. Mixing fwprintf() and fprintf() on one
	 * stream is undefined (glibc drops the narrow write), which used
	 * to silently omit the preset name on Linux. */
	if (cast_handle->wcp_comment == NULL)
		fwprintf(stream, L"\n");
	else
		fwprintf(stream, L"%ls\n", cast_handle->wcp_comment);

    /* Write the double params flags. (Old presets don't have it) */
    if (cast_handle->file_version > 1.0)
    {
       fwprintf(stream, L"%d: Double Params Flag\n", cast_handle->double_params);
    }

	fwprintf(stream, L"%d: Total number of elements\n", cast_handle->total_num_elements);

	/* Write the main params */
	for (param_index = 0; param_index < VALS_NUM_MAIN_PARAMS; param_index++)
	{
	   fwprintf(stream, L"%d: Main %d\n", cast_handle->main_params[param_index], 
	                                    param_index); 
	   if (cast_handle->double_params)
	   {
	      fwprintf(stream, L"%d: Main_2 %d\n", cast_handle->main_params_2[param_index], 
	                                       param_index); 
	   }
	}
	
	/* Write the element params */
	for (element_index = 0; element_index < cast_handle->total_num_elements; 
	     element_index++)
	{
	    fwprintf(stream, L"%d: Element Number\n", element_index);
		
		for (param_index = 0; param_index < VALS_NUM_ELEMENT_PARAMS; param_index++)
	    {
	       fwprintf(stream, L"   %d: Param %d\n", 
	               cast_handle->element_params[element_index][param_index], param_index);
           
           if (cast_handle->double_params)
           {
              fwprintf(stream, L"   %d: Param_2 %d\n", 
	                  cast_handle->element_params_2[element_index][param_index], 
	                  param_index);
           }
	    }
	}
	
	/* Write the application dependent info */
	fwprintf(stream, L"%d: Number of Application Dependent Integers\n", 
	        cast_handle->app_depend.num_ints);
	fwprintf(stream, L"%d: Number of Application Dependent Reals\n", 
	        cast_handle->app_depend.num_reals);
	fwprintf(stream, L"%d: Number of Application Dependent Strings\n", 
	        cast_handle->app_depend.num_strings);
    
    for (index = 0; index < cast_handle->app_depend.num_ints; index++)
    {
		 fwprintf(stream, L"%d: Integer[%d]\n", 
               cast_handle->app_depend.int_vals[index], index);
    }

    for (index = 0; index < cast_handle->app_depend.num_reals; index++)
    {
       fwprintf(stream, L"%g: Real[%d]\n", 
               cast_handle->app_depend.real_vals[index], index);
    }

    for (index = 0; index < cast_handle->app_depend.num_strings; index++)
    {
       fwprintf(stream, L"String[%d]:\n", index);
       if (cast_handle->app_depend.wcpp_strings[index] == NULL)
          fwprintf(stream, L"\n");
       else
          fwprintf(stream, L"%ls\n", cast_handle->app_depend.wcpp_strings[index]);
    }				

	/* Write the Graphic EQ settings */
	if (cast_handle->hp_graphicEq != NULL)
	{
		if (GraphicEqGetNumBands(cast_handle->hp_graphicEq, &i_num_bands) != OKAY)
			return(NOT_OKAY);

		fwprintf(stream, L"%d: Number of EQ Bands\n", i_num_bands);

		fwprintf(stream, L"%d: On/Off Flag\n", cast_handle->i_eq_on);

		for (i_band_num = 1; i_band_num <= i_num_bands; i_band_num++)
		{
			if (GraphicEqGetBandCenterFrequency(cast_handle->hp_graphicEq, i_band_num, &r_center_freq) != OKAY)
				return(NOT_OKAY);
			if (GraphicEqGetBandBoostCut(cast_handle->hp_graphicEq, i_band_num, &r_boost_cut) != OKAY)
				return(NOT_OKAY);

			fwprintf(stream, L"Band %d\n", i_band_num);
			fwprintf(stream, L"   %g: CF\n", r_center_freq);
			fwprintf(stream, L"   %g: Boost/Cut\n", r_boost_cut);
		}
	}

	fclose(stream);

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

/*
 * FUNCTION: valsRead()
 * DESCRIPTION:
 *   Read in and allocate a new vals handle from the past file location.
 */
int PT_DECLSPEC valsRead(wchar_t *wcp_file_path, int i_trace_mode, CSlout *hp_slout, PT_HANDLE **hpp_vals)
{
	FILE *stream = NULL;
	char cp_str_utf8[PT_MAX_GENERIC_STRLEN];
	wchar_t wcp_str[PT_MAX_GENERIC_STRLEN];
	wchar_t* wcp_utf8_comment = NULL;
	int wcp_utf8_comment_length = 0;
	struct valsHdlType *cast_handle;
	int str_length = 0;
	int param_index;
	int element_index;
	int read_num = 0;
	int num_ints = 0;
	int num_reals = 0;
	int num_strings = 0;
	int index;
	int i_num_bands = 0;
	realtype r_center_freq = 0;
	realtype r_boost_cut = 0;
	int i_band_num;
    
	if (hpp_vals == NULL)
		return(NOT_OKAY);

	/* Never leave the caller's pointer uninitialized on failure */
	*hpp_vals = NULL;
	if (wcp_file_path == NULL)
		return(NOT_OKAY);

	/* Allocate the handle */
	cast_handle = (struct valsHdlType *)calloc(1,
									 sizeof(struct valsHdlType));
	if (cast_handle == NULL)
		return(NOT_OKAY);

	/* Initialize the handle */
	cast_handle->slout_hdl = hp_slout;
	cast_handle->i_trace_mode = i_trace_mode;

	if (cast_handle->i_trace_mode)
	{
		swprintf(cast_handle->wcp_msg1, L"valsRead(): Entered, wcp_file_path = %ls", wcp_file_path);
		(cast_handle->slout_hdl)->Message_Wide(FIRST_LINE, cast_handle->wcp_msg1);
	}

	/* Open the file for reading */
	stream = fileOpen_Wide(wcp_file_path, L"r", hp_slout);
	if (stream == NULL)
		goto cleanup;

	/* Get the Effect Type */
	if (fgetws(wcp_str, LINE_LENGTH, stream) == NULL)
		goto cleanup;

	/* Get the version number */
	if (valsReadRealLine(stream, wcp_str, &(cast_handle->file_version)) != OKAY)
		goto cleanup;
	/* Reject NaN/Inf or a nonsense version: it selects the format branch. */
	if (!(cast_handle->file_version >= 0.0) ||
	    cast_handle->file_version > VALS_MAX_FILE_VERSION)
		goto cleanup;

	/* Get the Comment. The Comment can be Unicode encoded in UTF-8 so we can support
	   international Preset names. */
	if (fgets(cp_str_utf8, LINE_LENGTH, stream) == NULL)
		goto cleanup;
	if (pstrCovertUTF8StringToWideCharString_WithAlloc(cp_str_utf8, &wcp_utf8_comment, &wcp_utf8_comment_length) != OKAY)
		goto cleanup;
	swprintf(wcp_str, L"%ls", wcp_utf8_comment);
	free(wcp_utf8_comment);
	wcp_utf8_comment = NULL;

	str_length = (int)wcslen(wcp_str);
	if (str_length > 0)
	{
		/* Get rid of the \n from the comment */
		wcp_str[str_length - 1] = L'\0';

		/* Save comment in structure */
		cast_handle->wcp_comment = (wchar_t *)calloc(1, ((wcslen(wcp_str) + 1)*(sizeof(wchar_t))));
		if (cast_handle->wcp_comment == NULL)
			goto cleanup;
		swprintf(cast_handle->wcp_comment, L"%ls", wcp_str);
	}
	else
		cast_handle->wcp_comment = NULL;

	/* 
	 * Get the double param flag. 
	 * Note: If it is an old vals handle, it will not be there.  We
	 *       will therefore assume false.
	 */
	if (cast_handle->file_version > 1.0)
    {
	   if (valsReadIntLine(stream, wcp_str, &(cast_handle->double_params)) != OKAY)
	      goto cleanup;
	}
    else
    {    
	   cast_handle->double_params = IS_FALSE;
    }
       
    /* Set the param set */
    cast_handle->param_set = VALS_PARAM_SET_1;   
       
	/* Get the total number of possible elements */
	if (valsReadIntLine(stream, wcp_str, &(cast_handle->total_num_elements)) != OKAY)
		goto cleanup;
	/* The element arrays are fixed at VALS_MAX_NUM_ELEMENTS entries. */
	if (cast_handle->total_num_elements < 0 ||
	    cast_handle->total_num_elements > VALS_MAX_NUM_ELEMENTS)
		goto cleanup;

	/* Read the main parameters */
	for (param_index = 0; param_index < VALS_NUM_MAIN_PARAMS; param_index++)
	{
	   if (valsReadIntLine(stream, wcp_str, &(cast_handle->main_params[param_index])) != OKAY)
	      goto cleanup;
	   
	   if (cast_handle->double_params)
	   {
	      if (valsReadIntLine(stream, wcp_str, &(cast_handle->main_params_2[param_index])) != OKAY)
	         goto cleanup;
	   }
	}
	
	/* Read the element params */
	for (element_index = 0; element_index < cast_handle->total_num_elements; 
	     element_index++)
	{
		/* Read the element number */
		if (valsReadIntLine(stream, wcp_str, &read_num) != OKAY)
			goto cleanup;
		
		if (read_num != element_index)
			goto cleanup;

		for (param_index = 0; param_index < VALS_NUM_ELEMENT_PARAMS; param_index++)
		{
			if (valsReadIntLine(stream, wcp_str, &(cast_handle->element_params[element_index][param_index])) != OKAY)
				goto cleanup;
	       
			if (cast_handle->double_params)
			{
				if (valsReadIntLine(stream, wcp_str, &(cast_handle->element_params_2[element_index][param_index])) != OKAY)
					goto cleanup;
			}
		}
	} 
	
	/* Read number of application dependent variables */
	if (valsReadIntLine(stream, wcp_str, &num_ints) != OKAY ||
	    valsReadIntLine(stream, wcp_str, &num_reals) != OKAY ||
	    valsReadIntLine(stream, wcp_str, &num_strings) != OKAY)
		goto cleanup;

	/* Clamp the counts before they size the allocations and the read loops. */
	if (num_ints < 0 || num_ints > VALS_MAX_NUM_APP_DEPEND_COUNTS ||
	    num_reals < 0 || num_reals > VALS_MAX_NUM_APP_DEPEND_COUNTS ||
	    num_strings < 0 || num_strings > VALS_MAX_NUM_APP_DEPEND_COUNTS)
		goto cleanup;
    
	/* Allocate the application dependent variables */
	if (valsInitAppDependentInfo((PT_HANDLE *)cast_handle, num_ints, num_reals, 
	                             num_strings) != OKAY)
	   goto cleanup;
    
	/* Read the ints */
	for (index = 0; index < num_ints; index++)
	{
		if (valsReadIntLine(stream, wcp_str, &(cast_handle->app_depend.int_vals[index])) != OKAY)
			goto cleanup;
	} 
    
	/* Read the reals */
	for (index = 0; index < num_reals; index++)
	{
		if (valsReadRealLine(stream, wcp_str, &(cast_handle->app_depend.real_vals[index])) != OKAY)
			goto cleanup;
	} 
    
	/* Read the strings */
	for (index = 0; index < num_strings; index++)
	{
		/* Get the string, (Note: We skip the line which says the index) */
		if (fgetws(wcp_str, LINE_LENGTH, stream) == NULL)
			goto cleanup;
		if (fgetws(wcp_str, LINE_LENGTH, stream) == NULL)
			goto cleanup;
		str_length = (int)wcslen(wcp_str);
	   if (str_length > 0)
	   {
			/* Get rid of the \n from the string */
			wcp_str[str_length - 1] = L'\0';

			/* Store the string */          
	      if (valsSetAppDependentString((PT_HANDLE *)cast_handle, index, 
	                                    wcp_str) != OKAY)
				goto cleanup;
		}
		else
	      cast_handle->app_depend.wcpp_strings[index] = NULL;
	}     
    
	/* Read the Graphic EQ settings */
	if (cast_handle->file_version >= 9)
	{
		/* Free up the old graphicEq in handle if it exists */
		if (cast_handle->hp_graphicEq != NULL)
		{
			if (cast_handle->i_trace_mode)
			{
				swprintf(cast_handle->wcp_msg1, L"valsRead(): Calling GraphicEqFreeUp()");
				(cast_handle->slout_hdl)->Message_Wide(FIRST_LINE, cast_handle->wcp_msg1);
			}

			if (GraphicEqFreeUp(&cast_handle->hp_graphicEq) != OKAY)
				goto cleanup;
		}

		/* Read the number of bands */
		if (valsReadIntLine(stream, wcp_str, &i_num_bands) != OKAY)
			goto cleanup;
		/* GraphicEqNew() accepts 1..SOS_MAX_NUM_SOS_SECTIONS; check before
		 * the band loop and handle allocation rely on it. */
		if (i_num_bands < 1 || i_num_bands > SOS_MAX_NUM_SOS_SECTIONS)
			goto cleanup;

		/* Read the eq on/off flag */
		if (valsReadIntLine(stream, wcp_str, &(cast_handle->i_eq_on)) != OKAY)
			goto cleanup;

		/* Create the graphicEq handle */
		if (GraphicEqNew(&cast_handle->hp_graphicEq, i_num_bands, i_trace_mode, hp_slout) != OKAY)
			goto cleanup;

		/* Read all the bands */
		for (i_band_num = 1; i_band_num <= i_num_bands; i_band_num++)
		{
			/* Skip the band number line */
			if (fgetws(wcp_str, LINE_LENGTH, stream) == NULL)
				goto cleanup;

			/* Read the center freq */
			if (valsReadRealLine(stream, wcp_str, &r_center_freq) != OKAY)
				goto cleanup;

			/* Read the boost/cut */
			if (valsReadRealLine(stream, wcp_str, &r_boost_cut) != OKAY)
				goto cleanup;

			/* Store the band settings */
			if (GraphicEqSetBandBoostCut(cast_handle->hp_graphicEq, i_band_num, r_boost_cut) != OKAY)
				goto cleanup;
			if (GraphicEqSetBandFreq(cast_handle->hp_graphicEq, i_band_num, r_center_freq) != OKAY)
				goto cleanup;
		}
	}

	fclose(stream);
	stream = NULL;

	*hpp_vals = (PT_HANDLE *)cast_handle;

	return(OKAY);

cleanup:
	if (stream != NULL)
		fclose(stream);
	if (wcp_utf8_comment != NULL)
		free(wcp_utf8_comment);
	{
		PT_HANDLE *hdl_tmp = (PT_HANDLE *)cast_handle;
		valsFreeUp(&hdl_tmp);
	}
	*hpp_vals = NULL;

	return(NOT_OKAY);
}

/*
 * FUNCTION: valsCheckFileType()
 * DESCRIPTION:
 *   Checks if the passed file is the proper type of effect file.
 */
int PT_DECLSPEC valsCheckFileType(wchar_t *wcp_file_path, int *ip_proper_type, CSlout *hp_slout)
{
	FILE *stream;
	wchar_t wcp_line_str[PT_MAX_GENERIC_STRLEN];
	wchar_t wcp_type_str[PT_MAX_GENERIC_STRLEN];
	int exists;

	*ip_proper_type = IS_FALSE;

	if (wcp_file_path == NULL)
		return(NOT_OKAY);
                          
    /* Make sure the file exists */
    if (fileExist_Wide(wcp_file_path, &exists) != OKAY)
       return(NOT_OKAY);
    if (!exists)
       return(OKAY);                     
                          
	/* Open the file for reading */
	stream = fileOpen_Wide(wcp_file_path, L"r", hp_slout);
	if (stream == NULL)
		return(OKAY);

	/* Get the Effect Type */
	fgetws(wcp_line_str, LINE_LENGTH, stream);

	if (wcslen(wcp_line_str) <= 0)
	{
		fclose(stream);
		return(OKAY);
	}

	swscanf(wcp_line_str, L"%ls\n", wcp_type_str);

	if (wcslen(wcp_type_str) <= 0)
	{
		fclose(stream);
		return(OKAY);
	}

	if (!(wcscmp(wcp_type_str, L"CLASS1")))
	{
		*ip_proper_type = IS_TRUE;
		fclose(stream);
	}

	fclose(stream);

	return(OKAY);
}
