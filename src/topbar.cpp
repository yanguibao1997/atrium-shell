#include "topbar.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrender.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace atrium {
namespace {

constexpr float kBarPx = 13.f;    // the clock and label font size
constexpr float kPadX = 16.f;     // the bar's edge margin
constexpr float kItemPadX = 10.f; // the hover rect's padding around the ink
constexpr float kHoverH = 30.f;   // the hover rect's height
constexpr float kHoverR = 8.f;    // its corner radius
// The plate: a dark translucent strip the blur-behind shows through (Atrium's
// night material tones). Premultiplied below.
constexpr int kPlateR = 18, kPlateG = 20, kPlateB = 26, kPlateA = 140;
constexpr int kHoverA = 26;        // the white hover tint's alpha
constexpr int kPressedA = 44;      // while a press is held on the item

// tm_wday is 0=Sunday; the bar spells the weekdays the deepin bar did.
const char* const kWeekdays[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

} // namespace

// ---------------------------------------------------------------- model --

void TopBarModel::SetBarSize(int w, int h)
{
    if (w == barW_ && h == barH_)
        return;
    barW_ = w;
    barH_ = h;
    Relayout();
}

bool TopBarModel::TickClock()
{
    char buf[64];
    const time_t now = time(nullptr);
    struct tm lt {};
    localtime_r(&now, &lt);
    snprintf(buf, sizeof buf, "%s %d月%d日 %02d:%02d", kWeekdays[lt.tm_wday], lt.tm_mon + 1,
             lt.tm_mday, lt.tm_hour, lt.tm_min);
    if (items_[kClock].text == buf)
        return false;
    items_[kClock].text = buf;
    items_[kClock].ink = RenderText(buf, kBarPx, "Sans:lang=zh-cn");
    Relayout();
    return true;
}

void TopBarModel::Relayout()
{
    // The static label rasterises once, on the first layout.
    if (items_[kAtrium].ink.rgba.empty())
    {
        items_[kAtrium].text = "Atrium";
        items_[kAtrium].ink = RenderText("Atrium", kBarPx, "Sans");
    }
    const float cy = barH_ * 0.5f;
    for (size_t i = 0; i < 2; ++i)
    {
        Item& it = items_[i];
        if (it.ink.height <= 0)
            continue;
        it.y = std::round(cy - it.ink.height * 0.5f);
        // The label sits at the bar's left edge; the clock hugs the right.
        it.x = i == kAtrium ? kPadX : std::round(float(barW_) - kPadX - float(it.ink.width));
        it.hx = it.x - kItemPadX;
        it.hw = float(it.ink.width) + kItemPadX * 2.f;
        it.hy = std::round(cy - kHoverH * 0.5f);
        it.hh = kHoverH;
    }
}

int TopBarModel::ItemAt(float x, float y) const
{
    for (size_t i = 0; i < 2; ++i)
    {
        const Item& it = items_[i];
        if (x >= it.hx && x < it.hx + it.hw && y >= it.hy && y < it.hy + it.hh)
            return int(i);
    }
    return -1;
}

// --------------------------------------------------------------- window --

bool TopBarWindow::Create(int x, int y, int w, int h, std::string* error)
{
    d_ = XOpenDisplay(nullptr);
    if (!d_)
    {
        if (error)
            *error = "no display";
        return false;
    }
    const int screen = DefaultScreen(d_);
    Window root = DefaultRootWindow(d_);

    // The 32-bit ARGB visual, as the dock's window picks it.
    XVisualInfo tmpl{};
    tmpl.screen = screen;
    int count = 0;
    XVisualInfo* visuals = XGetVisualInfo(d_, VisualScreenMask, &tmpl, &count);
    if (visuals)
    {
        for (int i = 0; i < count; ++i)
        {
            XRenderPictFormat* fmt = XRenderFindVisualFormat(d_, visuals[i].visual);
            if (fmt && fmt->type == PictTypeDirect && fmt->direct.alphaMask &&
                visuals[i].depth == 32)
            {
                visual_ = visuals[i].visual;
                break;
            }
        }
        XFree(visuals);
    }
    if (!visual_)
    {
        if (error)
            *error = "no 32-bit ARGB visual";
        XCloseDisplay(d_);
        d_ = nullptr;
        return false;
    }

    // MANAGED — override_redirect stays false: kwin only honours struts on
    // windows it manages, and the dock type puts the bar above the normal
    // layer without any state juggling.
    x_ = x;
    y_ = y;
    wd_ = w;
    ht_ = h;
    cmap_ = XCreateColormap(d_, root, visual_, AllocNone);
    XSetWindowAttributes attrs{};
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.colormap = cmap_;
    attrs.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                       EnterWindowMask | LeaveWindowMask | StructureNotifyMask;
    w_ = XCreateWindow(d_, root, x, y, w, h, 0, 32, InputOutput, visual_,
                       CWBackPixel | CWBorderPixel | CWColormap | CWEventMask, &attrs);
    if (!w_)
    {
        if (error)
            *error = "XCreateWindow failed";
        XFreeColormap(d_, cmap_);
        XCloseDisplay(d_);
        d_ = nullptr;
        return false;
    }
    gc_ = XCreateGC(d_, w_, 0, nullptr);

    // Everything the WM needs BEFORE mapping, so the first frame of the bar
    // already carries its identity, its strut and its blur.
    XStoreName(d_, w_, "Atrium TopBar"); // "Atrium": the capture helpers skip us
    XClassHint ch{};
    ch.res_name = const_cast<char*>("atrium-topbar");
    ch.res_class = const_cast<char*>("AtriumShell");
    XSetClassHint(d_, w_, &ch);
    const Atom typeAtom = XInternAtom(d_, "_NET_WM_WINDOW_TYPE", False);
    const Atom dockAtom = XInternAtom(d_, "_NET_WM_WINDOW_TYPE_DOCK", False);
    XChangeProperty(d_, w_, typeAtom, XA_ATOM, 32, PropModeReplace,
                    (const unsigned char*)&dockAtom, 1);
    // KWin's blur effect samples the scene behind the window wherever this is
    // set — the bar's glass material, with no backdrop helper of our own.
    const Atom blurAtom = XInternAtom(d_, "_KDE_NET_WM_BLUR_BEHIND", False);
    const long one = 1;
    XChangeProperty(d_, w_, blurAtom, XA_CARDINAL, 32, PropModeReplace,
                    (const unsigned char*)&one, 1);
    XFlush(d_);
    display = d_;
    window = w_;
    return true;
}

void TopBarWindow::Destroy()
{
    if (d_ && w_)
    {
        SetStrut(false);
        XDestroyWindow(d_, w_);
        XFlush(d_);
    }
    if (d_)
    {
        if (gc_)
            XFreeGC(d_, gc_);
        if (cmap_)
            XFreeColormap(d_, cmap_);
        XCloseDisplay(d_);
    }
    d_ = nullptr;
    w_ = 0;
    gc_ = nullptr;
    cmap_ = 0;
    display = nullptr;
    window = 0;
    mapped_ = false;
}

void TopBarWindow::SetStrut(bool on)
{
    if (!d_ || !w_)
        return;
    const Atom atom = XInternAtom(d_, "_NET_WM_STRUT_PARTIAL", False);
    if (on)
    {
        // {left, right, top, bottom, left_start, left_end, right_start,
        //  right_end, top_start, top_end, bottom_start, bottom_end}: the top
        // reservation spans this monitor's x range only — the other monitors
        // keep their full height (a global _NET_WM_STRUT would shave them).
        const long strut[12] = {0, 0, ht_, 0, 0, 0, 0, 0, x_, x_ + wd_ - 1, 0, 0};
        XChangeProperty(d_, w_, atom, XA_CARDINAL, 32, PropModeReplace,
                        (const unsigned char*)strut, 12);
    }
    else
    {
        XDeleteProperty(d_, w_, atom);
    }
    XFlush(d_);
}

void TopBarWindow::Map()
{
    if (!d_ || !w_ || mapped_)
        return;
    SetStrut(true); // before mapping, as the probe that kwin accepted did
    XMapWindow(d_, w_);
    XFlush(d_);
    mapped_ = true;
}

void TopBarWindow::Unmap()
{
    if (!d_ || !w_ || !mapped_)
        return;
    SetStrut(false); // the workarea grows back the moment the bar retreats
    XUnmapWindow(d_, w_);
    XFlush(d_);
    mapped_ = false;
}

void TopBarWindow::MoveResize(int x, int y, int w, int h)
{
    if (!d_ || !w_)
        return;
    x_ = x;
    y_ = y;
    wd_ = w;
    ht_ = h;
    buf_.clear(); // the geometry changed: compose fresh next Redraw
    if (mapped_)
        SetStrut(true); // the x range follows the monitor
    XMoveResizeWindow(d_, w_, x, y, w, h);
    XFlush(d_);
}

bool TopBarWindow::Pump(std::vector<Event>* out)
{
    if (!d_)
        return true;
    while (XPending(d_))
    {
        XEvent e;
        XNextEvent(d_, &e);
        if (e.type == DestroyNotify)
        {
            w_ = 0;
            return false;
        }
        Event ev;
        switch (e.type)
        {
        case Expose:
            ev.expose = true;
            out->push_back(ev);
            break;
        case ButtonPress:
        case ButtonRelease:
            ev.press = e.type == ButtonPress;
            ev.x = e.xbutton.x;
            ev.y = e.xbutton.y;
            out->push_back(ev);
            break;
        case MotionNotify:
            ev.motion = true;
            ev.x = e.xmotion.x;
            ev.y = e.xmotion.y;
            out->push_back(ev);
            break;
        case EnterNotify:
            ev.enter = true;
            ev.x = e.xcrossing.x;
            ev.y = e.xcrossing.y;
            out->push_back(ev);
            break;
        case LeaveNotify:
            ev.leave = true;
            out->push_back(ev);
            break;
        default:
            break;
        }
    }
    return true;
}

void TopBarWindow::Redraw(const TopBarModel& m)
{
    if (!d_ || !w_)
        return;
    Compose(m);
    PutImage();
}

void TopBarWindow::BlendInk(const TextImage& ink, int x, int y)
{
    if (ink.rgba.empty() || ink.width <= 0 || ink.height <= 0)
        return;
    const int stride = wd_ * 4;
    const int rows = std::min<int>(ink.height, ht_ - y);
    const int cols = std::min<int>(ink.width, wd_ - x);
    for (int ry = 0; ry < rows; ++ry)
    {
        uint8_t* dst = &buf_[size_t(y + ry) * stride + size_t(x) * 4];
        const uint8_t* src = &ink.rgba[size_t(ry) * ink.width * 4];
        for (int rx = 0; rx < cols; ++rx, src += 4, dst += 4)
        {
            const int a = src[3];
            if (a <= 0)
                continue;
            const int ia = 255 - a;
            // premultiplied-over into BGRA: the TextImage is RGBA.
            dst[0] = uint8_t(std::min(255, src[2] + (dst[0] * ia) / 255));
            dst[1] = uint8_t(std::min(255, src[1] + (dst[1] * ia) / 255));
            dst[2] = uint8_t(std::min(255, src[0] + (dst[2] * ia) / 255));
            dst[3] = uint8_t(std::min(255, a + (dst[3] * ia) / 255));
        }
    }
}

void TopBarWindow::RoundedTint(int x, int y, int w, int h, bool pressed)
{
    const int a = pressed ? kPressedA : kHoverA;
    const int ia = 255 - a;
    const float r = kHoverR;
    const float cx = x + w * 0.5f, cy = y + h * 0.5f;
    const float hw = w * 0.5f - r, hh = h * 0.5f - r;
    const int stride = wd_ * 4;
    for (int py = std::max(y, 0); py < std::min(y + h, ht_); ++py)
    {
        const float dy = std::max(std::fabs(py + .5f - cy) - hh, 0.f);
        uint8_t* row = &buf_[size_t(py) * stride];
        for (int px = std::max(x, 0); px < std::min(x + w, wd_); ++px)
        {
            const float dx = std::max(std::fabs(px + .5f - cx) - hw, 0.f);
            if (dx * dx + dy * dy > r * r)
                continue;
            uint8_t* d = row + size_t(px) * 4;
            // White premultiplied is (a, a, a, a) — blended over plate+ink.
            d[0] = uint8_t(std::min(255, a + (d[0] * ia) / 255));
            d[1] = uint8_t(std::min(255, a + (d[1] * ia) / 255));
            d[2] = uint8_t(std::min(255, a + (d[2] * ia) / 255));
            d[3] = uint8_t(std::min(255, a + (d[3] * ia) / 255));
        }
    }
}

void TopBarWindow::Compose(const TopBarModel& m)
{
    const size_t need = size_t(wd_) * ht_ * 4;
    if (buf_.size() != need)
        buf_.assign(need, 0);
    // The plate fills the whole strip — the window is the bar, nothing
    // beside it. Premultiplied straight into BGRA.
    const uint8_t plate[4] = {uint8_t(kPlateB * kPlateA / 255), uint8_t(kPlateG * kPlateA / 255),
                              uint8_t(kPlateR * kPlateA / 255), uint8_t(kPlateA)};
    for (size_t i = 0; i < buf_.size(); i += 4)
        memcpy(&buf_[i], plate, 4);
    // The hover tint sits behind the item's ink: tint first, then text.
    const int tinted = m.Press() >= 0 ? m.Press() : m.Hover();
    if (tinted >= 0)
    {
        const TopBarModel::Item& it = m.item(tinted);
        RoundedTint(int(std::round(it.hx)), int(std::round(it.hy)), int(std::round(it.hw)),
                    int(std::round(it.hh)), tinted == m.Press());
    }
    for (int i = 0; i < 2; ++i)
    {
        const TopBarModel::Item& it = m.item(i);
        BlendInk(it.ink, int(std::round(it.x)), int(std::round(it.y)));
    }
}

void TopBarWindow::PutImage()
{
    if (buf_.empty())
        return;
    XImage* img = XCreateImage(d_, visual_, 32, ZPixmap, 0, (char*)buf_.data(),
                               (unsigned)wd_, (unsigned)ht_, 32, wd_ * 4);
    if (!img)
        return;
    img->byte_order = LSBFirst;
    XPutImage(d_, w_, gc_, img, 0, 0, 0, 0, (unsigned)wd_, (unsigned)ht_);
    img->data = nullptr; // the bytes belong to buf_
    XDestroyImage(img);
    XFlush(d_);
}

bool TopBarWindow::AnyFullscreen(Display* d)
{
    Window root = DefaultRootWindow(d);
    const Atom clientList = XInternAtom(d, "_NET_CLIENT_LIST_STACKING", True);
    const Atom state = XInternAtom(d, "_NET_WM_STATE", True);
    const Atom full = XInternAtom(d, "_NET_WM_STATE_FULLSCREEN", True);
    if (!clientList || !state || !full)
        return false;
    bool found = false;
    Atom type = 0;
    int fmt = 0;
    unsigned long n = 0, left = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(d, root, clientList, 0, 8192, False, XA_WINDOW, &type, &fmt, &n,
                           &left, &data) == Success &&
        data && n > 0)
    {
        const Window* ws = (const Window*)data;
        for (unsigned long i = 0; i < n && !found; ++i)
        {
            unsigned char* sd = nullptr;
            unsigned long sn = 0;
            if (XGetWindowProperty(d, ws[i], state, 0, 64, False, XA_ATOM, &type, &fmt, &sn,
                                   &left, &sd) == Success &&
                sd)
            {
                const Atom* at = (const Atom*)sd;
                for (unsigned long k = 0; k < sn; ++k)
                    if (at[k] == full)
                    {
                        found = true;
                        break;
                    }
                XFree(sd);
            }
        }
        XFree(data);
    }
    return found;
}

} // namespace atrium
