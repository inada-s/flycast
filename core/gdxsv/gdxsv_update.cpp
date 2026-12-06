#include "gdxsv_update.h"

#include <stdclass.h>
#include <types.h>
#include <zip.h>

#include <cerrno>
#include <future>
#include <regex>
#include <string>
#include <vector>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "gdxsv_sha256.h"
#include "json.hpp"
#include "libs.h"
#include "cfg/cfg.h"
#include "oslib/http_client.h"
#include "version.h"

#if defined(_WIN32)
#include <Windows.h>

#include <nowide/stackstring.hpp>
#elif defined(__APPLE__) && !defined(TARGET_IPHONE)
#include <libproc.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#elif defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
#include <libgen.h>
#include <linux/limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static constexpr size_t MaxDownloadSize = 30 * 1024 * 1024;

bool gdxsv_copy_then_remove(const std::string& from, const std::string& to) {
	FILE* in = nowide::fopen(from.c_str(), "rb");
	if (in == nullptr) return false;
	FILE* out = nowide::fopen(to.c_str(), "wb");
	if (out == nullptr) {
		std::fclose(in);
		return false;
	}

	bool ok = true;
	std::vector<char> buf(64 * 1024);
	size_t n;
	while ((n = std::fread(buf.data(), 1, buf.size(), in)) != 0) {
		if (std::fwrite(buf.data(), 1, n, out) != n) {
			ok = false;
			break;
		}
	}
	ok = ok && !std::ferror(in);
#if !defined(_WIN32)
	// Keeps the executable bit of the new flycast binary.
	struct stat st;
	if (ok && fstat(fileno(in), &st) == 0) fchmod(fileno(out), st.st_mode & 07777);
#endif
	std::fclose(in);
	ok = std::fclose(out) == 0 && ok;
	if (!ok) {
		nowide::remove(to.c_str());
		return false;
	}
	nowide::remove(from.c_str());
	return true;
}

bool gdxsv_rename_file(const std::string& from, const std::string& to) {
	if (nowide::rename(from.c_str(), to.c_str()) == 0) return true;
	// Downloads are staged in /tmp, which is a tmpfs on many Linux distributions:
	// rename() into the data or executable directory then fails with EXDEV.
	if (errno != EXDEV) return false;
	return gdxsv_copy_then_remove(from, to);
}

static const std::string ReleaseFileName =
#if HOST_CPU == CPU_X64
#if defined(_WIN32)
	"flycast-gdxsv-windows.zip";
#elif defined(__APPLE__) && !defined(TARGET_IPHONE)
	"flycast-gdxsv-macos-x86_64.zip";
#elif defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
	"flycast-gdxsv-linux-x86_64.zip";
#else
	"";
#endif
#else
	"";
#endif

static const std::string DefaultFlycastName =
#if defined(_WIN32)
	"flycast-gdxsv.exe";
#elif defined(__APPLE__) && !defined(TARGET_IPHONE)
	"Flycast-gdxsv.app";
#elif defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
		"flycast-gdxsv";
#else
		"";
#endif

static const std::string ReleaseAppImageName = "flycast-gdxsv-x86_64.AppImage";
static const std::string ReleaseSumsFileName = "SHA256SUMS.txt";
static const std::string ReleaseDownloadPrefix = "https://github.com/inada-s/flycast/releases/download/";
static constexpr size_t MaxSumsSize = 64 * 1024;

namespace {

std::string find_sha256(const std::vector<u8>& sums, const std::string& file_name) {
	const std::string text(sums.begin(), sums.end());
	size_t pos = 0;
	while (pos < text.size()) {
		size_t end = text.find('\n', pos);
		if (end == std::string::npos) end = text.size();
		std::string line = text.substr(pos, end - pos);
		pos = end + 1;
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.size() < 66 || line[64] != ' ' || (line[65] != ' ' && line[65] != '*')) continue;
		if (line.substr(66) != file_name) continue;
		std::string hex = line.substr(0, 64);
		for (auto& c : hex) {
			if (c >= 'A' && c <= 'F') c = c - 'A' + 'a';
			if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return "";
		}
		return hex;
	}
	return "";
}

