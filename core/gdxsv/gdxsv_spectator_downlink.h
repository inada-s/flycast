// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "gdxsv_replay.pb.h"
#include "gdxsv_http_stream.h"

constexpr int kGdxsvLogFileVersion = 20261023;

// Receives a live battle as the uplink sent it (see GdxsvSpectatorUplink)
// from the lobby's live_stream API, from its first byte.
class GdxsvSpectatorDownlink {
   public:
	~GdxsvSpectatorDownlink() { Stop(); }

	void Start(const std::string &api_url, const std::string &battle_code);
	void Stop();
	// Waits for the header record.
	bool WaitForBootstrap(proto::BattleLogFile *out, int timeout_ms);
	// Appends what arrived since the last call. backlog_pending: more than one
	// record was waiting, so the stream is still catching up.
	bool DrainInto(proto::BattleLogFile *log_file, bool *backlog_pending = nullptr);

   private:
	void ThreadMain(std::string url);

	std::atomic<bool> running_{false};
	std::thread thread_;
	std::mutex mtx_;
	bool have_header_ = false;
	proto::BattleLogFile header_;
	std::deque<proto::BattleLogFile> pending_;
	GdxsvHttpStream stream_;
};
