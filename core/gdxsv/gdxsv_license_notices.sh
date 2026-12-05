#!/bin/sh
# SPDX-FileCopyrightText: 2026 gdxsv contributors
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Usage, from the repository root with submodules checked out:
#   core/gdxsv/gdxsv_license_notices.sh <output file> [<AppImage dir: its Debian shared libraries are added>]
# A missing license file fails the script, so a moved dependency fails the release build.
set -eu

out="$1"
d=core/deps

section() {
	printf '\n================================================================================\n%s\n================================================================================\n\n' "$1" >>"$out"
}

text() {
	section "$1"
	cat "$2" >>"$out"
}

note() {
	section "$1"
	printf '%s\n' "$2" >>"$out"
}

printf 'Flycast for gdxsv. Source: https://github.com/inada-s/flycast\nLicenses of Flycast and of the third-party components in this build follow.\n' >"$out"
text "Flycast" LICENSE
text "asio" $d/asio/asio/LICENSE_1_0.txt
text "Breakpad" $d/breakpad/LICENSE
note "Dear ImGui" "Copyright (c) 2014-2026 Omar Cornut. MIT License: https://github.com/ocornut/imgui/blob/master/LICENSE.txt"
note "dirent" "Copyright (C) 2006-2012 Toni Ronkko. MIT License: https://github.com/tronkko/dirent/blob/master/LICENSE"
text "DreamPicoPort-API" $d/DreamPicoPort-API/LICENSE
text "FreeType" $d/freetype/LICENSE.TXT
note "GGPO" "Copyright 2009 GroundStorm Studios, LLC. MIT License: https://github.com/pond3r/ggpo/blob/master/LICENSE"
note "glad (generated code)" "(WTFPL OR CC0-1.0) AND Apache-2.0. https://github.com/Dav1dde/glad"
text "GLM" $d/glm/copying.txt
text "glslang" $d/glslang/LICENSE.txt
text "ImPlot" $d/implot/LICENSE
note "JSON for Modern C++" "Copyright (c) 2013-2022 Niels Lohmann. MIT License: https://github.com/nlohmann/json/blob/develop/LICENSE.MIT"
text "libchdr" $d/libchdr/LICENSE.txt
text "zlib" $d/libchdr/deps/zlib-1.3.1/LICENSE
text "zstd" $d/libchdr/deps/zstd-1.5.6/LICENSE
note "LZMA SDK" "Igor Pavlov. Public domain."
note "libelf" "Copyright 2017, Data61, CSIRO (ABN 41 687 119 230); 1999-2004 University of New South Wales. BSD-2-Clause."
text "libjuice" $d/libjuice/LICENSE
text "libusb" $d/DreamPicoPort-API/ext/libusb-cmake/LICENSE
text "libzip" $d/libzip/LICENSE
note "Lua" "Lua.org, PUC-Rio. MIT License: https://www.lua.org/license.html"
note "LuaBridge" "Copyright 2020, Dmitry Tarakanov; 2012, Vinnie Falco; 2007, Nathan Reed. MIT License: https://github.com/vinniefalco/LuaBridge"
text "MiniUPnPc" $d/miniupnpc/LICENSE
text "Boost.Nowide" $d/nowide/LICENSE
text "picoTCP" $d/picotcp/COPYING
text "Protocol Buffers" $d/protobuf-3.13.0/LICENSE
text "rcheevos" $d/rcheevos/LICENSE
text "SDL" $d/SDL/LICENSE.txt
text "Spout" $d/Spout/LICENSE
note "stb_image" "Sean Barrett. Public domain or MIT License: https://github.com/nothings/stb/blob/master/LICENSE"
text "tinygettext" $d/tinygettext/LICENSE.md
text "Vulkan-Headers" $d/Vulkan-Headers/LICENSE.md
text "VulkanMemoryAllocator" $d/VulkanMemoryAllocator/LICENSE.txt
text "WebSocket++" $d/websocketpp/COPYING
text "xBRZ" $d/xbrz/License.txt
text "xbyak" $d/xbyak/COPYRIGHT
text "xxHash" $d/xxHash/LICENSE
note "Roboto font" "Google. Apache License 2.0: https://www.apache.org/licenses/LICENSE-2.0"
note "Font Awesome Free" "Fonticons, Inc. SIL Open Font License 1.1: https://openfontlicense.org"
text "Xbox button images" core/gdxsv/Textures/Extra/LICENSE.txt
note "GCC runtime and mingw-w64 (Windows)" "libgcc, libstdc++: GPL-3.0 with GCC Runtime Library Exception. mingw-w64 runtime, winpthreads: MIT, ZPL-2.1, public domain. https://www.mingw-w64.org"
text "Syphon (macOS)" $d/Syphon/License.txt
note "MoltenVK (macOS)" "The Brenwill Workshop Ltd. Apache License 2.0: https://github.com/KhronosGroup/MoltenVK/blob/main/LICENSE"
note "LLVM OpenMP runtime (macOS)" "LLVM Project. Apache License 2.0 with LLVM Exceptions: https://llvm.org/LICENSE.txt"
note "libpng (macOS)" "PNG Reference Library License version 2: http://www.libpng.org/pub/png/src/libpng-LICENSE.txt"

[ $# -ge 2 ] || exit 0
pkgs=""
for so in $(find "$2" -name '*.so*' -type f); do
	owner=$(dpkg -S "*/$(basename "$so")")
	pkgs="$pkgs ${owner%%:*}"
done
for pkg in $(printf '%s\n' $pkgs | sort -u); do
	text "$pkg (Debian package, shared library in the AppImage)" "/usr/share/doc/$pkg/copyright"
done
