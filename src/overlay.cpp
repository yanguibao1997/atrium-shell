#include "overlay.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace atrium {

namespace {

// Prefers the primary monitor, then the monitor under the pointer, then the
// virtual screen as a whole — shared by Create and Reprobe (a screen change
// re-runs the same choice). False when RandR reports no monitors.
bool ChooseMonitor(Display* d, Window root, int screenW, int screenH, int* vx, int* vy, int* vw,
                   int* vh)
{
    *vx = 0;
    *vy = 0;
    *vw = screenW;
    *vh = screenH;
    int n = 0;
    if (XRRMonitorInfo* monitors = XRRGetMonitors(d, root, True, &n); monitors && n > 0)
    {
        Window rootRet = 0, childRet = 0;
        int px = -1, py = -1, winXr = 0, winYr = 0;
        unsigned int maskRet = 0;
        const bool havePointer =
            XQueryPointer(d, root, &rootRet, &childRet, &px, &py, &winXr, &winYr, &maskRet);
        const XRRMonitorInfo* chosen = nullptr;
        for (int i = 0; i < n; ++i)
        {
            if (monitors[i].primary)
            {
                chosen = &monitors[i];
                break;
            }
        }
        if (!chosen && havePointer)
        {
            for (int i = 0; i < n; ++i)
            {
                if (px >= monitors[i].x && px < monitors[i].x + monitors[i].width &&
                    py >= monitors[i].y && py < monitors[i].y + monitors[i].height)
                {
                    chosen = &monitors[i];
                    break;
                }
            }
        }
        if (!chosen)
            chosen = &monitors[0];
        *vx = chosen->x;
        *vy = chosen->y;
        *vw = chosen->width;
        *vh = chosen->height;
        XRRFreeMonitors(monitors);
        return true;
    }
    return false;
}

} // namespace

struct OverlayWindow::GlState {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLContext ctx = EGL_NO_CONTEXT;
};

OverlayWindow::~OverlayWindow() { Destroy(); }

