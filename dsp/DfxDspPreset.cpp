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
#include "u_DfxDsp.h"
#include "vals.h"
#include "qnt.h"
#include "ptutil/dfxp/u_dfxp.h"

#include <new>

/* Vals indexes */
#define DFXG_VALS_FIDELITY_INDEX                 0
#define DFXG_VALS_SURROUND_INDEX                 1
#define DFXG_VALS_AMBIENCE_INDEX                 3
#define DFXG_VALS_DYNAMIC_BOOST_INDEX            4
#define DFXG_VALS_BASS_BOOST_INDEX               5

/* App Depend vals info */
#define DFXG_VALS_NUM_APP_DEPEND_INTS            7
#define DFXG_VALS_APP_DEPEND_FIDELITY_INDEX      0
#define DFXG_VALS_APP_DEPEND_SURROUND_INDEX      1
#define DFXG_VALS_APP_DEPEND_AMBIENCE_INDEX      2
#define DFXG_VALS_APP_DEPEND_DYNAMIC_BOOST_INDEX 3
#define DFXG_VALS_APP_DEPEND_BASS_BOOST_INDEX    4
#define DFXG_VALS_APP_DEPEND_HEADPHONE_INDEX     5
#define DFXG_VALS_APP_DEPEND_MUSIC_MODE_INDEX    6

/*
* The different modes for music processing
*/
#define DFX_UI_MUSIC_MODE_MUSIC1      1
#define DFX_UI_MUSIC_MODE_MUSIC2      2
#define DFX_UI_MUSIC_MODE_SPEECH      3

/*
 * Version of the vals files to be written.
 *
 *  PRE DFX 12: VALS VERSION = 7.0
 *  DFX 12: VALS VERSION = 9.0
 */
#define DFXG_VALS_FILE_VERSION        9.0

/*
* Modeled after dfxg_LoadPreset() in dfxgPreset.cpp.
*/
int DfxDspPrivate::loadPreset(std::wstring preset_file_full_path)
{
	//	int exists;
	PT_HANDLE *new_vals_hdl = NULL;
	//	int legal_free_preset;
	//	int is_factory_preset;

	/* Read the file */
	if (valsRead(&preset_file_full_path[0], IS_FALSE, NULL, &new_vals_hdl) != OKAY)
		return(NOT_OKAY);

	/* Store the vals settings into the global state info */
	if (getStateInfoFromVals(new_vals_hdl, true) != OKAY)
	{
		valsFreeUp(&new_vals_hdl);
		return(NOT_OKAY);
	}

	/* Store the preset num in the registry */
	// SHOULD LET JUCE REMEMBER CURRENT PRESET SELECTION
	//if (writeRegistrySessionLongValue((long)i_prelst_index, DFXG_REGISTRY_CURRENT_PRESET_NUM_WIDE) != OKAY)
	//return(NOT_OKAY);

	/* Store the new clean preset settigns */
	//if (dfxg_PresetStoreCleanSettings(hp_dfxg) != OKAY)
	//return(NOT_OKAY);

	/* Check if the preset is dirty (It should not be dirty at this point) */
	//if (dfxg_PresetCalcAndSetDirtyFlag(hp_dfxg) != OKAY)
	//return(NOT_OKAY);

	/*setEffectValue(DfxDsp::Effect::Fidelity, fidelity_.value*10.0f);
	setEffectValue(DfxDsp::Effect::Ambience, ambience_.value*10.0f);
	setEffectValue(DfxDsp::Effect::Surround, surround_.value*10.0f);
	setEffectValue(DfxDsp::Effect::DynamicBoost, dynamic_boost_.value*10.0f);
	setEffectValue(DfxDsp::Effect::Bass, bass_boost_.value*10.0f);*/

	/* Free the vals handle */
	if (valsFreeUp(&new_vals_hdl) != OKAY)
		return(NOT_OKAY);

	return(OKAY);
}

