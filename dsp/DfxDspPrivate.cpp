/*
FxSound
Copyright (C) 2025  FxSound LLC

Contributors:
	www.theremino.com (2025)
	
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
#include "u_DfxDsp.h"
#include "codedefs.h"
#include "DfxSdk.h"
#include "dfxp.h"
#include "Prelst.h"
#include "File.h"
#include "qnt.h"
#include <string>
#include <mutex>

#include "BinauralSyn.h"
#include "ptutil/dfxp/u_dfxp.h"
#include "com.h"
#include "dfxSharedUtil.h"
#include "GraphicEq.h"
#include "spectrum.h"
#include "SurroundSyn.h"

#define DFXG_REGISTRY_DFX_PRODUCT_NAME_WIDE		L"DFX"
#define DFXG_DISPLAYED_DFX_PRODUCT_NAME_WIDE    L"FxSound"
#define DFXP_VENDOR_CODE_UNIVERSAL			  23

#define DFXG_MIN_USER_PRESET_INDEX				 99 /* 0 based number of min user preset (preset number 100) */
#define DFXG_MAX_PRESET_NAME_LENGTH              128
#define DFXG_NO_PROCESSING_PRESET                0
#define DFXG_DEFAULT_PRESET_INDEX                0 /* 0 based, i.e. index of 2 corresponds to preset number 3 */
#define DFXG_FREE_PRESET_MIN_INDEX               0 
#define DFXG_FREE_PRESET_MAX_INDEX               0


#define MIDI_MIN_VALUE          0
#define MIDI_MAX_VALUE          127

DfxDspPrivate::DfxDspPrivate()
{
	dfxp_handle_ = NULL;
	preset_list_handle_ = NULL;
	slout1_ = NULL;
	midi_to_rval_qnt_handle_ = NULL;
	rval_to_midi_qnt_handle_ = NULL;

	swprintf(product_specific_.wcp_registry_product_name, L"%ls", DFXG_REGISTRY_DFX_PRODUCT_NAME_WIDE);
	swprintf(product_specific_.wcp_displayed_product_name, L"%ls", DFXG_DISPLAYED_DFX_PRODUCT_NAME_WIDE);
	product_specific_.full_version = static_cast<float>(13.028);
	product_specific_.major_version = static_cast<int>(13.028);
	vendor_specific_.vendor_code = DFXP_VENDOR_CODE_UNIVERSAL;


	// Initialize the processing mode
	if (dfxpInit(&dfxp_handle_,
		L"DFX", 23,
		14, 1, IS_FALSE,
		IS_FALSE, 0,
		IS_FALSE,
		IS_FALSE,
		IS_FALSE, slout1_) != OKAY)
	{
		//return(NOT_OKAY);
		MessageBox(NULL, L"TTEST", L"TEST", MB_OK);
	}

	// Make sure the vocal reduction is turned off 
	if (dfxpSetButtonValue(dfxp_handle_, DFX_UI_BUTTON_VOCAL_REDUCTION_ON, IS_FALSE) != OKAY)
	{
		//return(NOT_OKAY);
	}

	// The controller owns the editable EQ. Preallocate a second, independent
	// set of filter states before the first callback so the audio thread can
	// always process with the last complete settings while an edit is busy.
	auto *handle = (dfxpHdlType *)dfxp_handle_;
	if (handle && GraphicEqNew(&handle->eq.audio_eq, DFXP_GRAPHIC_EQ_NUM_BANDS, 0, slout1_) != OKAY)
		GraphicEqFreeUp(&handle->eq.audio_eq);
	// Restore the saved EQ before exposing the controls to the host.
	if (handle && handle->eq.audio_eq && eqUpdateFromRegistry() == OKAY)
		update_from_registry_.store(false, std::memory_order_relaxed);

	// From dfxg_InitStaticQnts() in dfxgQnt.cpp
	/*
	* Initalize the qnt handle for calculating the real value based
	* on a MIDI value.
	*/
	if (qntIToRInit(&(midi_to_rval_qnt_handle_), slout1_,
		MIDI_MIN_VALUE,
		MIDI_MAX_VALUE,
		DFX_UI_MIN_VALUE, DFX_UI_MAX_VALUE,
		IS_FALSE, 0,
		IS_FALSE, (realtype)0.0,
		IS_FALSE, QNT_RESPONSE_LINEAR) != OKAY)
	{
	}

	/*
	* Initialize the qnt handle for calculating the midi value
	* based on the real value.
	*/
	if (qntRToIInit(&(rval_to_midi_qnt_handle_), slout1_,
		DFX_UI_MIN_VALUE, DFX_UI_MAX_VALUE,
		MIDI_MIN_VALUE,
		MIDI_MAX_VALUE,
		IS_FALSE, 0,
		IS_FALSE) != OKAY)
	{
	}

	//return(OKAY);
}


