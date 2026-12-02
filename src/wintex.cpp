#include "wintex.h"

#include <X11/extensions/Xcomposite.h>

#include <xcb/xcb.h>
#include <xcb/xcbext.h>

#include <EGL/eglext.h>

#include <GL/gl.h>
#include <GL/glext.h>

// <X11/Xlib-xcb.h> ships in a dev package this machine lacks; the whole API
// we need is this one call into libX11-xcb (linked directly, like the capture
// helper's CMakeLists already does).
extern "C" xcb_connection_t* XGetXCBConnection(Display*);

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace atrium {

namespace {

constexpr int kMinWindowPx = 8; // skip helper/tooltip-sized windows

// XComposite NameWindowPixmap, raw XCB: the dev headers for libxcb-composite
// are missing on this machine, but the request is three words with no reply.
// The client allocates the pixmap id itself (xcb_generate_id), exactly what
// XCompositeNameWindowPixmap does under the hood. Errors arrive asynchronously
// — the pixmap geometry check below is what validates the call.
uint8_t CompositeOpcode(xcb_connection_t* c)
{
    static int opcode = -1;
    if (opcode >= 0)
        return uint8_t(opcode);
    xcb_query_extension_cookie_t ck = xcb_query_extension(c, 9, "Composite");
    xcb_query_extension_reply_t* rp = xcb_query_extension_reply(c, ck, nullptr);
    opcode = rp && rp->present ? int(rp->major_opcode) : 0;
    free(rp);
    return uint8_t(opcode);
}

bool NameWindowPixmapXcb(Display* d, Window w, Pixmap* out)
{
    // Xlib's own call: raw xcb_send_request on the shared Xlib-xcb connection
    // was probed five ways (count 1/2, trailing empty iovec, registered ext)
    // and every form came back BadMatch where Xlib's identical request
    // succeeded — whatever libxcb needs on a hybrid connection, the generated
    // wrappers have it. The call itself is void (no round trip); errors land
    // in the async handler, which goes quiet for this expected class.
    const Pixmap px = XCompositeNameWindowPixmap(d, w);
    if (!px)
        return false;
    // The pixmap exists only if the request succeeded; this round trip is the
    // check (Status 0 on error, error delivered to the quiet handler).
    Window rr = 0;
    int gx = 0, gy = 0;
    unsigned gw = 0, gh = 0, bw = 0, dep = 0;
    if (!XGetGeometry(d, px, &rr, &gx, &gy, &gw, &gh, &bw, &dep))
        return false;
    *out = px;
    return true;
}

PFNEGLCREATEIMAGEKHRPROC CreateImageFn()
{
    static PFNEGLCREATEIMAGEKHRPROC fn =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    return fn;
}
PFNEGLDESTROYIMAGEKHRPROC DestroyImageFn()
{
    static PFNEGLDESTROYIMAGEKHRPROC fn =
        (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    return fn;
}
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC ImageTargetTextureFn()
{
    static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC fn =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    return fn;
}

} // namespace

WindowTextureSet::~WindowTextureSet()
{
    // Damage watches die with the X connection; textures and images die with
    // the GL context and display, which the owning renderer tears down. A
    // deliberate leak of GL names here costs nothing.
    if (!d_)
        return;
    for (const auto& kv : damages_)
        XDamageDestroy(d_, kv.second.dmg);
}

bool WindowTextureSet::Init(Display* d, Window served)
{
    d_ = d;
    served_ = served;
    root_ = DefaultRootWindow(d);
    if (!root_)
        return false;
    int errBase = 0;
    if (XDamageQueryExtension(d_, &damageEvBase_, &errBase) == 0)
        damageEvBase_ = -1;
    // Stack changes (map/unmap/move/resize/restack/destroy of any toplevel)
    // invalidate the walk. Content repaints arrive as Damage events.
    XSelectInput(d_, root_, SubstructureNotifyMask);
    return true;
}

void WindowTextureSet::SetRegion(int x, int y, int w, int h)
{
    if (x == rx_ && y == ry_ && w == rw_ && h == rh_)
        return;
    rx_ = x;
    ry_ = y;
    rw_ = w;
    rh_ = h;
    dirty_ = true;
    ++damageGen_;
}

void WindowTextureSet::NoteEvent(const XEvent& e)
{
    // xcb-level protocol errors land in the event queue as type 0 (e.g. a
    // NameWindowPixmap refused for an unredirected window); they are expected.
    if (e.type == 0)
        return;
    if (damageEvBase_ >= 0 && e.type == damageEvBase_ + XDamageNotify)
    {
        ++damageGen_;
        return;
    }
    if (root_ && e.xany.window == root_)
    {
        // Map/Unmap/Configure/Circulate/DestroyNotify on the root's children.
        dirty_ = true;
        ++damageGen_;
    }
}

bool WindowTextureSet::IsOurs(Window w)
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

void WindowTextureSet::Drop(Window w)
{
    auto it = bound_.find(w);
    if (it == bound_.end())
        return;
    if (it->second.img && DestroyImageFn())
        DestroyImageFn()(eglGetCurrentDisplay(), it->second.img);
    if (it->second.tex)
        glDeleteTextures(1, &it->second.tex);
    bound_.erase(it);
}

bool WindowTextureSet::Refresh(EGLDisplay ed, EGLContext ec)
{
    static int dbgWalks = 0; // TEMP DEBUG
    if (rw_ <= 0 || rh_ <= 0 || !d_)
        return true;

    // Heartbeat: rewalk at most twice a second even without events — it
    // revalidates every pixmap (a compositor restart re-creates them all)
    // and resyncs damage watches.
    const auto now = std::chrono::steady_clock::now();
    if (!dirty_ && now - lastWalk_ < std::chrono::milliseconds(500))
        return !broken_;
    dirty_ = false;
    lastWalk_ = now;

    xcb_connection_t* c = XGetXCBConnection(d_);
    xcb_query_tree_cookie_t tc = xcb_query_tree(c, root_);
    xcb_query_tree_reply_t* tr = xcb_query_tree_reply(c, tc, nullptr);
    if (!tr)
        return !broken_;
    const xcb_window_t* ch = xcb_query_tree_children(tr);
    const int n = int(tr->children_len);
    // (.resize(), not constructor parentheses — `vector<T> v(size_t(n))` is
    // the most-vexing-parse and declares a function.)
    std::vector<Window> ids;
    std::vector<Attr> kids;
    std::vector<xcb_get_window_attributes_cookie_t> ac;
    std::vector<xcb_get_geometry_cookie_t> gc;
    ids.resize(size_t(n));
    kids.resize(size_t(n));
    ac.resize(size_t(n));
    gc.resize(size_t(n));
    for (int i = 0; i < n; ++i)
    {
        ids[size_t(i)] = Window(ch[i]);
        ac[size_t(i)] = xcb_get_window_attributes(c, ch[i]);
        gc[size_t(i)] = xcb_get_geometry(c, ch[i]);
    }
    for (int i = 0; i < n; ++i)
    {
        auto* ar = xcb_get_window_attributes_reply(c, ac[size_t(i)], nullptr);
        auto* gr = xcb_get_geometry_reply(c, gc[size_t(i)], nullptr);
        if (ar && gr)
            kids[size_t(i)] = Attr{true, ar->map_state == XCB_MAP_STATE_VIEWABLE, false,
                                   int(gr->x), int(gr->y), int(gr->width), int(gr->height),
                                   int(gr->depth)};
        free(ar);
        free(gr);
    }
    free(tr);

    // Top-down coverage walk, the capture helper's logic without the pixel
    // reads: a window's rect marks its pixels final (optimistically opaque),
    // our own windows leave permanent holes, and once only holes remain the
    // walk stops. The floor is learned from the first complete walk.
    std::vector<uint8_t> covered(size_t(rw_) * rh_, 0);
    long uncovered = long(covered.size());
    entries_.clear();
    std::vector<std::pair<Window, int>> want; // window id + index into kids
    bool completed = true;
    for (int i = n - 1; i >= 0; --i)
    {
        if (holeFloor_ >= 0 && uncovered <= holeFloor_)
        {
            completed = false;
            break;
        }
        const Attr& a = kids[size_t(i)];
        if (!a.ok || !a.viewable || a.width <= 0 || a.height <= 0)
            continue;
        if (ids[size_t(i)] == served_ || IsOurs(ids[size_t(i)]))
            continue; // hole: the glass sits there anyway
        const int wx0 = std::max(a.x, rx_), wy0 = std::max(a.y, ry_);
        const int wx1 = std::min(a.x + a.width, rx_ + rw_);
        const int wy1 = std::min(a.y + a.height, ry_ + rh_);
        if (wx0 >= wx1 || wy0 >= wy1 || a.depth < 24)
            continue;
        want.push_back({ids[size_t(i)], int(i)});
        // Optimistically opaque: everything under this rect stops mattering.
        for (int y = wy0; y < wy1; ++y)
        {
            uint8_t* row = &covered[size_t(y - ry_) * rw_ + size_t(wx0 - rx_)];
            for (int x = 0; x < wx1 - wx0; ++x)
                if (!row[x])
                {
                    row[x] = 1;
                    --uncovered;
                }
        }
        if (uncovered == 0)
            break;
    }
    if (completed)
        holeFloor_ = uncovered;
    {
        // TEMP DEBUG: what did the walk see?
        if (dbgWalks < 3)
        {
            ++dbgWalks;
            printf("[wintex] walk %d: %d root kids, want %zu, uncovered %ld, floor %d\n",
                   dbgWalks, n, want.size(), uncovered, holeFloor_);
            for (int i = n - 1; i >= 0 && i > n - 8; --i)
                printf("[wintex]   top[%d] %#lx ok=%d view=%d %dx%d@(%d,%d) depth %d\n", i,
                       (unsigned long)ids[size_t(i)], kids[size_t(i)].ok,
                       kids[size_t(i)].viewable, kids[size_t(i)].width, kids[size_t(i)].height,
                       kids[size_t(i)].x, kids[size_t(i)].y, kids[size_t(i)].depth);
        }
    }

    // Bindings: re-name every wanted window's pixmap (a walk is rare, so the
    // void request + one geometry round trip per window is nothing) and keep,
    // replace or create the EGL image + texture.
    for (const auto& [w, ki] : want)
    {
        const Attr& a = kids[size_t(ki)];
        Pixmap px = 0;
        if (!NameWindowPixmapXcb(d_, w, &px))
        {
            Drop(w); // unredirected (a fullscreen GL app): the glass shows what is behind it
            if (dbgWalks < 3) // TEMP DEBUG
                printf("[wintex]   name-pixmap FAILED for %#lx\n", (unsigned long)w);
            continue;
        }
        auto it = bound_.find(w);
        if (it != bound_.end() && it->second.px == px && it->second.x == a.x &&
            it->second.y == a.y && it->second.w == a.width && it->second.h == a.height)
            continue; // unchanged
        if (it != bound_.end())
            Drop(w);

        EGLImage img = nullptr;
        unsigned tex = 0;
        if (CreateImageFn() && ImageTargetTextureFn())
        {
            img = CreateImageFn()(ed, ec, EGL_NATIVE_PIXMAP_KHR,
                                  (EGLClientBuffer)(uintptr_t)px, nullptr);
            if (!img || eglGetError() != EGL_SUCCESS)
                img = nullptr;
        }
        if (img)
        {
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            ImageTargetTextureFn()(GL_TEXTURE_2D, img);
            if (glGetError() != GL_NO_ERROR)
            {
                glDeleteTextures(1, &tex);
                tex = 0;
                DestroyImageFn()(ed, img);
                img = nullptr;
            }
        }
        if (!img)
        {
            if (!broken_)
                printf("[wintex] image import failed for %#lx; falling back\n",
                       (unsigned long)w);
            broken_ = true;
            continue;
        }
        Binding b;
        b.px = px;
        b.img = img;
        b.tex = tex;
        b.x = a.x;
        b.y = a.y;
        b.w = a.width;
        b.h = a.height;
        bound_.emplace(w, b);
    }
    // Windows that left the list: release their bindings. (Drop erases from
    // bound_ itself, so restart the scan — the map holds a handful of entries.)
    bool dropped = true;
    while (dropped)
    {
        dropped = false;
        for (auto it = bound_.begin(); it != bound_.end(); ++it)
        {
            const bool wanted =
                std::any_of(want.begin(), want.end(),
                            [&it](const std::pair<Window, int>& v) { return v.first == it->first; });
            if (!wanted)
            {
                Drop(it->first);
                dropped = true;
                break;
            }
        }
    }

    for (const auto& [w, ki] : want)
    {
        (void)ki;
        auto it = bound_.find(w);
        if (it == bound_.end())
            continue;
        entries_.push_back(Entry{it->second.tex, it->second.x, it->second.y, it->second.w,
                                 it->second.h});
    }

    SyncDamages(ids, kids);
    return !broken_;
}

// One XDamage watch per paintable client child of a bound toplevel — the
// frame itself never reports its client's repaints (the capture helper
// measured 3 s of zero events over a repainting page before learning this).
// Rectangles are irrelevant here: a live texture needs only the fact that
// something changed.
void WindowTextureSet::SyncDamages(const std::vector<Window>& ids, const std::vector<Attr>& kids)
{
    if (damageEvBase_ < 0)
        return;
    std::unordered_map<Window, Watch> wantWatches;
    // (Rebuilt from the bindings: their client children.)
    for (const auto& kv : bound_)
    {
        const Window w = kv.first;
        Window r = 0, parent = 0, *kids2 = nullptr;
        unsigned n2 = 0;
        if (!XQueryTree(d_, w, &r, &parent, &kids2, &n2) || !kids2 || n2 == 0)
        {
            wantWatches.emplace(w, Watch{0}); // childless frame: watch itself
            if (kids2)
                XFree(kids2);
            continue;
        }
        for (unsigned j = 0; j < n2; ++j)
        {
            XWindowAttributes ca;
            if (!XGetWindowAttributes(d_, kids2[j], &ca))
                continue;
            if (ca.map_state != IsViewable || ca.depth < 24 || ca.c_class == InputOnly)
                continue;
            if (ca.width <= 0 || ca.height <= 0)
                continue;
            wantWatches.emplace(kids2[j], Watch{0});
        }
        XFree(kids2);
    }
    for (auto it = damages_.begin(); it != damages_.end();)
    {
        if (wantWatches.find(it->first) == wantWatches.end())
        {
            XDamageDestroy(d_, it->second.dmg);
            it = damages_.erase(it);
        }
        else
            ++it;
    }
    for (const auto& kv : wantWatches)
    {
        if (damages_.count(kv.first))
            continue;
        Damage dmg = XDamageCreate(d_, kv.first, XDamageReportRawRectangles);
        damages_.emplace(kv.first, Watch{dmg});
    }
}

} // namespace atrium
