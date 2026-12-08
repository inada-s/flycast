#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "gdxsv/gdxsv_emu_hooks.h"

namespace {
std::string Scrub(const std::string& line) {
	return gdxsv_report_log_scrub(line, {R"(C:\Users\alice\AppData\Roaming\flycast)"}, {"alice"});
}
}  // namespace

TEST(GdxsvReportLogTest, DataFolderBecomesData) {
	EXPECT_EQ(R"(load <data>\emu.cfg)", Scrub(R"(load C:\Users\alice\AppData\Roaming\flycast\emu.cfg)"));
	EXPECT_EQ("load <data>/emu.cfg", Scrub("load c:/users/ALICE/appdata/roaming/flycast/emu.cfg"));
	EXPECT_EQ(R"("<data>\emu.cfg")", Scrub(R"("C:\Users\alice\AppData\Roaming\flycast\emu.cfg")"));
}

TEST(GdxsvReportLogTest, AccountNameSegmentMasked) {
	EXPECT_EQ(R"(rom D:\games\*\gdx.gdi)", Scrub(R"(rom D:\games\alice\gdx.gdi)"));
	EXPECT_EQ(R"(rom D:\games\alicex\gdx.gdi)", Scrub(R"(rom D:\games\alicex\gdx.gdi)"));
	EXPECT_EQ("alice joined", Scrub("alice joined"));
}

TEST(GdxsvReportLogTest, SegmentAfterHomeRootMasked) {
	EXPECT_EQ("/home/*/roms/a.chd", Scrub("/home/bob/roms/a.chd"));
	EXPECT_EQ(R"(C:\Users\*\roms\a.chd)", Scrub(R"(C:\Users\Bob\roms\a.chd)"));
	EXPECT_EQ(R"("C:\Users\*\a.chd")", Scrub(R"("C:\Users\Bob\a.chd")"));
	EXPECT_EQ(R"(C:\Documents and Settings\*\a.chd)", Scrub(R"(C:\Documents and Settings\Bob\a.chd)"));
}

TEST(GdxsvReportLogTest, OtherTextKept) {
	EXPECT_EQ("ping 12ms users=4 D:/roms/gdx.gdi\n", Scrub("ping 12ms users=4 D:/roms/gdx.gdi\n"));
}
