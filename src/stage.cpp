#include "stage.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace atrium {

namespace {

// Lowercases in place (WM_CLASS is already lowercase; desktop ids are not).
std::string Fold(std::string s)
{
    for (char& c : s)
        c = char(std::tolower((unsigned char)c));
    return s;
}

// The exec line's first word's basename — the launchable behind entries that
// are wrapper scripts (windows.cpp matches windows to apps the same way).
std::string ExecBase(const std::string& exec)
{
    std::string s = exec;
    const size_t sp = s.find(' ');
    if (sp != std::string::npos)
        s = s.substr(0, sp);
    const size_t eq = s.find('=');
    if (eq != std::string::npos)
        s = s.substr(eq + 1);
    const size_t slash = s.find_last_of('/');
    if (slash != std::string::npos)
        s = s.substr(slash + 1);
    return s;
}

// Which app entry a window belongs to: the freedesktop ways (windows.h's
// grouping, in reverse — the badge only needs the icon).
int AppIndexFor(const std::vector<AppIcon>* apps, const ClientWindow& w)
{
    if (!apps)
        return -1;
    for (size_t i = 0; i < apps->size(); ++i)
        if (!(*apps)[i].startupClass.empty() && (*apps)[i].startupClass == w.wmClass)
            return int(i);
    for (size_t i = 0; i < apps->size(); ++i)
        if (Fold((*apps)[i].desktopId) == w.wmClass)
            return int(i);
    if (w.pid > 0)
    {
        char buf[1024];
        const ssize_t n = readlink(("/proc/" + std::to_string(w.pid) + "/exe").c_str(), buf,
                                   sizeof(buf) - 1);
        if (n > 0)
        {
            buf[n] = 0;
            const char* base = strrchr(buf, '/');
            base = base ? base + 1 : buf;
            for (size_t i = 0; i < apps->size(); ++i)
                if (ExecBase((*apps)[i].exec) == base)
                    return int(i);
        }
    }
    return -1;
}

// The shell's own surfaces — the desktop, dock panels, splashes, tooltips,
// notifications — never become stage cards: the WM refuses to focus them, so
// a click on their card would look dead, and they crowd the strip.
bool IsShellSurface(Display* d, Window w)
{
    const Atom type = XInternAtom(d, "_NET_WM_WINDOW_TYPE", True);
    if (!type)
        return false;
    Atom got = 0;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(d, w, type, 0, 32, False, XA_ATOM, &got, &format, &n, &after, &data) !=
            Success ||
        !data)
        return false;
    const Atom* ts = (const Atom*)data;
    bool shell = false;
    for (unsigned long i = 0; i < n && !shell; ++i)
        shell = ts[i] == XInternAtom(d, "_NET_WM_WINDOW_TYPE_DESKTOP", True) ||
                ts[i] == XInternAtom(d, "_NET_WM_WINDOW_TYPE_DOCK", True) ||
                ts[i] == XInternAtom(d, "_NET_WM_WINDOW_TYPE_SPLASH", True) ||
                ts[i] == XInternAtom(d, "_NET_WM_WINDOW_TYPE_NOTIFICATION", True) ||
                ts[i] == XInternAtom(d, "_NET_WM_WINDOW_TYPE_TOOLTIP", True) ||
                ts[i] == XInternAtom(d, "_NET_WM_WINDOW_TYPE_MENU", True);
    XFree(data);
    return shell;
}

} // namespace

StageModel::~StageModel()
{
    // The GL textures die with their context; the renderer is gone by now.
}

void StageModel::Open(int monH)
{
    monH_ = monH;
    visible_ = true;
    closing_ = false;
    amount_ = 0.001;
    clock_ = 0;
    hover_ = -1;
    scroll_.Set(0);
    pollMs_ = thumbMs_ = 1e9; // the first Step reads the windows at once
    Layout();
}

void StageModel::Close()
{
    if (!visible_ || closing_)
        return;
    closing_ = true;
    hover_ = -1;
}

bool StageModel::Step(double dtMs, void* display)
{
    if (!visible_)
        return false;
    clock_ += dtMs;
    if (closing_)
    {
        amount_ -= dtMs / stage::kOutMs;
        if (amount_ <= 0)
        {
            amount_ = 0;
            visible_ = closing_ = false;
            for (const Card& c : cards_)
                if (c.tex)
                    dead_.push_back(c.tex);
            cards_.clear();
            return false;
        }
    }
    else
        amount_ = std::min(amount_ + dtMs / stage::kInMs, 1.0);

    // The strip's place glides while the wheel pages it.
    scroll_.Step(clock_);

    // The pointer's card straightens up (in fast, out slower — as everywhere).
    for (size_t i = 0; i < cards_.size(); ++i)
    {
        const bool on = int(i) == hover_;
        Card& c = cards_[i];
        const float target = on ? 1.f : 0.f;
        c.hover = motion::Approach(c.hover, target, dtMs, on ? motion::kHoverIn : motion::kHoverOut);
    }

    pollMs_ += dtMs;
    if (pollMs_ >= stage::kPollMs)
    {
        pollMs_ = 0;
        Refresh(display);
    }
    thumbMs_ += dtMs;
    if (thumbMs_ >= stage::kThumbMs)
    {
        thumbMs_ = 0;
        RefreshThumbs(display);
    }

    Layout(); // the boxes follow the spring's position
    return true;
}

std::vector<unsigned> StageModel::TakeDead()
{
    std::vector<unsigned> taken;
    taken.swap(dead_);
    return taken;
}

