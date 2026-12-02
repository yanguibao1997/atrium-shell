// Captures the pixels *behind* the dock by rebuilding them from the window
// stack, and publishes them in a POSIX shared-memory segment.
//
// Why not XGetImage(root): the root capture contains the dock itself, and X11
// has no WDA_EXCLUDEFROMCAPTURE. Hiding the dock for a moment would flicker.
//
// Why the window stack works: under KWin every application window's own pixels
// are readable with plain XGetImage (XCompositeNameWindowPixmap is refused, but
// XGetImage on the window is not). Walking the stack from the topmost window
// down and painting only the pixels that are still uncovered reconstructs what
// the desktop looks like with the dock removed — exactly the backdrop the glass
// must refract. In practice one to three windows fill the whole strip, so the
// cost is a few milliseconds per frame.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xdamage.h>
#include <xcb/xcb.h>

// <X11/Xlib-xcb.h> ships in a dev package this machine lacks; the whole API
// we need is this one call into libX11-xcb.
extern "C" xcb_connection_t* XGetXCBConnection(Display*);

#include <fcntl.h>
#include <climits>
#include <sys/file.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char* kShmName = "/atrium-shell-backdrop";

// Header followed by w*h*4 RGBA pixels.
struct ShmHeader {
    volatile int seq;      // even = complete frame, odd = mid-write
    volatile int width;
    volatile int height;
    volatile int x;        // the region's top-left in root coordinates
    volatile int y;
    int pad[2];
};

volatile int g_xerror = 0;
int OnXError(Display*, XErrorEvent* e)
{
    g_xerror = e->error_code;
    return 0;
}

