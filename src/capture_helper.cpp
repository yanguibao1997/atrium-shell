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

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

    void Capture()
    {
        std::fill(pixels_.begin(), pixels_.end(), 0);
        std::fill(covered_.begin(), covered_.end(), 0);
        reads_ = 0;

        Window root = DefaultRootWindow(d_);
        Window r = 0, parent = 0, *kids = nullptr;
        unsigned n = 0;
        if (!XQueryTree(d_, root, &r, &parent, &kids, &n) || !kids)
            return;
        // The children list is bottom-to-top; walk it backwards.
        for (int i = int(n) - 1; i >= 0; --i)
        {
            XWindowAttributes a;
            if (XGetWindowAttributes(d_, kids[i], &a))
                Paint(kids[i], a.x, a.y);
        }
        XFree(kids);

        ExtendEdges();
    }

    const std::vector<uint8_t>& pixels() const { return pixels_; }
    int reads() const { return reads_; }

private:
    void Paint(Window w, int ax, int ay)
    {
        if (w == skip_)
            return;
        XWindowAttributes a;
        if (!XGetWindowAttributes(d_, w, &a))
            return;
        if (a.map_state != IsViewable || a.width <= 0 || a.height <= 0)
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
        {
            const int rx = ux0 - ax, ry = uy0 - ay;
            const int rw = ux1 - ux0, rh = uy1 - uy0;
            g_xerror = 0;
            XImage* img = XGetImage(d_, w, rx, ry, rw, rh, AllPlanes, ZPixmap);
            XSync(d_, False);
            if (img && !g_xerror)
            {
                ++reads_;
                Blend(img, ux0, uy0);
            }
            if (img)
                XDestroyImage(img);
        }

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
                }
                else if (alpha > 8)
                {
                    // Composite over whatever is already there.
                    d[0] = uint8_t((r * alpha + d[0] * (255 - alpha)) / 255);
                    d[1] = uint8_t((g * alpha + d[1] * (255 - alpha)) / 255);
                    d[2] = uint8_t((b * alpha + d[2] * (255 - alpha)) / 255);
                    // Nearly opaque: stops the search below from reading through.
                    if (alpha > 190)
                        crow[x] = 1;
                }
            }
        }
    }

    Display* d_;
    int x_, y_, w_, h_;
    Window skip_;
    std::vector<uint8_t> pixels_;
    std::vector<uint8_t> covered_; // 1 = this pixel is final
    int reads_ = 0;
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

    Display* d = XOpenDisplay(nullptr);
    if (!d)
    {
        fprintf(stderr, "capture: no display\n");
        return 1;
    }
    XSetErrorHandler(OnXError);
    Window root = DefaultRootWindow(d);

    const size_t pixels = size_t(w) * h * 4;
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
    hdr->width = w;
    hdr->height = h;
    hdr->x = x;
    hdr->y = y;

    printf("capture: %dx%d at (%d,%d), skip %#lx -> %s @ %d fps\n", w, h, x, y, skip, shmName, fps);
    fflush(stdout);

    StackCompositor compositor(d, x, y, w, h, skip);
    const int intervalMs = 1000 / (fps > 0 ? fps : 8);
    for (;;)
    {
        compositor.Capture();

        // Odd seq: a reader that sees it must not trust the pixels.
        hdr->seq = hdr->seq + 1;
        __sync_synchronize();
        memcpy(dstPixels, compositor.pixels().data(), pixels);
        for (size_t i = 3; i < pixels; i += 4)
            dstPixels[i] = 255; // the composited desktop is opaque
        __sync_synchronize();
        hdr->seq = hdr->seq + 1; // even: a complete frame

        // The frame interval, in slices: between them, watch for the served
        // window's destruction (StructureNotify was selected on it) — exit at
        // once instead of outliving the window that feeds us.
        for (int waited = 0; waited < intervalMs; waited += 20)
        {
            bool destroyed = false;
            while (XPending(d))
            {
                XEvent e;
                XNextEvent(d, &e);
                if (e.type == DestroyNotify)
                    destroyed = true;
            }
            if (destroyed)
            {
                printf("capture: window %#lx gone; exiting\n", (unsigned long)skip);
                return 0;
            }
            SleepMs(std::min(20, intervalMs - waited));
        }
    }
    (void)root;
    return 0;
}
