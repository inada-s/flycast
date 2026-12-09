#include "gdxsv_gui_settings.h"

#include "gdxsv.h"
#include "gdxsv_config.h"
#include "gdxsv_emu_hooks.h"
#include "gdxsv_network.h"
#include "gdxsv_custom_texture_update.h"
#include "hw/maple/maple_if.h"
#include "imgui.h"
#include "imgui_stdlib.h"
#include "libs.h"
#include "oslib/i18n.h"
#include "oslib/resources.h"
#include "ui/gui_util.h"

using namespace i18n;

// ui/settings_general.cpp. Not including ui/settings.h: its header() clashes with ours.
void manageSinglePath(const char* label, const char* popupName, config::Option<std::string, false>& pathOption,
					  const char* helpText);

inline static void header(const char* title) {
	ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.f, 0.5f));	// Left
	ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f);
	ImGui::BeginDisabled();
	ImGui::ButtonEx(title, ImVec2(-1, 0));
	ImGui::EndDisabled();
	ImGui::PopStyleVar();
	ImGui::PopStyleVar();
}

void gdxsv_emu_settings_replay_folder() {
	manageSinglePath(T("Replay Folder"), T("Select the replay folder"), config::GdxReplayPath,
					 T("Folder where replay files are saved and listed, e.g. on an external drive.\nReplays already saved are "
					   "not moved.\nIf the folder is not found, the default folder is used."));
}

void gdxsv_emu_settings_advanced() {
	header("Gdxsv");
	{
		ImGui::InputText("GdxTexturePackChannel", &config::GdxTexturePackChannel.get(), ImGuiInputTextFlags_None, nullptr,
						 nullptr);
	}
}

void gdxsv_emu_settings_about() {
	static std::string licenses;
	const std::string title = std::string(T("Third-Party Licenses")) + "###ThirdPartyLicenses";

	ImGui::Spacing();
	if (ImGui::Button(T("Third-Party Licenses"))) {
		if (licenses.empty()) {
			size_t size = 0;
			const std::unique_ptr<u8[]> data = resource::load("gdxsv/ThirdPartyLicenses.txt", size);
			if (data != nullptr) licenses.assign((const char*)data.get(), size);
		}
		ImGui::OpenPopup("###ThirdPartyLicenses");
	}

	const ImVec2 display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(ImVec2(display.x * 0.9f, display.y * 0.9f));
	if (ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
		const float buttonHeight = uiScaled(40);
		// A scrolling child is a focus target of its own, and the focus would not come back from it to Close.
		ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
		ImGui::BeginChild("##text", ImVec2(0, -(buttonHeight + ImGui::GetStyle().ItemSpacing.y)), ImGuiChildFlags_Borders,
						  ImGuiWindowFlags_HorizontalScrollbar);
		ImGui::TextUnformatted(licenses.data(), licenses.data() + licenses.size());
		// Keyboard and gamepad scroll the text here.
		const float line = ImGui::GetTextLineHeightWithSpacing();
		const float page = ImGui::GetWindowHeight() - line * 2;
		float scroll = 0;
		if (ImGui::IsKeyDown(ImGuiKey_DownArrow) || ImGui::IsKeyDown(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickDown))
			scroll += line * 30 * ImGui::GetIO().DeltaTime;
		if (ImGui::IsKeyDown(ImGuiKey_UpArrow) || ImGui::IsKeyDown(ImGuiKey_GamepadDpadUp) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickUp))
			scroll -= line * 30 * ImGui::GetIO().DeltaTime;
		if (ImGui::IsKeyPressed(ImGuiKey_PageDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadR1)) scroll += page;
		if (ImGui::IsKeyPressed(ImGuiKey_PageUp) || ImGui::IsKeyPressed(ImGuiKey_GamepadL1)) scroll -= page;
		if (scroll != 0) ImGui::SetScrollY(ImGui::GetScrollY() + scroll);
		scrollWhenDraggingOnVoid();
		windowDragScroll();
		ImGui::EndChild();
		ImGui::PopItemFlag();
		if (ImGui::Button(T("Close"), ImVec2(-1, buttonHeight))) ImGui::CloseCurrentPopup();
		ImGui::SetItemDefaultFocus();
		ImGui::EndPopup();
	}
}