DfxDspPrivate::~DfxDspPrivate()
{
	// So the thread/timer will not attempt to use this object while it's being destroyed.
	being_destroyed_.store(true, std::memory_order_release);
	
	// Free the prelst
	if (preset_list_handle_ != NULL)
	{
		if (prelstFreeUp(&(preset_list_handle_)) != OKAY)
		{
		}
	}
	// Free the midi to rval and visa versa qnt handles
	if (midi_to_rval_qnt_handle_ != NULL)
	{
		if (qntFreeUp(&(midi_to_rval_qnt_handle_)) != OKAY)
		{
		}
	}
	if (rval_to_midi_qnt_handle_ != NULL)
	{
		if (qntFreeUp(&(rval_to_midi_qnt_handle_)) != OKAY)
		{
		}
	}

	// Free dfxp handle
	dfxpFreeAll();
	delete (dfxpHdlType *)dfxp_handle_;
	//*dfxp_handle_ = NULL;

	// Free the slout handle
	if (slout1_ != NULL)
		delete slout1_;
}

/**
dfxg_UpdateFromRegistryAllSettings()
**/
void DfxDspPrivate::processTimer()
{
	if (!refresh_audio_eq_ && !update_from_registry_.load(std::memory_order_acquire) &&
	    !update_effects_.load(std::memory_order_acquire))
		return;

	// A persistently failing step (corrupt engine state, dead registry
	// mirror) would otherwise be retried on every audio buffer. The
	// try-lock only bounds contention, not persistent failure. Back off
	// exponentially -- 1, 2, 4, ... up to 64 buffers -- and reset on any
	// pass that clears its flags. Still a skip, never a wait: a pending
	// request waits at most the capped window, never loses its flag.
	if (timer_defer_ > 0) {
		--timer_defer_;
		return;
	}

	// Never wait for UI controls, and never switch to dry audio on contention.
	// The live filters and effect parameters are owned by this thread only.
	std::unique_lock<std::mutex> lock(eq_control_mutex_, std::try_to_lock);
	if (!lock.owns_lock())
		return;
	auto *handle = (dfxpHdlType *)dfxp_handle_;
	bool failed = false;
	if (update_from_registry_.load(std::memory_order_relaxed)) {
		if (eqUpdateFromRegistry() == OKAY) {
			refresh_audio_eq_ = true;
			update_from_registry_.store(false, std::memory_order_release);
		} else {
			failed = true;
		}
	}
	if (refresh_audio_eq_) {
		if (GraphicEqCopySettings(handle->eq.graphicEq_hdl, handle->eq.audio_eq, handle->sampling_freq) == OKAY)
			refresh_audio_eq_ = false;
		else
			failed = true;
	}
	if (update_effects_.load(std::memory_order_relaxed)) {
		if (dfxpCommunicateAllNonFixed(dfxp_handle_, IS_FALSE) == OKAY) {
			// A callback may have consumed the graph reset while the controller
			// was still busy. Flush once more when the power edit takes effect.
			if (reset_on_power_change_) {
				resetAudioHistory();
				reset_on_power_change_ = false;
			}
			update_effects_.store(false, std::memory_order_release);
		} else {
			failed = true;
		}
	}
	if (failed) {
		if (timer_fail_streak_ < 7)
			++timer_fail_streak_;
		timer_defer_ = 1 << (timer_fail_streak_ - 1); // 1, 2, 4, ..., 64 buffers
	} else {
		timer_fail_streak_ = 0;
	}
}

void DfxDspPrivate::resetAudioHistory()
{
	// Control changes can arrive while processing. Only the audio thread
	// may touch the delay lines, even when power cycles between buffers.
	reset_history_.store(true, std::memory_order_release);
}

