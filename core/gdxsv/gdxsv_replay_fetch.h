// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string>
#include <vector>

#include "types.h"

// A replay start's downloads (the slot-99 savestate, a replay URL) on a worker thread,
// so the UI keeps drawing. One fetch at a time.
struct GdxsvReplayFetchResult {
	bool savestate_ok = false;
	bool replay_ok = false;
	std::vector<u8> replay;  // empty for a local file
};

void gdxsv_replay_fetch_start(const std::string& source, int disk);
bool gdxsv_replay_fetch_busy();
// True once the started fetch is done; the fetch is then over.
bool gdxsv_replay_fetch_take(GdxsvReplayFetchResult& out);
// Waits for the worker and drops its result; the running download still ends by its own timeout.
void gdxsv_replay_fetch_cancel();
