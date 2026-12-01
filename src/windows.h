// Which X windows belong to which dock app, and live thumbnails of them.
//
// Windows groups windows by AppUserModelID; X11 has nothing like it, so the
// grouping uses what the desktop entries and the EWMH properties actually
// provide:
//   1. the entry's StartupWMClass against the window's WM_CLASS (the freedesktop
//      way of naming an app's window class), and
//   2. the entry's executable matched against /proc/<pid>/exe of the window's
//      owning process, for entries with no StartupWMClass or whose app is a
//      script/launcher whose class differs.
//
// Thumbnails come from one XRender composite of the foreign window into a
// small pixmap. XRender's scaling is done by the GPU driver, so a live picture
// of a 2560x1396 window costs about half a millisecond.
#pragma once

#include <X11/Xlib.h>

#include <cstdint>
#include <string>
#include <vector>

namespace atrium {

struct ClientWindow {
    unsigned long id = 0;
    std::string wmClass;   // res_class, lowercased
    std::string wmName;    // _NET_WM_NAME or WM_NAME
    int pid = 0;
    bool minimized = false;
    int width = 0, height = 0;
};

// The windows an app entry owns, topmost first. `startupClass` is the entry's
// StartupWMClass, `desktopId` its file name without .desktop (the freedesktop
// fallback), and `exec` its Exec line (the executable's basename is used for
// entries launched through a wrapper script).
std::vector<ClientWindow> WindowsForApp(const std::vector<ClientWindow>& windows,
                                        const std::string& startupClass, const std::string& exec,
                                        const std::string& desktopId = std::string());

// Reads every managed client window from the root's _NET_CLIENT_LIST.
std::vector<ClientWindow> ListClientWindows(Display* d);

// A downscaled copy of a window's pixels, premultiplied RGBA.
struct Thumbnail {
    int width = 0, height = 0; // source size, for the card's aspect ratio
    std::vector<uint8_t> rgba;
};

// Composites `window` into a `w`x`h` thumbnail with XRender. Returns false when
// the window cannot be read (destroyed, or a non-Render visual).
bool CaptureWindowThumbnail(Display* d, unsigned long window, int w, int h, Thumbnail* out);

// Brings a window to the front on its desktop and focuses it, the way clicking
// a taskbar preview does. A minimized window is restored.
void ActivateWindow(Display* d, unsigned long window);

// Closes a window politely (EWMH _NET_CLOSE_WINDOW).
void CloseWindow(Display* d, unsigned long window);

// The window the window manager considers active (EWMH _NET_ACTIVE_WINDOW),
// 0 when none.
unsigned long ActiveWindow(Display* d);

// Minimizes (iconifies) a window, the way clicking its taskbar button does.
void MinimizeWindow(Display* d, unsigned long window);

} // namespace atrium
