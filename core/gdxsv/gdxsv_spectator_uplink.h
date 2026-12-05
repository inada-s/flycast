// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gdxsv.pb.h"
#include "gdxsv_http_stream.h"

// Uploads the battle for live spectators as one streamed POST to the lobby's
// live_stream API. The body is kGdxsvLiveMagic, then a sequence of records, each a u32 little-endian
// length and a BattleLogFile: the first holds the header (disk, users, rule,
// patches), later ones the inputs that follow, the round starts and results
// whenever they change (all of them), and the close reason in the last.
constexpr char kGdxsvLiveMagic[8] = {'G', 'D', 'X', 'L', 1, 0, 0, 0};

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
	};

	bool NextBody(std::string *out);

	std::mutex mtx_;
	std::condition_variable cv_;
	State state_;
	std::thread thread_;
	GdxsvHttpStream stream_;
};
