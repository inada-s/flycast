# Licenses of bundled code

The Windows executable is linked statically: every library below ships inside it. The macOS app and the Linux AppImage also carry the shared libraries listed in their sections.
Flycast itself: GPL-2.0-or-later ([LICENSE](../../LICENSE), source headers).

Windows list: object files and link libraries of the `flycast` target in a MinGW
`build.ninja` (same MSYS2 packages as CI), plus Breakpad (on in CI).
macOS and Linux build the same in-tree sources; what they add is listed below from the build scripts
(not checked against a built package).

## In the source tree

| Component | Path under `core/deps` | License | License text |
|---|---|---|---|
| asio | `asio` | BSL-1.0 | `asio/asio/LICENSE_1_0.txt` |
| Breakpad | `breakpad` | BSD-3-Clause | `LICENSE` |
| cdipsr | `chdpsr` | not stated | none |
| Dear ImGui | `imgui` | MIT | none (header names a missing `LICENSE.txt`) |
| dirent | `dirent` | MIT | file header |
| DreamPicoPort-API | `DreamPicoPort-API` | MIT | `LICENSE` |
| FreeType | `freetype` | FTL or GPL-2.0 | `LICENSE.TXT` |
| GGPO | `ggpo` | MIT | none (header names a missing `LICENSE`) |
| glad (generated) | `glad` | (WTFPL OR CC0-1.0) AND Apache-2.0 | file header |
| GLM | `glm` | MIT or Happy Bunny | `copying.txt` |
| glslang | `glslang` | BSD-3-Clause, BSD-2-Clause, MIT, Apache-2.0 (per file) | `LICENSE.txt` |
| ImPlot | `implot` | MIT | `LICENSE` |
| JSON for Modern C++ | `json` | MIT | file header |
| libchdr | `libchdr` | BSD-3-Clause | `LICENSE.txt` |
| zlib | `libchdr/deps/zlib-1.3.1` | Zlib | `LICENSE` |
| zstd | `libchdr/deps/zstd-1.5.6` | BSD-3-Clause or GPL-2.0 | `LICENSE` |
| LZMA SDK | `lzma`, `libchdr/deps/lzma-24.05` | public domain | file headers |
| libelf | `libelf` | BSD-2-Clause | `CMakeLists.txt` SPDX line |
| libjuice | `libjuice` | MPL-2.0 | `LICENSE` |
| libusb (Windows) | `DreamPicoPort-API/ext/libusb-cmake` | LGPL-2.1-or-later | `LICENSE` |
| libzip | `libzip` | BSD-3-Clause | `LICENSE` |
| LuaBridge | `luabridge` | MIT | file headers |
| md5 | `md5` | not stated | none |
| MiniUPnPc | `miniupnpc` | BSD-3-Clause | none (`LICENSE` holds only the link `../LICENSE`) |
| Boost.Nowide | `nowide` | BSL-1.0 | `LICENSE` |
| picoTCP | `picotcp` | GPL-2.0 or GPL-3.0 | `COPYING`, `LICENSE.GPLv2`, `LICENSE.GPLv3` |
| Protocol Buffers 3.13.0 | `protobuf-3.13.0` | BSD-3-Clause | `LICENSE` |
| rcheevos | `rcheevos` | MIT | `LICENSE` |
| SDL2 (Windows: MSYS2 package) | `SDL` | Zlib | `LICENSE.txt` |
| Spout (Windows) | `Spout` | BSD-2-Clause | `LICENSE` |
| stb_image | `stb` | MIT or public domain | end of file |
| tinygettext | `tinygettext` | Zlib | `LICENSE.md` |
| Vulkan-Headers | `Vulkan-Headers` | Apache-2.0 or MIT | `LICENSE.md` |
| VulkanMemoryAllocator | `VulkanMemoryAllocator` | MIT | `LICENSE.txt` |
| WebSocket++ | `websocketpp` | BSD-3-Clause | `COPYING` |
| xBRZ | `xbrz` | GPL-3.0 | `License.txt` |
| xbyak | `xbyak` | BSD-3-Clause | `COPYRIGHT` |
| xxHash | `xxHash` | BSD-2-Clause | `LICENSE` |

| Asset | Path | License | License text |
|---|---|---|---|
| Roboto font | `fonts/Roboto-*.ttf.zip` | Apache-2.0 | none |
| Font Awesome Free (solid) | `fonts/fa-solid-900.ttf.zip` | OFL-1.1 | none |
| Xbox button images | `core/gdxsv/Textures/Extra` | CC-BY-4.0 | `LICENSE.txt` |

## From the build environment (Windows, MSYS2 MinGW)

| Component | License |
|---|---|
| Lua | MIT |
| libgcc, libstdc++ | GPL-3.0 with GCC Runtime Library Exception |
| winpthreads, mingw-w64 runtime | MIT, ZPL-2.1, public domain parts |

## macOS app

| Component | Source | License |
|---|---|---|
| Syphon | `core/deps/Syphon`, static (text: `License.txt`) | BSD-3-Clause |
| MoltenVK | `libMoltenVK.dylib` in `Contents/Frameworks` (`MOLTENVK_DYLIB`) | Apache-2.0 |
| LLVM OpenMP runtime | `shell/apple/libomp.rb`, static | Apache-2.0 WITH LLVM-exception |
| libpng | `shell/apple/libpng-flycast.rb`, static, found by FreeType's optional PNG support | libpng-2.0 |

## Linux AppImage

`shell/linux/make-appimage.sh` (`SHLIBS`) copies about 70 Ubuntu 22.04 shared libraries into the
AppImage (curl, OpenSSL, GnuTLS, PulseAudio, libcdio, Lua, libzip, MiniUPnPc and their dependencies).
Their licenses are in `/usr/share/doc/<package>/copyright` on the build machine.

## Open points

- The release zips hold only the executable or app: no license texts are shipped.
- xBRZ is GPL-3.0, so the builds are distributed under GPL-3.0. Allowed: Flycast's own source headers say
  "version 2 or later".
- No license text in the tree: Dear ImGui, GGPO, MiniUPnPc, Roboto, Font Awesome. None stated: cdipsr, md5.