/*
* Prefetch a .fac preset on a caller (GUI/startup) thread: reads and
* parses the file into an immutable vals handle that the real-time path
* can install without touching the filesystem (issue #46). Returns NULL
* when the file cannot be opened or parsed; the caller owns the result
* and releases it with freePresetSnapshot().
*/
DfxPresetSnapshot *DfxDspPrivate::prefetchPreset(const std::wstring &preset_file_full_path)
{
	PT_HANDLE *new_vals_hdl = NULL;
	std::wstring local_path(preset_file_full_path);

	/* valsRead() only reads the path, but it takes a non-const buffer,
	 * so work on a copy. */
	if (valsRead(&local_path[0], IS_FALSE, NULL, &new_vals_hdl) != OKAY)
		return(NULL);

	DfxPresetSnapshot *snapshot = new (std::nothrow) DfxPresetSnapshot;
	if (snapshot == NULL)
	{
		valsFreeUp(&new_vals_hdl);
		return(NULL);
	}
	snapshot->vals = new_vals_hdl;
	return(snapshot);
}

void DfxDspPrivate::freePresetSnapshot(DfxPresetSnapshot *snapshot)
{
	if (snapshot == NULL)
		return;
	valsFreeUp(&snapshot->vals);
	delete snapshot;
}

/*
* Install an already-parsed preset snapshot (from prefetchPreset()).
* Caller must hold eq_control_mutex_. Returns OKAY or -1; never touches
* the preset file. The propagation below and getStateInfoFromValsUnlocked()
* still write the loaded effect/EQ values to the registry through
* regCreateKey_Wide(), because processTimer() polls the same registry keys
* (eqUpdateFromRegistry / dfxpEqGetBandBoostCut_FromRegistry) and would
* otherwise revert the freshly installed preset values. Issue #45: on the
* RT audio thread those writes update the shim's lock-free mirror and are
* persisted asynchronously by the shim flusher (src/shims/reg_linux.cpp),
* so this locked region performs no file I/O; the in-memory propagation
* order and values are unchanged.
*/
int DfxDspPrivate::applyPresetLocked(DfxPresetSnapshot *snapshot)
{
	int effect;
	int band;
	int num_eq_bands;
	float value;

	if (snapshot == NULL || snapshot->vals == NULL)
		return(-1);

	/* Store the vals settings into the global state info */
	if (getStateInfoFromValsUnlocked(snapshot->vals, true) != OKAY)
		return(-1);

	/* Propagate the loaded state exactly like fxpw.cpp's push_preset()
	 * does after loadPreset(): rescale each effect, then re-assert every
	 * EQ band. The lock is already held, so these run through the
	 * *_Unlocked bodies. */
	for (effect = 0; effect < DfxDsp::Effect::NumEffects; effect++)
	{
		value = getEffectValue(static_cast<DfxDsp::Effect>(effect));
		setEffectValueUnlocked(static_cast<DfxDsp::Effect>(effect), value * 10);
	}

	num_eq_bands = getNumEqBands();
	for (band = 0; band < num_eq_bands; band++)
	{
		setEqBandFrequencyUnlocked(band, getEqBandFrequency(band));
		setEqBandBoostCutUnlocked(band, getEqBandBoostCut(band));
	}

	return(OKAY);
}

/*
* Blocking preset apply from a parsed snapshot (caller-thread path, e.g.
* fxpw_load_preset). Waits for the control lock like the other GUI-side
* setters; frees nothing -- the caller still owns the snapshot.
*/
int DfxDspPrivate::applyPreset(DfxPresetSnapshot *snapshot)
{
	if (snapshot == NULL || snapshot->vals == NULL)
		return(-1);

	std::lock_guard<std::mutex> lock(eq_control_mutex_);
	return applyPresetLocked(snapshot);
}

