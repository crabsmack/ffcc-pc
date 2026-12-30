/* port/achievements/options.h - what the shared achievements.cpp asks of a game's options,
 * for ffcc-pc: its settings file is
 * <user>/achievements.ini (ACH_INI_NAME), INI sections, kept apart from the launcher's settings.ini.
 * Not port/options.h (the registry): achievements.cpp's `#include "options.h"` finds this one, beside it.
 * Implemented in port/achievements/ach_port.cpp. */
#pragma once

#include <string>
#include <utility>
#include <vector>

/* the folder ffcc.exe is in (build.txt, the badges' cache achievements/<badge>.png) */
std::string options_exe_dir(void);
/* <user>/achievements.ini's [section] key, or def */
std::string options_ini_get(const char *section, const char *key, const std::string &def);
/* [section] becomes kv (after a `# comment` line); the rest of the file stays; false: not written */
bool options_ini_write(const char *section, const std::vector<std::pair<std::string, std::string>> &kv,
                       const char *comment);
