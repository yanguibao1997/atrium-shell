// X11 + EGL/OpenGL overlay window for the atrium shell.
//
// The window is a 32-bit ARGB visual placed at the bottom of the screen as an
// override-redirect window, always above. Two paths to the screen:
//  - XRender ARGB visual + GLX/EGL on that visual (what this file does): the
//    compositor (KWin) blends the premultiplied alpha, so the glass shape's
//    transparent outside is real transparency and the backdrop shows through;
//  - the backdrop the shader samples comes from XCompositeNameWindowPixmap of
//    the root window, which is the composited desktop without this window.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace atrium {

struct DisplayInfo {
    int screenW = 0, screenH = 0;
    int monX = 0, monY = 0, monW = 0, monH = 0; // the monitor the dock lives on
    int barW = 0, barH = 0;
    int winW = 0, winH = 0;   // includes shadow / magnification headroom
    int winX = 0, winY = 0;   // top-left of the window in root coordinates
};

// A left-button press, in window pixels.
struct Click {
    int x = 0, y = 0;
};

// Owns the X connection, the overlay window and the GL context.
class OverlayWindow {
public:
    OverlayWindow() = default;
    ~OverlayWindow();
    OverlayWindow(const OverlayWindow&) = delete;
    OverlayWindow& operator=(const OverlayWindow&) = delete;

    // Creates the connection and the window at the bottom of the monitor the
    // dock belongs to. `minWinW` is what the glass capsule needs; the window
    // itself is widened to the whole monitor so the window preview can expand
    // toward the screen width (Atrium gives the panel the work area to grow
    // into). Returns false and sets `error` on failure.
    bool Create(int minWinW, int barH, int margin, int headroom, std::string* error);

    // Polls X events; returns false when the app should quit. Every left-button
    // press inside the window appends its position (window px) to `clicks`.
    bool Pump(std::vector<Click>* clicks = nullptr);

    // GL entry points resolved after the context exists.
    void MakeCurrent();
    void SwapBuffers();

    // Limits pointer input to `rect` (window px). Everything outside it — the
    // headroom where magnified icons and the hover label rise, and the shadow
    // margin — is click-through to the windows below. Atrium does the same with
    // its separate input surface; an input shape is the X11 equivalent.
    void SetInputRect(int x, int y, int w, int h);

    // The same, for several regions: the capsule plus, while a preview is up,
    // the panel. Only these rects take clicks; the rest of the window does not.
    struct InputRect { int x, y, w, h; };
    void SetInputRects(const InputRect* rects, int count);

    DisplayInfo info;
    void* display = nullptr;   // Display*
    unsigned long window = 0;  // Window

private:
    bool CreateWindowOnArgbVisual(std::string* error);
    void Destroy();
    bool glReady_ = false;
    struct GlState;
    GlState* gl_ = nullptr;
    bool quit_ = false;
};

// Loads the composited root window into an RGBA buffer at (x, y, w, h) in root
// coordinates. Returns a malloc'd buffer or null. `pixmap` may be cached by the
// caller; pass 0 the first time.
unsigned char* CaptureRootRegion(void* display, unsigned long root, int x, int y, int w, int h,
                                 unsigned long* selfWindow, int* outStride);

} // namespace atrium
