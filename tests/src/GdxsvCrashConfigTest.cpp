#include <fstream>
#include <sstream>
#include <string>

#include "gtest/gtest.h"
#include "gdxsv/gdxsv_emu_hooks.h"

namespace {
std::string CrashConfigCopy(const std::string& config) {
	const std::string in = testing::TempDir() + "gdxsv_crash_config_in.cfg";
	const std::string out = testing::TempDir() + "gdxsv_crash_config_out.cfg";
	std::ofstream(in, std::ios::binary) << config;
	EXPECT_TRUE(gdxsv_crash_config_copy(in, out));
	std::stringstream copy;
	copy << std::ifstream(out, std::ios::binary).rdbuf();
	return copy.str();
}
}  // namespace

TEST(GdxsvCrashConfigTest, LoginKeyMaskedAndAbsolutePathsLeftOut) {
	const std::string copy = CrashConfigCopy(
		"[config]\n"
		"Dreamcast.ContentPath = C:\\Users\\someone\\roms;D:/games\n"
		"Dreamcast.SavestatePath = /home/someone/states\n"
		"rend.Resolution = 720\n"
		"rend.Ratio = 4/3\n"
		"[gdxsv]\n"
		"loginkey = SECRET\n"
		"ReplayPath = ~/replays\n"
		"server = zdxsv.net\n");
	EXPECT_EQ("[config]\n"
			  "rend.Resolution = 720\n"
			  "rend.Ratio = 4/3\n"
			  "[gdxsv]\n"
			  "loginkey = ********\n"
			  "server = zdxsv.net\n",
			  copy);
}