void DfxDspPrivate::advanceSilence(int frames)
{
	// Coalesce gate skips into a single decay on wake. After one minute
	// even at the highest rate the remaining detector power is negligible.
	const int limit = 60 * (int)DFXP_MAX_SAMPLING_FREQ;
	if (frames > 0)
		skipped_frames_ += frames < limit - skipped_frames_ ? frames : limit - skipped_frames_;
}

void DfxDspPrivate::setSpectrumEnabled(bool enabled)
{
	auto *handle = (dfxpHdlType *)dfxp_handle_;
	if (!handle || handle->spectrum.enabled == enabled)
		return;
	handle->spectrum.enabled = enabled;
	// Leave playback filters and effect tails untouched. The next visible
	// block will publish a fresh meter frame instead of replaying history.
	if (!enabled && handle->spectrum.spectrum_hdl) {
		handle->spectrum.sample_sets_since_last_spectrum_save = 0;
		spectrumReset(handle->spectrum.spectrum_hdl);
	}
}

int DfxDspPrivate::processAudio(short int *si_input_samples, short int *si_output_samples, int i_num_sample_sets, int i_check_for_duplicate_buffers)
{
	auto *handle = (dfxpHdlType *)dfxp_handle_;
	if (!handle || !handle->eq.audio_eq || handle->universal.last_called_bps <= 0 ||
	    i_num_sample_sets < 0 || (i_num_sample_sets > 0 && (!si_input_samples || !si_output_samples)))
		return NOT_OKAY;
	if (i_num_sample_sets == 0)
		return OKAY;
	processTimer();
	if (reset_history_.exchange(false, std::memory_order_acq_rel)) {
		if (dfxpClearPreviousBufferedAudio(dfxp_handle_) != OKAY)
			return NOT_OKAY;
	} else if (skipped_frames_ && dfxp_AdvanceSilence(dfxp_handle_, skipped_frames_) != OKAY)
		return NOT_OKAY;
	skipped_frames_ = 0;
	// Apply DFX processing here using data and format vars above. Format will always be 32 bit floating point.
	if (dfxpUniversalModifySamples(dfxp_handle_, si_input_samples, si_output_samples, i_num_sample_sets, i_check_for_duplicate_buffers) != OKAY)
		return(NOT_OKAY);

	return OKAY;
}

int DfxDspPrivate::setSignalFormat(int i_bps, int i_nch, int i_srate, int i_valid_bits)
{
	auto *handle = (dfxpHdlType *)dfxp_handle_;
	if (!handle || !handle->eq.audio_eq)
		return NOT_OKAY;
	if (i_srate != handle->universal.last_called_srate)
		refresh_audio_eq_ = true;
	if (dfxpUniversalSetSignalFormat(dfxp_handle_, i_bps, i_nch, i_srate, i_valid_bits) != OKAY)
		return(NOT_OKAY);

	return OKAY;
}


void DfxDspPrivate::powerOnUnlocked(bool on)
{
	if (!on) {
		reset_on_power_change_ = true;
		resetAudioHistory();
	}
	dfxp_SessionWriteIntegerValue(dfxp_handle_, DFXP_REGISTRY_BYPASS_ALL_WIDE, !on);
	update_effects_.store(true, std::memory_order_release);
}

void DfxDspPrivate::powerOn(bool on)
{
	std::lock_guard<std::mutex> lock(eq_control_mutex_);
	powerOnUnlocked(on);
}

/* Real-time-safe power toggle. Never makes the audio callback wait for a
 * GUI-side control update: returns false and leaves the engine untouched
 * when eq_control_mutex_ is busy, so the caller can defer and retry on the
 * next audio buffer (the processTimer contract). */
bool DfxDspPrivate::tryPowerOn(bool on)
{
	std::unique_lock<std::mutex> lock(eq_control_mutex_, std::try_to_lock);
	if (!lock.owns_lock())
		return false;
	powerOnUnlocked(on);
	return true;
}

bool DfxDspPrivate::isPowerOn()
{
	std::lock_guard<std::mutex> lock(eq_control_mutex_);
	int bypass = IS_TRUE;
	return dfxpGetButtonValue(dfxp_handle_, DFX_UI_BUTTON_BYPASS, &bypass) == OKAY && !bypass;
}

