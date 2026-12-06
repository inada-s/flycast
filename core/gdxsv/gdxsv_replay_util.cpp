#include "gdxsv_replay_util.h"
#include "gdxsv_translation.h"
#include "gdxsv_config.h"

#include <sys/stat.h>
#include <sys/types.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef _WIN32
#define stat _stat
#define WIN32_LEAN_AND_MEAN
// clang-format off
#include <windows.h>
#include <shellapi.h>
// clang-format on
#endif

#include "dirent.h"
#include "gdxsv.h"
#include "gdxsv_camera.h"
#include "gdxsv_multi_pov.h"
#include "gdxsv_multi_pov_viewer.h"
#include "gdxsv_replay_fetch.h"
#include "json.hpp"
#include "libs.h"
#ifdef _WIN32
#undef stat  // Undefine the macro before including directory.h to use flycast::stat()
#endif
#include "oslib/directory.h"
#include "oslib/oslib.h"
#include "oslib/i18n.h"
#include "oslib/http_client.h"
#include "ui/gui_util.h"
#include "ui/IconsFontAwesome6.h"
#include "stdclass.h"

#include <sstream>
#include <locale>
#include <xxhash.h>
#include <future>
#include <optional>
#include <thread>
#include <algorithm>
#include <chrono>
#include <map>
#include <set>

// For macOS
std::string os_PrecomposedString(std::string string);

using i18n::T;

namespace {

static const char* ms_names(int id) {
	return GdxsvLanguage::GetMSName(id);
}

std::vector<int> parse_csv_ints(const std::string& s) {
	std::vector<int> result;
	if (s.empty()) return result;
	std::istringstream iss(s);
	std::string token;
	while (std::getline(iss, token, ',')) {
		result.push_back(std::atoi(token.c_str()));
	}
	return result;
}

struct UserEntry {
	std::string user_id;
	std::string name;
	int battle_count;
	int win_count;
	int lose_count;
	int kill_count;
	int renpo_battle_count;
	int renpo_win_count;
	int renpo_lose_count;
	int renpo_kill_count;
	int zeon_battle_count;
	int zeon_win_count;
	int zeon_lose_count;
	int zeon_kill_count;
	int daily_battle_count;
	int daily_win_count;
	int daily_lose_count;
};

struct ReplayEntry {
	std::string disk;
	std::vector<proto::BattleLogUser> users;
	int round = 0;
	int renpo_win = 0;
	int zeon_win = 0;
	time_t start_unix = 0;
	std::string replay_url;
	std::string round_win;
	std::vector<std::string> user_used_ms_list;
	int play_count = -1; // Not present in local recordings.
	std::string filename;
	std::string battle_code;
	time_t end_unix = 0;
	std::string close_reason;
	bool readable = true;
};

constexpr size_t kLocalReplayPageSize = 100;
struct LocalReplayPage {
	std::vector<ReplayEntry> entries;
	size_t page = 0;
	size_t page_count = 1;
};

std::shared_future<LocalReplayPage> local_replays_future;
size_t local_replay_page = 0;
std::string selected_replay_file;
std::string broken_replay_path;
struct PendingReplayStart {
	std::string replay_file;
	int pov;
	bool four_screen;
	GdxsvPovMode pov_mode;
	bool from_test;
	std::string live_battle_code;
};
std::optional<PendingReplayStart> pending_replay_start;
std::set<std::string> local_favorites;
std::string local_favorites_dir; // the folder local_favorites was read from
std::string local_replays_dir;   // the folder local_replays_future lists
bool local_favorites_only = false;
std::future<bool> server_favorite_download;
std::string server_favorite_download_name;
std::string server_favorite_failed_name;

std::vector<std::string> search_user_ids;
std::vector<std::string> search_user_names;
std::vector<std::string> search_pilot_names;
std::string search_lobby_id;
unsigned int search_no_of_players;
std::string search_battle_code;
int search_ranking = -1;
std::string search_disk;
bool search_reverse;
int search_used_ms = -1;

bool select_server_tab = false;

void fetch_new_results(bool reset_page = true);

// Matches maxReplayPlayerFilters in the server's replay API.
constexpr size_t kMaxPlayerFilters = 4;

const char* player_filter_disabled_hint(const std::vector<std::string>& filters, const std::string& value) {
	if (value.empty())
		return T("Empty values cannot be used as filters.");
	if (std::find(filters.begin(), filters.end(), value) != filters.end())
		return T("This filter is already applied.");
	if (filters.size() >= kMaxPlayerFilters)
		return T("Up to four filters per field. Remove one to add another.");
	return nullptr;
}

bool add_player_filter(std::vector<std::string>& filters, const std::string& value) {
	if (player_filter_disabled_hint(filters, value) != nullptr)
		return false;
	filters.push_back(value);
	return true;
}

int filtered_replay_pov(const std::vector<proto::BattleLogUser>& users) {
	const auto name_matches = [](const std::string& name, const std::vector<std::string>& filters) {
		return std::any_of(filters.begin(), filters.end(), [&](const std::string& filter) {
			return ImStristr(name.c_str(), nullptr, filter.c_str(), nullptr) != nullptr;
		});
	};
	// Different filters may identify different participants. Prefer the first
	// matching slot, using exact IDs and partial names like the filter UI.
	for (size_t i = 0; i < users.size(); ++i) {
		const auto& user = users[i];
		if (std::find(search_user_ids.begin(), search_user_ids.end(), user.user_id()) != search_user_ids.end() ||
			name_matches(user.user_name(), search_user_names) || name_matches(user.pilot_name(), search_pilot_names))
			return static_cast<int>(i);
	}
	return users.empty() ? -1 : 0;
}

std::string replay_api_url(const char* path) {
	return config::loadStr("gdxsv", "ReplayApiUrl", "https://lbs.gdxsv.net:8443/lbs") + path;
}

bool replay_url_allowed(const std::string& url) { return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0; }

std::shared_future<std::vector<UserEntry>> fetch_user_entry_future_;
int fetch_user_entry_http_status;

std::shared_future<std::vector<ReplayEntry>> fetch_replay_entry_future_;
int fetch_replay_entry_http_status;
bool replay_results_dirty = false;

bool replay_results_ready() {
	return !replay_results_dirty && future_is_ready(fetch_replay_entry_future_);
}

// One in-progress battle from /lbs/status, joining active_games with the
// battle_users that belong to it.
struct LiveEntry {
	std::string battle_code;
	std::string disk;
	std::string state;
	int lobby_id = 0;
	bool live_spectate = false;
	int spectators = 0;
	time_t updated_unix = 0;
	std::vector<proto::BattleLogUser> users;
};

std::shared_future<std::vector<LiveEntry>> fetch_live_entry_future_;
int fetch_live_entry_http_status;
std::chrono::steady_clock::time_point live_last_fetch_;

// The last good result stays on screen while the next fetch is in flight -
// otherwise the list blinks out every refresh. Only the very first load has
// nothing to show.
std::vector<LiveEntry> live_entries_;
bool live_first_load_ = true;

// By battle_code, not by index: battles come and go between refreshes, so an
// index would silently end up pointing at a different battle.
std::string selected_live_battle_code;

// Battles start and end while the tab is open, so the list refreshes itself.
// /lbs/status collapses concurrent requests with singleflight, so this is
// cheap on the server; polling only runs while the tab is actually visible.
constexpr int kLiveRefreshSeconds = 10;
int selected_replay_entry_index = -1;

int entry_paging = 0;
char page_buf[4] = "1";
int pov_index = -1;
ImVec2 normal_padding;
float scaling;

const std::array<std::array<const char*, 2>, 17> lobby_data{{{"Taklamakan Desert", "2"},
															 {"Black Sea Forest", "4"},
															 {"Odessa", "5"},
															 {"Belfast", "6"},
															 {"New York", "9"},
															 {"Grand Canyon", "10"},
															 {"Jaburo", "11"},
															 {"UG Complex", "12"},
															 {"Solomon", "13"},
															 {"Solomon (Space)", "14"},
															 {"A Baoa Qu (Space)", "15"},
															 {"A Baoa Qu (Outter)", "16"},
															 {"A Baoa Qu (Inner)", "17"},
															 {"Sat.Orbit 1", "19"},
															 {"Sat.Orbit 2", "20"},
															 {"SIDE 6 (Space)", "21"},
															 {"SIDE 7 (Inner)", "22"}}};

// active_games carries no start time, only when the record was last touched -
// which for a battle still in progress is when it started.
time_t parse_iso8601(const std::string& v) {
	std::tm tm{};
	int frac = 0;
	char sign = '+';
	int off_h = 0, off_m = 0;
	if (sscanf(v.c_str(), "%d-%d-%dT%d:%d:%d.%d%c%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &frac,
			   &sign, &off_h, &off_m) < 6) {
		return 0;
	}
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	// timegm is POSIX. Windows spells it _mkgmtime, in both MinGW and MSVC.
#ifdef _WIN32
	const time_t utc = _mkgmtime(&tm);
#else
	const time_t utc = timegm(&tm);
#endif
	const time_t offset = (off_h * 3600 + off_m * 60) * (sign == '-' ? -1 : 1);
	return utc - offset;
}

// "dc1"/"dc2" are internal names. Players call the two discs MUJI and DX, which
// is what the Server tab's own disk filter buttons already say.
const char* disk_display_name(const std::string& disk) {
	if (disk == "dc1") return "MUJI";
	if (disk == "dc2") return "DX";
	return disk.c_str();
}

// Translated, so the Live list reads the same as the Server tab's filter.
const char* lobby_name_by_id(int lobby_id) {
	const auto id = std::to_string(lobby_id);
	for (const auto& row : lobby_data) {
		if (id == row[1]) return GdxsvLanguage::gdxT(row[0]);
	}
	return nullptr;
}

void textCentered(const std::string& text) {
	auto windowWidth = ImGui::GetWindowSize().x;
	auto textWidth = ImGui::CalcTextSize(text.c_str()).x;
	ImGui::SetCursorPosX((windowWidth - textWidth) * 0.5f);
	ImGui::Text(text.c_str());
};

void gdxsv_replay_draw_forces(const bool is_renpo, const std::vector<int>& force_index, int& user_index,
							  const std::vector<proto::BattleLogUser>& users, bool server_tab) {
	ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 2.0f * scaling);

	if (is_renpo) {
		ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(.42f, .79f, .99f, 1));
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(.055f, .122f, .227f, .3f));
	} else {
		ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(.97f, .23f, .35f, 1));
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(.196f, .07f, .05f, .3f));
	}

	for (int i : force_index) {
		if (i != force_index.front()) ImGui::SameLine();
		const auto& user = users[user_index];
		auto pos = ImGui::GetCursorPos();
		if (ImGui::Selectable(("##pov_" + std::to_string(user_index)).c_str(), (pov_index == user_index), 0, ScaledVec2(180, 90))) {
			if (pov_index == user_index) {
				pov_index = -1;
			} else {
				pov_index = user_index;
			}
		}
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
			ImGui::SetTooltip("%s", T(server_tab ? "Right-click to copy or filter" : "Right-click to copy or filter on Server"));
		if (ImGui::BeginPopupContextItem(nullptr, ImGuiPopupFlags_MouseButtonRight)) {
			auto field_menu = [server_tab](const char* name, const std::string& value, std::vector<std::string>& filters) {
				const std::string label = std::string(name) + ": " + (value.empty() ? T("(empty)") : value) + "###" + name;
				if (ImGui::BeginMenu(label.c_str())) {
					if (ImGui::MenuItem(T("Copy")))
						ImGui::SetClipboardText(value.c_str());
					const std::string filter_label = strprintf(T(server_tab ? "Filter by %s" : "Filter by %s (Server)"), name);
					const char* disabled_hint = player_filter_disabled_hint(filters, value);
					if (ImGui::MenuItem(filter_label.c_str(), nullptr, false, disabled_hint == nullptr) &&
						add_player_filter(filters, value)) {
						fetch_new_results();
						select_server_tab = true;
					}
					if (disabled_hint != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
						ImGui::SetTooltip("%s", disabled_hint);
					ImGui::EndMenu();
				}
			};
			field_menu("ID", user.user_id(), search_user_ids);
			field_menu("HN", user.user_name(), search_user_names);
			field_menu("PN", user.pilot_name(), search_pilot_names);
			ImGui::EndPopup();
		}
		ImGui::SetCursorPos(ImVec2(pos.x, pos.y));
		ImGui::BeginChild(ImGui::GetID(("gdxsv_replay_file_detail_renpo_" + std::to_string(i)).c_str()), ScaledVec2(180, 90), true,
						  ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs);
		textCentered("ID: " + user.user_id());
		textCentered("HN: " + user.user_name());
		textCentered("PN: " + user.pilot_name());
		ImGui::EndChild();
		user_index++;
	}
	ImGui::PopStyleColor();
	ImGui::PopStyleColor();

	ImGui::PopStyleVar();
}

