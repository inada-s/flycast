// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <random>

#include "types.h"

// Functions provided to core/network/ggpo.cpp by the gdxsv module.

void gdxsv_ggpo_session_start();
// Also updates gdxsv:RollbackBudget from the session's frames.
void gdxsv_ggpo_session_stop();
// gdxsv:RollbackBudget within its range.
float gdxsv_rollback_budget();
// GGPO saved the state of a frame, rollbacks included.
void gdxsv_ggpo_state_saved(int frame, const unsigned char* buffer, int len);
// Draws the network stats of the gdxsv session (one block per peer). False when not a gdxsv session.
bool gdxsv_ggpo_display_stats();
// GGPO frame delay for the frame delay setting: +1 in a gdxsv rollback battle, whose input is added
// before ggpo_advance_frame increments the frame.
int gdxsv_ggpo_frame_delay(int delay);
// gdxsv rollback battle, after ggpo_advance_frame: waits (pumping GGPO) while the prediction barrier
// would reject the next local input, so that input never waits before the advance, where a rollback would load a
// state older than the emulated frame. False on a GGPO error.
bool gdxsv_ggpo_wait_prediction_barrier();

// Timing samples for P2PMatchingReport (gdxsv_net_report.cpp), recorded while a GGPO session runs.
extern std::atomic<bool> gdxsv_net_report_on;
void gdxsv_net_report_session_start();
void gdxsv_net_report_session_stop();
// A rollback starts; it re-runs the frames up to toFrame.
void gdxsv_net_report_rollback_begin(int toFrame);
// A rollback re-ran frame.
void gdxsv_net_report_rerun_end(int frame);
// The local input was sampled; sent: the last sample was added to GGPO, which sends it.
void gdxsv_net_report_input_read();
void gdxsv_net_report_input_sent();
// A timesync wait starts at the current frame.
void gdxsv_net_report_timesync();

// gdxsv state of a GGPO session, shared by core/network/ggpo.cpp and gdxsv_ggpo.cpp.
struct GdxsvGgpoState {
	int playerHandles[4];  // GGPOPlayerHandle per player
	int disconnectFlags;   // bit per disconnected player, from ggpo_synchronize_input
	std::array<int, 3> inputBlockCount;
	bool useExInput;
	bool testLog;  // GGPO_TEST_LOG: log timesync skips and rollback loads for gdxsv_tests/rollback
	bool testNoSkipReplay;  // GGPO_TEST_NO_SKIP_REPLAY: skips after the seek frame are not replayed (control of rollback case B1)
	int totalRollbackFrames;
	int totalTimeSync;
	float fpsAvg;
	bool useRandInput;
	u32 randInputMask;
	std::mt19937 randSource;
	// Local test: sets this peer's next local input (kcode, lt, rt) instead of the pad; the input is added at frame.
	std::function<void(int frame)> localInputSource;
	bool inputBeforeAdvance;  // gdxsv rollback battle: the local input is added before ggpo_advance_frame
};
extern GdxsvGgpoState gdxsv_ggpo_state;

// Desync check of a gdxsv rollback battle (gdxsv_ggpo_desync.cpp): every input carries, in its last
// GdxsvGgpoDesync::kFieldSize bytes, a hash of a sampled frame's game state, compared with the local one.
struct GdxsvGgpoDesync {
	static constexpr int kFieldSize = 4;
	struct Sample {
		int frame;	// -1: none
		u16 hash;
	};
	std::array<Sample, 16> samples;
	std::array<u32, 4> received;  // last field per player
	std::array<u32, 4> checked;
	int compared;
	int mismatched;
	bool notified;
};
extern GdxsvGgpoDesync gdxsv_ggpo_desync;
void gdxsv_ggpo_desync_reset();
void gdxsv_ggpo_desync_saved(int frame);
// Fills the field of the local input added at frame, and compares received fields whose frame is final.
void gdxsv_ggpo_desync_local_input(int frame, u8* field);
void gdxsv_ggpo_desync_remote_input(int player, const u8* field);
void gdxsv_ggpo_desync_session_stop();

struct GGPOSession;
// Upstream state of core/network/ggpo.cpp that gdxsv_ggpo.cpp starts a session with.
struct GdxsvGgpoUpstream {
	GGPOSession** session;
	std::recursive_mutex* mutex;
	int* localPlayerNum;
	int* localPlayer;  // GGPOPlayerHandle
	int* remotePlayer;
	bool* synchronized;
	int* analogAxes;
	int* inputSize;
	int* timesyncOccurred;  // frames the "Behind" bar of the stats stays red
};
// Defined in core/network/ggpo.cpp. Fills cb (a GGPOSessionCallbacks) with upstream's callbacks.
GdxsvGgpoUpstream gdxsv_ggpo_upstream(void* cb);