float DfxDspPrivate::getEffectValue(DfxDsp::Effect effect)
{
	switch (effect)
	{
	case DfxDsp::Effect::Fidelity:
		return fidelity_.value;

	case DfxDsp::Effect::Ambience:
		return ambience_.value;

	case DfxDsp::Effect::Surround:
		return surround_.value;

	case DfxDsp::Effect::DynamicBoost:
		return dynamic_boost_.value;

	case DfxDsp::Effect::Bass:
		return bass_boost_.value;
	}

	return -1.0f;
}

int DfxDspPrivate::setEffectValueUnlocked(DfxDsp::Effect effect, float value)
{
	const wchar_t *button;
	const wchar_t *knob;
	dfxg_section_type *section;

	switch (effect)
	{
	case DfxDsp::Effect::Fidelity:
		button = DFXP_REGISTRY_BYPASS_FIDELITY_WIDE;
		knob = DFXP_REGISTRY_VALUE_FIDELITY_WIDE;
		section = &fidelity_;
		break;

	case DfxDsp::Effect::Ambience:
		button = DFXP_REGISTRY_BYPASS_AMBIENCE_WIDE;
		knob = DFXP_REGISTRY_VALUE_AMBIENCE_WIDE;
		section = &ambience_;
		break;

	case DfxDsp::Effect::Surround:
		button = DFXP_REGISTRY_BYPASS_SURROUND_WIDE;
		knob = DFXP_REGISTRY_VALUE_SURROUND_WIDE;
		section = &surround_;
		break;

	case DfxDsp::Effect::DynamicBoost:
		button = DFXP_REGISTRY_BYPASS_DYNAMIC_BOOST_WIDE;
		knob = DFXP_REGISTRY_VALUE_DYNAMIC_BOOST_WIDE;
		section = &dynamic_boost_;
		break;

	case DfxDsp::Effect::Bass:
		button = DFXP_REGISTRY_BYPASS_BASS_BOOST_WIDE;
		knob = DFXP_REGISTRY_VALUE_BASS_BOOST_WIDE;
		section = &bass_boost_;
		break;

	default:
		return(NOT_OKAY);
	}

	// Write both registry values first, then stage the in-memory section:
	// if the second write fails, the section still matches what the audio
	// thread last saw instead of holding half-staged values. Legacy dfxpSet*
	// calls also write directly into running effects, unsafe from the UI
	// thread.
	int midi;
	int bypass = value == 0;
	auto *handle = (dfxpHdlType *)dfxp_handle_;
	if (!handle || !(value >= 0 && value <= 10) ||
	    qntRToICalc(handle->real_to_midi_qnt_hdl, value / 10.0f, &midi) != OKAY)
		return(NOT_OKAY);
	if (dfxp_SessionWriteIntegerValue(dfxp_handle_, button, bypass) != OKAY ||
	    dfxp_SessionWriteIntegerValue(dfxp_handle_, knob, midi) != OKAY)
		return(NOT_OKAY);
	section->value = value / 10.0f;
	section->bypass = bypass;
	// Defer communication with the engine until the audio thread
	// can apply the changes without blocking.
	update_effects_.store(true, std::memory_order_release);
	return(OKAY);
}

void DfxDspPrivate::setEffectValue(DfxDsp::Effect effect, float value)
{
	std::lock_guard<std::mutex> lock(eq_control_mutex_);
	setEffectValueUnlocked(effect, value);
}

/* Real-time-safe effect setter. Returns false and leaves the engine
 * untouched when eq_control_mutex_ is busy OR the underlying registry
 * write fails, so the caller can defer and retry on the next audio buffer
 * (the processTimer contract). */
bool DfxDspPrivate::trySetEffectValue(DfxDsp::Effect effect, float value)
{
	std::unique_lock<std::mutex> lock(eq_control_mutex_, std::try_to_lock);
	if (!lock.owns_lock())
		return false;
	return setEffectValueUnlocked(effect, value) == OKAY;
}

unsigned long DfxDspPrivate::getTotalAudioProcessedTime()
{
	unsigned long value;

	dfxpGetTotalAudioProcessedTime(dfxp_handle_, &value);

	return value;
}

void DfxDspPrivate::resetTotalAudioProcessedTime()
{
	dfxpSetTotalAudioProcessedTime(dfxp_handle_, 0);
}

/*
 * 
 */