void gdxsv_replay_draw_players(const std::vector<proto::BattleLogUser>& users, bool server_tab) {
	std::vector<int> renpo_index, zeon_index;
	for (int i = 0; i < users.size(); i++) {
		if (users[i].team() == 1) renpo_index.push_back(i);
		if (users[i].team() == 2) zeon_index.push_back(i);
	}
	int user_index = 0;

	gdxsv_replay_draw_forces(true, renpo_index, user_index, users, server_tab);
	gdxsv_replay_draw_forces(false, zeon_index, user_index, users, server_tab);
}

void gdxsv_replay_draw_info(const std::string& battle_code, const std::string& game_disk, const int& users_size,
							const std::string& close_reason, const time_t& start_time, const time_t& end_time,
							const std::vector<proto::BattleLogUser>& users, const std::string& replay_dst, bool server_tab,
							int play_count = -1, const std::string& filename = {}) {
	const bool playable = "dc" + std::to_string(gdxsv.Disk()) == game_disk;

	// Player cards + replay actions first
	gdxsv_replay_draw_players(users, server_tab);

	ImGui::NewLine();

	{
		// The verb once over the views, each button one of them.
		ImGui::TextUnformatted(T("Watch replay"));
		const ImVec2 button_size = ScaledVec2(300, 50);
		auto replay_button = [&](const std::string& label, int pov, bool four_screen, GdxsvPovMode pov_mode,
								 const std::string& disabled_hint) {
			const std::string disabled_label = four_screen && users_size == kGdxsvMultiPovScreens
												   ? std::string(ICON_FA_TABLE_CELLS_LARGE "  ") + T("4 screens unavailable")
												   : disabled_hint;
			std::string button_label = !playable			   ? strprintf(T("Load %s to replay"), disk_display_name(game_disk))
									   : !disabled_hint.empty() ? disabled_label
																: label;
			// Keep each action's ID stable as the selected player or hint changes.
			button_label += four_screen							? "###replay-four-screen"
							: pov_mode == GdxsvPovMode::GodsEye ? "###replay-gods-eye"
																: "###replay-single-screen";
			ImGui::BeginDisabled(!playable || !disabled_hint.empty() || gdxsv_replay_fetch_busy());
			if (ImGui::ButtonEx(button_label.c_str(), button_size))
				gdxsv_start_replay(replay_dst, pov, four_screen, pov_mode);
			ImGui::EndDisabled();
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
				if (!playable)
					ImGui::SetTooltip(T("Load %s to play this replay."), disk_display_name(game_disk));
				else if (!disabled_hint.empty())
					ImGui::SetTooltip("%s", disabled_hint.c_str());
			}
		};

		const bool pov_selected = 0 <= pov_index && pov_index < users_size;
		replay_button(std::string(ICON_FA_PLAY "  ") + strprintf(T("%dP"), pov_index + 1), pov_index, false, GdxsvPovMode::Player,
			pov_selected ? "" : std::string(ICON_FA_ARROW_POINTER "  ") + T("Select a Player"));
		// The god's eye view does not require a selected player either: without one it runs on 1P's console.
		replay_button(std::string(ICON_FA_EYE "  ") + T("God's Eye View"), pov_selected ? pov_index : 0, false,
			GdxsvPovMode::GodsEye, "");
		// Four-screen playback does not require a selected player.
		std::string four_screen_hint;
		if (users_size != kGdxsvMultiPovScreens)
			four_screen_hint = std::string(ICON_FA_TABLE_CELLS_LARGE "  ") + T("4-player battles only");
		else if (const char* reason = gdxsv_multi_pov_viewer_unavailable())
			four_screen_hint = T(reason);
		replay_button(std::string(ICON_FA_TABLE_CELLS_LARGE "  ") + T("4 Screens"), 0, true, GdxsvPovMode::Player,
			four_screen_hint);

		if (pending_replay_start && pending_replay_start->replay_file == replay_dst) {
			ImGui::TextUnformatted(T("Downloading..."));
		} else if (!broken_replay_path.empty() && broken_replay_path == replay_dst) {
			ImGui::TextUnformatted(T("Failed to start replay. The replay file is corrupted or outdated."));
		}
	}

	ImGui::NewLine();

	// Details below
	if (!filename.empty())
		ImGui::TextWrapped(T("Filename: %s"), filename.c_str());
	ImGui::Text(T("BattleCode: %s"), battle_code.c_str());
	ImGui::SameLine();
	if (ImGui::Button((std::string(ICON_FA_CLIPBOARD "  ") + T("Copy")).c_str())) {
		ImGui::SetClipboardText(battle_code.c_str());
	}
	ImGui::SetCursorPos(ImGui::GetCursorPos() + ImVec2(0, -13.0) * scaling);
	ImGui::Text(T("Game: %s"), disk_display_name(game_disk));
	if (play_count >= 0) {
		ImGui::Text(T("Views: %d"), play_count);
	}

	char buf[128] = {0};
	if (start_time != 0 && std::localtime(&start_time) != nullptr) {
		std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&start_time));
		ImGui::Text(T("StartAt: %s"), buf);
	}
	if (end_time != 0 && std::localtime(&end_time) != nullptr) {
		std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&end_time));
		ImGui::Text(T("EndAt: %s"), buf);
	}
	if (!close_reason.empty()) {
		ImGui::Text(T("CloseReason: %s"), close_reason.c_str());
	}
	OptionCheckbox(T("Hide name"), config::GdxReplayHideName, T("Replace player names with generic names"));
	OptionCheckbox(T("Show Ally HP"), config::GdxReplayShowAllyHP, T("Hack the total HP field to display Ally HP"));
	OptionCheckbox(T("Key Display"), config::GdxReplayKeyDisplay, T("Display controller inputs"));
	OptionCheckbox(T("Skip MS Selection"), config::GdxReplaySkipMsSelection, T("Fast-forward through the mobile suit selection screen"));
}

void draw_round_detail(const ReplayEntry& entry) {
	auto round_wins = parse_csv_ints(entry.round_win);
	if (round_wins.empty()) return;

	std::vector<std::vector<int>> user_ms_lists;
	for (const auto& ms_str : entry.user_used_ms_list) {
		user_ms_lists.push_back(parse_csv_ints(ms_str));
	}

	ImGui::Separator();
	ImGui::TextDisabled("%s", T("Round Detail"));

	for (int r = 0; r < (int)round_wins.size(); r++) {
		int win_team = round_wins[r];
		ImGui::Text("R%d", r + 1);
		ImGui::SameLine();
		if (win_team == 1) {
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.42f, .79f, .99f, 1));
			ImGui::Text("%s", GdxsvLanguage::gdxT("Federation"));
		} else if (win_team == 2) {
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.97f, .23f, .35f, 1));
			ImGui::Text("%s", GdxsvLanguage::gdxT("Zeon"));
		} else {
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.5f, .5f, .5f, 1));
			ImGui::TextUnformatted(win_team == -1 ? GdxsvLanguage::gdxT("Draw") : "  -  ");
		}
		ImGui::PopStyleColor();
		ImGui::SameLine();
		std::string renpo_ms, zeon_ms;
		for (int j = 0; j < (int)entry.users.size(); j++) {
			int ms_id = 0;
			if (j < (int)user_ms_lists.size() && r < (int)user_ms_lists[j].size()) {
				ms_id = user_ms_lists[j][r];
			}
			if (ms_id == 0) continue;
			const char* name = (ms_id >= 1 && ms_id <= 41) ? ms_names(ms_id - 1) : "?";
			if (entry.users[j].team() == 1) {
				if (!renpo_ms.empty()) renpo_ms += ", ";
				renpo_ms += name;
			} else {
				if (!zeon_ms.empty()) zeon_ms += ", ";
				zeon_ms += name;
			}
		}
		if (!renpo_ms.empty() || !zeon_ms.empty()) {
			ImGui::Text("%s vs %s", renpo_ms.c_str(), zeon_ms.c_str());
		}
	}
}

bool is_timestamp_replay_filename(const std::string& name) {
	// The lobby generates a 13-digit millisecond battle code: <code>.pb.
	return name.size() == 16 && name.compare(13, 3, ".pb") == 0 &&
		name.find_first_not_of("0123456789") == 13;
}

bool shows_filename(const ReplayEntry& entry) {
	return !entry.filename.empty() && !is_timestamp_replay_filename(entry.filename);
}

std::string local_favorites_path(const std::string& replay_dir) {
	return replay_dir + "/favorites.txt";
}

void load_local_favorites(const std::string& replay_dir) {
	local_favorites.clear();
	local_favorites_dir = replay_dir;
	FILE* fp = nowide::fopen(local_favorites_path(replay_dir).c_str(), "rb");
	if (fp == nullptr)
		return;
	char line[1024];
	while (std::fgets(line, sizeof(line), fp) != nullptr) {
		std::string name(line);
		while (!name.empty() && (name.back() == '\n' || name.back() == '\r'))
			name.pop_back();
		if (!name.empty())
			local_favorites.insert(std::move(name));
	}
	std::fclose(fp);
}

void save_local_favorites(const std::string& replay_dir) {
	FILE* fp = nowide::fopen(local_favorites_path(replay_dir).c_str(), "wb");
	if (fp == nullptr) {
		ERROR_LOG(COMMON, "Failed to save replay favorites");
		return;
	}
	for (const auto& name : local_favorites)
		std::fprintf(fp, "%s\n", name.c_str());
	std::fclose(fp);
}

bool download_replay_file(const std::string& url, const std::string& replay_dir, const std::string& filename) {
	std::vector<u8> data;
	std::string content_type;
	http::init();
	const int rc = http::get(url, data, content_type);
	if (rc != 200) {
		ERROR_LOG(COMMON, "replay download failure rc=%d url=%s", rc, url.c_str());
		return false;
	}
	proto::BattleLogFile log;
	if (!log.ParseFromArray(data.data(), static_cast<int>(data.size()))) {
		ERROR_LOG(COMMON, "downloaded replay is not readable: %s", url.c_str());
		return false;
	}
	if (!file_exists(replay_dir) && !make_directory(replay_dir)) {
		ERROR_LOG(COMMON, "Failed to create replay directory");
		return false;
	}
	const auto path = replay_dir + "/" + filename;
	FILE* fp = nowide::fopen(path.c_str(), "wb");
	if (fp == nullptr) {
		ERROR_LOG(COMMON, "replay save failure: %s", path.c_str());
		return false;
	}
	const bool ok = std::fwrite(data.data(), 1, data.size(), fp) == data.size();
	std::fclose(fp);
	if (!ok)
		nowide::remove(path.c_str());
	return ok;
}

