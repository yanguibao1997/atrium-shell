// Launching an app from its .desktop entry.
//
// Exec lines are not shell commands: they are a field-code language
// (Exec key, freedesktop Desktop Entry spec §"The Exec key"). We unquote the
// string the way the spec says, drop the field codes that expand to paths or
// URLs, and start the program directly — a shell prompt would let a desktop
// file run arbitrary shell syntax by accident.
#pragma once

#include <string>

namespace atrium {

// Parses a desktop entry's Exec value and starts the program. `workdir` may be
// empty. Returns false and sets `error` when the line cannot be parsed or the
// program cannot be started.
bool LaunchExec(const std::string& exec, const std::string& workdir, std::string* error);

} // namespace atrium
