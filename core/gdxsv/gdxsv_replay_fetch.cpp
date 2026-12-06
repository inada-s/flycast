// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_replay_fetch.h"

#include <atomic>
#include <thread>

#include "gdxsv_replay_util.h"
#include "log/Log.h"
#include "oslib/http_client.h"

namespace {

struct ReplayFetch {
	std::thread worker;
	std::atomic<bool> cancel{false};
	std::atomic<bool> done{false};
	GdxsvReplayFetchResult result;
};

ReplayFetch fetch;

bool is_url(const std::string& source) { return source.compare(0, 4, "http") == 0; }

void run(std::string source, int disk) {
	GdxsvReplayFetchResult result;
	result.savestate_ok = gdxsv_ensure_replay_savestate(disk);
	if (result.savestate_ok && !fetch.cancel && is_url(source)) {
		http::init();
		std::string content_type;
		const int rc = http::get(source, result.replay, content_type);
		if (rc != 200) {
			ERROR_LOG(COMMON, "replay download failure rc=%d: %s", rc, source.c_str());
			result.replay.clear();
		}
		result.replay_ok = !result.replay.empty();
	} else {
		result.replay_ok = result.savestate_ok;
	}
	fetch.result = std::move(result);
	fetch.done = true;
}

void join() {
	if (fetch.worker.joinable()) fetch.worker.join();
	fetch.cancel = false;
	fetch.done = false;
}

}  // namespace

void gdxsv_replay_fetch_start(const std::string& source, int disk) {
	join();
	fetch.result = {};
	fetch.worker = std::thread(run, source, disk);
}

bool gdxsv_replay_fetch_busy() { return fetch.worker.joinable(); }

bool gdxsv_replay_fetch_take(GdxsvReplayFetchResult& out) {
	if (!fetch.worker.joinable() || !fetch.done) return false;
	const bool dropped = fetch.cancel;
	join();
	if (!dropped) out = std::move(fetch.result);
	fetch.result = {};
	return !dropped;
}

void gdxsv_replay_fetch_drop() { fetch.cancel = true; }

void gdxsv_replay_fetch_cancel() {
	fetch.cancel = true;
	join();
	fetch.result = {};
}