/*
* Real-time-safe preset install from a prefetched snapshot. Takes
* eq_control_mutex_ once, by try-lock, so the audio callback never waits
* for a GUI-side control update (the processTimer contract), and performs
* no file read or parse: the .fac was read by prefetchPreset() on the
* caller thread. Returns OKAY when applied, 1 when the control lock was
* busy and the caller should defer with the same snapshot, 2 when the
* request was superseded (expected_epoch no longer matches *epoch, checked
* after the lock is acquired so a stale in-flight apply cannot overwrite a
* newer request), or -1 when the snapshot is missing/invalid or applying
* it failed; -1 rather than NOT_OKAY keeps the outcomes distinguishable.
* The caller keeps ownership of the snapshot for all return codes.
*/
int DfxDspPrivate::tryApplyPreset(DfxPresetSnapshot *snapshot,
				  const std::atomic<unsigned long> *epoch,
				  unsigned long expected_epoch)
{
	if (snapshot == NULL || snapshot->vals == NULL)
		return(-1);

	/* One try-lock for the whole state change. A GUI-side control
	 * update may hold the lock; the audio callback defers instead of
	 * waiting. */
	std::unique_lock<std::mutex> lock(eq_control_mutex_, std::try_to_lock);
	if (!lock.owns_lock())
		return(1);

	/* The caller bumps the epoch before it takes eq_control_mutex_ to
	 * apply a newer preset, so re-checking it here -- after the lock is
	 * held, before mutating anything -- rejects a snapshot that was
	 * captured before that newer request. */
	if (epoch != NULL &&
	    epoch->load(std::memory_order_acquire) != expected_epoch)
		return(2);

	return applyPresetLocked(snapshot);
}

int DfxDspPrivate::savePreset(std::wstring preset_name, std::wstring preset_file_full_path)
{
	PT_HANDLE *vals_hdl = NULL;

	/* valsSetGraphicEq() copies all bands one at a time. Take the same
	 * control lock used by setters and registry polling so an immediate
	 * save captures one coherent EQ state instead of a mixture of a slider
	 * update and an audio-thread poll. The vals handle owns a deep copy, so
	 * the slower file write can happen after releasing the lock. */
	{
		std::lock_guard<std::mutex> lock(eq_control_mutex_);
		if (createValsFromStateInfo(&preset_name[0], &vals_hdl) != OKAY)
		{
			valsFreeUp(&vals_hdl);
			return(NOT_OKAY);
		}
	}

	preset_name.append(L".fac");
	if (valsSave(vals_hdl, &preset_file_full_path[0], &preset_name[0]) != OKAY)
	{
		valsFreeUp(&vals_hdl);
		return(NOT_OKAY);
	}

	/* Free the vals handle */
	if (valsFreeUp(&vals_hdl) != OKAY)
		return(NOT_OKAY);

	return(OKAY);
}

int DfxDspPrivate::exportPreset(std::wstring preset_source_file_full_path, std::wstring preset_name, std::wstring preset_export_path)
{
	PT_HANDLE* vals_hdl = NULL;

	if (valsRead(&preset_source_file_full_path[0], IS_FALSE, NULL, &vals_hdl) != OKAY)
		return(NOT_OKAY);

	if (getStateInfoFromVals(vals_hdl, true) != OKAY)
	{
		valsFreeUp(&vals_hdl);
		return(NOT_OKAY);
	}

	preset_name.append(L".fac");
	if (valsSave(vals_hdl, &preset_export_path[0], &preset_name[0]) != OKAY)
	{
		valsFreeUp(&vals_hdl);
		return(NOT_OKAY);
	}

	if (valsFreeUp(&vals_hdl) != OKAY)
		return(NOT_OKAY);

	return(OKAY);
}

/*
* Modeled after dfxg_GetStateInfoFromVals() in dfxgPreset.cpp.
*/
int DfxDspPrivate::getStateInfoFromVals(PT_HANDLE *hp_vals, bool b_include_eq)
{
	std::lock_guard<std::mutex> lock(eq_control_mutex_);
	return getStateInfoFromValsUnlocked(hp_vals, b_include_eq);
}