std::vector<std::string> split_path(const std::string& path) {
	std::vector<std::string> parts;
	size_t pos = 0;
	while (true) {
		const size_t end = path.find('/', pos);
		parts.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
		if (end == std::string::npos) break;
		pos = end + 1;
	}
	return parts;
}

bool is_safe_entry_name(const std::string& name) {
	if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos || name.find(':') != std::string::npos) return false;
	const auto parts = split_path(name);
	for (size_t i = 0; i < parts.size(); i++) {
		// Empty and "." parts would skew the symlink depth count.
		if (parts[i] == ".." || parts[i] == "." || (parts[i].empty() && i + 1 != parts.size())) return false;
	}
	return true;
}

bool is_symlink_target_inside(const std::string& link_name, const std::string& target) {
	if (target.empty() || target.front() == '/' || target.find('\\') != std::string::npos || target.find(':') != std::string::npos) {
		return false;
	}
	// ".." after a name could climb out of another symlink's target: only leading ".." are allowed.
	int depth = static_cast<int>(split_path(link_name).size()) - 1;
	bool leading = true;
	for (const auto& part : split_path(target)) {
		if (part == "..") {
			if (!leading || --depth < 0) return false;
		} else if (!part.empty() && part != ".") {
			leading = false;
		}
	}
	return true;
}

#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
// Set by the AppImage runtime to the .AppImage file; /proc/self/exe points into its read-only mount.
std::string appimage_path() {
	const char* path = std::getenv("APPIMAGE");
	if (path == nullptr || *path == '\0' || !file_exists(path)) return "";
	return path;
}

bool install_appimage(const std::string& source_path, const std::string& appimage) {
	const auto new_path = appimage + ".new";
	const auto backup_path = appimage + ".backup";
	nowide::remove(new_path.c_str());
	if (!gdxsv_rename_file(source_path, new_path)) {
		ERROR_LOG(COMMON, "failed to move the new AppImage to %s", new_path.c_str());
		return false;
	}
	struct stat st;
	if (stat(appimage.c_str(), &st) != 0 || chmod(new_path.c_str(), st.st_mode & 07777) != 0) {
		ERROR_LOG(COMMON, "failed to copy the permissions of %s", appimage.c_str());
		nowide::remove(new_path.c_str());
		return false;
	}
	nowide::remove(backup_path.c_str());
	if (nowide::rename(appimage.c_str(), backup_path.c_str()) != 0) {
		ERROR_LOG(COMMON, "failed to rename %s", appimage.c_str());
		nowide::remove(new_path.c_str());
		return false;
	}
	if (nowide::rename(new_path.c_str(), appimage.c_str()) != 0) {
		ERROR_LOG(COMMON, "failed to rename %s", new_path.c_str());
		nowide::rename(backup_path.c_str(), appimage.c_str());
		return false;
	}
	return true;
}
#endif

}  // namespace

void GdxsvUpdate::Reset() {
	fetch_latest_version_future_ = {};
	download_buf_.clear();
	download_buf_.shrink_to_fit();
}

bool GdxsvUpdate::IsUpdateAvailable() {
	if (!fetch_latest_version_future_.valid()) {
		FetchLatestVersionInfo();
		return false;
	}

	if (!future_is_ready(fetch_latest_version_future_)) {
		return false;
	}

	const auto& v = fetch_latest_version_future_.get();
	return v.is_new_version && !v.download_url.empty();
}

std::string GdxsvUpdate::GetLatestVersionTag() const {
	verify(future_is_ready(fetch_latest_version_future_));
	const auto& v = fetch_latest_version_future_.get();
	return v.version_tag;
}

