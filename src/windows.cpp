#include "windows.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrender.h>

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace atrium {

namespace {

// Xlib's default error handler exits the process. A window that goes away
// between the listing and the Render call is ordinary, not fatal.
int OnXError(Display*, XErrorEvent*) { return 0; }

std::string Lower(std::string s)
{
    for (char& c : s)
        c = char(std::tolower((unsigned char)c));
    return s;
}

// Desktop-file Exec values name the program directly; take its basename and
// strip a trailing " %..." field code list if the caller passed one.
std::string ExecBasename(const std::string& exec)
{
    std::string s = exec;
    // First word only: the executable.
    const size_t sp = s.find_first_of(" \t");
    if (sp != std::string::npos)
        s.resize(sp);
    const size_t slash = s.find_last_of('/');
    if (slash != std::string::npos)
        s = s.substr(slash + 1);
    return Lower(s);
}

int PidOf(Display* d, Window w)
{
    const Atom pidAtom = XInternAtom(d, "_NET_WM_PID", True);
    if (pidAtom == None)
        return 0;
    Atom type = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    int pid = 0;
    if (XGetWindowProperty(d, w, pidAtom, 0, 1, False, XA_CARDINAL, &type, &format, &n, &after,
                           &data) == Success &&
        data)
    {
        if (n >= 1 && format == 32)
            pid = int(*(unsigned long*)data);
        XFree(data);
    }
    return pid;
}

std::string ProcessExe(int pid)
{
    if (pid <= 0)
        return {};
    char link[64];
    snprintf(link, sizeof(link), "/proc/%d/exe", pid);
    char buf[4096];
    const ssize_t n = readlink(link, buf, sizeof(buf) - 1);
    if (n <= 0)
        return {};
    buf[n] = '\0';
    std::string s(buf);
    const size_t slash = s.find_last_of('/');
    return Lower(slash == std::string::npos ? s : s.substr(slash + 1));
}

std::string WindowTitle(Display* d, Window w)
{
    // _NET_WM_NAME (UTF-8) first, then WM_NAME.
    const Atom netName = XInternAtom(d, "_NET_WM_NAME", True);
    const Atom utf8 = XInternAtom(d, "UTF8_STRING", True);
    if (netName != None && utf8 != None)
    {
        Atom type = 0;
        int format = 0;
        unsigned long n = 0, after = 0;
        unsigned char* data = nullptr;
        if (XGetWindowProperty(d, w, netName, 0, 1024, False, utf8, &type, &format, &n, &after,
                               &data) == Success &&
            data)
        {
            std::string s((const char*)data, n);
            XFree(data);
            return s;
        }
    }
    char* name = nullptr;
    std::string s;
    if (XFetchName(d, w, &name) && name)
    {
        s = name;
        XFree(name);
    }
    return s;
}

bool IsMinimized(Display* d, Window w)
{
    const Atom iconic = XInternAtom(d, "WM_STATE", True);
    if (iconic == None)
        return false;
    Atom type = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    bool minimized = false;
    if (XGetWindowProperty(d, w, iconic, 0, 2, False, iconic, &type, &format, &n, &after, &data) ==
            Success &&
        data)
    {
        if (n >= 1 && format == 32)
            minimized = (*(unsigned long*)data == IconicState);
        XFree(data);
    }
    return minimized;
}

} // namespace

std::vector<ClientWindow> ListClientWindows(Display* d)
{
    std::vector<ClientWindow> out;
    if (!d)
        return out;
    XSetErrorHandler(OnXError);
    Window root = DefaultRootWindow(d);
    // Stacking order (bottom to top) approximates most-recently-used order:
    // the window raised last is on top. Windows' bar orders its buttons the same
    // way, so a click cycles through the windows in the order they were used.
    const Atom stacking = XInternAtom(d, "_NET_CLIENT_LIST_STACKING", True);
    const Atom listAtom = stacking != None ? stacking : XInternAtom(d, "_NET_CLIENT_LIST", False);
    Atom type = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(d, root, listAtom, 0, 4096, False, XA_WINDOW, &type, &format, &n, &after,
                           &data) != Success ||
        !data)
        return out;

    Window* ws = (Window*)data;
    // Topmost first.
    for (unsigned long j = n; j > 0; --j)
    {
        const unsigned long i = j - 1;
        XWindowAttributes a;
        if (!XGetWindowAttributes(d, ws[i], &a))
            continue;

        ClientWindow cw;
        cw.id = ws[i];
        cw.width = a.width;
        cw.height = a.height;
        cw.minimized = IsMinimized(d, ws[i]);
        cw.pid = PidOf(d, ws[i]);

        XClassHint ch{};
        if (XGetClassHint(d, ws[i], &ch))
        {
            if (ch.res_class)
            {
                cw.wmClass = Lower(ch.res_class);
                XFree(ch.res_class);
            }
            if (ch.res_name)
                XFree(ch.res_name);
        }
        cw.wmName = WindowTitle(d, ws[i]);
        out.push_back(std::move(cw));
    }
    XFree(data);
    return out;
}

