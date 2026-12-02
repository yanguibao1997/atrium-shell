// Live GPU textures of the windows behind a glass surface.
//
// The X11 equivalent of the Windows original's DXGI Desktop Duplication: every
// KWin-managed window has a redirected pixmap (XCompositeNameWindowPixmap) and
// Mesa/glamor shares that pixmap's GPU memory with us through
// eglCreateImageKHR(EGL_NATIVE_PIXMAP_KHR) — verified live on this machine
// (samples of a repainting page changed between frames; zero CPU readback).
// The glass therefore refracts what the applications draw, in sync, and the
// shared-memory capture helper becomes unnecessary.
//
// This class watches the window stack (root SubstructureNotify) and Damage
// events, binds the windows that overlap the region of interest, and hands the
// renderer the top-down list to composite. Stack walks carry no pixel reads —
// a walk is a few XCB round trips, so the X server's serialized readback, the
// machine's scarcest resource with the old helper, is simply never used.
#pragma once

#include <X11/Xlib.h>
#include <EGL/egl.h>
#include <X11/extensions/Xdamage.h>

#include <chrono>
#include <string>
#include <unordered_map>
#include <vector>

namespace atrium {

class WindowTextureSet
{
public:
    WindowTextureSet() = default;
    ~WindowTextureSet();
    WindowTextureSet(const WindowTextureSet&) = delete;
    WindowTextureSet& operator=(const WindowTextureSet&) = delete;

    // Selects root SubstructureNotify on this connection. `served` is the
    // glass surface's own window — never bound.
    bool Init(Display* d, Window served);
    // The region of interest, in root coordinates.
    void SetRegion(int x, int y, int w, int h);
    // Every X event of this connection passes through here (damage, stack
    // changes); irrelevant ones are ignored.
    void NoteEvent(const XEvent& e);

    // Rebuilds the stack list when events asked for it (or the heartbeat came
    // due), re-names pixmaps, (re)creates bindings and damage watches. Must
    // run with the renderer's context current (binding uploads textures).
    // Returns false when EGL image import is unusable here — the caller then
    // falls back to the shared-memory helper.
    bool Refresh(EGLDisplay ed, EGLContext ec);

    // One window's live texture. The list is topmost first; rects are in root
    // coordinates. Valid after Refresh.
    struct Entry
    {
        unsigned tex = 0;
        int x = 0, y = 0, w = 0, h = 0;
    };
    const std::vector<Entry>& Entries() const { return entries_; }

    // Bumped by every damage/stack event: the render gate compares it against
    // the value it last composited, exactly like the helper's frame sequence.
    unsigned long DamageGen() const { return damageGen_; }

    bool Broken() const { return broken_; }

private:
    struct Attr
    {
        bool ok = false, viewable = false, ours = false;
        int x = 0, y = 0, width = 0, height = 0, depth = 0;
    };
    struct Binding
    {
        Pixmap px = 0;
        EGLImage img = nullptr;
        unsigned tex = 0;
        int x = 0, y = 0, w = 0, h = 0;
    };
    // One XDamage watch: the drawable (a client child of a KWin frame — the
    // frame itself never reports its client's repaints) and its root position
    // at the last walk, for rootifying nothing — the texture path needs no
    // rectangles, only the fact that content changed.
    struct Watch
    {
        Damage dmg = 0;
    };

    bool IsOurs(Window w);
    bool Walk(std::vector<Window>* orderOut, std::vector<Attr>* attrsOut);
    void SyncDamages(const std::vector<Window>& ids, const std::vector<Attr>& kids);
    void Drop(Window w);

    Display* d_ = nullptr;
    Window root_ = 0;
    Window served_ = 0;
    int rx_ = 0, ry_ = 0, rw_ = 0, rh_ = 0;
    bool broken_ = false;

    bool dirty_ = true;   // a stack change needs a walk
    unsigned long damageGen_ = 0;
    long holeFloor_ = -1; // pixels our own windows make unpaintable
    std::chrono::steady_clock::time_point lastWalk_ =
        std::chrono::steady_clock::time_point::min();

    std::unordered_map<Window, std::string> names_; // WM_NAME per window id
    std::unordered_map<Window, Binding> bound_;     // live texture per toplevel
    std::vector<Entry> entries_;                    // topmost first
    std::unordered_map<Window, Watch> damages_;     // content watch per client child
    int damageEvBase_ = -1;                         // the Damage extension's event code base
};

} // namespace atrium
