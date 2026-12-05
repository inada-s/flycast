// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_spectator_uplink.h"

#include <chrono>

#include "types.h"

namespace {
// The lobby ends an upload that sends nothing for 10 s.
constexpr auto kFlushInterval = std::chrono::milliseconds(333);
constexpr auto kKeepAlive = std::chrono::seconds(2);
constexpr auto kDrainWait = std::chrono::seconds(2);
constexpr int kStallMs = 15000;
constexpr size_t kMaxQueuedInputs = 60 * 60 * 30;

void AppendRecord(const proto::BattleLogFile &record, std::string *out) {
	const std::string bytes = record.SerializeAsString();
	const uint32_t len = static_cast<uint32_t>(bytes.size());
	for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((len >> (8 * i)) & 0xff));
	out->append(bytes);
}
}  // namespace

void GdxsvSpectatorUplink::Start(const std::string &api_url, int32_t session_id, const std::string &token,
								 const proto::BattleLogFile &header) {
	Stop();
	if (api_url.empty() || token.empty() || header.battle_code().empty()) return;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		state_ = State{};
		state_.running = true;
		state_.header = header;
	}
	stream_.Reset();
	const std::string url = api_url + "/live_stream?battle_code=" + header.battle_code() + "&session_id=" + std::to_string(session_id) +
							"&token=" + token;
	thread_ = std::thread([this, url]() {
		const int status = stream_.Post(url, [this](std::string *out) { return NextBody(out); }, kStallMs);
		NOTICE_LOG(COMMON, "live uplink ended: status=%d", status);
		std::lock_guard<std::mutex> lock(mtx_);
		state_.running = false;
		state_.ended = true;
		cv_.notify_all();
	});
}

void GdxsvSpectatorUplink::PushInput(uint64_t packed_input) {
	std::lock_guard<std::mutex> lock(mtx_);
	if (!state_.running || state_.ending || kMaxQueuedInputs <= state_.inputs.size()) return;
	state_.inputs.push_back(packed_input);
}

void GdxsvSpectatorUplink::PushRoundEvent(int32_t frame, uint64_t random_value) {
	std::lock_guard<std::mutex> lock(mtx_);
	if (!state_.running || state_.ending) return;
	state_.start_msg_indexes.push_back(frame);
	state_.start_msg_randoms.push_back(random_value);
	state_.rounds_changed = true;
}

void GdxsvSpectatorUplink::PushRoundResult(int32_t round_index, const proto::BattleLogRound &round) {
	std::lock_guard<std::mutex> lock(mtx_);
	if (!state_.running || state_.ending || round_index < 0 || 32 <= round_index) return;
	if (state_.rounds.size() <= static_cast<size_t>(round_index)) state_.rounds.resize(round_index + 1);
	state_.rounds[round_index] = round;
	state_.rounds_changed = true;
}

bool GdxsvSpectatorUplink::NextBody(std::string *out) {
	std::unique_lock<std::mutex> lock(mtx_);
	if (!state_.header_sent) {
		state_.header_sent = true;
		out->append(kGdxsvLiveMagic, sizeof(kGdxsvLiveMagic));
		AppendRecord(state_.header, out);
		return true;
	}
	if (!state_.running) return false;
	const auto has_data = [this] { return state_.ending || !state_.inputs.empty() || state_.rounds_changed; };
	if (!state_.ending) {
		cv_.wait_for(lock, kFlushInterval, [this] { return state_.ending; });
		if (!has_data()) cv_.wait_for(lock, kKeepAlive - kFlushInterval, has_data);
	}
	proto::BattleLogFile record;
	for (const uint64_t input : state_.inputs) record.add_inputs(input);
	state_.inputs.clear();
	if (state_.rounds_changed) {
		for (const int32_t index : state_.start_msg_indexes) record.add_start_msg_indexes(index);
		for (const uint64_t random : state_.start_msg_randoms) record.add_start_msg_randoms(random);
		for (const auto &round : state_.rounds) *record.add_round_data() = round;
		state_.rounds_changed = false;
	}
	const bool last = state_.ending;
	if (last) {
		record.set_close_reason(state_.close_reason.empty() ? "unknown" : state_.close_reason);
		record.set_disconnect_user_index(state_.disconnect_user_index);
		state_.running = false;
	}
	AppendRecord(record, out);
	return true;
}

void GdxsvSpectatorUplink::Stop(const std::string &close_reason, int32_t disconnect_user_index) {
	if (!thread_.joinable()) return;
	{
		std::unique_lock<std::mutex> lock(mtx_);
		if (state_.running && !state_.ending) {
			state_.ending = true;
			state_.close_reason = close_reason;
			state_.disconnect_user_index = disconnect_user_index;
		}
		cv_.notify_all();
		cv_.wait_for(lock, kDrainWait, [this] { return state_.ended; });
	}
	stream_.Abort();
	thread_.join();
}
