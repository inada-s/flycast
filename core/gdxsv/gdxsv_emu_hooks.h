#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
// Functions provided to the emulator by the gdxsv module.

// Signed microseconds added to the main loop's frame period (see
// gdxsv_frame_limiter.cpp). Negative runs the emulator slightly fast, positive
// slightly slow. Replay and Live Spectate steer this to hold a target distance
// behind the live edge without the visible hitch a whole-frame stall causes.
// Zero everywhere else, so normal play and online battle are untouched.
extern std::atomic<int> gdxsv_frame_period_trim_us;

namespace http {
struct PostField;
}

bool gdxsv_enabled();

bool gdxsv_is_ingame();

bool gdxsv_is_online();

bool gdxsv_is_savestate_allowed();

void gdxsv_emu_flycast_init();
void gdxsv_emu_flycast_term();

// macOS: identify hidden guests before AppKit starts and suppress foreground activation.
bool gdxsv_emu_app_init(int argc, const char* const argv[]);

void gdxsv_emu_start();

void gdxsv_emu_reset(bool loading_state = false);

// All deserialization paths, including replay seeks and rollback.
void gdxsv_emu_state_restored();

void gdxsv_emu_vblank();

void gdxsv_emu_end_frame();

// Emulator::run and the emulation thread: after a frame ran (before ggpo::nextFrame).
void gdxsv_emu_next_frame();
// The emulation thread (threaded rendering): after ggpo::nextFrame.
void gdxsv_emu_frame_end();
// The emulation thread (threaded rendering) and the render thread (core/ui/render_thread.h): when they start.
void gdxsv_emu_thread_start();

// Waits of the emulation thread, timed for P2PMatchingReport while a rollback battle runs
// (gdxsv_net_report.cpp). gdxsv_wait_begin returns 0 when off; gdxsv_wait_end then does nothing.
enum class GdxsvWait { Queue, Count };
extern std::atomic<bool> gdxsv_net_report_on;
int64_t gdxsv_net_report_ticks();
void gdxsv_net_report_wait(GdxsvWait wait, int64_t beginTicks);
inline int64_t gdxsv_wait_begin() { return gdxsv_net_report_on.load(std::memory_order_relaxed) ? gdxsv_net_report_ticks() : 0; }
inline void gdxsv_wait_end(GdxsvWait wait, int64_t beginTicks) {
	if (beginTicks != 0) gdxsv_net_report_wait(wait, beginTicks);
}

// mainui_loop: before the first frame, once per frame after the renderer
// switch (the FixedFrequency wait when the frame was rendered), at exit.
void gdxsv_emu_mainui_loop_start();
void gdxsv_emu_mainui_loop(bool rendered);
// The render thread (core/ui/render_thread.h): after it presented a frame.
void gdxsv_emu_render_presented();
void gdxsv_emu_mainui_loop_end();

// True when a setting changed that needs the graphics context recreated.
bool gdxsv_emu_mainui_reinit_needed();
// True while the render thread must stop for a pass: the four-screen grid changes its video receivers only then.
bool gdxsv_emu_mainui_context_needed();

void gdxsv_emu_rpc();

// Before a state is saved; false: it is not saved.
bool gdxsv_emu_savestate(int slot);

void gdxsv_emu_loadstate(int slot);

bool gdxsv_emu_menu_open();

// Commands (pause) menu, first column: the Live & Replays button.
void gdxsv_emu_gui_display_commands(float buttonWidth);
void gdxsv_emu_gui_display();

void gdxsv_emu_gui_display_replay();

void gdxsv_emu_settings_gdxsv_tab();
void gdxsv_emu_settings_video();

void gdxsv_emu_apply_base_settings();
// After each settings load (config::Settings::load)
void gdxsv_emu_settings_loaded();

// Settings > General > Custom Paths and the gdxsv tab. Not on Android or iOS.
void gdxsv_emu_settings_replay_folder();

// Settings > Advanced: gdxsv debug fields.
void gdxsv_emu_settings_advanced();

// settings.gdxsv.skipRenderingAddr for a rollback frame run: the skip
// rendering hook address, or 0 to render in full.
uint32_t gdxsv_emu_skip_rendering_addr(bool last_frame);

const char* gdxsv_emu_settings_text_for_preparing_font();

// The in-memory log as sent in reports, with the data folders and the OS account name masked in paths.
std::string gdxsv_report_log();
std::string gdxsv_report_log_scrub(const std::string& line, const std::vector<std::string>& data_paths,
								   const std::vector<std::string>& account_names);

void gdxsv_gui_display_osd();

void gdxsv_crash_append_log(FILE* f);

void gdxsv_crash_append_tag(const std::string& logfile, std::vector<http::PostField>& post_fields);

// Writes config_path to copy_path with the value of [gdxsv] loginkey masked; false if a file cannot be read or written.
bool gdxsv_crash_config_copy(const std::string& config_path, const std::string& copy_path);

bool gdxsv_is_using_memwatch();

// Headless test mode (gdxsv:headless=yes): no window, no graphics API, the
// null renderer. Meant for automated runs on machines without a display.
bool gdxsv_headless();

// True in a 4-player replay guest (a screen spawned and driven by a host).
bool gdxsv_is_multi_pov_guest();

// Alt+Enter / F11. Hidden replay guests consume the key; the host uses
// the ordinary SDL full-screen controls.
bool gdxsv_emu_toggle_fullscreen();

// Exit status the process should end with. gdxsv sets it from local test
// results so a harness can tell a finished match from a broken one.
void gdxsv_set_exit_code(int code);
int gdxsv_exit_code();

// Exit the process immediately with the given status, flushing open files but
// skipping teardown. Used to end a finished headless test: there is no window,
// GPU or audio device to release, and the normal SDL teardown path can crash
// on the way out, which would mask the test's real result.
[[noreturn]] void gdxsv_headless_exit(int code);

bool gdxsv_is_release_build();

// getenv for test-only variables; null in release builds.
const char* gdxsv_test_env(const char* name);