void StageModel::Refresh(void* display)
{
    Display* d = (Display*)display;
    if (!d)
        return;
    const unsigned long active = ActiveWindow(d);
    std::vector<ClientWindow> wins = ListClientWindows(d);
    // Topmost first (the strip's order), minus what is out of stage's reach.
    std::vector<ClientWindow> mine;
    for (size_t i = wins.size(); i-- > 0;)
    {
        const ClientWindow& w = wins[i];
        if (w.minimized || w.id == active || w.width <= 0 || w.height <= 0 ||
            IsShellSurface(d, w.id))
            continue;
        mine.push_back(w);
    }

    // Keep the cards of windows that stayed; retire the others.
    std::vector<Card> next;
    next.reserve(mine.size());
    for (const ClientWindow& w : mine)
    {
        Card* old = nullptr;
        for (Card& c : cards_)
            if (c.window == w.id)
            {
                old = &c;
                break;
            }
        Card c;
        c.window = w.id;
        c.srcW = std::max(w.width, 1);
        c.srcH = std::max(w.height, 1);
        if (old)
        {
            c.thumb = std::move(old->thumb);
            c.tex = old->tex;
            c.thumbDirty = old->thumbDirty;
            c.hover = old->hover;
        }
        c.appIndex = AppIndexFor(apps_, w);
        next.push_back(std::move(c));
    }
    for (const Card& c : cards_)
    {
        bool kept = false;
        for (const Card& n : next)
            kept = kept || n.window == c.window;
        if (!kept && c.tex)
            dead_.push_back(c.tex);
    }
    cards_ = std::move(next);
    if (hover_ >= int(cards_.size()))
        hover_ = -1;
    Layout();
}

void StageModel::RefreshThumbs(void* display)
{
    Display* d = (Display*)display;
    if (!d)
        return;
    for (Card& c : cards_)
    {
        if (!c.shown)
            continue; // outside the column: its picture is not on show
        const int w = std::max(int(std::lround(c.w)), 8), h = std::max(int(std::lround(c.h)), 8);
        if (CaptureWindowThumbnail(d, c.window, w, h, &c.thumb))
            c.thumbDirty = true;
    }
}

void StageModel::Layout()
{
    const int n = int(cards_.size());
    // What the dock leaves of the screen's height holds so many boxes.
    const float avail = float(monH_) - 2 * stage::kVPad - stage::kBarRoom;
    visibleCount_ = std::clamp(int((avail + stage::kSlotGap) / stage::kSlot), 1, stage::kMaxEntries);
    const int shown = std::min(n, visibleCount_);
    const float columnH = shown > 0 ? float(shown - 1) * stage::kSlot + stage::kBoxH : 0.f;
    columnTop_ = stage::kVPad + (avail - columnH) * 0.5f;

    scroll_.target = std::clamp(scroll_.target, 0.f, float(std::max(0, n - visibleCount_)));
    for (size_t i = 0; i < cards_.size(); ++i)
    {
        Card& c = cards_[i];
        // The picture aspect-fits the box — the card is the window's own
        // shape, never a stretched one.
        const float scale = std::min(stage::kBoxW / float(c.srcW), stage::kBoxH / float(c.srcH));
        c.w = std::clamp(std::round(c.srcW * scale), 48.f, stage::kBoxW);
        c.h = std::clamp(std::round(c.srcH * scale), 32.f, stage::kBoxH);
        c.x = stage::kEdge + (stage::kBoxW - c.w) * 0.5f;
        c.y = columnTop_ + (float(i) - scroll_.value) * stage::kSlot;
        c.slot = float(i);
        // One place decides "on show": the renderer, the hit tests and the
        // thumbnail refresh all follow it, so nothing is drawn that cannot be
        // clicked (the overflow waits for the wheel).
        const float sp = float(i) - scroll_.value;
        c.shown = sp > -0.5f && sp < float(visibleCount_) - 0.5f;
    }
}

int StageModel::CardAt(float px, float py) const
{
    // The whole box takes the pointer (a narrow picture is still easy to
    // hit), with the strip's pad of grace around it.
    for (size_t i = 0; i < cards_.size(); ++i)
    {
        const Card& c = cards_[i];
        if (!c.shown)
            continue;
        if (px >= stage::kEdge - 6 && px < stage::kEdge + stage::kBoxW + 6 && py >= c.y - 6 &&
            py < c.y + stage::kBoxH + 6)
            return int(i);
    }
    return -1;
}

void StageModel::SetHover(int card)
{
    hover_ = card >= int(cards_.size()) ? -1 : card;
}

void StageModel::Click(int card, void* display)
{
    Display* d = (Display*)display;
    if (!d || card < 0 || card >= int(cards_.size()))
        return;
    ActivateWindow(d, cards_[size_t(card)].window);
}

void StageModel::Wheel(int steps)
{
    scroll_.To(std::clamp(scroll_.target + float(steps), 0.f,
                          float(std::max(0, int(cards_.size()) - visibleCount_))));
}

std::vector<StageModel::BoxRect> StageModel::HitRects() const
{
    std::vector<BoxRect> rects;
    for (size_t i = 0; i < cards_.size(); ++i)
    {
        const Card& c = cards_[i];
        if (!c.shown)
            continue;
        rects.push_back({stage::kEdge - 6, c.y - 6, stage::kBoxW + 12, stage::kBoxH + 12});
    }
    return rects;
}

} // namespace atrium
