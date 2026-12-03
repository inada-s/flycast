// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_http_stream.h"

#if defined(_WIN32) && !defined(TARGET_UWP)

#include <vector>

#include <windows.h>
#include <wininet.h>

#include "oslib/http_client.h"

int GdxsvHttpStream::Get(const std::string &url, const DataFn &on_data, int stall_ms) {
	HINTERNET inet = InternetOpenA(http::getUserAgent().c_str(), INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
	if (inet == nullptr) return 0;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		if (aborted_) {
			InternetCloseHandle(inet);
			return 0;
		}
		handle_ = inet;
	}
	DWORD timeout = static_cast<DWORD>(stall_ms);
	InternetSetOptionA(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
	InternetSetOptionA(inet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
	InternetSetOptionA(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));

	int status = 0;
	const DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE |
						INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_UI | INTERNET_FLAG_NO_AUTO_REDIRECT;
	HINTERNET req = InternetOpenUrlA(inet, url.c_str(), nullptr, 0, flags, 0);
	if (req != nullptr) {
		DWORD code = 0;
		DWORD len = sizeof(code);
		if (HttpQueryInfoA(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &len, nullptr)) {
			status = static_cast<int>(code);
		}
		std::vector<uint8_t> buf;
		while (status == 200 && !aborted_) {
			// InternetReadFile waits for the whole request size; asking for
			// what is available hands over each chunk as it lands.
			DWORD avail = 0;
			if (!InternetQueryDataAvailable(req, &avail, 0, 0) || avail == 0) break;
			buf.resize(avail);
			DWORD n = 0;
			if (!InternetReadFile(req, buf.data(), avail, &n) || n == 0) break;
			if (!on_data(buf.data(), n)) break;
		}
	}
	bool owned;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		owned = handle_ != nullptr;
		handle_ = nullptr;
	}
	// Abort closed inet, and req with it.
	if (owned) {
		if (req != nullptr) InternetCloseHandle(req);
		InternetCloseHandle(inet);
	}
	return status;
}

void GdxsvHttpStream::Abort() {
	std::lock_guard<std::mutex> lock(mtx_);
	aborted_ = true;
	if (handle_ != nullptr) {
		InternetCloseHandle(static_cast<HINTERNET>(handle_));
		handle_ = nullptr;
	}
}

#endif
