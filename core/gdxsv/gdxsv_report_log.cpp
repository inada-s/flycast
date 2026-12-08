// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <cctype>
#include <cstring>
#include <nowide/cstdlib.hpp>
#include <string>
#include <vector>
#if !defined(_WIN32) && !defined(__SWITCH__)
#include <pwd.h>
#include <unistd.h>
#endif

#include "gdxsv_emu_hooks.h"
#include "log/InMemoryListener.h"
#include "stdclass.h"

namespace {

bool is_sep(char c) { return c == '\\' || c == '/'; }

bool is_name_char(char c) {
	const unsigned char u = (unsigned char)c;
	return 0x80 <= u || std::isalnum(u) || c == '_' || c == '-' || c == '.' || c == '$';
}

size_t skip_seps(const std::string& line, size_t i) {
	while (i < line.size() && is_sep(line[i])) i++;
	return i;
}

// A separator in `path` matches a run of separators, so JSON-escaped and mixed-slash spellings match.
// Returns the end of the match, or 0.
size_t match_path(const std::string& line, size_t i, const std::string& path) {
	for (size_t k = 0; k < path.size();) {
		if (is_sep(path[k])) {
			if (line.size() <= i || !is_sep(line[i])) return 0;
			i = skip_seps(line, i);
			while (k < path.size() && is_sep(path[k])) k++;
			continue;
		}
		if (line.size() <= i || std::tolower((unsigned char)line[i]) != std::tolower((unsigned char)path[k])) return 0;
		i++;
		k++;
	}
	return i;
}

size_t match_whole(const std::string& line, size_t i, const std::vector<std::string>& paths) {
	size_t end = 0;
	for (const auto& p : paths) {
		const size_t m = match_path(line, i, p);
		if (m && (m == line.size() || !is_name_char(line[m]))) end = std::max(end, m);
	}
	return end;
}

std::string last_segment(std::string path) {
	while (!path.empty() && is_sep(path.back())) path.pop_back();
	const size_t sep = path.find_last_of("\\/");
	return sep == std::string::npos ? path : path.substr(sep + 1);
}

std::vector<std::string> account_names() {
	std::vector<std::string> names;
	for (const char* env : {"USERNAME", "USER"}) {
		if (const char* v = nowide::getenv(env)) names.push_back(v);
	}
	for (const char* env : {"USERPROFILE", "HOME"}) {
		if (const char* v = nowide::getenv(env)) names.push_back(last_segment(v));
	}
#if !defined(_WIN32) && !defined(__SWITCH__)
	char buf[4096];
	passwd pw;
	passwd* result = nullptr;
	if (getpwuid_r(getuid(), &pw, buf, sizeof(buf), &result) == 0 && result) {
		if (result->pw_name) names.push_back(result->pw_name);
		if (result->pw_dir) names.push_back(last_segment(result->pw_dir));
	}
#endif
	names.erase(std::remove_if(names.begin(), names.end(), [](const std::string& s) { return s.empty(); }), names.end());
	return names;
}

}  // namespace

// The data folders become "<data>". A path segment that is the OS account name, or that follows a home root
// (Users, home, Documents and Settings), becomes '*': folder names carry the account name.
std::string gdxsv_report_log_scrub(const std::string& line, const std::vector<std::string>& data_paths,
								   const std::vector<std::string>& names) {
	static const std::vector<std::string> roots = {"Users", "home", "Documents and Settings"};
	std::string out;
	size_t i = 0;
	while (i < line.size()) {
		size_t end = match_whole(line, i, data_paths);
		if (end) {
			out += "<data>";
			i = end;
			continue;
		}
		if (0 < i && is_sep(line[i - 1])) {
			end = match_whole(line, i, names);
			if (end) {
				out += "*";
				i = end;
				continue;
			}
			bool masked = false;
			for (const auto& root : roots) {
				const size_t m = match_path(line, i, root);
				if (!m || line.size() <= m || !is_sep(line[m])) continue;
				const size_t name = skip_seps(line, m);
				end = name;
				while (end < line.size() && !is_sep(line[end]) && line[end] != '"' && line[end] != '\'' && line[end] != '\n' &&
					   line[end] != '\r')
					end++;
				if (name < end) {
					out.append(line, i, name - i);
					out += "*";
					i = end;
					masked = true;
				}
				break;
			}
			if (masked) continue;
		}
		out += line[i++];
	}
	return out;
}

std::string gdxsv_report_log() {
	InMemoryListener* listener = InMemoryListener::getInstance();
	if (listener == nullptr) return "";

	std::vector<std::string> data_paths;
	for (std::string path : {get_writable_config_path(""), get_writable_data_path("")}) {
		while (!path.empty() && is_sep(path.back())) path.pop_back();
		if (!path.empty()) data_paths.push_back(path);
	}
	const std::vector<std::string> names = account_names();

	std::string text;
	for (const auto& line : listener->getLog()) text += gdxsv_report_log_scrub(line, data_paths, names);
	return text;
}
