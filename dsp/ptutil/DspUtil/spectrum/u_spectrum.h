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
#ifndef _U_SPECTRUM_H_
#define _U_SPECTRUM_H_

#include <atomic>
#include <memory>

#include "spectrum.h"
#include "slout.h"
#include "sos.h"

// Controls the overall internal sensivity of the bands
#define SPECTRUM_SENSITIVITY_FACTOR 4.5

/* Frequency used to normalize settings for delays, etc. */
#define SPECTRUM_NORMALIZED_SAMP_FREQ			44100.0
#define SPECTRUM_MAXIMUM_SAMP_FREQ				192000.0
#define SPECTRUM_MAXIMUM_INTERNAL_SAMP_FREQ  48000.0

/* Bit location used for true silence flag in LPARAM message word */
#define SPECTRUM_TRUE_SILENCE_BIT_LOCATION 0x2000000

#define SPECTRUM_MIN_BUFFER_SIZE 128
#define SPECTRUM_MAX_BAND_BUFFER_LEN ( ((SPECTRUM_MAXIMUM_SAMP_FREQ * SPECTRUM_MAX_DELAY_SECS)/SPECTRUM_MIN_BUFFER_SIZE) + 1)

// Contiguous coefficients and state let the compiler vectorize independent bands.
struct spectrumFilters
{
	static constexpr int count = SPECTRUM_MAX_NUM_BANDS;
	realtype a1[count], a2[count], gain[count];
	realtype y1[count], y2[count], squared_filtered[count];
};

/* Configuration Handle definition */
struct spectrumHdlType
{
	CSlout *slout_hdl;
   char msg1[1024]; /* String for messages */
	int trace_mode;

	spectrumFilters filters;

	int num_bands;
	int num_channels;
	realtype samp_freq;				// Passed in sampling frequency of audio data
	realtype internal_samp_freq;	// Spectrum analysis rate, independent of playback
	realtype internal_samp_period;
	int internal_rate_ratio;		// Ratio of internal sample freq to actual samp freq.

	// Controls the overall sensitivity of the spectrum displays
	realtype sensitivity;

	// Sets in seconds how much the spectrum is delayed to compensate for audio buffering
	realtype delay_secs;
	// Buffer count that implements the delay_secs
	int delay_count;

	int buffer_index;
	int was_processing;
	realtype refresh_rate_secs;
	realtype time_since_last_buffer_store;

	// Each displayed band is independent. The UI samples these while the
	// audio thread updates or resets them, without blocking the callback.
	static_assert(std::atomic<realtype>::is_always_lock_free);
	std::atomic<realtype> band_values[SPECTRUM_MAX_NUM_BANDS];

	int band_buf_size;
	std::unique_ptr<realtype[]> band_buf;

	// Since filters run in parallel they can share common input vals
	realtype in_1, in_2;

	// For spectrum level filtering
	realtype time_constant;
	realtype alpha;
	realtype one_minus_alpha;
};

#endif /* _U_SPECTRUM_H_ */
