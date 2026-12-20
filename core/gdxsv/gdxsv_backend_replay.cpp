#include "gdxsv_backend_replay.h"
#include "gdxsv_config.h"

#include "gdxsv_multi_pov.h"
#include "gdxsv_multi_pov_audio.h"

#include <nowide/cstdio.hpp>
#include <xxhash.h>

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <locale>
#include <sstream>
#include <ctime>
#include <thread>

#include "SDL_events.h"
#include "cfg/option.h"
#include "audio/audiostream.h"
#include "emulator.h"
#include "ui/mainui.h"
#include "gdx_rpc.h"
#include "gdxsv.h"
#include "gdxsv_camera.h"
#include "gdxsv_emu_hooks.h"
#include "gdxsv_translation.h"
#include "gdxsv_replay_util.h"
#include "gdxsv_round_counters.h"
#include "gdxsv_sleep.h"
#include "input/gamepad_device.h"
#include "libs.h"
#include "oslib/oslib.h"
#include "ui/gui.h"
#include "ui/gui_util.h"
#include "ui/settings.h"
#include "ui/IconsFontAwesome6.h"
#include "sdl/sdl.h"

using namespace std::chrono;

namespace {
// gdxsv:hashlog=yes: one line per delivered input, "input hash size", a hash of the
// four Disc 2 player work blocks (0x0c3d1cd4 + 0x2000 * player: position, motion,
// mostly floats) as the game asks for that input. Not all of RAM: other bytes
// follow host timing (counters a few vblanks apart between two runs).
constexpr u32 kPlayerWorkOffset = 0x3d1cd4;
constexpr u32 kPlayerWorkSize = 4 * 0x2000;
FILE* replayHashLog;

void CloseReplayHashLog() {
	if (replayHashLog != nullptr) {
		fclose(replayHashLog);
		replayHashLog = nullptr;
	}
}

std::string formatLocalClock(time_t ts) {
	char buf[16];
	const std::tm* t = std::localtime(&ts);
	if (t == nullptr || std::strftime(buf, sizeof(buf), "%H:%M", t) == 0) {
		return {};
	}
	return buf;
}

MapleInputState liveInputState() {
	MapleInputState input;

	input.kcode = kcode[0];
	input.halfAxes[PJTI_L] = lt[0];
	input.halfAxes[PJTI_R] = rt[0];
	input.halfAxes[PJTI_L2] = lt2[0];
	input.halfAxes[PJTI_R2] = rt2[0];
	input.fullAxes[PJAI_X1] = joyx[0];
	input.fullAxes[PJAI_Y1] = joyy[0];

	if (input.halfAxes[PJTI_L2] >= 64) input.kcode &= ~(DC_BTN_A | DC_BTN_X);
	if (input.halfAxes[PJTI_R2] >= 64) input.kcode &= ~(DC_BTN_A | DC_BTN_Y);

	return input;
}

// Maple input to MCS pad input. Keep GGPO/replay packed trigger bits, and also
// accept live trigger axes for replay takeover input.
u16 convertInput(MapleInputState input) {
	u16 r = 0;
	if (~input.kcode & DC_BTN_A) r |= McsKeyCode::A;
	if (~input.kcode & DC_BTN_B) r |= McsKeyCode::B;
	if (~input.kcode & DC_BTN_C) r |= McsKeyCode::C;
	if (~input.kcode & DC_BTN_X) r |= McsKeyCode::X;
	if (~input.kcode & DC_BTN_Y) r |= McsKeyCode::Y;
	if (~input.kcode & DC_BTN_Z) r |= McsKeyCode::Z;
	if (~input.kcode & DC_DPAD_UP) r |= McsKeyCode::UP;
	if (~input.kcode & DC_DPAD_DOWN) r |= McsKeyCode::DOWN;
	if (~input.kcode & DC_DPAD_RIGHT) r |= McsKeyCode::RIGHT;
	if (~input.kcode & DC_DPAD_LEFT) r |= McsKeyCode::LEFT;
	if (~input.kcode & DC_BTN_START) r |= McsKeyCode::START;
	if ((~input.kcode & (DC_BTN_BITMAPPED_LAST << 1)) || input.halfAxes[PJTI_L] >= 0x4000) r |= McsKeyCode::LT;
	if ((~input.kcode & (DC_BTN_BITMAPPED_LAST << 2)) || input.halfAxes[PJTI_R] >= 0x4000) r |= McsKeyCode::RT;
	if ((input.fullAxes[0] >> 8) + 128 <= 128 - 0x20) r |= McsKeyCode::LEFT;
	if ((input.fullAxes[0] >> 8) + 128 >= 128 + 0x20) r |= McsKeyCode::RIGHT;
	if ((input.fullAxes[1] >> 8) + 128 <= 128 - 0x20) r |= McsKeyCode::UP;
	if ((input.fullAxes[1] >> 8) + 128 >= 128 + 0x20) r |= McsKeyCode::DOWN;
	return r;
}

u16 liveTakeoverMcsInput() {
	return convertInput(liveInputState());
}

u16 replayMcsInput(const proto::BattleLogFile& log_file, int frame, int player) {
	if (frame < 0 || frame >= log_file.inputs_size() || player < 0 || player >= log_file.users_size()) {
		return 0;
	}
	return u16(log_file.inputs(frame) >> (player * 16));
}

void drawTakeoverInput(u16 target, u16 current) {
	const ImVec4 matched(0.4f, 0.9f, 0.5f, 1.0f);
	const ImVec4 missing(1.0f, 0.8f, 0.3f, 1.0f);
	const ImVec4 extra(1.0f, 1.0f, 1.0f, 1.0f);
	ImGui::TextUnformatted(T("Input:"));
	if (target == 0) {
		ImGui::SameLine();
		ImGui::TextColored(current == 0 ? matched : missing, "%s", T("Neutral"));
	}

	auto append = [&](u16 code, const char* name) {
		if (((target | current) & code) == 0)
			return;
		name = T(name);
		ImGui::SameLine();
		if (ImGui::CalcTextSize(name).x > ImGui::GetContentRegionAvail().x)
			ImGui::NewLine();
		const ImVec4 color = (target & code) ? (current & code ? matched : missing) : extra;
		ImGui::TextColored(color, "%s", name);
	};

	append(McsKeyCode::UP, "Up");
	append(McsKeyCode::DOWN, "Down");
	append(McsKeyCode::LEFT, "Left");
	append(McsKeyCode::RIGHT, "Right");
	append(McsKeyCode::A, "A");
	append(McsKeyCode::B, "B");
	append(McsKeyCode::X, "X");
	append(McsKeyCode::Y, "Y");
	append(McsKeyCode::LT, "LT");
	append(McsKeyCode::RT, "RT");
}
}  // namespace

void GdxsvBackendReplay::Reset() {
	gdxsv_multi_pov_audio_reset();
	live_downlink_.Stop();
	refused_newer_version_ = false;
	live_mode_ = false;
	live_session_ = false;
	exit_requested_ = false;
	live_feeding_ = false;
	live_from_host_ = false;
	frames_without_input_ = 0;
	frames_without_input_key_ = -1;
	live_counter_reconstruction_ = false;
	live_catching_up_ = true;
	live_following_ = true;
	live_at_edge_ = false;
	live_round_jump_pending_ = false;
	live_start_msg_pending_ = false;
	live_initial_catchup_ = false;
	live_initial_backlog_ = true;
	state_ = State::None;
	ui_commands_.clear();
	ctrl_commands_.clear();
	lbs_tx_reader_.Clear();
	log_file_.Clear();
	replay_error_.clear();
	recv_buf_.clear();
	pov_ = 0;
	key_msg_count_ = 0;
	start_msg_count_ = 0;
	briefing_start_frame_ = 0;
	briefing_start_frame_round_ = 0;
	recv_delay_ = 0;
	end_of_frame_ = false;
	seeking_ = false;
	pause_menu_opend_ = false;
	lbs_first_skip_ = false;
	ctrl_play_speed_ = 0;
	fast_forward_pending_ = false;
	ctrl_step_frame_ = false;
	menu_step_frame_ = false;
	ctrl_pause_ = false;
	ctrl_loading_ = false;
	ctrl_loading_wait_frames_ = 0;
	live_unanswered_frame_ = -1;
	save_converted_log_ = false;
	multi_pov_host_ = false;
	multi_pov_guest_ = false;
	multi_pov_speed_burst_ = false;
	multi_pov_published_frame_ = -1;
	multi_pov_seek_generation_ = 0;
	multi_pov_step_target_ = -1;
	multi_pov_system_move_ = false;
	multi_pov_seek_round_ = 0;
	multi_pov_start_barrier_pending_ = false;
	multi_pov_start_barrier_done_ = false;
	timeline_revision_ = 0;
	displayed_timeline_revision_ = 0;
	ctrl_bar_visibility_ = 0.0f;
	ctrl_bar_idle_timer_ = 0.0f;
	ctrl_bar_prev_kcode_ = ~0u;
	audio_fade_frames_ = 0;
	step_hold_timer_ = 0.0f;
	flash_left_ = 0.0f;
	flash_right_ = 0.0f;
	flash_up_ = 0.0f;
	flash_down_ = 0.0f;
	ctrl_bar_prev_mouse_x_ = -1.0f;
	ctrl_bar_prev_mouse_y_ = -1.0f;
	ctrl_bar_dragging_ = false;
	ctrl_bar_drag_target_frame_ = -1;
	ctrl_input_release_pending_ = false;
	mouse_holds_a_ = false;
	key_holds_ = 0;
	settings.gdxsv.replayModeActive = false;
	settings.aica.audioFade = 1.0f;
	takeover_ = false;
	takeover_saved_frame_ = -1;
	takeover_countdown_ = 0;
	takeover_target_input_ = 0;
	takeover_input_buf_.clear();
	gdxsv_save_state.Reset();
	gdxsv.key_display_.Clear();
	ui_snapshot_.Publish({});
}

void GdxsvBackendReplay::OnMainUiLoop() {
	// Consume even when controls are blocked, so a press cannot leak past a menu or loading screen.
	const bool fast_forward = fast_forward_pending_.exchange(false);
	const UiState ui = ui_snapshot_.Read();
	if (ui.state == State::End) {
		// The god's eye view leaves with the playback: the emulator runs on for the frame or two that takes. At most half a
		// second; the state loaded next takes it then.
		const auto now = std::chrono::steady_clock::now();
		if (end_wait_until_ == std::chrono::steady_clock::time_point{}) end_wait_until_ = now + std::chrono::milliseconds(500);
		if (!gdxsv_camera_left() && now < end_wait_until_) return;
		end_wait_until_ = {};
		// A headless replay run is done the moment playback ends: exit with
		// success so a backward-compat harness sees the replay played through,
		// or with 4 when playback stopped on an error (a desync).
		if (gdxsv_headless()) {
			if (!replay_error_.empty()) ERROR_LOG(COMMON, "headless replay stopped: %s", replay_error_.c_str());
			gdxsv_headless_exit(replay_error_.empty() ? 0 : 4);
		}
		// Join emulation before resetting its state or restoring the lobby.
		emu.stop();
		state_ = State::None;
		// Also lifts memwatch's page protection, which the unload below
		// would otherwise trip over.
		gdxsv_save_state.Reset();
		ctrl_input_release_pending_ = false;
		ui_snapshot_.Publish({});
		gdxsv.netmode_ = Gdxsv::NetMode::Offline;
		// A live guest waits for the host's next battle (gdxsv_emu_hooks).
		if (gdxsv_is_multi_pov_guest() && gdxsv_multi_pov_is_live()) {
			NOTICE_LOG(COMMON, "multi-pov: guest live playback ended; waiting for the host");
			return;
		}
		// A 4-player replay guest has no menu to go back to: it closes.
		if (gdxsv_is_multi_pov_guest()) {
			NOTICE_LOG(COMMON, "multi-pov: guest playback ended; closing this screen");
			gdxsv_multi_pov_close();
			dc_exit();
			return;
		}
		gdxsv_end_replay(replay_error_, exit_requested_);
		return;
	}

	if (ui.state <= State::LbsStartBattleFlow) {
		if (ctrl_commands_.empty() && ui_commands_.empty() && !lbs_first_skip_) {
			ui_commands_.emplace_back(ReplayCtrlCommand::SeekForward, ui.bootSeekFrames);
			lbs_first_skip_ = true;
		}
	}

	// A 4-player replay guest has no controls of its own.
	if (State::LbsStartBattleFlow <= ui.state && !ui.pauseMenuOpen && !gdxsv_is_multi_pov_guest()) {
		auto input = mapleInputState[0];
		// Map analog stick to d-pad (fullAxes are 16-bit, >> 8 to match convertInput thresholds)
		if ((input.fullAxes[0] >> 8) + 128 <= 128 - 0x20) input.kcode &= ~DC_DPAD_LEFT;
		if ((input.fullAxes[0] >> 8) + 128 >= 128 + 0x20) input.kcode &= ~DC_DPAD_RIGHT;
		if ((input.fullAxes[1] >> 8) + 128 <= 128 - 0x20) input.kcode &= ~DC_DPAD_UP;
		if ((input.fullAxes[1] >> 8) + 128 >= 128 + 0x20) input.kcode &= ~DC_DPAD_DOWN;
		// In the god's eye view with the gamepad toggle on, the 1 to 5 keys pick players: game buttons the keyboard
		// maps to them are held back, as long as the keys are held or the poll, which can trail them, still has them.
		const u32 key_buttons = !ui.takeover && ui.inGame ? gdxsv_camera_key_buttons() : 0;
		key_holds_ = key_buttons | (key_holds_ & ~input.kcode);
		input.kcode |= key_holds_;
		// The god's eye view may take the d-pad to turn and zoom the camera, X and Y to tilt it, and B to step whom it follows.
		if (!ui.takeover && ui.inGame && gdxsv_camera_gods_eye()) {
			gdxsv_camera_steer(input.kcode);
			if (gdxsv_camera_dpad_steers()) input.kcode |= DC_DPAD_UP | DC_DPAD_DOWN | DC_DPAD_LEFT | DC_DPAD_RIGHT;
		}
		// In the god's eye view the left mouse button turns the view: a click on A it may stand for does not pause. This
		// input is the emulator's last controller poll, which can trail the mouse by a frame, so A stays held back until
		// the poll has let it go too.
		if (!ui.takeover && ui.inGame && gdxsv_camera_takes_mouse())
			mouse_holds_a_ = true;
		else if (input.kcode & DC_BTN_A)
			mouse_holds_a_ = false;
		if (mouse_holds_a_) input.kcode |= DC_BTN_A;

		static u32 prev_kcode = 0;
		if (prev_kcode == 0) prev_kcode = input.kcode;
		if (ctrl_input_release_pending_) {
			const u32 replay_control_buttons = ui.takeover ? DC_BTN_START :
				DC_BTN_A | DC_BTN_START | DC_DPAD_UP | DC_DPAD_DOWN | DC_DPAD_LEFT | DC_DPAD_RIGHT;
			step_hold_timer_ = 0.0f;
			prev_kcode = input.kcode;
			if ((~input.kcode & replay_control_buttons) == 0) {
				ctrl_input_release_pending_ = false;
			}
			delayedKeysUp();
			return;
		}
		const u32 pressed = ~((input.kcode ^ prev_kcode) & ~input.kcode);

		if (input.kcode != prev_kcode || fast_forward) {
			if (ui.takeover) {
				if (~pressed & DC_BTN_START) {
					ui_commands_.emplace_back(ReplayCtrlCommand::RetryTakeover);
				}
			} else {
				// A: Play/Pause toggle
				if (~pressed & DC_BTN_A) {
					ui_commands_.emplace_back(ReplayCtrlCommand::TogglePause);
				}
				// Right: Step frame (paused) / Seek forward (playing)
				else if (~pressed & DC_DPAD_RIGHT) {
					if (ui.paused) {
						ui_commands_.emplace_back(ReplayCtrlCommand::StepFrame);
					} else {
						ui_commands_.emplace_back(ReplayCtrlCommand::SeekForward);
					}
					flash_right_ = 0.3f;
				}
				// Left: Step frame backward (paused) / Seek backward (playing)
				else if (~pressed & DC_DPAD_LEFT) {
					if (ui.paused) {
						ui_commands_.emplace_back(ReplayCtrlCommand::StepFrameBackward);
					} else {
						ui_commands_.emplace_back(ReplayCtrlCommand::SeekBackward);
					}
					flash_left_ = 0.3f;
				}
				// Fast-forward shares the speed controls, but never interrupts loading or live bootstrap.
				else if (fast_forward && !ui.loading && (!ui.liveMode || ui.inGame) && ui.takeoverCountdown == 0 &&
						 !(~input.kcode & (DC_DPAD_LEFT | DC_DPAD_RIGHT))) {
					ui_commands_.emplace_back(ReplayCtrlCommand::ToggleFastForward);
					(ui.playSpeed == ReplayMaxSpeed ? flash_down_ : flash_up_) = 0.3f;
					ctrl_bar_idle_timer_ = 3.0f;
				}
				// Up/Down: Speed control (ignored while Left/Right is held)
				else if ((~pressed & DC_DPAD_UP) && !(~input.kcode & DC_DPAD_LEFT) && !(~input.kcode & DC_DPAD_RIGHT)) {
					ui_commands_.emplace_back(ReplayCtrlCommand::NextSpeed, 1);
					if (ui.playSpeed < ReplayMaxSpeed) flash_up_ = 0.3f;
				}
				else if ((~pressed & DC_DPAD_DOWN) && !(~input.kcode & DC_DPAD_LEFT) && !(~input.kcode & DC_DPAD_RIGHT)) {
					ui_commands_.emplace_back(ReplayCtrlCommand::NextSpeed, -1);
					if (ui.playSpeed > -2) flash_down_ = 0.3f;
				}
			}
		}
		prev_kcode = input.kcode;

		// Auto-repeat for Left/Right held
		if (!ui.takeover) {
			bool holding_lr = (~input.kcode & DC_DPAD_RIGHT) || (~input.kcode & DC_DPAD_LEFT);
			if (holding_lr) {
				step_hold_timer_ += ImGui::GetIO().DeltaTime;
				if (step_hold_timer_ >= 0.5f && ctrl_commands_.empty() && ui_commands_.empty()) {
					if (~input.kcode & DC_DPAD_RIGHT) {
						if (ui.paused) {
							ui_commands_.emplace_back(ReplayCtrlCommand::StepFrame);
						} else {
							ui_commands_.emplace_back(ReplayCtrlCommand::SeekForward);
						}
						flash_right_ = 0.3f;
					} else {
						if (ui.paused) {
							ui_commands_.emplace_back(ReplayCtrlCommand::StepFrameBackward);
						} else {
							ui_commands_.emplace_back(ReplayCtrlCommand::SeekBackward);
						}
						flash_left_ = 0.3f;
					}
				}
			} else {
				step_hold_timer_ = 0.0f;
			}
		} else {
			step_hold_timer_ = 0.0f;
		}
	}

	delayedKeysUp();
}

void GdxsvBackendReplay::UpdateReplayFlow() {
	if (state_ == State::McsWaitJoin) {
		if (ctrl_commands_.empty()) {
			if (takeover_) {
				ctrl_commands_.emplace_back(ReplayCtrlCommand::RetryTakeover);
			} else if (config::GdxReplaySkipMsSelection && !live_session_) {
				BeginLoadingHud();
				ctrl_commands_.emplace_back(ReplayCtrlCommand::SeekToBriefing);
			}
		}
	}

	if (state_ == State::McsInBattle) {
		const int disk = gdxsv.Disk();
		const int COM_R_No0 = disk == 1 ? 0x0c2f6639 : 0x0c391d79;
		if (gdxsv_ReadMem8(COM_R_No0) == 4 && (gdxsv_ReadMem8(COM_R_No0 + 5) == 3 || gdxsv_ReadMem8(COM_R_No0 + 5) == 4)) {
			if (takeover_) {
				if (ctrl_commands_.empty()) {
					ctrl_commands_.emplace_back(ReplayCtrlCommand::RetryTakeover);
				}
			} else {
				// re-battle end
				NOTICE_LOG(COMMON, "re-battle end at key_msg_count_ %d", key_msg_count_);
				Stop();
			}
		} else if (gdxsv_ReadMem8(COM_R_No0) == 4 && gdxsv_ReadMem8(COM_R_No0 + 5) != 0) {
			if (ctrl_commands_.empty()) {
				if (takeover_) {
					ctrl_commands_.emplace_back(ReplayCtrlCommand::RetryTakeover);
				} else if (config::GdxReplaySkipMsSelection && !live_session_) {
					BeginLoadingHud();
					ctrl_commands_.emplace_back(ReplayCtrlCommand::SeekToBriefing);
				}
			}
		}
	}
}

bool GdxsvBackendReplay::IsInBriefing() const {
	const int disk = gdxsv.Disk();
	const u32 addr1 = disk == 1 ? 0x0c336254u : 0x0c3d16d4u;
	const u32 addr2 = disk == 1 ? 0x0c336255u : 0x0c3d16d5u;
	return gdxsv_ReadMem8(addr1) == 2 && gdxsv_ReadMem8(addr2) == 5;
}

bool GdxsvBackendReplay::IsInGame() const {
	const int disk = gdxsv.Disk();
	const u32 addr1 = disk == 1 ? 0x0c336254u : 0x0c3d16d4u;
	const u32 addr2 = disk == 1 ? 0x0c336255u : 0x0c3d16d5u;
	return gdxsv_ReadMem8(addr1) == 2 && gdxsv_ReadMem8(addr2) == 7;
}

void GdxsvBackendReplay::OnEndOfFrame() {
	end_of_frame_ = true;
	emu.getSh4Executor()->Stop();
}