bool OverlayWindow::Create(int minWinW, int barH, int margin, int headroom, std::string* error)
{
    Display* d = XOpenDisplay(nullptr);
    if (!d)
    {
        *error = "cannot open the X display";
        return false;
    }
    display = d;
    int screen = DefaultScreen(d);
    Window root = RootWindow(d, screen);
    info.screenW = DisplayWidth(d, screen);
    info.screenH = DisplayHeight(d, screen);

    int evBase = 0, errBase = 0;
    if (!XCompositeQueryExtension(d, &evBase, &errBase))
    {
        *error = "the X Composite extension is required";
        return false;
    }
    if (!XRenderQueryExtension(d, &evBase, &errBase))
    {
        *error = "the X Render extension is required";
        return false;
    }

    info.barW = minWinW;
    info.barH = barH;
    info.winW = minWinW;
    margin_ = margin;
    info.winH = barH + headroom;

    // Choose a 32-bit ARGB visual so the compositor blends premultiplied alpha.
    XVisualInfo vinfoTemplate{};
    vinfoTemplate.screen = screen;
    int count = 0;
    XVisualInfo* visuals = XGetVisualInfo(d, VisualScreenMask, &vinfoTemplate, &count);
    if (!visuals)
    {
        *error = "no visuals";
        return false;
    }
    Visual* visual = nullptr;
    int depth = 0;
    for (int i = 0; i < count; ++i)
    {
        XRenderPictFormat* fmt = XRenderFindVisualFormat(d, visuals[i].visual);
        if (fmt && fmt->type == PictTypeDirect && fmt->direct.alphaMask && visuals[i].depth == 32)
        {
            visual = visuals[i].visual;
            depth = visuals[i].depth;
            break;
        }
    }
    XFree(visuals);
    if (!visual)
    {
        *error = "no 32-bit ARGB visual";
        return false;
    }

    XSetWindowAttributes attrs{};
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.colormap = XCreateColormap(d, root, visual, AllocNone);
    attrs.override_redirect = True;
    attrs.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                       EnterWindowMask | LeaveWindowMask | StructureNotifyMask;
    const unsigned long mask =
        CWBackPixel | CWBorderPixel | CWColormap | CWOverrideRedirect | CWEventMask;

    // Position: bottom of one monitor, centred in it. The virtual screen spans
    // every monitor; centring in that can park the dock off a monitor's edge,
    // where the X server renders nothing (read back as black).
    int vx = 0, vy = 0, vw = info.screenW, vh = info.screenH;
    ChooseMonitor(d, root, info.screenW, info.screenH, &vx, &vy, &vw, &vh);
    info.monX = vx;
    info.monY = vy;
    info.monW = vw;
    info.monH = vh;
    // The window spans the monitor so the preview panel has the whole work
    // area to grow across (Atrium's Place()); never narrower than the capsule.
    info.winW = std::max(info.winW, vw);
    int x = vx + (vw - info.winW) / 2;
    int y = vy + vh - info.winH - margin;
    x = std::max(vx, std::min(x, vx + vw - info.winW));
    y = std::max(vy, std::min(y, vy + vh - info.winH));

    window = XCreateWindow(d, root, x, y, info.winW, info.winH, 0, depth, InputOutput, visual, mask, &attrs);
    if (!window)
    {
        *error = "XCreateWindow failed";
        return false;
    }
    info.winX = x;
    info.winY = y;

    XStoreName(d, window, "Atrium Shell");
    const char* cls = "atrium-shell";
    XClassHint hint{const_cast<char*>(cls), const_cast<char*>(cls)};
    XSetClassHint(d, window, &hint);

    // Above everything, on all desktops, never focusable, not in the taskbar.
    Atom above = XInternAtom(d, "_NET_WM_STATE_ABOVE", False);
    Atom state = XInternAtom(d, "_NET_WM_STATE", False);
    XChangeProperty(d, window, state, XA_ATOM, 32, PropModeReplace, (unsigned char*)&above, 1);

    Atom type = XInternAtom(d, "_NET_WM_WINDOW_TYPE", False);
    // Normal, not DOCK: KWin treats a dock-type window as a panel it may
    // reserve space for and route input around, and the pointer steering away
    // from it made clicks unreachable. Override-redirect + ABOVE already keeps
    // it out of the taskbar and on top without the dock hint.
    Atom normalType = XInternAtom(d, "_NET_WM_WINDOW_TYPE_NORMAL", False);
    XChangeProperty(d, window, type, XA_ATOM, 32, PropModeReplace, (unsigned char*)&normalType, 1);

    Atom desktop = XInternAtom(d, "_NET_WM_DESKTOP", False);
    unsigned long all = 0xFFFFFFFF;
    XChangeProperty(d, window, desktop, XA_CARDINAL, 32, PropModeReplace, (unsigned char*)&all, 1);

    // The input region is set by the main loop (SetInputRect) to the glass
    // capsule: the headroom above it, where magnified icons and the hover
    // label rise, must be click-through to the windows below.

    XMapRaised(d, window);
    XFlush(d);

    // EGL on the X window. Prefer desktop GL.
    if (!CreateWindowOnArgbVisual(error))
        return false;

    printf("[overlay] screen %dx%d, window %dx%d at (%d,%d)\n", info.screenW, info.screenH,
           info.winW, info.winH, info.winX, info.winY);
    return true;
}

