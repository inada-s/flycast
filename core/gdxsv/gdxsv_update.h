#pragma once

#include <future>
#include <string>
#include <vector>

class GdxsvUpdate {
   public:
	void Reset();
	bool IsUpdateAvailable();
	void FetchLatestVersionInfo();
	std::string GetLatestVersionTag() const;
	static bool IsSupportSelfUpdate();
	static bool IsAppTranslocated();
	static std::string DownloadPageURL();
	std::shared_future<bool> StartSelfUpdate();
	float SelfUpdateProgress() const;

   private:
	struct LatestVersionInfo {
		bool is_new_version = false;
		std::string version;
		std::string version_tag;
		std::string download_url;
		std::string sums_url;
		size_t download_size = 0;
	};

	static void HandleReleaseJSON(const std::string& json_string, LatestVersionInfo& out);
	static bool ExtractZipFile(const std::string& zip_path, const std::string& dst_path);
	static std::string GetFlycastFileNameWithVersion(const std::string& version);
	static std::string GetExecutablePath();
	static std::string GetTempDir();
#if defined(__APPLE__) && !defined(TARGET_IPHONE)
	static bool InstallMacUpdate(const std::string& source_path, const std::string& app_path);
#endif

	std::shared_future<LatestVersionInfo> fetch_latest_version_future_;
	std::vector<uint8_t> download_buf_;
};

extern GdxsvUpdate gdxsv_update;

// rename(), or a copy and remove when the two paths are on different filesystems.
bool gdxsv_rename_file(const std::string& from, const std::string& to);
bool gdxsv_copy_then_remove(const std::string& from, const std::string& to);
