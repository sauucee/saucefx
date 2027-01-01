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
#include <cstdint>
#include <cstring>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

#include "codedefs.h"
#include "spectrum.h"
#include "u_spectrum.h"

// Only the smoothed power feeds the next sample. Convert it to the
// display level at the meter refresh rate (25 Hz in the host).
static realtype displayLevel(realtype power)
{
	if (!(power >= 1.0e-14f))
		return 0.0f;
	if (power > SPECTRUM_MAX_OUTPUT_VALUE)
		return SPECTRUM_MAX_OUTPUT_VALUE;

	// Preserve the meter's original square root approximation.
	std::uint32_t word;
	static_assert(sizeof(word) == sizeof(power));
	std::memcpy(&word, &power, sizeof(word));
	word = ((word - (1u << 23)) >> 1) + (1u << 29);
	std::memcpy(&power, &word, sizeof(power));
	return power;
}

/*
 * FUNCTION: spectrumProcess()
 * DESCRIPTION:
 *  Calculates the spectrum values for the passed buffer.
 */
int PT_DECLSPEC spectrumProcess(PT_HANDLE *hp_spectrum,
							/* Input Signal Info */
							realtype *rp_signal,		/* Input signal, points interleaved */
							int i_num_sample_sets,  /* Number of mono sample points or stereo sample pairs */
							int i_num_channels,     /* 1 for mono, 2 for stereo */
							realtype r_samp_freq,   /* Sampling frequency in hz. */
							int i_processing_on     /* Flag stating if processing is currently on */
					 	)
{
	struct spectrumHdlType *cast_handle;
	int i, j;
	int delay_index;
	int loop_inc;

	cast_handle = (struct spectrumHdlType *)(hp_spectrum);
 
	if (cast_handle == NULL)
		return(NOT_OKAY);

	// A bypassed graph displays silence. Clear the full delay buffer once
	// and keep dry input out of the analyzer's history until power returns.
	if (!i_processing_on)
		return cast_handle->was_processing ? spectrumReset(hp_spectrum) : OKAY;

	if( (r_samp_freq != cast_handle->samp_freq)  || (i_num_channels != cast_handle->num_channels) )
	{
		cast_handle->samp_freq = r_samp_freq;
		cast_handle->num_channels = i_num_channels;
		if( spectrumReset( hp_spectrum ) != OKAY )
			return(NOT_OKAY);
	}

	// Increment thru data based on current sampling frequency determined data reduction rate
	cast_handle->was_processing = IS_TRUE;
	loop_inc = cast_handle->internal_rate_ratio;

	for(i=0; i<i_num_sample_sets; i += loop_inc)
	{
		realtype in;
		realtype input_sum;

		if(i_num_channels == 2)
			in = rp_signal[i * 2] + rp_signal[i * 2 + 1];
		else
			in = rp_signal[i];

		input_sum = in - cast_handle->in_2;

		auto &f = cast_handle->filters;
		for (j = 0; j < spectrumFilters::count; ++j) {
			// A tiny bias keeps display-only filter state out of subnormals.
			const realtype y = input_sum + f.a1[j] * f.y1[j] + f.a2[j] * f.y2[j] + 1.0e-15f;
			f.y2[j] = f.y1[j];
			f.y1[j] = y;
			const realtype out = y * f.gain[j];
			f.squared_filtered[j] = cast_handle->one_minus_alpha * (out * out)
			                      + cast_handle->alpha * f.squared_filtered[j];
		}

		// Shift input signals
		cast_handle->in_2 = cast_handle->in_1;
		cast_handle->in_1 = in;
	}

	// Check to see if its time to do a buffer update cycle
	// On average this will be done at the period set by cast_handle->
	cast_handle->time_since_last_buffer_store += cast_handle->internal_samp_period * i_num_sample_sets/loop_inc;

	if( cast_handle->time_since_last_buffer_store >= cast_handle->refresh_rate_secs )
	{
		cast_handle->time_since_last_buffer_store -= cast_handle->refresh_rate_secs;

		// Store band values in delay buffer
		for(i=0; i<SPECTRUM_MAX_NUM_BANDS; i++)
			cast_handle->band_buf[ cast_handle->buffer_index + i ] = displayLevel(cast_handle->filters.squared_filtered[i]);

		delay_index = (cast_handle->buffer_index - cast_handle->delay_count * SPECTRUM_MAX_NUM_BANDS);

		if(delay_index < 0)
			delay_index += cast_handle->band_buf_size;

		// Assign delayed band values
		for(i=0; i<SPECTRUM_MAX_NUM_BANDS; i++)
			cast_handle->band_values[i].store(cast_handle->band_buf[delay_index + i], std::memory_order_relaxed);

		cast_handle->buffer_index += SPECTRUM_MAX_NUM_BANDS;
		if(cast_handle->buffer_index >= cast_handle->band_buf_size)
			cast_handle->buffer_index = 0;
	}

	return(OKAY);
}
