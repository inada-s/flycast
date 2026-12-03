// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_battle_settings.h"

#include "cfg/option.h"
#include "emulator.h"
#include "hw/sh4/sh4_if.h"
#include "log/Log.h"

void GdxsvBattleSettings::Update(bool in_battle) {
	if (in_battle && !active_) {
		active_ = true;
		dynarec_ = config::DynarecEnabled;
		sh4_clock_ = config::Sh4Clock;
		dsp_ = config::DSPEnabled;
		skip_frame_ = config::SkipFrame;
		NOTICE_LOG(COMMON, "battle settings: pinned (dynarec=%d sh4_clock=%d dsp=%d skip_frame=%d)", dynarec_, sh4_clock_, dsp_,
				   skip_frame_);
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
	if (config::DynarecEnabled != dynarec_) {
		config::DynarecEnabled.override(dynarec_);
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
	const bool clock_changed = config::Sh4Clock != sh4_clock_;
	config::DynarecEnabled.set(dynarec_);
	config::Sh4Clock.set(sh4_clock_);
	config::DSPEnabled.set(dsp_);
	config::SkipFrame.set(skip_frame_);
	if (clock_changed) emu.getSh4Executor()->ResetCache();
	NOTICE_LOG(COMMON, "battle settings: restored");
}

bool GdxsvBattleSettings::Pending(bool in_battle) const {
	if (in_battle != active_) return true;
	return active_ && (config::DynarecEnabled != dynarec_ || config::Sh4Clock != 200 || config::DSPEnabled || config::SkipFrame != 0);
}