/*
* Modeled after dfxg_GetStateInfoFromVals() in dfxgPreset.cpp.
* Runs with eq_control_mutex_ already held by the caller -- the blocking
* wrapper above or tryApplyPreset's single locked region -- so the RT
* audio callback can apply a whole preset without taking the lock twice.
*/
int DfxDspPrivate::getStateInfoFromValsUnlocked(PT_HANDLE *hp_vals, bool b_include_eq)
{
	int i_value;
	int button_on;
	realtype vals_file_version;
	//	int update_from_registry_active_original_setting;

	if (hp_vals == NULL)
		return(NOT_OKAY);

	/* Temporarily make sure the update from registry timer is off.
	 * Restore it on every exit, including all the early failure returns
	 * below -- otherwise processTimer() (DfxDspPrivate.cpp) stops polling
	 * EQ registry changes until the next DfxDspEq setter. */
	update_from_registry_.store(false, std::memory_order_release);
	struct UpdateFromRegistryGuard
	{
		std::atomic<bool> &flag;
		~UpdateFromRegistryGuard()
		{
			flag.store(true, std::memory_order_release);
		}
	} update_from_registry_guard{ update_from_registry_ };

	/* Get the vals file version */
	if (valsGetFileVersion(hp_vals, &vals_file_version) != OKAY)
		return(NOT_OKAY);

	/* Set the fidelity information */
	if (valsGetAppDependentInt(hp_vals, DFXG_VALS_APP_DEPEND_FIDELITY_INDEX, &(button_on)) != OKAY)
		return(NOT_OKAY);

	fidelity_.bypass = !(button_on);

	if (valsGetMainParamValue(hp_vals, DFXG_VALS_FIDELITY_INDEX, &i_value) != OKAY)
		return(NOT_OKAY);

	if (qntIToRCalc(midi_to_rval_qnt_handle_, i_value, &(fidelity_.value)) != OKAY)
		return(NOT_OKAY);

	/* Set the ambience information */
	if (valsGetAppDependentInt(hp_vals, DFXG_VALS_APP_DEPEND_AMBIENCE_INDEX, &(button_on)) != OKAY)
		return(NOT_OKAY);

	ambience_.bypass = !(button_on);

	if (valsGetMainParamValue(hp_vals, DFXG_VALS_AMBIENCE_INDEX, &i_value) != OKAY)
		return(NOT_OKAY);

	if (qntIToRCalc(midi_to_rval_qnt_handle_, i_value, &(ambience_.value)) != OKAY)
		return(NOT_OKAY);

	/* Set the surround information */
	if (valsGetAppDependentInt(hp_vals, DFXG_VALS_APP_DEPEND_SURROUND_INDEX, &(button_on)) != OKAY)
		return(NOT_OKAY);

	surround_.bypass = !(button_on);

	if (valsGetMainParamValue(hp_vals, DFXG_VALS_SURROUND_INDEX, &i_value) != OKAY)
		return(NOT_OKAY);

	if (qntIToRCalc(midi_to_rval_qnt_handle_, i_value, &(surround_.value)) != OKAY)
		return(NOT_OKAY);

	/* Set the dynamic_boost information */
	if (valsGetAppDependentInt(hp_vals, DFXG_VALS_APP_DEPEND_DYNAMIC_BOOST_INDEX, &(button_on)) != OKAY)
		return(NOT_OKAY);

	dynamic_boost_.bypass = !(button_on);

	if (valsGetMainParamValue(hp_vals, DFXG_VALS_DYNAMIC_BOOST_INDEX, &i_value) != OKAY)
		return(NOT_OKAY);

	if (qntIToRCalc(midi_to_rval_qnt_handle_, i_value, &(dynamic_boost_.value)) != OKAY)
		return(NOT_OKAY);

	/* Set the bass_boost information */
	if (vals_file_version < 3.0)
	{
		button_on = IS_TRUE;
		i_value = 0;
	}
	else
	{
		if (valsGetAppDependentInt(hp_vals, DFXG_VALS_APP_DEPEND_BASS_BOOST_INDEX, &(button_on)) != OKAY)
			return(NOT_OKAY);

		bass_boost_.bypass = !(button_on);

		if (valsGetMainParamValue(hp_vals, DFXG_VALS_BASS_BOOST_INDEX, &i_value) != OKAY)
			return(NOT_OKAY);

		if (qntIToRCalc(midi_to_rval_qnt_handle_, i_value, &(bass_boost_.value)) != OKAY)
			return(NOT_OKAY);
	}

	/* Set the headphone information */
	if (vals_file_version < 4.0)
	{
		headphone_on_ = IS_FALSE;
	}
	else
	{
		if (valsGetAppDependentInt(hp_vals, DFXG_VALS_APP_DEPEND_HEADPHONE_INDEX, &(headphone_on_)) != OKAY)
			return(NOT_OKAY);
	}

	/*
	* Set the music information
	*
	* NOTE: As of DFX Version 13, we only allow music mode 2.
	*
	*/
	music_mode_ = DFX_UI_MUSIC_MODE_MUSIC2;

	/* Communicate the changes to the DSP processing module */
	/*
	if (dfxg_CommunicateAll(hp_dfxg) != OKAY)
	{
	cast_handle->timers.update_from_registry.active = update_from_registry_active_original_setting;
	return(NOT_OKAY);
	}
	*/
	if (b_include_eq)
	{
		/* Get the EQ settings from the preset */
		if (getGraphicEqInfoFromVals(hp_vals) != OKAY)
			return(NOT_OKAY);
	}

	/* update_from_registry_ is restored by update_from_registry_guard. */
	return(OKAY);
}

