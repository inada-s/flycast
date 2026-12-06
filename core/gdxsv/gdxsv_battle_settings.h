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
	template <typename T>
	struct Saved {
		T value{};
		bool overridden = false;
	};

	bool Pin();
	void Restore();

	bool active_ = false;
	Saved<bool> dynarec_;
	Saved<int> sh4_clock_;
	Saved<bool> dsp_;
	Saved<int> skip_frame_;
};