// Server replays become favorites by saving them next to the local recordings.
void draw_server_favorite_button(const std::string& replay_url, const std::string& battle_code) {
	const auto replay_dir = gdxsv_replay_dir();
	if (local_favorites_dir != replay_dir)
		load_local_favorites(replay_dir);
	if (server_favorite_download.valid() && future_is_ready(server_favorite_download)) {
		if (server_favorite_download.get()) {
			local_favorites.insert(server_favorite_download_name);
			save_local_favorites(replay_dir);
			local_replays_future = {};
		} else {
			server_favorite_failed_name = server_favorite_download_name;
		}
	}
	if (battle_code.empty() || battle_code.find_first_of("/\\:.") != std::string::npos)
		return;

	const std::string filename = battle_code + ".pb";
	const bool downloading = server_favorite_download.valid();
	const bool favorite = local_favorites.count(filename) != 0;
	if (downloading && server_favorite_download_name == filename) {
		ImGui::BeginDisabled();
		ImGui::Button((std::string(ICON_FA_STAR "  ") + T("Downloading...") + "###favorite").c_str());
		ImGui::EndDisabled();
		return;
	}
	if (favorite)
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, .8f, .2f, 1.f));
	ImGui::BeginDisabled(downloading && !favorite);
	if (ImGui::Button((std::string(ICON_FA_STAR "  ") + T(favorite ? "Remove from Favorites" : "Add to Favorites") + "###favorite").c_str())) {
		if (favorite) {
			local_favorites.erase(filename);
			save_local_favorites(replay_dir);
			local_replays_future = {};
		} else if (file_exists(replay_dir + "/" + filename)) {
			local_favorites.insert(filename);
			save_local_favorites(replay_dir);
			local_replays_future = {};
		} else if (!replay_url_allowed(replay_url)) {
			ERROR_LOG(COMMON, "replay URL refused: %s", replay_url.c_str());
			server_favorite_failed_name = filename;
		} else {
			server_favorite_failed_name.clear();
			server_favorite_download_name = filename;
			server_favorite_download = std::async(std::launch::async, download_replay_file, replay_url, replay_dir, filename);
		}
	}
	ImGui::EndDisabled();
	if (favorite)
		ImGui::PopStyleColor();
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("%s", T(favorite ? "The saved file stays in the Local tab." : "Save this replay to the Local tab as a favorite."));
	if (server_favorite_failed_name == filename) {
		ImGui::SameLine();
		ImGui::TextUnformatted(T("Failed to download this replay."));
	}
}

LocalReplayPage read_local_replays(const std::string& replay_dir, size_t requested_page,
								   const std::set<std::string>& favorites, bool favorites_only) {
	LocalReplayPage result;
	std::vector<std::string> filenames;
	DIR* dir = flycast::opendir(replay_dir.c_str());
	if (dir == nullptr)
		return result;
	while (auto* file = flycast::readdir(dir)) {
		std::string name(file->d_name);
#ifdef __APPLE__
		name = os_PrecomposedString(name);
#endif
		if (get_file_extension(name) != "pb")
			continue;
		if (favorites_only && favorites.count(name) == 0)
			continue;
		filenames.push_back(std::move(name));
	}
	flycast::closedir(dir);
	// Choose the page using filenames alone, before opening any recordings.
	std::sort(filenames.begin(), filenames.end(), [&favorites](const std::string& a, const std::string& b) {
		const bool a_favorite = favorites.count(a) != 0;
		const bool b_favorite = favorites.count(b) != 0;
		if (a_favorite != b_favorite)
			return a_favorite;
		const bool a_timestamp = is_timestamp_replay_filename(a);
		const bool b_timestamp = is_timestamp_replay_filename(b);
		if (a_timestamp != b_timestamp)
			return !a_timestamp; // Named copies and edited replays come first.
		return a_timestamp ? a > b : a < b;
	});
	if (!filenames.empty())
		result.page_count = 1 + (filenames.size() - 1) / kLocalReplayPageSize;
	result.page = std::min(requested_page, result.page_count - 1);
	const size_t first = result.page * kLocalReplayPageSize;
	const size_t last = first + std::min(kLocalReplayPageSize, filenames.size() - first);
	result.entries.reserve(last - first);
	for (size_t i = first; i < last; ++i) {
		ReplayEntry entry;
		entry.filename = filenames[i];
		entry.replay_url = replay_dir + "/" + entry.filename;
		struct stat info {};
		if (flycast::stat(entry.replay_url.c_str(), &info) == 0)
			entry.start_unix = info.st_mtime;
		proto::BattleLogFile log;
		FILE* fp = nowide::fopen(entry.replay_url.c_str(), "rb");
		entry.readable = fp != nullptr && log.ParseFromFileDescriptor(fileno(fp));
		if (fp != nullptr)
			std::fclose(fp);
		if (entry.readable) {
			entry.disk = log.game_disk();
			entry.battle_code = log.battle_code();
			entry.users.assign(log.users().begin(), log.users().end());
			if (log.start_at() != 0)
				entry.start_unix = log.start_at();
			entry.end_unix = log.end_at();
			entry.close_reason = log.close_reason();
			entry.round = log.start_msg_indexes_size();
			entry.user_used_ms_list.resize(entry.users.size());
			for (int i = 0; i < log.round_data_size(); ++i) {
				const auto& round = log.round_data(i);
				if (i != 0)
					entry.round_win += ",";
				entry.round_win += std::to_string(round.win_team());
				entry.renpo_win += round.win_team() == 1;
				entry.zeon_win += round.win_team() == 2;
				for (int p = 0; p < entry.users.size(); ++p) {
					auto& ms = entry.user_used_ms_list[p];
					if (i != 0)
						ms += ",";
					ms += std::to_string(p < round.used_ms_size() ? round.used_ms(p) : 0);
				}
			}
		}
		result.entries.push_back(std::move(entry));
		// Retain only the small display metadata, never the input stream.
	}
	return result;
}

// Shared by Local and Server.
bool draw_replay_entry(const ReplayEntry& entry, int index, bool selected, bool favorite = false) {
	char timebuf[128] = {};
	if (const auto* local = std::localtime(&entry.start_unix))
		std::strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", local);
	char head[256] = {};
	snprintf(head, sizeof(head), u8"  %s  %s ― %s %d：%d\n\n", favorite ? ICON_FA_STAR : ICON_FA_FILM, timebuf, T("Result:"), entry.renpo_win,
			 entry.zeon_win);
	std::string row = entry.readable ? head : std::string(T("Unable to read replay")) + "\n\n";
	for (int i = 0; i < entry.users.size(); ++i) {
		row += entry.users[i].user_name();
		if (i + 1 < entry.users.size())
			row += entry.users[i + 1].team() != entry.users[i].team() ? " vs " : ", ";
	}
	const bool show_filename = shows_filename(entry);
	if (show_filename)
		row += "\n\n" + entry.filename;
	ImGui::PushID(index);
	auto* drawlist = ImGui::GetWindowDrawList();
	drawlist->ChannelsSplit(2);
	drawlist->ChannelsSetCurrent(1);
	const float height = ImGui::GetTextLineHeight() * (show_filename ? 5 : 3);
	const bool clicked = ImGui::Selectable(row.c_str(), selected, 0, ImVec2(0, height));
	if (index % 2 == 1) {
		drawlist->ChannelsSetCurrent(0);
		drawlist->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), IM_COL32(50, 50, 50, 100));
	}
	drawlist->ChannelsMerge();
	ImGui::PopID();
	return clicked;
}

void gdxsv_replay_local_tab() {
	const auto replay_dir = gdxsv_replay_dir();
	// The replay folder setting changed, or its drive came or went. A scan still
	// running finishes first: dropping its future would block this frame.
	if (replay_dir != local_replays_dir && (!local_replays_future.valid() || future_is_ready(local_replays_future))) {
		local_replays_dir = replay_dir;
		local_replay_page = 0;
		local_replays_future = {};
		selected_replay_file.clear();
		pov_index = -1;
	}
	const bool new_page = !local_replays_future.valid();
	if (new_page) {
		if (local_favorites_dir != replay_dir)
			load_local_favorites(replay_dir);
		// Scan filenames and parse only the requested page off the UI thread.
		local_replays_future = std::async(std::launch::async, read_local_replays, replay_dir, local_replay_page,
			local_favorites, local_favorites_only).share();
	}
	const bool loaded = future_is_ready(local_replays_future);
	if (loaded)
		local_replay_page = local_replays_future.get().page;
	size_t requested_page = local_replay_page;
	ImGui::BeginDisabled(!loaded);
	if (ImGui::Button((std::string(ICON_FA_ARROW_ROTATE_RIGHT "  ") + T("Refresh")).c_str())) {
		local_replay_page = 0;
		local_replays_future = {};
		local_favorites_dir.clear();
		selected_replay_file.clear();
		pov_index = -1;
		ImGui::EndDisabled();
		return;
	}
	ImGui::SameLine();
	if (ImGui::Checkbox((std::string(ICON_FA_STAR " ") + T("Favorites only")).c_str(), &local_favorites_only)) {
		local_replay_page = 0;
		local_replays_future = {};
		selected_replay_file.clear();
		pov_index = -1;
		ImGui::EndDisabled();
		return;
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
#if defined(TARGET_MAC)
	if (ImGui::Button((std::string(ICON_FA_FOLDER_OPEN "  ") + T("Reveal in Finder")).c_str())) {
		if (!file_exists(replay_dir))
			make_directory(replay_dir);
		char temp[512];
		snprintf(temp, sizeof(temp), "open \"%s\"", replay_dir.c_str());
		system(temp);
	}
#elif defined(_WIN32) && !defined(TARGET_UWP)
	if (ImGui::Button((std::string(ICON_FA_FOLDER_OPEN "  ") + T("Open folder")).c_str())) {
		// Explorer falls back to Documents when the folder does not exist yet.
		if (!file_exists(replay_dir))
			make_directory(replay_dir);
		const std::string lpParam = "/root, " + replay_dir;
		SHELLEXECUTEINFOA sei{};
		sei.cbSize = sizeof(sei);
		sei.fMask = SEE_MASK_NOCLOSEPROCESS;
		sei.lpFile = "Explorer.exe";
		sei.lpParameters = lpParam.c_str();
		sei.nShow = SW_SHOWDEFAULT;
		ShellExecuteExA(&sei);
	}
#endif

	ImGui::SameLine();
	ImGui::TextUnformatted(replay_dir.c_str());
	if (!config::GdxReplayPath.get().empty() && replay_dir != config::GdxReplayPath.get()) {
		ImGui::TextColored(ImVec4(1.f, .8f, .2f, 1.f), "%s  %s", ICON_FA_TRIANGLE_EXCLAMATION,
			strprintf(T("Replay folder not found, showing the default folder: %s"), config::GdxReplayPath.get().c_str()).c_str());
	}

	ImGui::BeginChild(ImGui::GetID("gdxsv_replay_file_list_paging"), ScaledVec2(450, 0), false, ImGuiWindowFlags_NoDecoration);
	ImGui::BeginChild(ImGui::GetID("gdxsv_replay_file_list"),
		ImVec2(0, std::max(1.f, ImGui::GetContentRegionAvail().y - 40.f * scaling)), true, ImGuiWindowFlags_DragScrolling);
	if (new_page)
		ImGui::SetScrollY(0);
	if (!loaded) {
		ImGui::TextUnformatted(T("Loading..."));
	} else {
		const auto& entries = local_replays_future.get().entries;
		if (entries.empty())
			ImGui::TextUnformatted(T(local_favorites_only ? "(No favorite replay found)" : "(No replay found)"));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ScaledVec2(0, 30));
		// Custom rows include a filename and are taller. Each clipper must
		// cover a uniform-height group; sorting keeps custom names together
		// within the favorite and non-favorite sections.
		const int count = static_cast<int>(entries.size());
		int first = 0;
		while (first < count) {
			int last = first + 1;
			while (last < count && shows_filename(entries[last]) == shows_filename(entries[first]))
				++last;
			ImGuiListClipper clipper;
			clipper.Begin(last - first);
			while (clipper.Step()) {
				for (int i = first + clipper.DisplayStart; i < first + clipper.DisplayEnd; ++i) {
					const auto& entry = entries[i];
					if (draw_replay_entry(entry, i, entry.filename == selected_replay_file,
							local_favorites.count(entry.filename) != 0)) {
						selected_replay_file = entry.filename;
						pov_index = 0;
					}
				}
			}
			first = last;
		}
		ImGui::PopStyleVar();
	}
	scrollWhenDraggingOnVoid();
	windowDragScroll();
	ImGui::EndChild();

	ImGui::BeginDisabled(!loaded || local_replay_page == 0);
	if (ImGui::Button((std::string(ICON_FA_CHEVRON_LEFT "  ") + T("Prev Page")).c_str()))
		requested_page = local_replay_page - 1;
	ImGui::EndDisabled();
	ImGui::SameLine();
	if (loaded)
		ImGui::Text("%zu / %zu", local_replay_page + 1, local_replays_future.get().page_count);
	else
		ImGui::TextUnformatted("...");
	ImGui::SameLine();
	ImGui::BeginDisabled(!loaded || local_replay_page + 1 >= local_replays_future.get().page_count);
	if (ImGui::Button((std::string(ICON_FA_CHEVRON_RIGHT "  ") + T("Next Page")).c_str()))
		requested_page = local_replay_page + 1;
	ImGui::EndDisabled();
	ImGui::EndChild();

	ImGui::SameLine();
	ImGui::BeginChild(ImGui::GetID("gdxsv_replay_file_detail"), ImVec2(0, 0), true, ImGuiWindowFlags_DragScrolling);
	if (loaded && !selected_replay_file.empty()) {
		const auto& entries = local_replays_future.get().entries;
		const auto selected = std::find_if(entries.begin(), entries.end(), [](const ReplayEntry& entry) {
			return entry.filename == selected_replay_file;
		});
		if (selected != entries.end()) {
			const auto& entry = *selected;
			const bool favorite = local_favorites.count(entry.filename) != 0;
			if (favorite)
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, .8f, .2f, 1.f));
			if (ImGui::Button((std::string(ICON_FA_STAR "  ") + T(favorite ? "Remove from Favorites" : "Add to Favorites") + "###favorite").c_str())) {
				if (favorite)
					local_favorites.erase(entry.filename);
				else
					local_favorites.insert(entry.filename);
				save_local_favorites(replay_dir);
			}
			if (favorite)
				ImGui::PopStyleColor();
			if (entry.readable) {
				gdxsv_replay_draw_info(entry.battle_code, entry.disk, static_cast<int>(entry.users.size()),
					entry.close_reason, entry.start_unix, entry.end_unix, entry.users, entry.replay_url, false,
					entry.play_count, entry.filename);
				draw_round_detail(entry);
			} else {
				ImGui::TextWrapped(T("Filename: %s"), entry.filename.c_str());
				ImGui::TextUnformatted(T("Failed to read this replay file."));
			}
		}
	}
	scrollWhenDraggingOnVoid();
	windowDragScroll();
	ImGui::EndChild();
	if (requested_page != local_replay_page) {
		// Release the completed page only after drawing all references to it.
		local_replay_page = requested_page;
		local_replays_future = {};
		selected_replay_file.clear();
		pov_index = -1;
	}
}

