/* -----------------------------------------------------------------------
 * GGPO.net (http://ggpo.net)  -  Copyright 2009 GroundStorm Studios, LLC.
 *
 * Use of this software is governed by the MIT license that can be found
 * in the LICENSE file.
 */
#ifdef _WIN32
#include "platform_windows.h"
#include "gdxsv/gdxsv_emu_hooks.h"

int
GGPOPlatform::GetConfigInt(const char* name)
{
   const char* buf = gdxsv_test_env(name);
   if (buf == nullptr) {
      return 0;
   }
   return atoi(buf);
}

bool GGPOPlatform::GetConfigBool(const char* name)
{
   const char* buf = gdxsv_test_env(name);
   if (buf == nullptr) {
      return false;
   }
   return atoi(buf) != 0 || _stricmp(buf, "true") == 0;
}
#endif
