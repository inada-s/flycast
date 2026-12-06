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

int GdxsvHttpStream::Post(const std::string &url, const BodyFn &next_body, int stall_ms) {
	char host[256] = {};
	char path[2048] = {};
	URL_COMPONENTSA parts{};
	parts.dwStructSize = sizeof(parts);
	parts.lpszHostName = host;
	parts.dwHostNameLength = sizeof(host);
	parts.lpszUrlPath = path;
	parts.dwUrlPathLength = sizeof(path);
	char extra[2048] = {};
	parts.lpszExtraInfo = extra;
	parts.dwExtraInfoLength = sizeof(extra);
	if (!InternetCrackUrlA(url.c_str(), 0, 0, &parts)) return 0;
	const std::string target = std::string(path) + extra;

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
	HINTERNET conn = InternetConnectA(inet, host, parts.nPort, nullptr, nullptr, INTERNET_SERVICE_HTTP, 0, 0);
	HINTERNET req = nullptr;
	if (conn != nullptr) {
		DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE | INTERNET_FLAG_NO_COOKIES |
					  INTERNET_FLAG_NO_UI | INTERNET_FLAG_NO_AUTO_REDIRECT;
		if (parts.nScheme == INTERNET_SCHEME_HTTPS) flags |= INTERNET_FLAG_SECURE;
		req = HttpOpenRequestA(conn, "POST", target.c_str(), nullptr, nullptr, nullptr, flags, 0);
	}
	// WinINet sends a body of unknown length only as raw bytes: the chunk framing is written here.
	const char *headers = "Content-Type: application/octet-stream\r\nTransfer-Encoding: chunked\r\n";
	if (req != nullptr && HttpAddRequestHeadersA(req, headers, static_cast<DWORD>(-1), HTTP_ADDREQ_FLAG_ADD) &&
		HttpSendRequestExA(req, nullptr, nullptr, 0, 0)) {
		auto write = [&](const std::string &data) {
			DWORD n = 0;
			return InternetWriteFile(req, data.data(), static_cast<DWORD>(data.size()), &n) && n == data.size();
		};
		bool ok = true;
		std::string part;
		while (ok && !aborted_) {
			part.clear();
			if (!next_body(&part)) {
				ok = write("0\r\n\r\n");
				break;
			}
			if (part.empty()) continue;
			char size[16];
			snprintf(size, sizeof(size), "%zx\r\n", part.size());
			ok = write(size) && write(part) && write("\r\n");
		}
		if (ok && !aborted_ && HttpEndRequestA(req, nullptr, 0, 0)) {
			DWORD code = 0;
			DWORD len = sizeof(code);
			if (HttpQueryInfoA(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &len, nullptr)) {
				status = static_cast<int>(code);
			}
		}
	}
	bool owned;
	{
		std::lock_guard<std::mutex> lock(mtx_);
		owned = handle_ != nullptr;
		handle_ = nullptr;
	}
	if (owned) {
		if (req != nullptr) InternetCloseHandle(req);
		if (conn != nullptr) InternetCloseHandle(conn);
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
