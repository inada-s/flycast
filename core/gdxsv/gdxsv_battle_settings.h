// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

class GdxsvBattleSettings {
   public:
	// On the emulation thread, between SH4 runs.
	void Update(bool in_battle);
	void Reset();
	bool Pending(bool in_battle) const;

   private:
	bool Pin();
	void Restore();

	bool active_ = false;
	bool dynarec_ = true;
	int sh4_clock_ = 200;
	bool dsp_ = false;
	int skip_frame_ = 0;
};