void GdxsvUpdate::FetchLatestVersionInfo() {
	if (fetch_latest_version_future_.valid()) {
		return;
	}
#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
	if (const auto appimage = appimage_path(); !appimage.empty()) nowide::remove((appimage + ".backup").c_str());
#endif

	const auto future_fn = [this]() -> LatestVersionInfo {
		LatestVersionInfo latest{};
		std::vector<u8> dl;
		std::string content_type;
		http::init();
		const std::string url =
			config::loadStr("gdxsv", "UpdateCheckUrl", "https://api.github.com/repos/inada-s/flycast/releases/latest");
		const int rc = http::get(url, dl, content_type);
		if (rc != 200) {
			ERROR_LOG(COMMON, "version check failure: %s", url.c_str());
			return latest;
		}

		HandleReleaseJSON(std::string(dl.begin(), dl.end()), latest);
		NOTICE_LOG(COMMON, "update check: latest %s, newer %d, download %d", latest.version_tag.c_str(),
				   latest.is_new_version, !latest.download_url.empty());
		return latest;
	};

	fetch_latest_version_future_ = std::async(std::launch::async, future_fn).share();
}

bool GdxsvUpdate::IsSupportSelfUpdate() {
#if defined(_WIN32)
	return true;
#elif defined(__APPLE__) && !defined(TARGET_IPHONE)
	return true;
#elif defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
	return !ReleaseFileName.empty() && !appimage_path().empty();
#else
	return false;
#endif
}

bool GdxsvUpdate::IsAppTranslocated() {
#if defined(__APPLE__) && !defined(TARGET_IPHONE)
	return GetExecutablePath().find("/AppTranslocation/") != std::string::npos;
#else
	return false;
#endif
}

void GdxsvUpdate::HandleReleaseJSON(const std::string& json_string, LatestVersionInfo& out) {
	const std::regex tag_name_regex(R"|#|("tag_name":"(.*?)")|#|");
	const std::string version_prefix = "gdxsv-";
	const std::regex semver_regex(R"|#|(^([0-9]+)\.([0-9]+)\.([0-9]+)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?(?:\+[0-9A-Za-z-]+)?$)|#|");

	std::string latest_tag_name;
	std::string latest_download_url;
	std::string latest_sums_url;
	size_t latest_download_size = 0;

	try {
		nlohmann::json v = nlohmann::json::parse(json_string);
		latest_tag_name = v.at("tag_name");
		for (auto e : v.at("assets")) {
			std::string name = e.at("name");
			if (name == ReleaseFileName) {
				latest_download_url = e.at("browser_download_url");
				latest_download_size = e.at("size");
			} else if (name == ReleaseSumsFileName) {
				latest_sums_url = e.at("browser_download_url");
			}
		}
	} catch (const nlohmann::json::exception& e) {
		WARN_LOG(COMMON, "json parse failure: %s", e.what());
	}

	if (latest_tag_name.empty()) return;

	const std::string release_dir = ReleaseDownloadPrefix + latest_tag_name + "/";
	if (latest_download_url != release_dir + ReleaseFileName || latest_sums_url != release_dir + ReleaseSumsFileName) {
		latest_download_url.clear();
	}

	auto trim_prefix = [&version_prefix](const std::string& s) {
		if (s.size() < version_prefix.size()) return s;
		if (version_prefix == s.substr(0, version_prefix.size())) return s.substr(version_prefix.size());
		return s;
	};

	std::smatch match;

	auto current_version_str = trim_prefix(std::string(GIT_VERSION));
	if (!std::regex_match(current_version_str, match, semver_regex)) return;
	if (match.size() < 4) return;
	auto current_version = std::tuple<int, int, int>(std::stoi(match.str(1)), std::stoi(match.str(2)), std::stoi(match.str(3)));

	auto latest_version_str = trim_prefix(latest_tag_name);
	if (!std::regex_match(latest_version_str, match, semver_regex)) return;
	if (match.size() < 4) return;
	auto latest_version = std::tuple<int, int, int>(std::stoi(match.str(1)), std::stoi(match.str(2)), std::stoi(match.str(3)));

	out.version = latest_version_str;
	out.version_tag = latest_tag_name;
	out.download_url = latest_download_url;
	out.sums_url = latest_sums_url;
	out.download_size = latest_download_size;
	out.is_new_version = current_version < latest_version;
}

std::string GdxsvUpdate::DownloadPageURL() { return "https://github.com/inada-s/flycast/releases/latest/"; }