void gdxsv_apply_base_settings() {
	// Frame Limit
	config::LimitFPS = true;
	config::FixedFrequency = 2;

	// Controls
	config::MapleMainDevices[0].set(MapleDeviceType::MDT_SegaController);
	config::MapleExpansionDevices[0][0].set(MDT_SegaVMU);
	config::Sh4Clock = 200;

	// Video
	config::PerStripSorting = false;
	config::DelayFrameSwapping = false;
#if defined(_WIN32)
	config::RendererType.set(RenderType::DirectX11);
#else
	config::RendererType.set(RenderType::OpenGL);
#endif
	config::RenderResolution = 720;
	config::SkipFrame = 0;
	config::AutoSkipFrame = 0;
	config::TextureUpscale = 1;

	// Audio
	config::DSPEnabled = false;
	config::AudioVolume.set(50);
	config::AudioVolume.calcDbPower();
	config::AudioBufferSize = 706 * 4;

	// Others
	config::DynarecEnabled = true;

	// Network
	config::EnableUPnP = true;
	config::GdxLocalPort = valid_local_port_number(config::GdxLocalPort);
	config::GdxMinDelay = 2;

	maple_ReconnectDevices();
}

// clang-format off
void gdxsv_gui_settings_tab()
{
	header("gdxsv Settings");

	if (config::PerStripSorting.get()) {
		ImGui::TextColored(ImVec4(0.8f, 0.1f, 0.1f, 1),
			"WARNING: Transparent Sorting is not Per Triangle. Per Triangle is strongly recommended.");
		ImGui::SameLine();
		if (ImGui::Button("Set Per Triangle")) {
			config::PerStripSorting = false;
		}
	}

	auto setting = [](const char* name, const char* value) -> std::string {
		return std::string(T(name)) + " = " + value + "\n";
	};

	auto apply_texture_resolution = [](int resolution_2d, int resolution_3d) {
		if (config::GdxTextureResolution2D == resolution_2d && config::GdxTextureResolution3D == resolution_3d) return;
		config::GdxTextureResolution2D = resolution_2d;
		config::GdxTextureResolution3D = resolution_3d;
		gdxsv_custom_texture_update.Reset();
	};

	auto texture_resolution_tip = [&setting](int resolution_2d, int resolution_3d) -> std::string {
		auto value = [](int resolution) { return resolution == 1 ? std::string(T("Off")) : std::to_string(resolution) + "x"; };
		std::string str;
		if (config::GdxTextureResolution2D != resolution_2d)
			str += setting("High-Resolution Textures 2D", value(resolution_2d).c_str());
		if (config::GdxTextureResolution3D != resolution_3d)
			str += setting("High-Resolution Textures 3D", value(resolution_3d).c_str());
		return str;
	};

	auto settings_to_be_changed = [&setting]() -> std::string {
		std::string str = std::string(T("Settings to be changed:")) + "\n\n";
		// Frame Limit
		if (config::LimitFPS == false)
			str += setting("AudioSync", "true");
		if (config::FixedFrequency != 2)
			str += setting("Fixed frequency", "59.94 Hz");

		// Controls
		if (config::MapleMainDevices[0] != MapleDeviceType::MDT_SegaController)
			str += setting("Dreamcast Device A", "Sega Controller");
		if (config::MapleExpansionDevices[0][0] != MapleDeviceType::MDT_SegaVMU)
			str += setting("Dreamcast Device A Slot 1", "Sega VMU");
		if (config::Sh4Clock != 200)
			str += setting("SH4 Clock", "200 Mhz");

		// Video
		if (config::PerStripSorting)
			str += setting("Transparent Sorting", "Per Triangle");
		if (config::DelayFrameSwapping)
			str += setting("Delay Frame Swapping", "false");
#if defined(_WIN32)
		if (config::RendererType != RenderType::DirectX11)
			str += setting("Graphics API", "DirectX 11");
#else
		if (config::RendererType != RenderType::OpenGL)
			str += setting("Graphics API", "Open GL");
#endif

		if (config::SkipFrame != 0)
			str += setting("Frame Skipping", "0");

		// Audio
		if (config::DSPEnabled != false)
			str += setting("Enable DSP", "false");
		if (config::AudioVolume != 50)
			str += setting("Volume Level", "50");
		if (config::AudioBufferSize < 2822 || config::AudioBufferSize > 2824)
			str += setting("Audio Latency", "64ms");

		// Others
		if (config::DynarecEnabled != true)
			str += setting("CPU Mode", "Dynarec");

		// Network
		if (config::EnableUPnP != true)
			str += setting("Enable UPnP", "true");
		if (config::GdxLocalPort == 0)
			str += std::string(T("Set a random Gdx UDP Port")) + "\n";

		if (config::GdxFontRaster != true)
			str += setting("Use High-Resolution Font", "true");

		return str;
	};

	if (ImGui::Button(T("Apply Recommended Settings\nfor Low-Spec PC"), ScaledVec2(200, 50))) {
		gdxsv_apply_base_settings();
		config::GdxMinDelay = 3;
		config::AutoSkipFrame = 1;
		config::GdxFontRaster = true;
		apply_texture_resolution(2, 1);
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
	{
		auto tip = settings_to_be_changed();
		if (config::RenderResolution != 720)
			tip += setting("Internal Resolution", "1280x720 (x1.5)");
		if (config::AutoSkipFrame != 1)
			tip += setting("Automatic Frame Skipping", "Normal");
		if (config::TextureUpscale != 1)
			tip += setting("Texture Upscaling", "1");
		if (config::GdxMinDelay != 3)
			tip += setting("Gdx Minimum Delay", "3");
		tip += texture_resolution_tip(2, 1);

		ImGui::SetTooltip("%s", tip.c_str());
	}

	ImGui::SameLine();
	if (ImGui::Button(T("Apply Recommended Settings\nfor Mid-Spec PC"), ScaledVec2(200, 50))) {
		gdxsv_apply_base_settings();
		config::RenderResolution = 960;
		config::GdxFontRaster = true;
		apply_texture_resolution(2, 2);
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
	{
		auto tip = settings_to_be_changed();
		if (config::RenderResolution != 960)
			tip += setting("Internal Resolution", "1706x960 (x2)");
		if (config::AutoSkipFrame != 0)
			tip += setting("Automatic Frame Skipping", "Disabled");
		if (config::TextureUpscale != 1)
			tip += setting("Texture Upscaling", "1");
		if (config::GdxMinDelay != 2)
			tip += setting("Gdx Minimum Delay", "2");
		tip += texture_resolution_tip(2, 2);

		ImGui::SetTooltip("%s", tip.c_str());
	}

	ImGui::SameLine();
	if (ImGui::Button(T("Apply Recommended Settings\nfor High-Spec PC"), ScaledVec2(200, 50))) {
		gdxsv_apply_base_settings();
		config::RenderResolution = 1440;
		config::GdxFontRaster = true;
		apply_texture_resolution(4, 4);
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
	{
		auto tip = settings_to_be_changed();
		if (config::RenderResolution != 1440)
			tip += setting("Internal Resolution", "2560x1440 (x3)");
		if (config::AutoSkipFrame != 0)
			tip += setting("Automatic Frame Skipping", "Disabled");
		if (config::GdxMinDelay != 2)
			tip += setting("Gdx Minimum Delay", "2");
		tip += texture_resolution_tip(4, 4);

		ImGui::SetTooltip("%s", tip.c_str());
	}

	ImGui::SameLine();
	ShowHelpMarker(T("Use gdxsv recommended settings. Settings on other tabs will also be modified.\n\n"
		"Low-Spec:\nPrioritizes stability of gameplay by minimal load.\n\n"
		"Mid-Spec:\nWell-balanced setting that allows for comfortable gameplay with medium load.\n\n"
		"High-Spec:\nAllows for comfortable gameplay by utilizing high load options."));
	ImGui::Dummy(ScaledVec2(0, 12));

	ImGui::Text("%s", T("Language mod:"));
	ImGui::SameLine();
	ShowHelpMarker(T("Patch game language and texture, for DX only"));
	ImGui::SameLine();
	bool language_changed = OptionRadioButton(u8"日本語", config::GdxLanguage, 0);
	ImGui::SameLine();
	language_changed |= OptionRadioButton(u8"廣東話", config::GdxLanguage, 1);
	ImGui::SameLine();
	language_changed |= OptionRadioButton("English", config::GdxLanguage, 2);
	ImGui::SameLine();
	language_changed |= OptionRadioButton(T("Disabled"), config::GdxLanguage, 3);
	if (language_changed) {
		gdxsv_custom_texture_update.Reset();
	}

	ImGui::Text("%s", T("High-Resolution Textures:"));
	ImGui::SameLine();
	ShowHelpMarker(T("Draw the game's textures at a higher resolution.\nTakes effect at the next game start."));
	ImGui::Indent();
	const char* label_2d = "2D:";
	const char* label_3d = "3D:";
	const float radio_x = ImGui::GetCursorPosX() +
		std::max(ImGui::CalcTextSize(label_2d).x, ImGui::CalcTextSize(label_3d).x) + ImGui::GetStyle().ItemSpacing.x;
	ImGui::Text("%s", label_2d);
	ImGui::SameLine(radio_x);
	bool pressed = OptionRadioButton((std::string(T("Off")) + "##2d").c_str(), config::GdxTextureResolution2D, 1);
	ImGui::SameLine();
	pressed |= OptionRadioButton("2x##2d", config::GdxTextureResolution2D, 2);
	ImGui::SameLine();
	pressed |= OptionRadioButton("4x##2d", config::GdxTextureResolution2D, 4);
	ImGui::SameLine();
	ShowHelpMarker(T("Menus, briefing, the HUD in battle and so on."));

	ImGui::Text("%s", label_3d);
	ImGui::SameLine(radio_x);
	pressed |= OptionRadioButton((std::string(T("Off")) + "##3d").c_str(), config::GdxTextureResolution3D, 1);
	ImGui::SameLine();
	pressed |= OptionRadioButton("2x##3d", config::GdxTextureResolution3D, 2);
	ImGui::SameLine();
	pressed |= OptionRadioButton("4x##3d", config::GdxTextureResolution3D, 4);
	ImGui::SameLine();
	ShowHelpMarker(T("Mobile suits, ships and stages."));
	if (pressed) {
		gdxsv_custom_texture_update.Reset();
	}
	ImGui::Unindent();

	OptionCheckbox(T("Use High-Resolution Font"), config::GdxFontRaster,
		T("Draw the game's text with a high-resolution font. Takes effect at the next game start."));

	bool widescreen = config::Widescreen.get() && config::WidescreenGameHacks.get();
	pressed = ImGui::Checkbox(T("Enable 16:9 Widescreen Hack"), &widescreen);
	if (pressed) {
		config::Widescreen.set(widescreen);
		config::SuperWidescreen.set(widescreen);
		config::WidescreenGameHacks.set(widescreen);
	}
	ImGui::SameLine();
	ShowHelpMarker(T("Use the following rendering options:\n"
		"    rend.WideScreen=true\n"
		"    rend.SuperWideScreen=true\n"
		"    rend.WidescreenGameHacks=true"));
	ImGui::Indent();
	{
		DisabledScope scope(!widescreen);
		ImGui::Text("%s", T("Battle HUD Placement:"));
		ImGui::SameLine();
		OptionRadioButton("4:3 (Original)", config::GdxWidescreenHudLayout, 0);
		ImGui::SameLine();
		OptionRadioButton("Up to 16:9", config::GdxWidescreenHudLayout, 1);
		ImGui::SameLine();
		OptionRadioButton("Full Width", config::GdxWidescreenHudLayout, 2);
	}
	ImGui::SameLine();
	ShowHelpMarker(T("Choose the horizontal boundary used for the battle HUD:\n"
		"    4:3 (Original): Keep the stock positions\n"
		"    Up to 16:9: Use the viewport width, capped at a 16:9 safe area\n"
		"    Full Width: Move the HUD to the current viewport edges"));
	ImGui::Unindent();

	OptionCheckbox(T("VSync"), config::VSync,
		T("Limit frame rate by VSync. Minimize video glitch"));
	ImGui::Indent();
	{
		DisabledScope scope(!config::VSync);

		OptionCheckbox(T("Duplicate frames"), config::DupeFrames,
			T("Duplicate frames on high refresh rate monitors (120 Hz and higher)"));
	}
	ImGui::Unindent();

	header(T("Network Settings"));
	OptionCheckbox(T("Enable UPnP"), config::EnableUPnP,
		T("Automatically configure your network router for netplay (IPv4 Only)"));

	ImGui::InputInt(T("Gdx UDP Port"), &config::GdxLocalPort.get());
	ImGui::SameLine();
	ShowHelpMarker(T("UDP port number used for P2P communication. Cannot use the same number as another application using."));

	config::GdxLocalPort = valid_local_port_number(config::GdxLocalPort);

	static std::string upnp_result;
	static std::future<std::string> upnp_future;
	if (upnp_future.valid() && upnp_future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
		upnp_result = upnp_future.get();
	}

	const auto buttonWidth = 200;
	if (ImGui::Button(T("UPnP Now"), ScaledVec2(buttonWidth, 0)) && !upnp_future.valid()) {
		upnp_result = "Please wait...";
		int port = config::GdxLocalPort;
		upnp_future = std::async(std::launch::async, [port]() -> std::string {
			auto& upnp = gdxsv.UPnP();
			std::string result = upnp.Init() && upnp.AddPortMapping(port, false) ? "Success" : upnp.getLastError();
			return result;
			});
	}
	ImGui::SameLine();
	ShowHelpMarker(T("Open the port using UPnP"));
	ImGui::SameLine();
	ImGui::Text("%s", upnp_result.c_str());

	static std::string v4_result;
	static std::future<std::string> v4_future;
	if (future_is_ready(v4_future)) {
		v4_result = v4_future.get();
	}
	static P2PFeasibility p2p_feasibility;
	static std::future<P2PFeasibility> p2p_future;
	if (future_is_ready(p2p_future)) {
		p2p_feasibility = p2p_future.get();
	} else if (p2p_future.valid()) {
		p2p_feasibility.description = gdxsv.P2PStatus();
	}

	if (ImGui::Button(T("Test Connectivity"), ScaledVec2(buttonWidth, 0)) && !p2p_future.valid()) {
		p2p_feasibility = { P2PStatus::Testing, "Testing...", "Running diagnostics...", "", "", 0xFFFFFFFF };
		p2p_future = test_p2p_feasibility(config::GdxLocalPort);
	}
	ImGui::SameLine();
	ShowHelpMarker(T("Analyzes your network for P2P play:\n\n"
		"OK (Direct): Ideal. Port Forwarding, UPnP, or Full Cone NAT detected.\n"
		"OK (Hole Punching): Good. Moderate NAT detected. Hole Punching supported.\n"
		"Limited (May use Relay): Restricted. Symmetric NAT detected. May require a relay peer to connect."));
	if (!p2p_feasibility.status.empty()) {
		ImGui::SameLine();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(p2p_feasibility.color), "%s ", p2p_feasibility.status.c_str());
		ImGui::SameLine();
		ImGui::Text("%s", p2p_feasibility.description.c_str());
	}

	OptionArrowButtons(
		T("Gdx Minimum Delay"), config::GdxMinDelay, 2, 6,
		T("Minimum frame of input delay used for rollback communication.\n"
		"Smaller value reduces latency, but uses more CPU and introduces glitches."));

	OptionCheckbox(T("Save Replay"), config::GdxSaveReplay,
		T("Save replay file to replays directory"));
	{
		DisabledScope scope(!config::GdxSaveReplay);
		ImGui::SameLine();
		OptionCheckbox(T("Upload Replay"), config::GdxUploadReplay,
			T("Automatically upload the replay file after save"));
	}
#if !defined(__ANDROID__) && !defined(TARGET_IPHONE)
	gdxsv_emu_settings_replay_folder();
#endif

	OptionCheckbox(T("Display Network Statistics"), config::NetworkStats,
		T("Display network statistics on screen by default.\n"
		"Use Flycast Menu button to show/hide."));
}
// clang-format on

const char* gdxsv_gui_settings_text_for_preparing_font()
{
	return u8"檔嘅黑吓增開另幫你←↑→↓↖↗↘↙";
}

// Video tab: frame pacing options.
void gdxsv_gui_settings_video() {
	OptionCheckbox(T("AudioSync"), config::LimitFPS, T("Limit frame rate by audio. Minimize audio glitch"));

	bool fixedFrequency = config::FixedFrequency != 0;
	ImGui::Checkbox(T("Fixed frequency"), &fixedFrequency);
	ImGui::SameLine();
	ShowHelpMarker(T("Limit frame rate by CPU Sleep and Busy-Wait. Minimize input glitch"));
	if (fixedFrequency) {
		if (!config::FixedFrequency) config::FixedFrequency = 2;

		ImGui::Indent();
		ImGui::Columns(3, "fixed_frequency", false);
		OptionRadioButton(T("Auto"), config::FixedFrequency, 1, T("Automatically sets frequency by Cable & Broadcast type"));
		ImGui::NextColumn();
		OptionRadioButton("59.94 Hz", config::FixedFrequency, 2, T("Native NTSC/VGA frequency"));
		ImGui::NextColumn();
		OptionRadioButton("60 Hz", config::FixedFrequency, 3, T("Approximate NTSC/VGA frequency"));
		ImGui::NextColumn();
		OptionRadioButton("50 Hz", config::FixedFrequency, 4, T("Native PAL frequency"));
		ImGui::NextColumn();
		OptionRadioButton("30 Hz", config::FixedFrequency, 5, T("Half NTSC/VGA frequency"));
		ImGui::Columns(1, nullptr, false);
		ImGui::Unindent();
	} else {
		config::FixedFrequency = 0;
	}
}
