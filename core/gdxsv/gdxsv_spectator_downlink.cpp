#include "gdxsv_spectator_downlink.h"

#include <chrono>
#include <limits>
#include <thread>

#include "gdxsv/gdxsv_sleep.h"
#include "types.h"

namespace {
// Protocol limit shared with maxSpectatorPushFrames in lbs_spectator.go: LBS
// sends the entire remaining input tail when it is smaller than this limit.
constexpr int kInputPushFrames = 128;
// Pause reading when emulation cannot drain the queue; TCP then holds the
// server back. At full size this queue holds 256 KiB of input values.
constexpr size_t kMaxPendingPushes = 256;
// LBS writes at least every 5 s, an empty record when idle.
constexpr int kStallMs = 15000;
constexpr size_t kMaxRecordBytes = 1 << 20;
// A dropped stream resumes at the received frame; give up after this long
// without data.
constexpr auto kGiveUp = std::chrono::seconds(30);
constexpr int kRetryMs = 1000;
}  // namespace

void GdxsvSpectatorDownlink::Start(const std::string &api_url, const std::string &battle_code, int32_t from_frame) {
	if (running_ || api_url.empty() || battle_code.empty()) {
		return;
	}
	Stop(); // Join an old worker, including one that failed during startup.
	applied_round_state_version_ = 0;

	{
		std::lock_guard<std::mutex> lock(mtx_);
		pending_.clear();
		have_header_ = false;
		patches_.clear();
		patch_total_ = -1;
	}
	stream_.Reset();
	running_ = true;
	thread_ = std::thread([this, api_url, battle_code, from_frame]() { ThreadMain(api_url, battle_code, from_frame); });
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
			if (have_header_ && patch_total_ >= 0 && static_cast<int32_t>(patches_.size()) == patch_total_) {
				*out = header_;
				for (const auto &patch : patches_) {
					*out->add_patches() = patch;
				}
				return true;
			}
		}
		gdxsv_sleep_us(2000);
	}
	return false;
}

bool GdxsvSpectatorDownlink::DrainInto(proto::BattleLogFile *log_file, bool *backlog_pending) {
	std::deque<proto::SpectatorInputPush> pushes;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		pushes.swap(pending_);
	}

	bool applied = false;
	while (!pushes.empty()) {
		const auto &push = pushes.front();
		const int32_t have = log_file->inputs_size();

		if (0 < push.inputs_size()) {
			if (push.start_frame() > have) {
				// The worker only stages contiguous inputs. The caller must use
				// the same log throughout a session; retain this batch if that
				// contract is broken, since queued inputs may already be ACKed.
				WARN_LOG(COMMON, "spectator downlink gap: start_frame=%d have=%d", push.start_frame(), have);
				std::lock_guard<std::mutex> lock(mtx_);
				for (auto &pending : pending_) pushes.push_back(std::move(pending));
				pending_.swap(pushes);
				return applied;
			}
			const int32_t offset = have - push.start_frame();
			for (int32_t i = offset; i < push.inputs_size(); ++i) {
				log_file->add_inputs(push.inputs(i));
			}
			if (offset < push.inputs_size()) {
				applied = true;
				if (backlog_pending)
					*backlog_pending = push.inputs_size() >= kInputPushFrames;
			}
		}

		// Results change without another round start. A version also keeps a
		// delayed older snapshot from overwriting a result already applied.
		// Close-only pushes carry the required version, but no snapshot.
		if (push.close_reason().empty() && push.round_state_version() > applied_round_state_version_) {
			log_file->mutable_start_msg_indexes()->CopyFrom(push.start_msg_indexes());
			log_file->mutable_start_msg_randoms()->CopyFrom(push.start_msg_randoms());
			log_file->mutable_round_data()->CopyFrom(push.round_data());
			applied_round_state_version_ = push.round_state_version();
			applied = true;
		}
		if (!push.close_reason().empty() && log_file->close_reason().empty() &&
			log_file->inputs_size() >= push.start_frame() &&
			applied_round_state_version_ >= push.round_state_version()) {
			log_file->set_close_reason(push.close_reason());
			log_file->set_disconnect_user_index(push.disconnect_user_index());
			applied = true;
		}
		pushes.pop_front();
	}

	return applied;
}

