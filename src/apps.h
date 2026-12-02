// Desktop entries and their icons, loaded straight from the freedesktop
// directories (/usr/share/applications, /usr/share/icons/hicolor). No GTK
// dependency: a .desktop file is a key-value list and the icons are PNGs.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace atrium {

// A [Desktop Action] of a .desktop entry ("New Window", "New Private
// Window", …) — the freedesktop equivalent of the Windows jump-list tasks
// Atrium lists in its app menu (jump_list.cpp).
struct AppAction {
    std::string name; // localized display name
    std::string exec; // the action's Exec line
};

struct AppIcon {
    std::string name;
    std::string exec;
    std::string startupClass; // StartupWMClass: names the app's X windows
    std::string desktopId;    // the entry's file name without .desktop, the
                              // freedesktop fallback for matching WM_CLASS
    std::string iconPath;
    int width = 0, height = 0;
    std::vector<uint8_t> rgba; // premultiplied, w*h*4
    std::vector<AppAction> actions; // in the entry's Actions= order
};

// Scans the application directories and returns entries (deduplicated by
// desktop file name, hidden entries skipped), each with its best icon loaded
// at `iconPx` (a square texture, aspect preserved, padded).
std::vector<AppIcon> LoadDesktopApps(int iconPx);

// Resolves an icon name to a file path using the hicolor theme at the size
// closest to `px`, falling back to scalable sizes and then pixmaps.
std::string ResolveIcon(const std::string& name, int px);

// Loads a PNG into premultiplied RGBA, left-top aligned in a square of `side`*`side`.
bool LoadIconSquare(const std::string& path, int side, std::vector<uint8_t>* out);

} // namespace atrium
