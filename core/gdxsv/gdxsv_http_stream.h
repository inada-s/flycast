// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

// One streamed HTTP request: a GET whose body is handed over as it arrives, or
// a POST whose body is sent as it is produced (chunked).
class GdxsvHttpStream {
   public:
	using DataFn = std::function<bool(const uint8_t *data, size_t size)>;
	// Fills out with the next part of the body, waiting for it; false ends the body.
	using BodyFn = std::function<bool(std::string *out)>;

	// Blocks until the body ends, on_data returns false, nothing arrives for
	// stall_ms, or Abort. Returns the HTTP status, 0 if no response came.
	// The body is read only for status 200.
	int Get(const std::string &url, const DataFn &on_data, int stall_ms);
	// Blocks until next_body returns false and the response came, a write
	// takes longer than stall_ms, or Abort. Returns the HTTP status, 0 if no
	// response came.
	int Post(const std::string &url, const BodyFn &next_body, int stall_ms);
	// Any thread. Ends a running request and makes later ones return 0 until Reset.
	void Abort();
	void Reset() { aborted_ = false; }

   private:
	std::atomic<bool> aborted_{false};
	std::mutex mtx_;
	void *handle_ = nullptr;
};

#if !(defined(__APPLE__) || (defined(_WIN32) && !defined(TARGET_UWP)) || (defined(__linux__) && !defined(__ANDROID__)))
inline int GdxsvHttpStream::Post(const std::string &, const BodyFn &, int) { return 0; }
#endif
#if !(defined(__APPLE__) || (defined(_WIN32) && !defined(TARGET_UWP)) || (defined(__linux__) && !defined(__ANDROID__)))
inline int GdxsvHttpStream::Get(const std::string &, const DataFn &, int) { return 0; }
inline void GdxsvHttpStream::Abort() { aborted_ = true; }
#endif