bool OverlayWindow::CreateWindowOnArgbVisual(std::string* error)
{
    auto* gl = new GlState();
    gl_ = gl;

    PFNEGLGETPLATFORMDISPLAYEXTPROC getPlatformDisplay =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay edpy;
    if (getPlatformDisplay)
        edpy = getPlatformDisplay(EGL_PLATFORM_X11_KHR, display, nullptr);
    else
        edpy = eglGetDisplay((EGLNativeDisplayType)display);

    if (edpy == EGL_NO_DISPLAY)
    {
        *error = "eglGetDisplay failed";
        return false;
    }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(edpy, &major, &minor))
    {
        *error = "eglInitialize failed";
        return false;
    }
    gl->dpy = edpy;

    if (!eglBindAPI(EGL_OPENGL_API))
    {
        *error = "eglBindAPI(OpenGL) failed";
        return false;
    }

    const EGLint cfgAttrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE,
                               EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                               EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 0,
                               EGL_STENCIL_SIZE, 0, EGL_NONE};
    EGLConfig cfg = nullptr;
    EGLint n = 0;
    if (!eglChooseConfig(edpy, cfgAttrs, &cfg, 1, &n) || n == 0)
    {
        *error = "no EGL config with RGBA8 + window";
        return false;
    }

    EGLint ctxAttrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2,
                         EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
                         EGL_NONE};
    gl->ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, ctxAttrs);
    if (gl->ctx == EGL_NO_CONTEXT)
    {
        // Fall back to any GL context.
        gl->ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, nullptr);
    }
    if (gl->ctx == EGL_NO_CONTEXT)
    {
        *error = "eglCreateContext failed";
        return false;
    }

    gl->surf = eglCreateWindowSurface(edpy, cfg, (EGLNativeWindowType)window, nullptr);
    if (gl->surf == EGL_NO_SURFACE)
    {
        *error = "eglCreateWindowSurface failed";
        return false;
    }
    glReady_ = true;
    printf("[overlay] EGL %d.%d ready\n", major, minor);
    return true;
}

void OverlayWindow::MakeCurrent()
{
    if (gl_ && gl_->dpy != EGL_NO_DISPLAY)
        eglMakeCurrent(gl_->dpy, gl_->surf, gl_->surf, gl_->ctx);
}

void OverlayWindow::SwapBuffers()
{
    if (gl_ && gl_->dpy != EGL_NO_DISPLAY)
        eglSwapBuffers(gl_->dpy, gl_->surf);
}

bool OverlayWindow::Pump(std::vector<Click>* clicks)
{
    Display* d = (Display*)display;
    while (XPending(d) > 0)
    {
        XEvent e;
        XNextEvent(d, &e);
        if (hook_)
            hook_(hookUd_, e);
        // Quit on a message to THIS window (the WM's delete protocol). Root
        // broadcasts (_NET_ACTIVE_WINDOW, _NET_RESTACK_WINDOW — delivered here
        // because the wintex layer selects SubstructureNotify on the root for
        // stack tracking) must not kill the surface.
        if (e.type == ClientMessage && e.xclient.window == window)
            quit_ = true;
        else if (e.type == ButtonPress && clicks &&
                 (e.xbutton.button == Button1 || e.xbutton.button == Button3 ||
                  e.xbutton.button == Button4 || e.xbutton.button == Button5))
        {
            clicks->push_back(
                Click{e.xbutton.x, e.xbutton.y, int(e.xbutton.button), true});
        }
        else if (e.type == ButtonRelease && clicks &&
                 (e.xbutton.button == Button1 || e.xbutton.button == Button3))
        {
            // Releases matter to the menu (Atrium picks on release); the dock's
            // own activate-on-click runs on presses only.
            clicks->push_back(
                Click{e.xbutton.x, e.xbutton.y, int(e.xbutton.button), false});
        }
    }
    return !quit_;
}

void OverlayWindow::SetInputRect(int x, int y, int w, int h)
{
    const InputRect r{x, y, w, h};
    SetInputRects(&r, 1);
}

