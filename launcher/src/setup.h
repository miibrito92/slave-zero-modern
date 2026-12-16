// Installing the renderer into a game folder: shared by the launcher window and its RecompLauncher modes.
#pragma once
#include <filesystem>
#include <string>
#include <vector>

#include "ini.h"

namespace fs = std::filesystem;

// Writes szmodern.dll and szHardware.ini, and patches SlaveZero.exe (see app.cpp). msg gets a note or
// the reason it failed.
bool InstallRenderer(const fs::path& dir, std::string& msg);
// szmodern.dll is this launcher's copy and szHardware.ini selects it.
bool RendererCurrent(const fs::path& dir);
// Names this launcher's szmodern.dll (its size and a hash): a copy set up with another one needs it.
std::string RendererBuildId();
// Points szOptions.ini's data paths at this install.
void FixDataPaths(Ini& o, const fs::path& gameDir, const fs::path& prefix);

// RecompLauncher (github.com/elripalda/RecompLauncher): windowless setup step and play mode.
//   --prepare [--game=<the player's Slave Zero folder>] --out=<folder to set up>
//   --play=<folder set up by --prepare>
// Returns true when args asked for one of them, with its exit code in code.
bool RunRecompMode(const std::vector<std::string>& args, int& code);