int DfxDspPrivate::createValsFromStateInfo(wchar_t *preset_name, PT_HANDLE **hpp_vals)
{
	int midi_value;
	PT_HANDLE *hp_graphicEq;
	int i_eq_on;

	if (hpp_vals == NULL)
		return(NOT_OKAY);

	/* Reset the out-param before anything can fail so the guard below never
	 * touches a caller-supplied handle. */
	*hpp_vals = NULL;

	/* Own the half-built handle: every failure return below frees it and
	 * leaves *hpp_vals == NULL, so callers cannot leak it. valsFreeUp()
	 * is a no-op on a NULL handle. */
	struct ValsHandleGuard
	{
		PT_HANDLE **hpp_vals;
		bool keep = false;
		~ValsHandleGuard()
		{
			if (!keep && *hpp_vals != NULL)
				valsFreeUp(hpp_vals);
		}
	} vals_guard{ hpp_vals };

	/* Create the vals handle */
	if (valsInit(hpp_vals, slout1_, 1, DFXG_VALS_FILE_VERSION, IS_FALSE) != OKAY)
		return(NOT_OKAY);

	if (valsInitAppDependentInfo(*hpp_vals, DFXG_VALS_NUM_APP_DEPEND_INTS, 0, 0) != OKAY)
		return(NOT_OKAY);

	if (valsSetComment(*hpp_vals, preset_name) != OKAY)
		return(NOT_OKAY);

	/* Get the eq handle */
	if (dfxpEqGetGraphicEqHdl(dfxp_handle_, &hp_graphicEq) != OKAY)
		return(NOT_OKAY);
	if (dfxpEqGetProcessingOn(dfxp_handle_, DFXP_STORAGE_TYPE_REGISTRY, &i_eq_on) != OKAY)
		return(NOT_OKAY);
	if (valsSetGraphicEq(*hpp_vals, hp_graphicEq, i_eq_on) != OKAY)
		return(NOT_OKAY);

	/* Set the fidelity information */
	if (valsSetAppDependentInt(*hpp_vals, DFXG_VALS_APP_DEPEND_FIDELITY_INDEX,
		!(fidelity_.bypass)) != OKAY)
		return(NOT_OKAY);

	if (qntRToICalc(rval_to_midi_qnt_handle_, fidelity_.value, &midi_value) != OKAY)
		return(NOT_OKAY);

	if (valsSetMainParamValue(*hpp_vals, DFXG_VALS_FIDELITY_INDEX, midi_value) != OKAY)
		return(NOT_OKAY);

	/* Set the ambience information */
	if (valsSetAppDependentInt(*hpp_vals, DFXG_VALS_APP_DEPEND_AMBIENCE_INDEX,
		!(ambience_.bypass)) != OKAY)
		return(NOT_OKAY);

	if (qntRToICalc(rval_to_midi_qnt_handle_, ambience_.value, &midi_value) != OKAY)
		return(NOT_OKAY);

	if (valsSetMainParamValue(*hpp_vals, DFXG_VALS_AMBIENCE_INDEX, midi_value) != OKAY)
		return(NOT_OKAY);

	/* Set the surround information */
	if (valsSetAppDependentInt(*hpp_vals, DFXG_VALS_APP_DEPEND_SURROUND_INDEX,
		!(surround_.bypass)) != OKAY)
		return(NOT_OKAY);

	if (qntRToICalc(rval_to_midi_qnt_handle_, surround_.value, &midi_value) != OKAY)
		return(NOT_OKAY);

	if (valsSetMainParamValue(*hpp_vals, DFXG_VALS_SURROUND_INDEX, midi_value) != OKAY)
		return(NOT_OKAY);

	/* Set the dynamic_boost information */
	if (valsSetAppDependentInt(*hpp_vals, DFXG_VALS_APP_DEPEND_DYNAMIC_BOOST_INDEX,
		!(dynamic_boost_.bypass)) != OKAY)
		return(NOT_OKAY);

	if (qntRToICalc(rval_to_midi_qnt_handle_, dynamic_boost_.value, &midi_value) != OKAY)
		return(NOT_OKAY);

	if (valsSetMainParamValue(*hpp_vals, DFXG_VALS_DYNAMIC_BOOST_INDEX, midi_value) != OKAY)
		return(NOT_OKAY);

	/* Set the bass_boost information */
	if (valsSetAppDependentInt(*hpp_vals, DFXG_VALS_APP_DEPEND_BASS_BOOST_INDEX,
		!(bass_boost_.bypass)) != OKAY)
		return(NOT_OKAY);

	if (qntRToICalc(rval_to_midi_qnt_handle_, bass_boost_.value, &midi_value) != OKAY)
		return(NOT_OKAY);

	if (valsSetMainParamValue(*hpp_vals, DFXG_VALS_BASS_BOOST_INDEX, midi_value) != OKAY)
		return(NOT_OKAY);

	/* Set the headphone information */
	if (valsSetAppDependentInt(*hpp_vals, DFXG_VALS_APP_DEPEND_HEADPHONE_INDEX,
		headphone_on_) != OKAY)
		return(NOT_OKAY);

	/* Set the music mode */
	if (valsSetAppDependentInt(*hpp_vals, DFXG_VALS_APP_DEPEND_MUSIC_MODE_INDEX,
		music_mode_) != OKAY)
		return(NOT_OKAY);

	/* Success: hand the fully built handle to the caller. */
	vals_guard.keep = true;

	return(OKAY);
}

