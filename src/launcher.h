#pragma once
#include <string>

namespace gta {
// Shows the folder-picker window; true = user pressed Launch Game with a valid folder (returned in game_dir), false = window closed.
bool launcher_run(std::string& game_dir);
}
