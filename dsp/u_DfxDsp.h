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
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include "AudioPassthru.h"
#include "codedefs.h"
#include "DfxDsp.h"
#include "pt_defs.h"
#include "slout.h"

struct DfxPresetSnapshot {
	PT_HANDLE *vals;
};

struct dfxg_section_type {
	// A fresh engine may save before a preset has populated its controls.
	realtype value = 0;
	int fader_x_center;
	int bypass = IS_TRUE;
	PT_HANDLE *fader_loc_to_rval_qnt;
	PT_HANDLE *rval_to_fader_loc_qnt;
};

/*
* Information which is product specific.  In other words,
* this info is different for DFX products vs. MP3 Remix products.
*/
struct dfxg_product_specific_info_type {
	realtype full_version; 	                            /* Full Product version (7.2003) */
	int major_version; 	                               /* Major version number (ex. 7) */
	wchar_t wcp_registry_product_name[PT_MAX_GENERIC_STRLEN];  /* Product Name as used in the registry */
	wchar_t wcp_displayed_product_name[PT_MAX_GENERIC_STRLEN]; /* Product Name as displayed to the user */
};



/*
* Information specific to the particular vendor type.  Most of these settings come
* in as parameters to dfxgInit() however some are inferred by those parameters.
*/
struct dfxg_vendor_specific_info_type {
	int vendor_code;
	int subvendor_code;
	int allow_close;
	int i_freemium_version;
	int display_close_dialog;
	long splash_display_frequency_secs;
	int remix_capabilities;
	int standalone_mode;
	int allow_recording;
	int oem_build;
};

class CDerivedSlout1 : public CSlout {
public:
	int Display(int, char *);
	int Error(int, char *);

	int Display_Wide(int, wchar_t *);
	int Error_Wide(int, wchar_t *);

	PT_HANDLE *hp_dfxg;
};

class DfxDspPrivate
{
public:
	DfxDspPrivate();
	~DfxDspPrivate();
	int processAudio(short int *si_input_samples, short int *si_output_samples, int i_num_sample_sets, int i_check_for_duplicate_buffers);
	int setSignalFormat(int i_bps, int i_nch, int i_srate, int i_valid_bits);
	void resetAudioHistory();
	void advanceSilence(int frames);
	void setSpectrumEnabled(bool enabled);
	int loadPreset(std::wstring preset_file_full_path);
	DfxPresetSnapshot *prefetchPreset(const std::wstring &preset_file_full_path);
	void freePresetSnapshot(DfxPresetSnapshot *snapshot);
	int applyPreset(DfxPresetSnapshot *snapshot);
	int tryApplyPreset(DfxPresetSnapshot *snapshot,
			   const std::atomic<unsigned long> *epoch = nullptr,
			   unsigned long expected_epoch = 0);
	int savePreset(std::wstring preset_name, std::wstring preset_file_full_path);
	int exportPreset(std::wstring preset_source_file_full_path, std::wstring preset_name, std::wstring preset_export_path);
	int resetEQ();
	void eqOn(bool on);
	int getNumEqBands();
	float getBalance();
	void setBalance(float gain_db);
	float getNormalization();
	void setNormalization(float gain_db);
	float getVolumeLeveling();
	void setVolumeLeveling(float gain_db);
	float getMasterGain();
	void setMasterGain(float gain_db);
	float getFilterQ();
	void setFilterQ(float q_multiplier);
	void setNumBands(int num_bands);
    float getEqBandFrequency(int band_num);
    void setEqBandFrequency(int band_num, float freq);
    void getEqBandFrequencyRange(int band_num, float* min_freq, float* max_freq);
	float getEqBandBoostCut(int band_num);
	void setEqBandBoostCut(int band_num, float boost);
	void powerOn(bool on);
	bool tryPowerOn(bool on);
	bool isPowerOn();
	float getEffectValue(DfxDsp::Effect effect);
	void setEffectValue(DfxDsp::Effect effect, float value);
	bool trySetEffectValue(DfxDsp::Effect effect, float value);
	DfxPreset getPresetInfo(std::wstring preset_file_full_path);
	int getPresetInfo(std::wstring preset_file_full_path, DfxPreset *out);
	unsigned long getTotalAudioProcessedTime();
	void resetTotalAudioProcessedTime();
    void getSpectrumBandValues(float* rp_band_values, int i_array_size);

