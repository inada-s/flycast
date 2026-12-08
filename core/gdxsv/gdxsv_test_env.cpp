// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "gdxsv_emu_hooks.h"
#include "log/Log.h"
#include "version.h"

namespace {
// A release is built from a gdxsv tag alone: "gdxsv-1.2.3". Other builds carry "-dev.N+hash" or a bare hash.
bool IsReleaseBuild() {
	static const bool release = [] {
		const char* v = GIT_VERSION;
		if (std::strncmp(v, "gdxsv-", 6) != 0) return false;
		return std::strchr(v + 6, '-') == nullptr && std::strchr(v + 6, '+') == nullptr;
	}();
	return release;
}
}  // namespace

bool gdxsv_is_release_build() { return IsReleaseBuild(); }

const char* gdxsv_test_env(const char* name) {
	const char* value = std::getenv(name);
	if (value == nullptr || !IsReleaseBuild()) return value;
	static std::atomic<bool> logged{false};
	if (!logged.exchange(true)) WARN_LOG(COMMON, "Test variables ignored in a release build (first: %s)", name);
	return nullptr;
}
