// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gdxsv_replay.pb.h"
#include "gdxsv_http_stream.h"

// Uploads the battle for live spectators as one streamed POST to the lobby's
// live_stream API. The body is kGdxsvLiveMagic, then one zlib stream, flushed
// every tick, of records: a type byte, a u32 little-endian payload length, the
// payload.
constexpr char kGdxsvLiveMagic[4] = {'G', 'D', 'L', '1'};
enum : uint8_t {
	kGdxsvLiveKeepAlive = 0,
	// A BattleLogFile with the disk, users, rule and patches.
	kGdxsvLiveHeader = 1,
	// A u32 little-endian frame size (8), then whole frames: packed inputs, u64 little-endian.
	kGdxsvLiveInputs = 2,
	// A BattleLogFile with all round starts and results so far; replaces the one before.
	kGdxsvLiveRounds = 3,
	// An i32 little-endian disconnected user index (-1: none), then the close reason.
	kGdxsvLiveEnd = 4,
};
constexpr size_t kGdxsvLiveRecordHead = 5;
constexpr uint32_t kGdxsvLiveFrameBytes = 8;

class GdxsvSpectatorUplink {
   public:
	~GdxsvSpectatorUplink() { Stop(); }

	void Start(const std::string &api_url, int32_t session_id, const std::string &token, const proto::BattleLogFile &header);
	void PushInput(uint64_t packed_input);
	void PushRoundEvent(int32_t frame, uint64_t random_value);
	void PushRoundResult(int32_t round_index, const proto::BattleLogRound &round);
	// Sends what is queued and the close reason, then ends the upload.
	void Stop(const std::string &close_reason = "", int32_t disconnect_user_index = -1);

   private:
	struct State {
		bool running = false;
		bool ending = false;
		bool ended = false;
		bool header_sent = false;
		proto::BattleLogFile header;
		std::vector<uint64_t> inputs;
		std::vector<int32_t> start_msg_indexes;
		std::vector<uint64_t> start_msg_randoms;
		std::vector<proto::BattleLogRound> rounds;
		bool rounds_changed = false;
		std::string close_reason;
		int32_t disconnect_user_index = -1;
		size_t plain_bytes = 0;
		size_t wire_bytes = 0;
	};

	bool NextBody(std::string *out);

	std::mutex mtx_;
	std::condition_variable cv_;
	State state_;
	std::thread thread_;
	GdxsvHttpStream stream_;
};