void OverlayWindow::SetInputRects(const InputRect* rects, int count)
{
    if (!display || !window)
        return;
    Display* d = (Display*)display;
    std::vector<XRectangle> xs;
    xs.reserve(size_t(std::max(0, count)));
    for (int i = 0; i < count; ++i)
    {
        XRectangle r{};
        r.x = (short)std::clamp(rects[i].x, 0, 32767);
        r.y = (short)std::clamp(rects[i].y, 0, 32767);
        r.width = (unsigned short)std::clamp(rects[i].w, 0, 32767);
        r.height = (unsigned short)std::clamp(rects[i].h, 0, 32767);
        if (r.width > 0 && r.height > 0)
            xs.push_back(r);
    }
    if (xs.empty())
    {
        // No input at all: the whole window is click-through. XShape wants at
        // least one rectangle, so use a zero-size one.
        XRectangle empty{0, 0, 0, 0};
        XShapeCombineRectangles(d, (Window)window, ShapeInput, 0, 0, &empty, 1, ShapeSet,
                                Unsorted);
    }
    else
    {
        XShapeCombineRectangles(d, (Window)window, ShapeInput, 0, 0, xs.data(), int(xs.size()),
                                ShapeSet, Unsorted);
    }
    XFlush(d);
}

// Re-reads the monitor layout — a screen was plugged, unplugged or
// re-arranged. False when the chosen monitor is unchanged; otherwise the
// window has been moved/resized onto the new choice and `info` updated.
bool OverlayWindow::Reprobe()
{
    if (!display || !window)
        return false;
    Display* d = (Display*)display;
    Window root = RootWindow(d, DefaultScreen(d));
    int vx = 0, vy = 0, vw = 0, vh = 0;
    if (!ChooseMonitor(d, root, info.screenW, info.screenH, &vx, &vy, &vw, &vh))
        return false;
    if (vx == info.monX && vy == info.monY && vw == info.monW && vh == info.monH)
        return false;
    info.monX = vx;
    info.monY = vy;
    info.monW = vw;
    info.monH = vh;
    // The window spans the monitor (never narrower than the capsule), the
    // same geometry rule Create used.
    info.winW = std::max(info.barW, vw);
    int x = vx + (vw - info.winW) / 2;
    int y = vy + vh - info.winH - margin_;
    x = std::max(vx, std::min(x, vx + vw - info.winW));
    y = std::max(vy, std::min(y, vy + vh - info.winH));
    info.winX = x;
    info.winY = y;
    XMoveResizeWindow(d, (Window)window, x, y, info.winW, info.winH);
    XFlush(d);
    printf("[overlay] re-anchored: window %dx%d at (%d,%d), monitor %dx%d at (%d,%d)\n",
           info.winW, info.winH, x, y, vw, vh, vx, vy);
    return true;
}