void GdxsvBackendReplay::BeginSilentSeek(bool capture_audio) {
	settings.aica.muteAudio = !capture_audio;
	rend_enable_renderer(false);
	seeking_ = true;
	// A burst right after normal playback inherits a stale end_of_frame_=true
	// from the frame that just finished, because RunSilentSeekFrame only
	// clears it after its own emu.run() returns. Without this the burst's
	// first emu.run() sees "frame already done" and key_msg_count_ silently
	// fails to advance.
	end_of_frame_ = false;
}

void GdxsvBackendReplay::RunSilentSeekFrame(bool skip_rendering) {
	if (!emu.running()) return;  // stopped mid-burst
	settings.gdxsv.skipRenderingAddr = skip_rendering ? settings.gdxsv.skipRenderingBaseAddr : 0;
	emu.run();
	end_of_frame_ = false;
}

void GdxsvBackendReplay::EndSilentSeek() {
	settings.aica.muteAudio = false;
	settings.gdxsv.skipRenderingAddr = 0;
	rend_enable_renderer(true);
	seeking_ = false;
}

void GdxsvBackendReplay::BeginSilentSeekWithAudioReset() {
	FlushAudio();
	TermAudio();
	gdxsv_multi_pov_audio_reset();
	gdxsv_suspend_thread_priority();
	BeginSilentSeek();
}

void GdxsvBackendReplay::EndSilentSeekWithAudioReset() {
	EndSilentSeek();
	gdxsv_restore_thread_priority();
	InitAudio();
}

void GdxsvBackendReplay::SendStartMsgs() {
	for (int i = 0; i < log_file_.users_size(); ++i) {
		if (i != pov_) {
			auto start_msg = McsMessage::Create(McsMessage::MsgType::StartMsg, i);
			std::copy(start_msg.body.begin(), start_msg.body.end(), std::back_inserter(recv_buf_));
		}
	}
	gdxsv.maxlag_ = 1;
}

void GdxsvBackendReplay::PrepareRoundStartReplayState() {
	gdxsv.key_display_.Clear();
	SendStartMsgs();
	EventManager::event(Event::GGPOGameEnd);
}

void GdxsvBackendReplay::RebuildKeyDisplay() const {
	gdxsv.key_display_.Clear();
	const int lookback = std::min(key_msg_count_, 256);
	const int start = key_msg_count_ - lookback;
	for (int t = start; t < key_msg_count_; t++) {
		if (t < log_file_.inputs_size()) {
			const u64 inputs = log_file_.inputs(t);
			for (int i = 0; i < log_file_.users_size(); i++) {
				gdxsv.key_display_.AppendInput(i, u16(inputs >> (i * 16)));
			}
		}
	}
}

void GdxsvBackendReplay::BeginLoadingHud() {
	ctrl_loading_ = true;
	ctrl_loading_wait_frames_ = 0;
	live_unanswered_frame_ = -1;
}

// Restore MS-selection roles after loading another round's savestate.
// start_msg_randoms contains the post-draw RNG state; its high byte is the
// random value used by 0x0c04816c (disc 1: 0x0c05ad78) to choose the map selector.
static void gdxsv_patch_map_selector(u16 round_seed, int player_count) {
	const int disk = gdxsv.Disk();
	if (disk != 1 && disk != 2)
		return;
	if (gdxsv_ReadMem8(disk == 1 ? 0x0c2f5c87 : 0x0c3913c7) == 0) // stage_flag 0: side7, no map selection
		return;
	const u32 kSelWork = disk == 1 ? 0x0c3352a4u : 0x0c3d0724u;
	const u32 kSelMask = kSelWork + 0x1c;	// one-hot map-selector mask
	const u32 kSelRoles = kSelWork + 0x10;	// per-player role, 0 = map selector

	const int selector = static_cast<u8>(round_seed >> 8) % player_count;
	const u8 mask = static_cast<u8>(1u << selector);
	gdxsv_WriteMem8(kSelMask, mask);
	for (int p = 0; p < 4; ++p) {
		gdxsv_WriteMem8(kSelRoles + p, (mask & (1u << p)) ? 0 : 1);
	}
	NOTICE_LOG(COMMON, "map selector recomputed: seed=%04x players=%d -> index=%d mask=%02x", round_seed, player_count,
			   selector, mask);
}

// Playback pacing. The match itself runs at 59.94Hz, so replay and Live
// Spectate lock to the same period and correct the residual by trimming it
// rather than by stalling whole frames: a stall is a visible 16.7ms step,
// while a percent of trim is not. See gdxsv_frame_period_trim_us.
namespace {
constexpr int kLiveDefaultBuffer = 30;	  // ~0.5s at 60fps
constexpr int kLiveMinBuffer = 10;		  // below this the buffer is thinner than one arrival clump
constexpr int kLiveMaxBuffer = 3600;	  // 60s

// Corrections smaller than this are chasing arrival noise. Scales with the
// buffer, so a small buffer still gets a proportionate deadband.
constexpr int kPacingMaxDeadbandFrames = 2;
constexpr int kPacingTrimUsPerFrame = 40;

// Integral gain. Proportional control alone settles at a standing offset,
// because its output is zero exactly at zero error; the integrator nulls it.
constexpr double kPacingIntegralGain = 0.25;
constexpr double kPacingIntegralLimit = 600.0;	 // us; conditional integration does the real anti-windup

// Overall trim bounds, wide enough for the feedforward term. The live match
// runs well below nominal because the players carry GGPO's rollback cost while
// a spectator only replays inputs, so the standing correction is large.
constexpr double kPacingTrimFloorUs = -4000.0;
constexpr double kPacingTrimCeilUs = 8000.0;

// Source-rate estimate: window, smoothing, and a sane band.
constexpr double kPacingRateWindowSec = 1.0;
constexpr double kPacingRateAlpha = 0.25;
constexpr double kPacingRateMinHz = 30.0;
constexpr double kPacingRateMaxHz = 65.0;
constexpr double kPacingNominalPeriodUs = 16683.0;	// what get_period returns for 59.94Hz

// Unpaces the loop while catching up. get_trimmed_period floors the period at
// 1000us, so any large negative trim lets the main loop run flat out.
constexpr int kPacingCatchUpTrimUs = -100000;

// How many frames without a new input before we treat production as stalled.
// A frame or two of no arrival is ordinary jitter at 59.94Hz; a scene
// transition is hundreds.
constexpr int kPacingStallFrames = 5;

// How far past the target playback must fall before it is allowed a second
// input frame per rendered frame to claw back.
constexpr int kPacingRecoverMargin = 5;

// Longest a sync may stall the emulation thread, per frame. Not a
// timeout on an operation that has to finish: healthy peers meet in
// microseconds, and this only bounds the case that cannot succeed at all - a
// peer stalled on data, or gone. It spends the 16.7ms frame budget, so keep it
// small. Giving up early costs a frame of sync and nobody sees it; waiting too
// long drops the frame rate and everybody hears it.
constexpr int kSyncMaxWaitPerFrameMs = 2;

// Sync position = key_msg_count_ * kSyncSubFrames + frames run since that input.
//
// key_msg_count_ is comparable across instances but freezes outside battle,
// leaving nothing to sync on through the scenes where drift is most
// visible. The sub-frame term keeps the position advancing there while staying
// a function of game state rather than execution history.
// Lengthen the frame period when this instance is ahead of the group, instead
// of only spinning inside the frame.
//
// Spinning cannot slow a paced loop that has headroom: replay runs at a fixed
// 59.94Hz, so a frame that finishes early sleeps out the rest of its 16.7ms,
// and a wait inside the frame just eats idle time the instance was going to
// spend sleeping anyway. Measured, that left a 12 frame offset closing at
// 0.04 frames a second. Stretching the period is a real slowdown.
//
// Per frame of lead beyond kSyncHoldLeadFrames. A lead of a frame or so is
// measurement noise (positions are published at different moments); trimming
// on it slowed the whole group to 58.4 fps.
constexpr int kSyncTrimUsPerFrame = 600;
constexpr int kSyncTrimMaxUs = 6000;

// One input push can add 128 frames. Keep an already-red pill red until
// skip-render catch-up is needed; automatic entry uses the tighter margin.
constexpr int kLiveAtEdgeEnterMargin = 60;
constexpr int kLiveCatchUpFastSeekMargin = 270;
// An exact full final packet, or a round transition, may have no short tail.
// Silence is a bounded startup fallback, not proof of the stream's live edge.
constexpr auto kLiveInitialQuietWait = std::chrono::seconds(1);

constexpr int kSyncSubFrames = 1024;  // ~17s of stall before it could overflow

// The game takes an input every frame or so, and at most about 430 frames
// apart in normal play (measured over real 5-round battles, MS selection
// included). Four times that is no longer a pause in the battle.
constexpr int kMaxFramesWithoutInput = 1800;

// 4-player replay: input movement above this (or backwards) is a seek.
// Leave room above 3x playback and below a one-second seek, whose 60
// emulated frames can consume fewer inputs.
constexpr int kMultiPovSeekSlack = 30;

// 4-player replay: how far past the host's position a guest may run before it
// waits for the host, in position units.
constexpr int64_t kMultiPovHostLeadSlack = 2 * 1024;

// Group sync: past this lead over the slowest peer, the leader blocks up to
// kSyncCatchUpWaitMs per frame until the others catch up. Long, so that a
// leader stands still, e.g. at a round change where each screen skips the MS
// selection at its own pace. Withholding input instead was tried: the game
// takes several frames to recover from a missing input, a visible hitch.
constexpr int kSyncHoldLeadFrames = 2;
constexpr int kSyncCatchUpWaitMs = 500;
// A paused step passes through a cached host snapshot and a prefetched input.
// Allow those two extra frames before holding for a stalled guest.
constexpr int32_t kPausedStepExtraSlack = 2 * kSyncSubFrames;

}  // namespace