	/* Written once by ~DfxDspPrivate() (release) and read on the audio
	 * thread by DfxDsp::processAudio()/setSignalFormat() (acquire), so the
	 * flag is never a data race and a true read synchronises-with the
	 * teardown store. This orders visibility only; the caller must still
	 * not run the audio callback concurrently with destruction. */
	std::atomic<bool> being_destroyed_{false};
private:
	friend class DfxDsp;
	std::atomic<bool> reset_history_{false};
	int skipped_frames_ = 0; // owned by the audio thread
	bool refresh_audio_eq_ = true; // owned by the audio thread
	int timer_fail_streak_ = 0; // owned by the audio thread
	int timer_defer_ = 0; // owned by the audio thread: buffers to skip retries
	void processTimer();
	int eqUpdateFromRegistry();
	int getStateInfoFromVals(PT_HANDLE *hp_vals, bool b_include_eq = true);
	int getGraphicEqInfoFromVals(PT_HANDLE *hp_vals);
	int createValsFromStateInfo(wchar_t *preset_name, PT_HANDLE **hpp_vals);

	/* Control-mutation bodies that run with eq_control_mutex_ already
	 * held by the caller: the blocking public wrapper, the matching
	 * try* variant, or tryApplyPreset's single locked region. They must
	 * never take the lock themselves, so the real-time audio callback
	 * can apply a whole preset without any nested acquisition. */
	void powerOnUnlocked(bool on);
	int setEffectValueUnlocked(DfxDsp::Effect effect, float value);
	int getStateInfoFromValsUnlocked(PT_HANDLE *hp_vals, bool b_include_eq = true);
	int applyPresetLocked(DfxPresetSnapshot *snapshot);
	int setEqBandFrequencyUnlocked(int band_num, float freq);
	int setEqBandBoostCutUnlocked(int band_num, float boost);

	// DfxDspPrivate.cpp
	int dfxpFreeAll();

	// DfxDspRegistry.cpp
	int writeRegistrySessionLongValue(long l_value, wchar_t *wcp_key_name);

	// DfxDspEq.cpp
	int eqSetProcessingOn(int i_storage_type, int i_on);
	int eqGetProcessingOn(int i_storage_type, int *ip_on);

	// Handles
	int *dfxp_handle_;
	int *preset_list_handle_;
	int *midi_to_rval_qnt_handle_; // Midi to Real Value
	int *rval_to_midi_qnt_handle_; // and visa versa QNT handles

	CDerivedSlout1 *slout1_;

	// Section specific information
	struct dfxg_section_type fidelity_;
	struct dfxg_section_type ambience_;
	struct dfxg_section_type surround_;
	struct dfxg_section_type dynamic_boost_;
	struct dfxg_section_type bass_boost_;

	/* The GUI thread updates EQ gains in memory and in the registry; the
	 * audio thread polls the registry in processTimer(). Serialize both so
	 * a poll cannot observe the in-between state and revert a fresh gain. */
	std::mutex eq_control_mutex_;
	std::atomic<bool> update_from_registry_{true};
	std::atomic<bool> update_effects_{false};
	bool reset_on_power_change_ = false;
	int headphone_on_ = IS_FALSE;
	int music_mode_ = 2; /* DFX_UI_MUSIC_MODE_MUSIC2 */

	struct dfxg_vendor_specific_info_type vendor_specific_;
	struct dfxg_product_specific_info_type product_specific_;

	int eq_processing_on_;
};