std::vector<ClientWindow> WindowsForApp(const std::vector<ClientWindow>& windows,
                                        const std::string& startupClass, const std::string& exec,
                                        const std::string& desktopId)
{
    std::vector<ClientWindow> out;
    const std::string cls = Lower(startupClass);
    const std::string entryId = Lower(desktopId);
    const std::string exe = ExecBasename(exec);

    // The desktop's own shell windows are never any app's windows.
    auto isShell = [](const std::string& c) {
        return c.compare(0, 10, "dde-shell") == 0 || c.find("deepin") != std::string::npos ||
               c == "kwin" || c.compare(0, 7, "plasmas") == 0;
    };

    // /proc lookups are cached per pid: several windows of one app share it.
    std::unordered_map<int, std::string> exeCache;

    for (const ClientWindow& w : windows)
    {
        if (w.wmClass.empty() || isShell(w.wmClass))
            continue;
        bool match = false;
        if (!cls.empty())
            match = w.wmClass == cls || w.wmClass.find(cls) != std::string::npos;
        // Freedesktop fallback: the entry's file name names the WM_CLASS
        // ("bytedance-feishu.desktop" <-> WM_CLASS "bytedance-feishu").
        if (!match && !entryId.empty())
            match = w.wmClass == entryId || w.wmClass.find(entryId) != std::string::npos;
        if (!match && !exe.empty())
        {
            int pid = w.pid;
            if (pid > 0)
            {
                auto it = exeCache.find(pid);
                if (it == exeCache.end())
                    it = exeCache.emplace(pid, ProcessExe(pid)).first;
                if (!it->second.empty())
                    match = it->second == exe || it->second.find(exe) != std::string::npos;
            }
        }
        if (match)
            out.push_back(w);
    }
    return out;
}

bool CaptureWindowThumbnail(Display* d, unsigned long window, int w, int h, Thumbnail* out)
{
    out->rgba.clear();
    if (!d || w <= 0 || h <= 0)
        return false;

    XSetErrorHandler(OnXError);
    XWindowAttributes a;
    if (!XGetWindowAttributes(d, (Window)window, &a))
        return false;
    if (a.map_state != IsViewable && !IsMinimized(d, (Window)window))
        return false;
    if (a.width <= 0 || a.height <= 0)
        return false;

    XRenderPictFormat* srcFmt = XRenderFindVisualFormat(d, a.visual);
    if (!srcFmt)
        return false;

    // Foreign pictures are read with a bounds check; a window closed between
    // the listing and this call must not take the dock down.
    Display* dd = d;
    Picture src = XRenderCreatePicture(dd, (Window)window, srcFmt, 0, nullptr);
    if (!src)
        return false;

    Pixmap pm = XCreatePixmap(dd, DefaultRootWindow(dd), (unsigned)w, (unsigned)h, 24);
    XRenderPictFormat* dstFmt = XRenderFindStandardFormat(dd, PictStandardRGB24);
    Picture dst = XRenderCreatePicture(dd, pm, dstFmt, 0, nullptr);

    XTransform t = {{{(XFixed)((double)a.width / double(w) * 65536.0), 0, 0},
                     {0, (XFixed)((double)a.height / double(h) * 65536.0), 0},
                     {0, 0, 65536}}};
    XRenderSetPictureTransform(dd, src, &t);
    XRenderSetPictureFilter(dd, src, FilterBilinear, nullptr, 0);
    XRenderComposite(dd, PictOpSrc, src, None, dst, 0, 0, 0, 0, 0, 0, w, h);
    XSync(dd, False);

    XImage* img = XGetImage(dd, pm, 0, 0, (unsigned)w, (unsigned)h, AllPlanes, ZPixmap);
    bool ok = false;
    if (img)
    {
        out->width = a.width;
        out->height = a.height;
        out->rgba.assign(size_t(w) * size_t(h) * 4, 255);
        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                const unsigned long p = XGetPixel(img, x, y);
                uint8_t* px = &out->rgba[(size_t(y) * size_t(w) + size_t(x)) * 4];
                px[0] = uint8_t((p >> 16) & 0xff);
                px[1] = uint8_t((p >> 8) & 0xff);
                px[2] = uint8_t(p & 0xff);
                px[3] = 255;
            }
        }
        XDestroyImage(img);
        ok = true;
    }

    XRenderFreePicture(dd, dst);
    XFreePixmap(dd, pm);
    XRenderFreePicture(dd, src);
    return ok;
}

