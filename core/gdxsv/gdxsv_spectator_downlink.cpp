// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_spectator_downlink.h"

#include <algorithm>
#include <chrono>

#include "gdxsv/gdxsv_sleep.h"
#include "gdxsv_spectator_uplink.h"
#include "types.h"

namespace {
// The uplink writes at least every 2 s.
constexpr int kStallMs = 15000;
constexpr uint32_t kMaxRecordBytes = 1 << 20;
// Pause reading when emulation cannot drain the queue; TCP then holds the server back.
constexpr size_t kMaxPendingRecords = 1024;
constexpr size_t kMaxStreamBytes = 32 << 20;
constexpr auto kGiveUp = std::chrono::seconds(30);
constexpr int kMaxRecordInputs = 60 * 60;
constexpr int kMaxRounds = 32;
constexpr int32_t kMaxLogFileVersion = 20261023;

bool HeaderValid(const proto::BattleLogFile &h) {
	return (h.game_disk() == "dc1" || h.game_disk() == "dc2") && 0 < h.users_size() && h.users_size() <= 4 &&
		   h.log_file_version() <= kMaxLogFileVersion && h.inputs_size() == 0 && h.close_reason().empty();
}

bool RecordValid(const proto::BattleLogFile &r) {
	return r.inputs_size() <= kMaxRecordInputs && r.start_msg_indexes_size() <= kMaxRounds &&
		   r.start_msg_indexes_size() == r.start_msg_randoms_size() && r.round_data_size() <= kMaxRounds && r.users_size() == 0 &&
		   r.patches_size() == 0;
}
}  // namespace

void GdxsvSpectatorDownlink::Start(const std::string &api_url, const std::string &battle_code) {
	Stop();
	if (api_url.empty() || battle_code.empty()) return;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		have_header_ = false;
		header_.Clear();
		pending_.clear();
	}
	stream_.Reset();
	running_ = true;
	const std::string url = api_url + "/live_stream?battle_code=" + battle_code;
	thread_ = std::thread([this, url]() { ThreadMain(url); });
}

void GdxsvSpectatorDownlink::Stop() {
	running_ = false;
	stream_.Abort();
	if (thread_.joinable()) thread_.join();
}

bool GdxsvSpectatorDownlink::WaitForBootstrap(proto::BattleLogFile *out, int timeout_ms) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (running_ && std::chrono::steady_clock::now() < deadline) {
		{
			std::lock_guard<std::mutex> lock(mtx_);
			if (have_header_) {
				*out = header_;
				return true;
			}
		}
		gdxsv_sleep_us(2000);
	}
	return false;
}

bool GdxsvSpectatorDownlink::DrainInto(proto::BattleLogFile *log_file, bool *backlog_pending) {
	std::deque<proto::BattleLogFile> records;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		records.swap(pending_);
	}
	if (backlog_pending) *backlog_pending = records.size() > 1;
	bool applied = false;
	for (const auto &record : records) {
		if (!log_file->close_reason().empty()) break;
		for (const uint64_t input : record.inputs()) log_file->add_inputs(input);
		if (record.start_msg_indexes_size() > 0 || record.round_data_size() > 0) {
			log_file->mutable_start_msg_indexes()->CopyFrom(record.start_msg_indexes());
			log_file->mutable_start_msg_randoms()->CopyFrom(record.start_msg_randoms());
			log_file->mutable_round_data()->CopyFrom(record.round_data());
		}
		if (!record.close_reason().empty()) {
			log_file->set_close_reason(record.close_reason());
			log_file->set_disconnect_user_index(record.disconnect_user_index());
		}
		applied = true;
	}
	return applied;
}

void GdxsvSpectatorDownlink::ThreadMain(std::string url) {
	std::string buf;
	size_t total = 0;
	bool magic = false;
	bool closed = false;
	bool bad = false;
	auto last_data = std::chrono::steady_clock::now();
	auto on_data = [&](const uint8_t *data, size_t size) {
		last_data = std::chrono::steady_clock::now();
		total += size;
		if (kMaxStreamBytes < total) {
			WARN_LOG(COMMON, "live downlink: stream over %zu bytes", kMaxStreamBytes);
			bad = true;
			return false;
		}
		buf.append(reinterpret_cast<const char *>(data), size);
		size_t pos = 0;
		if (!magic) {
			if (buf.size() < sizeof(kGdxsvLiveMagic)) return true;
			if (buf.compare(0, sizeof(kGdxsvLiveMagic), kGdxsvLiveMagic, sizeof(kGdxsvLiveMagic)) != 0) {
				WARN_LOG(COMMON, "live downlink: unknown stream format");
				bad = true;
				return false;
			}
			magic = true;
			pos = sizeof(kGdxsvLiveMagic);
		}
		while (running_ && !closed && 4 <= buf.size() - pos) {
			uint32_t len = 0;
			for (int i = 0; i < 4; ++i) len |= static_cast<uint32_t>(static_cast<uint8_t>(buf[pos + i])) << (8 * i);
			if (kMaxRecordBytes < len) {
				WARN_LOG(COMMON, "live downlink: record of %u bytes", len);
				bad = true;
				return false;
			}
			if (buf.size() - pos - 4 < len) break;
			proto::BattleLogFile record;
			if (!record.ParseFromArray(buf.data() + pos + 4, static_cast<int>(len)) ||
				!(have_header_ ? RecordValid(record) : HeaderValid(record))) {
				WARN_LOG(COMMON, "live downlink: bad record");
				bad = true;
				return false;
			}
			pos += 4 + len;
			while (running_) {
				{
					std::lock_guard<std::mutex> lock(mtx_);
					if (pending_.size() < kMaxPendingRecords) break;
				}
				gdxsv_sleep_us(5000);
			}
			std::lock_guard<std::mutex> lock(mtx_);
			if (!have_header_) {
				header_ = std::move(record);
				header_.clear_inputs();
				header_.clear_close_reason();
				have_header_ = true;
			} else {
				closed = !record.close_reason().empty();
				pending_.push_back(std::move(record));
			}
		}
		buf.erase(0, pos);
		return running_ && !closed;
	};
	int status = 0;
	while (running_ && !closed && !bad) {
		size_t skip = total;
		status = stream_.Get(
			url,
			[&](const uint8_t *data, size_t size) {
				const size_t n = std::min(skip, size);
				skip -= n;
				return size == n || on_data(data + n, size - n);
			},
			kStallMs);
		if (!running_ || closed || bad || kGiveUp < std::chrono::steady_clock::now() - last_data) break;
		gdxsv_sleep_us(1000000);
	}
	NOTICE_LOG(COMMON, "live downlink ended: status=%d closed=%d", status, closed);
	if (!closed) {
		proto::BattleLogFile end;
		end.set_close_reason("stream_lost");
		std::lock_guard<std::mutex> lock(mtx_);
		if (have_header_) pending_.push_back(std::move(end));
	}
	running_ = false;
}
