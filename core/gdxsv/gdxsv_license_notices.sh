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
l=core/gdxsv/licenses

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

notice() {
	section "$1"
	printf '%s\n\n' "$2" >>"$out"
	cat "$3" >>"$out"
}

extract() {
	section "$1"
	[ -f "$2" ]
	sed -n "$3" "$2" | awk '1; END { if (!NR) exit 1 }' >>"$out"
}

printf 'Flycast for gdxsv. Flycast is GPL-2.0-or-later; with xBRZ (GPL-3.0) this build as a whole is GPL-3.0-or-later.\nSource: https://github.com/inada-s/flycast, each release at its gdxsv-* tag.\nLicenses of Flycast and of the third-party components in this build follow.\n' >"$out"
text "Flycast" LICENSE
text "asio" $d/asio/asio/LICENSE_1_0.txt
text "Breakpad" $d/breakpad/LICENSE
text "Dear ImGui" $l/imgui.txt
text "dirent" $l/dirent.txt
text "DreamPicoPort-API" $d/DreamPicoPort-API/LICENSE
text "FreeType" $d/freetype/LICENSE.TXT
text "GGPO" $l/ggpo.txt
note "glad (generated code)" "(WTFPL OR CC0-1.0) AND Apache-2.0 (text: Roboto font section). https://github.com/Dav1dde/glad"
text "GLM" $d/glm/copying.txt
text "glslang" $d/glslang/LICENSE.txt
text "ImPlot" $d/implot/LICENSE
text "JSON for Modern C++" $l/json.txt
text "libchdr" $d/libchdr/LICENSE.txt
text "zlib" $d/libchdr/deps/zlib-1.3.1/LICENSE
text "zstd" $d/libchdr/deps/zstd-1.5.6/LICENSE
note "LZMA SDK" "Igor Pavlov. Public domain."
text "libelf" $l/libelf.txt
extract "libelf: exec_elf.h" $d/libelf/include/elf/exec_elf.h '2,/^ \*\//p'
text "libjuice" $d/libjuice/LICENSE
text "libusb" $d/DreamPicoPort-API/ext/libusb-cmake/LICENSE
text "libzip" $d/libzip/LICENSE
text "Lua" $l/lua.txt
text "LuaBridge" $l/luabridge.txt
text "MiniUPnPc" $d/miniupnpc/LICENSE
text "Boost.Nowide" $d/nowide/LICENSE
text "picoTCP" $d/picotcp/COPYING
text "Protocol Buffers" $d/protobuf-3.13.0/LICENSE
text "rcheevos" $d/rcheevos/LICENSE
text "SDL" $d/SDL/LICENSE.txt
text "Spout" $d/Spout/LICENSE
extract "stb_image" $d/stb/stb_image.h '/^This software is available under 2 licenses/,/^\*\//p'
text "tinygettext" $d/tinygettext/LICENSE.md
text "Vulkan-Headers" $d/Vulkan-Headers/LICENSE.md
text "VulkanMemoryAllocator" $d/VulkanMemoryAllocator/LICENSE.txt
text "WebSocket++" $d/websocketpp/COPYING
text "xBRZ" $d/xbrz/License.txt
text "xbyak" $d/xbyak/COPYRIGHT
text "xxHash" $d/xxHash/LICENSE
notice "Roboto font" "Copyright 2011 Google Inc." $l/Apache-2.0.txt
notice "Font Awesome Free" "Copyright (c) Fonticons, Inc. (https://fontawesome.com)" $l/OFL-1.1.txt
text "Xbox button images" core/gdxsv/Textures/Extra/LICENSE.txt
notice "GCC runtime: libgcc, libstdc++ (Windows)" "GPL-3.0 (text: xBRZ section) with the GCC Runtime Library Exception:" $l/gcc-runtime-exception.txt
text "mingw-w64 runtime (Windows)" $l/mingw-w64-runtime.txt
text "winpthreads (Windows)" $l/winpthreads.txt
text "Syphon (macOS)" $d/Syphon/License.txt
notice "MoltenVK (macOS)" "Copyright (c) 2015-2026 The Brenwill Workshop Ltd." $l/Apache-2.0.txt
text "LLVM OpenMP runtime (macOS)" $l/llvm-openmp.txt
text "libpng (macOS)" $l/libpng.txt

[ $# -ge 2 ] || exit 0
pkgs=""
for so in $(find "$2" -name '*.so*' -type f); do
	owner=$(dpkg -S "*/$(basename "$so")")
	pkgs="$pkgs ${owner%%:*}"
done
for pkg in $(printf '%s\n' $pkgs | sort -u); do
	text "$pkg (Debian package, shared library in the AppImage)" "/usr/share/doc/$pkg/copyright"
done