std::string GdxsvUpdate::GetFlycastFileNameWithVersion(const std::string& version) {
	const auto dot_pos = DefaultFlycastName.find_last_of('.');
	if (dot_pos == std::string::npos) {
		// No extension
		return DefaultFlycastName + "-" + version;
	}

	const auto base_name = DefaultFlycastName.substr(0, dot_pos);
	const auto ext = DefaultFlycastName.substr(dot_pos);
	return base_name + "-" + version + ext;
}

std::string GdxsvUpdate::GetExecutablePath() {
#if defined(_WIN32)
	wchar_t module_file_name[_MAX_PATH + 1];
	GetModuleFileNameW(NULL, module_file_name, _MAX_PATH);
	nowide::stackstring nws;
	if (nws.convert(module_file_name)) {
		return nws.get();
	}
	return "";
#elif defined(__APPLE__) && defined(__MACH__)
	std::string path;
	char buffer[PROC_PIDPATHINFO_MAXSIZE];
	if (proc_pidpath(getpid(), buffer, sizeof(buffer)) > 0) {
		return std::string(buffer);
	}
	return "";
#else
	char result[PATH_MAX] = {};
	ssize_t count = readlink("/proc/self/exe", result, PATH_MAX);
	const char* path;
	if (count != -1) {
		return std::string(dirname(result));
	}
	return "";
#endif
}

std::string GdxsvUpdate::GetTempDir() {
#if defined(_WIN32)
	wchar_t temp_path[_MAX_PATH + 1];
	GetTempPathW(_MAX_PATH, temp_path);
	nowide::stackstring nws;
	if (!nws.convert(temp_path)) return "";
	auto result = std::string(nws.get());
	if (result.back() == '/' || result.back() == '\\') result.pop_back();
	return result;
#else
	return "/tmp";
#endif
}

static std::string get_file_name(const std::string& file_path) {
	const auto pos = get_last_slash_pos(file_path);
	if (pos == std::string::npos) {
		return "";
	}

	return file_path.substr(pos + 1);
}