DfxPreset DfxDspPrivate::getPresetInfo(std::wstring preset_file_full_path)
{
	DfxPreset dfx_preset;
	PT_HANDLE *vals_hdl = NULL;
	wchar_t *wcp_comment = NULL;

	dfx_preset.full_path = preset_file_full_path;

	// Read the file
	if (valsRead(&preset_file_full_path[0], IS_FALSE, NULL, &vals_hdl) != OKAY)
		return dfx_preset;

	if (vals_hdl == NULL)
		return dfx_preset;

	/* Get the comment */
	if (valsGetComment(vals_hdl, &wcp_comment) == OKAY && wcp_comment != NULL)
	{
		dfx_preset.name = wcp_comment;
		//swprintf(wcp_line_str, L"%ls", wcp_comment);
	}

	// Free up the vals handle 
	valsFreeUp(&vals_hdl);

	return dfx_preset;

}

/*
int dfxg_DlgPresetInit(PT_HANDLE *hp_dfxg, HWND hDlg)
{
int num_presets;
int index;
int preset_exists;
wchar_t wcp_fullpath[PT_MAX_PATH_STRLEN];
wchar_t *wcp_comment;
PT_HANDLE *vals_hdl;
wchar_t wcp_line_str[PT_MAX_GENERIC_STRLEN];
int i_current_preset_listbox_num;
int i_current_prelst_index;
wchar_t wcp_preset_name[PT_MAX_GENERIC_STRLEN];

// Store that the dialog is up
cast_handle->dialog_info.up_general = (cast_handle->dialog_info.up_general) | DFXG_DIALOG_GENERAL_PRESET;
cast_handle->dialog_info.hwndDlgPreset = hDlg;

// Store the current settings in the special system cache so they can be restored on cancel
if (dfxg_PresetGetCurrentPresetName(hp_dfxg, wcp_preset_name) != OKAY)
return(NOT_OKAY);
if (dfxg_CreateValsFromStateInfo(hp_dfxg, wcp_preset_name, &(cast_handle->dialog_info.preset_dlg_info.hp_vals_pre_select)) != OKAY)
return(NOT_OKAY);

num_presets = 0;

cast_handle->dialog_info.preset_dlg_info.i_initial_prelst_index = -1;

// Build the list of preset
for (index = 0; index < PRELST_MAX_USER_PRESET_INDEX; index++)
{
// Check if this preset exists
if (prelstGetExists(cast_handle->preset_info.prelst_hdl, index, &preset_exists) != OKAY)
return(NOT_OKAY);

if (preset_exists)
{
// Construct the fullpath to the file
if (prelstConstructFullpath(cast_handle->preset_info.prelst_hdl, index, wcp_fullpath) != OKAY)
return(NOT_OKAY);

// Read the file
if (valsRead(wcp_fullpath, cast_handle->trace.mode, cast_handle->slout1, &vals_hdl) != OKAY)
return(NOT_OKAY);

if (vals_hdl == NULL)
return(NOT_OKAY);

// Get the comment
if (valsGetComment(vals_hdl, &wcp_comment) != OKAY)
return(NOT_OKAY);
if (wcp_comment == NULL)
return(NOT_OKAY);

// Construct the line
//	      swprintf(wcp_line_str, L"(%d) %ls", index + 1, wcp_comment);
swprintf(wcp_line_str, L"%ls", wcp_comment);

SendDlgItemMessage(hDlg, IDC_PRESET_LIST, LB_ADDSTRING,
0, (LPARAM)(LPSTR)wcp_line_str);
num_presets++;

// Free up the vals handle
if (valsFreeUp(&vals_hdl) != OKAY)
return(NOT_OKAY);
}
}

// Read what the current preset number is and use that as the default
if (dfxg_PresetGetCurrentPrelstIndex(hp_dfxg, &i_current_prelst_index) != OKAY)
return(NOT_OKAY);

// Make sure the specified current preset exists
if (prelstGetExists(cast_handle->preset_info.prelst_hdl, i_current_prelst_index, &preset_exists) != OKAY)
return(NOT_OKAY);

if (preset_exists)
{
if (prelstCalcRealToListNum(cast_handle->preset_info.prelst_hdl, i_current_prelst_index,
&i_current_preset_listbox_num) != OKAY)
return(NOT_OKAY);

cast_handle->dialog_info.preset_dlg_info.i_initial_prelst_index = i_current_prelst_index;
}
else
{
i_current_preset_listbox_num = -1; // No selection
}

// Set the default selection
SendDlgItemMessage(hDlg, IDC_PRESET_LIST, LB_SETCURSEL, i_current_preset_listbox_num, 0);

// Based on the current selection enable or disable the delete button
if (dfxg_DlgPresetSetDeleteEnabling(hp_dfxg, hDlg) != OKAY)
return(NOT_OKAY);

return(OKAY);
}
*/

