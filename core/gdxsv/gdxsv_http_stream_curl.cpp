// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gdxsv_http_stream.h"

#if defined(__linux__) && !defined(__ANDROID__)

#include <algorithm>

#include <curl/curl.h>

#include "oslib/http_client.h"

namespace {
struct StreamContext {
	CURL *curl;
	const GdxsvHttpStream::DataFn *on_data;
	const std::atomic<bool> *aborted;
};

size_t OnWrite(char *data, size_t size, size_t n, void *p) {
	auto *ctx = static_cast<StreamContext *>(p);
	long code = 0;
	curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &code);
	if (code != 200 || *ctx->aborted) return 0;
	return (*ctx->on_data)(reinterpret_cast<const uint8_t *>(data), size * n) ? size * n : 0;
}

int OnProgress(void *p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
	return *static_cast<StreamContext *>(p)->aborted ? 1 : 0;
}
}  // namespace

int GdxsvHttpStream::Get(const std::string &url, const DataFn &on_data, int stall_ms) {
	if (aborted_) return 0;
	CURL *curl = curl_easy_init();
	if (curl == nullptr) return 0;
	StreamContext ctx{curl, &on_data, &aborted_};
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_USERAGENT, http::getUserAgent().c_str());
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(stall_ms));
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, static_cast<long>(std::max(stall_ms / 1000, 1)));
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, OnWrite);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, OnProgress);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
	curl_easy_perform(curl);
	long code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
	curl_easy_cleanup(curl);
	return static_cast<int>(code);
}

void GdxsvHttpStream::Abort() { aborted_ = true; }

#endif