void parse_replay_json(const std::vector<u8>& json_string, std::vector<ReplayEntry>& out) {
	try {
		nlohmann::json j = nlohmann::json::parse(json_string);

		for (auto item : j) {
			ReplayEntry entry;
			entry.disk = item.at("disk");

			for (auto u : item.at("users")) {
				auto user = proto::BattleLogUser();
				user.set_user_id(u.at("user_id"));
				user.set_user_name(u.at("user_name"));
				user.set_pilot_name(u.at("pilot_name"));
				user.set_team(u.at("team"));
				user.set_pos(u.at("pos"));
				entry.users.push_back(user);
				entry.user_used_ms_list.push_back(u.value("used_ms_list", ""));
			}

			entry.round = item.value("round", 0);
			entry.renpo_win = item.value("renpo_win", 0);
			entry.zeon_win = item.value("zeon_win", 0);
			entry.start_unix = item.at("start_unix");
			entry.replay_url = item.at("replay_url");
			entry.round_win = item.value("round_win", "");
			entry.play_count = item.value("play_count", 0);

			out.push_back(entry);
		}
	} catch (const nlohmann::json::exception& e) {
		WARN_LOG(COMMON, "json parse failure: %s", e.what());
	}
}

void parse_user_json(const std::vector<u8>& json_string, std::vector<UserEntry>& out) {
	try {
		nlohmann::json j = nlohmann::json::parse(json_string);

		for (auto item : j) {
			UserEntry entry;
			entry.user_id = item.value("user_id", "");
			entry.name = item.value("name", "");
			entry.battle_count = item.value("battle_count", -1);
			entry.win_count = item.value("win_count", -1);
			entry.lose_count = item.value("lose_count", -1);
			entry.kill_count = item.value("kill_count", -1);
			entry.renpo_battle_count = item.value("renpo_battle_count", -1);
			entry.renpo_win_count = item.value("renpo_win_count", -1);
			entry.renpo_lose_count = item.value("renpo_lose_count", -1);
			entry.renpo_kill_count = item.value("renpo_kill_count", -1);
			entry.zeon_battle_count = item.value("zeon_battle_count", -1);
			entry.zeon_win_count = item.value("zeon_win_count", -1);
			entry.zeon_lose_count = item.value("zeon_lose_count", -1);
			entry.zeon_kill_count = item.value("zeon_kill_count", -1);
			entry.daily_battle_count = item.value("daily_battle_count", -1);
			entry.daily_win_count = item.value("daily_win_count", -1);
			entry.daily_lose_count = item.value("daily_lose_count", -1);
			out.push_back(entry);
		}
	} catch (const nlohmann::json::exception& e) {
		WARN_LOG(COMMON, "json parse failure: %s", e.what());
	}
}

void fetch_replay_json() {
	if (replay_results_dirty || fetch_replay_entry_future_.valid()) {
		return;
	}

	// Snapshot the query on the UI thread; the worker does not read filter state.
	std::string url = replay_api_url("/replay?");
	url += "page=" + http::urlEncode(std::to_string(entry_paging));
	for (const auto& value : search_user_ids)
		url += "&user_id=" + http::urlEncode(value);
	for (const auto& value : search_user_names)
		url += "&user_name=" + http::urlEncode("%" + value + "%");
	for (const auto& value : search_pilot_names)
		url += "&pilot_name=" + http::urlEncode("%" + value + "%");
	if (!search_lobby_id.empty()) {
		url += "&lobby_id=" + http::urlEncode(search_lobby_id);
	}
	if (search_no_of_players != 0) {
		url += "&players=" + http::urlEncode(std::to_string(search_no_of_players));
	}
	if (!search_battle_code.empty()) {
		url += "&battle_code=" + http::urlEncode(search_battle_code);
	}
	if (search_ranking != -1) {
		url += "&aggregate=" + http::urlEncode(std::to_string(search_ranking));
	}
	if (!search_disk.empty()) {
		url += "&disk=" + http::urlEncode(search_disk);
	}
	if (search_reverse) {
		url += "&reverse=" + http::urlEncode(std::to_string(1));
	}
	if (search_used_ms != -1) {
		url += "&used_ms=" + http::urlEncode(std::to_string(search_used_ms));
	}

	const auto future_fn = [url]() -> std::vector<ReplayEntry> {
		std::vector<ReplayEntry> entries{};
		std::vector<u8> dl;
		std::string content_type;
		http::init();
		fetch_replay_entry_http_status = http::get(url, dl, content_type);
		if (fetch_replay_entry_http_status != 200) {
			ERROR_LOG(COMMON, "version check failure: %s", url.c_str());
			return entries;
		}

		parse_replay_json(dl, entries);
		return entries;
	};

	fetch_replay_entry_future_ = std::async(std::launch::async, future_fn).share();
}

void parse_live_json(const std::vector<u8>& json_string, std::vector<LiveEntry>& out) {
	try {
		nlohmann::json j = nlohmann::json::parse(json_string);

		std::map<std::string, LiveEntry> by_code;
		for (const auto& g : j.value("active_games", nlohmann::json::array())) {
			LiveEntry e;
			e.battle_code = g.value("battle_code", "");
			if (e.battle_code.empty()) continue;
			e.disk = g.value("disk", "");
			e.state = g.value("state", "");
			e.lobby_id = g.value("lobby_id", 0);
			e.live_spectate = g.value("live_spectate", false);
			e.spectators = g.value("spectators", 0);
			e.updated_unix = parse_iso8601(g.value("updated_at", ""));
			by_code[e.battle_code] = e;
		}

		// battle_users is a flat list across every battle, and the server
		// dedups it by user_id - so a player in two battles appears once and
		// one of those battles comes up a man short. Render what arrived.
		for (const auto& u : j.value("battle_users", nlohmann::json::array())) {
			auto it = by_code.find(u.value("battle_code", ""));
			if (it == by_code.end()) continue;
			auto user = proto::BattleLogUser();
			user.set_user_id(u.value("user_id", ""));
			user.set_user_name(u.value("name", ""));
			user.set_pilot_name(u.value("pilot_name", ""));
			user.set_pos(u.value("battle_pos", 0));
			user.set_team(u.value("team", "") == "renpo" ? 1 : 2);
			it->second.users.push_back(user);
		}

		for (auto& kv : by_code) {
			std::sort(kv.second.users.begin(), kv.second.users.end(),
					  [](const proto::BattleLogUser& a, const proto::BattleLogUser& b) { return a.pos() < b.pos(); });
			out.push_back(kv.second);
		}
	} catch (const nlohmann::json::exception& e) {
		ERROR_LOG(COMMON, "live status json parse failure: %s", e.what());
	}
}

void fetch_live_json() {
	if (fetch_live_entry_future_.valid()) {
		return;
	}
	live_last_fetch_ = std::chrono::steady_clock::now();

	const auto future_fn = []() -> std::vector<LiveEntry> {
		std::vector<LiveEntry> entries{};
		std::vector<u8> dl;
		std::string content_type;
		http::init();
		const std::string url = config::loadStr("gdxsv", "LiveApiUrl", "https://lbs.gdxsv.net:8443/lbs") + "/status";

		fetch_live_entry_http_status = http::get(url, dl, content_type);
		if (fetch_live_entry_http_status != 200) {
			ERROR_LOG(COMMON, "live status fetch failure %d: %s", fetch_live_entry_http_status, url.c_str());
			return entries;
		}

		parse_live_json(dl, entries);
		return entries;
	};

	fetch_live_entry_future_ = std::async(std::launch::async, future_fn).share();
}

void fetch_live_refresh() {
	fetch_live_entry_future_ = std::shared_future<std::vector<LiveEntry>>();
	fetch_live_json();
}

// Moves a finished fetch into live_entries_ and frees the future for the next
// poll. A failed fetch leaves the previous list up rather than emptying it.
// True when a fetch landed.
bool live_harvest_fetch() {
	if (!fetch_live_entry_future_.valid() || !future_is_ready(fetch_live_entry_future_)) {
		return false;
	}
	if (fetch_live_entry_http_status == 200) {
		live_entries_ = fetch_live_entry_future_.get();
	}
	live_first_load_ = false;
	fetch_live_entry_future_ = std::shared_future<std::vector<LiveEntry>>();
	return true;
}

