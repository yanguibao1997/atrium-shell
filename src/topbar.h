// The macOS-style top bar (path A): a 44 px strip along one monitor's top
// edge — the menu-bar slot the deepin taskbar vacated when it was set to
// "keep hidden". Software-composited: no GL context and no backdrop helper
// (the glass material is KWin's blur-behind, and the only pixels we ever
// touch are our own strip), redrawn on demand only — a clock minute tick, a
// hover or press change, an expose.
//
// Window architecture (validated live on this machine with a standalone
// probe): the bar is a MANAGED (non-override-redirect) window typed
// _NET_WM_WINDOW_TYPE_DOCK with _NET_WM_STRUT_PARTIAL set before mapping.
// KWin honours that strut — the workarea's top edge returns to 44 px while
// the bar is mapped, exactly where the deepin bar kept it — and it IGNORES
// struts on override-redirect windows, which is why the dock's own window
// class could not be reused. Maximised windows and the desktop therefore
// behave as if the deepin bar were showing again; when the bar retreats, the
// strut is deleted and the workarea grows back.
//
// Fullscreen retreat: the managed-window list is polled (500 ms cadence, the
// same timer as the monitor poll) for any window carrying
// _NET_WM_STATE_FULLSCREEN; while one exists — and while a sheet surface (the
// Launchpad, the control centre, the settings panel) covers the monitor —
// the bar unmaps and clears its strut. Its name carries "Atrium", so the
// capture helpers' IsOurs() never paints it into a backdrop.
#pragma once

#include <X11/Xlib.h>

#include <string>
#include <vector>

#include "text.h"

namespace atrium {

// The bar's content model: the "Atrium" label at the left (the settings
// entry) and the clock at the right. The layout is computed from the
// rasterised ink, so the hit rects match what is on screen.
class TopBarModel
{
public:
    // Re-lays the items out for a bar of this size (re-rasterising the
    // static label if it is not there yet).
    void SetBarSize(int w, int h);
    // Re-renders the clock when the minute changed; true then (the caller
    // marks the bar dirty).
    bool TickClock();
    // 0 = the Atrium label, 1 = the clock, -1 = none.
    int ItemAt(float x, float y) const;
    void SetHover(int item) { hover_ = item; }
    void SetPress(int item) { press_ = item; }
    int Hover() const { return hover_; }
    int Press() const { return press_; }

    // One laid-out string: its ink plus where the window composites it.
    struct Item
    {
        std::string text;
        TextImage ink;
        float x = 0, y = 0;                   // the ink's top-left, window coords
        float hx = 0, hy = 0, hw = 0, hh = 0; // the hover/click rect around it
    };
    const Item& item(int i) const { return items_[size_t(i)]; }

    static constexpr int kAtrium = 0;
    static constexpr int kClock = 1;

private:
    void Relayout();
    Item items_[2];
    int barW_ = 0, barH_ = 0;
    int hover_ = -1, press_ = -1;
};

// The managed dock-type window strip. Software compositing: the plate, the
// hover tint and the text are blended into one BGRA buffer and put onto the
// window with XPutImage — under the compositor that is an atomic content
// update, the same zero-flicker property the GL windows get from swapping a
// finished frame.
class TopBarWindow
{
public:
    ~TopBarWindow() { Destroy(); }

    bool Create(int x, int y, int w, int h, std::string* error);
    void Destroy();

    struct Event
    {
        int x = 0, y = 0;   // window-local, for the pointer events
        bool press = false; // ButtonPress (true) / ButtonRelease
        bool enter = false, leave = false, motion = false;
        bool expose = false;
    };
    // Drains queued events; false once the window was destroyed (exit).
    bool Pump(std::vector<Event>* out);

    void Redraw(const TopBarModel& m);
    void MoveResize(int x, int y, int w, int h);

    // The top strut reserves this bar's height along the monitor's top edge
    // only — _NET_WM_STRUT_PARTIAL's x range, never the global
    // _NET_WM_STRUT, which would also shave the other monitors' workareas.
    // Set before (and while) the bar is mapped, deleted when it retreats.
    void SetStrut(bool on);
    void Map();
    void Unmap();
    bool Mapped() const { return mapped_; }

    void* display = nullptr; // Display*, void* like the other windows
    Window window = 0;

    // True while any managed window is fullscreen (the bar must retreat).
    static bool AnyFullscreen(Display* d);

private:
    void Compose(const TopBarModel& m); // paints buf_
    void BlendInk(const TextImage& ink, int x, int y);
    void RoundedTint(int x, int y, int w, int h, bool pressed);
    void PutImage(); // buf_ -> window

    Display* d_ = nullptr;
    Window w_ = 0;
    GC gc_ = nullptr;
    Visual* visual_ = nullptr;
    Colormap cmap_ = 0;
    int x_ = 0, y_ = 0, wd_ = 0, ht_ = 0;
    std::vector<uint8_t> buf_; // BGRA, premultiplied
    bool mapped_ = false;
};

} // namespace atrium