/*
int DfxDsp::initPresets(std::wstring facotryPresetDirectoryFullPath, std::wstring userPresetDirectoryFullPath, std::wstring systemPresetDirectoryFullPath)
{
struct dfxgHdlType *cast_handle;

cast_handle = (struct dfxgHdlType *)(hp_dfxg);

if (cast_handle == NULL)
return(OKAY);

int i_current_prelst_index;
int preset_exists;
int i_success;


// Create the path to the special system preset dir and create the folder if it does not exist
if (fileCreateDirectoryAndParents_Wide(&systemPresetDirectoryFullPath[0], &i_success, NULL) != OKAY)
return(NOT_OKAY);

// Initialize the preset list
if (prelstCreate(&preset_handle_,
NULL,
&facotryPresetDirectoryFullPath[0],
&userPresetDirectoryFullPath[0],
DFXG_MIN_USER_PRESET_INDEX,
PRELST_MAX_USER_PRESET_INDEX) != OKAY)
return(NOT_OKAY);

// Read what the current preset number
if (dfxg_PresetGetCurrentPrelstIndex(hp_dfxg, &i_current_prelst_index) != OKAY)
return(NOT_OKAY);

// Make sure the specified current preset exists
if (prelstGetExists(cast_handle->preset_info.prelst_hdl, i_current_prelst_index, &preset_exists) != OKAY)
return(OKAY);

// If it does not exist , set the current preset to be the default one
if (!preset_exists)
{
if (dfxg_WriteRegistrySessionLongValue(hp_dfxg, (long)DFXG_DEFAULT_PRESET_INDEX, DFXG_REGISTRY_CURRENT_PRESET_NUM_WIDE) != OKAY)
return(NOT_OKAY);
}

// Store the virgin settings of the current preset to be the "clean" cache
if (dfxg_PresetStoreCleanSettings(hp_dfxg) != OKAY)
return(NOT_OKAY);

return(OKAY);
}
*/