// Viewer count for a battle being watched right now. Polled over HTTP, and
// only while the control bar is on screen.
std::shared_future<int> fetch_viewers_future_;
std::chrono::steady_clock::time_point viewers_last_fetch_;
int live_viewer_count_ = 0;
constexpr int kViewerRefreshSeconds = 5;

void fetch_user_json() {
	if (fetch_user_entry_future_.valid()) {
		return;
	}

	const auto future_fn = []() -> std::vector<UserEntry> {
		std::vector<UserEntry> entries{};
		std::vector<u8> dl;
		std::string content_type;
		http::init();
		std::string url = replay_api_url("/user?");

		std::string loginkey = config::loadStr("gdxsv", "loginkey", "");
		std::vector<u8> e_loginkey(loginkey.size());
		static constexpr int magic[] = {0x46, 0xcf, 0x2d, 0x55};
		for (int i = 0; i < e_loginkey.size(); ++i) e_loginkey[i] ^= loginkey[i] ^ magic[i & 3];
		unsigned hash = 2166136261U;
		for (const unsigned char e : e_loginkey) hash = hash * 16777619U ^ static_cast<unsigned>(e);
		std::ostringstream hashed_loginkey_s;
		// Account keys must be plain hex, without locale-specific separators.
		hashed_loginkey_s.imbue(std::locale::classic());
		hashed_loginkey_s << std::setfill('0') << std::setw(8) << std::hex << hash;

		url += "login_key=" + http::urlEncode(hashed_loginkey_s.str());

		fetch_user_entry_http_status = http::get(url, dl, content_type);
		if (fetch_user_entry_http_status != 200) {
			ERROR_LOG(COMMON, "user fetch failure %d: %s", fetch_user_entry_http_status, replay_api_url("/user").c_str());
			return entries;
		}

		parse_user_json(dl, entries);
		return entries;
	};

	fetch_user_entry_future_ = std::async(std::launch::async, future_fn).share();
}

void fetch_new_results(bool reset_page) {
	if (reset_page) {
		entry_paging = 0;
		snprintf(page_buf, sizeof(page_buf), "%d", 1);
	}
	selected_replay_entry_index = -1;
	// Keep the current future alive until it finishes and drawing is over.
	// Further filter edits accumulate in the query, not in a single pending slot.
	replay_results_dirty = true;
}

void fetch_target_page() { fetch_new_results(false); }

