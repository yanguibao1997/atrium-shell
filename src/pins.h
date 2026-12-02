// The dock's pinned apps, persisted across runs.
//
// The file is ~/.config/atrium-shell/dock-pins: one desktop entry id per
// line, in dock order (the Launchpad tile is not in the list — the dock adds
// it itself). Until a file exists the dock falls back to its old first-N
// slice; once the user pins anything, the pins are the whole dock.
#pragma once

#include <string>
#include <vector>

namespace atrium {

std::vector<std::string> LoadPins();
bool SavePins(const std::vector<std::string>& pins);

} // namespace atrium
