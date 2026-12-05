// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_battle_settings.h"

#include "cfg/option.h"
#include "emulator.h"
#include "hw/sh4/sh4_if.h"
#include "log/Log.h"

namespace {
template <typename T, typename S>
void Save(const config::Option<T>& option, S& saved) {
	saved.value = static_cast<T>(option);
	saved.overridden = option.isOverridden();
}

// An override left in place keeps the option read-only and unsaved in the settings UI.
template <typename T, typename S>
void Load(config::Option<T>& option, const S& saved) {
	if (saved.overridden) {
		option.override(saved.value);
	} else {
		option.reset();
		option.set(saved.value);
	}
}
}  // namespace

void GdxsvBattleSettings::Update(bool in_battle) {
	if (in_battle && !active_) {
		active_ = true;
		Save(config::DynarecEnabled, dynarec_);
		Save(config::Sh4Clock, sh4_clock_);
		Save(config::DSPEnabled, dsp_);
		Save(config::SkipFrame, skip_frame_);
		NOTICE_LOG(COMMON, "battle settings: pinned (dynarec=%d sh4_clock=%d dsp=%d skip_frame=%d)", dynarec_.value, sh4_clock_.value,
				   dsp_.value, skip_frame_.value);
		Pin();
	} else if (!in_battle && active_) {
		Restore();
	} else if (active_ && Pin()) {
		WARN_LOG(COMMON, "battle settings: a setting changed during the battle was set back");
	}
}

void GdxsvBattleSettings::Reset() {
	if (active_) Restore();
}

bool GdxsvBattleSettings::Pin() {
	bool changed = false;
	// Switching the SH4 executor mid-run is not safe, so the battle keeps the one it started with.
	if (config::DynarecEnabled != dynarec_.value) {
		config::DynarecEnabled.override(dynarec_.value);
		changed = true;
	}
	const bool clock_changed = config::Sh4Clock != 200;
	if (clock_changed) {
		config::Sh4Clock.override(200);
		changed = true;
	}
	if (config::DSPEnabled) {
		config::DSPEnabled.override(false);
		changed = true;
	}
	if (config::SkipFrame != 0) {
		config::SkipFrame.override(0);
		changed = true;
	}
	if (clock_changed) emu.getSh4Executor()->ResetCache();
	return changed;
}

void GdxsvBattleSettings::Restore() {
	active_ = false;
	const bool clock_changed = config::Sh4Clock != sh4_clock_.value;
	Load(config::DynarecEnabled, dynarec_);
	Load(config::Sh4Clock, sh4_clock_);
	Load(config::DSPEnabled, dsp_);
	Load(config::SkipFrame, skip_frame_);
	if (clock_changed) emu.getSh4Executor()->ResetCache();
	NOTICE_LOG(COMMON, "battle settings: restored");
}

bool GdxsvBattleSettings::Pending(bool in_battle) const {
	if (in_battle != active_) return true;
	return active_ && (config::DynarecEnabled != dynarec_.value || config::Sh4Clock != 200 || config::DSPEnabled || config::SkipFrame != 0);
}