void GdxsvBackendReplay::UpdateFramePacing() {
	// A held StartMsg waits for the peers in wall time while the game counts its own wait in frames: at the catch-up
	// rate (the limiter's 1 ms floor, no longer held to the display rate by a Present that waits for vsync) the game
	// gives up and disconnects before the round start comes. Hold at the nominal rate.
	if (!live_mode_ || !live_following_ || takeover_ || ctrl_pause_ || pause_menu_opend_ || live_start_msg_pending_) {
		gdxsv_frame_period_trim_us = 0;
		pacing_integral_ = 0.0;
		pacing_rate_time_ = {};
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	const int recv = log_file_.inputs_size();
	if (pacing_rate_time_ == std::chrono::steady_clock::time_point{}) {
		pacing_rate_time_ = now;
		pacing_rate_recv_ = recv;
	}

	// Still closing a gap: run flat out rather than at playback speed. Hold the
	// integrator and restart the rate window so neither carries catch-up into
	// steady state.
	if (0 < ctrl_play_speed_ || live_catching_up_) {
		gdxsv_frame_period_trim_us = kPacingCatchUpTrimUs;
		pacing_integral_ = 0.0;

		// Reset the estimate too. A catch-up burst is not the match's speed,
		// and leaving it pinned at the clamp poisons the feedforward for the
		// first seconds of steady state.
		pacing_rate_hz_ = 59.94;
		pacing_rate_time_ = now;
		pacing_rate_recv_ = recv;
		return;
	}

	// Track whether inputs are still flowing. Outside battle the game exchanges
	// no inputs, so the gap collapses to zero while we are just as far behind in
	// wall clock. Braking against that phantom deficit leaves the brake on when
	// battle resumes.
	if (recv != pacing_last_recv_) {
		pacing_last_recv_ = recv;
		pacing_stall_frames_ = 0;
	} else if (pacing_stall_frames_ < kPacingStallFrames) {
		++pacing_stall_frames_;
	}
	const int64_t live_gap = static_cast<int64_t>(recv) - key_msg_count_;
	const bool stalled = kPacingStallFrames <= pacing_stall_frames_;


	// Outside battle, run at nominal speed. The trim corrects the input buffer,
	// which only means anything while the battle consumes inputs. MS selection,
	// briefing and the result screen are timed scenes, and the trim bounds are
	// wide enough (40-79Hz) that warping them is obvious.
	if (!IsInGame()) {
		gdxsv_frame_period_trim_us = 0;
		pacing_rate_time_ = now;
		pacing_rate_recv_ = recv;
		return;
	}

	if (stalled) {
		// Nothing is flowing, so run the scene at nominal speed. A leftover
		// trim corrects an input-buffer error that no longer exists, and each
		// instance carries a different one - so they walk the same scene at
		// different speeds.
		gdxsv_frame_period_trim_us = 0;

		// Restart the rate window too, so the silence is not averaged in as if
		// the match itself had slowed down.
		pacing_rate_time_ = now;
		pacing_rate_recv_ = recv;
		return;
	}

	// Positive error means we are further behind the edge than we want to be,
	// so we need to run fast, which is a shorter period, which is a negative
	// trim. Getting that sign backwards makes the loop diverge.
	const int64_t gap = live_gap;
	const int64_t error = gap - live_buffer_frames_;

	// Feedforward: play at the speed the match is actually being played at, not
	// at nominal. Anchored on nominal, a constant surplus remains that no clamp
	// centred there can cancel.
	const double win = std::chrono::duration<double>(now - pacing_rate_time_).count();
	if (kPacingRateWindowSec <= win) {
		const double observed = (recv - pacing_rate_recv_) / win;
		if (1.0 < observed) {
			pacing_rate_hz_ = std::clamp((1.0 - kPacingRateAlpha) * pacing_rate_hz_ + kPacingRateAlpha * observed,
										 kPacingRateMinHz, kPacingRateMaxHz);
		}
		pacing_rate_time_ = now;
		pacing_rate_recv_ = recv;
	}
	const double feedforward = 1.0e6 / pacing_rate_hz_ - kPacingNominalPeriodUs;

	const int64_t deadband = std::clamp<int64_t>(live_buffer_frames_ / 4, 1, kPacingMaxDeadbandFrames);
	double p = 0.0;
	if (deadband < std::abs(error)) {
		p = static_cast<double>(-error * kPacingTrimUsPerFrame);
	}

	// Conditional integration. A clamp alone is not anti-windup - it saturates
	// and stays there. Integrate only while the output is inside its bounds, or
	// while the new term would move it back toward the middle.
	const double unsaturated = feedforward + p + pacing_integral_;
	const double step = -error * kPacingIntegralGain;
	const bool at_ceiling = kPacingTrimCeilUs <= unsaturated && 0.0 < step;
	const bool at_floor = unsaturated <= kPacingTrimFloorUs && step < 0.0;
	if (deadband < std::abs(error) && !at_ceiling && !at_floor) {
		pacing_integral_ = std::clamp(pacing_integral_ + step, -kPacingIntegralLimit, kPacingIntegralLimit);
	}

	gdxsv_frame_period_trim_us =
		static_cast<int>(std::clamp(feedforward + p + pacing_integral_, kPacingTrimFloorUs, kPacingTrimCeilUs));
}

void GdxsvBackendReplay::OnNextFrame() {
	++next_frames_;
	if (MultiPov())
		gdxsv_multi_pov_audio_frame(key_msg_count_, start_msg_count_, multi_pov_seek_generation_,
									ctrl_pause_ || pause_menu_opend_ ? 0 : ctrl_play_speed_,
									settings.input.fastForwardMode || settings.aica.muteAudio, pause_menu_opend_, ctrl_pause_);
	// Must run here, on the emulation thread, before the early-returns below.
	//
	// Thread: DeliverKeyMsgBatch reads log_file_ on the emulation thread while
	// this appends to it. Appending to a repeated field can reallocate, so
	// draining from mainui_loop is a real race under ThreadedRendering.
	//
	// Position: a seek burst runs nested emu.run() calls and never returns to
	// mainui_loop. Draining here lets each one pick up newly arrived frames,
	// so a catch-up seek can chase an edge that is still moving.
	CheckLiveUpdate();
	if (live_start_msg_pending_ && (!live_mode_ || start_msg_count_ < log_file_.start_msg_indexes_size())) {
		live_start_msg_pending_ = false;
		ProcessMcsMessage(McsMessage::Create(McsMessage::MsgType::StartMsg, pov_));
	}
	FollowMultiPovHost();
	// gdxsv:replay_takeover_frame: what the pause menu's Take Over does, once
	// playback (not a seek, not a queued jump) has reached that input.
	if (0 < takeover_frame_ && takeover_frame_ <= key_msg_count_ && state_ == State::McsInBattle && IsInGame() &&
		!seeking_ && !pause_menu_opend_ && ctrl_commands_.empty()) {
		takeover_frame_ = 0;
		ui_commands_.emplace_back(ReplayCtrlCommand::TogglePauseMenu);
		ui_commands_.emplace_back(ReplayCtrlCommand::TakeOver);
	}
	ProcessUiCommands();
	if (state_ != State::End) {
		UpdateReplayFlow();
		OnNextFrameInternal();
	}
	// A battle that ended while the game waited for a player, e.g. one who
	// dropped out in MS selection, leaves the game waiting for good: it never
	// asks for the inputs left in the log, so the end of the log is never
	// reached. Not while live: there the next input may just not be here yet.
	if (state_ == State::McsInBattle && 0 < start_msg_count_ && !live_mode_ && !takeover_ && !ctrl_pause_ &&
		!pause_menu_opend_) {
		if (key_msg_count_ != frames_without_input_key_) {
			frames_without_input_key_ = key_msg_count_;
			frames_without_input_ = 0;
		} else if (kMaxFramesWithoutInput <= ++frames_without_input_) {
			NOTICE_LOG(COMMON, "No input taken for %d frames at %d/%d: ending the replay", frames_without_input_,
					   key_msg_count_, log_file_.inputs_size());
			Stop();
		}
	}
	if (live_counter_reconstruction_ && !takeover_ && state_ == State::McsInBattle && gdxsv.Disk() != 0)
		gdxsv_round_counters::Restore(log_file_, -1, gdxsv.Disk());
	PublishUiState();
	// After the frame, so a seek that ran within it is published as landed.
	PublishMultiPovPlayback();
}

// Host: publishes the playback state. A seek is detected from the position
// moving in a way playing on cannot explain, which covers every command that
// causes one; a jump that PublishMultiPovJump published is not published again
// unless it landed elsewhere.
void GdxsvBackendReplay::PublishMultiPovPlayback() {
	if (!multi_pov_host_) return;
	if (seeking_) return;

	const int64_t moved = static_cast<int64_t>(key_msg_count_) - multi_pov_published_frame_;
	if (multi_pov_system_move_) {
		// The replay is moving the position itself (round change, briefing
		// skip) and every screen does the same on its own. The move lasts as
		// long as the system commands at the front of the queue do.
		ReplayCtrlCommand next;
		const bool queued = ctrl_commands_.try_get_front(next);
		if (!queued || (next.cmd != ReplayCtrlCommand::SaveFirstFrame && next.cmd != ReplayCtrlCommand::SendStartMsg &&
						next.cmd != ReplayCtrlCommand::SeekToBriefing))
			multi_pov_system_move_ = false;
	} else if (0 <= multi_pov_published_frame_ && (moved < 0 || kMultiPovSeekSlack < moved)) {
		++multi_pov_seek_generation_;
		multi_pov_seek_round_ = 0;
		NOTICE_LOG(COMMON, "multi-pov: seek %d -> %d, generation %u", multi_pov_published_frame_, key_msg_count_,
				   multi_pov_seek_generation_);
	}
	multi_pov_published_frame_ = key_msg_count_;
	PublishMultiPovState(key_msg_count_, static_cast<int64_t>(key_msg_count_) * kSyncSubFrames + sync_subframe_);
}

// Host: a jump is published before it runs, so the guests make theirs at the
// same time instead of after the host lands. The published position is the
// target, where a guest that lands first waits for the host. `round`: a
// SetRound, which a guest replays as SetRound, since a seek cannot cross a round
// boundary; 0 for a jump within the round to `target`.
void GdxsvBackendReplay::PublishMultiPovJump(int target, int round) {
	if (!multi_pov_host_) return;
	if (round == 0) {
		// What PublishMultiPovPlayback would not publish as a seek after landing.
		const int64_t moved = static_cast<int64_t>(target) - multi_pov_published_frame_;
		if (multi_pov_system_move_ || multi_pov_published_frame_ < 0 || (0 <= moved && moved <= kMultiPovSeekSlack)) return;
		NOTICE_LOG(COMMON, "multi-pov: seek %d -> %d, generation %u", multi_pov_published_frame_, target, multi_pov_seek_generation_ + 1);
	} else {
		NOTICE_LOG(COMMON, "multi-pov: round jump %d -> round %d, generation %u", multi_pov_published_frame_, round,
				   multi_pov_seek_generation_ + 1);
	}
	++multi_pov_seek_generation_;
	multi_pov_seek_round_ = round;
	multi_pov_published_frame_ = target;
	PublishMultiPovState(target, static_cast<int64_t>(target) * kSyncSubFrames);
}

void GdxsvBackendReplay::PublishMultiPovState(int frame, int64_t position) {
	GdxsvMultiPovPlayback st;
	st.position = position;
	st.speed = ctrl_play_speed_;
	st.paused = ctrl_pause_;
	st.menu_open = pause_menu_opend_;
	st.seek_generation = multi_pov_seek_generation_;
	st.seek_target = frame;
	st.seek_round = multi_pov_seek_round_;
	st.show_ally_hp = config::GdxReplayShowAllyHP;
	st.key_display = config::GdxReplayKeyDisplay;
	st.skip_ms_selection = config::GdxReplaySkipMsSelection;
	st.volume = config::AudioVolume;
	// Only while live: after the close the rest plays as a replay, and the
	// viewer's seeks no longer clear live_following_.
	st.live_following = live_mode_ && live_following_;
	gdxsv_multi_pov_publish_playback(st);
}

// Guest: waits while more than kMultiPovHostLeadSlack ahead of the host. The
// group sync drops a peer whose heartbeat is a second old, and a host whose
// window is being dragged looks like that; here the guests wait for the host
// as long as it is alive.
void GdxsvBackendReplay::WaitForMultiPovHost() {
	if (!multi_pov_guest_ || seeking_ || takeover_) return;
	// A jump back to the host is queued: it runs after this, so holding here
	// would wait for the host to reach a position the guest is leaving.
	if (ui_commands_.contains(ReplayCtrlCommand::JumpToKeyMsg) || ctrl_commands_.contains(ReplayCtrlCommand::JumpToKeyMsg) ||
		ui_commands_.contains(ReplayCtrlCommand::SetRound) || ctrl_commands_.contains(ReplayCtrlCommand::SetRound))
		return;
	const int64_t pos = static_cast<int64_t>(key_msg_count_) * kSyncSubFrames + sync_subframe_;
	for (int i = 0;; ++i) {
		GdxsvMultiPovPlayback st;
		if (!gdxsv_multi_pov_read_playback(st)) return;
		if (pos <= st.position + kMultiPovHostLeadSlack) return;
		if (st.seek_generation != multi_pov_seek_generation_) return;  // a jump is coming
		if (i % 64 == 0 && gdxsv_multi_pov_host_gone()) return;
		if (!emu.running()) return;  // being stopped
		// Heartbeat, so the other guests do not drop this one.
		if (i % 64 == 0) spectate_sync_.Publish(static_cast<int32_t>(pos), false);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

// Guest: applies what the host published, as the commands the user's input
// would have queued on this screen.
void GdxsvBackendReplay::FollowMultiPovHost() {
	multi_pov_step_target_ = -1;
	if (!multi_pov_guest_) return;
	if (state_ == State::None || state_ == State::End) return;

	GdxsvMultiPovPlayback st;
	if (!gdxsv_multi_pov_read_playback(st)) return;

	// Replay options and volume are the host's.
	if (config::GdxReplayShowAllyHP != st.show_ally_hp) config::GdxReplayShowAllyHP.set(st.show_ally_hp);
	if (config::GdxReplayKeyDisplay != st.key_display) config::GdxReplayKeyDisplay.set(st.key_display);
	if (config::GdxReplaySkipMsSelection != st.skip_ms_selection) config::GdxReplaySkipMsSelection.set(st.skip_ms_selection);
	if (config::AudioVolume != st.volume) {
		config::AudioVolume.set(st.volume);
		config::AudioVolume.calcDbPower();
	}

	// The host's pause menu holds playback (OnSockRead delivers nothing while
	// it is up). Set directly: the menu itself stays on the host's screen.
	pause_menu_opend_ = st.menu_open;

	// Live and following: every screen chases the live edge on its own, with
	// its own catch-up seeks, so the host's position moves are not seeks to
	// copy. Once the host leaves the edge, the guests follow it as in a replay.
	if (live_session_ && st.live_following) {
		multi_pov_seek_generation_ = st.seek_generation;
		if (!live_following_ && !ui_commands_.contains(ReplayCtrlCommand::FollowLive))
			ui_commands_.emplace_back(ReplayCtrlCommand::FollowLive);
		return;
	}

	// Seeks first: a pause or speed change queued behind a jump that has not
	// landed yet would otherwise be applied at the position being left.
	if (st.seek_generation != multi_pov_seek_generation_) {
		multi_pov_seek_generation_ = st.seek_generation;
		if (0 < st.seek_round)
			ui_commands_.emplace_back(ReplayCtrlCommand::SetRound, st.seek_round);
		// Paused, the game reads one more input after a jump lands (see
		// StepFrameBackward), so aim one short of the host's frame.
		else if (st.paused && ctrl_pause_)
			ui_commands_.emplace_back(ReplayCtrlCommand::JumpToKeyMsg, static_cast<int>(st.seek_target) - 1);
		else
			ui_commands_.emplace_back(ReplayCtrlCommand::JumpToKeyMsg, static_cast<int>(st.seek_target));
		return;
	}

	// One command, then wait for it: these toggle, so queueing a second before
	// the first is applied would undo it. ProcessUiCommands drops a pause
	// outside battle exactly as it does on the host, so the two stay in step.
	if (st.paused != ctrl_pause_ && !ui_commands_.contains(ReplayCtrlCommand::TogglePause) &&
		!ctrl_commands_.contains(ReplayCtrlCommand::TogglePause))
		ui_commands_.emplace_back(ReplayCtrlCommand::TogglePause);

	if (st.speed != ctrl_play_speed_ && !ui_commands_.contains(ReplayCtrlCommand::SetSpeed) &&
		!ctrl_commands_.contains(ReplayCtrlCommand::SetSpeed))
		ui_commands_.emplace_back(ReplayCtrlCommand::SetSpeed, st.speed);

	// Paused on both: walk to the host's frame. A step forward moves the host
	// by one, inside kMultiPovSeekSlack, so it is never published as a seek.
	// This also lines up a guest that paused a frame or two off the host.
	// Cache one target per run for OnSockRead. Following steps must use the
	// same path with audio routing disabled and in headless replay rigs.
	const auto pending = [this](ReplayCtrlCommand::Command c) {
		return ui_commands_.contains(c) || ctrl_commands_.contains(c);
	};
	if (st.paused && ctrl_pause_ && !st.menu_open && !ctrl_step_frame_ && !seeking_ && !takeover_ &&
		!pending(ReplayCtrlCommand::TogglePause) && !pending(ReplayCtrlCommand::StepFrame) &&
		!pending(ReplayCtrlCommand::JumpToKeyMsg) && !pending(ReplayCtrlCommand::SetRound)) {
		multi_pov_step_target_ = st.seek_target;
		// A jump bumps the prefetched input counter a frame after it runs.
		// Wait for the pending reply before deciding that a guest overshot.
		if (st.seek_target < key_msg_count_ && !recv_buf_.empty()) {
			multi_pov_step_target_ = -1;
			ui_commands_.emplace_back(ReplayCtrlCommand::JumpToKeyMsg, static_cast<int>(st.seek_target) - 1);
		}
	}
}

void GdxsvBackendReplay::OnNextFrameInternal() {
	if (state_ == State::End) return;

	// 4-player replay: the start barrier, armed at the first StartMsg and
	// taken here, at a frame boundary outside a seek.
	if (multi_pov_start_barrier_pending_ && !seeking_) {
		multi_pov_start_barrier_pending_ = false;
		gdxsv_multi_pov_wait_at_start_barrier();
		settings.input.fastForwardMode = false;
	}

	// One sync point for every scene, here rather than in the delivery path
	// because outside battle no input is delivered - which is exactly where the
	// group used to drift apart.
	//
	// Offline replay syncs too. It is the only repeatable harness: the same
	// recorded file, the same deterministic simulation, no join-time skew and
	// no network variance - so a measured change is caused by the change,
	// which live battles cannot tell us.
	if (spectate_sync_.Active()) {
		// Advances while key_msg_count_ is frozen, so there is still something
		// to sync on outside battle.
		if (sync_subframe_ < kSyncSubFrames - 1) ++sync_subframe_;

		const int64_t pos = static_cast<int64_t>(key_msg_count_) * kSyncSubFrames + sync_subframe_;

		// Travelling through this position rather than playing it.
		const bool catching_up = takeover_ || seeking_ || (live_mode_ && live_catching_up_);

		// Heartbeat unconditionally, sync only when eligible. Publishing
		// only from inside WaitForPeers lets a catching-up instance go stale
		// and lose its slot.
		spectate_sync_.Publish(static_cast<int32_t>(pos), catching_up);

		// Runs in every scene. This never speeds anything up - it only holds
		// back an instance that is ahead, which while production is stalled is
		// indistinguishable from waiting for data.
		if (!catching_up) {
			// Offline replay: past the allowed lead, wait for the others in
			// earnest. See kSyncCatchUpWaitMs. So do the four screens of a
			// live battle: they play one relayed feed, so the leader has the
			// same data as the slowest and waiting cannot starve it.
			int wait_ms = sync_max_wait_ms_;
			if (!live_mode_ || MultiPov()) {
				const int lead_frames = spectate_sync_.LeadOverSlowest(static_cast<int32_t>(pos)) / kSyncSubFrames;
				if (kSyncHoldLeadFrames < lead_frames) wait_ms = std::max(wait_ms, kSyncCatchUpWaitMs);
				static int lead_log_counter = 0;
				if (live_mode_ && ++lead_log_counter % 600 == 0)
					NOTICE_LOG(COMMON, "spectate sync: live frame %d, lead %d frames", key_msg_count_, lead_frames);
			}
			// Paused input follows an older host snapshot. The barrier must
			// tolerate that delay throughout its wait, including the wakeup
			// condition, while still holding for larger viewpoint stalls.
			const int32_t extra_slack = MultiPov() && ctrl_pause_ ? kPausedStepExtraSlack : 0;
			spectate_sync_.WaitForPeers(static_cast<int32_t>(pos), wait_ms, extra_slack);
		}
	}
	WaitForMultiPovHost();

	UpdateFramePacing();

	// After UpdateFramePacing, not before: its offline branch clears the trim
	// every frame, so setting it earlier had no effect at all.
	//
	// Offline replay only. In live mode the pacing controller owns the trim -
	// the buffer target has to win over group alignment, or playback starves.
	if (spectate_sync_.Active() && !live_mode_ && !takeover_ && !seeking_ && !(MultiPov() && ctrl_pause_)) {
		const int64_t pos = static_cast<int64_t>(key_msg_count_) * kSyncSubFrames + sync_subframe_;
		const int lead_frames = spectate_sync_.LeadOverSlowest(static_cast<int32_t>(pos)) / kSyncSubFrames;
		const int excess = lead_frames - kSyncHoldLeadFrames;
		gdxsv_frame_period_trim_us = excess <= 0 ? 0 : std::min(excess * kSyncTrimUsPerFrame, kSyncTrimMaxUs);

		// A readout every ten seconds or so.
		static int sync_log_counter = 0;
		if (++sync_log_counter % 600 == 0)
			NOTICE_LOG(COMMON, "spectate sync: frame %d, lead %d frames", key_msg_count_, lead_frames);
	}

	if (!end_of_frame_) return;
	if (seeking_) return;

	constexpr int save_interval = ReplaySeekFrames;
	// emu.stop() from the UI thread (menu, window close) ends a seek burst.
	if (emu.running()) emu_started_ = true;
	auto emu_stopped = [&]() -> bool { return emu_started_ && !emu.running(); };
	auto need_cancel = [&]() -> bool {
		return ctrl_commands_.contains(ReplayCtrlCommand::SaveFirstFrame) || state_ == State::End || emu_stopped();
	};
	auto regular_save_state = [&]() {
		if ((IsInGame() || IsInBriefing()) && gdxsv_save_state.LastSavedFrame() + save_interval <= key_msg_count_ && recv_buf_.empty() && !takeover_) {
			gdxsv_save_state.SaveState(key_msg_count_);
		}
	};
	auto can_run_silent_replay_frame = [&]() -> bool {
		// Leave the final replay input for the normal frame path. Ending replay
		// from a nested silent emu.run() can stall teardown, especially when the
		// requested seek overshoots EOF while render skipping is still enabled.
		return takeover_ || state_ != State::McsInBattle || key_msg_count_ + 1 < log_file_.inputs_size();
	};

	// Audio fade-in after save state load (e.g. StepFrameBackward)
	// Quadratic curve: stays near 0 initially, ramps up quickly at the end
	if (audio_fade_frames_ > 0) {
		audio_fade_frames_--;
		const float t = 1.0f - (float)audio_fade_frames_ / 20.0f; // 0.0 -> 1.0
		settings.aica.audioFade = t * t;
	}

	// Unpause if we left the game phase (e.g. stepped into briefing)
	if (ctrl_pause_ && !IsInGame()) {
		ctrl_pause_ = false;
	}

	// Never in Live Spectate: it is an analysis overlay, and it shows the
	// players' inputs while they are still playing. Nor in the god's eye view, which
	// shows no POV player.
	gdxsv.key_display_.enabled(config::GdxReplayKeyDisplay && IsInGame() && !live_mode_ && !gdxsv_camera_gods_eye());
	regular_save_state();

	// Hysteresis stabilizes the indicator without changing live-following intent
	// or pacing. A negative gap means a round jump is still ahead of the download,
	// not that playback is at live. Manual pause/seek clears live_following_.
	const int64_t gap_now = static_cast<int64_t>(log_file_.inputs_size()) - key_msg_count_;
	live_at_edge_ = live_mode_ && live_following_ && !live_initial_catchup_ && 0 <= gap_now &&
		(live_at_edge_ ? gap_now < live_buffer_frames_ + kLiveCatchUpFastSeekMargin
					   : gap_now <= live_buffer_frames_ + kLiveAtEdgeEnterMargin);

	// Catch-up runs coarsest first: a round jump crosses whole rounds, one
	// skip-render seek closes the gap within the round, and 300% playback takes
	// the residual. All three stop a buffer behind the live edge, not at it,
	// because frames arrive in clumps.
	const int kLiveTargetBufferFrames = live_buffer_frames_;

	// 300% recovery only runs in battle. The result, briefing and MS-selection
	// screens have animation and music, so speeding through them is just as
	// visible as speeding through a fight. A skip-render seek is different: it
	// is a jump, not fast playback, so it may run in any scene.
	const int kLiveCatchUpThreshold = live_buffer_frames_ + 240;
	const int kLiveCatchUpFastSeekThreshold = live_buffer_frames_ + kLiveCatchUpFastSeekMargin;

	// start_msg_count_ > 0, not IsInGame(): during the pre-round-1 boot
	// inputs_size() is already full while key_msg_count_ has not started
	// moving, so the gap reads enormous.
	if (live_mode_ && 0 < start_msg_count_ && !live_round_jump_pending_ && !ctrl_pause_ && !pause_menu_opend_ &&
		!need_cancel() && !takeover_) {
		const int64_t gap = static_cast<int64_t>(log_file_.inputs_size()) - key_msg_count_;

		// After a round jump, wait for the download to reach that cursor before
		// starting the one-time catch-up. It must not finish at a temporary
		// local edge while the rest of the initial backlog is still arriving.
		// Later catch-ups keep their ordinary gap-based behavior.
		// Never catching up while not following, so the intake cap and the sync
		// barrier do not treat a deliberate rewind as a catch-up burst.
		live_catching_up_ = live_following_ &&
			((live_initial_catchup_ && 0 <= gap) || kLiveCatchUpFastSeekThreshold <= gap);
		if (live_catching_up_) {
			// One seek closes it. The seek re-reads the live edge every
			// iteration, and CheckLiveUpdate keeps delivering inside the
			// nested emu.run, so it chases an edge that is still moving.
			// Seeking runs about 10x realtime, so it converges in one pass.
			if (!ctrl_commands_.contains(ReplayCtrlCommand::SeekForward)) {
				// BeginLoadingHud() resets the counter that lets a queued
				// SeekForward run, so re-queueing every frame would stall it.
				BeginLoadingHud();
				// Bound generously. The seek folds in new frames as it runs, so
				// it covers more than the gap measured now. It stops on the gap
				// itself; this is only a safety cap.
				const int64_t bound = live_initial_catchup_ ? 1 << 20 : std::min<int64_t>(gap * 3 + 1200, 1 << 20);
				if (live_initial_catchup_)
					NOTICE_LOG(COMMON, "Initial live catch-up queued: frame=%d downloaded=%d", key_msg_count_, log_file_.inputs_size());
				ctrl_commands_.emplace_back(ReplayCtrlCommand::SeekForward, static_cast<int>(bound),
					/*live=*/live_initial_catchup_ ? 2 : 1);
			}
		} else if (live_following_ && IsInGame() && kLiveCatchUpThreshold <= gap && ctrl_play_speed_ == 0) {
			// Use 300% recovery below the fast-seek threshold.
			ctrl_play_speed_ = 2;
		}
	}

	if (0 < ctrl_play_speed_ && !ctrl_pause_ && !pause_menu_opend_ && !need_cancel() && !takeover_) {
		// The host chooses which frames are audible. Guests capture the short
		// speed burst too, since their displayed frame can be a different input.
		multi_pov_speed_burst_ = true;
		BeginSilentSeek(multi_pov_guest_ && gdxsv_multi_pov_audio_enabled());
		int skipped_frame = 0;
		for (; skipped_frame < ctrl_play_speed_ && can_run_silent_replay_frame(); skipped_frame++) {
			RunSilentSeekFrame(config::GdxSkipRenderingHack);
			regular_save_state();
			if (need_cancel()) break;
		}
		EndSilentSeek();
		multi_pov_speed_burst_ = false;
		// The speed burst is finished. Keep this screen eligible for peer
		// synchronization while it waits for the next displayed frame.
		if (MultiPov() && gdxsv_multi_pov_audio_enabled())
			spectate_sync_.Publish(static_cast<int32_t>(static_cast<int64_t>(key_msg_count_) * kSyncSubFrames + sync_subframe_), false);

		// Stop at the target buffer, not at the live edge, and not merely
		// because this burst ran out of data. With kLiveCatchUpThreshold this
		// is the hysteresis band that stops the speed flapping.
		if (live_mode_ && live_following_ && !need_cancel()) {
			const int64_t gap_after = static_cast<int64_t>(log_file_.inputs_size()) - key_msg_count_;
			if (gap_after <= kLiveTargetBufferFrames + 10) {
				ctrl_play_speed_ = 0;
			}
		}
	}

	ReplayCtrlCommand ctrl{};
	while (ctrl_commands_.try_get_front(ctrl)) {
		// A user action can arrive while an automatic catch-up is queued.
		if (ctrl.cmd == ReplayCtrlCommand::SeekForward && ctrl.arg2 != 0 && !live_following_) {
			ctrl_commands_.pop_front();
			continue;
		}
		const bool wait_for_loading_hud = ctrl.cmd == ReplayCtrlCommand::JumpToKeyMsg || ctrl.cmd == ReplayCtrlCommand::SetRound ||
										  ctrl.cmd == ReplayCtrlCommand::NextRound || ctrl.cmd == ReplayCtrlCommand::SeekToBriefing ||
										  (ctrl.cmd == ReplayCtrlCommand::SeekForward && ctrl.arg1 > 0);
		if (ctrl_loading_ && wait_for_loading_hud && ctrl_loading_wait_frames_++ < 2) {
			return;
		}

		if (ctrl.cmd == ReplayCtrlCommand::TogglePauseMenu) {
			if (takeover_countdown_ == 0) {
				pause_menu_opend_ = !pause_menu_opend_;
				menu_step_frame_ = false;
				if (pause_menu_opend_) {
					if (!recv_buf_.empty()) {
						// Below 100% speed the pending batch is held for a few
						// frames; the one frame run here must deliver it.
						recv_delay_ = 0;
						BeginSilentSeek();
						RunSilentSeekFrame(false);
						EndSilentSeek();
					}
					if (emu_stopped()) return;
					verify(recv_buf_.empty());
					gdxsv_save_state.SaveState(key_msg_count_);
					NOTICE_LOG(COMMON, "Save Menu Opened frame %d", key_msg_count_);
				}
				SDL_ShowCursor(SDL_ENABLE);
			}

			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::SaveFirstFrame) {
			verify(recv_buf_.empty());
			NOTICE_LOG(COMMON, "SaveFirstFrame saved (FirstSavedFrame before clear=%d)", gdxsv_save_state.FirstSavedFrame());
			gdxsv_save_state.Clear();
			gdxsv_save_state.SaveState(key_msg_count_);
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::SendStartMsg) {
			SendStartMsgs();
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::TogglePause) {
			if (state_ == State::McsInBattle && IsInGame()) {
				ctrl_pause_ = !ctrl_pause_;
			}
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::StepFrame) {
			if (ctrl_pause_) {
				int roundStart, roundEnd, totalRounds;
				GetRoundReplayBounds(roundStart, roundEnd, totalRounds);
				if (key_msg_count_ >= roundEnd) {
					// Don't step past the end of the current round
					ctrl_commands_.pop_front();
					continue;
				}
				ctrl_step_frame_ = true;
			}
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::StepFrameBackward) {
			// When paused, the game has already pre-read the input for the next frame:
			//   key_msg_count_ = N (frame N's input processed), displayed frame = N-1
			// To display frame N-2, we fast-forward to key_msg_count_ = N-2,
			// then let the game naturally re-read frame N-1's input and pause again.
			if (ctrl_pause_ && key_msg_count_ > 1) {
				const int goal = key_msg_count_ - 2;
				int load_frame = goal;
				bool loaded = gdxsv_save_state.LoadStateMostRecent(load_frame);
				if (!loaded) {
					int first = gdxsv_save_state.FirstSavedFrame();
					if (first >= 0 && first <= goal) {
						loaded = gdxsv_save_state.LoadState(first);
						if (loaded) load_frame = first;
					}
				}
				if (loaded) {
					settings.aica.muteAudio = true;
					key_msg_count_ = load_frame;
					recv_buf_.clear();
					recv_delay_ = 0;
					int frames_run = 0;
					BeginSilentSeek();
					while (key_msg_count_ < goal) {
						RunSilentSeekFrame(config::GdxSkipRenderingHack);
						regular_save_state();
						frames_run++;
						if (need_cancel() || frames_run > 1000) break;
					}
					EndSilentSeek();
					RebuildKeyDisplay();
					settings.aica.muteAudio = false;
					settings.aica.audioFade = 0.0f;
					audio_fade_frames_ = 20;
					NOTICE_LOG(COMMON, "StepFrameBackward: %d -> %d (loaded:%d ran:%d frames)", goal + 1, key_msg_count_, load_frame, frames_run);
				} else {
					NOTICE_LOG(COMMON, "StepFrameBackward: no save state for goal=%d", goal);
				}
			}
			ctrl_commands_.pop_front();
		}
		
		if (ctrl.cmd == ReplayCtrlCommand::JumpToKeyMsg) {
			if (log_file_.inputs_size() <= 0) {
				target_frame_ = 0;
				++timeline_revision_;
				ctrl_loading_ = false;
				ctrl_commands_.pop_front();
				continue;
			}
			const int target_key_msg_count = std::clamp(ctrl.arg1, 0, log_file_.inputs_size());
			PublishMultiPovJump(target_key_msg_count, 0);
			const int previous_key_msg_count = key_msg_count_;
			const auto jump_start = high_resolution_clock::now();
			int loaded_frame = -1;
			int roundStart, roundEnd, totalRounds;
			GetRoundReplayBounds(roundStart, roundEnd, totalRounds);

			const int load_frame = gdxsv_save_state.FindSavedFrameAtOrBefore(target_key_msg_count);
			if (load_frame >= 0 && load_frame != key_msg_count_ &&
				((key_msg_count_ < target_key_msg_count && key_msg_count_ < load_frame) ||
				 (target_key_msg_count < key_msg_count_ && load_frame <= target_key_msg_count))) {
				if (gdxsv_save_state.LoadState(load_frame)) {
					key_msg_count_ = load_frame;
					loaded_frame = load_frame;
					recv_buf_.clear();
					recv_delay_ = 0;
				} else {
					WARN_LOG(COMMON, "Failed loading replay save state frame=%d target=%d", load_frame, target_key_msg_count);
				}
			}

			if (loaded_frame == roundStart) {
				PrepareRoundStartReplayState();
			}

			BeginSilentSeekWithAudioReset();
			int frames_run = 0;
			while (key_msg_count_ < target_key_msg_count && can_run_silent_replay_frame()) {
				RunSilentSeekFrame(config::GdxSkipRenderingHack);
				regular_save_state();
				frames_run++;
				if (need_cancel()) break;
			}
			EndSilentSeekWithAudioReset();
			const long long jump_ms = duration_cast<milliseconds>(high_resolution_clock::now() - jump_start).count();
			const float ms_per_frame = frames_run > 0 ? static_cast<float>(jump_ms) / frames_run : 0.0f;
			NOTICE_LOG(COMMON, "JumpToKeyMsg %d->%d target=%d load=%d ran=%d frames in %lld[ms] (%.2f[ms/fr])",
					   previous_key_msg_count, key_msg_count_, target_key_msg_count, loaded_frame, frames_run, jump_ms, ms_per_frame);

			if (key_msg_count_ != previous_key_msg_count) {
				RebuildKeyDisplay();
				settings.aica.audioFade = 0.0f;
				audio_fade_frames_ = 20;
			}

			target_frame_ = 0;
			++timeline_revision_;
			ctrl_loading_ = false;
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::SeekForward) {
			const int skip_frames = 1 <= ctrl.arg1 ? ctrl.arg1 : save_interval;
			// arg2 marks a Live Spectate catch-up seek (1 = ordinary, 2 = initial).
			// Unlike a plain seek, it folds in arriving frames as it goes and
			// follows the downloaded edge - see live_seek_unfinished below.
			const bool live_catch_up = ctrl.arg2 != 0;
			const bool initial_catch_up = ctrl.arg2 == 2;
			const int prev_key_msg_count = key_msg_count_;
			auto t0 = high_resolution_clock::now();
			int skipped_frame = 0;
			int downloaded = log_file_.inputs_size();
			auto last_download = initial_catch_up ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
			bool initial_complete = false;
			// A live catch-up seek is done when it is within the target
			// buffer of the live edge, not when it has run a fixed number of
			// frames: folding in new frames as it goes means the edge it is
			// chasing keeps moving. skip_frames stays as a safety bound in
			// case the host cannot emulate faster than the match advances.
			auto live_seek_unfinished = [&]() -> bool {
				return live_following_ && static_cast<int64_t>(log_file_.inputs_size()) - key_msg_count_ > kLiveTargetBufferFrames;
			};
			BeginSilentSeekWithAudioReset();
			if (initial_catch_up) PublishUiState();
			while (skipped_frame < skip_frames) {
				if (initial_catch_up) {
					// No SH4 frames run while waiting: explicitly drain the live stream
					// and process UI requests so pause/exit can still cancel.
					CheckLiveUpdate();
					ProcessUiCommands();
					if (need_cancel() || !live_initial_catchup_ || !live_following_ || !live_mode_)
						break;
					const auto now = std::chrono::steady_clock::now();
					if (downloaded != log_file_.inputs_size()) {
						downloaded = log_file_.inputs_size();
						last_download = now;
						PublishUiState();
					}
					const int64_t gap = static_cast<int64_t>(downloaded) - key_msg_count_;
					if (gap <= kLiveTargetBufferFrames) {
						if (InitialLiveCatchUpReady(now - last_download)) {
							initial_complete = true;
							break;
						}
						// If a round boundary moved the cursor ahead of the download,
						// yield back to the usual Loading path rather than blocking.
						if (gap < 0 && now - last_download >= kLiveInitialQuietWait) break;
						if (!emu.running()) break;
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
						continue;
					}
					if (!emu.running()) break;
				}
				if (!can_run_silent_replay_frame() || (live_catch_up && !live_seek_unfinished()))
					break;
				RunSilentSeekFrame(config::GdxSkipRenderingHack);
				++skipped_frame;
				regular_save_state();
				if (need_cancel()) break;
			}
			EndSilentSeekWithAudioReset();
			if (initial_catch_up && (initial_complete || skipped_frame == skip_frames || !emu.running())) {
				NOTICE_LOG(COMMON, "Initial live catch-up %s: frame=%d downloaded=%d tail=%s",
					initial_complete ? "completed" : "stopped", key_msg_count_, log_file_.inputs_size(),
					live_initial_backlog_ ? "full/quiet" : "short");
				live_initial_catchup_ = false;
				live_catching_up_ = false;
			}
			if (0 < skipped_frame) {
				const auto ms = duration_cast<milliseconds>(high_resolution_clock::now() - t0).count();
				NOTICE_LOG(COMMON, "SeekForward skipped %d[fr] in %ld[ms] (%.2f[ms/fr]) %d->%d(%d keys)", skipped_frame, ms,
						   (float)ms / skipped_frame, prev_key_msg_count, key_msg_count_, key_msg_count_ - prev_key_msg_count);
				settings.aica.audioFade = 0.0f;
				audio_fade_frames_ = 20;
			}
			ctrl_loading_ = false;
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::SeekToBriefing) {
			const int org_speed = ctrl_play_speed_;
			ctrl_play_speed_ = 0;

			BeginSilentSeekWithAudioReset();
			while (!(IsInBriefing() || IsInGame() || need_cancel())) {
				RunSilentSeekFrame(config::GdxSkipRenderingHack);
				regular_save_state();
				if (need_cancel()) break;
			}
			EndSilentSeekWithAudioReset();

			// The guests make this same skip on their own. Armed here as
			// well as at StartMsg: the first round's StartMsg is read inside
			// this seek.
			if (multi_pov_host_) multi_pov_system_move_ = true;

			if (config::GdxReplaySkipMsSelection && !live_session_) {
				briefing_start_frame_ = key_msg_count_;
				briefing_start_frame_round_ = start_msg_count_;
			}
			ctrl_play_speed_ = org_speed;
			ctrl_loading_ = false;
			ctrl_commands_.pop_front();
			gdxsv.key_display_.Clear();

			// The first round can queue two SeekToBriefing (waiting for the join, then at StartMsg).
			// A second jump would load the state again after SendStartMsg filled recv_buf_.
			if (ctrl_commands_.contains(ReplayCtrlCommand::SetRound) || ctrl_commands_.contains(ReplayCtrlCommand::JumpToKeyMsg)) {
			} else if (target_round_ > 1) {
				BeginLoadingHud();
				ctrl_commands_.emplace_back(ReplayCtrlCommand::SetRound, target_round_);
			} else if (target_frame_ != 0) {
				BeginLoadingHud();
				ctrl_commands_.emplace_back(ReplayCtrlCommand::JumpToKeyMsg, target_frame_);
			} else {
				// Nothing further queued, so a live round jump (if one was
				// what got us here) ends now rather than chaining into
				// SetRound - e.g. need_cancel() cut the loop above short.
				// Must clear here too, or catch-up stays suppressed for the
				// rest of the connect.
				live_round_jump_pending_ = false;
			}
		}

		if (ctrl.cmd == ReplayCtrlCommand::SeekBackward) {
			if (state_ == State::McsInBattle) {
				int roundStart, roundEnd, totalRounds;
				GetRoundReplayBounds(roundStart, roundEnd, totalRounds);
				int timelineStart, timelineEnd, timelineRounds;
				GetControlTimelineBounds(timelineStart, timelineEnd, timelineRounds);
				const int seekStart = key_msg_count_ < timelineStart ? roundStart : timelineStart;
				const int target_frame = std::max(seekStart, key_msg_count_ - save_interval);
				const int load_frame = gdxsv_save_state.FindSavedFrameAtOrBefore(target_frame);
				if (load_frame >= roundStart && gdxsv_save_state.LoadState(load_frame)) {
					key_msg_count_ = load_frame;
					recv_buf_.clear();
					recv_delay_ = 0;
					if (key_msg_count_ == roundStart) {
						PrepareRoundStartReplayState();
					} else {
						RebuildKeyDisplay();
						if (!IsInGame()) {
							EventManager::event(Event::GGPOGameEnd);
						}
					}
					BeginSilentSeek();
					while (key_msg_count_ < target_frame) {
						RunSilentSeekFrame(config::GdxSkipRenderingHack);
						regular_save_state();
						if (need_cancel()) break;
					}
					EndSilentSeek();
					if (IsInGame()) {
						RebuildKeyDisplay();
					} else {
						gdxsv.key_display_.Clear();
					}
					settings.aica.audioFade = 0.0f;
					audio_fade_frames_ = 20;
				}
			}
			ctrl_loading_ = false;
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::SetSpeed || ctrl.cmd == ReplayCtrlCommand::NextSpeed ||
			ctrl.cmd == ReplayCtrlCommand::ToggleFastForward) {
			int speed = ctrl.cmd == ReplayCtrlCommand::ToggleFastForward ? (ctrl_play_speed_ == ReplayMaxSpeed ? 0 : ReplayMaxSpeed)
						: ctrl.cmd == ReplayCtrlCommand::SetSpeed		 ? ctrl.arg1
																		 : ctrl_play_speed_ + ctrl.arg1;
			speed = std::clamp(speed, -2, ReplayMaxSpeed);
			if (speed != ctrl_play_speed_) {
				ctrl_play_speed_ = speed;
				NOTICE_LOG(COMMON, "Replay speed: %s", SpeedText(speed));
			}
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::SetRound || ctrl.cmd == ReplayCtrlCommand::NextRound) {
			const int round = ctrl.cmd == ReplayCtrlCommand::SetRound ? ctrl.arg1 : start_msg_count_ + ctrl.arg1;
			if (0 < round && round - 1 < log_file_.start_msg_indexes_size() &&
				round - 1 < log_file_.start_msg_randoms_size() && gdxsv_save_state.FirstSavedFrame() != -1 &&
				gdxsv_save_state.LoadState(gdxsv_save_state.FirstSavedFrame())) {
				if ((live_mode_ || live_counter_reconstruction_) && gdxsv.Disk() != 0) {
					live_counter_reconstruction_ = true;
					const bool complete = gdxsv_round_counters::Restore(log_file_, round - 1, gdxsv.Disk());
					NOTICE_LOG(COMMON, "Live round %d counters: %s", round, complete ? "restored" : "incomplete");
				}
				key_msg_count_ = log_file_.start_msg_indexes(round - 1);
				start_msg_count_ = round;
				briefing_start_frame_ = 0;
				briefing_start_frame_round_ = 0;
				const int k_rnd0 = gdxsv.Disk() == 1 ? 0x0c310800 : 0x0c3abf40;
				const int battle_count = gdxsv.Disk() == 1 ? 0x0c2f6919 : 0x0c392059;
				const int net_battle_count = gdxsv.Disk() == 1 ? 0x0c2f5cab : 0x0c3913eb;
				const int net_battle_count_copy = gdxsv.Disk() == 1 ? 0x0c336719 : 0x0c3d1b99;
				const u16 random_data = log_file_.start_msg_randoms(round - 1) & 0xffffu;
				gdxsv_WriteMem16(k_rnd0, random_data);
				gdxsv_WriteMem8(battle_count, round - 1);
				gdxsv_WriteMem8(net_battle_count, round - 1);
				gdxsv_WriteMem8(net_battle_count_copy, round - 1);
				NOTICE_LOG(COMMON, "ctrl_change_round_:%d key_msg_count_:%d", round, key_msg_count_);
				NOTICE_LOG(COMMON, "start_msg_randoms_size:%d", log_file_.start_msg_randoms_size());
				gdxsv_patch_map_selector(random_data, log_file_.users_size());

				recv_buf_.clear();
				gdxsv.key_display_.Clear();
				target_round_ = 0;
				// Now, not after the briefing skip queued below, which runs in this frame.
				PublishMultiPovJump(key_msg_count_, round);
				ctrl_commands_.emplace_back(ReplayCtrlCommand::SaveFirstFrame);
				ctrl_commands_.emplace_back(ReplayCtrlCommand::SendStartMsg);
				if (config::GdxReplaySkipMsSelection && !live_session_) {
					BeginLoadingHud();
					ctrl_commands_.emplace_back(ReplayCtrlCommand::SeekToBriefing);
				}

				EventManager::event(Event::GGPOGameEnd);
			}

			// The jump has landed (or was rejected by the guard above) -
			// either way it is no longer in flight, so let live catch-up
			// resume and close the remaining within-round gap.
			live_round_jump_pending_ = false;
			ctrl_loading_ = false;
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::TakeOver) {
			// SaveState has been performed when the menu opened
			gdxsv_save_state.LoadStateMostRecent(key_msg_count_);
			RebuildKeyDisplay();
			settings.aica.muteAudio = true;
			takeover_saved_frame_ = key_msg_count_;
			BeginTakeoverCountdown(replayMcsInput(log_file_, takeover_saved_frame_, pov_));
			pause_menu_opend_ = true;
			ctrl_pause_ = false;
			ctrl_play_speed_ = 0;
			recv_buf_.clear();
			SDL_ShowCursor(SDL_ENABLE);
			NOTICE_LOG(COMMON, "TakeOver countdown at key_msg_count_:%d", key_msg_count_);
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::StartTakeover) {
			gdxsv_save_state.LoadState(takeover_saved_frame_);
			key_msg_count_ = takeover_saved_frame_;
			RebuildKeyDisplay();
			recv_buf_.clear();
			const int delay = config::GdxMinDelay.get();
			while (static_cast<int>(takeover_input_buf_.size()) > delay) {
				takeover_input_buf_.pop_front();
			}
			takeover_ = true;
			takeover_target_input_ = 0;
			settings.gdxsv.replayModeActive = false;
			pause_menu_opend_ = false;
			settings.aica.muteAudio = false;
			SDL_ShowCursor(SDL_DISABLE);
			NOTICE_LOG(COMMON, "StartTakeover at key_msg_count_:%d", key_msg_count_);
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::RetryTakeover) {
			gdxsv_save_state.LoadState(takeover_saved_frame_);
			key_msg_count_ = takeover_saved_frame_;
			RebuildKeyDisplay();
			settings.aica.muteAudio = true;
			recv_buf_.clear();
			BeginTakeoverCountdown(replayMcsInput(log_file_, takeover_saved_frame_, pov_));
			settings.gdxsv.replayModeActive = true;
			pause_menu_opend_ = true;
			ctrl_pause_ = false;
			SDL_ShowCursor(SDL_ENABLE);
			NOTICE_LOG(COMMON, "RetryTakeover at key_msg_count_:%d", key_msg_count_);
			ctrl_commands_.pop_front();
		}

		if (ctrl.cmd == ReplayCtrlCommand::ReturnToReplay) {
			gdxsv_save_state.LoadState(takeover_saved_frame_);
			key_msg_count_ = takeover_saved_frame_;
			RebuildKeyDisplay();
			recv_buf_.clear();
			takeover_ = false;
			takeover_countdown_ = 0;
			takeover_target_input_ = 0;
			takeover_input_buf_.clear();
			settings.gdxsv.replayModeActive = true;
			takeover_saved_frame_ = -1;
			ctrl_pause_ = true;
			ctrl_step_frame_ = false;
			pause_menu_opend_ = true;
			SDL_ShowCursor(SDL_ENABLE);
			NOTICE_LOG(COMMON, "ReturnToReplay at key_msg_count_:%d", key_msg_count_);
			ctrl_commands_.pop_front();
		}
	}
	// The queue is drained, including any cancelled automatic seek whose
	// handler was skipped. No pending command still needs the Loading HUD.
	ctrl_loading_ = false;
}

void GdxsvBackendReplay::OnFastForward() { fast_forward_pending_ = true; }

bool GdxsvBackendReplay::OnOpenMenu() {
	if (ui_snapshot_.Read().state <= State::LbsStartBattleFlow) {
		return false;
	}

	// A 4-player replay guest follows the host's pause menu instead.
	if (gdxsv_is_multi_pov_guest()) {
		return false;
	}

	ui_commands_.emplace_back(ReplayCtrlCommand::TogglePauseMenu);

	return false;
}

// Live Spectate buffer readout, drawn next to the FPS counter (bottom left).
// Shows the buffer we aim to hold and how far behind the live match we
// actually are, in frames and milliseconds.
void GdxsvBackendReplay::DisplayLivePacingOSD(const UiState& ui) {
	if (!ui.liveMode) return;

	const int64_t gap = static_cast<int64_t>(ui.inputCount) - ui.playbackFrame;
	const double ms = gap * 1000.0 / 59.94;

	char text[64];
	snprintf(text, sizeof(text), "buf %d | behind %lldf (%.0fms)", ui.liveBufferFrames, (long long)gap, ms);

	ImDrawList* dl = ImGui::GetForegroundDrawList();
	ImFont* font = ImGui::GetFont();
	const float fontSize = ImGui::GetFontSize();
	const ImVec2 padding = ScaledVec2(5.f, 5.f);
	const ImVec2 size = font->CalcTextSizeA(fontSize, FLT_MAX, 0.f, text) + padding * 2.f;

	// Sit to the right of the FPS box when it is up, otherwise take its place.
	const float x = insetLeft + (config::ShowFPS ? uiScaled(150.f) : 0.f);
	const ImVec2 pos(x, ImGui::GetIO().DisplaySize.y - size.y);

	dl->AddRectFilled(pos, pos + size, IM_COL32(32, 32, 32, 90), 0.f);

	// Green when inside the deadband, amber when the controller is correcting.
	const bool holding = std::abs(gap - ui.liveBufferFrames) <= 2;
	dl->AddText(font, fontSize, pos + padding, holding ? IM_COL32(0, 255, 128, 200) : IM_COL32(255, 200, 0, 200), text);
}

void GdxsvBackendReplay::DisplayOSD() {
	const UiState ui = ui_snapshot_.Read();
	if (displayed_timeline_revision_ != ui.timelineRevision) {
		displayed_timeline_revision_ = ui.timelineRevision;
		ctrl_bar_drag_target_frame_ = -1;
	}
	// Kept for measuring the buffer during pacing work; not shown by default.
	// DisplayLivePacingOSD(ui);
	// A 4-player replay guest shows no controls, only the Loading HUD.
	if (!gdxsv_is_multi_pov_guest()) {
		// After Exit Replay the game runs on until the UI thread stops it; by then the panel's buttons do nothing.
		if (!ui.seeking && ui.pauseMenuOpen && ui.state != State::End) {
			RenderPauseMenu(ui);
		} else {
			gdxsv_camera_pov_row_hidden();
		}
		UpdateControlBarVisibility(ui);
		RenderControlBar(ui);
		if (ui.state >= State::McsInBattle && !ui.takeover) {
			gdxsv_camera_render_overlay();
			gdxsv_camera_render_view_control();
		}
	}
	RenderLoadingHud(ui);
}

bool gdxsv_read_replay_file(const char* path, proto::BattleLogFile& out) {
	FILE* fp = nowide::fopen(path, "rb");
	if (fp == nullptr) {
		NOTICE_LOG(COMMON, "fopen failed path:%s", path);
		return false;
	}
	std::fseek(fp, 0, SEEK_END);
	const long size = std::ftell(fp);
	std::fseek(fp, 0, SEEK_SET);
	if (size < 0 || kGdxsvDownloadMaxSize < static_cast<size_t>(size)) {
		fclose(fp);
		NOTICE_LOG(COMMON, "replay file over %zu bytes: %s", kGdxsvDownloadMaxSize, path);
		return false;
	}
	std::vector<u8> buf(static_cast<size_t>(size));
	const size_t n = std::fread(buf.data(), 1, buf.size(), fp);
	fclose(fp);
	if (n != buf.size() || !out.ParseFromArray(buf.data(), static_cast<int>(n))) {
		NOTICE_LOG(COMMON, "replay parse failed: %s", path);
		return false;
	}
	return true;
}

bool GdxsvBackendReplay::StartFile(const char* path, int pov) {
	if (!gdxsv_read_replay_file(path, log_file_)) return false;

	if (pov < 0 || log_file_.users_size() <= pov) {
		NOTICE_LOG(COMMON, "ReplayPOV %d does not exist: this battle has %d players", pov + 1, log_file_.users_size());
		return false;
	}

	pov_ = pov;
	
	target_round_ = config::loadInt("gdxsv", "replay_target_round", 0);
	target_frame_ = config::loadInt("gdxsv", "replay_target_frame", 0);
	takeover_frame_ = config::loadInt("gdxsv", "replay_takeover_frame", 0);

	return Start();
}

bool GdxsvBackendReplay::StartBuffer(const std::vector<u8>& buf, int pov) {
	bool ok = log_file_.ParseFromArray(buf.data(), buf.size());
	if (!ok) {
		NOTICE_LOG(COMMON, "ParseFromArray failed");
		return false;
	}

	if (pov < 0 || log_file_.users_size() <= pov) {
		NOTICE_LOG(COMMON, "ReplayPOV %d does not exist: this battle has %d players", pov + 1, log_file_.users_size());
		return false;
	}

	pov_ = pov;

	// A four-screen host starts here too. Its guests follow the host's jump.
	if (gdxsv_multi_pov_current_role() != GdxsvMultiPovRole::Guest) {
		target_round_ = config::loadInt("gdxsv", "replay_target_round", 0);
		target_frame_ = config::loadInt("gdxsv", "replay_target_frame", 0);
	}

	return Start();
}

bool GdxsvBackendReplay::StartLive(const std::string& host, const std::string& battle_code, int pov) {
	const std::string api_url = config::loadStr("gdxsv", "LiveApiUrl", "https://lbs.gdxsv.net:8443/lbs");
	live_downlink_.Start(api_url, battle_code);

	constexpr int kBootstrapTimeoutMs = 15000;
	if (!live_downlink_.WaitForBootstrap(&log_file_, kBootstrapTimeoutMs)) {
		NOTICE_LOG(COMMON, "StartLive: bootstrap from %s did not complete within %dms", api_url.c_str(), kBootstrapTimeoutMs);
		live_downlink_.Stop();
		return false;
	}

	// 4-player live: the guests boot from the same header.
	live_feeding_ = gdxsv_multi_pov_current_role() == GdxsvMultiPovRole::Host && gdxsv_multi_pov_is_live() &&
		gdxsv_multi_pov_feed_publish_header(log_file_);

	if (pov < 0 || log_file_.users_size() <= pov) {
		NOTICE_LOG(COMMON, "ReplayPOV %d does not exist: this battle has %d players", pov + 1, log_file_.users_size());
		live_downlink_.Stop();
		return false;
	}
	pov_ = pov;
	if (!Start()) {
		live_downlink_.Stop();
		return false;
	}

	// Only the first catch-up waits for the initial download to drain. Normal
	// playback and later Live-button seeks retain their gap-based pacing.
	live_mode_ = true;
	live_session_ = true;
	live_initial_catchup_ = true;
	live_initial_backlog_ = true;
	PublishUiState();
	return true;
}

bool GdxsvBackendReplay::StartLiveFromHost(int pov) {
	// The host bootstraps from LBS first, which can take its full timeout.
	constexpr int kHeaderTimeoutMs = 20000;
	if (!gdxsv_multi_pov_feed_wait_header(&log_file_, kHeaderTimeoutMs)) return false;

	if (pov < 0 || log_file_.users_size() <= pov) {
		NOTICE_LOG(COMMON, "ReplayPOV %d does not exist: this battle has %d players", pov + 1, log_file_.users_size());
		return false;
	}
	pov_ = pov;
	if (!Start()) return false;

	live_mode_ = true;
	live_session_ = true;
	live_from_host_ = true;
	live_initial_catchup_ = true;
	live_initial_backlog_ = true;
	PublishUiState();
	return true;
}


void GdxsvBackendReplay::PublishUiState() {
	UiState ui = UiState::FromLog(log_file_);
	ui.state = state_;
	ui.playbackFrame = key_msg_count_;
	ui.currentRound = start_msg_count_;
	int totalRounds;
	GetControlTimelineBounds(ui.timelineStart, ui.timelineEnd, totalRounds);
	ui.timelineRevision = timeline_revision_;
	ui.bootSeekFrames = target_frame_ > 0 ? 1000 : 180;
	// Following live displays nominal speed, not automatic pacing/catch-up.
	ui.playSpeed = live_mode_ && live_following_ ? 0 : ctrl_play_speed_;
	ui.inGame = state_ >= State::McsInBattle && state_ != State::End && IsInGame();
	ui.seeking = seeking_;
	ui.paused = ctrl_pause_;
	ui.pauseMenuOpen = pause_menu_opend_;
	// Keep the initial round jump/download/catch-up under one Loading HUD,
	// without changing the control queue's loading state. Once startup is
	// complete, an ordinary wait at the live edge does not show Loading.
	ui.loading = ctrl_loading_ || (live_mode_ && state_ != State::End &&
		((live_initial_catchup_ && start_msg_count_ > 0) || ui.playbackFrame > ui.inputCount));
	ui.takeover = takeover_;
	ui.takeoverCountdown = takeover_countdown_;
	ui.takeoverTargetInput = takeover_target_input_;
	ui.liveMode = live_mode_;
	ui.multiPovHost = multi_pov_host_;
	ui.liveAtEdge = live_at_edge_;
	ui.liveBufferFrames = live_buffer_frames_;
	ui_snapshot_.Publish(std::move(ui));
}

void GdxsvBackendReplay::ProcessUiCommands() {
	ReplayCtrlCommand cmd;
	while (ui_commands_.try_get_front(cmd)) {
		ui_commands_.pop_front();
		if (state_ == State::None || state_ == State::End)
			continue;
		// Bootstrap presses A to advance the lobby. Pausing is only supported
		// in battle, so reject an ineffective pause before it can cancel live
		// following (including the initial catch-up).
		if (cmd.cmd == ReplayCtrlCommand::TogglePause && (state_ != State::McsInBattle || !IsInGame()))
			continue;
		// Manual playback owns its speed and position until FollowLive is
		// requested. Do not leave automatic 300% recovery running after rewind.
		if (live_mode_ && (cmd.cmd == ReplayCtrlCommand::SetRound || cmd.cmd == ReplayCtrlCommand::NextRound ||
			cmd.cmd == ReplayCtrlCommand::JumpToKeyMsg || cmd.cmd == ReplayCtrlCommand::SeekBackward ||
			cmd.cmd == ReplayCtrlCommand::StepFrameBackward || cmd.cmd == ReplayCtrlCommand::TogglePause ||
			cmd.cmd == ReplayCtrlCommand::TogglePauseMenu || cmd.cmd == ReplayCtrlCommand::SetSpeed ||
			cmd.cmd == ReplayCtrlCommand::NextSpeed || cmd.cmd == ReplayCtrlCommand::ToggleFastForward)) {
			if (live_initial_catchup_)
				NOTICE_LOG(COMMON, "Initial live catch-up cancelled by control=%d at frame=%d", int(cmd.cmd), key_msg_count_);
			if (live_following_)
				ctrl_play_speed_ = 0;
			live_following_ = false;
			live_catching_up_ = false;
			live_at_edge_ = false;
			live_initial_catchup_ = false;
			// Cancelling live chasing does not cancel an already-queued jump.
			// Let the control queue finish its work before dismissing Loading.
		}
		switch (cmd.cmd) {
		case ReplayCtrlCommand::FollowLive: {
			if (!live_mode_) break;
			live_following_ = true;
			ctrl_pause_ = false;
			ctrl_play_speed_ = 0;
			const int live_round = log_file_.start_msg_indexes_size();
			if (start_msg_count_ < live_round && live_round - 1 < log_file_.start_msg_randoms_size() &&
				gdxsv_save_state.FirstSavedFrame() != -1) {
				// Block automatic catch-up until this round jump has landed.
				live_round_jump_pending_ = true;
				BeginLoadingHud();
				ctrl_commands_.emplace_back(ReplayCtrlCommand::SetRound, live_round);
			}
			// An explicit Live request accepts a short gap immediately. Normal
			// catch-up closes it; larger gaps and pending round jumps stay grey.
			const int64_t gap = static_cast<int64_t>(log_file_.inputs_size()) - key_msg_count_;
			live_at_edge_ = !live_initial_catchup_ && !live_round_jump_pending_ && 0 <= gap &&
				gap < live_buffer_frames_ + kLiveCatchUpFastSeekMargin;
			break;
		}
		case ReplayCtrlCommand::ResumePlayback:
			ctrl_pause_ = false;
			ctrl_step_frame_ = false;
			menu_step_frame_ = false;
			pause_menu_opend_ = false;
			break;
		case ReplayCtrlCommand::StepFrameInMenu: {
			if (!pause_menu_opend_ || takeover_ || state_ != State::McsInBattle || !IsInGame()) break;
			int roundStart, roundEnd, totalRounds;
			GetRoundReplayBounds(roundStart, roundEnd, totalRounds);
			menu_step_frame_ = key_msg_count_ < roundEnd;
			break;
		}
		case ReplayCtrlCommand::ExitReplay:
			exit_requested_ = true;
			Stop();
			break;
		case ReplayCtrlCommand::TakeoverInput: {
			// Matching is advisory. Every sample advances the countdown, including
			// neutral or different inputs, on both the first attempt and retries.
			if (live_mode_ || !pause_menu_opend_ || takeover_countdown_ == 0) break;
			const u16 input = static_cast<u16>(cmd.arg1) & ~McsKeyCode::START;
			takeover_input_buf_.push_back(input);
			if (--takeover_countdown_ == 0)
				ctrl_commands_.emplace_back(ReplayCtrlCommand::StartTakeover);
			break;
		}
		case ReplayCtrlCommand::SetRound:
			live_round_jump_pending_ = live_mode_;
			pause_menu_opend_ = false;
			BeginLoadingHud();
			ctrl_commands_.emplace_back(cmd);
			break;
		case ReplayCtrlCommand::JumpToKeyMsg:
			BeginLoadingHud();
			ctrl_commands_.emplace_back(cmd);
			break;
		case ReplayCtrlCommand::TakeOver:
			// Not in a 4-player replay: the guests play the recorded inputs.
			if (!live_mode_ && !multi_pov_host_ && IsInGame())
				ctrl_commands_.emplace_back(cmd);
			break;
		default:
			ctrl_commands_.emplace_back(cmd);
			break;
		}
	}
}

bool GdxsvBackendReplay::InitialLiveCatchUpReady(std::chrono::steady_clock::duration quiet) const {
	const int64_t gap = static_cast<int64_t>(log_file_.inputs_size()) - key_msg_count_;
	return live_initial_catchup_ && live_mode_ && live_following_ && 0 <= gap && gap <= live_buffer_frames_ &&
		(!live_initial_backlog_ || quiet >= kLiveInitialQuietWait);
}

void GdxsvBackendReplay::CheckLiveUpdate() {
	if (!live_mode_) {
		return;
	}

	if (live_from_host_) {
		gdxsv_multi_pov_feed_drain(&log_file_, live_initial_catchup_ ? &live_initial_backlog_ : nullptr);
	} else {
		const bool backlog_before = live_initial_catchup_ && live_initial_backlog_;
		const bool applied = live_downlink_.DrainInto(&log_file_, live_initial_catchup_ ? &live_initial_backlog_ : nullptr);
		const bool backlog = live_initial_catchup_ && live_initial_backlog_;
		if (live_feeding_ && (applied || backlog != backlog_before)) gdxsv_multi_pov_feed_publish(log_file_, backlog);
	}

	if (!log_file_.close_reason().empty()) {
		// Battle ended - stop the downlink and let the normal exhaustion
		// path Stop() once playback drains what's left of log_file_.
		live_mode_ = false;
		live_initial_catchup_ = false;
		live_downlink_.Stop();
	}
}

void GdxsvBackendReplay::Stop() {
	// gdxsv_tests reads how far playback got from this line.
	NOTICE_LOG(COMMON, "replay stopped at key_msg_count_ %d of %d", key_msg_count_, log_file_.inputs_size());
	CloseReplayHashLog();
	live_initial_catchup_ = false;
	config::FixedFrequency.load();
	config::LimitFPS.load();
	settings.gdxsv.audioRateControl = false;
	if (MultiPov()) {
		settings.gdxsv.audioScale = 0.f;
		settings.input.fastForwardMode = false;
	}
	// A guest's volume followed the host's; back to the config file's.
	if (multi_pov_guest_) config::AudioVolume.load();
	// Closing the session tells the guests to quit. A live session may go on
	// to the next battle, so gdxsv_end_replay decides.
	if (multi_pov_host_ && !live_session_) {
		NOTICE_LOG(COMMON, "multi-pov: host replay stopped, closing the session");
		gdxsv_multi_pov_close();
		multi_pov_host_ = false;
	}
	gdxsv_frame_period_trim_us = 0;
	ctrl_commands_.clear();
	settings.gdxsv.replayModeActive = false;
	settings.gdxsv.skipRenderingAddr = 0;
	settings.aica.muteAudio = false;
	takeover_ = false;
	takeover_saved_frame_ = -1;
	takeover_countdown_ = 0;
	takeover_target_input_ = 0;
	takeover_input_buf_.clear();
	SDL_ShowCursor(SDL_ENABLE);
	rend_enable_renderer(true);
	// Lift the page protection while memwatch still handles it. Disabled with
	// pages still protected, the game's next write to one faults over and over
	// (bm_RamWriteAccess takes it but does not unprotect), and emu.stop() never
	// returns. The game keeps running until the UI thread stops it.
	gdxsv_save_state.Reset();
	gdxsv.key_display_.enabled(false);
	state_ = State::End;
	emu.getSh4Executor()->Stop(); // Fix fastForwardMode hang

	if (save_converted_log_) {
		if (!gdxsv_save_replay_file(log_file_, gdxsv_replay_dir(), log_file_.battle_code() + "_converted.pb").empty())
			NOTICE_LOG(COMMON, "SaveReplay: Done");
	}
}

void GdxsvBackendReplay::BeginTakeoverCountdown(u16 target_input) {
	takeover_countdown_ = 60;
	// START retries takeover; it is not part of the input guide.
	takeover_target_input_ = target_input & ~McsKeyCode::START;
	takeover_input_buf_.clear();
}

void GdxsvBackendReplay::Open() {
	recv_buf_.assign({0x0e, 0x61, 0x00, 0x22, 0x10, 0x31, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd});
	state_ = State::McsSessionExchange;
	ApplyPatch(true);
}

std::string GdxsvBackendReplay::PilotName(int player) const {
	if (player < 0 || log_file_.users_size() <= player) return "";
	if (config::GdxReplayHideName) return "PILOT0" + std::to_string(player + 1);
	const auto& user = log_file_.users(player);
	return user.pilot_name().empty() ? user.user_name() : user.pilot_name();
}

void GdxsvBackendReplay::Close() {
	if (state_ <= State::McsWaitJoin) {
		return;
	}

	if (state_ != State::End) {
		PrintDisconnectionSummary();
	}

	Stop();
}

u32 GdxsvBackendReplay::OnSockWrite(u32 addr, u32 size) {
	if (state_ <= State::McsWaitJoin) {
		u8 buf[InetBufSize];
		for (int i = 0; i < size; ++i) {
			buf[i] = gdxsv_ReadMem8(addr + i);
		}
		lbs_tx_reader_.Write((const char*)buf, size);
		ProcessLbsMessage();
	}

	ApplyPatch(false);
	return size;
}

u32 GdxsvBackendReplay::OnSockRead(u32 addr, u32 size) {
	if (state_ <= State::McsWaitJoin) {
		ProcessLbsMessage();
	} else {
		const int disk = gdxsv.Disk();
		const int InetBuf = disk == 1 ? 0x0c310244 : 0x0c3ab984;
		int msg_len = gdxsv_ReadMem8(InetBuf);
		if (0 < msg_len) {
			if (msg_len == 0x82) {
				msg_len = 20;
			}
			McsMessage msg;
			msg.body.resize(msg_len);
			for (int i = 0; i < msg_len; i++) {
				msg.body[i] = gdxsv_ReadMem8(InetBuf + i);
				gdxsv_WriteMem8(InetBuf + i, 0);
			}
			ProcessMcsMessage(msg);
		}
	}

	if (0 < recv_delay_) {
		recv_delay_--;
		return 0;
	}

	if (ctrl_pause_ && !seeking_ && !menu_step_frame_) {
		if (!ctrl_step_frame_ && (!multi_pov_guest_ || key_msg_count_ >= multi_pov_step_target_)) return 0;
		ctrl_step_frame_ = false;
	}

	if (pause_menu_opend_ && !seeking_ && !menu_step_frame_) {
		return 0;
	}

	if (gdxsv_multi_pov_audio_input_pending() && recv_buf_.empty()) DeliverKeyMsgBatch();
	// key_msg_count_ moves on a seek or state load, which drops the request.
	if (live_unanswered_frame_ == key_msg_count_ && recv_buf_.empty() && key_msg_count_ < log_file_.inputs_size())
		DeliverKeyMsgBatch();

	int n = std::min<int>(recv_buf_.size(), size);
	for (int i = 0; i < n; ++i) {
		gdxsv_WriteMem8(addr + i, recv_buf_.front());
		recv_buf_.pop_front();
	}
	if (0 < n) menu_step_frame_ = false;

	return n;
}

u32 GdxsvBackendReplay::OnSockPoll() {
	if (state_ <= State::LbsStartBattleFlow) {
		ProcessLbsMessage();
	}
	if (0 < recv_delay_) {
		recv_delay_--;
		return 0;
	}
	return recv_buf_.size();
}

bool GdxsvBackendReplay::Start() {
	// Inputs pack 16 bits per player into a u64, and the game has at most 4 players.
	if (4 < log_file_.users_size()) {
		NOTICE_LOG(COMMON, "Replay has %d players, at most 4 are supported", log_file_.users_size());
		return false;
	}
	if (!gdxsv.PatchesValid(log_file_.patches())) {
		NOTICE_LOG(COMMON, "Replay has a game patch that cannot be applied");
		return false;
	}
	if (std::any_of(log_file_.start_msg_indexes().begin(), log_file_.start_msg_indexes().end(),
					[](int index) { return index < 0; })) {
		NOTICE_LOG(COMMON, "Replay has a round that starts before its first input");
		return false;
	}
	NOTICE_LOG(COMMON, "game_disk = %s", log_file_.game_disk().c_str());
	if (kGdxsvLogFileVersion < log_file_.log_file_version()) {
		ERROR_LOG(COMMON, "Replay version %d is newer than %d, the newest this build plays", log_file_.log_file_version(),
				  kGdxsvLogFileVersion);
		refused_newer_version_ = true;
		return false;
	}
	gdxsv_camera_replay_started();
	CloseReplayHashLog();
	if (config::loadBool("gdxsv", "hashlog", false)) {
		std::string path = get_writable_data_path("replay_hashlog.txt");
		replayHashLog = nowide::fopen(path.c_str(), "w");
		if (replayHashLog == nullptr)
			WARN_LOG(COMMON, "Can't open replay hash log %s", path.c_str());
		else
			NOTICE_LOG(COMMON, "Replay hash log: %s", path.c_str());
	}

	// The match was played at 59.94Hz - the online battle path pins
	// FixedFrequency to it - so play it back on the same clock. Without this
	// the default is 0, meaning no pacing at all: playback then runs at
	// whatever the renderer manages, and in Live Spectate the only thing
	// holding it back is running out of input, which makes arrival jitter the
	// clock. Restored in Stop().
	// Headless test runs have no display to pace to, so run flat out instead of
	// pinning to 59.94Hz: fast-forward skips the frame wait and lets a whole
	// replay play in a fraction of its real duration. Restored in Stop().
	if (gdxsv_headless()) {
		settings.input.fastForwardMode = true;
		config::FixedFrequency.override(0);
	} else {
		// A lobby fast-forward must not leave replay uncapped and muted.
		settings.input.fastForwardMode = false;
		// ReplayFixedFrequency (ini only) lets a test run the clock off the
		// device's rate, e.g. 3 (60Hz) for audio rate control.
		config::FixedFrequency.override(config::loadInt("gdxsv", "ReplayFixedFrequency", 2));
		// As in the online battle. With audio sync on top of the fixed
		// frequency, Live Spectate came out of each loading screen ~2s further
		// behind the players and never made it up.
		config::LimitFPS.override(false);
		settings.gdxsv.audioRateControl = config::loadBool("gdxsv", "AudioRateControl", true);
	}
	gdxsv_frame_period_trim_us = 0;

	live_buffer_frames_ = std::clamp(config::loadInt("gdxsv", "LiveBufferFrames", kLiveDefaultBuffer), kLiveMinBuffer, kLiveMaxBuffer);
	spectate_sync_.Join(config::loadStr("gdxsv", "SpectateSyncGroup", ""));

	// 4-player replay
	multi_pov_host_ = gdxsv_multi_pov_current_role() == GdxsvMultiPovRole::Host;
	multi_pov_guest_ = gdxsv_multi_pov_current_role() == GdxsvMultiPovRole::Guest;
	multi_pov_speed_burst_ = false;
	multi_pov_published_frame_ = -1;
	multi_pov_seek_generation_ = 0;
	multi_pov_step_target_ = -1;
	multi_pov_system_move_ = false;
	multi_pov_seek_round_ = 0;
	multi_pov_start_barrier_pending_ = false;
	multi_pov_start_barrier_done_ = false;

	if (MultiPov()) {
		// Every screen fast-forwards (silently: fast-forward mutes the AICA)
		// to the start barrier, where the four line up.
		settings.input.fastForwardMode = true;
		// Four screens play the same sound, so each plays at MultiPovVolume
		// percent. On the output, not on aica.Volume: the four processes
		// share one config file.
		settings.gdxsv.audioScale = std::clamp(config::loadInt("gdxsv", "MultiPovVolume", 50), 0, 100) / 100.f;
		gdxsv_multi_pov_audio_start();
	}

	// Tunable so the sync harness can sweep it without a rebuild. 0 disables
	// waiting entirely, which is the A/B for "is the barrier costing frames?".
	sync_max_wait_ms_ = std::clamp(config::loadInt("gdxsv", "SyncMaxWaitMs", kSyncMaxWaitPerFrameMs), 0, 200);
	NOTICE_LOG(COMMON, "spectate sync max wait %d ms/frame", sync_max_wait_ms_);
	NOTICE_LOG(COMMON, "replay pacing: 59.94Hz, live buffer %d frames (%.2fs)", live_buffer_frames_, live_buffer_frames_ / 59.94);

	if (log_file_.log_file_version() < 20210802) {
		// Parse old replay file
		// proto2 required fields was moved to UnknownFields
		for (int i = 0; i < log_file_.battle_data_size(); ++i) {
			auto data = log_file_.mutable_battle_data(i);
			const auto& fields = proto::BattleLogFile::GetReflection()->GetUnknownFields(*data);
			if (!fields.empty()) {
				for (int j = 0; j < fields.field_count(); ++j) {
					const auto& field = fields.field(j);
					if (j == 0 && field.type() == google::protobuf::UnknownField::TYPE_LENGTH_DELIMITED) {
						const auto& body = field.length_delimited();
						data->set_body(body.data(), body.size());
					}
					if (j == 1 && field.type() == google::protobuf::UnknownField::TYPE_VARINT) {
						data->set_seq(field.varint());
					}
				}
			}
		}

		// Restore player position, team and grade.
		std::map<std::string, int> player_position;
		McsMessageReader r;
		McsMessage msg;
		for (int i = 0; i < log_file_.battle_data_size(); ++i) {
			const auto& data = log_file_.battle_data(i);
			if (player_position.find(data.user_id()) == player_position.end()) {
				r.Write(data.body().data(), data.body().size());
				while (r.Read(msg)) {
					if (msg.Type() == McsMessage::MsgType::PingMsg) {
						player_position[data.user_id()] = msg.Sender();
						break;
					}
				}
			}
			if (log_file_.users_size() == player_position.size()) {
				break;
			}
		}

		for (int i = 0; i < log_file_.users_size(); ++i) {
			const int pos = player_position[log_file_.users(i).user_id()];
			log_file_.mutable_users(i)->set_pos(pos + 1);
			log_file_.mutable_users(i)->set_team(1 + pos / 2);
			// NOTE: Surprisingly, player's grade seems to affect the game.
			log_file_.mutable_users(i)->set_grade(std::min(14, log_file_.users(i).win_count() / 100));
			log_file_.mutable_users(i)->set_user_name_sjis(log_file_.users(i).user_id());
		}

		std::sort(log_file_.mutable_users()->begin(), log_file_.mutable_users()->end(),
				  [](const proto::BattleLogUser& a, const proto::BattleLogUser& b) { return a.pos() < b.pos(); });
	}

	if (log_file_.log_file_version() == 20230729) {
		// Fix broken replay: duplicated mutable_start_msg_indexes and randoms
		auto indexes = log_file_.mutable_start_msg_indexes();
		auto randoms = log_file_.mutable_start_msg_randoms();
		for (int i = 1; i < indexes->size();) {
			if (indexes->at(i) == indexes->at(i - 1)) {
				indexes->erase(indexes->begin() + i - 1);
				if (i - 1 < randoms->size()) randoms->erase(randoms->begin() + i - 1);
			} else {
				i++;
			}
		}
	}

	if (log_file_.inputs_size() == 0 && log_file_.battle_data_size() != 0) {
		ConvertBattleDataToInputs();
		PrintDisconnectionSummary();
	}

	NOTICE_LOG(COMMON, "battle_code = %s", log_file_.battle_code().c_str());
	NOTICE_LOG(COMMON, "users = %d", log_file_.users_size());
	NOTICE_LOG(COMMON, "patch_size = %d", log_file_.patches_size());
	NOTICE_LOG(COMMON, "inputs_size = %d", log_file_.inputs_size());
	std::ostringstream ss;
	ss.imbue(std::locale::classic());
	for (const int a : log_file_.start_msg_indexes()) ss << a << " ";
	NOTICE_LOG(COMMON, "start_msg_indexes = %s", ss.str().c_str());
	ss.str("");
	for (const int a : log_file_.start_msg_randoms()) ss << a << " ";
	NOTICE_LOG(COMMON, "start_msg_randoms = %s", ss.str().c_str());

	state_ = State::Start;
	gdxsv.maxlag_ = 0;
	gdxsv.key_display_.SetDisplayPlayer(pov_);
	gdxsv.key_display_.enabled(false);
	key_msg_count_ = 0;
	gdxsv_save_state.StartUsing();
	rend_allow_rollback();
	settings.gdxsv.replayModeActive = true;
	SDL_ShowCursor(SDL_ENABLE);

	NOTICE_LOG(COMMON, "Replay Start");
	PublishUiState();
	return true;
}

// Convert McsMessage into uint64 input.
// start_msg_index_ holds input indexes of round start.
void GdxsvBackendReplay::ConvertBattleDataToInputs() {
	NOTICE_LOG(COMMON, "Converting inputs..");
	McsMessageReader r;
	McsMessage msg;
	// Inputs pack 16 bits per player into a u64; senders past the user list (a damaged log) are dropped.
	const int users = std::min(4, log_file_.users_size());
	if (users == 0) return;
	std::vector<std::vector<std::vector<u16>>> player_chunked_inputs(users);

	for (const auto& data : log_file_.battle_data()) {
		r.Write(data.body().data(), data.body().size());

		while (r.Read(msg)) {
			const auto type = msg.Type();
			if (type != McsMessage::StartMsg && type != McsMessage::KeyMsg1 && type != McsMessage::KeyMsg2) continue;
			const int p = msg.Sender();
			if (users <= p) continue;
			auto& chunks = player_chunked_inputs[p];
			if (type == McsMessage::StartMsg) {
				chunks.emplace_back();
				continue;
			}
			if (chunks.empty()) continue;  // key message before the first round start
			chunks.back().emplace_back(msg.FirstInput());
			if (type == McsMessage::KeyMsg2) {
				chunks.back().emplace_back(msg.SecondInput());
			}
		}
	}

	size_t chunk_count = player_chunked_inputs[0].size();
	for (int p = 1; p < users; p++) {
		chunk_count = std::min(chunk_count, player_chunked_inputs[p].size());
	}

	for (size_t chunk = 0; chunk < chunk_count; chunk++) {
		size_t min_t = player_chunked_inputs[0][chunk].size();
		for (int p = 0; p < users; p++) {
			min_t = std::min(min_t, player_chunked_inputs[p][chunk].size());
		}

		log_file_.add_start_msg_indexes(log_file_.inputs_size());

		for (size_t t = 0; t < min_t; t++) {
			uint64_t input = 0;
			for (int p = 0; p < users; p++) {
				input |= static_cast<uint64_t>(player_chunked_inputs[p][chunk][t]) << (p * 16);
			}
			log_file_.add_inputs(input);
		}
	}
}

void GdxsvBackendReplay::PrintDisconnectionSummary() const {
	std::vector<McsMessage> msg_list;
	McsMessageReader r;
	McsMessage msg;

	for (int i = 0; i < log_file_.battle_data_size(); ++i) {
		const auto& data = log_file_.battle_data(i);
		r.Write(data.body().data(), data.body().size());
		while (r.Read(msg)) {
			if (msg.Type() == McsMessage::KeyMsg2) {
				msg_list.emplace_back(msg.FirstKeyMsg());
				msg_list.emplace_back(msg.SecondKeyMsg());
			} else {
				msg_list.emplace_back(msg);
			}
		}
	}

	if (log_file_.users_size() == 0) return;
	std::vector<int> last_keymsg_seq(log_file_.users_size());
	std::vector<int> last_force_msg_index(log_file_.users_size());
	for (int i = 0; i < msg_list.size(); ++i) {
		const auto& msg = msg_list[i];
		if (msg.Type() == McsMessage::UnknownMsg || log_file_.users_size() <= msg.Sender()) continue;
		if (msg.Type() == McsMessage::KeyMsg1) {
			last_keymsg_seq[msg.Sender()] = msg.FirstSeq();
			last_force_msg_index[msg.Sender()] = 0;
		}
		if (msg.Type() == McsMessage::KeyMsg2) {
			last_keymsg_seq[msg.Sender()] = msg.SecondSeq();
			last_force_msg_index[msg.Sender()] = 0;
		}
		if (msg.Type() == McsMessage::ForceMsg) {
			last_force_msg_index[msg.Sender()] = i;
		}
	}

	NOTICE_LOG(COMMON, "== Disconnection Summary ==");
	NOTICE_LOG(COMMON, " KeyCount LastForceMsg UserID Name");
	for (int i = 0; i < log_file_.users_size(); ++i) {
		NOTICE_LOG(COMMON, "%9d %12d %6s %s", last_keymsg_seq[i], last_force_msg_index[i], log_file_.users(i).user_id().c_str(),
				   log_file_.users(i).user_name().c_str());
	}

	const auto it_seq_min = std::min_element(begin(last_keymsg_seq), end(last_keymsg_seq));
	const auto it_seq_max = std::max_element(begin(last_keymsg_seq), end(last_keymsg_seq));
	if (*it_seq_min != *it_seq_max) {
		int i = it_seq_min - begin(last_keymsg_seq);
		bool no_force_msg = last_force_msg_index[i] == 0;
		bool other_player_send_force_msg = std::count(begin(last_force_msg_index), end(last_force_msg_index), 0) == 1;
		if (no_force_msg && other_player_send_force_msg) {
			NOTICE_LOG(COMMON, "!! Disconnected Player Detected !!");
			NOTICE_LOG(COMMON, " KeyCount LastForceMsg UserID Name");
			NOTICE_LOG(COMMON, "%9d %12d %6s %s", last_keymsg_seq[i], last_force_msg_index[i], log_file_.users(i).user_id().c_str(),
					   log_file_.users(i).user_name().c_str());
		}
	}
}

void GdxsvBackendReplay::ProcessLbsMessage() {
	if (state_ == State::Start) {
		LbsMessage::SvNotice(LbsMessage::lbsReadyBattle).Serialize(recv_buf_);
		recv_delay_ = 1;
		state_ = State::LbsStartBattleFlow;
	}

	LbsMessage msg;
	if (lbs_tx_reader_.Read(msg)) {
		if (state_ == State::Start) {
			state_ = State::LbsStartBattleFlow;
		}

		if (msg.command == LbsMessage::lbsLobbyMatchingEntry) {
			LbsMessage::SvAnswer(msg).Serialize(recv_buf_);
			LbsMessage::SvNotice(LbsMessage::lbsReadyBattle).Serialize(recv_buf_);
		}

		if (msg.command == LbsMessage::lbsAskMatchingJoin) {
			int n = log_file_.users_size();
			LbsMessage::SvAnswer(msg).Write8(n)->Serialize(recv_buf_);
		}

		if (msg.command == LbsMessage::lbsAskPlayerSide) {
			// camera player id
			LbsMessage::SvAnswer(msg).Write8(pov_ + 1)->Serialize(recv_buf_);
		}

		if (msg.command == LbsMessage::lbsAskPlayerInfo || msg.command == LbsMessage::lbsAskPlayerInfo32) {
			auto invalid_player_info = [this]() {
				replay_error_ = "Cannot replay this battle log: player information is missing or invalid.";
				save_converted_log_ = false;
				Stop();
				PublishUiState();
			};
			if (msg.body.empty() || msg.body[0] < 1 || msg.body[0] > 4 || msg.body[0] > log_file_.users_size()) {
				ERROR_LOG(COMMON, "Replay %s: invalid player info (size=%zu player=%d users=%d)",
					log_file_.battle_code().c_str(), msg.body.size(),
					msg.body.empty() ? -1 : int(msg.body[0]), log_file_.users_size());
				invalid_player_info();
				return;
			}
			const bool extended_reply = msg.command == LbsMessage::lbsAskPlayerInfo32;
			int pos = msg.Read8();
			auto user = log_file_.users(pos - 1);
			// The stock receiver has fixed destinations and no length guards.
			// These bounds also keep the complete reply within its 768-byte buffer.
			if (user.user_id().size() > 7 || user.user_name_sjis().size() > 17 || user.game_param().size() > 0x280 ||
				(config::GdxReplayHideName && user.game_param().size() < 33)) {
				ERROR_LOG(COMMON, "Replay %s: invalid player-info field lengths for P%d",
					log_file_.battle_code().c_str(), pos);
				invalid_player_info();
				return;
			}

			if (config::GdxReplayHideName) {
				user.set_user_id("USER0" + std::to_string(pos));
				user.set_user_name_sjis("USER0" + std::to_string(pos));
				auto game_param = user.game_param();
				user.set_game_param(game_param.replace(16, 17,
													   "\x82\x6F\x82\x68\x82\x6B\x82\x6E\x82\x73\x82\x4F\x82" +
														   std::string(1, static_cast<char>(0x4F + pos)) +
														   "\x01\x01\x07"));  // ＰＩＬＯＴ０１~０４
				user.set_battle_count(0);
				user.set_win_count(0);
				user.set_lose_count(0);
			}

			const u32 battles = std::max(0, user.battle_count());
			const u32 wins = std::max(0, user.win_count());
			const u32 losses = std::max(0, user.lose_count());
			const u32 other = u32(std::max<int64_t>(0, int64_t(battles) - wins - losses));
			auto reply = LbsMessage::SvAnswer(msg);
			reply.Write8(pos)
				->WriteString(user.user_id())
				->WriteBytes(user.user_name_sjis().data(), user.user_name_sjis().size())
				->WriteBytes(user.game_param().data(), user.game_param().size())
				->Write16(user.grade())
				->Write16(extended_reply ? std::min(wins, 65535u) : user.win_count())
				->Write16(extended_reply ? std::min(losses, 65535u) : user.lose_count())
				->Write16(0)
				->Write16(extended_reply ? std::min(other, 65535u) : user.battle_count() - user.win_count() - user.lose_count())
				->Write16(0)
				->Write16(user.team())
				->Write16(0);
			if (extended_reply)
				reply.Write32(battles)->Write32(wins)->Write32(losses);
			reply.Serialize(recv_buf_);
		}

		if (msg.command == LbsMessage::lbsAskRuleData) {
			LbsMessage::SvAnswer(msg).WriteBytes(log_file_.rule_bin().data(), log_file_.rule_bin().size())->Serialize(recv_buf_);
		}

		if (msg.command == LbsMessage::lbsAskBattleCode) {
			LbsMessage::SvAnswer(msg).WriteBytes(log_file_.battle_code().data(), log_file_.battle_code().size())->Serialize(recv_buf_);
		}

		if (msg.command == LbsMessage::lbsAskMcsVersion) {
			LbsMessage::SvAnswer(msg).Write8(10)->Serialize(recv_buf_);
		}

		if (msg.command == LbsMessage::lbsAskMcsAddress) {
			LbsMessage::SvAnswer(msg).Write16(4)->Write8(127)->Write8(0)->Write8(0)->Write8(1)->Write16(2)->Write16(3333)->Serialize(
				recv_buf_);
		}

		if (msg.command == LbsMessage::lbsLogout) {
			state_ = State::McsWaitJoin;
		}

		recv_delay_ = 1;
	}
}

// Enqueues the KeyMsg1 batch for the current key_msg_count_ and advances it.
// Sends every player including pov_, because the replay patch disables the
// client's own self-push.
void GdxsvBackendReplay::DeliverKeyMsgBatch() {
	// At the live edge, wait for confirmed input. A neutral batch would make
	// the game simulate an unrecorded frame and permanently desync playback.
	// The game asks once and then only again on its ForceMsg timer (~1 s), so
	// OnSockRead answers the unanswered request as soon as the input lands.
	if (live_mode_ && !takeover_ && log_file_.inputs_size() <= key_msg_count_) {
		live_unanswered_frame_ = key_msg_count_;
		return;
	}

	// While following live, keep input intake on the emulated-frame clock.
	// After a rewind, use ordinary replay delivery: rejecting a buffered
	// request until the next render can stall the game's input pipeline.
	//
	// Steady state only: a skip-render seek runs hundreds of emulator frames
	// inside one UI frame, so capping during catch-up would stall it.
	if (live_mode_ && live_following_ && !takeover_ && !seeking_ && !live_catching_up_ && ctrl_play_speed_ == 0) {
		if (deliver_last_frame_ != next_frames_) {
			deliver_last_frame_ = next_frames_;
			deliver_this_frame_ = 0;
		}

		// Allow a second frame to recover the buffer when the host renders
		// slower than the match, rather than oscillating into 300% recovery.
		const int64_t behind = static_cast<int64_t>(log_file_.inputs_size()) - key_msg_count_;
		const int allowance = (live_buffer_frames_ + kPacingRecoverMargin < behind) ? 2 : 1;
		if (allowance <= deliver_this_frame_) {
			live_unanswered_frame_ = key_msg_count_;
			return;
		}

		++deliver_this_frame_;
	}
	if (!recv_buf_.empty()) {
		// The previous reply hasn't drained yet. One emu.run() can trigger
		// several OnSockRead polls, so a second poll can arrive before the
		// first reply is fully delivered. Skip instead of stacking a second
		// batch on top - the next poll after the bytes drain gets a fresh one.
		return;
	}
	if (MultiPov() && !live_session_) {
		// Hold only the resumed briefing batch. Poll again from OnSockRead so
		// waiting never blocks frames or relies on the game's ForceMsg timer.
		const bool wait = (!seeking_ || multi_pov_speed_burst_) && !takeover_ && !ctrl_pause_ && !pause_menu_opend_ &&
			sync_subframe_ > 3 && IsInBriefing();
		if (!gdxsv_multi_pov_audio_input_ready(key_msg_count_, start_msg_count_, multi_pov_seek_generation_, wait)) return;
	}
	live_unanswered_frame_ = -1;
	gdxsv.maxlag_ = 0;

	if (replayHashLog != nullptr && !takeover_ && key_msg_count_ < log_file_.inputs_size())
		fprintf(replayHashLog, "%d %016llx %u\n", key_msg_count_,
				(unsigned long long)XXH3_64bits(&mem_b[kPlayerWorkOffset], kPlayerWorkSize), kPlayerWorkSize);

	for (int i = 0; i < log_file_.users_size(); ++i) {
		u16 input = 0;
		if (takeover_ && i == pov_) {
			const int delay = config::GdxMinDelay.get();
			takeover_input_buf_.push_back(liveTakeoverMcsInput());
			if (static_cast<int>(takeover_input_buf_.size()) > delay) {
				input = takeover_input_buf_.front();
				takeover_input_buf_.pop_front();
			}
		} else if (key_msg_count_ < log_file_.inputs_size()) {
			const u64 inputs = log_file_.inputs(key_msg_count_);
			input = u16(inputs >> (i * 16));
		}
		auto key_msg = McsMessage::Create(McsMessage::MsgType::KeyMsg1, i);
		key_msg.body[2] = input >> 8 & 0xff;
		key_msg.body[3] = input & 0xff;
		std::copy(key_msg.body.begin(), key_msg.body.end(), std::back_inserter(recv_buf_));
		if (takeover_countdown_ == 0 && !seeking_) {
			gdxsv.key_display_.AppendInput(i, input);
		}
	}

	if (key_msg_count_ < log_file_.inputs_size()) {
		++key_msg_count_;
		sync_subframe_ = 0;

		if (key_msg_count_ == log_file_.inputs_size() && !takeover_) {
			// Live Spectate: hold at the live edge instead of stopping -
			// CheckLiveUpdate() will grow log_file_ as more data arrives,
			// or clear live_mode_ once the battle has ended, at which
			// point this same check naturally falls through to Stop() on
			// a later tick.
			if (!live_mode_) {
				Stop();
			}
		}
	}

	if (!takeover_ && ctrl_play_speed_ < 0) {
		recv_delay_ = -ctrl_play_speed_;
	}
}

void GdxsvBackendReplay::ProcessMcsMessage(const McsMessage& msg) {
	const auto msg_type = msg.Type();

	if (msg_type == McsMessage::MsgType::ConnectionIdMsg) {
		state_ = State::McsInBattle;
	} else if (msg_type == McsMessage::MsgType::IntroMsg) {
		for (int i = 0; i < log_file_.users_size(); ++i) {
			if (i != pov_) {
				auto intro_msg = McsMessage::Create(McsMessage::MsgType::IntroMsg, i);
				std::copy(intro_msg.body.begin(), intro_msg.body.end(), std::back_inserter(recv_buf_));
			}
		}
	} else if (msg_type == McsMessage::MsgType::IntroMsgReturn) {
		for (int i = 0; i < log_file_.users_size(); ++i) {
			if (i != pov_) {
				auto intro_msg = McsMessage::Create(McsMessage::MsgType::IntroMsgReturn, i);
				std::copy(intro_msg.body.begin(), intro_msg.body.end(), std::back_inserter(recv_buf_));
			}
		}
	} else if (msg_type == McsMessage::MsgType::PingMsg) {
		for (int i = 0; i < log_file_.users_size(); ++i) {
			if (i != pov_) {
				auto pong_msg = McsMessage::Create(McsMessage::MsgType::PongMsg, i);
				pong_msg.SetPongTo(pov_);
				pong_msg.PongCount(msg.PingCount());
				std::copy(pong_msg.body.begin(), pong_msg.body.end(), std::back_inserter(recv_buf_));
			}
		}
	} else if (msg_type == McsMessage::MsgType::PongMsg) {
		// do nothing
	} else if (msg_type == McsMessage::MsgType::StartMsg) {
		if (takeover_) {
			ctrl_commands_.emplace_back(ReplayCtrlCommand::RetryTakeover);
			return;
		}

		// Live: playback jumps to the round's start index here, and peers count inputs between rounds
		// differently, so playing on without it can shift the round. The index comes with the recorded
		// peer's round marker, which can trail this StartMsg when the peers wait for each other longer
		// than we trail them. Hold the StartMsg until it arrives, as at the live edge (OnNextFrame).
		if (live_mode_ && log_file_.start_msg_indexes_size() <= start_msg_count_) {
			if (!live_start_msg_pending_)
				NOTICE_LOG(COMMON, "StartMsg held for round %d start", start_msg_count_ + 1);
			live_start_msg_pending_ = true;
			return;
		}

		start_msg_count_++;
		NOTICE_LOG(COMMON, "StartMsg key_msg_count %d", key_msg_count_);

		// 4-player replay: the guests reach this round on their own, so the
		// round change is not a seek. Not while seeking_: a round boundary
		// crossed inside a seek is part of that seek.
		if (multi_pov_host_ && !seeking_) multi_pov_system_move_ = true;

		// 4-player replay: the four screens line up at the first StartMsg, the
		// first playback position they share. Taken at the next frame boundary.
		if (MultiPov() && !multi_pov_start_barrier_done_) {
			multi_pov_start_barrier_done_ = true;
			multi_pov_start_barrier_pending_ = true;
		}

		if (start_msg_count_ - 1 < log_file_.start_msg_indexes_size()) {
			const auto key_msg_count = log_file_.start_msg_indexes(start_msg_count_ - 1);
			key_msg_count_ = log_file_.start_msg_indexes(start_msg_count_ - 1);
			NOTICE_LOG(COMMON, "key_msg_count updates %d -> %d", key_msg_count_, key_msg_count);
			key_msg_count_ = key_msg_count;
		} else if (save_converted_log_) {
			log_file_.add_start_msg_indexes(key_msg_count_);
		}

		const int k_rnd0 = gdxsv.Disk() == 1 ? 0x0c310800 : 0x0c3abf40;
		const auto random_data = gdxsv_ReadMem16(k_rnd0);
		if (start_msg_count_ - 1 < log_file_.start_msg_randoms_size()) {
			// Desync: playback no longer matches the recording, so the rest of the
			// replay would show a battle that never happened. Stop and tell the
			// user instead of aborting.
			const u16 recorded = log_file_.start_msg_randoms(start_msg_count_ - 1) & 0xffffu;
			if (random_data != recorded) {
				ERROR_LOG(COMMON, "Replay desync: round %d start RNG %04x, recorded %04x, key_msg_count %d", start_msg_count_, random_data,
						  recorded, key_msg_count_);
				replay_error_ =
					"Replay desync: round " + std::to_string(start_msg_count_) + " did not start as recorded. Playback stopped.";
				save_converted_log_ = false;
				Stop();
				PublishUiState();
				return;
			}
		} else if (save_converted_log_) {
			log_file_.add_start_msg_randoms(random_data);
		}

		ctrl_commands_.emplace_back(ReplayCtrlCommand::SaveFirstFrame);
		ctrl_commands_.emplace_back(ReplayCtrlCommand::SendStartMsg);
		if (config::GdxReplaySkipMsSelection && !live_session_) {
			BeginLoadingHud();
			ctrl_commands_.emplace_back(ReplayCtrlCommand::SeekToBriefing);
		} else if (live_mode_ && start_msg_count_ == 1 && start_msg_count_ < log_file_.start_msg_indexes_size()) {
			// Connected mid-match and live is already past this round, so jump
			// straight to the current one. The == 1 keeps this to the first
			// round after connecting: live's round N+1 always starts before we
			// finish round N, so it would otherwise fire at every boundary.
			target_round_ = log_file_.start_msg_indexes_size();
			// Catch-up must not run until the jump lands: it would fast-seek
			// through the intervening rounds' StartMsgs, whose queued
			// SaveFirstFrame/SendStartMsg pairs then interleave with
			// SetRound's and trip verify(recv_buf_.empty()).
			live_round_jump_pending_ = true;
			BeginLoadingHud();
			ctrl_commands_.emplace_back(ReplayCtrlCommand::SeekToBriefing);
		}
	} else if (msg_type == McsMessage::MsgType::KeyMsg1 || msg_type == McsMessage::MsgType::ForceMsg) {
		// The game sends ForceMsg when SendKeyMsg() sends nothing.
		// Supplying the next all-player input batch lets a stalled game resume.
		DeliverKeyMsgBatch();
	} else if (msg_type == McsMessage::MsgType::LagControlTestMsg) {
		// do nothing
	} else if (msg_type == McsMessage::MsgType::KeyMsg2) {
		verify(false);
	} else if (msg_type == McsMessage::MsgType::LoadEndMsg) {
		for (int i = 0; i < log_file_.users_size(); ++i) {
			if (i != pov_) {
				auto load_start_msg = McsMessage::Create(McsMessage::MsgType::LoadStartMsg, i);
				std::copy(load_start_msg.body.begin(), load_start_msg.body.end(), std::back_inserter(recv_buf_));
			}
		}
		for (int i = 0; i < log_file_.users_size(); ++i) {
			if (i != pov_) {
				auto load_end_msg = McsMessage::Create(McsMessage::MsgType::LoadEndMsg, i);
				std::copy(load_end_msg.body.begin(), load_end_msg.body.end(), std::back_inserter(recv_buf_));
			}
		}
	} else {
		WARN_LOG(COMMON, "unhandled mcs msg: %s", McsMessage::MsgTypeName(msg_type));
		WARN_LOG(COMMON, "%s", msg.ToHex().c_str());
		verify(false);
	}
}

// Logs older than this were recorded while the emulator itself forced cost 300 to 295;
// newer ones carry it as a game patch when the lobby enables it.
constexpr int kLogFileVersionCostGamePatch = 20261023;

static void WriteLegacyCostPatch(int disk, u16 cost) {
	if (disk == 1) {
		gdxsv_WriteMem16(0x0c1b0fd0, cost);
	}
	if (disk == 2) {
		gdxsv_WriteMem16(0x0c21bfec, cost);
		gdxsv_WriteMem16(0x0c21bff4, cost);
		gdxsv_WriteMem16(0x0c21c034, cost);
	}
}

void GdxsvBackendReplay::ApplyPatch(bool first_time) {
	if (state_ == State::None || state_ == State::End) {
		return;
	}

	// Prevent disconnections while pausing
	const int disk = gdxsv.Disk();
	const int DataStopCounter = disk == 1 ? 0x0c30fdda : 0x0c3ab51a;
	const int FrameStopCounter = disk == 1 ? 0x0c30fddc : 0x0c3ab51c;
	gdxsv_WriteMem16(DataStopCounter, 0);
	gdxsv_WriteMem16(FrameStopCounter, 0);

	// Skip Key MsgPush
	if (gdxsv.Disk() == 1) {
		gdxsv_WriteMem16(0x8c058b7c, 9);
		gdxsv_WriteMem8(0x0c310450, 1);
	}
	if (gdxsv.Disk() == 2) {
		gdxsv_WriteMem16(0x8c045f64, 9);
		gdxsv_WriteMem8(0x0c3abb90, 1);
	}

	if (log_file_.log_file_version() < kLogFileVersionCostGamePatch) {
		WriteLegacyCostPatch(disk, 295);
	}

	// Online Patch
	for (const auto& patch : log_file_.patches()) {
		for (const auto& code : patch.codes()) {
			gdxsv_WriteMem(code.size(), code.address(), code.changed());
		}
	}
}

void GdxsvBackendReplay::RestorePatch() {
	if (gdxsv.Disk() == 1) {
		gdxsv_WriteMem16(0x8c058b7c, 0x410b);
		gdxsv_WriteMem8(0x0c310450, 2);
	}
	if (gdxsv.Disk() == 2) {
		gdxsv_WriteMem16(0x8c045f64, 0x410b);
		gdxsv_WriteMem8(0x0c3abb90, 2);
	}

	if (log_file_.log_file_version() < kLogFileVersionCostGamePatch) {
		WriteLegacyCostPatch(gdxsv.Disk(), 300);
	}

	// Online Patch
	for (const auto& patch : log_file_.patches()) {
		for (const auto& code : patch.codes()) {
			gdxsv_WriteMem(code.size(), code.address(), code.original());
		}
	}
}

void GdxsvBackendReplay::RenderLoadingHud(const UiState& ui) {
	if (!ui.loading || ui.pauseMenuOpen || ui.takeover) {
		return;
	}
	ImguiStyleVar rounding(ImGuiStyleVar_WindowRounding, uiScaled(8.0f));
	ImguiStyleVar border(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImguiStyleVar padding(ImGuiStyleVar_WindowPadding, ScaledVec2(28.0f, 18.0f));
	centerNextWindow();
	ImGui::SetNextWindowSize(ScaledVec2(200.0f, 76.0f));
	ImGui::SetNextWindowBgAlpha(0.82f);
	ImGui::Begin("##gdxsv-replay-loading", nullptr,
				 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
					 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs);
	const char* text = T("Loading...");
	const ImVec2 textSize = ImGui::CalcTextSize(text);
	const ImVec2 avail = ImGui::GetContentRegionAvail();
	ImGui::SetCursorPos(
		ImVec2((avail.x - textSize.x) * 0.5f + ImGui::GetStyle().WindowPadding.x, (avail.y - textSize.y) * 0.5f + ImGui::GetStyle().WindowPadding.y));
	ImGui::TextUnformatted(text);
	ImGui::End();
}

void GdxsvBackendReplay::RenderPauseMenu(const UiState& ui) {
	ImguiStyleVar _(ImGuiStyleVar_WindowRounding, 0);
	ImguiStyleVar _1(ImGuiStyleVar_WindowBorderSize, 0);
	centerNextWindow();
	ImGui::SetNextWindowSize(ScaledVec2(320, 0));
	ImGui::SetNextWindowBgAlpha(0.9f);

	ImGuiWindowFlags window_flags =
		ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize |
		ImGuiWindowFlags_NoSavedSettings;
	if (ui.takeoverCountdown > 0) {
		window_flags |= ImGuiWindowFlags_NoNav;
	}
	ImGui::Begin("##gdxsv-replay-pause", NULL, window_flags);

	if (ui.takeoverCountdown > 0) {
		ImGui::SetNextFrameWantCaptureKeyboard(false);
		const u16 current_input = liveTakeoverMcsInput();
		// Require a fresh START press to retry once the countdown finishes.
		if (current_input & McsKeyCode::START)
			ctrl_input_release_pending_ = true;
		const u16 matching_input = current_input & ~McsKeyCode::START;
		ui_commands_.emplace_back(ReplayCtrlCommand::TakeoverInput, matching_input);
		RenderTakeoverCountdown(ui, matching_input);
		ImGui::End();
		return;
	}

	if (ui.takeover) {
		if (ImGui::Button((std::string(ICON_FA_ROTATE_LEFT "  ") + T("Retry Takeover")).c_str(), ScaledVec2(300, 40))) {
			ui_commands_.emplace_back(ReplayCtrlCommand::RetryTakeover);
		}
		if (ImGui::Button((std::string(ICON_FA_BACKWARD "  ") + T("Back to Pause Menu")).c_str(), ScaledVec2(300, 40))) {
			ui_commands_.emplace_back(ReplayCtrlCommand::ReturnToReplay);
		}
	} else {
		// Not in live: takeover disables the pacing trim, the sync barrier, the
		// intake cap and the starve guard. Not in a 4-player replay: the guests
		// play the recording.
		if (!ui.liveMode && !ui.multiPovHost) {
			// The POV player is taken over from their own view, which the god's eye view does not show.
			const bool gods_eye = gdxsv_camera_gods_eye();
			ImGui::BeginDisabled(!ui.inGame || gods_eye);
			if (ImGui::Button((std::string(ICON_FA_GAMEPAD "  ") + T("Take Over")).c_str(), ScaledVec2(300, 40))) {
				ui_commands_.emplace_back(ReplayCtrlCommand::TakeOver);
			}
			ImGui::EndDisabled();
			if (gods_eye && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
				ImGui::SetTooltip("%s", T("Switch the POV to the player to take over"));
		}

		// Round and POV rows, with one label column: five columns of round buttons (wrapping past 5), and the POV buttons
		// over four columns with their gear in the fifth, where this game has the god's eye view. A four-screen replay
		// shows the players' own views.
		const bool pov_row = !ui.multiPovHost && gdxsv_camera_available();
		const ImGuiStyle& style = ImGui::GetStyle();
		const float labelWidth = std::max(ImGui::CalcTextSize(T("Round")).x, pov_row ? ImGui::CalcTextSize(T("POV")).x : 0.0f);
		const float buttonHeight = uiScaled(40.0f);
		const float cellsX = ImGui::GetCursorPosX() + labelWidth + style.ItemSpacing.x;
		const float cell = (uiScaled(300.0f) - labelWidth - style.ItemSpacing.x * 5) / 5;
		if (ui.canChangeRound || pov_row) ImGui::Separator();
		if (ui.canChangeRound) {
			const int totalRounds = ui.roundCount;
			const float initialY = ImGui::GetCursorPosY();

			ImGui::SetCursorPosY(initialY + (buttonHeight - ImGui::GetFontSize()) * 0.5f);
			ImGui::TextUnformatted(T("Round"));

			for (int i = 1; i <= totalRounds; i++) {
				const int k = i - 1;
				ImGui::SetCursorPos(ImVec2(cellsX + (k % 5) * (cell + style.ItemSpacing.x), initialY + (k / 5) * (buttonHeight + style.ItemSpacing.y)));
				char label[16];
				snprintf(label, sizeof(label), "%d", i);

				bool is_current = (i == ui.currentRound);
				if (is_current) {
					ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
				}

				if (ImGui::Button(label, ImVec2(cell, buttonHeight))) {
					// A round the viewer picked, unlike the automatic jump on
					// connect, which must keep following.
					ui_commands_.emplace_back(ReplayCtrlCommand::SetRound, i);
					SDL_ShowCursor(SDL_ENABLE);
				}

				if (ImGui::IsItemHovered()) {
					ImGui::BeginTooltip();
					if (ui.startAt != 0 && i - 1 < ui.roundCount) {
						const int roundStart = ui.rounds[i - 1].startFrame;
						const int roundEnd = ui.rounds[i - 1].endFrame;
						const double inputSeconds = ui.inputSeconds;
						const int startSeconds = static_cast<int>(std::llround(roundStart * inputSeconds));
						const int endSeconds = static_cast<int>(std::llround(roundEnd * inputSeconds));
						const std::string startClock = formatLocalClock(static_cast<time_t>(ui.startAt + startSeconds));
						const std::string endClock = formatLocalClock(static_cast<time_t>(ui.startAt + endSeconds));
						if (!startClock.empty() && !endClock.empty()) {
							ImGui::Text(T("Estimated Time: %s ~ %s"), startClock.c_str(), endClock.c_str());
							ImGui::Separator();
						}
					}
					if (ui.rounds[i - 1].hasResult) {
						const auto& rd = ui.rounds[i - 1];
						if (rd.winTeam == 1) {
							ImGui::TextColored(ImVec4(.42f, .79f, .99f, 1), "%s", strprintf(GdxsvLanguage::gdxT("%s Wins"), GdxsvLanguage::gdxT("Federation")).c_str());
						} else if (rd.winTeam == 2) {
							ImGui::TextColored(ImVec4(.97f, .23f, .35f, 1), "%s", strprintf(GdxsvLanguage::gdxT("%s Wins"), GdxsvLanguage::gdxT("Zeon")).c_str());
						} else if (rd.winTeam == gdxsv_round_counters::kDraw) {
							ImGui::TextUnformatted(GdxsvLanguage::gdxT("Draw"));
						} else {
							ImGui::TextDisabled("  -  ");
						}

						if (rd.usedMsCount > 0) {
							std::string renpo_ms, zeon_ms;
							for (int j = 0; j < rd.usedMsCount; ++j) {
								if (j >= ui.userCount) break;
								int ms_id = rd.usedMs[j];
								const char* ms_name = GdxsvLanguage::GetMSName(ms_id - 1);
								std::string name = (ms_name && strlen(ms_name) > 0 ? ms_name : T("Unknown"));

								if (ui.userTeams[j] == 1) {
									if (!renpo_ms.empty()) renpo_ms += " ";
									renpo_ms += name;
								} else if (ui.userTeams[j] == 2) {
									if (!zeon_ms.empty()) zeon_ms += " ";
									zeon_ms += name;
								}
							}
							if (!renpo_ms.empty() && !zeon_ms.empty()) {
								ImGui::Text("%s vs %s", renpo_ms.c_str(), zeon_ms.c_str());
							} else if (!renpo_ms.empty() || !zeon_ms.empty()) {
								ImGui::Text("%s%s", renpo_ms.c_str(), zeon_ms.c_str());
							}
						}
					} else {
						ImGui::TextDisabled("  -  ");
					}
					ImGui::EndTooltip();
				}

				if (is_current) {
					ImGui::PopStyleColor();
				}
			}
		}
		if (pov_row) {
			const float rowY = ImGui::GetCursorPosY();
			ImGui::SetCursorPosY(rowY + (buttonHeight - ImGui::GetFontSize()) * 0.5f);
			ImGui::TextUnformatted(T("POV"));
			ImGui::SetCursorPos(ImVec2(cellsX, rowY));
			if (gdxsv_camera_render_pov_row(pov_, cell, buttonHeight)) ui_commands_.emplace_back(ReplayCtrlCommand::StepFrameInMenu);
		}

		ImGui::Separator();

		// The POV player's cockpit HP and inputs: the god's eye view shows neither. Disabled, not hidden, so the menu
		// keeps its place and the choices come back with the player's POV.
		const bool playerPov = !gdxsv_camera_gods_eye();
		ImGui::BeginGroup();
		ImGui::BeginDisabled(!playerPov);
		OptionCheckbox(T("Show Ally HP"), config::GdxReplayShowAllyHP, T("Hack the total HP field to display Ally HP"));

		// Key Display and Skip MS Selection do nothing during Live Spectate, so
		// they are not offered there rather than sitting inert.
		if (!ui.liveMode) OptionCheckbox(T("Key Display"), config::GdxReplayKeyDisplay, T("Display controller inputs"));
		ImGui::EndDisabled();
		ImGui::EndGroup();
		if (!playerPov && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip(T("Not shown in %s"), T(gdxsv_camera_pov_mode_label(gdxsv_camera_pov_mode())));
		if (!ui.liveMode) {
			OptionCheckbox(T("Skip MS Selection"), config::GdxReplaySkipMsSelection,
						   T("Fast-forward through the mobile suit selection screen"));
		}

		ImGui::Separator();

		if (ImGui::Button((std::string(ICON_FA_PLAY "  ") + T("Resume Playback")).c_str(), ScaledVec2(300, 40))) {
			ui_commands_.emplace_back(ReplayCtrlCommand::ResumePlayback);
			ctrl_input_release_pending_ = true;
			SDL_ShowCursor(SDL_ENABLE);
		}
		if (ImGui::Button((std::string(ICON_FA_DOOR_OPEN "  ") + T("Exit Replay")).c_str(), ScaledVec2(300, 40))) {
			ui_commands_.emplace_back(ReplayCtrlCommand::ExitReplay);
		}
	}

	ImGui::End();
}

void GdxsvBackendReplay::RenderTakeoverCountdown(const UiState& ui, u16 current_input) {
	float progress = 1.0f - (float)ui.takeoverCountdown / 60.0f;
	float radius = 30.0f * ImGui::GetIO().FontGlobalScale;

	ImGui::Dummy(ScaledVec2(0, 10));
	ImGui::Dummy(ScaledVec2(0, radius * 2));

	ImVec2 pie_center = ImGui::GetWindowPos();
	pie_center.x += ImGui::GetWindowSize().x * 0.5f;
	pie_center.y += ImGui::GetCursorPosY() - radius - ImGui::GetStyle().ItemSpacing.y;

	ImDrawList* draw_list = ImGui::GetWindowDrawList();

	// Background circle
	draw_list->AddCircleFilled(pie_center, radius, IM_COL32(255, 255, 255, 40), 30);

	// Pie fill
	float start_angle = -IM_PI * 0.5f;
	float end_angle = start_angle + progress * IM_PI * 2.0f;
	if (progress > 0.0f) {
		draw_list->PathLineTo(pie_center);
		draw_list->PathArcTo(pie_center, radius, start_angle, end_angle, 30);
		draw_list->PathLineTo(pie_center);
		draw_list->PathFillConvex(IM_COL32(255, 255, 255, 200));
	}

	// "Get Ready!" text
	ImGui::Dummy(ScaledVec2(0, 5));
	{
		auto w = ImGui::GetWindowSize().x;
		const char* text = T("Get Ready!");
		auto tw = ImGui::CalcTextSize(text).x;
		ImGui::SetCursorPosX((w - tw) * 0.5f);
		ImGui::TextUnformatted(text);
	}
	ImGui::Dummy(ScaledVec2(0, 10));
	ImGui::Separator();
	drawTakeoverInput(ui.takeoverTargetInput, current_input);
	ImGui::Dummy(ScaledVec2(0, 8));
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextDisabled("%s", T("Matching is optional. During Takeover, press START to retry."));
	ImGui::PopTextWrapPos();
}

void GdxsvBackendReplay::GetRoundReplayBounds(int& roundStart, int& roundEnd, int& totalRounds) const {
	if (log_file_.start_msg_indexes_size() == 0) {
		roundStart = 0;
		roundEnd = log_file_.inputs_size();
		totalRounds = 0;
		return;
	}

	totalRounds = log_file_.start_msg_indexes_size();
	int round = start_msg_count_;
	if (round < 1) round = 1;
	if (round > totalRounds) round = totalRounds;

	roundStart = log_file_.start_msg_indexes(round - 1);
	if (round < totalRounds) {
		roundEnd = log_file_.start_msg_indexes(round);
	} else {
		roundEnd = log_file_.inputs_size();
	}
}

void GdxsvBackendReplay::GetControlTimelineBounds(int& timelineStart, int& timelineEnd, int& totalRounds) const {
	GetRoundReplayBounds(timelineStart, timelineEnd, totalRounds);

	// Live never skips MS selection, so trimming the timeline to the briefing
	// would leave the scrubber disagreeing with what is on screen.
	if (config::GdxReplaySkipMsSelection && !live_session_ && briefing_start_frame_ > timelineStart &&
		briefing_start_frame_ < timelineEnd && briefing_start_frame_round_ == start_msg_count_) {
		timelineStart = briefing_start_frame_;
	}
}

const char* GdxsvBackendReplay::SpeedText(int speed) {
	switch (speed) {
		case -2: return "33%";
		case -1: return "50%";
		case  0: return "100%";
		case  1: return "200%";
		case  2: return "300%";
		default: return "100%";
	}
}

void GdxsvBackendReplay::UpdateControlBarVisibility(const UiState& ui) {
	if (ui.state < State::McsInBattle) return;
	if (ui.takeover) return;

	ImGuiIO& io = ImGui::GetIO();

	// Map analog stick to d-pad (same as OnMainUiLoop) so stick input triggers visibility
	u32 cur_kcode = mapleInputState[0].kcode;
	auto axes = mapleInputState[0].fullAxes;
	if ((axes[0] >> 8) + 128 <= 128 - 0x20) cur_kcode &= ~DC_DPAD_LEFT;
	if ((axes[0] >> 8) + 128 >= 128 + 0x20) cur_kcode &= ~DC_DPAD_RIGHT;
	if ((axes[1] >> 8) + 128 <= 128 - 0x20) cur_kcode &= ~DC_DPAD_UP;
	if ((axes[1] >> 8) + 128 >= 128 + 0x20) cur_kcode &= ~DC_DPAD_DOWN;
	// The god's eye view's camera buttons do not bring up the bar: the d-pad when it steers the view, B, X and Y always.
	if (ui.inGame && gdxsv_camera_dpad_steers()) cur_kcode |= DC_DPAD_UP | DC_DPAD_DOWN | DC_DPAD_LEFT | DC_DPAD_RIGHT;
	if (ui.inGame && gdxsv_camera_gods_eye()) cur_kcode |= DC_BTN_B | DC_BTN_X | DC_BTN_Y;
	bool holding_lr = (~cur_kcode & DC_DPAD_LEFT) || (~cur_kcode & DC_DPAD_RIGHT);
	if (cur_kcode != ctrl_bar_prev_kcode_ || holding_lr) {
		ctrl_bar_idle_timer_ = 3.0f;
	}
	ctrl_bar_prev_kcode_ = cur_kcode;

	if (io.MousePos.x >= 0.0f && io.MousePos.y >= 0.0f && io.MousePos.x <= io.DisplaySize.x && io.MousePos.y <= io.DisplaySize.y) {
		const bool hasPrevMouse = ctrl_bar_prev_mouse_x_ >= 0.0f && ctrl_bar_prev_mouse_y_ >= 0.0f;
		const float dx = io.MousePos.x - ctrl_bar_prev_mouse_x_;
		const float dy = io.MousePos.y - ctrl_bar_prev_mouse_y_;
		const bool mouseMoved = hasPrevMouse && dx * dx + dy * dy > 1.0f;
		if ((mouseMoved && io.MousePos.y >= io.DisplaySize.y - uiScaled(96.0f)) || ctrl_bar_dragging_) {
			ctrl_bar_idle_timer_ = 3.0f;
		}
		ctrl_bar_prev_mouse_x_ = io.MousePos.x;
		ctrl_bar_prev_mouse_y_ = io.MousePos.y;
	}

	float dt = io.DeltaTime;
	ctrl_bar_idle_timer_ = std::max(0.0f, ctrl_bar_idle_timer_ - dt);

	// The bar only shows for a few seconds, so refresh the viewer count as it
	// appears rather than whenever the interval happens to come round.
	const bool visible_now = 0.001f < ctrl_bar_visibility_;
	if (visible_now && !ctrl_bar_was_visible_) {
		live_viewers_stale_ = true;
	}
	ctrl_bar_was_visible_ = visible_now;

	constexpr float fadeSpeed = 4.0f;
	if (ctrl_bar_idle_timer_ > 0.0f) {
		ctrl_bar_visibility_ = std::min(1.0f, ctrl_bar_visibility_ + dt * fadeSpeed);
	} else {
		ctrl_bar_visibility_ = std::max(0.0f, ctrl_bar_visibility_ - dt * fadeSpeed);
	}
}

void GdxsvBackendReplay::RenderControlBar(const UiState& ui) {
	if (ui.state < State::McsInBattle) return;
	if (ui.takeover) return;
	if (ctrl_bar_visibility_ <= 0.001f) return;

	const float alpha = ctrl_bar_visibility_;
	const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
	if (displaySize.x <= 0 || displaySize.y <= 0) return;

	// Bar dimensions
	const float barH = uiScaled(36.0f);
	const float rounding = uiScaled(8.0f);
	const float pad = uiScaled(8.0f);

	// Live Spectate puts a Live pill to the left of the bar, as its own rounded
	// rect, so the two read as separate controls.
	const float liveGap = uiScaled(8.0f);
	const float liveDotR = uiScaled(4.0f);
	const float liveW = ui.liveMode ? (pad + liveDotR * 2.0f + pad * 0.75f + ImGui::CalcTextSize(T("Live")).x + pad) : 0.0f;

	// Viewer count on the right, so the bar sits centred between two pills
	// rather than being pushed off-centre by the Live one.
	live_viewers_ = ui.liveMode ? gdxsv_live_viewer_count(ui.battleCode, live_viewers_stale_) : 0;
	live_viewers_stale_ = false;
	char viewersProbe[32] = {};
	snprintf(viewersProbe, sizeof(viewersProbe), ICON_FA_EYE " %d", live_viewers_);
	const float viewersW = ui.liveMode ? (pad + ImGui::CalcTextSize(viewersProbe).x + pad) : 0.0f;

	const float sideW = ui.liveMode ? (liveW + liveGap + viewersW + liveGap) : 0.0f;
	const float barW = displaySize.x * 0.85f - sideW;
	const float totalW = barW + sideW;
	const float totalX = (displaySize.x - totalW) * 0.5f;
	const float liveX = totalX;
	const float barX = totalX + (ui.liveMode ? liveW + liveGap : 0.0f);
	const float viewersX = barX + barW + liveGap;
	const float barY = displaySize.y - barH - uiScaled(20.0f);

	// Create a transparent overlay window. The drawn progress track has an invisible hit target for dragging.
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
	ImGui::SetNextWindowPos(ImVec2(totalX, barY));
	ImGui::SetNextWindowSize(ImVec2(totalW, barH));
	ImGui::SetNextWindowBgAlpha(0.0f);
	ImGui::Begin("##gdxsv-replay-ctrlbar", nullptr,
				 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
				 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoFocusOnAppearing |
				 ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav);

	ImDrawList* dl = ImGui::GetWindowDrawList();

	// Background rounded rect
	const ImU32 bgCol = IM_COL32(0, 0, 0, (int)(180 * alpha));
	dl->AddRectFilled(ImVec2(barX, barY), ImVec2(barX + barW, barY + barH), bgCol, rounding);

	// Decay flash timers
	float dt = ImGui::GetIO().DeltaTime;
	flash_left_ = std::max(0.0f, flash_left_ - dt);
	flash_right_ = std::max(0.0f, flash_right_ - dt);
	flash_up_ = std::max(0.0f, flash_up_ - dt);
	flash_down_ = std::max(0.0f, flash_down_ - dt);

	// Color helpers
	const ImU32 textCol = IM_COL32(255, 255, 255, (int)(255 * alpha));
	auto flashCol = [&](float flash) -> ImU32 {
		float t = flash / 0.3f; // 1.0 -> 0.0
		int brightness = 80 + (int)(175 * t);
		return IM_COL32(255, 255, 255, (int)(brightness * alpha));
	};
	const ImU32 disabledCol = IM_COL32(120, 120, 120, (int)(120 * alpha));

	auto iconButton = [&](const char* id, ImVec2 center, ImVec2 hitSize, bool enabled) -> bool {
		ImGui::SetCursorScreenPos(center - hitSize * 0.5f);
		ImGui::InvisibleButton(id, hitSize);
		if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
			ctrl_bar_idle_timer_ = 3.0f;
		}
		return enabled && ImGui::IsItemClicked(ImGuiMouseButton_Left);
	};

	// Draw above the bar without clipping to its window or taking mouse focus.
	auto hoverOverlay = [&](const std::string& text, float anchorX) {
		ctrl_bar_idle_timer_ = 3.0f;
		const ImVec2 padding = ScaledVec2(8.0f, 5.0f);
		const float wrapWidth = std::max(1.0f, displaySize.x - pad * 2.0f - padding.x * 2.0f);
		const ImVec2 size = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrapWidth) + padding * 2.0f;
		const float x = std::clamp(anchorX - size.x * 0.5f, pad, std::max(pad, displaySize.x - pad - size.x));
		const float y = std::max(pad, barY - uiScaled(8.0f) - size.y);
		const ImVec2 pos(x, y);
		ImDrawList* overlay = ImGui::GetForegroundDrawList();
		overlay->AddRectFilled(pos, pos + size, IM_COL32(20, 20, 20, (int)(235 * alpha)), uiScaled(4.0f));
		overlay->AddText(ImGui::GetFont(), ImGui::GetFontSize(), pos + padding, textCol, text.c_str(), nullptr, wrapWidth);
	};
	auto controlTooltip = [&](const char* label, const char* button = nullptr, const char* detail = nullptr) {
		if (!ImGui::IsItemHovered() && !ImGui::IsItemActive()) return;
		std::string text = label;
		if (button != nullptr) text += std::string(" (") + button + ")";
		if (detail != nullptr) text += std::string("\n") + detail;
		hoverOverlay(text, (ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f);
	};

	// Live pill: a dot and the word Live, red while chasing the live edge and
	// grey once the viewer has moved somewhere else. Clicking it resumes the
	// chase - the catch-up seek does the actual travelling.
	if (ui.liveMode) {
		dl->AddRectFilled(ImVec2(liveX, barY), ImVec2(liveX + liveW, barY + barH), bgCol, rounding);

		const ImU32 liveOn = IM_COL32(255, 60, 60, (int)(255 * alpha));
		const ImU32 liveOff = IM_COL32(150, 150, 150, (int)(200 * alpha));
		const ImU32 dotCol = ui.liveAtEdge ? liveOn : liveOff;

		const float dotX = liveX + pad + liveDotR;
		dl->AddCircleFilled(ImVec2(dotX, barY + barH * 0.5f), liveDotR, dotCol);

		const ImVec2 liveTextSize = ImGui::CalcTextSize(T("Live"));
		dl->AddText(ImVec2(dotX + liveDotR + pad * 0.75f, barY + (barH - liveTextSize.y) * 0.5f),
					ui.liveAtEdge ? textCol : liveOff, T("Live"));

		if (iconButton("##gdxsv-live", ImVec2(liveX + liveW * 0.5f, barY + barH * 0.5f), ImVec2(liveW, barH), !ui.liveAtEdge)) {
			ui_commands_.emplace_back(ReplayCtrlCommand::FollowLive);
		}
		if (!ui.liveAtEdge)
			controlTooltip(T("Skip ahead to live"));
	}

	// Viewer count on the right, balancing the Live pill on the left.
	if (ui.liveMode && 0 < viewersW) {
		dl->AddRectFilled(ImVec2(viewersX, barY), ImVec2(viewersX + viewersW, barY + barH), bgCol, rounding);
		char viewersTxt[32] = {};
		snprintf(viewersTxt, sizeof(viewersTxt), ICON_FA_EYE " %d", live_viewers_);
		const ImVec2 vSize = ImGui::CalcTextSize(viewersTxt);
		dl->AddText(ImVec2(viewersX + (viewersW - vSize.x) * 0.5f, barY + (barH - vSize.y) * 0.5f), textCol, viewersTxt);
		iconButton("##gdxsv-viewers", ImVec2(viewersX + viewersW * 0.5f, barY + barH * 0.5f), ImVec2(viewersW, barH), false);
		char viewersHint[64];
		snprintf(viewersHint, sizeof(viewersHint), T("%d watching now"), live_viewers_);
		controlTooltip(viewersHint);
	}

	// Layout positions
	float cx = barX + pad;
	const float cy = barY + barH * 0.5f;

	// --- Left: Play/Pause icon + Up/Down guide + speed + Left/Right guide ---
	const char* stateIcon = ui.paused ? ICON_FA_PLAY : ICON_FA_PAUSE;
	ImVec2 iconSize = ImGui::CalcTextSize(stateIcon);
	// Fixed, non-overlapping hit slots keep both the icons and hover targets stable.
	float iconSlotW = std::max({ImGui::CalcTextSize(ICON_FA_PLAY).x, ImGui::CalcTextSize(ICON_FA_PAUSE).x, uiScaled(20.0f)});
	float iconOfs = (iconSlotW - iconSize.x) * 0.5f;
	const ImVec2 stateIconPos(cx + iconOfs, cy - iconSize.y * 0.5f);
	dl->AddText(stateIconPos, textCol, stateIcon);
	if (iconButton("##gdxsv-play-pause", ImVec2(cx + iconSlotW * 0.5f, cy), ImVec2(iconSlotW, barH), true)) {
		ui_commands_.emplace_back(ReplayCtrlCommand::TogglePause);
	}
	controlTooltip(T(ui.paused ? "Play" : "Pause"), "A");
	cx += iconSlotW + uiScaled(6.0f);

	// Up/Down guide icons (for speed control)
	ImVec2 udSize = ImGui::CalcTextSize(ICON_FA_ANGLE_UP);
	const float udSlotW = std::max(udSize.x, uiScaled(20.0f));
	const bool canSpeedUp = ui.playSpeed < ReplayMaxSpeed;
	const bool canSpeedDown = ui.playSpeed > -2;
	const ImVec2 upCenter(cx + udSlotW * 0.5f, barY + barH * 0.25f);
	const ImVec2 downCenter(cx + udSlotW * 0.5f, barY + barH * 0.75f);
	const ImVec2 upPos = upCenter - udSize * 0.5f;
	const ImVec2 downPos = downCenter - udSize * 0.5f;
	dl->AddText(upPos, (canSpeedUp || flash_up_ > 0.0f) ? flashCol(flash_up_) : disabledCol, ICON_FA_ANGLE_UP);
	dl->AddText(downPos, (canSpeedDown || flash_down_ > 0.0f) ? flashCol(flash_down_) : disabledCol, ICON_FA_ANGLE_DOWN);
	if (iconButton("##gdxsv-speed-up", upCenter, ImVec2(udSlotW, barH * 0.5f), canSpeedUp)) {
		ui_commands_.emplace_back(ReplayCtrlCommand::NextSpeed, 1);
		flash_up_ = 0.3f;
	}
	controlTooltip((std::string(ICON_FA_ARROW_UP " ") + T("Speed")).c_str(), T("D-pad Up"));
	if (iconButton("##gdxsv-speed-down", downCenter, ImVec2(udSlotW, barH * 0.5f), canSpeedDown)) {
		ui_commands_.emplace_back(ReplayCtrlCommand::NextSpeed, -1);
		flash_down_ = 0.3f;
	}
	controlTooltip((std::string(ICON_FA_ARROW_DOWN " ") + T("Speed")).c_str(), T("D-pad Down"));
	cx += udSlotW + uiScaled(4.0f);

	const char* speedTxt = SpeedText(ui.playSpeed);
	ImVec2 speedSize = ImGui::CalcTextSize(speedTxt);
	dl->AddText(ImVec2(cx, cy - speedSize.y * 0.5f), textCol, speedTxt);
	iconButton("##gdxsv-current-speed", ImVec2(cx + speedSize.x * 0.5f, cy), ImVec2(speedSize.x, barH), false);
	controlTooltip(T("Current speed"));
	cx += speedSize.x + uiScaled(10.0f);

	// Left/Right guide icons (for seek/step) - placed next to each other
	ImVec2 lrSize = ImGui::CalcTextSize(ICON_FA_ANGLE_LEFT);
	const float lrSlotW = std::max(lrSize.x, uiScaled(20.0f));
	const ImVec2 leftCenter(cx + lrSlotW * 0.5f, cy);
	const ImVec2 leftPos = leftCenter - lrSize * 0.5f;
	char backwardLabel[64], forwardLabel[64], seekDetail[128];
	if (ui.paused) {
		snprintf(backwardLabel, sizeof(backwardLabel), "%s", T("- 1 frame"));
		snprintf(forwardLabel, sizeof(forwardLabel), "%s", T("+ 1 frame"));
	} else {
		snprintf(backwardLabel, sizeof(backwardLabel), T("- %.0fs"), ReplaySeekFrames / 59.94);
		snprintf(forwardLabel, sizeof(forwardLabel), T("+ %.0fs"), ReplaySeekFrames / 59.94);
	}
	snprintf(seekDetail, sizeof(seekDetail), T("%d frames; hold D-pad to repeat"), ReplaySeekFrames);
	dl->AddText(leftPos, flashCol(flash_left_), ICON_FA_ANGLE_LEFT);
	if (iconButton("##gdxsv-prev", leftCenter, ImVec2(lrSlotW, barH), true)) {
		ui_commands_.emplace_back(ui.paused ? ReplayCtrlCommand::StepFrameBackward : ReplayCtrlCommand::SeekBackward);
		flash_left_ = 0.3f;
	}
	controlTooltip(backwardLabel, T("D-pad Left"), ui.paused ? T("Hold D-pad to repeat") : seekDetail);
	cx += lrSlotW + uiScaled(2.0f);
	const ImVec2 rightCenter(cx + lrSlotW * 0.5f, cy);
	const ImVec2 rightPos = rightCenter - lrSize * 0.5f;
	dl->AddText(rightPos, flashCol(flash_right_), ICON_FA_ANGLE_RIGHT);
	if (iconButton("##gdxsv-next", rightCenter, ImVec2(lrSlotW, barH), true)) {
		ui_commands_.emplace_back(ui.paused ? ReplayCtrlCommand::StepFrame : ReplayCtrlCommand::SeekForward);
		flash_right_ = 0.3f;
	}
	controlTooltip(forwardLabel, T("D-pad Right"), ui.paused ? T("Hold D-pad to repeat") : seekDetail);
	cx += lrSlotW + uiScaled(6.0f);

	// --- Right: Round/Frame info ---
	const int timelineStart = ui.timelineStart;
	const int timelineEnd = ui.timelineEnd;
	const int totalRounds = ui.roundCount;

	const int timelineLen = timelineEnd - timelineStart;
	const int displayFrame = ctrl_bar_drag_target_frame_ >= 0 ? ctrl_bar_drag_target_frame_ : ui.playbackFrame;
	const int displayPosInTimeline = displayFrame - timelineStart;

	char rbuf[128];
	if (totalRounds > 0) {
		snprintf(rbuf, sizeof(rbuf), T("Round %d/%d  %d/%d fr"), ui.currentRound, totalRounds, displayFrame, ui.inputCount);
	} else {
		snprintf(rbuf, sizeof(rbuf), "%d/%d fr", displayFrame, ui.inputCount);
	}

	ImVec2 rSize = ImGui::CalcTextSize(rbuf);
	const float rightTotalW = rSize.x + pad;
	float rx = barX + barW - rightTotalW;
	dl->AddText(ImVec2(rx, cy - rSize.y * 0.5f), textCol, rbuf);

	// --- Center: Progress bar ---
	const float progX0 = cx;
	const float progX1 = rx - uiScaled(10.0f);
	const float progH = uiScaled(6.0f);
	const float progY0 = cy - progH * 0.5f;
	const float progY1 = cy + progH * 0.5f;

	if (progX1 > progX0 + uiScaled(20.0f)) {
		const float progW = progX1 - progX0;
		auto frameFromProgressX = [&](float x) -> int {
			return ui.FrameAtProgress((x - progX0) / progW);
		};

		const float hitH = uiScaled(24.0f);
		ImGui::SetCursorScreenPos(ImVec2(progX0, cy - hitH * 0.5f));
		ImGui::InvisibleButton("##gdxsv-replay-progress-slider", ImVec2(progW, hitH));
		if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
			ctrl_bar_idle_timer_ = 3.0f;
			char targetFrame[64];
			snprintf(targetFrame, sizeof(targetFrame), T("Frame %d"), frameFromProgressX(ImGui::GetIO().MousePos.x));
			hoverOverlay(targetFrame, std::clamp(ImGui::GetIO().MousePos.x, progX0, progX1));
		}
		if (ImGui::IsItemActivated() || ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
			ctrl_bar_dragging_ = true;
			ctrl_bar_drag_target_frame_ = frameFromProgressX(ImGui::GetIO().MousePos.x);
		}

		if (ctrl_bar_dragging_ && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
			ctrl_bar_drag_target_frame_ = frameFromProgressX(ImGui::GetIO().MousePos.x);
			ctrl_bar_idle_timer_ = 3.0f;
		}

		if (ctrl_bar_dragging_ && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
			// Re-evaluate on release: more live inputs may have arrived since
			// the previous drag frame. Follow the moving edge, not its old index.
			ctrl_bar_drag_target_frame_ = frameFromProgressX(ImGui::GetIO().MousePos.x);
			if (ui.IsLiveSeekTarget(ctrl_bar_drag_target_frame_)) {
				ui_commands_.emplace_back(ReplayCtrlCommand::FollowLive);
				ctrl_bar_drag_target_frame_ = -1;
			} else if (ctrl_bar_drag_target_frame_ != ui.playbackFrame) {
				// Going somewhere on purpose stops the chase, or the catch-up
				// would drag the viewer straight back to the live edge.
				ui_commands_.emplace_back(ReplayCtrlCommand::JumpToKeyMsg, ctrl_bar_drag_target_frame_);
			} else {
				ctrl_bar_drag_target_frame_ = -1;
			}
			ctrl_bar_dragging_ = false;
		}

		// Track background
		const ImU32 trackCol = IM_COL32(80, 80, 80, (int)(180 * alpha));
		dl->AddRectFilled(ImVec2(progX0, progY0), ImVec2(progX1, progY1), trackCol, progH * 0.5f);

		// Fill
		float progress = (timelineLen > 0) ? std::clamp((float)displayPosInTimeline / (float)timelineLen, 0.0f, 1.0f) : 0.0f;
		float fillX = progX0 + (progX1 - progX0) * progress;
		const ImU32 fillCol = IM_COL32(60, 130, 230, (int)(220 * alpha));
		dl->AddRectFilled(ImVec2(progX0, progY0), ImVec2(fillX, progY1), fillCol, progH * 0.5f);

		// Playhead dot
		const float dotR = uiScaled(5.0f);
		const ImU32 dotCol = IM_COL32(255, 255, 255, (int)(240 * alpha));
		dl->AddCircleFilled(ImVec2(fillX, cy), dotR, dotCol);
	}

	ImGui::End();
	ImGui::PopStyleVar(3);
}
