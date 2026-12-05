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

namespace {
struct PostContext {
	const GdxsvHttpStream::BodyFn *next_body;
	const std::atomic<bool> *aborted;
	std::string part;
	size_t pos = 0;
};

size_t OnRead(char *buf, size_t size, size_t n, void *p) {
	auto *ctx = static_cast<PostContext *>(p);
	while (ctx->pos == ctx->part.size()) {
		if (*ctx->aborted) return CURL_READFUNC_ABORT;
		ctx->part.clear();
		ctx->pos = 0;
		if (!(*ctx->next_body)(&ctx->part)) return 0;
	}
	const size_t len = std::min(size * n, ctx->part.size() - ctx->pos);
	std::copy_n(ctx->part.data() + ctx->pos, len, buf);
	ctx->pos += len;
	return len;
}
}  // namespace

int GdxsvHttpStream::Post(const std::string &url, const BodyFn &next_body, int stall_ms) {
	if (aborted_) return 0;
	CURL *curl = curl_easy_init();
	if (curl == nullptr) return 0;
	PostContext ctx{&next_body, &aborted_};
	curl_slist *headers = curl_slist_append(nullptr, "Transfer-Encoding: chunked");
	headers = curl_slist_append(headers, "Content-Type: application/octet-stream");
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_USERAGENT, http::getUserAgent().c_str());
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_POST, 1L);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_READFUNCTION, OnRead);
	curl_easy_setopt(curl, CURLOPT_READDATA, &ctx);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(stall_ms));
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, static_cast<long>(std::max(stall_ms / 1000, 1)));
	long code = 0;
	if (curl_easy_perform(curl) == CURLE_OK) {
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
	}
	curl_easy_cleanup(curl);
	curl_slist_free_all(headers);
	return static_cast<int>(code);
}

void GdxsvHttpStream::Abort() { aborted_ = true; }

#endif