void SleepMs(int ms)
{
    timespec ts{ms / 1000, (long(ms) % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

// Rebuilds the region from the window stack, topmost first. `skip` is the
// dock's own window; it is never painted.
class StackCompositor {
public:
    StackCompositor(Display* d, int x, int y, int w, int h, Window skip)
        : d_(d), x_(x), y_(y), w_(w), h_(h), skip_(skip), pixels_(size_t(w) * h * 4, 0),
          covered_(size_t(w) * h, 0)
    {
    }

    ~StackCompositor() { DropShm(); }

private:
    // Pre-fetched window facts, so a walk level costs no per-window round
    // trips when gathered in bulk (the XCB path fills these).
    struct Attr
    {
        bool ok = false, viewable = false;
        int x = 0, y = 0, width = 0, height = 0, depth = 0;
        Visual* visual = nullptr;
    };
    // A dirty rectangle in root coordinates.
    struct Rect
    {
        int x = 0, y = 0, wd = 0, ht = 0;
    };
    // A damage event as delivered: the rectangle is local to the watched
    // drawable, rootified at consume time.
    struct Hit
    {
        Window w = 0;
        int x = 0, y = 0, wd = 0, ht = 0;
    };
    // One XDamage watch: the drawable (a client child of a KWin frame — the
    // frame itself never reports its client's repaints) and its root position
    // at the last full walk.
    struct Watch
    {
        Damage dmg = 0;
        int x = 0, y = 0;
    };
    // One recorded read of the last full walk, replayed against damage rects.
    struct PlanRead
    {
        Window w = 0;
        int ax = 0, ay = 0; // the window's root position when read
        int rx = 0, ry = 0, rw = 0, rh = 0; // the read rect, window-local
        int depth = 0;
        Visual* visual = nullptr;
    };
    // One cached read: the pixels of the last full walk's fetch, with the
    // damage counters observed then. A walk re-reads every window topmost
    // down even when nothing below the damage changed — and the wallpaper
    // (2560x496) dominates every walk. When the geometry matches and none of
    // the window's watched clients reported damage since, the cached pixels
    // blend back in with no server round trip at all.
    struct ReadCache
    {
        Window w = 0;
        int ax = 0, ay = 0, rx = 0, ry = 0, rw = 0, rh = 0, depth = 0;
        Visual* visual = nullptr;
        std::vector<std::pair<Window, long>> dmg; // watched client -> counter at fill
        std::vector<uint8_t> px;
        std::chrono::steady_clock::time_point at;
    };

public:

    // The capture is event-driven: watch the root for toplevel map/move/stack
    // changes (SubstructureNotify) and register a Damage on every toplevel we
    // paint, so content repaints (a video, a typing cursor) mark us dirty too.
    // Without either, the helper would re-read everything every frame — and
    // two always-reading helpers starve each other on the X server's
    // serialized readback (the dock fell from 30 to 5 fps that way).
    void WatchRoot(Window root)
    {
        root_ = root;
        XSelectInput(d_, root, SubstructureNotifyMask);
        int err = 0;
        if (XDamageQueryExtension(d_, &damageEvBase_, &err) == 0)
            damageEvBase_ = -1; // no Damage here: the heartbeat still covers it
    }

    // Called for every event the pump drains (the skip window's DestroyNotify
    // is handled by the caller).
    void NoteEvent(const XEvent& e)
    {
        // The sheet surface's own map/unmap: while it is viewable the dock is
        // invisible and captures fall back to the heartbeat. Refreshing this
        // from events, not from the bulk walk (the old way only noticed an
        // open sheet if some unrelated stack change forced a full walk), and
        // an unmap is a stack change besides: the next capture is a full walk,
        // so the dock's backdrop is current the instant the sheet closes.
        if (sheetWatch_ && e.xany.window == sheetWatch_)
        {
            if (e.type == MapNotify)
                sheetCovering_ = true;
            else if (e.type == UnmapNotify)
            {
                sheetCovering_ = false;
                full_ = true;
                dirty_ = true;
            }
            return;
        }
        if (damageEvBase_ >= 0 && e.type == damageEvBase_ + XDamageNotify)
        {
            // `area` is local to the watched drawable; SyncDamages keeps each
            // watched window's root position for the rootify at consume time.
            const XDamageNotifyEvent* de = (const XDamageNotifyEvent*)&e;
            ++dmgCount_[de->drawable]; // invalidates the read cache for its frame
            if (hits_.size() < 96)
                hits_.push_back(
                    Hit{de->drawable, de->area.x, de->area.y, de->area.width, de->area.height});
            else
                full_ = true; // a repaint flood: give up on sub-rects this round
            dirty_ = true;
            return;
        }
        if (root_ && e.xany.window == root_)
        {
            // A toplevel mapped, moved, resized or restacked: the stack or a
            // watched window's root position changed — the next capture is a
            // full walk, and damage rects alone cannot describe it. A pure
            // move is the exception: its pixels are all still valid, so the
            // captured block shifts and only the revealed strips re-read
            // (a drag then costs a memmove, not a walk — this is what keeps
            // the glass glued to a window the user is dragging).
            //
            // KWin's shadow/decoration siblings move alongside every drag but
            // were never paintable over the region (SyncDamages did not list
            // them in sizes_), so their reconfigures cannot change our pixels
            // and would only poison the batch: full_ would already be set
            // when the frame's own ConfigureNotify is drained next. A window
            // that drifts in from outside the region gets picked up by the
            // heartbeat walk within half a second.
            if (e.type == ConfigureNotify)
            {
                // The walk is keyed on managed client windows (it walks the
                // EWMH list), but the root's SubstructureNotify reports
                // their kwin FRAMES: map the frame to its client and hand
                // TryShiftWindow the client geometry (frame = client + a
                // constant shadow margin; under a pure move the margin is
                // unchanged, so the client's new root position is the
                // frame's plus the current offset). An unmapped id stays a
                // full walk — the managed-list walk describes it.
                Window w = e.xconfigure.window;
                int nx = e.xconfigure.x, ny = e.xconfigure.y;
                int nw = e.xconfigure.width, nh = e.xconfigure.height;
                const bool dbgEv = getenv("ATRIUM_CAPTURE_DEBUG") != nullptr;
                if (dbgEv && full_)
                    printf("capture: configure %#lx %dx%d+@(%d,%d) (full already pending)\n",
                           (unsigned long)w, nw, nh, nx, ny);
                if (sizes_.find(w) == sizes_.end())
                {
                    Window cl = 0;
                    int ox = 0, oy = 0, cw = 0, chh = 0;
                    if (FrameClient(w, &cl, &ox, &oy, &cw, &chh))
                    {
                        if (dbgEv)
                            printf("capture: frame %#lx -> client %#lx off (%d,%d) %dx%d\n",
                                   (unsigned long)w, (unsigned long)cl, ox, oy, cw, chh);
                        w = cl;
                        nx += ox;
                        ny += oy;
                        nw = cw;
                        nh = chh;
                    }
                    else if (dbgEv)
                        printf("capture: configure %#lx: no client child\n", (unsigned long)w);
                }
                if (sizes_.find(w) != sizes_.end() &&
                    TryShiftWindow(w, nx, ny, nw, nh))
                {
                    dirty_ = true;
                    return;
                }
                // An unknown window's reconfigure (kwin's shadow siblings
                // ride alongside every drag, the frame's id is unknown
                // until its first walk) cannot change our pixels: ignore it
                // quietly. Setting full_ here poisoned every drag — the
                // shadow's configure arrives in the same batch as the
                // frame's and forced the frame's shift to "full pending".
                // Anything real (a window drifting into the region) is
                // picked up by the heartbeat walk within half a second, or
                // by the MapNotify above.
                if (sizes_.find(w) == sizes_.end())
                    return;
                full_ = true;
                dirty_ = true;
            }
            else
            {
                full_ = true;
                dirty_ = true;
            }
        }
    }

    bool DirtyFlag() const { return dirty_; }

    // The dock helper gets the sheet window's id: while a sheet surface (the
    // Launchpad, the control centre, the settings panel) is mapped it covers
    // the dock completely, so the dock's backdrop is invisible — burning the
    // X server's readback on it starves the sheet's own helper. Heartbeat
    // only until it closes (its UnmapNotify is a root event, so the dock is
    // full-rate again the moment it is gone).
    void SetSheetWatch(Window w) { sheetWatch_ = w; }
    bool SheetCovering() const { return sheetCovering_; }

    // Consumes the dirty/full flags; the buffered damage rects are cleared by
    // the next Capture (full or incremental) — a rate-capped helper simply
    // accumulates them until its slot arrives.
    bool TakeDirty(bool* fullOut)
    {
        const bool d = dirty_;
        dirty_ = false;
        *fullOut = full_;
        full_ = false;
        return d;
    }

    // The changed box of the capture just taken (region-local), when the
    // frame was incremental AND something actually changed: the publish then
    // box-averages only this. False on full walks (publish everything) and
    // on incremental frames whose damage missed the region entirely (publish
    // nothing — the segment already matches).
    bool FrameBox(int* x, int* y, int* w, int* h)
    {
        if (!framePartial_ || !fbSet_)
            return false;
        *x = fbX_;
        *y = fbY_;
        *w = fbW_;
        *h = fbH_;
        return true;
    }

    // What the last Capture actually was: true only when the incremental
    // damage replay ran. The pump publishes partially on this alone — its
    // own `incremental` guess can diverge (a Capture that had to fall
    // through to a full walk, or one that found nothing in-region).
    bool FramePartial() const { return framePartial_; }

    // A toplevel moved without resizing: translate its already-read block by
    // the drag delta instead of re-reading it. The plan entries and the
    // damage-watch positions follow, and the revealed strips — where the
    // window used to be and where it now shows fresh content — are queued in
    // root coordinates for the incremental replay. Returns false when a full
    // walk is still needed: the window is unknown (just mapped), it resized,
    // the plan holds child reads that would have to move with it, or anything
    // paints above either position.
    bool TryShiftWindow(Window w, int nx, int ny, int nw, int nh)
    {
        const bool dbg = getenv("ATRIUM_CAPTURE_DEBUG") != nullptr;
        if (w == skip_ || full_ || plan_.empty())
        {
            if (dbg)
                printf("capture: shift %#lx skipped: %s\n", (unsigned long)w,
                       w == skip_ ? "skip" : full_ ? "full pending" : "no plan");
            return false;
        }
        const auto sz = sizes_.find(w);
        if (sz == sizes_.end())
        {
            if (dbg)
                printf("capture: shift %#lx skipped: unknown size\n", (unsigned long)w);
            return false; // never walked: a new window, the walk describes it
        }
        if (sz->second.first != nw || sz->second.second != nh)
        {
            if (dbg)
                printf("capture: shift %#lx skipped: resize %dx%d -> %dx%d\n", (unsigned long)w,
                       sz->second.first, sz->second.second, nw, nh);
            return false; // a resize: a block of another shape cannot move
        }
        std::vector<size_t> mine;
        for (size_t i = 0; i < plan_.size(); ++i)
            if (plan_[i].w == w)
                mine.push_back(i);
        if (mine.empty())
        {
            if (dbg)
                printf("capture: shift %#lx skipped: not in plan\n", (unsigned long)w);
            return false;
        }
        int bx0 = INT_MAX, by0 = INT_MAX, bx1 = INT_MIN, by1 = INT_MIN;
        for (size_t i : mine)
        {
            bx0 = std::min(bx0, plan_[i].ax + plan_[i].rx);
            by0 = std::min(by0, plan_[i].ay + plan_[i].ry);
            bx1 = std::max(bx1, plan_[i].ax + plan_[i].rx + plan_[i].rw);
            by1 = std::max(by1, plan_[i].ay + plan_[i].ry + plan_[i].rh);
        }
        const int dx = nx - plan_[mine[0]].ax, dy = ny - plan_[mine[0]].ay;
        if (dx == 0 && dy == 0)
            return true; // a reconfigure without a move: nothing to do
        // A read fully inside the moved frame's box belongs to one of its
        // children (a browser's helper windows): it moves with the frame and
        // its plan record cannot simply stay — take the walk. A window that
        // merely overlaps the box (a panel floating above) is fine: the
        // repair strips below repaint whatever the shift dragged through it.
        for (size_t i = 0; i < plan_.size(); ++i)
        {
            if (plan_[i].w == w)
                continue;
            const int x0 = plan_[i].ax + plan_[i].rx, y0 = plan_[i].ay + plan_[i].ry;
            const int x1 = x0 + plan_[i].rw, y1 = y0 + plan_[i].rh;
            if (x0 >= bx0 && y0 >= by0 && x1 <= bx1 && y1 <= by1)
            {
                if (dbg)
                    printf("capture: shift %#lx refused: read %#lx sits inside\n",
                           (unsigned long)w, (unsigned long)plan_[i].w);
                return false;
            }
        }
        if (dbg)
            printf("capture: shift %#lx by (%d,%d)\n", (unsigned long)w, dx, dy);
        for (size_t i : mine)
        {
            PlanRead& p = plan_[i];
            ShiftBlock(p.ax + p.rx, p.ay + p.ry, p.rw, p.rh, dx, dy);
            p.ax += dx;
            p.ay += dy;
            p.rx -= dx;
            p.ry -= dy;
        }
        // The block carried pixels owned by windows above it (they claim those
        // pixels in the plan's paint order before this window is read), so a
        // shift drags that occlusion along. Queue each higher window's overlap
        // with both positions for a replay — re-read there in the plan's own
        // order, the dragged-through occlusion is repainted by its owner.
        for (size_t i = 0; i < plan_.size() && plan_[i].w != w; ++i)
        {
            const int x0 = plan_[i].ax + plan_[i].rx, y0 = plan_[i].ay + plan_[i].ry;
            const int ew = plan_[i].rw, eh = plan_[i].rh;
            const int ex0 = std::max(x0, bx0), ey0 = std::max(y0, by0);
            const int ex1 = std::min(x0 + ew, bx1), ey1 = std::min(y0 + eh, by1);
            if (ex0 < ex1 && ey0 < ey1)
                QueueStrip(ex0, ey0, ex1, ey1); // where the block was
            const int nx0 = std::max(x0, bx0 + dx), ny0 = std::max(y0, by0 + dy);
            const int nx1 = std::min(x0 + ew, bx1 + dx), ny1 = std::min(y0 + eh, by1 + dy);
            if (nx0 < nx1 && ny0 < ny1 &&
                (nx0 != ex0 || ny0 != ey0 || nx1 != ex1 || ny1 != ey1))
                QueueStrip(nx0, ny0, nx1, ny1); // and where it went
        }
        // This frame's clients move with it: their damage watches rootify
        // against these positions until the next full walk re-syncs.
        for (auto& kv : damages_)
            if (kv.second.x >= bx0 && kv.second.x < bx1 && kv.second.y >= by0 &&
                kv.second.y < by1)
            {
                kv.second.x += dx;
                kv.second.y += dy;
            }
        sz->second = {nw, nh};
        return true;
    }

private:
    // Queues one root-coordinate rectangle for the incremental replay; the
    // region-clipped rect is dropped when empty.
    void QueueStrip(int rx0, int ry0, int rx1, int ry1)
    {
        const int x0 = std::max(rx0, x_), y0 = std::max(ry0, y_);
        const int x1 = std::min(rx1, x_ + w_), y1 = std::min(ry1, y_ + h_);
        if (x0 >= x1 || y0 >= y1)
            return;
        shifts_.push_back(Rect{x0, y0, x1 - x0, y1 - y0});
    }

    // Translates one read's pixels and coverage inside the region and queues
    // the symmetric difference of the old and new boxes (both region-clipped)
    // for re-read: the overlap keeps its moved pixels, the trailing strip
    // shows whatever the move revealed, the leading strip holds fresh content.
    void ShiftBlock(int ox, int oy, int rw, int rh, int dx, int dy)
    {
        // Old and new boxes in region-local coordinates, clipped to the
        // region first: pixels outside were never stored.
        int sx0 = std::max(ox - x_, 0), sy0 = std::max(oy - y_, 0);
        int sx1 = std::min(ox - x_ + rw, w_), sy1 = std::min(oy - y_ + rh, h_);
        const int tx0 = sx0 + dx, ty0 = sy0 + dy, tx1 = sx1 + dx, ty1 = sy1 + dy;
        // The memmove writes pixels_ directly, bypassing Blend: both the
        // source (revealed) and the destination (arrived) boxes must join
        // this capture's changed box or the publish would skip them.
        {
            const int bx0 = std::min(sx0, tx0), by0 = std::min(sy0, ty0);
            const int bx1 = std::max(sx1, tx1), by1 = std::max(sy1, ty1);
            if (bx1 > bx0 && by1 > by0)
            {
                if (!fbSet_)
                {
                    fbX_ = bx0;
                    fbY_ = by0;
                    fbW_ = bx1 - bx0;
                    fbH_ = by1 - by0;
                    fbSet_ = true;
                }
                else
                {
                    const int nx0 = std::min(fbX_, bx0), ny0 = std::min(fbY_, by0);
                    const int nx1 = std::max(fbX_ + fbW_, bx1),
                              ny1 = std::max(fbY_ + fbH_, by1);
                    fbX_ = nx0;
                    fbY_ = ny0;
                    fbW_ = nx1 - nx0;
                    fbH_ = ny1 - ny0;
                }
            }
        }
        if (sx0 >= sx1 || sy0 >= sy1)
            return;
        // Move the rows whose source and destination both exist; horizontal
        // memmove per row (memmove tolerates the overlap for small deltas).
        // Downward shifts run bottom-up: ascending, the destination row y+dy
        // is a source row the loop has not reached yet, and the moved block
        // would smear into repeated rows (the direction memmove itself picks).
        const int my0 = std::max(sy0, ty0), my1 = std::min(sy1, ty1);
        const int mx0 = std::max(sx0, tx0 - dx), mx1 = std::min(sx1, tx1 - dx);
        auto moveRow = [&](int y) {
            if (mx1 <= mx0)
                return;
            uint8_t* prow = &pixels_[size_t(y) * w_ * 4];
            uint8_t* crow = &covered_[size_t(y) * w_];
            memmove(prow + size_t(mx0 + dx) * 4, prow + size_t(mx0) * 4,
                    size_t(mx1 - mx0) * 4);
            memmove(crow + mx0 + dx, crow + mx0, size_t(mx1 - mx0));
        };
        if (dy > 0)
            for (int y = my1 - 1; y >= my0; --y)
                moveRow(y);
        else
            for (int y = my0; y < my1; ++y)
                moveRow(y);
        // Trailing strips: the old box minus the new one (revealed behind).
        if (dy > 0)
            QueueStrip(ox, sy0 + y_, sx1 + x_, sy0 + dy + y_);
        else if (dy < 0)
            QueueStrip(ox, sy1 + dy + y_, sx1 + x_, sy1 + y_);
        const int ov0 = std::max(sy0, ty0), ov1 = std::min(sy1, ty1);
        if (ov1 > ov0)
        {
            if (dx > 0)
                QueueStrip(sx0 + x_, ov0 + y_, sx0 + dx + x_, ov1 + y_);
            else if (dx < 0)
                QueueStrip(sx1 + dx + x_, ov0 + y_, sx1 + x_, ov1 + y_);
        }
        // Leading strips: the new box minus the old one (fresh content).
        if (dy > 0)
            QueueStrip(tx0 + x_, ty1 - dy + y_, tx1 + x_, ty1 + y_);
        else if (dy < 0)
            QueueStrip(tx0 + x_, ty0 + y_, tx1 + x_, ty0 - dy + y_);
        if (tx1 > tx0 && ty1 > ty0)
        {
            if (dx > 0)
                QueueStrip(tx1 - dx + x_, ov0 + y_, tx1 + x_, ov1 + y_);
            else if (dx < 0)
                QueueStrip(tx0 + x_, ov0 + y_, tx0 - dx + x_, ov1 + y_);
        }
    }

public:

    // Maps a kwin frame window (a root child named by SubstructureNotify)
    // to the managed client it wraps. The walk keys plan_/sizes_ on client
    // ids (it walks the EWMH managed list), while configure events name the
    // frames — and kwin does not stop at one level: the frame holds its own
    // wrapper window, and the real client hangs inside THAT. Stopping at
    // the wrapper (the old single-level lookup) mapped every move to an id
    // sizes_ has never heard of, and TryShiftWindow never ran — each drag
    // fell back to a full walk. So descend: at each level prefer a child
    // the walk knows (a managed client), else the first viewable depth-24
    // child, and recurse while the chosen child is unknown, up to 4 levels.
    // ox/oy accumulates the offsets down to the client (kwin's shadow
    // margin plus the wrapper's), cw/chh the client size — under a pure
    // move both are unchanged, so the caller can translate the frame's
    // event position into the client's. A few round trips per configure
    // event; configure events are sparse. Returns false for non-frames (a
    // window the walk keys directly, in fallback mode).
    bool FrameClient(Window frame, Window* cl, int* ox, int* oy, int* cw, int* chh)
    {
        int accX = 0, accY = 0;
        Window cur = frame;
        for (int level = 0; level < 4; ++level)
        {
            Window r = 0, p = 0, *kids = nullptr;
            unsigned n = 0;
            if (!XQueryTree(d_, cur, &r, &p, &kids, &n) || !kids || n == 0)
            {
                if (kids)
                    XFree(kids);
                return false;
            }
            Window best = 0, known = 0;
            int bx = 0, by = 0; // the chosen child's offset inside `cur`
            for (unsigned i = 0; i < n; ++i)
            {
                XWindowAttributes a;
                if (!XGetWindowAttributes(d_, kids[i], &a))
                    continue;
                if (a.c_class == InputOnly || a.depth < 24)
                    continue;
                if (!best || (sizes_.find(kids[i]) != sizes_.end() && !known))
                {
                    best = kids[i];
                    bx = a.x;
                    by = a.y;
                }
                if (sizes_.find(kids[i]) != sizes_.end())
                {
                    known = kids[i];
                    break;
                }
            }
            XFree(kids);
            if (!best)
                return false;
            if (known)
            {
                XWindowAttributes ka;
                if (!XGetWindowAttributes(d_, known, &ka))
                    return false;
                *cl = known;
                *ox = accX + ka.x;
                *oy = accY + ka.y;
                *cw = ka.width;
                *chh = ka.height;
                return true;
            }
            accX += bx;
            accY += by;
            cur = best;
        }
        return false;
    }

    void Capture(bool incremental)
    {
        // The box this capture changed, region-local: the publish step
        // box-averages only this into the half-res segment (the segment's
        // rest keeps the previous frame, which still matches pixels_).
        framePartial_ = incremental;
        fbSet_ = false;
        // A damage-only frame replays the last full walk's read plan against
        // just the damaged rectangles: the previous frame's pixels and
        // coverage stay in place and only the changed content is re-read. An
        // app repaint — the common case — costs one small read instead of a
        // whole-region one (a bouncing-ball page went from ~0.9 MP/frame to
        // ~0.05), which is the difference between a live refracting glass and
        // a desktop the capture chokes. Stack changes stay full walks.
        if (incremental)
        {
            std::vector<Rect> rs = std::move(shifts_);
            shifts_.clear();
            rs.reserve(rs.size() + hits_.size());
            for (const Hit& hh : hits_)
            {
                auto it = damages_.find(hh.w);
                if (it == damages_.end())
                    continue;
                Rect r{it->second.x + hh.x, it->second.y + hh.y, hh.wd, hh.ht};
                const int ex = std::min(r.x + r.wd, x_ + w_), ey = std::min(r.y + r.ht, y_ + h_);
                r.x = std::max(r.x, x_);
                r.y = std::max(r.y, y_);
                r.wd = ex - r.x;
                r.ht = ey - r.y;
                if (r.wd > 0 && r.ht > 0)
                    rs.push_back(r);
            }
            hits_.clear();
            // Coalesce overlapping rects: Chrome reports 3-4 full-window
            // damage events per animation frame, and replaying each separately
            // re-read the same area once per event (4x the readback, the
            // whole desktop stuttered). Bounding-box merge, few rects, cheap.
            bool merged = true;
            while (merged)
            {
                merged = false;
                for (size_t i = 0; i < rs.size() && !merged; ++i)
                    for (size_t j = i + 1; j < rs.size(); ++j)
                    {
                        const Rect& a = rs[i];
                        const Rect& b = rs[j];
                        if (a.x < b.x + b.wd && b.x < a.x + a.wd && a.y < b.y + b.ht &&
                            b.y < a.y + a.ht)
                        {
                            const int x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
                            const int x1 = std::max(a.x + a.wd, b.x + b.wd),
                                      y1 = std::max(a.y + a.ht, b.y + b.ht);
                            rs[j] = Rect{x0, y0, x1 - x0, y1 - y0};
                            rs.erase(rs.begin() + long(i));
                            merged = true;
                            break;
                        }
                    }
            }
            if (plan_.empty())
            {
                // No full walk has run yet (the very first frames): the walk
                // below describes everything.
            }
            else if (rs.empty())
            {
                // Every damaged rect landed outside the region (a watched
                // client repaints anywhere on screen; our watches are
                // per-window): pixels_ and the segment already match. Keep
                // both as-is — falling through to a full walk here made every
                // foreign repaint cost a whole-region read, and under the
                // partial publish it would corrupt the segment (a full walk's
                // zeroed pixels published only inside the box).
                return;
            }
            else
            {
                // Uncover the damaged rects first: Blend skips pixels marked
                // final, and the replayed reads must repaint them (in plan
                // order, so the topmost window still wins).
                for (const Rect& r : rs)
                    for (int y = std::max(r.y, y_); y < std::min(r.y + r.ht, y_ + h_); ++y)
                    {
                        uint8_t* row =
                            &covered_[size_t(y - y_) * w_ + size_t(std::max(r.x, x_) - x_)];
                        std::fill(row, row + size_t(std::min(r.x + r.wd, x_ + w_) -
                                                    std::max(r.x, x_)),
                                  0);
                    }
                reads_ = 0;
                for (const PlanRead& p : plan_)
                    for (const Rect& d : rs)
                    {
                        const int x0 = std::max(p.ax + p.rx, d.x);
                        const int y0 = std::max(p.ay + p.ry, d.y);
                        const int x1 = std::min(p.ax + p.rx + p.rw, d.x + d.wd);
                        const int y1 = std::min(p.ay + p.ry + p.rh, d.y + d.ht);
                        if (x0 >= x1 || y0 >= y1)
                            continue;
                        ReadWindow(p.w, p.ax, p.ay, x0 - p.ax, y0 - p.ay, x1 - x0, y1 - y0,
                                   p.depth, p.visual, false, true);
                    }
                if (getenv("ATRIUM_CAPTURE_DEBUG"))
                {
                    printf("capture: inc reads %d (%zu rects):", reads_, rs.size());
                    for (const Rect& r : rs)
                        printf(" %dx%d", r.wd, r.ht);
                    printf("\n");
                }
                return;
            }
        }
        // Falling through to a full walk (a stack change, the heartbeat, or
        // an incremental frame while no plan exists yet): the publish must
        // republish the whole region, so the changed-box bookkeeping does
        // not apply — the walk zeroes pixels_ outside any box.
        framePartial_ = false;
        hits_.clear();
        // Rotate the read cache: this walk's lookups draw on last walk's
        // fills; entries the walk never re-read (their windows ended up fully
        // covered) die here instead of growing stale forever.
        prevCache_ = std::move(cache_);
        cache_.clear();

        std::fill(pixels_.begin(), pixels_.end(), 0);
        std::fill(covered_.begin(), covered_.end(), 0);
        reads_ = 0;
        cachedReads_ = 0;
        uncovered_ = long(covered_.size());
        const bool dbg = getenv("ATRIUM_CAPTURE_DEBUG") != nullptr;
        const auto t0 = std::chrono::steady_clock::now();

        // The walk source. The root's raw children are NOT the visual stack
        // on kwin: it parks its internal placeholder windows (per-workspace
        // desktop snapshots, effect backings — unmanaged, zero-property,
        // never shown on screen) at arbitrary raw positions ABOVE the real
        // windows, and walking raw order blends whichever stale snapshot
        // sits highest into the backdrop as if it were the desktop. The
        // EWMH managed stacking list is the true visual order of real
        // windows, and the desktop-background windows sit at its very
        // bottom — so the areas no window covers fill from the live
        // wallpaper itself. A WM without the property falls back to the raw
        // child walk. Both lists are gathered over XCB in bulk: every
        // window's attributes, geometry and root position go out in one
        // flush and the replies come back together (the walk used to cost
        // 100-300 ms of round trips under load; that swamped the actual
        // pixel reads).
        xcb_connection_t* c = XGetXCBConnection(d_);
        std::vector<Window> ids;
        std::vector<Attr> kids;
        bool managed = false;
        if (!clientListAtom_)
            clientListAtom_ = XInternAtom(d_, "_NET_CLIENT_LIST_STACKING", True);
        if (clientListAtom_)
        {
            xcb_get_property_cookie_t pc =
                xcb_get_property(c, 0, (xcb_window_t)DefaultRootWindow(d_), clientListAtom_,
                                 XCB_ATOM_WINDOW, 0, 8192);
            xcb_get_property_reply_t* pr = xcb_get_property_reply(c, pc, nullptr);
            if (pr && pr->type == XCB_ATOM_WINDOW && pr->format == 32 && pr->value_len > 0)
            {
                const xcb_window_t* vs = (const xcb_window_t*)xcb_get_property_value(pr);
                ids.assign(vs, vs + pr->value_len);
                managed = true;
            }
            free(pr);
        }
        int n = int(ids.size());
        kids.resize(ids.size());
        std::vector<xcb_get_window_attributes_cookie_t> ac(ids.size());
        std::vector<xcb_get_geometry_cookie_t> gc(ids.size());
        std::vector<xcb_translate_coordinates_cookie_t> tcs(ids.size());
        for (int i = 0; i < n; ++i)
        {
            ac[size_t(i)] = xcb_get_window_attributes(c, (xcb_window_t)ids[size_t(i)]);
            gc[size_t(i)] = xcb_get_geometry(c, (xcb_window_t)ids[size_t(i)]);
            // Managed clients hang inside kwin frames: geometry is
            // frame-relative, so each window is translated to root coords
            // in the same bulk flush.
            tcs[size_t(i)] = xcb_translate_coordinates(
                c, (xcb_window_t)ids[size_t(i)], (xcb_window_t)DefaultRootWindow(d_), 0, 0);
        }
        for (int i = 0; i < n; ++i)
        {
            auto* ar = xcb_get_window_attributes_reply(c, ac[size_t(i)], nullptr);
            auto* gr = xcb_get_geometry_reply(c, gc[size_t(i)], nullptr);
            auto* tr = xcb_translate_coordinates_reply(c, tcs[size_t(i)], nullptr);
            if (ar && gr && tr)
                kids[size_t(i)] = Attr{true, ar->map_state == XCB_MAP_STATE_VIEWABLE,
                                       int(tr->dst_x), int(tr->dst_y), int(gr->width),
                                       int(gr->height), int(gr->depth), VisualFor(ar->visual)};
            free(ar);
            free(gr);
            free(tr);
        }
        if (!managed)
        {
            xcb_query_tree_cookie_t tc = xcb_query_tree(c, (xcb_window_t)DefaultRootWindow(d_));
            xcb_query_tree_reply_t* tr2 = xcb_query_tree_reply(c, tc, nullptr);
            if (!tr2)
                return;
            const xcb_window_t* ch = xcb_query_tree_children(tr2);
            n = int(tr2->children_len);
            ids.resize(size_t(n));
            kids.assign(size_t(n), Attr{});
            ac.resize(size_t(n));
            gc.resize(size_t(n));
            for (int i = 0; i < n; ++i)
            {
                ids[size_t(i)] = (Window)ch[i];
                ac[size_t(i)] = xcb_get_window_attributes(c, ch[i]);
                gc[size_t(i)] = xcb_get_geometry(c, ch[i]);
            }
            free(tr2);
            for (int i = 0; i < n; ++i)
            {
                auto* ar = xcb_get_window_attributes_reply(c, ac[size_t(i)], nullptr);
                auto* gr = xcb_get_geometry_reply(c, gc[size_t(i)], nullptr);
                if (ar && gr)
                    kids[size_t(i)] = Attr{true, ar->map_state == XCB_MAP_STATE_VIEWABLE,
                                           int(gr->x), int(gr->y), int(gr->width),
                                           int(gr->height), int(gr->depth),
                                           VisualFor(ar->visual)};
                free(ar);
                free(gr);
            }
        }

        // A sheet surface covering us? It is unmanaged (our own window), so
        // the managed walk never lists it — check its map state directly;
        // the Map/UnmapNotify path in NoteEvent tracks it live meanwhile.
        sheetCovering_ = false;
        if (sheetWatch_)
        {
            XWindowAttributes sa;
            if (XGetWindowAttributes(d_, sheetWatch_, &sa) && sa.map_state == IsViewable)
                sheetCovering_ = true;
        }

        // The walk list is bottom-to-top; walk it backwards (top first).
        // Once every pixel is final, nothing below can change the picture —
        // stop. The skipped windows (ours) leave a permanent hole, so the
        // walk cannot reach zero; the floor measured at the end of the first
        // full walk is that unavoidable remainder, and reaching it means
        // everything real is painted.
        bool completed = true;
        plan_.clear();
        for (int i = n - 1; i >= 0; --i)
        {
            if (holeFloor_ >= 0 && uncovered_ <= holeFloor_)
            {
                completed = false;
                break;
            }
            Paint(ids[size_t(i)], kids[size_t(i)].x, kids[size_t(i)].y, &kids[size_t(i)]);
            if (dbg && holeFloor_ < 0)
            {
                const Attr& ka = kids[size_t(i)];
                if (ka.ok && ka.viewable && ka.width > 0 && ka.height > 0 &&
                    ka.x < x_ + w_ && ka.x + ka.width > x_ && ka.y < y_ + h_ &&
                    ka.y + ka.height > y_ && !IsOurs(ids[size_t(i)]) &&
                    ids[size_t(i)] != skip_)
                    printf("capture: visited %#lx %dx%d+@(%d,%d) depth %d reads %d\n",
                           (unsigned long)ids[size_t(i)], ka.width, ka.height, ka.x, ka.y,
                           ka.depth, reads_);
            }
        }
        if (completed)
            holeFloor_ = uncovered_;
        SyncDamages(ids, kids);
        if (dbg)
            for (const PlanRead& p : plan_)
                printf("capture: plan %#lx read %dx%d@root(%d,%d)\n", (unsigned long)p.w, p.rw,
                       p.rh, p.ax + p.rx, p.ay + p.ry);
        const auto t1 = std::chrono::steady_clock::now();

        ExtendEdges();
        const auto t2 = std::chrono::steady_clock::now();
        if (dbg)
            printf("capture: walk %ld ms (reads %d, cached %d), extend %ld ms\n",
                   long(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count()),
                   reads_, cachedReads_,
                   long(std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count()));
    }

    const std::vector<uint8_t>& pixels() const { return pixels_; }
    int reads() const { return reads_; }

    // Keeps one Damage per watched drawable: for each paintable toplevel
    // (a managed client — the walk's source is the EWMH managed list) its
    // mapped depth-24 subwindows, and the client itself when it has none.
    // Drawing into a subwindow damages its ancestors, so a client watch
    // sees the app's repaints wherever it draws. Positions are refreshed
    // every full walk
    // so damage rects can be rootified at consume time; a root event forces a
    // full walk, so a moved window's position is always current before its
    // next content damage lands. Errors (a window dying mid-sync) are
    // swallowed — the next walk re-syncs.
    void SyncDamages(const std::vector<Window>& ids, const std::vector<Attr>& kids)
    {
        if (root_ == 0 || damageEvBase_ < 0)
            return;
        std::unordered_map<Window, Watch> want;
        frameClients_.clear(); // rebuilt below; the read cache keys its validity on this
        for (size_t i = 0; i < ids.size(); ++i)
        {
            const Attr& a = kids[size_t(i)];
            if (!a.ok || !a.viewable || a.depth < 24 || a.width <= 0 || a.height <= 0)
                continue;
            if (IsOurs(ids[size_t(i)]))
                continue;
            const int wx0 = std::max(kids[size_t(i)].x, x_), wy0 = std::max(kids[size_t(i)].y, y_);
            const int wx1 = std::min(kids[size_t(i)].x + a.width, x_ + w_);
            const int wy1 = std::min(kids[size_t(i)].y + a.height, y_ + h_);
            if (wx0 >= wx1 || wy0 >= wy1)
                continue; // not over our region: its repaints cannot change us
            if (sizes_.find(ids[size_t(i)]) == sizes_.end() && getenv("ATRIUM_CAPTURE_DEBUG"))
                printf("capture: sizes += %#lx %dx%d@root(%d,%d)\n",
                       (unsigned long)ids[size_t(i)], a.width, a.height,
                       kids[size_t(i)].x, kids[size_t(i)].y);
            sizes_[ids[size_t(i)]] = {a.width, a.height};
            std::vector<Window> clients;
            Window r2 = 0, p2 = 0, *ch2 = nullptr;
            unsigned n2 = 0;
            if (XQueryTree(d_, ids[size_t(i)], &r2, &p2, &ch2, &n2) && ch2 && n2 > 0)
            {
                for (unsigned j = 0; j < n2; ++j)
                {
                    XWindowAttributes ca;
                    if (!XGetWindowAttributes(d_, ch2[j], &ca))
                        continue;
                    if (ca.map_state != IsViewable || ca.depth < 24 || ca.c_class == InputOnly)
                        continue;
                    if (ca.width <= 0 || ca.height <= 0)
                        continue;
                    want.emplace(ch2[j], Watch{0, kids[size_t(i)].x + ca.x,
                                               kids[size_t(i)].y + ca.y});
                    clients.push_back(ch2[j]);
                }
                XFree(ch2);
            }
            else
                want.emplace(ids[size_t(i)], Watch{0, kids[size_t(i)].x, kids[size_t(i)].y});
            frameClients_.emplace(ids[size_t(i)], std::move(clients));
        }
        for (auto it = damages_.begin(); it != damages_.end();)
        {
            if (want.find(it->first) == want.end())
            {
                g_xerror = 0;
                XDamageDestroy(d_, it->second.dmg);
                (void)g_xerror;
                it = damages_.erase(it);
            }
            else
                ++it;
        }
        for (const auto& kv : want)
        {
            auto it = damages_.find(kv.first);
            if (it != damages_.end())
            {
                it->second.x = kv.second.x;
                it->second.y = kv.second.y;
                continue;
            }
            g_xerror = 0;
            Damage dmg = XDamageCreate(d_, kv.first, XDamageReportRawRectangles);
            if (g_xerror)
            {
                (void)g_xerror;
                continue;
            }
            damages_.emplace(kv.first, Watch{dmg, kv.second.x, kv.second.y});
        }
    }

private:
    Visual* VisualFor(xcb_visualid_t id)
    {
        auto it = visuals_.find(id);
        if (it != visuals_.end())
            return it->second;
        XVisualInfo tmpl{};
        tmpl.visualid = (unsigned long)id;
        int n = 0;
        XVisualInfo* vi = XGetVisualInfo(d_, VisualIDMask, &tmpl, &n);
        Visual* v = vi && n > 0 ? vi[0].visual : nullptr;
        if (vi)
            XFree(vi);
        visuals_.emplace(id, v);
        return v;
    }

    // A reusable MIT-SHM image: the pixel fetch skips the socket copy (the
    // server writes straight into our shared buffer), which the whole-region
    // reads are bottlenecked on. One image at a time, recreated when the
    // bounding box changes shape or depth.
    XImage* ShmImage(int w, int h, Visual* visual, int depth)
    {
        if (shm_ && shm_->width == w && shm_->height == h && shmDepth_ == depth &&
            shmVisual_ == visual)
            return shm_;
        DropShm();
        shm_ = XShmCreateImage(d_, visual, depth, ZPixmap, nullptr, &shmInfo_, w, h);
        if (!shm_)
            return nullptr;
        shmInfo_.shmid = shmget(IPC_PRIVATE, size_t(shm_->bytes_per_line) * h, IPC_CREAT | 0600);
        if (shmInfo_.shmid < 0)
        {
            XDestroyImage(shm_);
            shm_ = nullptr;
            return nullptr;
        }
        shmInfo_.shmaddr = (char*)shmat(shmInfo_.shmid, nullptr, 0);
        shmInfo_.readOnly = False;
        shm_->data = shmInfo_.shmaddr;
        if (!XShmAttach(d_, &shmInfo_))
        {
            XDestroyImage(shm_);
            shm_ = nullptr;
            shmdt(shmInfo_.shmaddr);
            shmctl(shmInfo_.shmid, IPC_RMID, nullptr);
            return nullptr;
        }
        XSync(d_, False);
        shmDepth_ = depth;
        shmVisual_ = visual;
        return shm_;
    }

    void DropShm()
    {
        if (!shm_)
            return;
        XShmDetach(d_, &shmInfo_);
        XDestroyImage(shm_);
        shm_ = nullptr;
        shmdt(shmInfo_.shmaddr);
        shmctl(shmInfo_.shmid, IPC_RMID, nullptr);
    }

    // Our own surfaces (the dock, the launchpad sheet, the stage strip) are
    // never part of the backdrop. Their hidden-but-mapped windows are
    // transparent, so reading them contributes nothing — and each read costs
    // a slow server-side fetch (the whole-monitor profile showed ~500 ms of
    // exactly that per frame). They all carry an "Atrium" title; the names
    // are cached because a fresh XFetchName per window per frame would add
    // its own round trips.
    bool IsOurs(Window w)
    {
        auto it = names_.find(w);
        if (it == names_.end())
        {
            char* n = nullptr;
            XFetchName(d_, w, &n);
            std::string name = n ? n : "";
            if (n)
                XFree(n);
            it = names_.emplace(w, std::move(name)).first;
        }
        return it->second.find("Atrium") != std::string::npos;
    }

    // One pixel fetch + blend, shared by the full walk and the damage replay.
    // Returns whether a read happened; `record` appends the read to the plan
    // the incremental path replays against damage rects — and lets the read
    // come from the walk cache (the replay re-reads damaged rects, exactly
    // what the cache must not serve). `allowCached` (replay only) serves the
    // fetch from the cache when the entry is still valid: a churning frame
    // (an animated wallpaper's whole-window damage every vsync) replays the
    // whole plan, but only the windows that actually repainted changed —
    // the rest re-blend their cached pixels with no server round trip,
    // instead of re-reading megabytes every frame.
    bool ReadWindow(Window w, int ax, int ay, int rx, int ry, int rw, int rh, int depth,
                    Visual* visual, bool record, bool allowCached = false)
    {
        const bool dbg = getenv("ATRIUM_CAPTURE_DEBUG") != nullptr;
        static const bool noCache = getenv("ATRIUM_NOCACHE") != nullptr;
        const auto t0 = std::chrono::steady_clock::now();
        if ((record || allowCached) && !noCache)
        {
            // A cached read: same window, same geometry, and none of the
            // watched clients reported damage since the pixels were fetched
            // (a frame's own deco repaints are not covered by client damage —
            // the TTL bounds that). The wallpaper re-blends this way every
            // heartbeat walk with no server round trip at all.
            auto tryCache = [&](std::vector<ReadCache>& pool) -> bool
            {
                for (auto it = pool.begin(); it != pool.end(); ++it)
                {
                    bool same = it->w == w && it->depth == depth && it->visual == visual &&
                                it->ax == ax && it->ay == ay && it->rx == rx && it->ry == ry &&
                                it->rw == rw && it->rh == rh &&
                                std::chrono::steady_clock::now() - it->at <
                                    std::chrono::milliseconds(1100);
                    for (const auto& kv : it->dmg)
                    {
                        auto c = dmgCount_.find(kv.first);
                        if (c != dmgCount_.end() ? c->second != kv.second
                                                 : (kv.second != 0 && (same = false, true)))
                            same = false;
                    }
                    if (!same)
                        continue;
                    XImage* xi = XCreateImage(d_, visual, depth, ZPixmap, 0,
                                              (char*)it->px.data(), (unsigned)rw,
                                              (unsigned)rh, 32, size_t(rw) * 4);
                    if (!xi)
                        return false;
                    xi->byte_order = LSBFirst;
                    ++reads_;
                    ++cachedReads_;
                    Blend(xi, ax + rx, ay + ry);
                    xi->data = nullptr; // the bytes belong to the cache entry
                    XDestroyImage(xi);
                    if (record)
                    {
                        // The plan must carry cached reads too: the incremental
                        // replay re-reads damage rects against it, and an entry
                        // missing here would leave that area stale until the
                        // next heartbeat walk (a half-second of lagged glass).
                        // Walks consume last walk's fills: promote the entry
                        // so the rotation does not drop it unused.
                        plan_.push_back(PlanRead{w, ax, ay, rx, ry, rw, rh, depth, visual});
                        cache_.push_back(std::move(*it));
                        prevCache_.erase(it);
                    }
                    // A replay frame leaves the entry in place — the next
                    // replay also looks into cache_ (below).
                    return true;
                }
                return false;
            };
            if (tryCache(prevCache_))
                return true;
            // A replay frame also hits cache_: an earlier replay frame may
            // hold the promoted entry, and refusing it would re-read the
            // window once per churn frame — exactly what this path exists
            // to avoid. Walks must not: each entry serves one walk lookup.
            if (!record && tryCache(cache_))
                return true;
        }
        g_xerror = 0;
        XImage* img = nullptr;
        bool shm = false;
        if (!shmBroken_)
        {
            img = ShmImage(rw, rh, visual, depth);
            shm = img != nullptr;
            if (img)
            {
                if (!XShmGetImage(d_, w, img, rx, ry, AllPlanes) || g_xerror)
                {
                    DropShm();
                    // One strike: some servers refuse ShmGetImage on
                    // composited windows. Never churn the segment again.
                    shmBroken_ = true;
                    img = nullptr;
                }
            }
            else
                shmBroken_ = true;
        }
        if (!img)
        {
            shm = false;
            img = XGetImage(d_, w, rx, ry, rw, rh, AllPlanes, ZPixmap);
            XSync(d_, False);
            if (g_xerror)
            {
                if (img)
                    XDestroyImage(img);
                img = nullptr;
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        const int bpp = img ? img->bits_per_pixel : 0;
        const int order = img ? img->byte_order : 0;
        if (img)
        {
            ++reads_;
            Blend(img, ax + rx, ay + ry);
            if (record)
                plan_.push_back(PlanRead{w, ax, ay, rx, ry, rw, rh, depth, visual});
            // Fill the cache for the next walk: the fetched pixels plus this
            // frame's watched-client damage counters. Only packed 32-bit rows
            // are storable — the cache replays them with bytes_per_line =
            // rw*4. A frame with no watchable client (childless, or children
            // none of which passed the filters) falls back to watching itself.
            if (record && img->bits_per_pixel == 32 &&
                size_t(img->bytes_per_line) == size_t(rw) * 4)
            {
                ReadCache c;
                c.w = w;
                c.ax = ax;
                c.ay = ay;
                c.rx = rx;
                c.ry = ry;
                c.rw = rw;
                c.rh = rh;
                c.depth = depth;
                c.visual = visual;
                auto fc = frameClients_.find(w);
                if (fc != frameClients_.end() && !fc->second.empty())
                    for (Window cl : fc->second)
                        c.dmg.push_back({cl, dmgCount_[cl]});
                else
                    c.dmg.push_back({w, dmgCount_[w]});
                c.px.assign(img->data, img->data + size_t(rw) * rh * 4);
                c.at = t1;
                cache_.push_back(std::move(c));
            }
            else if (!record && allowCached && img->bits_per_pixel == 32 &&
                     size_t(img->bytes_per_line) == size_t(rw) * 4)
            {
                // The replay re-read a rect whose cache entry had gone
                // invalid (its client really repainted): refresh the entry
                // so the NEXT churn frame serves it from the cache again —
                // without this, one cursor blink re-read its window on
                // every animated-wallpaper frame until the next walk.
                for (auto& ce : prevCache_)
                {
                    if (ce.w != w || ce.ax != ax || ce.ay != ay || ce.rx != rx ||
                        ce.ry != ry || ce.rw != rw || ce.rh != rh || ce.depth != depth ||
                        ce.visual != visual)
                        continue;
                    auto fc = frameClients_.find(w);
                    ce.dmg.clear();
                    if (fc != frameClients_.end() && !fc->second.empty())
                        for (Window cl : fc->second)
                            ce.dmg.push_back({cl, dmgCount_[cl]});
                    else
                        ce.dmg.push_back({w, dmgCount_[w]});
                    ce.px.assign(img->data, img->data + size_t(rw) * rh * 4);
                    ce.at = t1;
                    break;
                }
            }
        }
        if (img && !shm)
            XDestroyImage(img);
        if (dbg)
        {
            const long ms =
                long(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
            if (ms > 20)
                printf("capture: slow read %#lx %dx%d depth %d bpp %d order %d%s — %ld ms\n",
                       (unsigned long)w, rw, rh, depth, bpp, order, shm ? " shm" : "", ms);
        }
        return img != nullptr;
    }

    void Paint(Window w, int ax, int ay, const Attr* pre = nullptr)
    {
        if (w == skip_)
            return;
        Attr tmp;
        if (!pre)
        {
            XWindowAttributes a;
            if (!XGetWindowAttributes(d_, w, &a))
                return;
            tmp = Attr{true, a.map_state == IsViewable, a.x, a.y, a.width, a.height, a.depth,
                       a.visual};
            pre = &tmp;
        }
        const Attr& a = *pre;
        if (!a.ok || !a.viewable || a.width <= 0 || a.height <= 0)
            return;
        if (IsOurs(w))
            return;

        const int wx0 = std::max(ax, x_), wy0 = std::max(ay, y_);
        const int wx1 = std::min(ax + a.width, x_ + w_), wy1 = std::min(ay + a.height, y_ + h_);
        if (wx0 >= wx1 || wy0 >= wy1)
            return;

        // Bounding box of this window's still-uncovered pixels in the region.
        int ux0 = wx1, uy0 = wy1, ux1 = wx0, uy1 = wy0;
        for (int y = wy0; y < wy1; ++y)
        {
            const uint8_t* row = &covered_[size_t(y - y_) * w_ + (wx0 - x_)];
            for (int x = wx0; x < wx1; ++x)
            {
                if (row[x - wx0])
                    continue;
                ux0 = std::min(ux0, x);
                ux1 = std::max(ux1, x + 1);
                uy0 = std::min(uy0, y);
                uy1 = std::max(uy1, y + 1);
            }
        }
        if (ux0 >= ux1 || uy0 >= uy1)
            return; // nothing left of this window to contribute

        if (a.depth >= 24)
            ReadWindow(w, ax, ay, ux0 - ax, uy0 - ay, ux1 - ux0, uy1 - uy0, a.depth, a.visual,
                       true);

        // Nothing real is left to paint: the window's children (a browser
        // keeps hundreds of helper windows under its frame) cannot change the
        // visible picture, and visiting them is a round trip each.
        if (holeFloor_ >= 0 && uncovered_ <= holeFloor_)
            return;

        Window r = 0, parent = 0, *kids = nullptr;
        unsigned n = 0;
        if (XQueryTree(d_, w, &r, &parent, &kids, &n) && kids)
        {
            for (unsigned i = 0; i < n; ++i)
            {
                XWindowAttributes ca;
                if (XGetWindowAttributes(d_, kids[i], &ca))
                    Paint(kids[i], ax + ca.x, ay + ca.y);
            }
            XFree(kids);
        }
    }

    // Copies pixels inward from whatever edge of the region has data. The
    // capture region can reach past the screen (the dock sits at the bottom
    // edge), where there is nothing to read; Atrium does the same with
    // GlassRenderer::ExtendBackdropEdges.
    void ExtendEdges()
    {
        // Rows below the last covered one repeat it; ditto columns.
        for (int y = h_ - 1; y >= 0; --y)
        {
            const uint8_t* row = &covered_[size_t(y) * w_];
            int coveredCols = 0;
            for (int x = 0; x < w_; ++x)
                coveredCols += row[x] ? 1 : 0;
            if (coveredCols == 0)
            {
                // Entire row is empty: copy the nearest non-empty row.
                int src = -1;
                for (int k = y - 1; k >= 0; --k)
                {
                    const uint8_t* r2 = &covered_[size_t(k) * w_];
                    int c2 = 0;
                    for (int x = 0; x < w_; ++x)
                        c2 += r2[x] ? 1 : 0;
                    if (c2 > 0)
                    {
                        src = k;
                        break;
                    }
                }
                if (src < 0)
                    continue;
                memcpy(&pixels_[size_t(y) * w_ * 4], &pixels_[size_t(src) * w_ * 4],
                       size_t(w_) * 4);
                memcpy(&covered_[size_t(y) * w_], &covered_[size_t(src) * w_], size_t(w_));
            }
        }
        // Horizontal: fill empty runs from the nearest non-empty pixel.
        for (int y = 0; y < h_; ++y)
        {
            uint8_t* crow = &covered_[size_t(y) * w_];
            uint8_t* prow = &pixels_[size_t(y) * w_ * 4];
            int last = -1;
            for (int x = 0; x < w_; ++x)
            {
                if (crow[x])
                {
                    last = x;
                    continue;
                }
                // Find next covered pixel to the right.
                int next = -1;
                for (int k = x + 1; k < w_; ++k)
                    if (crow[k])
                    {
                        next = k;
                        break;
                    }
                const int src = last >= 0 ? last : next;
                if (src < 0)
                    continue;
                memcpy(prow + size_t(x) * 4, prow + size_t(src) * 4, 4);
                crow[x] = 1;
            }
        }
    }

    void Blend(XImage* img, int ox, int oy)
    {
        const int rw = img->width, rh = img->height;
        // Grow this capture's changed box (region-local).
        {
            const int x0 = std::max(0, ox - x_), y0 = std::max(0, oy - y_);
            const int x1 = std::min(w_, ox - x_ + rw), y1 = std::min(h_, oy - y_ + rh);
            if (x1 > x0 && y1 > y0)
            {
                if (!fbSet_)
                {
                    fbX_ = x0;
                    fbY_ = y0;
                    fbW_ = x1 - x0;
                    fbH_ = y1 - y0;
                    fbSet_ = true;
                }
                else
                {
                    const int nx0 = std::min(fbX_, x0), ny0 = std::min(fbY_, y0);
                    const int nx1 = std::max(fbX_ + fbW_, x1), ny1 = std::max(fbY_ + fbH_, y1);
                    fbX_ = nx0;
                    fbY_ = ny0;
                    fbW_ = nx1 - nx0;
                    fbH_ = ny1 - ny0;
                }
            }
        }
        // The usual X server hands out 32-bit BGRX little-endian; read the
        // scanlines directly then — XGetPixel per pixel costs several times
        // the whole compositing budget on a monitor-sized region.
        const bool fast = img->bits_per_pixel == 32 && img->byte_order == LSBFirst;
        for (int y = 0; y < rh; ++y)
        {
            const size_t gi = size_t(oy - y_ + y) * size_t(w_) + size_t(ox - x_);
            uint8_t* drow = &pixels_[gi * 4];
            uint8_t* crow = &covered_[gi];
            const uint8_t* src = fast ? (const uint8_t*)img->data + size_t(y) * img->bytes_per_line
                                      : nullptr;
            for (int x = 0; x < rw; ++x)
            {
                if (crow[x])
                    continue;
                int r, g, b, alpha;
                if (fast)
                {
                    b = src[size_t(x) * 4 + 0];
                    g = src[size_t(x) * 4 + 1];
                    r = src[size_t(x) * 4 + 2];
                    alpha = img->depth == 32 ? src[size_t(x) * 4 + 3] : 255;
                }
                else
                {
                    const unsigned long p = XGetPixel(img, x, y);
                    r = int((p >> 16) & 0xff);
                    g = int((p >> 8) & 0xff);
                    b = int(p & 0xff);
                    alpha = img->depth == 32 ? int((p >> 24) & 0xff) : 255;
                }
                if (alpha == 0)
                    continue;
                uint8_t* d = drow + size_t(x) * 4;
                if (alpha == 255)
                {
                    d[0] = uint8_t(r);
                    d[1] = uint8_t(g);
                    d[2] = uint8_t(b);
                    crow[x] = 1;
                    --uncovered_;
                }
                else if (alpha > 8)
                {
                    // Composite over whatever is already there.
                    d[0] = uint8_t((r * alpha + d[0] * (255 - alpha)) / 255);
                    d[1] = uint8_t((g * alpha + d[1] * (255 - alpha)) / 255);
                    d[2] = uint8_t((b * alpha + d[2] * (255 - alpha)) / 255);
                    // Nearly opaque: stops the search below from reading through.
                    if (alpha > 190)
                    {
                        crow[x] = 1;
                        --uncovered_;
                    }
                }
            }
        }
    }

    Display* d_;
    int x_, y_, w_, h_;
    Window skip_;
    // This capture's changed box, region-local (Blend and ShiftBlock grow it;
    // Capture resets it). The publish box-averages only this for incremental
    // frames — the segment's rest already matches pixels_.
    bool fbSet_ = false, framePartial_ = false;
    int fbX_ = 0, fbY_ = 0, fbW_ = 0, fbH_ = 0;
    std::vector<uint8_t> pixels_;
    std::vector<uint8_t> covered_; // 1 = this pixel is final
    std::unordered_map<Window, std::string> names_; // WM_NAME per window id
    std::unordered_map<xcb_visualid_t, Visual*> visuals_; // visualid -> Xlib Visual
    long uncovered_ = 0; // pixels not yet final; 0 lets the walk stop early
    long holeFloor_ = -1; // the skipped windows' unavoidable remainder
    XImage* shm_ = nullptr;          // the reusable MIT-SHM fetch buffer
    XShmSegmentInfo shmInfo_{};
    int shmDepth_ = 0;
    Visual* shmVisual_ = nullptr;
    bool shmBroken_ = false; // ShmGetImage refused once: stop trying
    int reads_ = 0;
    std::unordered_map<Window, Watch> damages_; // content watch per client child
    int damageEvBase_ = -1;                     // the extension's event code base
    Window root_ = 0;
    bool dirty_ = true;  // set by damage/toplevel events, consumed by the pump
    bool full_ = false;  // a stack change: the next capture must be a full walk
    Window sheetWatch_ = 0;   // the sheet window's id, when we are the dock's helper
    bool sheetCovering_ = false; // it is viewable: the dock is hidden under it
    std::vector<Hit> hits_;     // buffered damage rectangles (window-local)
    std::vector<Rect> shifts_;  // strips a window move revealed (root coords)
    std::vector<PlanRead> plan_; // the last full walk's reads, replayed on damage
    std::unordered_map<Window, std::pair<int, int>> sizes_; // toplevel size, per walk
    Atom clientListAtom_ = 0; // _NET_CLIENT_LIST_STACKING, fetched once
    std::unordered_map<Window, long> dmgCount_; // damage events, per watched client
    std::vector<ReadCache> cache_, prevCache_;  // this walk's fills; last walk's, for lookup
    std::unordered_map<Window, std::vector<Window>> frameClients_; // frame -> its watched clients
    int cachedReads_ = 0; // of reads_, how many came from the cache (debug)
};

} // namespace

int main(int argc, char** argv)
{
    // Region to capture, in root coordinates.
    int x = argc > 1 ? atoi(argv[1]) : 0;
    int y = argc > 2 ? atoi(argv[2]) : 0;
    int w = argc > 3 ? atoi(argv[3]) : 868;
    int h = argc > 4 ? atoi(argv[4]) : 121;
    const int fps = argc > 5 ? atoi(argv[5]) : 8;
    const Window skip = argc > 6 ? Window(strtoul(argv[6], nullptr, 0)) : 0;
    // The Launchpad runs its own helper (a second window needs its own
    // backdrop), so the segment and the lock are nameable.
    const char* shmName = argc > 7 ? argv[7] : kShmName;
    const char* lockName = argc > 8 ? argv[8] : "/atrium-shell-capture.lock";
    // Our own spawns always pass absolute names; a bare token here is a
    // positional accident (a window id landing in the wrong slot) — publishing
    // to a throwaway segment would freeze the real one for the renderer.
    if (shmName[0] != '/')
        shmName = kShmName;
    if (lockName[0] != '/')
        lockName = "/atrium-shell-capture.lock";
    // The sheet window whose presence covers ours (the dock helper's argv):
    // while it is viewable the dock's backdrop is invisible and we idle.
    const Window sheetWatch = argc > 9 ? Window(strtoul(argv[9], nullptr, 0)) : 0;

    Display* d = XOpenDisplay(nullptr);
    if (!d)
    {
        fprintf(stderr, "capture: no display\n");
        return 1;
    }
    XSetErrorHandler(OnXError);
    Window root = DefaultRootWindow(d);

    // The walk reads full resolution (coverage precision needs it), but the
    // publish can box-average 2x2 into one backdrop pixel: the glass samples
    // the backdrop through mipmaps and a blur, where the halved resolution is
    // invisible, and the publish memcpy and the dock's texture upload move
    // four times less memory (the segment: 5.2 MB -> 1.3 MB). Set
    // ATRIUM_CAPTURE_SCALE=1 to publish full resolution instead.
    int scale = 1;
    {
        const char* s = getenv("ATRIUM_CAPTURE_SCALE");
        if (!(s && atoi(s) == 1))
            scale = 2;
    }
    const int DW = w / scale, DH = h / scale;
    const size_t pixels = size_t(DW) * DH * 4;
    const size_t total = sizeof(ShmHeader) + pixels;

    // One helper at a time: a stale helper from a previous dock run would keep
    // writing its old frame over ours, and the dock would show a frozen
    // backdrop. The lock is released by the kernel when this process exits.
    // The acquirer may be a dying one (the caller kills the old helper just
    // before starting us — SIGTERM is delivered, but death takes a moment), so
    // take the lock with a short wait instead of exiting at once.
    int lockFd = -1;
    bool locked = false;
    for (int attempt = 0; attempt < 60 && !locked; ++attempt) // ≤ 3 s
    {
        lockFd = shm_open(lockName, O_CREAT | O_RDWR, 0600);
        if (lockFd >= 0 && flock(lockFd, LOCK_EX | LOCK_NB) == 0)
            locked = true;
        else
            SleepMs(50);
    }
    if (!locked)
    {
        fprintf(stderr, "capture: another helper holds the lock; exiting\n");
        return 0;
    }

    // Die with the window we serve: when the dock (or the sheet) closes, its
    // window is destroyed — a helper that outlives it would hold the lock and
    // pin the segment to a dead geometry, locking out the next run.
    if (skip)
        XSelectInput(d, skip, StructureNotifyMask);

    shm_unlink(shmName); // a stale segment from a previous run
    const int fd = shm_open(shmName, O_CREAT | O_RDWR, 0600);
    if (fd < 0)
    {
        perror("shm_open");
        return 1;
    }
    if (ftruncate(fd, off_t(total)) != 0)
    {
        perror("ftruncate");
        return 1;
    }
    auto* hdr = (ShmHeader*)mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (hdr == MAP_FAILED)
    {
        perror("mmap");
        return 1;
    }
    auto* dstPixels = (unsigned char*)(hdr + 1);
    hdr->seq = 0;
    hdr->width = DW;
    hdr->height = DH;
    hdr->x = x;
    hdr->y = y;
    hdr->pad[0] = scale;

    printf("capture: %dx%d at (%d,%d), scale %d, skip %#lx -> %s @ %d fps\n", DW, DH, x, y,
           scale, skip, shmName, fps);
    fflush(stdout);

    StackCompositor compositor(d, x, y, w, h, skip);
    compositor.SetSheetWatch(sheetWatch);
    compositor.WatchRoot(root);
    if (sheetWatch)
        XSelectInput(d, sheetWatch, StructureNotifyMask); // Map/UnmapNotify → covered
    const int intervalMs = 1000 / (fps > 0 ? fps : 8);

    // Event-driven pacing. The capture runs when something behind actually
    // changed — a damage event (app repaint) or a toplevel map/move/stack
    // change — capped at the requested fps, plus a 500 ms heartbeat so a
    // reader's stale-detach never fires and slower changes still appear within
    // half a second. An idle desktop costs two small captures a second
    // instead of a readback storm every frame: the X server's serialized
    // readback is the machine's scarcest resource, and two always-reading
    // helpers starve each other with it (the dock fell from 30 to 5 fps when
    // the sheet joined at full rate). Repaint frames are incremental — only
    // the damaged rectangles are re-read (Capture's plan replay).
    auto lastPub = std::chrono::steady_clock::now() - std::chrono::milliseconds(intervalMs);
    auto nextFrame = lastPub + std::chrono::milliseconds(intervalMs);
    // Set 2 s back so the very first capture is a full walk.
    auto lastFull = std::chrono::steady_clock::now() - std::chrono::milliseconds(2000);
    for (;;)
    {
        bool destroyed = false;
        while (XPending(d))
        {
            XEvent e;
            XNextEvent(d, &e);
            // StructureNotify was selected on the skip window and
            // SubstructureNotify on the root: only the skip's own destruction
            // ends us (the root's events are just dirt).
            if (e.type == DestroyNotify && (Window)e.xdestroywindow.window == skip)
                destroyed = true;
            else
                compositor.NoteEvent(e);
        }
        if (destroyed)
        {
            printf("capture: window %#lx gone; exiting\n", (unsigned long)skip);
            return 0;
        }

        const auto now = std::chrono::steady_clock::now();
        const bool due = now - lastPub >= std::chrono::milliseconds(500);
        // Covered by a sheet surface: damage events mean nothing (the dock is
        // invisible) — captures fall back to the heartbeat until it closes.
        const bool covered = compositor.SheetCovering();
        const bool want = due || (compositor.DirtyFlag() && !covered && now >= nextFrame);
        if (want)
        {
            bool full = false;
            const bool dirty = compositor.TakeDirty(&full);
            // Each readback synchronises with the compositor's GL pipeline, so
            // a frame's cost is stall time the whole desktop pays for. Measure
            // it and stretch the next interval by 3x the cost: cheap frames
            // (a small damage rect) keep the requested fps, expensive ones (a
            // page repainting its whole area behind the glass) throttle
            // themselves — at ~30 ms a read the 15 fps cap would otherwise
            // spend 3/4 of every second serialising the X server, and every
            // animation on screen (notifications included) drops frames.
            const auto tCap = std::chrono::steady_clock::now();
            // The heartbeat only produces a full walk when nothing else
            // dirtied the flags: `dirty` rides the same branch and any
            // capture refreshes lastPub, so on a desktop where some watched
            // window repaints at least twice a second (a spinner in a corner
            // of the app over the region is enough) every capture is
            // incremental and the full walk starves indefinitely. Then
            // structural drift freezes into the backdrop forever: a window
            // that changed stacking without a root event reaching us is not
            // in the plan, so its damage replays paint nothing, and the
            // stale reads the old plan does hold keep coming out of the
            // cache. A desktop switch caught mid-flight (the old window
            // already unmapped, the new one not yet mapped) is exactly such
            // a freeze — seen live as a wallpaper band that outlived the
            // windows over it. Bound it: force the walk once a second.
            const bool incremental = dirty && !covered && !full &&
                                     now - lastFull < std::chrono::milliseconds(1000);
            compositor.Capture(incremental);
            if (!incremental)
                lastFull = now;

            // What to publish. Full walks and the full-res path republish the
            // whole region; an incremental frame publishes only its changed
            // box — the segment's rest already matches pixels_, and the seq
            // stays even-stable through the partial write (readers of this
            // frame hold the same bytes for the untouched area). An
            // incremental frame whose damage missed the region entirely has
            // nothing to publish: no seq bump, so the renderer keeps its
            // frame instead of redrawing an identical picture.
            int bx = 0, by = 0, bw = w, bh = h;
            // Ground truth, not the pump's guess: FramePartial() is true only
            // for frames the damage replay actually drew (a Capture that fell
            // through to a full walk publishes everything; one whose damage
            // missed the region returned before drawing anything).
            const bool partial = scale != 1 && compositor.FramePartial();
            const bool hasBox = compositor.FrameBox(&bx, &by, &bw, &bh);
            if (partial && !hasBox)
            {
                lastPub = now;
                continue;
            }
            if (hasBox)
            {
                // Even-align outward so the 2x2 blocks of the box's border
                // average whole pixels.
                bx = bx & ~1;
                by = by & ~1;
                bw = std::min(w - bx, (bw + 1) & ~1);
                bh = std::min(h - by, (bh + 1) & ~1);
            }

            // Odd seq: a reader that sees it must not trust the pixels.
            hdr->seq = hdr->seq + 1;
            __sync_synchronize();
            if (scale == 1)
            {
                memcpy(dstPixels, compositor.pixels().data(), pixels);
                for (size_t i = 3; i < pixels; i += 4)
                    dstPixels[i] = 255; // the composited desktop is opaque
            }
            else
            {
                // Box-average each 2x2 block; the coverage holes (under the
                // dock itself) average toward black exactly as before.
                const uint8_t* src = compositor.pixels().data();
                const int dx0 = bx / 2, dy0 = by / 2, dx1 = (bx + bw) / 2,
                          dy1 = (by + bh) / 2;
                for (int dy = dy0; dy < dy1; ++dy)
                {
                    const uint8_t* r0 = src + size_t(2 * dy) * w * 4;
                    const uint8_t* r1 = 2 * dy + 1 < h ? r0 + size_t(w) * 4 : r0;
                    uint8_t* d = dstPixels + size_t(dy) * DW * 4 + size_t(dx0) * 4;
                    for (int dx = dx0; dx < dx1; ++dx)
                    {
                        const uint8_t* p00 = r0 + size_t(2 * dx) * 4;
                        const uint8_t* p01 = 2 * dx + 1 < w ? p00 + 4 : p00;
                        const uint8_t* p10 = r1 + size_t(2 * dx) * 4;
                        const uint8_t* p11 = 2 * dx + 1 < w ? p10 + 4 : p10;
                        d[0] = uint8_t((p00[0] + p01[0] + p10[0] + p11[0]) >> 2);
                        d[1] = uint8_t((p00[1] + p01[1] + p10[1] + p11[1]) >> 2);
                        d[2] = uint8_t((p00[2] + p01[2] + p10[2] + p11[2]) >> 2);
                        d[3] = 255;
                        d += 4;
                    }
                }
            }
            __sync_synchronize();
            hdr->seq = hdr->seq + 1; // even: a complete frame

            const auto costMs = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - tCap)
                                        .count());
            lastPub = now;
            // Stretch the next slot by the frame's cost, but never below half
            // the requested rate: motion behind the glass must keep flowing
            // (a 3x stretch collapsed a busy desktop to ~4-8 fps — read as
            // "the glass lags and stutters" — while each big read also
            // stalled the whole desktop). Half-rate is the floor; a genuinely
            // heavy page still cannot drive more than that.
            nextFrame = now + std::chrono::milliseconds(std::max(
                                   intervalMs, std::min(2 * intervalMs, costMs * 2)));
            continue;
        }
        // Idle: wait a short slice and re-drain. A dirty-but-rate-capped
        // helper re-checks sooner so the next frame lands on time.
        SleepMs(compositor.DirtyFlag() ? 2 : 8);
    }
    (void)root;
    return 0;
}