void OverlayWindow::Destroy()
{
    if (gl_)
    {
        if (gl_->dpy != EGL_NO_DISPLAY)
        {
            eglMakeCurrent(gl_->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (gl_->surf != EGL_NO_SURFACE)
                eglDestroySurface(gl_->dpy, gl_->surf);
            if (gl_->ctx != EGL_NO_CONTEXT)
                eglDestroyContext(gl_->dpy, gl_->ctx);
            eglTerminate(gl_->dpy);
        }
        delete gl_;
        gl_ = nullptr;
    }
    if (display)
    {
        Display* d = (Display*)display;
        if (window)
            XDestroyWindow(d, window);
        XCloseDisplay(d);
        display = nullptr;
        window = 0;
    }
}

// --- SheetWindow (the Launchpad) -------------------------------------------

struct SheetWindow::SheetGl {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLContext ctx = EGL_NO_CONTEXT;
};

SheetWindow::~SheetWindow() { Destroy(); }

bool SheetWindow::Create(int monX, int monY, int monW, int monH, std::string* error)
{
    Display* d = XOpenDisplay(nullptr);
    if (!d)
    {
        *error = "cannot open the X display";
        return false;
    }
    display = d;
    int screen = DefaultScreen(d);
    Window root = RootWindow(d, screen);
    w_ = monW;
    h_ = monH;
    monX_ = monX;
    monY_ = monY;

    int evBase = 0, errBase = 0;
    if (!XRenderQueryExtension(d, &evBase, &errBase))
    {
        *error = "the X Render extension is required";
        return false;
    }

    // The same 32-bit ARGB visual the dock window uses.
    XVisualInfo vinfoTemplate{};
    vinfoTemplate.screen = screen;
    int count = 0;
    XVisualInfo* visuals = XGetVisualInfo(d, VisualScreenMask, &vinfoTemplate, &count);
    if (!visuals)
    {
        *error = "no visuals";
        return false;
    }
    Visual* visual = nullptr;
    int depth = 0;
    for (int i = 0; i < count; ++i)
    {
        XRenderPictFormat* fmt = XRenderFindVisualFormat(d, visuals[i].visual);
        if (fmt && fmt->type == PictTypeDirect && fmt->direct.alphaMask && visuals[i].depth == 32)
        {
            visual = visuals[i].visual;
            depth = visuals[i].depth;
            break;
        }
    }
    XFree(visuals);
    if (!visual)
    {
        *error = "no 32-bit ARGB visual";
        return false;
    }

    XSetWindowAttributes attrs{};
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.colormap = XCreateColormap(d, root, visual, AllocNone);
    attrs.override_redirect = True;
    attrs.event_mask = ButtonPressMask | ButtonReleaseMask | KeyPressMask | PointerMotionMask;
    const unsigned long mask =
        CWBackPixel | CWBorderPixel | CWColormap | CWOverrideRedirect | CWEventMask;
    window = XCreateWindow(d, root, monX, monY, monW, monH, 0, depth, InputOutput, visual, mask,
                           &attrs);
    if (!window)
    {
        *error = "XCreateWindow failed";
        return false;
    }

    XStoreName(d, window, "Atrium Launchpad");
    Atom above = XInternAtom(d, "_NET_WM_STATE_ABOVE", False);
    Atom state = XInternAtom(d, "_NET_WM_STATE", False);
    XChangeProperty(d, window, state, XA_ATOM, 32, PropModeReplace, (unsigned char*)&above, 1);

    // Hidden until the dock opens it.
    return CreateContext(error);
}

bool SheetWindow::CreateContext(std::string* error)
{
    auto* gl = new SheetGl();
    gl_ = gl;
    auto getPlatformDisplay =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay edpy;
    if (getPlatformDisplay)
        edpy = getPlatformDisplay(EGL_PLATFORM_X11_KHR, display, nullptr);
    else
        edpy = eglGetDisplay((EGLNativeDisplayType)display);
    EGLint major = 0, minor = 0;
    if (edpy == EGL_NO_DISPLAY || !eglInitialize(edpy, &major, &minor))
    {
        *error = "eglInitialize failed";
        return false;
    }
    gl->dpy = edpy;
    if (!eglBindAPI(EGL_OPENGL_API))
    {
        *error = "eglBindAPI(OpenGL) failed";
        return false;
    }

    const EGLint cfgAttrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE,
                               EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                               EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 0,
                               EGL_STENCIL_SIZE, 0, EGL_NONE};
    EGLConfig cfg = nullptr;
    EGLint n = 0;
    if (!eglChooseConfig(edpy, cfgAttrs, &cfg, 1, &n) || n == 0)
    {
        *error = "no EGL config with RGBA8 + window";
        return false;
    }

    EGLint ctxAttrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2,
                         EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
                         EGL_NONE};
    gl->ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, ctxAttrs);
    if (gl->ctx == EGL_NO_CONTEXT)
        gl->ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, nullptr);
    if (gl->ctx == EGL_NO_CONTEXT)
    {
        *error = "eglCreateContext failed";
        return false;
    }

    // The surface exists before the window is mapped; Mesa renders to it and
    // the first swap after Show() lands on screen.
    gl->surf = eglCreateWindowSurface(edpy, cfg, (EGLNativeWindowType)window, nullptr);
    if (gl->surf == EGL_NO_SURFACE)
    {
        *error = "eglCreateWindowSurface failed";
        return false;
    }
    return true;
}