std::shared_future<bool> GdxsvUpdate::StartSelfUpdate() {
	verify(future_is_ready(fetch_latest_version_future_));

	auto update_fn = [this]() -> bool {
#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
		auto executable_path = appimage_path();
#else
		auto executable_path = GetExecutablePath();
#endif
		if (!file_exists(executable_path)) {
			ERROR_LOG(COMMON, "GetExecutablePath failure: %s", executable_path.c_str());
			return false;
		}

#if defined(__APPLE__)
		{
			// Fix Flycast.app/Contents/MacOS/Flycast to Flycast.app
			const auto pos = executable_path.find_last_of('.');
			if (pos == std::string::npos) {
				return false;
			}
			if (executable_path.substr(pos, 4) != ".app") {
				return false;
			}
			executable_path = executable_path.substr(0, pos + 4);
		}
#endif

		const auto& latest = fetch_latest_version_future_.get();
		if (get_file_name(latest.download_url) != ReleaseFileName) {
			ERROR_LOG(COMMON, "unexcpected download file");
			return false;
		}

		if (MaxDownloadSize < latest.download_size) {
			ERROR_LOG(COMMON, "latest version is too big");
			return false;
		}

		std::string content_type;
		download_buf_.clear();
		download_buf_.reserve(latest.download_size);
		http::init();
		const int rc = http::get(latest.download_url, download_buf_, content_type);

		if (rc != 200) {
			ERROR_LOG(COMMON, "download failure: %s", latest.download_url.c_str());
			return false;
		}

		if (download_buf_.size() != latest.download_size) {
			ERROR_LOG(COMMON, "invalid size e:%ld a:%ld", latest.download_size, download_buf_.size());
			return false;
		}

		std::vector<u8> sums;
		if (http::get(latest.sums_url, sums, content_type) != 200 || MaxSumsSize < sums.size()) {
			ERROR_LOG(COMMON, "%s download failure", ReleaseSumsFileName.c_str());
			return false;
		}
		const std::string expected = find_sha256(sums, ReleaseFileName);
		const std::string actual = gdxsv_sha256_hex(download_buf_.data(), download_buf_.size());
		if (expected.empty() || expected != actual) {
			ERROR_LOG(COMMON, "%s: SHA-256 %s, %s lists %s", ReleaseFileName.c_str(), actual.c_str(), ReleaseSumsFileName.c_str(),
					  expected.empty() ? "none" : expected.c_str());
			return false;
		}

		const auto tmp_dir = GetTempDir() + "/" + latest.version_tag;
		if (tmp_dir.empty()) {
			ERROR_LOG(COMMON, "GetTempDir failure");
			return false;
		}

		if (!file_exists(tmp_dir) && !make_directory(tmp_dir)) {
			ERROR_LOG(COMMON, "cannot access tmp_dir");
			return false;
		}

		const auto download_file_path = tmp_dir + "/" + ReleaseFileName;
		auto fp = nowide::fopen(download_file_path.c_str(), "wb");
		if (fp == nullptr) {
			ERROR_LOG(COMMON, "fopen failure: %s", download_file_path.c_str());
			return false;
		}

		const auto written = std::fwrite(download_buf_.data(), 1, download_buf_.size(), fp);
		std::fclose(fp);
		if (written != download_buf_.size()) {
			ERROR_LOG(COMMON, "fwrite failure");
			return false;
		}

		download_buf_.clear();
		download_buf_.shrink_to_fit();

		if (!ExtractZipFile(download_file_path, tmp_dir)) {
			ERROR_LOG(COMMON, "Extract zip failure");
			return false;
		}

#if defined(__APPLE__) && !defined(TARGET_IPHONE)
		return InstallMacUpdate(tmp_dir + "/" + DefaultFlycastName, executable_path);
#elif defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
		return install_appimage(tmp_dir + "/" + ReleaseAppImageName, executable_path);
#else
		const auto executable_dir = executable_path.substr(0, get_last_slash_pos(executable_path));
		const auto new_version_path = executable_dir + "/" + GetFlycastFileNameWithVersion(latest.version);

		if (!gdxsv_rename_file(tmp_dir + "/" + DefaultFlycastName, new_version_path)) {
			ERROR_LOG(COMMON, "failed to move latest version");
			return false;
		}

		if (get_file_name(executable_path) == DefaultFlycastName) {
			// overwrite the binary
			const auto old_version_path = executable_dir + "/" + GetFlycastFileNameWithVersion("old");
			if (file_exists(old_version_path)) {
				nowide::remove(old_version_path.c_str());
			}

			nowide::rename(executable_path.c_str(), old_version_path.c_str());
			nowide::rename(new_version_path.c_str(), executable_path.c_str());
		}

		return true;
#endif
	};

	return std::async(std::launch::async, update_fn).share();
}

