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

#include <X11/Xlib.h>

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

// A pointer button event, in window pixels: a press or release of the left
// (1) or right (3) button, or a wheel step (4 = up, 5 = down, press only —
// the X server sends wheel steps as presses of buttons 4/5).
struct Click {
    int x = 0, y = 0;
    int button = 1;
    bool press = true;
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

    // Every X event of this connection passes through the hook first — the
    // backdrop's window-texture set watches root/damage events on it.
    void SetEventHook(void (*fn)(void*, const XEvent&), void* ud)
    {
        hook_ = fn;
        hookUd_ = ud;
    }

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

    // Re-reads the monitor layout (a screen was plugged, unplugged or
    // re-arranged). False when nothing moved; otherwise the window has been
    // moved/resized onto the chosen monitor and `info` updated.
    bool Reprobe();

    DisplayInfo info;
    void* display = nullptr;   // Display*
    unsigned long window = 0;  // Window

private:
    bool CreateWindowOnArgbVisual(std::string* error);
    void Destroy();
    int margin_ = 0; // the dock's gap above the monitor's bottom edge
    bool glReady_ = false;
    struct GlState;
    GlState* gl_ = nullptr;
    bool quit_ = false;
    void (*hook_)(void*, const XEvent&) = nullptr;
    void* hookUd_ = nullptr;
};

// Loads the composited root window into an RGBA buffer at (x, y, w, h) in root
// coordinates. Returns a malloc'd buffer or null. `pixmap` may be cached by the
// caller; pass 0 the first time.
unsigned char* CaptureRootRegion(void* display, unsigned long root, int x, int y, int w, int h,
                                 unsigned long* selfWindow, int* outStride);

// The Launchpad's window: a second override-redirect ARGB window covering one
// monitor, its own GL context on the same EGL display, hidden until opened.
// While visible it owns the keyboard (a grab, as a menu does) — that is where
// the search field types.
class SheetWindow {
public:
    SheetWindow() = default;
    ~SheetWindow();
    SheetWindow(const SheetWindow&) = delete;
    SheetWindow& operator=(const SheetWindow&) = delete;

    // Full-monitor window over the rectangle the dock chose. Not mapped yet.
    bool Create(int monX, int monY, int monW, int monH, std::string* error);

    void Show(bool grabKeyboard = true); // maps above everything; the grab is the search field's
    void Hide();
    bool Visible() const { return visible_; }

    struct InputRect { int x, y, w, h; };
    // Limits pointer input to these rects (window px) with an input shape —
    // the stage strip's cards only; the rest of the strip is click-through.
    void SetInputRects(const InputRect* rects, int count);
    // Follows a monitor change: moves/resizes the sheet (the Launchpad's
    // full-monitor surface, or the stage's strip).
    void MoveResize(int x, int y, int w, int h);

    void MakeCurrent();
    void SwapBuffers();

    // One button or key event, in window pixels. Buttons: 1 left, 3 right,
    // 4/5 wheel (press only), with `press` false on releases. Keys arrive
    // while the grab is held: `key` is the UTF-8 character typed (empty for
    // a key that is not text), and the flags mark the editing keys.
    struct Event
    {
        int x = 0, y = 0;
        int button = 0;
        bool press = true;
        bool escape = false, backspace = false, enter = false;
        std::string key;
    };
    bool Pump(std::vector<Event>* events);

    // The same event hook the dock window takes: the sheet renderer's
    // window-texture set watches its connection.
    void SetEventHook(void (*fn)(void*, const XEvent&), void* ud)
    {
        hook_ = fn;
        hookUd_ = ud;
    }

    void* display = nullptr;  // Display*
    unsigned long window = 0; // Window
    int width() const { return w_; }
    int height() const { return h_; }
    int MonX() const { return monX_; } // where the window sits in root coords
    int MonY() const { return monY_; }

private:
    bool CreateContext(std::string* error);
    void Destroy();
    struct SheetGl;
    SheetGl* gl_ = nullptr;
    int w_ = 0, h_ = 0;
    int monX_ = 0, monY_ = 0;
    bool visible_ = false;
    bool keyboardGrabbed_ = false;
    bool quit_ = false;
    void (*hook_)(void*, const XEvent&) = nullptr;
    void* hookUd_ = nullptr;
};

} // namespace atrium