int DfxDspPrivate::dfxpFreeAll()
{
	struct dfxpHdlType *cast_handle;

	cast_handle = (struct dfxpHdlType *)(dfxp_handle_);

	if (cast_handle == NULL)
		return(OKAY);

	/* Free all the midi_to_dsp qnt handles */
	if (cast_handle->midi_to_dsp.fidelity_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.fidelity_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.spaciousness_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.spaciousness_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.ambience_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.ambience_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.dynamic_boost_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.dynamic_boost_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.bass_boost_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.bass_boost_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Fixed Aural Activation Specific */
	if (cast_handle->midi_to_dsp.aural_filter_gain_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.aural_filter_gain_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.aural_filter_a1_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.aural_filter_a1_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.aural_filter_a0_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.aural_filter_a0_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Fixed Reverb Specific */
	if (cast_handle->midi_to_dsp.room_size_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.room_size_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.damping_bandwidth_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.damping_bandwidth_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.rolloff_bandwidth_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.rolloff_bandwidth_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.motion_rate_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.motion_rate_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.motion_depth_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.motion_depth_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.screen_lex_main_knob3_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.screen_lex_main_knob3_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.screen_lex_main_knob4_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.screen_lex_main_knob4_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Fixed Optimizer Specific */
	if (cast_handle->midi_to_dsp.release_time_beta_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.release_time_beta_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.screen_opt_main_knob3_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.screen_opt_main_knob3_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Fixed Widener Specific */
	if (cast_handle->midi_to_dsp.dispersion_delay_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.dispersion_delay_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.wid_filter_gain_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.wid_filter_gain_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.wid_filter_a1_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.wid_filter_a1_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_dsp.wid_filter_a0_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.wid_filter_a0_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Delay specific */
	if (cast_handle->midi_to_dsp.dly_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_dsp.dly_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Free all the other qnt handles */
	if (cast_handle->real_to_midi_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->real_to_midi_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->midi_to_real_qnt_hdl != NULL)
	{
		if (qntFreeUp(&(cast_handle->midi_to_real_qnt_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Free the com handles */
	if (cast_handle->com_hdl_front != NULL)
	{
		if (comFreeUp(&(cast_handle->com_hdl_front)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->com_hdl_rear != NULL)
	{
		if (comFreeUp(&(cast_handle->com_hdl_rear)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->com_hdl_side != NULL)
	{
		if (comFreeUp(&(cast_handle->com_hdl_side)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->com_hdl_center != NULL)
	{
		if (comFreeUp(&(cast_handle->com_hdl_center)) != OKAY)
			return(NOT_OKAY);
	}

	if (cast_handle->com_hdl_subwoofer != NULL)
	{
		if (comFreeUp(&(cast_handle->com_hdl_subwoofer)) != OKAY)
			return(NOT_OKAY);
	}

	// Free EQ handle
	if (cast_handle->eq.audio_eq != NULL)
		GraphicEqFreeUp(&cast_handle->eq.audio_eq);
	if (cast_handle->eq.graphicEq_hdl != NULL)
	{
		if (GraphicEqFreeUp(&(cast_handle->eq.graphicEq_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	// Free SurroundSyn handle
	if (cast_handle->SurroundSyn_hdl != NULL)
	{
		if (SurroundSynFreeUp(&(cast_handle->SurroundSyn_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Free the spectrum handle */
	if (cast_handle->spectrum.spectrum_hdl != NULL)
	{
		if (spectrumFreeUp(&(cast_handle->spectrum.spectrum_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Free the binauralSyn handle */
	if (cast_handle->BinauralSyn_hdl != NULL)
	{
		if (BinauralSynFreeUp(&(cast_handle->BinauralSyn_hdl)) != OKAY)
			return(NOT_OKAY);
	}

	/* Free shared memory library */
	if (cast_handle->hp_sharedUtil != NULL)
	{
		if (dfxSharedUtilFreeUp(&(cast_handle->hp_sharedUtil)) != OKAY)
			return(NOT_OKAY);
	}

	return(OKAY);
}

void DfxDspPrivate::getSpectrumBandValues(float* rp_band_values, int i_array_size)
{
    if (rp_band_values == NULL || i_array_size <= 0)
        return;

    // A disconnected graph may not get another callback for a long time.
    if (reset_history_.load(std::memory_order_acquire) ||
        dfxpSpectrumGetBandValues(dfxp_handle_, rp_band_values, i_array_size) != OKAY)
    {
        for (int index = 0; index < i_array_size; index++)
            rp_band_values[index] = 0.0f;
    }
}
