#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gdxsv.pb.h"
#include "gdxsv_http_stream.h"

// Receives one live battle from the lobby API over a single streamed GET
// (/live_stream): length-prefixed SpectatorInputPush records, the header and
// patches first, then inputs and round state in order, ending with the close
// record. A dropped stream reconnects from the last received frame.
//
// Owns a background thread. Only DrainInto modifies the BattleLogFile, on the
// emulation thread.
class GdxsvSpectatorDownlink {
   public:
	~GdxsvSpectatorDownlink() { Stop(); }

	// Starts the background thread for one battle. api_url is the lobby API
	// base (gdxsv:LiveApiUrl). from_frame is log_file->inputs_size() at call
	// time, so the stream only carries what came after it.
	void Start(const std::string &api_url, const std::string &battle_code, int32_t from_frame);

	// Stops and joins the worker before its state can be reused by Start.
	void Stop();

	// Blocks until the header and every patch have arrived, or timeout_ms
	// passes. Writes the header to *out, returns false on timeout.
	bool WaitForBootstrap(proto::BattleLogFile *out, int timeout_ms);

	// Folds all queued pushes into *log_file in receive order. Main thread,
	// every frame. Returns true if anything was folded in.
	// Optional startup hint: a full input record may have more backlog behind
	// it; a shorter one reached LBS's available edge when it was built.
	bool DrainInto(proto::BattleLogFile *log_file, bool *backlog_pending = nullptr);

   private:
	void ThreadMain(std::string api_url, std::string battle_code, int32_t from_frame);

	std::atomic<bool> running_{false};
	std::thread thread_;
	GdxsvHttpStream stream_;

	int32_t applied_round_state_version_ = 0; // main thread only

	std::mutex mtx_;
	std::deque<proto::SpectatorInputPush> pending_;	// contiguous inputs and metadata awaiting application
	proto::BattleLogFile header_;					// bootstrap header, once received
	bool have_header_ = false;
	std::vector<proto::GamePatch> patches_;			// bootstrap patches, assembled in order
	int32_t patch_total_ = -1;						// -1 until the header supplies the total
};
