// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_spectator_downlink.h"

#include <zlib.h>

#include <algorithm>
#include <chrono>

#include "gdxsv/gdxsv_sleep.h"
#include "gdxsv_spectator_uplink.h"
#include "types.h"

namespace {
// The uplink writes every 333 ms.
constexpr int kStallMs = 10000;
// Both caps count inflated bytes: a small download may inflate to much.
constexpr uint32_t kMaxRecordBytes = 1 << 20;
constexpr size_t kMaxStreamBytes = 256u << 20;
// Pause reading when emulation cannot drain the queue; TCP then holds the server back.
constexpr size_t kMaxPendingRecords = 1024;
constexpr auto kGiveUp = std::chrono::seconds(30);
constexpr int kMaxRounds = 32;

bool HeaderValid(const proto::BattleLogFile &h) {
	return (h.game_disk() == "dc1" || h.game_disk() == "dc2") && 0 < h.users_size() && h.users_size() <= 4 &&
		   h.log_file_version() <= kGdxsvLogFileVersion && h.inputs_size() == 0 && h.close_reason().empty();
}

bool RoundsValid(const proto::BattleLogFile &r) {
	return r.start_msg_indexes_size() <= kMaxRounds && r.start_msg_indexes_size() == r.start_msg_randoms_size() &&
		   r.round_data_size() <= kMaxRounds && r.inputs_size() == 0 && r.users_size() == 0 && r.patches_size() == 0 &&
		   r.close_reason().empty() &&
		   std::all_of(r.start_msg_indexes().begin(), r.start_msg_indexes().end(), [](int index) { return 0 <= index; });
}

uint32_t GetU32(const char *p) {
	uint32_t v = 0;
	for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(static_cast<uint8_t>(p[i])) << (8 * i);
	return v;
}

struct Inflater {
	z_stream z{};
	bool ok = inflateInit(&z) == Z_OK;
	~Inflater() {
		if (ok) inflateEnd(&z);
	}
};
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
	std::string head;
	std::string buf;
	size_t total = 0;
	size_t inflated = 0;
	bool closed = false;
	bool bad = false;
	Inflater z;
	auto last_data = std::chrono::steady_clock::now();
	const auto fail = [&](const char *why) {
		WARN_LOG(COMMON, "live downlink: %s", why);
		bad = true;
		return false;
	};
	const auto parse = [&]() {
		size_t pos = 0;
		while (running_ && !closed && kGdxsvLiveRecordHead <= buf.size() - pos) {
			const uint8_t type = static_cast<uint8_t>(buf[pos]);
			const uint32_t len = GetU32(buf.data() + pos + 1);
			if (kMaxRecordBytes < len) return fail("record too large");
			if (kMaxStreamBytes - inflated < kGdxsvLiveRecordHead + len) return fail("stream too large");
			if (buf.size() - pos - kGdxsvLiveRecordHead < len) break;
			const char *p = buf.data() + pos + kGdxsvLiveRecordHead;
			inflated += kGdxsvLiveRecordHead + len;
			pos += kGdxsvLiveRecordHead + len;
			if (type == kGdxsvLiveKeepAlive) continue;
			proto::BattleLogFile record;
			if (!have_header_) {
				if (type != kGdxsvLiveHeader || !record.ParseFromArray(p, static_cast<int>(len)) || !HeaderValid(record))
					return fail("bad header");
				std::lock_guard<std::mutex> lock(mtx_);
				header_ = std::move(record);
				have_header_ = true;
				continue;
			}
			if (type == kGdxsvLiveInputs) {
				if (len < 4 || GetU32(p) != kGdxsvLiveFrameBytes || (len - 4) % kGdxsvLiveFrameBytes != 0)
					return fail("bad inputs");
				for (size_t i = 4; i < len; i += kGdxsvLiveFrameBytes) {
					uint64_t input = 0;
					for (int b = 0; b < 8; ++b) input |= static_cast<uint64_t>(static_cast<uint8_t>(p[i + b])) << (8 * b);
					record.add_inputs(input);
				}
			} else if (type == kGdxsvLiveRounds) {
				if (!record.ParseFromArray(p, static_cast<int>(len)) || !RoundsValid(record)) return fail("bad rounds");
			} else if (type == kGdxsvLiveEnd) {
				if (len < 4) return fail("bad end");
				record.set_disconnect_user_index(static_cast<int32_t>(GetU32(p)));
				record.set_close_reason(len == 4 ? std::string("unknown") : std::string(p + 4, len - 4));
				closed = true;
			} else {
				continue;
			}
			while (running_) {
				{
					std::lock_guard<std::mutex> lock(mtx_);
					if (pending_.size() < kMaxPendingRecords) break;
				}
				gdxsv_sleep_us(5000);
			}
			std::lock_guard<std::mutex> lock(mtx_);
			pending_.push_back(std::move(record));
		}
		buf.erase(0, pos);
		return true;
	};
	auto on_data = [&](const uint8_t *data, size_t size) {
		last_data = std::chrono::steady_clock::now();
		total += size;
		if (head.size() < sizeof(kGdxsvLiveMagic)) {
			const size_t take = std::min(size, sizeof(kGdxsvLiveMagic) - head.size());
			head.append(reinterpret_cast<const char *>(data), take);
			data += take;
			size -= take;
			if (head.size() < sizeof(kGdxsvLiveMagic)) return true;
			if (head.compare(0, head.size(), kGdxsvLiveMagic, sizeof(kGdxsvLiveMagic)) != 0) return fail("unknown stream format");
			if (!z.ok) return fail("inflateInit failed");
		}
		z.z.next_in = const_cast<Bytef *>(data);
		z.z.avail_in = static_cast<uInt>(size);
		char out[16384];
		for (;;) {
			z.z.next_out = reinterpret_cast<Bytef *>(out);
			z.z.avail_out = sizeof(out);
			const int rc = inflate(&z.z, Z_NO_FLUSH);
			if (rc != Z_OK && rc != Z_BUF_ERROR && rc != Z_STREAM_END) return fail("bad zlib stream");
			buf.append(out, sizeof(out) - z.z.avail_out);
			if (!parse()) return false;
			if (rc == Z_STREAM_END || z.z.avail_out != 0) break;
		}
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