bool GdxsvUpdate::ExtractZipFile(const std::string& zip_path, const std::string& dst_path) {
	auto zip_file = nowide::fopen(zip_path.c_str(), "rb");
	if (zip_file == nullptr) {
		ERROR_LOG(COMMON, "ExtractZipFile: fopen zip_path failure");
		return false;
	}

	zip_error_t error;
	zip_source_t* source = zip_source_filep_create(zip_file, 0, -1, &error);
	if (source == nullptr) {
		ERROR_LOG(COMMON, "ExtractZipFile: zip_source_filep_create failure: %s", error.str);
		std::fclose(zip_file);
		return false;
	}
	// From here the source owns zip_file: freeing the source closes it.

	auto zip = zip_open_from_source(source, ZIP_RDONLY, &error);
	if (zip == nullptr) {
		ERROR_LOG(COMMON, "ExtractZipFile: zip_open_from_source failure: %s", error.str);
		zip_source_free(source);
		return false;
	}

	bool result = true;
	std::vector<std::string> symlinks;
	auto num_entries = zip_get_num_entries(zip, 0);
	if (num_entries < 0) {
		ERROR_LOG(COMMON, "ExtractZipFile: zip_get_num_entries failure");
		result = false;
	}

	for (int i = 0; i < num_entries && result; i++) {
		const char* entry_name = zip_get_name(zip, i, 0);
		std::string name(entry_name ? entry_name : "");	// NOTE: need nowide?
		if (name.empty()) {
			ERROR_LOG(COMMON, "ExtractZipFile: zip_get_name");
			result = false;
			break;
		}

		bool under_symlink = false;
		for (const auto& link : symlinks) {
			if (name.compare(0, link.size() + 1, link + "/") == 0) under_symlink = true;
		}
		if (!is_safe_entry_name(name) || under_symlink) {
			ERROR_LOG(COMMON, "ExtractZipFile: refused entry name: %s", name.c_str());
			result = false;
			break;
		}

		zip_uint8_t opsys = 0;
		zip_uint32_t attributes = 0;
		zip_file_get_external_attributes(zip, i, 0, &opsys, &attributes);

		if (name.back() == '/') {
			name.pop_back();
			const auto dir = dst_path + "/" + name;
			if (!file_exists(dir) && !make_directory(dir.c_str())) {
				ERROR_LOG(COMMON, "ExtractZipFile: make_directory failure: %s", name.c_str());
				result = false;
				break;
			}
			continue;
		}

		constexpr uint32_t FA_IFREG = 0100000;
		constexpr uint32_t FA_IFLNK = 0120000;
		FILE* wfp = nullptr;
		zip_file_t* zfp = nullptr;

		do {
			zfp = zip_fopen_index(zip, i, 0);
			if (zfp == nullptr) {
				ERROR_LOG(COMMON, "ExtractZipFile: zip_fopen_index failure");
				result = false;
				break;
			}

			char buf[4096];
			zip_int64_t read_bytes = 0;

			if (opsys == ZIP_OPSYS_UNIX && ((attributes >> 16) & FA_IFLNK) == FA_IFLNK) {
#if defined(__APPLE__) && !defined(TARGET_IPHONE) || defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
				read_bytes = zip_fread(zfp, buf, sizeof(buf) - 1);
				if (read_bytes < 0) {
					ERROR_LOG(COMMON, "ExtractZipFile: zip_fread failure");
					result = false;
					break;
				}
				buf[read_bytes] = '\0';
				if (!is_symlink_target_inside(name, buf)) {
					ERROR_LOG(COMMON, "ExtractZipFile: refused symlink: %s -> %s", name.c_str(), buf);
					result = false;
					break;
				}
				symlinks.push_back(name);
				auto dst = dst_path + "/" + name;
				if (file_exists(dst)) {
					nowide::remove(dst.c_str());
				}
				if (symlink(buf, dst.c_str()) != 0) {
					ERROR_LOG(COMMON, "ExtractZipFile: symlink failure: %d", errno);
					result = false;
					break;
				}
#else
				ERROR_LOG(COMMON, "ExtractZipFile: symlink is not supported");
				result = false;
				break;
#endif
				break;
			}

			wfp = nowide::fopen((dst_path + "/" + name).c_str(), "wb");
			if (wfp == nullptr) {
				ERROR_LOG(COMMON, "ExtractZipFile: nowide::fopen failure");
				result = false;
				break;
			}

			while (0 < (read_bytes = zip_fread(zfp, buf, sizeof(buf)))) {
				std::fwrite(buf, 1, read_bytes, wfp);
			}

			if (opsys == ZIP_OPSYS_UNIX && ((attributes >> 16) & FA_IFREG) == FA_IFREG) {
#if defined(__APPLE__) && !defined(TARGET_IPHONE) || defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
				fchmod(fileno(wfp), attributes >> 16);
#endif
			}
		} while (0);
		if (wfp != nullptr) fclose(wfp);
		if (zfp != nullptr) zip_fclose(zfp);
	}

	zip_close(zip);
	return result;
}

float GdxsvUpdate::SelfUpdateProgress() const {
	verify(future_is_ready(fetch_latest_version_future_));

	const auto& latest = fetch_latest_version_future_.get();

	if (latest.download_size == 0) {
		return 0;
	}

	return static_cast<float>(download_buf_.size()) / latest.download_size;
}

GdxsvUpdate gdxsv_update;