void GdxsvSpectatorDownlink::ThreadMain(std::string api_url, std::string battle_code, int32_t from_frame) {
	int32_t received_frame = from_frame;
	int32_t received_round_state_version = 0;
	bool closed = false;
	bool oversized_push_warned = false;

	auto stage_push = [&](proto::SpectatorInputPush &push) {
		if (push.inputs_size() > kInputPushFrames && !oversized_push_warned) {
			WARN_LOG(COMMON, "spectator downlink rejected oversized inputs: battle_code=%s start_frame=%d inputs=%d limit=%d (once per session)",
				battle_code.c_str(), push.start_frame(), push.inputs_size(), kInputPushFrames);
			oversized_push_warned = true;
		}
		while (running_) {
			{
				std::lock_guard<std::mutex> lock(mtx_);
				if (pending_.size() < kMaxPendingPushes) break;
			}
			gdxsv_sleep_us(5000);
		}
		std::lock_guard<std::mutex> lock(mtx_);
		if (push.has_header()) {
			// A reconnect sends the header and patches again.
			if (!have_header_) {
				header_ = push.header();
				header_.clear_close_reason();
				header_.clear_disconnect_user_index();
				have_header_ = true;
				patch_total_ = push.patch_total();
			} else if (static_cast<int32_t>(patches_.size()) < patch_total_) {
				patches_.clear();
			}
			return;
		}
		if (0 < push.patches_size()) {
			if (push.patch_start() == static_cast<int32_t>(patches_.size())) {
				for (int i = 0; i < push.patches_size(); ++i) patches_.push_back(push.patches(i));
			}
			return;
		}

		const int64_t end = static_cast<int64_t>(push.start_frame()) + push.inputs_size();
		const bool new_inputs = push.start_frame() >= 0 && push.start_frame() <= received_frame &&
			push.inputs_size() <= kInputPushFrames && end <= std::numeric_limits<int32_t>::max() && end > received_frame;
		const bool new_round = push.close_reason().empty() && push.round_state_version() > received_round_state_version;
		const bool close = !push.close_reason().empty();
		if (new_inputs || new_round || close) {
			if (!new_inputs) push.clear_inputs();
			const int32_t version = push.round_state_version();
			pending_.push_back(std::move(push));
			if (new_inputs) received_frame = static_cast<int32_t>(end);
			if (new_round) received_round_state_version = version;
			if (close) closed = true;
		}
	};

	auto last_data = std::chrono::steady_clock::now();
	std::string record;
	uint32_t record_size = 0;
	bool bad_record = false;
	auto on_data = [&](const uint8_t *data, size_t size) {
		last_data = std::chrono::steady_clock::now();
		while (0 < size && running_) {
			const size_t want = (record.size() < 4 ? 4 : 4 + static_cast<size_t>(record_size)) - record.size();
			const size_t n = std::min(want, size);
			record.append(reinterpret_cast<const char *>(data), n);
			data += n;
			size -= n;
			if (record.size() == 4) {
				record_size = static_cast<uint32_t>(static_cast<uint8_t>(record[0])) |
							  static_cast<uint32_t>(static_cast<uint8_t>(record[1])) << 8 |
							  static_cast<uint32_t>(static_cast<uint8_t>(record[2])) << 16 |
							  static_cast<uint32_t>(static_cast<uint8_t>(record[3])) << 24;
				if (kMaxRecordBytes < record_size) {
					bad_record = true;
					return false;
				}
			}
			if (4 <= record.size() && record.size() == 4 + static_cast<size_t>(record_size)) {
				proto::SpectatorInputPush push;
				if (!push.ParseFromArray(record.data() + 4, static_cast<int>(record_size))) {
					bad_record = true;
					return false;
				}
				record.clear();
				record_size = 0;
				stage_push(push);
			}
		}
		return running_.load();
	};

	while (running_ && !closed) {
		record.clear();
		record_size = 0;
		const std::string url = api_url + "/live_stream?battle_code=" + battle_code +
								"&from_frame=" + std::to_string(received_frame);
		const int status = stream_.Get(url, on_data, kStallMs);
		if (!running_ || closed) break;
		if (bad_record || (status != 200 && status != 0) ||
			kGiveUp < std::chrono::steady_clock::now() - last_data) {
			WARN_LOG(COMMON, "spectator downlink stopped: battle_code=%s status=%d bad_record=%d frame=%d",
				battle_code.c_str(), status, bad_record, received_frame);
			break;
		}
		NOTICE_LOG(COMMON, "spectator downlink reconnecting: battle_code=%s status=%d frame=%d", battle_code.c_str(),
			status, received_frame);
		gdxsv_sleep_us(kRetryMs * 1000);
	}
	if (!closed) running_ = false;
}