void draw_add_player_filter_button(std::vector<std::string>& filters, char* input) {
	const char* disabled_hint = player_filter_disabled_hint(filters, input);
	ImGui::SameLine();
	ImGui::BeginDisabled(disabled_hint != nullptr);
	if (ImGui::Button(T("Add Filter")) && add_player_filter(filters, input)) {
		input[0] = '\0';
		fetch_new_results();
	}
	ImGui::EndDisabled();
	if (disabled_hint != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("%s", disabled_hint);
}

template <typename Callable>
void draw_filter_label(const std::string& label, const std::string& value, Callable on_click) {
	const std::string text = label + " = " + value + u8"  ×";
	const float width = ImGui::CalcTextSize(text.c_str(), nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2;

	ImGui::SameLine();
	if (ImGui::GetContentRegionAvail().x < width)
		ImGui::NewLine();
	ImGui::GetStyle().FrameRounding = 5.0f * scaling;
	if (ImGui::Button(text.c_str(), ImVec2(width, 0))) {
		on_click();
		fetch_new_results();
	}
	ImGui::GetStyle().FrameRounding = 0.0f;
};

void draw_filter_label_list(const std::string& label, std::vector<std::string>& values) {
	ImGui::PushID(label.c_str());
	for (size_t i = 0; i < values.size();) {
		bool removed = false;
		draw_filter_label(label, values[i], [&]() {
			values.erase(values.begin() + i);
			removed = true;
		});
		if (!removed)
			++i;
	}
	ImGui::PopID();
}

void draw_filter_label_string(const std::string& label, std::string& value) {
	if (!value.empty()) {
		draw_filter_label(label, value, [&value]() { value = ""; });
	}
};

void draw_filter_label_int(const std::string& label, unsigned int& value) {
	if (value != 0) {
		draw_filter_label(label, std::to_string(value), [&value]() { value = 0; });
	}
};
void draw_filter_label_yesno(const std::string& label, int& value) {
	if (value != -1) {
		draw_filter_label(label, T(value ? "Yes" : "No"), [&value]() { value = -1; });
	}
};
void draw_filter_label_bool(const std::string& label, bool& value) {
	if (value != false) {
		draw_filter_label(label, T("Yes"), [&value]() { value = false; });
	}
};

void gdxsv_replay_live_tab() {
	live_harvest_fetch();

	const bool due = kLiveRefreshSeconds <= std::chrono::duration_cast<std::chrono::seconds>(
											   std::chrono::steady_clock::now() - live_last_fetch_)
											   .count();
	if (!fetch_live_entry_future_.valid() && (live_first_load_ || due)) {
		fetch_live_json();
	}

	const bool refreshing = fetch_live_entry_future_.valid();
	{
		DisabledScope scope(refreshing);
		// Default size, like every other button in these tabs - so the status
		// line beside it lands on the same baseline without nudging.
		if (ImGui::Button((std::string(ICON_FA_ARROW_ROTATE_RIGHT "  ") + T("Refresh")).c_str()) && !scope.isDisabled()) {
			fetch_live_refresh();
		}
	}
	ImGui::SameLine();
	ImGui::AlignTextToFramePadding();
	if (refreshing && !live_first_load_) {
		ImGui::TextDisabled("%s", T("Battles in progress. Updating..."));
	} else if (fetch_live_entry_http_status != 200 && !live_first_load_) {
		ImGui::TextDisabled(T("Battles in progress. Last update failed (HTTP %d)."), fetch_live_entry_http_status);
	} else {
		ImGui::TextDisabled(T("Battles in progress. Updates every %ds."), kLiveRefreshSeconds);
	}

	ImGui::BeginChild(ImGui::GetID("gdxsv_live_list"), ScaledVec2(450, 0), true, ImGuiWindowFlags_DragScrolling);
	{
		if (live_first_load_) {
			ImGui::TextUnformatted(T("Loading..."));
		} else if (live_entries_.empty()) {
			ImGui::TextUnformatted(T("No battle in progress."));
		} else {
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ScaledVec2(0, 30.0f));
			for (int i = 0; i < (int)live_entries_.size(); ++i) {
				ImGui::PushID(i);
				const auto& entry = live_entries_[i];

				const char* row_lobby = lobby_name_by_id(entry.lobby_id);
				std::string row = "  ";
				row += entry.live_spectate ? ICON_FA_TOWER_BROADCAST : ICON_FA_CIRCLE_DOT;
				row += "  ";
				row += row_lobby != nullptr ? std::string(row_lobby) : strprintf(T("Lobby %d"), entry.lobby_id);
				row += "\n\n";
				for (int u = 0; u < (int)entry.users.size(); u++) {
					const auto& user = entry.users[u];
					row += user.user_name();
					if (u + 1 < (int)entry.users.size()) {
						row += entry.users[u + 1].team() != user.team() ? " vs " : ", ";
					}
				}

				const ImVec2 row_pos = ImGui::GetCursorScreenPos();

				// Listed but not selectable: everyone in it is on a build
				// without the uplink, so there is nothing to receive.
				if (!entry.live_spectate) {
					ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
					ImGui::Selectable(row.c_str(), false, ImGuiSelectableFlags_Disabled, ImVec2(0, 0));
					ImGui::PopStyleColor();
				} else if (ImGui::Selectable(row.c_str(), entry.battle_code == selected_live_battle_code, 0, ImVec2(0, 0))) {
					selected_live_battle_code = entry.battle_code;
					pov_index = 0;
				}

				// Viewer count, right-aligned on the lobby line. Drawn straight
				// to the draw list so it does not become a second item and eat
				// clicks meant for the row.
				if (entry.live_spectate) {
					char watchers[64] = {};
					snprintf(watchers, sizeof(watchers), ICON_FA_EYE " %d", entry.spectators);
					const ImVec2 text_size = ImGui::CalcTextSize(watchers);
					const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
					const float right_margin = 8.0f * scaling;
					ImGui::GetWindowDrawList()->AddText(ImVec2(right - text_size.x - right_margin, row_pos.y),
														ImGui::GetColorU32(ImGuiCol_TextDisabled), watchers);
				}

				ImGui::PopID();
			}
			ImGui::PopStyleVar();
		}
		scrollWhenDraggingOnVoid();
		windowDragScroll();
	}
	ImGui::EndChild();

	ImGui::SameLine();
	ImGui::BeginChild(ImGui::GetID("gdxsv_live_detail"), ImVec2(0, 0), true, ImGuiWindowFlags_DragScrolling);
	{
		const LiveEntry* selected = nullptr;
		for (const auto& e : live_entries_) {
			if (e.battle_code == selected_live_battle_code) {
				selected = &e;
				break;
			}
		}

		if (selected == nullptr) {
			ImGui::TextUnformatted(T(selected_live_battle_code.empty() ? "Select a battle to watch." : "That battle has ended."));
		} else {
			// Same blue-renpo / red-zeon cards the replay detail uses, and the
			// same pov_index, so picking a view works identically in both.
			gdxsv_replay_draw_players(selected->users, false);

			ImGui::NewLine();
			{
				ImGui::TextUnformatted(T("Watch live"));
				const ImVec2 button_size = ScaledVec2(300, 50);
				const bool playable = ("dc" + std::to_string(gdxsv.Disk())) == selected->disk;
				const bool pov_selected = 0 <= pov_index && pov_index < static_cast<int>(selected->users.size());
				const std::string live_label = (pov_selected ? std::string(ICON_FA_TOWER_BROADCAST "  ") + strprintf(T("%dP"), pov_index + 1)
															 : std::string(ICON_FA_ARROW_POINTER "  ") + T("Select a Player")) +
											   "###live-single-screen";
				ImGui::BeginDisabled(!pov_selected || !playable || gdxsv_replay_fetch_busy());
				if (ImGui::ButtonEx(live_label.c_str(), button_size)) {
					gdxsv_start_live_spectate(selected->battle_code, pov_index, false, GdxsvPovMode::Player);
				}
				ImGui::EndDisabled();

				// The god's eye view does not require a selected player either: without one it runs on 1P's console.
				const std::string gods_eye_label = std::string(ICON_FA_EYE "  ") + T("God's Eye View") + "###live-gods-eye";
				ImGui::BeginDisabled(!playable || gdxsv_replay_fetch_busy());
				if (ImGui::ButtonEx(gods_eye_label.c_str(), button_size)) {
					gdxsv_start_live_spectate(selected->battle_code, pov_selected ? pov_index : 0, false, GdxsvPovMode::GodsEye);
				}
				ImGui::EndDisabled();

				// Four-screen viewing does not require a selected player.
				std::string four_screen_hint;
				if (selected->users.size() != kGdxsvMultiPovScreens)
					four_screen_hint = std::string(ICON_FA_TABLE_CELLS_LARGE "  ") + T("4-player battles only");
				else if (const char* reason = gdxsv_multi_pov_viewer_unavailable())
					four_screen_hint = T(reason);
				ImGui::BeginDisabled(!playable || !four_screen_hint.empty() || gdxsv_replay_fetch_busy());
				const std::string four_screen_label =
					(four_screen_hint.empty() ? std::string(ICON_FA_TABLE_CELLS_LARGE "  ") + T("4 Screens")
					 : selected->users.size() == kGdxsvMultiPovScreens ? std::string(ICON_FA_TABLE_CELLS_LARGE "  ") + T("4 screens unavailable")
																	   : four_screen_hint) +
					"###live-four-screen";
				if (ImGui::ButtonEx(four_screen_label.c_str(), button_size)) {
					gdxsv_start_live_spectate(selected->battle_code, 0, true, GdxsvPovMode::Player);
				}
				ImGui::EndDisabled();
				if (!four_screen_hint.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
					ImGui::SetTooltip("%s", four_screen_hint.c_str());

				if (!playable) {
					ImGui::AlignTextToFramePadding();
					ImGui::TextDisabled(T("This battle is on %s."), disk_display_name(selected->disk));
				}
				OptionCheckbox(T("Watch the next live battle automatically"), config::GdxLiveAutoNext,
							   T("When a battle ends, move on to another live battle, or wait for one to start. "
								 "Exit from the pause menu to stop."));
			}

			// Same fields the replay detail lists, so the two read alike.
			ImGui::NewLine();
			const char* sel_lobby = lobby_name_by_id(selected->lobby_id);
			if (sel_lobby != nullptr) {
				ImGui::Text(T("Lobby: %s"), sel_lobby);
			} else {
				ImGui::Text(T("Lobby: %d"), selected->lobby_id);
			}
			ImGui::Text(T("BattleCode: %s"), selected->battle_code.c_str());
			ImGui::Text(T("Game: %s"), disk_display_name(selected->disk));
			ImGui::Text(T("Current Viewers: %d"), selected->spectators);
			if (selected->updated_unix != 0) {
				char timebuf[128] = {};
				std::strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", std::localtime(&selected->updated_unix));
				ImGui::Text(T("StartAt: %s"), timebuf);
			}
		}
		scrollWhenDraggingOnVoid();
		windowDragScroll();
	}
	ImGui::EndChild();
}


void gdxsv_replay_server_tab() {
	struct TextFilters {
		// Return 0 (pass) if the character is number
		static int FilterNumber(ImGuiInputTextCallbackData* data) {
			if (data->EventChar < 256 && strchr("0123456789", (char)data->EventChar)) return 0;
			return 1;
		}

		static int FullWidthAlphaNum(ImGuiInputTextCallbackData* data) {
			if (data->EventChar >= 0x21 && data->EventChar <= 0x7E) data->EventChar = (data->EventChar + 0xFEE0);

			return 0;
		}

		static int UppercaseAlpha(ImGuiInputTextCallbackData* data) {
			if (data->EventChar >= 0x21 && data->EventChar <= 0x7E) data->EventChar = toupper(data->EventChar);

			return 0;
		}
	};

	ImGui::AlignTextToFramePadding();

	ImGui::TextUnformatted(T("Filter by"));

	const std::array<const char*, 10> filter_labels{"User ID",	  "User Name", "Pilot Name", "Lobby ID",	 "No. of Players",
												    "Battle Code", "Ranking",   "Disk",		 "Used MS", "Reverse Order"};
	static unsigned int filter_selected = 0;

	ImGui::SameLine();
	ImGui::PushItemWidth(200.0f * scaling);
	if (ImGui::BeginCombo("##FilterItems", T(filter_labels[filter_selected]), ImGuiComboFlags_HeightLargest)) {
		for (u32 i = 0; i < filter_labels.size(); i++) {
			bool is_selected = i == filter_selected;
			if (ImGui::Selectable(T(filter_labels[i]), is_selected)) filter_selected = i;
			if (is_selected) ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	ImGui::PopItemWidth();

	{
		DisabledScope loading_scope(!replay_results_ready());

		switch (filter_selected) {
			case 0:	 // User ID
			{
				if (!fetch_user_entry_future_.valid()) {
					fetch_user_json();
				}
				static char user_id_buf[7] = {0};
				{
					DisabledScope loading_scope(!future_is_ready(fetch_user_entry_future_));
					ImGui::SameLine();
					if (ImGui::Button(T("My IDs"))) ImGui::OpenPopup("my_id_popup");
					ImGui::SameLine();
					if (ImGui::BeginPopup("my_id_popup")) {
						ImGui::TextUnformatted(T("Handle Name"));
						ImGui::Separator();
						auto entries = fetch_user_entry_future_.get();
						for (int i = 0; i < entries.size(); i++)
							if (ImGui::Selectable(entries[i].name.c_str())) {
								snprintf(user_id_buf, sizeof(user_id_buf), "%s", entries[i].user_id.c_str());
							}
						ImGui::EndPopup();
					}
				}

				ImGui::SameLine();
				if (ImGui::InputText("##user_id_input", user_id_buf, IM_ARRAYSIZE(user_id_buf),
									 ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter,
									 TextFilters::UppercaseAlpha)) {
					if (add_player_filter(search_user_ids, user_id_buf)) {
						user_id_buf[0] = '\0';
						fetch_new_results();
					}
				}

				draw_add_player_filter_button(search_user_ids, user_id_buf);

				break;
			}
			case 1:	 // User Name
			{
				static char user_name_buf[100] = {0};
				ImGui::SameLine();
				if (ImGui::InputText("##user_name_input", user_name_buf, IM_ARRAYSIZE(user_name_buf),
									 ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter,
									 TextFilters::FullWidthAlphaNum)) {
					if (add_player_filter(search_user_names, user_name_buf)) {
						user_name_buf[0] = '\0';
						fetch_new_results();
					}
				}

				draw_add_player_filter_button(search_user_names, user_name_buf);

				break;
			}
			case 2:	 // Pilot Name
			{
				static char pilot_name_buf[100] = {0};
				ImGui::SameLine();
				if (ImGui::InputText("##pilot_name_input", pilot_name_buf, IM_ARRAYSIZE(pilot_name_buf),
									 ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter,
									 TextFilters::FullWidthAlphaNum)) {
					if (add_player_filter(search_pilot_names, pilot_name_buf)) {
						pilot_name_buf[0] = '\0';
						fetch_new_results();
					}
				}

				draw_add_player_filter_button(search_pilot_names, pilot_name_buf);

				break;
			}
			case 3:	 // Lobby ID
			{
				static unsigned int lobby_selected = 0;

				auto get_lobby_name = [&](size_t i) {
					return GdxsvLanguage::gdxT(lobby_data[i][0]);
				};

				ImGui::SameLine();
				ImGui::PushItemWidth(300.0f * scaling);
				if (ImGui::BeginCombo("##LobbyItems", get_lobby_name(lobby_selected), ImGuiComboFlags_HeightLargest)) {
					for (u32 i = 0; i < lobby_data.size(); i++) {
						bool is_selected = i == lobby_selected;
						if (ImGui::Selectable(get_lobby_name(i), is_selected)) {
							lobby_selected = i;
							search_lobby_id = lobby_data[i][1];
							fetch_new_results();
						}
						if (is_selected) ImGui::SetItemDefaultFocus();
					}
					ImGui::EndCombo();
				}
				ImGui::PopItemWidth();

				break;
			}
			case 4:	 // No of Players
			{
				ImGui::SameLine();
				static int no_of_players_input = 2;
				ImGui::SliderInt("##no_of_players_input", &no_of_players_input, 2, 4);

				ImGui::SameLine();
				if (ImGui::Button(T("Add Filter"))) {
					search_no_of_players = no_of_players_input;
					fetch_new_results();
				}

				break;
			}
			case 5:	 // Battle Code
			{
				static char battle_code_buf[100] = {0};
				ImGui::SameLine();
				if (ImGui::InputText("##battle_code_input", battle_code_buf, IM_ARRAYSIZE(battle_code_buf),
									 ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter,
									 TextFilters::FilterNumber)) {
					search_battle_code = std::string(battle_code_buf);
					fetch_new_results();
				}

				ImGui::SameLine();
				if (ImGui::Button(T("Add Filter"))) {
					search_battle_code = std::string(battle_code_buf);
					fetch_new_results();
				}

				break;
			}
			case 6:	 // Ranking
			{
				ImGui::SameLine();
				if (ImGui::Button(T("Yes"))) {
					search_ranking = 1;
					fetch_new_results();
				}
				ImGui::SameLine();
				if (ImGui::Button(T("No"))) {
					search_ranking = 0;
					fetch_new_results();
				}
				break;
			}
			case 7:	 // Disk
			{
				ImGui::SameLine();
				if (ImGui::Button("MUJI")) {
					search_disk = "dc1";
					fetch_new_results();
				}
				ImGui::SameLine();
				if (ImGui::Button("DX")) {
					search_disk = "dc2";
					fetch_new_results();
				}
				break;
			}
			case 8:	 // Used MS
			{
				static unsigned int ms_selected = 0;

				ImGui::SameLine();
				ImGui::PushItemWidth(200.0f * scaling);
				if (ImGui::BeginCombo("##UsedMSItems", ms_names(ms_selected), ImGuiComboFlags_HeightLargest)) {
					for (int i = 0; i < GdxsvLanguage::GetMSCount(); i++) {
						const char* name = ms_names(i);
						if (strlen(name) == 0) continue;
						bool is_selected = i == ms_selected;
						if (ImGui::Selectable(name, is_selected)) {
							ms_selected = i;
							search_used_ms = i + 1;  // 1-origin
							fetch_new_results();
						}
						if (is_selected) ImGui::SetItemDefaultFocus();
					}
					ImGui::EndCombo();
				}
				ImGui::PopItemWidth();

				break;
			}
			case 9:	 // Reverse
			{
				ImGui::SameLine();
				if (ImGui::Button(T("Add Filter"))) {
					search_reverse = true;
					fetch_new_results();
				}
				break;
			}
			default:
				break;
		}

		ImGui::Dummy(ImVec2(0, 0));	 // Newline

		draw_filter_label_list(T("User ID"), search_user_ids);
		draw_filter_label_list(T("User Name"), search_user_names);
		draw_filter_label_list(T("Pilot Name"), search_pilot_names);
		draw_filter_label_string(T("Lobby ID"), search_lobby_id);
		draw_filter_label_int(T("Players"), search_no_of_players);
		draw_filter_label_string(T("Battle Code"), search_battle_code);
		draw_filter_label_yesno(T("Ranking"), search_ranking);
		if (!search_disk.empty()) {
			draw_filter_label(T("Disk"), disk_display_name(search_disk), [&]() { search_disk = ""; });
		}
		draw_filter_label_bool(T("Reverse"), search_reverse);
		if (search_used_ms != -1) {
			draw_filter_label(T("Used MS"), std::to_string(search_used_ms), []() { search_used_ms = -1; });
		}
	}

	ImGui::BeginChild(ImGui::GetID("gdxsv_replay_server_list_paging"), ScaledVec2(450, 0), false, ImGuiWindowFlags_NoDecoration);
	{
		ImGui::BeginChild(ImGui::GetID("gdxsv_replay_server_list"), ImVec2(0, ImGui::GetContentRegionAvail().y - 40.f * scaling), true,
						  ImGuiWindowFlags_DragScrolling);
		{
			if (replay_results_dirty) {
				ImGui::TextUnformatted(T("Loading..."));
			} else if (!fetch_replay_entry_future_.valid()) {
				fetch_replay_json();
			} else if (!future_is_ready(fetch_replay_entry_future_)) {
				ImGui::TextUnformatted(T("Loading..."));
			} else {
				const auto& entries = fetch_replay_entry_future_.get();
				if (entries.size() == 0 || fetch_replay_entry_http_status == 204) {
					ImGui::TextUnformatted(T("No result"));
				} else if (fetch_replay_entry_http_status != 200) {
					ImGui::Text(T("Error: HTTP %d"), fetch_replay_entry_http_status);
				} else {
					ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ScaledVec2(0, 30));
					for (int i = 0; i < entries.size(); ++i) {
						if (draw_replay_entry(entries[i], i, i == selected_replay_entry_index)) {
							selected_replay_entry_index = i;
							pov_index = filtered_replay_pov(entries[i].users);
						}
					}
					ImGui::PopStyleVar();
				}
			}
		}
		scrollWhenDraggingOnVoid();
		windowDragScroll();
		ImGui::EndChild();

		{
			DisabledScope loading_scope(!replay_results_ready());
			{
				{
					DisabledScope scope(entry_paging == 0);
					if (ImGui::Button((std::string(ICON_FA_CHEVRON_LEFT "  ") + T("Prev Page")).c_str()) && !scope.isDisabled()) {
						entry_paging--;
						snprintf(page_buf, sizeof(page_buf), "%d", entry_paging + 1);
						fetch_target_page();
					}
				}
				{
					ImGui::SameLine();
					ImGui::SetNextItemWidth(60.f * scaling);
					if (ImGui::InputText("##page_input", page_buf, IM_ARRAYSIZE(page_buf),
						ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter,
						TextFilters::FilterNumber)) {
						entry_paging = atoi(page_buf) - 1;
						if (entry_paging < 0) entry_paging = 0;
						fetch_target_page();
					}
					ImGui::SameLine();
					DisabledScope scope(replay_results_ready() && fetch_replay_entry_future_.get().size() < 100);
					if (ImGui::Button((std::string(ICON_FA_CHEVRON_RIGHT "  ") + T("Next Page")).c_str())) {
						entry_paging++;
						snprintf(page_buf, sizeof(page_buf), "%d", entry_paging + 1);
						fetch_target_page();
					}
				}
			}
		}
	}
	ImGui::EndChild();

	ImGui::SameLine();
	ImGui::BeginChild(ImGui::GetID("gdxsv_replay_server_detail"), ImVec2(0, 0), true, ImGuiWindowFlags_DragScrolling);
	{
		if (replay_results_ready() && selected_replay_entry_index != -1) {
			const auto& entries = fetch_replay_entry_future_.get();
			const auto& entry = entries[selected_replay_entry_index];
			std::string battle_code = entry.replay_url.substr(entry.replay_url.find_last_of("/") + 1);
			battle_code = battle_code.substr(0, battle_code.find(".pb"));

			draw_server_favorite_button(entry.replay_url, battle_code);
			gdxsv_replay_draw_info(battle_code, entry.disk, (int)entry.users.size(), "", entry.start_unix, 0, entry.users,
								   entry.replay_url, true, entry.play_count);
			draw_round_detail(entry);
		}
	}
	scrollWhenDraggingOnVoid();
	windowDragScroll();
	ImGui::EndChild();
}

}  // namespace

std::string gdxsv_replay_dir() {
	const std::string custom = config::GdxReplayPath;
	if (!custom.empty()) {
		if (file_exists(custom))
			return custom;
		static std::mutex mutex;
		static std::string warned;
		std::lock_guard<std::mutex> lock(mutex);
		if (warned != custom) {
			WARN_LOG(COMMON, "Replay folder not found, using the default one: %s", custom.c_str());
			warned = custom;
		}
	}
	return get_writable_data_path("replays");
}

// Only the default folder is created: a chosen one missing now may be a mount
// point of an unplugged drive, and creating it would fill the internal disk.
static bool write_replay_file(const proto::BattleLogFile& log, const std::string& dir, const std::string& path, bool create_dir) {
	if (!file_exists(dir) && (!create_dir || !make_directory(dir)))
		return false;
	FILE* fp = nowide::fopen(path.c_str(), "wb");
	if (fp == nullptr)
		return false;
	const int fd = fileno(fp);
	const bool ok = fd != -1 && log.SerializeToFileDescriptor(fd);
	std::fclose(fp);
	if (!ok)
		nowide::remove(path.c_str());
	return ok;
}

std::string gdxsv_save_replay_file(const proto::BattleLogFile& log, const std::string& dir, const std::string& filename) {
	const std::string fallback = get_writable_data_path("replays");
	std::string path = dir + "/" + filename;
	if (write_replay_file(log, dir, path, dir == fallback))
		return path;
	if (dir != fallback) {
		WARN_LOG(COMMON, "SaveReplay: cannot write to %s, saving to %s instead", dir.c_str(), fallback.c_str());
		path = fallback + "/" + filename;
		if (write_replay_file(log, fallback, path, true))
			return path;
	}
	ERROR_LOG(COMMON, "SaveReplay: failed to write %s", path.c_str());
	return {};
}

// The slot-99 savestates published until 2026-10 hold the cost 295 the emulator used to force.
static bool is_outdated_replay_savestate(const std::string& path) {
	FILE* fp = nowide::fopen(path.c_str(), "rb");
	if (fp == nullptr) {
		return false;
	}
	std::vector<u8> buf;
	u8 chunk[65536];
	size_t n;
	while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
		buf.insert(buf.end(), chunk, chunk + n);
	}
	std::fclose(fp);
	const u64 digest = XXH64(buf.data(), buf.size(), 0);
	return digest == 0x7adff82350016e72ull || digest == 0x73a4d167c1db9910ull;
}

bool gdxsv_ensure_replay_savestate(int disk) {
	const auto save_path = hostfs::getSavestatePath(99, false);
	const bool exists = file_exists(save_path);
	if (exists && !is_outdated_replay_savestate(save_path)) {
		return true;
	}
	if (exists) {
		NOTICE_LOG(COMMON, "replay savestate is outdated, downloading again: %s", save_path.c_str());
	}

	http::init();
	std::vector<u8> downloaded;
	std::string content_type;
	const std::string url = disk == 1 ? "https://storage.googleapis.com/gdxsv/misc/gdx-disc1_99.state"
									  : "https://storage.googleapis.com/gdxsv/misc/gdx-disc2_99.state";
	int rc = http::get(url, downloaded, content_type);
	if (rc != 200) {
		ERROR_LOG(COMMON, "replay savestate download failure rc=%d url=%s", rc, url.c_str());
		return exists;
	}

	FILE* fp = nowide::fopen(save_path.c_str(), "wb");
	if (fp == nullptr) {
		ERROR_LOG(COMMON, "replay savestate save failure: %s", save_path.c_str());
		return false;
	}

	const auto written = fwrite(downloaded.data(), 1, downloaded.size(), fp);
	std::fclose(fp);
	return written == downloaded.size();
}

int gdxsv_live_viewer_count(const std::string& battle_code, bool force_refresh) {
	if (battle_code.empty()) return 0;

	if (fetch_viewers_future_.valid() && future_is_ready(fetch_viewers_future_)) {
		live_viewer_count_ = fetch_viewers_future_.get();
		fetch_viewers_future_ = std::shared_future<int>();
	}

	const auto now = std::chrono::steady_clock::now();
	const bool due = kViewerRefreshSeconds <= std::chrono::duration_cast<std::chrono::seconds>(now - viewers_last_fetch_).count();
	if (!fetch_viewers_future_.valid() && (due || force_refresh)) {
		viewers_last_fetch_ = now;
		// Capture the current count rather than reading the global from the
		// worker: the main thread writes it when a fetch lands.
		const int last_known = live_viewer_count_;
		fetch_viewers_future_ = std::async(std::launch::async, [battle_code, last_known]() -> int {
			std::vector<u8> dl;
			std::string content_type;
			http::init();
			const std::string url =
				config::loadStr("gdxsv", "LiveApiUrl", "https://lbs.gdxsv.net:8443/lbs") +
				"/spectators?battle_code=" + http::urlEncode(battle_code);
			if (http::get(url, dl, content_type) != 200) return last_known;
			try {
				nlohmann::json j = nlohmann::json::parse(dl);
				return j.value("spectators", 0);
			} catch (const nlohmann::json::exception&) {
			}
			return last_known;
		}).share();
	}

	return live_viewer_count_;
}

// ---- Live autoplay ----
// One live battle after another, until the viewer exits from the pause menu
// or cancels the wait between battles.
struct LiveAutoplay {
	bool active = false;
	bool four_screen = false;
	int pov = 0;
	// Between battles: looking for the next one in /status.
	bool waiting = false;
	std::chrono::steady_clock::time_point wait_since;
	// Watched or failed to start, so not picked again.
	std::set<std::string> seen;
	int watched = 0;
};
static LiveAutoplay live_autoplay_;

// While waiting, /status is polled faster than the Live tab does.
constexpr int kLiveAutoplayPollSeconds = 5;

static bool hosting_live_four_screen() {
	return gdxsv_multi_pov_current_role() == GdxsvMultiPovRole::Host && gdxsv_multi_pov_is_live();
}

static void live_autoplay_stop() {
	if (live_autoplay_.active) NOTICE_LOG(COMMON, "live autoplay: stopped after %d battles", live_autoplay_.watched);
	live_autoplay_ = {};
	// Closing the session tells the guests to quit.
	if (hosting_live_four_screen()) gdxsv_multi_pov_close();
}

void gdxsv_live_autoplay_begin(const std::string& battle_code, int pov, bool four_screen) {
	live_autoplay_ = {};
	if (!config::GdxLiveAutoNext) return;
	live_autoplay_.active = true;
	live_autoplay_.four_screen = four_screen;
	live_autoplay_.pov = pov;
	live_autoplay_.seen.insert(battle_code);
	live_autoplay_.watched = 1;
}

// Saves the state playback returns to, slot 90. From the online lobby, the
// connection stays open and loading slot 90 resumes it.
static void save_return_state() {
	gdxsv.SuspendLobby();
	if (gdxsv.IsSaveStateAllowed()) {
		dc_savestate(90);
	}
}

// Playback did not start: the game is still where save_return_state() left it.
static void cancel_return_state() {
	gdxsv.ResumeLobby();
}

// Starts one live battle from the lobby state. A four-screen host opens the
// session for the first battle and moves the open one on for later battles.
static bool start_live_battle(const std::string& battle_code, int pov, bool four_screen, bool savestate_ready) {
	save_return_state();
	if (!savestate_ready && !gdxsv_ensure_replay_savestate(gdxsv.Disk())) {
		cancel_return_state();
		return false;
	}

	if (four_screen) {
		std::string video_error;
		const bool moved_on = hosting_live_four_screen() ? gdxsv_multi_pov_host_publish_live_battle(battle_code)
														 : gdxsv_multi_pov_begin_live_host_session(battle_code, &video_error);
		if (!moved_on) {
			if (!video_error.empty()) gui_error(video_error);
			cancel_return_state();
			return false;
		}
		pov = 0;
	}

	dc_loadstate(99);
	if (gdxsv.StartLiveSpectate(battle_code.c_str(), pov)) {
		gui_state = GuiState::Closed;
		return true;
	}
	dc_loadstate(90);
	return false;
}

void gdxsv_start_live_spectate(const std::string& battle_code, int pov, bool four_screen, GdxsvPovMode pov_mode) {
	if (gdxsv_replay_fetch_busy()) return;
	live_autoplay_stop();
	pending_replay_start = PendingReplayStart{"", pov, four_screen, pov_mode, false, battle_code};
	gdxsv_replay_fetch_start("", gdxsv.Disk());
}

static void finish_live_start(const PendingReplayStart& start, bool savestate_ok) {
	const std::string& battle_code = start.live_battle_code;
	if (savestate_ok && start_live_battle(battle_code, start.pov, start.four_screen, true)) {
		// A battle the viewer picks opens in the POV mode picked, after the slot-99 load that can apply the command line's;
		// autoplay's next battles keep it.
		gdxsv_camera_set_pov_mode(start.pov_mode);
		gdxsv_live_autoplay_begin(battle_code, start.pov, start.four_screen);
	} else if (start.four_screen) {
		gdxsv_multi_pov_close();
	}
}

// The battle to move on to: a live one on this disk not watched yet, the most
// recently started first, so it is watched from as near its start as possible.
static const LiveEntry* live_autoplay_pick() {
	const std::string disk = "dc" + std::to_string(gdxsv.Disk());
	const LiveEntry* best = nullptr;
	for (const auto& e : live_entries_) {
		if (!e.live_spectate || e.disk != disk || live_autoplay_.seen.count(e.battle_code) != 0) continue;
		if (live_autoplay_.four_screen && e.users.size() != kGdxsvMultiPovScreens) continue;
		if (best == nullptr || best->updated_unix < e.updated_unix) best = &e;
	}
	return best;
}

static void live_autoplay_wait_dialog() {
	const bool fetched = live_harvest_fetch();
	const auto now = std::chrono::steady_clock::now();

	// Only a fetch issued after the wait began can name the next battle:
	// an older one may still list the battle that just ended as live.
	if (fetched && live_autoplay_.wait_since <= live_last_fetch_) {
		const LiveEntry* next = live_autoplay_pick();
		INFO_LOG(COMMON, "live autoplay: %d battles in progress, %s", (int)live_entries_.size(),
				 next != nullptr ? next->battle_code.c_str() : "none to watch");
		if (next != nullptr) {
			const std::string code = next->battle_code;
			const int pov = next->users.size() <= static_cast<size_t>(live_autoplay_.pov) ? 0 : live_autoplay_.pov;
			live_autoplay_.seen.insert(code);
			NOTICE_LOG(COMMON, "live autoplay: moving on to %s", code.c_str());
			if (start_live_battle(code, pov, live_autoplay_.four_screen, false)) {
				live_autoplay_.waiting = false;
				++live_autoplay_.watched;
				return;
			}
			WARN_LOG(COMMON, "live autoplay: could not start %s", code.c_str());
		}
	}
	const bool due = live_last_fetch_ < live_autoplay_.wait_since ||
		kLiveAutoplayPollSeconds <= std::chrono::duration_cast<std::chrono::seconds>(now - live_last_fetch_).count();
	if (!fetch_live_entry_future_.valid() && due) fetch_live_json();

	centerNextWindow();
	ImGui::SetNextWindowSize(ScaledVec2(420, 0));
	ImGui::SetNextWindowBgAlpha(0.85f);
	ImguiStyleVar _(ImGuiStyleVar_WindowPadding, ScaledVec2(20, 20));
	if (ImGui::Begin("##gdxsv_live_autoplay", nullptr,
					 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
		ImGui::Text("%s  %s", ICON_FA_TOWER_BROADCAST, T("Waiting for the next live battle..."));
		ImGui::NewLine();
		const auto waited = std::chrono::duration_cast<std::chrono::seconds>(now - live_autoplay_.wait_since).count();
		ImGui::TextDisabled(T("Battles watched: %d"), live_autoplay_.watched);
		ImGui::TextDisabled(T("Waiting for %lld:%02lld"), (long long)(waited / 60), (long long)(waited % 60));
		if (fetch_live_entry_http_status != 200 && !live_first_load_)
			ImGui::TextDisabled(T("Last update failed (HTTP %d)."), fetch_live_entry_http_status);
		ImGui::NewLine();
		if (ImGui::Button((std::string(ICON_FA_XMARK "  ") + T("Stop")).c_str(), ScaledVec2(120, 40))) {
			live_autoplay_stop();
		}
	}
	ImGui::End();
}

// Fire-and-forget: notify server of replay play (HTTP replays only)
static void gdxsv_notify_replay_played(const std::string& replay_file) {
	if (replay_file.find("http") != 0) return;
	const auto pos = replay_file.find_last_of("/");
	if (pos == std::string::npos) return;
	std::string battle_code = replay_file.substr(pos + 1);
	const auto dot = battle_code.find(".pb");
	if (dot != std::string::npos) {
		battle_code = battle_code.substr(0, dot);
	}
	std::thread([battle_code]() {
		http::init();
		std::vector<u8> dl;
		std::string content_type;
		auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::system_clock::now().time_since_epoch()).count();
		std::string url = replay_api_url("/replay_played?battle_code=")
			+ http::urlEncode(battle_code) + "&_t=" + std::to_string(ts);
		http::get(url, dl, content_type);
	}).detach();
}

void gdxsv_start_replay(const std::string& replay_file, int pov, bool four_screen, GdxsvPovMode pov_mode) {
	if (gdxsv_replay_fetch_busy()) return;
	live_autoplay_stop();
	if (replay_file.compare(0, 4, "http") == 0 && !replay_url_allowed(replay_file)) {
		ERROR_LOG(COMMON, "replay URL refused: %s", replay_file.c_str());
		broken_replay_path = replay_file;
		return;
	}
	pending_replay_start = PendingReplayStart{replay_file, pov, four_screen, pov_mode, false};
	gdxsv_replay_fetch_start(replay_file, gdxsv.Disk());
}

static bool finish_replay_start() {
	if (!pending_replay_start) return false;
	GdxsvReplayFetchResult fetched;
	if (!gdxsv_replay_fetch_take(fetched)) return false;
	const PendingReplayStart start = *pending_replay_start;
	pending_replay_start.reset();
	if (!start.live_battle_code.empty()) {
		finish_live_start(start, fetched.savestate_ok);
		return true;
	}
	const std::string& replay_file = start.replay_file;
	const int pov = start.pov;
	const bool four_screen = start.four_screen;
	const GdxsvPovMode pov_mode = start.pov_mode;
	if (fetched.savestate_ok && !fetched.replay_ok) {
		broken_replay_path = replay_file;
		return true;
	}
	save_return_state();

	if (!fetched.savestate_ok) {
		cancel_return_state();
	} else {
		// Report video-sharing failures without loading a single-screen replay.
		std::vector<uint8_t> hosted_replay = std::move(fetched.replay);
		std::string video_error;
		if (four_screen && gdxsv_multi_pov_begin_host_session(replay_file, hosted_replay, &video_error)) {
			dc_loadstate(99);
			if (gdxsv.StartReplayBuffer(hosted_replay, 0)) {
				gdxsv_camera_set_pov_mode(GdxsvPovMode::Player);
				gui_state = GuiState::Closed;
				gdxsv_notify_replay_played(replay_file);
			} else {
				gdxsv_multi_pov_close();
				dc_loadstate(90);
				broken_replay_path = replay_file;
			}
			return true;
		}
		if (!video_error.empty()) {
			gui_error(video_error);
			cancel_return_state();
			return true;
		}

		dc_loadstate(99);
		if (hosted_replay.empty() ? gdxsv.StartReplayFile(replay_file.c_str(), pov) : gdxsv.StartReplayBuffer(hosted_replay, pov)) {
			// A replay the viewer picks opens in the POV mode picked, after the slot-99 load that can apply the command line's.
			gdxsv_camera_set_pov_mode(pov_mode);
			gui_state = GuiState::Closed;
			gdxsv_notify_replay_played(replay_file);
		} else {
			dc_loadstate(90);
			broken_replay_path = replay_file;
		}
	}
	return true;
}

void gdxsv_replay_start_tick() {
	if (!pending_replay_start) {
		GdxsvReplayFetchResult dropped;
		gdxsv_replay_fetch_take(dropped);
		return;
	}
	if (pending_replay_start->from_test) {
		if (finish_replay_start() && gui_state == GuiState::Closed) emu.start();
	} else if (gui_state != GuiState::GdxsvReplay) {
		gdxsv_replay_fetch_drop();
		pending_replay_start.reset();
	}
}

void gdxsv_test_start_replay_tick() {
	static const char* trigger = getenv("GDXSV_TEST_START_REPLAY");
	if (trigger == nullptr || !gdxsv.IsOnline()) return;
	if (pending_replay_start) return;
	FILE* f = std::fopen(trigger, "r");
	if (f == nullptr) return;
	char buf[1024];
	const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
	std::fclose(f);
	std::string path(buf, n);
	while (!path.empty() && std::isspace((unsigned char)path.back())) path.pop_back();
	if (path.empty()) return;  // still being written
	std::remove(trigger);
	const std::string four_screen_prefix = "four_screen ";
	const bool four_screen = path.rfind(four_screen_prefix, 0) == 0;
	if (four_screen) path.erase(0, four_screen_prefix.size());
	// As the menu and its Live & Replays button would.
	if (gdxsv.InGame() || !gdxsv.HookOpenMenu() || !gdxsv.CanSuspendLobby()) {
		NOTICE_LOG(COMMON, "test: menu refused, replay %s not started", path.c_str());
		return;
	}
	NOTICE_LOG(COMMON, "test: starting replay %s from the lobby%s", path.c_str(), four_screen ? " (4 screens)" : "");
	emu.stop();
	gdxsv_start_replay(path, 0, four_screen, GdxsvPovMode::Player);
	if (pending_replay_start)
		pending_replay_start->from_test = true;
	else if (gui_state == GuiState::Closed)
		emu.start();
}

void gdxsv_end_replay(std::string error, bool user_exit) {
	// Own the message: restoring the previous state resets the replay backend.
	emu.stop();
	dc_loadstate(90);
	settings.input.fastForwardMode = false;

	// A live battle that ended on its own: on to the next one. A battle that
	// could not be played is skipped the same way.
	if (live_autoplay_.active && !user_exit) {
		if (!error.empty()) WARN_LOG(COMMON, "live autoplay: battle ended with an error: %s", error.c_str());
		live_autoplay_.waiting = true;
		live_autoplay_.wait_since = std::chrono::steady_clock::now();
		gui_state = GuiState::GdxsvReplay;
		return;
	}
	live_autoplay_stop();

	// Started from the online lobby: back to the lobby game.
	if (gdxsv.IsOnline() && error.empty()) {
		gui_state = GuiState::Closed;
		emu.start();
		return;
	}

	// Reopen the browser; ImGui retains the tab that launched playback.
	gui_state = GuiState::GdxsvReplay;
	if (!error.empty()) {
		gui_error(error);
	}
}

void gdxsv_replay_select_dialog() {
	if (finish_replay_start()) return;
	if (live_autoplay_.waiting) {
		live_autoplay_wait_dialog();
		return;
	}

	// Discard outdated results between frames, once the old request is done.
	// The next fetch snapshots all current filters; outdated results stay hidden.
	if (replay_results_dirty &&
		(!fetch_replay_entry_future_.valid() || future_is_ready(fetch_replay_entry_future_))) {
		fetch_replay_entry_future_ = {};
		replay_results_dirty = false;
	}

	centerNextWindow();
	ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);

	scaling = settings.display.uiScale;
	normal_padding = ImGui::GetStyle().FramePadding;

	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
	ImGui::Begin((std::string(T("Live & Replays")) + "###gdxsv_emu_replay_menu").c_str(), nullptr,
				 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse);

	if (ImGui::Button((std::string(ICON_FA_XMARK "  ") + T("Close")).c_str(), ScaledVec2(100, 40))) {
		gui_state = GuiState::Commands;
	}

	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ScaledVec2(16, 6));
	if (ImGui::BeginTabBar("replays", ImGuiTabBarFlags_NoTooltip)) {
		if (ImGui::BeginTabItem((std::string(ICON_FA_TOWER_BROADCAST "  ") + T("Live") + "###live").c_str())) {
			gdxsv_replay_live_tab();
			ImGui::EndTabItem();
		}

		if (ImGui::BeginTabItem((std::string(ICON_FA_FOLDER "  ") + T("Local") + "###local").c_str())) {
			gdxsv_replay_local_tab();
			ImGui::EndTabItem();
		}

		const ImGuiTabItemFlags server_flags = select_server_tab ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
		select_server_tab = false;
		if (ImGui::BeginTabItem((std::string(ICON_FA_GLOBE "  ") + T("Server") + "###server").c_str(), nullptr, server_flags)) {
			gdxsv_replay_server_tab();
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
	ImGui::PopStyleVar();

	ImGui::End();
	ImGui::PopStyleVar();  // ImGuiStyleVar_WindowRounding
}
