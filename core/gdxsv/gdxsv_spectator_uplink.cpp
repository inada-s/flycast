// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_spectator_uplink.h"

#include <zlib.h>

#include <chrono>

#include "types.h"

namespace {
// The lobby ends an upload that sends nothing for 10 s.
constexpr auto kTick = std::chrono::milliseconds(333);
constexpr auto kDrainWait = std::chrono::seconds(2);
constexpr int kStallMs = 10000;
constexpr size_t kMaxQueuedInputs = 60 * 60 * 30;

void PutU32(uint32_t v, std::string *out) {
	for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

void PutRecord(uint8_t type, const std::string &payload, std::string *out) {
	out->push_back(static_cast<char>(type));
	PutU32(static_cast<uint32_t>(payload.size()), out);
	out->append(payload);
}

struct Deflater {
	z_stream z{};
	bool ok = deflateInit(&z, Z_DEFAULT_COMPRESSION) == Z_OK;
	~Deflater() {
		if (ok) deflateEnd(&z);
	}
	bool Flush(const std::string &in, std::string *out) {
		z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.data()));
		z.avail_in = static_cast<uInt>(in.size());
		char buf[16384];
		do {
			z.next_out = reinterpret_cast<Bytef *>(buf);
			z.avail_out = sizeof(buf);
			const int rc = deflate(&z, Z_SYNC_FLUSH);
			if (rc != Z_OK && rc != Z_BUF_ERROR) return false;
			out->append(buf, sizeof(buf) - z.avail_out);
		} while (z.avail_out == 0);
		return true;
	}
};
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
		Deflater z;
		bool started = false;
		bool zfail = !z.ok;
		const int status = stream_.Post(
			url,
			[&](std::string *out) {
				if (zfail) return false;
				if (!started) {
					started = true;
					out->append(kGdxsvLiveMagic, sizeof(kGdxsvLiveMagic));
				}
				std::string plain;
				if (!NextBody(&plain)) return false;
				const size_t before = out->size();
				zfail = !z.Flush(plain, out);
				std::lock_guard<std::mutex> lock(mtx_);
				state_.plain_bytes += plain.size();
				state_.wire_bytes += out->size() - before;
				return !zfail;
			},
			kStallMs);
		std::lock_guard<std::mutex> lock(mtx_);
		NOTICE_LOG(COMMON, "live uplink ended: status=%d, %zu bytes sent, %zu before compression%s", status,
				   state_.wire_bytes + sizeof(kGdxsvLiveMagic), state_.plain_bytes + sizeof(kGdxsvLiveMagic),
				   zfail ? ", deflate failed" : "");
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
		PutRecord(kGdxsvLiveHeader, state_.header.SerializeAsString(), out);
		return true;
	}
	if (!state_.running) return false;
	if (!state_.ending) cv_.wait_for(lock, kTick, [this] { return state_.ending; });
	if (!state_.inputs.empty()) {
		std::string payload;
		PutU32(kGdxsvLiveFrameBytes, &payload);
		for (const uint64_t input : state_.inputs) {
			for (int i = 0; i < 8; ++i) payload.push_back(static_cast<char>((input >> (8 * i)) & 0xff));
		}
		state_.inputs.clear();
		PutRecord(kGdxsvLiveInputs, payload, out);
	}
	if (state_.rounds_changed) {
		proto::BattleLogFile rounds;
		for (const int32_t index : state_.start_msg_indexes) rounds.add_start_msg_indexes(index);
		for (const uint64_t random : state_.start_msg_randoms) rounds.add_start_msg_randoms(random);
		for (const auto &round : state_.rounds) *rounds.add_round_data() = round;
		state_.rounds_changed = false;
		PutRecord(kGdxsvLiveRounds, rounds.SerializeAsString(), out);
	}
	if (state_.ending) {
		std::string payload;
		PutU32(static_cast<uint32_t>(state_.disconnect_user_index), &payload);
		payload += state_.close_reason.empty() ? "unknown" : state_.close_reason;
		PutRecord(kGdxsvLiveEnd, payload, out);
		state_.running = false;
	}
	if (out->empty()) PutRecord(kGdxsvLiveKeepAlive, "", out);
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