void SheetWindow::Show(bool grabKeyboard)
{
    if (!display || !window || visible_)
        return;
    Display* d = (Display*)display;
    XMapRaised(d, window);
    XFlush(d);
    // The grab gives the search field the keyboard while the sheet is up, the
    // way a menu owns it; released at Hide(). The stage strip skips it — it
    // stays up while other apps are used.
    keyboardGrabbed_ = grabKeyboard &&
        XGrabKeyboard(d, window, True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess;
    visible_ = true;
}

void SheetWindow::SetInputRects(const InputRect* rects, int count)
{
    if (!display || !window)
        return;
    Display* d = (Display*)display;
    int evBase = 0, errBase = 0;
    if (!XShapeQueryExtension(d, &evBase, &errBase))
        return;
    if (count <= 0)
    {
        // Nothing takes input (an empty strip, a closing strip).
        XRectangle empty{};
        XShapeCombineRectangles(d, window, ShapeInput, 0, 0, &empty, 1, ShapeSet, 0);
        return;
    }
    std::vector<XRectangle> xs(count);
    for (int i = 0; i < count; ++i)
        xs[(size_t)i] = {short(rects[i].x), short(rects[i].y),
                         static_cast<unsigned short>(std::max(rects[i].w, 0)),
                         static_cast<unsigned short>(std::max(rects[i].h, 0))};
    XShapeCombineRectangles(d, window, ShapeInput, 0, 0, xs.data(), count, ShapeSet, 0);
}

void SheetWindow::Hide()
{
    if (!display || !window)
        return;
    Display* d = (Display*)display;
    if (keyboardGrabbed_)
    {
        XUngrabKeyboard(d, CurrentTime);
        keyboardGrabbed_ = false;
    }
    XUnmapWindow(d, window);
    XFlush(d);
    visible_ = false;
}

// Follows a monitor change: the EGL surface adapts to the resized native
// window (Mesa re-allocates on the next swap), the shaders take the new size
// via GlRenderer::SetSize.
void SheetWindow::MoveResize(int x, int y, int w, int h)
{
    if (!display || !window)
        return;
    Display* d = (Display*)display;
    XMoveResizeWindow(d, window, x, y, w, h);
    w_ = w;
    h_ = h;
    monX_ = x;
    monY_ = y;
    XFlush(d);
}

void SheetWindow::MakeCurrent()
{
    if (gl_ && gl_->dpy != EGL_NO_DISPLAY)
        eglMakeCurrent(gl_->dpy, gl_->surf, gl_->surf, gl_->ctx);
}

void SheetWindow::SwapBuffers()
{
    if (gl_ && gl_->dpy != EGL_NO_DISPLAY)
        eglSwapBuffers(gl_->dpy, gl_->surf);
}

bool SheetWindow::Pump(std::vector<Event>* events)
{
    Display* d = (Display*)display;
    while (XPending(d) > 0)
    {
        XEvent e;
        XNextEvent(d, &e);
        if (hook_)
            hook_(hookUd_, e);
        // Quit on a message to THIS window (the WM's delete protocol). Root
        // broadcasts (_NET_ACTIVE_WINDOW, _NET_RESTACK_WINDOW — delivered here
        // because the wintex layer selects SubstructureNotify on the root for
        // stack tracking) must not kill the surface.
        if (e.type == ClientMessage && e.xclient.window == window)
            quit_ = true;
        else if (e.type == ButtonPress && events &&
                 (e.xbutton.button == Button1 || e.xbutton.button == Button3 ||
                  e.xbutton.button == Button4 || e.xbutton.button == Button5))
        {
            events->push_back(Event{e.xbutton.x, e.xbutton.y, int(e.xbutton.button), true, false,
                                    false, false, {}});
        }
        else if (e.type == ButtonRelease && events &&
                 (e.xbutton.button == Button1 || e.xbutton.button == Button3))
        {
            events->push_back(Event{e.xbutton.x, e.xbutton.y, int(e.xbutton.button), false, false,
                                    false, false, {}});
        }
        else if (e.type == KeyPress && events)
        {
            Event ev;
            ev.button = 0;
            char buf[32] = {};
            KeySym sym = 0;
            const int n = XLookupString(&e.xkey, buf, sizeof(buf) - 1, &sym, nullptr);
            if (sym == XK_Escape)
                ev.escape = true;
            else if (sym == XK_BackSpace)
                ev.backspace = true;
            else if (sym == XK_Return || sym == XK_KP_Enter)
                ev.enter = true;
            else if (n > 0)
                ev.key.assign(buf, size_t(n));
            events->push_back(ev);
        }
    }
    return !quit_;
}

void SheetWindow::Destroy()
{
    if (gl_)
    {
        if (gl_->dpy != EGL_NO_DISPLAY)
        {
            if (gl_->surf != EGL_NO_SURFACE)
                eglDestroySurface(gl_->dpy, gl_->surf);
            if (gl_->ctx != EGL_NO_CONTEXT)
                eglDestroyContext(gl_->dpy, gl_->ctx);
            eglMakeCurrent(gl_->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            // EGLDisplay is cached per native display; terminating here would
            // tear down the dock's context too.
        }
        delete gl_;
        gl_ = nullptr;
    }
    if (display)
    {
        Display* d = (Display*)display;
        if (window)
            XDestroyWindow(d, window);
        XCloseDisplay(d);
        display = nullptr;
        window = 0;
    }
}

// Reads the composited root window through XComposite, which includes every
// other window but not ours (it is an override-redirect child, not part of the
// redirected tree). XGetImage on the named pixmap gives premultiplied ARGB.
// Reads the desktop behind the window without our own pixels in it.
//
// X11 has no WDA_EXCLUDEFROMCAPTURE. Hiding our window for the capture would
// exclude it, but the blink is visible, so that is not an option; the caller
// instead rebuilds the backdrop from the window stack and skips our own window.
unsigned char* CaptureRootRegion(void* display, unsigned long root, int x, int y, int w, int h,
                                 unsigned long* selfWindow, int* outStride)
{
    Display* d = (Display*)display;
    if (!d || w <= 0 || h <= 0)
        return nullptr;

    (void)selfWindow; // the caller excludes our own pixels (see CaptureStack)
    XImage* img = XGetImage(d, (Window)root, x, y, w, h, AllPlanes, ZPixmap);

    if (!img)
        return nullptr;

    const int stride = w * 4;
    unsigned char* out = (unsigned char*)malloc(size_t(stride) * h);
    if (!out)
    {
        XDestroyImage(img);
        return nullptr;
    }

    // Copy straight from the image's own pixel data. On a 32-bit TrueColor
    // root the layout is already BGRX, which is what GL_RGBA on little-endian
    // reads as RGBA.
    if (img->bits_per_pixel == 32 && img->byte_order == LSBFirst)
    {
        for (int row = 0; row < h; ++row)
        {
            const unsigned char* src = (const unsigned char*)img->data + row * img->bytes_per_line;
            unsigned char* dst = out + row * stride;
            memcpy(dst, src, size_t(w) * 4);
            for (int col = 0; col < w; ++col)
                dst[col * 4 + 3] = 255;
        }
    }
    else
    {
        for (int row = 0; row < h; ++row)
        {
            unsigned char* dst = out + row * stride;
            for (int col = 0; col < w; ++col)
            {
                const unsigned long p = XGetPixel(img, col, row);
                dst[col * 4 + 0] = (p >> 16) & 0xff;
                dst[col * 4 + 1] = (p >> 8) & 0xff;
                dst[col * 4 + 2] = p & 0xff;
                dst[col * 4 + 3] = 255;
            }
        }
    }
    XDestroyImage(img);
    *outStride = stride;
    return out;
}

} // namespace atrium