void ActivateWindow(Display* d, unsigned long window)
{
    if (!d || !window)
        return;
    const Window w = (Window)window;
    const Atom wmState = XInternAtom(d, "_NET_WM_STATE", False);
    const Atom hidden = XInternAtom(d, "_NET_WM_STATE_HIDDEN", False);
    const Atom activeWindow = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);

    // A minimized window needs its hidden state cleared first; the window
    // manager then maps it (EWMH 1.4 §_NET_WM_STATE).
    Atom type = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    bool isHidden = false;
    if (XGetWindowProperty(d, w, wmState, 0, 16, False, XA_ATOM, &type, &format, &n, &after, &data) ==
            Success &&
        data)
    {
        Atom* atoms = (Atom*)data;
        for (unsigned long i = 0; i < n; ++i)
            if (atoms[i] == hidden)
                isHidden = true;
        XFree(data);
    }
    if (isHidden)
    {
        XEvent e{};
        e.xclient.type = ClientMessage;
        e.xclient.window = w;
        e.xclient.message_type = wmState;
        e.xclient.format = 32;
        e.xclient.data.l[0] = 0; // _NET_WM_STATE_REMOVE
        e.xclient.data.l[1] = long(hidden);
        e.xclient.data.l[2] = 0;
        e.xclient.data.l[3] = 1;
        XSendEvent(d, DefaultRootWindow(d), False, SubstructureNotifyMask | SubstructureRedirectMask,
                   &e);
    }

    // The user clicked it: raise and focus, with the taskbar's timestamp.
    XEvent e{};
    e.xclient.type = ClientMessage;
    e.xclient.window = w;
    e.xclient.message_type = activeWindow;
    e.xclient.format = 32;
    e.xclient.data.l[0] = 2; // source: a pager (the dock acts for the user)
    e.xclient.data.l[1] = CurrentTime;
    e.xclient.data.l[2] = 0;
    XSendEvent(d, DefaultRootWindow(d), False, SubstructureNotifyMask | SubstructureRedirectMask, &e);
    XFlush(d);
}

unsigned long ActiveWindow(Display* d)
{
    if (!d)
        return 0;
    const Atom atom = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
    Atom type = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    unsigned long active = 0;
    if (XGetWindowProperty(d, DefaultRootWindow(d), atom, 0, 1, False, XA_WINDOW, &type, &format, &n,
                           &after, &data) == Success &&
        data)
    {
        if (n >= 1 && format == 32)
            active = *(unsigned long*)data;
        XFree(data);
    }
    return active;
}

void MinimizeWindow(Display* d, unsigned long window)
{
    if (!d || !window)
        return;
    XSetErrorHandler(OnXError);
    // ICCCM: a WM_CHANGE_STATE message with IconicState. Every EWMH window
    // manager (KWin included) answers it by minimizing the window.
    XIconifyWindow(d, (Window)window, DefaultScreen(d));
    XFlush(d);
}

void CloseWindow(Display* d, unsigned long window)
{
    if (!d || !window)
        return;
    XEvent e{};
    e.xclient.type = ClientMessage;
    e.xclient.window = (Window)window;
    e.xclient.message_type = XInternAtom(d, "_NET_CLOSE_WINDOW", False);
    e.xclient.format = 32;
    e.xclient.data.l[0] = CurrentTime;
    e.xclient.data.l[1] = 2; // source: a pager
    XSendEvent(d, DefaultRootWindow(d), False, SubstructureNotifyMask | SubstructureRedirectMask, &e);
    XFlush(d);
}

} // namespace atrium
