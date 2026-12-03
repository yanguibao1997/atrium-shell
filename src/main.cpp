// Atrium Shell — a macOS-style dock for Linux/X11, ported from Atrium Desktop.
//
// What this first build does: an always-on-top glass capsule at the bottom of
// the screen that refracts the live desktop behind it, with the Dock's
// pointer magnification wave and app icons.
#include "app_gl.h"
#include "apps.h"
#include "backdrop.h"
#include "control_center.h"
#include "hover_wave.h"
#include "launch.h"
#include "launchpad.h"
#include "menu.h"
#include "overlay.h"
#include "pins.h"
#include "preview.h"
#include "settings.h"
#include "stage.h"
#include "topbar.h"
#include "windows.h"

#include <X11/Xlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <execinfo.h>
#include <string.h>
#include <unistd.h>
#include <string>
#include <vector>

using namespace atrium;

namespace {

// Where atrium-shell-capture sits relative to the dock binary.
constexpr const char* kHelperDir = "./build";

DockLayout ComputeLayout(const Material& m, const std::vector<AppIcon>& apps, float scale)
{
    DockLayout L;
    L.count = int(apps.size());
    L.inset = 10.f * scale;
    const float barH = m.height * scale;
    const float icon = std::clamp(m.iconSize * scale, 12.f * scale, barH - 16.f * scale);
    L.plate = std::max(icon + 4.f * scale, std::min(barH - 12.f * scale, std::round(icon * 1.55f)));
    L.gap = std::max(2.f * scale, m.iconSpacing * scale);
    L.pitch = L.plate + L.gap;

    const float pad = (barH - L.plate) / 2.f + 4.f * scale;
    L.barW = L.count > 0 ? 2 * pad + L.count * L.plate + (L.count - 1) * L.gap : 2 * pad;
    L.barW = std::max(L.barW, barH * 2.f);
    return L;
}

// The app context menu, following Atrium's app_menus.cpp: the app's name on
// top, 打开, then the desktop file's actions (the freedesktop "tasks", the
// equivalent of the Windows jump list Atrium reads), then the pin toggle and
// the close group.
std::vector<MenuEntry> BuildAppMenu(const AppIcon& app, size_t windowCount, bool hasPid,
                                    bool pinned)
{
    std::vector<MenuEntry> es;
    MenuEntry header;
    header.text = app.name;
    header.header = true;
    es.push_back(std::move(header));
    es.push_back(MenuEntry{}); // separator

    es.push_back({"打开", 1, false, false});
    for (size_t i = 0; i < app.actions.size() && i < 8; ++i)
        es.push_back({app.actions[i].name, 10 + int(i), false, false});

    es.push_back(MenuEntry{});
    es.push_back({pinned ? "从 Dock 中移除" : "在 Dock 中保留", pinned ? 111 : 110, false, false});
    es.push_back({windowCount > 1 ? "关闭所有窗口" : "关闭窗口", 100, windowCount == 0, false});
    es.push_back({"强制退出", 101, !hasPid, false});
    return es;
}

// Atrium's force-close confirm (Close Program): a header naming the app, the
// warning as a dimmed (unclickable) row, then the pair.
std::vector<MenuEntry> BuildForceCloseMenu(const std::string& name)
{
    std::vector<MenuEntry> es;
    es.push_back({"强制退出 " + name + "？", 0, false, true});
    es.push_back({"未保存的内容将会丢失", 0, true, false});
    es.push_back(MenuEntry{});
    es.push_back({"强制退出", 102, false, false});
    es.push_back({"取消", 103, false, false});
    return es;
}

// Uninstallers and the like never belong in the dock's default slice (the
// alphabetically-first entries would otherwise carry them).
bool Junky(const std::string& s)
{
    std::string low;
    low.reserve(s.size());
    for (char c : s)
        low.push_back(char(std::tolower((unsigned char)c)));
    return low.find("uninst") != std::string::npos || s.find("卸载") != std::string::npos;
}

// The dock's own menu, on the empty capsule.
std::vector<MenuEntry> BuildBarMenu()
{
    std::vector<MenuEntry> es;
    es.push_back({"显示桌面", 200, false, false});
    es.push_back({"任务管理器", 201, false, false});
    es.push_back({"控制中心", 203, false, false});
    es.push_back({"设置…", 204, false, false});
    es.push_back(MenuEntry{});
    es.push_back({"退出 Atrium Shell", 202, false, false});
    return es;
}

// The Launchpad's dock tile: nine rounded dots on a clear plate, as macOS's.
// A procedural glyph — no desktop entry carries one.
AppIcon MakeLaunchpadTile()
{
    AppIcon a;
    a.name = "启动台";
    a.width = a.height = 128;
    a.rgba.assign(size_t(128) * 128 * 4, 0);
    auto inside = [](float px, float py, float cx, float cy, float half, float r) {
        const float dx = std::max(std::fabs(px - cx) - half, 0.f);
        const float dy = std::max(std::fabs(py - cy) - half, 0.f);
        return std::sqrt(dx * dx + dy * dy) <= r;
    };
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x)
            for (int c = 0; c < 3; ++c)
                for (int r = 0; r < 3; ++r)
                    // Round dots: pitch 42.7 with radius 13 leaves ~16px gaps
                    // (a half-extent here made the dots merge into one blob).
                    if (inside(float(x) + .5f, float(y) + .5f, float(c) * 42.7f + 21.3f,
                               float(r) * 42.7f + 21.3f, 0.f, 13.f))
                    {
                        uint8_t* p = &a.rgba[(size_t(y) * 128 + x) * 4];
                        p[0] = p[1] = p[2] = 250; // premultiplied white
                        p[3] = 255;
                    }
    return a;
}

} // namespace

int main()
{
    // stdout is a pipe/file when the dock is started from a script, where it
    // is fully buffered and every log line would sit unseen until exit.
    setvbuf(stdout, nullptr, _IOLBF, 0);

    // Launched apps are our children: without a reaper each one that exits
    // lingers as a zombie for the dock's lifetime. (system()'s own child can
    // get reaped from under it, but its status is ignored everywhere.)
    struct sigaction sa {};
    sa.sa_handler = [](int) {
        int st;
        while (waitpid(-1, &st, WNOHANG) > 0)
        {
        }
    };
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, nullptr);

    // A fault in any thread (the CC worker included) names its frames in the
    // log — without a debugger on this machine this is the backtrace.
    struct sigaction fa {};
    fa.sa_handler = [](int) {
        void* fr[32];
        const int n = backtrace(fr, 32);
        backtrace_symbols_fd(fr, n, 2);
        _exit(99);
    };
    sigemptyset(&fa.sa_mask);
    sigaction(SIGSEGV, &fa, nullptr);
    sigaction(SIGBUS, &fa, nullptr);
    sigaction(SIGILL, &fa, nullptr);
    sigaction(SIGABRT, &fa, nullptr);

    // Xlib's default error handler prints and EXITS the process. Errors are
    // expected here (windows die under us; NameWindowPixmap rejects
    // unredirected windows every walk), so log and continue — with a
    // backtrace for the UNEXPECTED classes, because a marshalling bug would
    // otherwise be invisible. BadWindow/BadPixmap/BadDrawable/BadMatch are
    // the day-to-day race class: quiet.
    XSetErrorHandler([](Display* d, XErrorEvent* e) -> int {
        (void)d;
        const int code = e->error_code;
        if (code == 3 || code == 4 || code == 8 || code == 9) // BWindow/BPixmap/BMatch/BDrawable
            return 0;
        void* fr[24];
        const int n = backtrace(fr, 24);
        backtrace_symbols_fd(fr, n, 2);
        char buf[256];
        snprintf(buf, sizeof buf, "[xerr] code %d, request %d, resource %#lx\n", code,
                 e->request_code, (unsigned long)e->resourceid);
        write(2, buf, strlen(buf));
        return 0;
    });

    Material mat;
    // Every launchable entry, for the Launchpad; the dock itself shows the
    // Launchpad tile plus the first few apps.
    auto allApps = LoadDesktopApps(128);
    if (allApps.empty())
    {
        fprintf(stderr, "no desktop entries found\n");
        return 1;
    }
    // The dock's apps: the pinned ones (the settings panel manages the list,
    // persisted in the pins file), falling back to the first slice when
    // nothing was ever pinned.
    std::vector<std::string> pins = LoadPins();
    constexpr int kMaxApps = 16;
    auto FindApp = [&allApps](const std::string& id) -> const AppIcon* {
        for (const AppIcon& a : allApps)
            if (a.desktopId == id)
                return &a;
        return nullptr;
    };
    std::vector<AppIcon> apps;
    apps.reserve(size_t(kMaxApps));
    apps.push_back(MakeLaunchpadTile());
    for (const std::string& id : pins)
        if (const AppIcon* a = FindApp(id))
            apps.push_back(*a);
    if (pins.empty())
        for (size_t i = 0; i < allApps.size() && int(apps.size()) < kMaxApps; ++i)
            if (!Junky(allApps[i].name) && !Junky(allApps[i].exec))
                apps.push_back(allApps[i]);

    const float scale = 1.f; // DIP -> px, 96 dpi assumed for now
    DockLayout layout = ComputeLayout(mat, apps, scale);

    // The window includes shadow room, the space magnified icons rise into,
    // and the hover label above them: the label is drawn in this same window
    // (one GL context, one backdrop texture), so it needs its own headroom or
    // its top would be clipped.
    const int barH = int(mat.height * scale);
    const int labelRoom = int(label::kGap + label::kTailH + label::kMinH + 6.f * scale);
    // A window preview is the tallest thing the dock shows: a card is about
    // 200 px (Atrium's kImageH + kTitleH + padding), the panel up to 3 cards
    // wide... but the height is one card's. Reserve it plus the gap above the
    // capsule.
    const int previewRoom = int(preview::kGapAboveDock + preview::kPad * 2 + preview::kCardPad * 2 +
                                preview::kTitleH + preview::kImageH + 8.f * scale);
    // A context menu (the app menu: a header, a few groups, the close pair)
    // is about as tall as a preview card panel; reserve its room so the
    // common menu opens whole instead of scrolled.
    const int menuRoom = int(menu::kGap + menu::kPad * 2 + menu::kHeaderH + menu::kSepH * 3 +
                             menu::kRowH * 7);
    const int headroom = int(mat.iconSize * scale * (mat.magnify - 1.f) + 40 * scale) +
                         std::max({labelRoom, previewRoom, menuRoom});
    // Magnification pushes the outermost icons outwards by (mag-1)*range*0.5 on
    // each side; the glass has to be that much wider or the edge icons get
    // clipped (Atrium's StretchForMagnify). This is the width the CAPSULE
    // needs — the window itself widens to the whole monitor inside Create(),
    // so the preview panel can expand toward the screen width. Both follow a
    // pin change too (the app count changes the bar's width).
    int capBandW = std::max(int(layout.barW + (mat.magnify - 1.f) * layout.pitch * 2.3f +
                                layout.inset * 2),
                            1);
    const int winH = barH + headroom;

    OverlayWindow win;
    std::string error;
    if (!win.Create(capBandW, barH, int(mat.margin), headroom, &error))
    {
        fprintf(stderr, "overlay: %s\n", error.c_str());
        return 1;
    }
    int winW = win.info.winW; // the monitor's width (follows a monitor change)
    // The capsule band, centred: the only part of the wide window that is the
    // dock. Everything beside it is empty and stays click-through.
    int capBandX = (winW - capBandW) / 2;
    // Only the capsule takes pointer input; the headroom above it — where the
    // magnified icons and the hover label rise — is click-through, as Atrium's
    // separate input surface is.
    win.SetInputRect(capBandX, winH - barH, capBandW, barH);

    // The Launchpad sheet window (shared by the Launchpad, the control centre
    // and the settings panel): created up front, because the dock's capture
    // helper takes its id and goes heartbeat-only while a sheet surface covers
    // the dock. A failure here only costs the feature; the dock keeps running.
    SheetWindow sheet;
    GlRenderer glSheet;
    LaunchpadModel launchpad;
    ControlCenterModel cc;
    SettingsModel settings; // the pinned-apps manager (the settings panel)
    bool sheetOk = false;
    if (sheet.Create(win.info.monX, win.info.monY, win.info.monW, win.info.monH, &error))
    {
        glSheet.SetBackdropName("/atrium-shell-backdrop-sheet");
        if (glSheet.Init(sheet, win.info.monW, win.info.monH))
        {
            glSheet.UploadIcons(allApps);
            launchpad.SetApps(allApps);
            settings.SetApps(&allApps);
            settings.SetPins(pins);
            sheetOk = true;
        }
        else
            fprintf(stderr, "launchpad gl: %s\n", glSheet.error().c_str());
    }
    else
        fprintf(stderr, "launchpad window: %s\n", error.c_str());
    bool sheetHelperUp = false;

    GlRenderer gl;
    if (!gl.Init(win, winW, winH))
    {
        fprintf(stderr, "gl: %s\n", gl.error().c_str());
        return 1;
    }
    gl.UploadIcons(apps);

    // The dock's backdrop helper — the LEGACY shared-memory path only. The
    // zero-copy window-texture path needs no helper at all, and which mode
    // applies is decided by the renderer's first backdrop update, so the
    // spawn is lazy: once per loop until it fires (or texture mode took
    // over, in which case it never does). It captures this window's region
    // plus the backdrop margin: the glass displaces its samples by up to
    // Refract px, so it needs real pixels beyond the window edge (Atrium's
    // GlassRenderer::kPad = 64). The region is clamped to the virtual
    // screen; the helper records what it actually captured and the renderer
    // maps through that.
    bool dockHelperUp = false;
    auto SpawnDockHelper = [&]()
    {
        // The mode is decided on the renderer's first backdrop update; until
        // then spawn nothing (an early helper would start reading pixels the
        // texture path never needs).
        if (dockHelperUp || !gl.ModeDecided() || gl.UsingTextures())
            return;
        const int capX = std::max(0, win.info.winX - kBackdropPad);
        const int capY = std::max(0, win.info.winY - kBackdropPad);
        const int capR = std::min(win.info.winX + win.info.winW + kBackdropPad, win.info.screenW);
        const int capB = std::min(win.info.winY + win.info.winH + kBackdropPad, win.info.screenH);
        char cmd[640];
        // 30 fps: the glass refracts live content — a window sliding behind
        // the dock must not turn into a 10 fps slideshow inside the glass.
        // The default segment and lock names are passed explicitly so the
        // sheet window's id lands in argv[9] (sheetWatch), not argv[7]
        // (shmName — a stray id there names a throwaway segment).
        snprintf(cmd, sizeof(cmd),
                 "%s/atrium-shell-capture %d %d %d %d 30 %lu /atrium-shell-backdrop"
                 " /atrium-shell-capture.lock %lu &",
                 kHelperDir, capX, capY, capR - capX, capB - capY, (unsigned long)win.window,
                 (unsigned long)sheet.window);
        (void)system(cmd);
        dockHelperUp = true;
        printf("[dock] legacy shm helper spawned\n");
    };

    // The stage strip: its own narrow window at the screen's left edge (not
    // the sheet — the desktop stays interactive while it is up), with the
    // cards' own pictures, so it needs no backdrop helper.
    SheetWindow stageWin;
    GlRenderer glStage;
    StageModel stageModel;
    bool stageOk = false;
    {
        const int stripW = int(stage::kStripW);
        if (stageWin.Create(win.info.monX, win.info.monY, stripW, win.info.monH, &error))
        {
            if (glStage.Init(stageWin, stripW, win.info.monH))
            {
                glStage.UploadIcons(allApps);
                stageModel.SetApps(&allApps);
                stageOk = true;
            }
            else
                fprintf(stderr, "stage gl: %s\n", glStage.error().c_str());
        }
        else
            fprintf(stderr, "stage window: %s\n", error.c_str());
    }
    bool stageUp = false;    // the strip's window is mapped
    unsigned long stageCardPress = 0; // the window a press landed on — held as
                              // the window id, not the card index: the list
                              // can reorder between press and release
    int stageRectN = -1;    // the input shape applied now, -1 nothing yet
    SheetWindow::InputRect stageRects[stage::kMaxEntries];

    // The top bar (path A): the 44 px menu-bar strip the deepin taskbar
    // vacated when it went "keep hidden". Its strut keeps the workarea's top
    // edge at 44 px — exactly where the deepin bar kept it — so maximised
    // windows never move: the migration is invisible to the desktop. It
    // follows the dock's monitor through Reanchor, and a failure here only
    // costs the feature.
    TopBarModel topbarModel;
    TopBarWindow topbar;
    bool topbarOk = false;
    {
        std::string tbErr;
        if (topbar.Create(win.info.monX, win.info.monY, win.info.monW, 44, &tbErr))
        {
            topbarOk = true;
            topbarModel.SetBarSize(win.info.monW, 44);
            topbarModel.TickClock();
        }
        else
            fprintf(stderr, "topbar: %s\n", tbErr.c_str());
    }
    bool topbarUp = false;       // the window is mapped now
    bool fullscreenAny = false;  // the 500 ms fullscreen poll's answer
    int topbarHoverPrev = -1;
    bool topbarDirty = true;

    printf("[dock] %d apps, bar %dx%d, capsule band %dpx, window %dx%d at (%d,%d), monitor %dx%d\n",
           int(apps.size()), int(layout.barW), barH, capBandW, winW, winH, win.info.winX,
           win.info.winY, win.info.monW, win.info.monH);

    HoverWave wave;
    auto start = std::chrono::steady_clock::now();
    double lastMs = 0;
    float pointerX = -1;
    bool running = true;
    std::vector<Click> clicks;
    LabelState label;
    uint32_t labelGen = 0;
    int hoveredNow = -1;
    double hoverMs = 0.0;
    PreviewModel preview;
    std::vector<ClientWindow> clientWindows; // refreshed on a slow timer
    double windowsAgeMs = 1e9;
    double rrAgeMs = 0;       // since the last monitor-geometry poll
    int previewApp = -1;      // the app whose windows the preview shows
    bool previewPointerIn = false;
    int previewHover = -1;
    MenuModel menu;           // the open context menu, if any
    int menuApp = -1;         // the app the menu belongs to (-1: the bar menu)
    int menuPid = 0;          // the process a confirmed force close kills
    int menuPressRow = -1;    // the row a press landed on, awaiting release
    OverlayWindow::InputRect inputRects[3]; // the input shape applied now
    int inputN = -1;          // how many of them; -1 = nothing sent yet
    std::vector<SheetWindow::Event> sheetEvents;

    // Render-on-demand bookkeeping. The dock and the sheet redraw only when
    // something visible changed; these remember what was last seen so a
    // change is caught (the sheet pumps record no motion events, so hover
    // and the animation amounts are compared against the previous frame).
    bool dockLivePrev = false;
    bool dockDirty = true;    // a rebuild (pins, re-anchor) needs one dock frame
    bool sheetNeedsLatch = false; // sticky per-frame sheet redraw request
    double lastDockSwapMs = -1e9, lastSheetSwapMs = -1e9;
    int lpHoverPrev = -1;
    double lpAmountPrev = -1, ccAmountPrev = -1, stAmountPrev = -1;
    std::string ccHoverPrev, settingsHoverPrev;
    unsigned long dockSwaps = 0, sheetSwaps = 0;
    unsigned long dbgBusy = 0, dbgTrans = 0, dbgFloor = 0;
    double dbgAgeMs = 0, lastFloorMs = -1e9;
    const bool dbgRender = getenv("ATRIUM_RENDER_DEBUG") != nullptr;

    // The sheet's backdrop helper. It captures what the glass refracts — the
    // panel's own rect plus the sampling pad, not the whole monitor: a
    // full-monitor capture costs hundreds of ms of server readback per frame
    // and the refraction behind a moving window would crawl (the dock made
    // that mistake once too; its own region stays small for the same reason).
    auto SpawnSheetHelper = [&](float px, float py, float pw, float ph)
    {
        if (glSheet.UsingTextures())
            return; // zero-copy window textures: no helper
        char cmd[640];
        const int x0 = std::max(win.info.monX, win.info.monX + int(px) - kBackdropPad);
        const int y0 = std::max(win.info.monY, win.info.monY + int(py) - kBackdropPad);
        const int x1 = std::min(win.info.monX + win.info.monW,
                                win.info.monX + int(px + pw) + kBackdropPad);
        const int y1 = std::min(win.info.monY + win.info.monH,
                                win.info.monY + int(py + ph) + kBackdropPad);
        // 15 fps, not the dock's 30: both helpers share the X server's
        // serialized readback, and two 30 fps demands starve the dock's bigger
        // reads (its 2624x496 region vs this ~1088x788 one). The sheet's glass
        // is heavily blurred — a soft 15 fps smear behind it reads as smooth.
        // The helper from the previous open left its segment behind; drop it
        // BEFORE the renderer can attach, or the first ~1.5 s of the sheet
        // samples that frozen corpse (stale-inode detect) instead of the live
        // desktop — a visible dark flash at every open.
        shm_unlink("/atrium-shell-backdrop-sheet");
        snprintf(cmd, sizeof(cmd),
                 "%s/atrium-shell-capture %d %d %d %d 15 %lu /atrium-shell-backdrop-sheet"
                 " /atrium-shell-capture-sheet.lock &",
                 kHelperDir, x0, y0, x1 - x0, y1 - y0, (unsigned long)sheet.window);
        (void)system(cmd);
        sheetHelperUp = true;
    };

    // Dock tile 0 is the Launchpad: it opens over everything, with its own
    // backdrop helper serving the sheet's glass while it is up. The control
    // centre shares that window and helper, so the two are mutually exclusive.
    auto ToggleLaunchpad = [&]()
    {
        if (!sheetOk)
            return;
        if (!launchpad.Visible())
        {
            if (cc.Visible() && !cc.Closing())
                cc.Close();
            menu.Close();
            if (preview.Visible())
            {
                preview.Clear();
                previewApp = -1;
            }
            launchpad.Open(float(win.info.monW), float(win.info.monH));
            sheet.Show();
            if (!sheetHelperUp)
                SpawnSheetHelper(launchpad.SheetX(), launchpad.SheetY(), launchpad.SheetW(),
                                 launchpad.SheetH());
            printf("[launchpad] open, %zu apps, %d pages\n", launchpad.Shown().size(),
                   launchpad.Pages());
        }
        else if (!launchpad.Closing())
        {
            launchpad.Close();
        }
    };

    // The control centre: a panel above the dock's right end, on the same
    // sheet window as the Launchpad (one backdrop helper between them).
    bool ccDragging = false;
    std::string ccPressId;     // the hit a press landed on, awaiting release
    std::string settingsPress; // the same for the settings panel
    // A pin change (settings panel or a menu pick) rebuilds the dock's app
    // list in place: layout, capsule band, icon textures, transient state.
    auto RebuildDockApps = [&]()
    {
        apps.clear();
        apps.reserve(size_t(kMaxApps));
        apps.push_back(MakeLaunchpadTile());
        for (const std::string& id : pins)
            if (const AppIcon* a = FindApp(id))
                apps.push_back(*a);
        if (pins.empty())
            for (size_t i = 0; i < allApps.size() && int(apps.size()) < kMaxApps; ++i)
                if (!Junky(allApps[i].name) && !Junky(allApps[i].exec))
                    apps.push_back(allApps[i]);
        layout = ComputeLayout(mat, apps, scale);
        capBandW = std::max(int(layout.barW + (mat.magnify - 1.f) * layout.pitch * 2.3f +
                                layout.inset * 2),
                            1);
        capBandX = (winW - capBandW) / 2;
        win.MakeCurrent();
        gl.UploadIcons(apps);
        inputN = -1; // the input shape follows the new band next frame
        dockDirty = true;
        preview.Clear();
        previewApp = -1;
        hoveredNow = -1;
        hoverMs = 0.0;
        label = LabelState{};
        ++labelGen;
        menu.Close();
        printf("[dock] rebuilt: %zu apps\n", apps.size());
    };
    auto AppPinned = [&pins](const std::string& id)
    {
        for (const std::string& p : pins)
            if (p == id)
                return true;
        return false;
    };
    auto ApplyPins = [&]() // the pins changed: persist, sync the panel, rebuild
    {
        SavePins(pins);
        settings.SetPins(pins);
        RebuildDockApps();
    };
    auto ToggleCC = [&]()
    {
        if (!sheetOk)
            return;
        if (!cc.Visible())
        {
            if (launchpad.Visible() && !launchpad.Closing())
                launchpad.Close();
            menu.Close();
            if (preview.Visible())
            {
                preview.Clear();
                previewApp = -1;
            }
            // The panel's bottom sits 8 px above the capsule's top.
            const float dockTopY =
                float(win.info.winY + win.info.winH - barH - win.info.monY);
            cc.Open(float(win.info.monW), float(win.info.monH), dockTopY);
            sheet.Show();
            if (!sheetHelperUp)
                SpawnSheetHelper(cc.left(), cc.bottom() - cc.shownH(), float(cc::kW), cc.shownH());
            printf("[cc] open\n");
        }
        else if (!cc.Closing())
        {
            cc.Close();
        }
    };

    // The settings panel: the pinned-apps manager on the same sheet, centred.
    auto ToggleSettings = [&]()
    {
        if (!sheetOk)
            return;
        if (!settings.Visible())
        {
            if (launchpad.Visible() && !launchpad.Closing())
                launchpad.Close();
            if (cc.Visible() && !cc.Closing())
                cc.Close();
            menu.Close();
            if (preview.Visible())
            {
                preview.Clear();
                previewApp = -1;
            }
            settings.Open(win.info.monW, win.info.monH);
            sheet.Show();
            if (!sheetHelperUp)
                SpawnSheetHelper(settings.left(), settings.top(), float(st::kW), settings.height());
            printf("[settings] open\n");
        }
        else if (!settings.Closing())
        {
            settings.Close();
        }
    };

    // A monitor change (a screen plugged, unplugged or re-arranged): the dock
    // re-anchors to the newly chosen monitor. Everything that baked geometry
    // at startup follows — the sheet and stage windows, the renderers' sizes,
    // the capsule band, the backdrop helper's capture region. Transient
    // surfaces close first: their layouts belong to the old monitor.
    auto Reanchor = [&]()
    {
        if (!win.Reprobe())
            return;
        menu.Close();
        preview.Clear();
        previewApp = -1;
        hoveredNow = -1;
        hoverMs = 0.0;
        label = LabelState{};
        ++labelGen;
        if (launchpad.Visible() && !launchpad.Closing())
            launchpad.Close();
        if (cc.Visible() && !cc.Closing())
            cc.Close();
        if (settings.Visible() && !settings.Closing())
            settings.Close();

        winW = win.info.winW;
        capBandX = (winW - capBandW) / 2;
        inputN = -1; // the input shape follows the new band next frame
        dockDirty = true;
        gl.SetSize(winW, winH);
        if (sheetOk)
        {
            sheet.MoveResize(win.info.monX, win.info.monY, win.info.monW, win.info.monH);
            glSheet.SetSize(win.info.monW, win.info.monH);
        }
        if (stageOk)
        {
            const int stripW = int(stage::kStripW);
            stageWin.MoveResize(win.info.monX, win.info.monY, stripW, win.info.monH);
            glStage.SetSize(stripW, win.info.monH);
            if (stageUp)
            {
                stageModel.Open(win.info.monH); // the cards re-lay to the new height
                stageRectN = -1;
            }
        }
        if (topbarOk)
        {
            // The bar and its strut follow the dock's monitor.
            topbar.MoveResize(win.info.monX, win.info.monY, win.info.monW, 44);
            topbarModel.SetBarSize(win.info.monW, 44);
            topbarDirty = true;
        }
        // The dock's backdrop helper captured the OLD region: the new monitor
        // needs a new one. Only the legacy path has a helper; the texture
        // path follows the region change by itself. Kill the helper whose
        // command line ends with this window's id — the sheet helper's line
        // continues past its id, so it survives (the bracket also keeps this
        // pkill from matching itself).
        if (!gl.UsingTextures())
        {
            char kill[128];
            snprintf(kill, sizeof(kill), "pkill -f 'atrium-shell-capture .* %lu$'",
                     (unsigned long)win.window);
            (void)system(kill);
            const int capX = std::max(0, win.info.winX - kBackdropPad);
            const int capY = std::max(0, win.info.winY - kBackdropPad);
            const int capR =
                std::min(win.info.winX + win.info.winW + kBackdropPad, win.info.screenW);
            const int capB =
                std::min(win.info.winY + win.info.winH + kBackdropPad, win.info.screenH);
            char cmd[640];
            snprintf(cmd, sizeof(cmd),
                     "%s/atrium-shell-capture %d %d %d %d 30 %lu /atrium-shell-backdrop"
                     " /atrium-shell-capture.lock %lu &",
                     kHelperDir, capX, capY, capR - capX, capB - capY, (unsigned long)win.window,
                     (unsigned long)sheet.window);
            (void)system(cmd);
        }
        printf("[dock] re-anchored: window %dx%d at (%d,%d), monitor %dx%d at (%d,%d)\n", winW,
               winH, win.info.winX, win.info.winY, win.info.monW, win.info.monH, win.info.monX,
               win.info.monY);
    };

    while (running)
    {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - start).count();
        const double dt = ms - lastMs;
        lastMs = ms;

        // Legacy-path helper spawn: no-op once the texture mode is decided.
        SpawnDockHelper();

        clicks.clear();
        running = win.Pump(&clicks);

        // Monitor changes: polled on a slow timer (one round-trip per half
        // second, the same cost as the pointer read below). A change
        // re-anchors the dock, the sheet and the stage onto the new monitor.
        rrAgeMs += dt;
        if (rrAgeMs >= 500.0)
        {
            rrAgeMs = 0;
            Reanchor();
            // The top bar's fullscreen retreat rides the same slow poll: one
            // walk of the managed-window list per half second.
            if (topbarOk)
                fullscreenAny = TopBarWindow::AnyFullscreen((Display*)topbar.display);
        }

        // Pointer in window coordinates.
        Display* d = (Display*)win.display;
        Window rootRet = 0, childRet = 0;
        int rootX = 0, rootY = 0, winX = 0, winY = 0;
        unsigned int mask = 0;
        if (XQueryPointer(d, win.window, &rootRet, &childRet, &rootX, &rootY, &winX, &winY, &mask))
        {
            // Only the capsule band is the dock — the window now spans the
            // whole monitor, and the pointer over the empty sides or the
            // headroom above must not trigger the wave.
            const bool inside =
                winX >= capBandX && winX < capBandX + capBandW && winY >= winH - barH;
            pointerX = inside ? float(winX) : -1.f;
        }
        else
        {
            pointerX = -1.f;
        }
        // The Launchpad, the control centre or the settings panel owns the
        // pointer while any is up: the dock below shows no wave, label or
        // preview churn.
        if (launchpad.Visible() || cc.Visible() || settings.Visible())
            pointerX = -1.f;

        const float range = layout.pitch * 2.3f;
        wave.Update(pointerX, float(dt), mat.magnify, range);

        // Which icon is under the pointer? The hit rect is the magnified one
        // the wave maps it to, not the resting layout: the pointer sits on what
        // it sees.
        int hovered = -1;
        if (pointerX >= 0.f)
        {
            for (size_t i = 0; i < apps.size(); ++i)
            {
                const IconRect r = IconRectAt(mat, layout, wave, int(i), winW, winH);
                if (pointerX >= r.x && pointerX <= r.x + r.size)
                {
                    hovered = int(i);
                    break;
                }
            }
        }

        // While a menu is open it owns the dock (Atrium's menus are modal):
        // no label, no preview swap underneath it. The wave keeps following
        // the pointer so the icon under the menu stays put.
        if (menu.Visible())
            hovered = -1;

        // The label appears after Atrium's kTooltipDelayMs on the same icon and
        // disappears at once when the pointer leaves or moves to another app.
        if (hovered != hoveredNow)
        {
            hoveredNow = hovered;
            hoverMs = 0.0;
            label.visible = false;
            label.appIndex = -1;
        }
        else if (hovered >= 0)
        {
            hoverMs += dt;
        }

        if (hovered >= 0 && !label.visible && hoverMs >= label::kDelayMs)
        {
            // Rasterise the name once; the label is static while it is up.
            TextImage ink = RenderText(apps[size_t(hovered)].name, label::kFont, "Sans");
            if (ink.width > 0)
            {
                const float w = std::min(label::kMaxW, float(ink.width) + label::kPadX * 2.f);
                const float h = std::max(label::kMinH, float(ink.height) + label::kPadY * 2.f);
                label = PlaceLabel(mat, layout, wave, hovered, winW, winH, w, h);
                label.visible = true;
                label.appIndex = hovered;
                label.text = apps[size_t(hovered)].name;
                label.ink = std::move(ink);
                label.inkGen = ++labelGen;
            }
        }
        else if (label.visible && hovered >= 0)
        {
            // The icon moves with the wave while the pointer stays on it; the
            // label follows so its tail keeps pointing at the icon.
            LabelState moved = PlaceLabel(mat, layout, wave, hovered, winW, winH, label.w, label.h);
            label.x = moved.x;
            label.y = moved.y;
            label.tipX = moved.tipX;
        }

        // Window previews: the app's open windows show above the dock after
        // Atrium's hover delay, and the preview stays while the pointer moves
        // from the icon onto it (kLeaveMs of grace).
        windowsAgeMs += dt;
        if (preview.Visible() || (hovered >= 0 && hoverMs >= label::kDelayMs))
        {
            if (windowsAgeMs >= 500.0)
            {
                windowsAgeMs = 0;
                clientWindows = ListClientWindows(d);
                // A window opened or closed while the preview is up must show
                // up (or drop out) without the pointer moving: compare the set
                // and rebuild only when it changed, so the pictures and titles
                // of the cards that stayed are kept.
                if (preview.Visible() && previewApp >= 0 && previewApp < int(apps.size()))
                {
                    const std::vector<ClientWindow> wins =
                        WindowsForApp(clientWindows, apps[size_t(previewApp)].startupClass,
                                      apps[size_t(previewApp)].exec,
                                      apps[size_t(previewApp)].desktopId);
                    bool same = wins.size() == preview.cards().size();
                    for (size_t k = 0; same && k < wins.size(); ++k)
                        same = wins[k].id == preview.cards()[k].window;
                    if (!same)
                    {
                        if (!wins.empty() && preview.SetWindows(wins, d))
                        {
                            const IconRect r =
                                IconRectAt(mat, layout, wave, previewApp, winW, winH);
                            preview.Layout(r.x + r.size * 0.5f, float(winH - barH),
                                           win.info.monW);
                        }
                        else
                        {
                            preview.Clear();
                            previewApp = -1;
                        }
                    }
                }
            }
        }

        if (hovered >= 0 && hovered != previewApp && hoverMs >= label::kDelayMs)
        {
            // Settled on an icon: its windows, if it has any. An app with
            // windows gets a preview instead of a label (Atrium's
            // ShowPreviewFor returns before the tooltip).
            std::vector<ClientWindow> wins;
            if (hovered < int(apps.size()))
                wins = WindowsForApp(clientWindows, apps[size_t(hovered)].startupClass,
                                     apps[size_t(hovered)].exec, apps[size_t(hovered)].desktopId);
            if (!wins.empty() && preview.SetWindows(wins, d))
            {
                const IconRect r = IconRectAt(mat, layout, wave, hovered, winW, winH);
                preview.Layout(r.x + r.size * 0.5f, float(winH - barH), win.info.monW);
                preview.SetVisible(true);
                preview.MarkVisible();
                previewApp = hovered;
                label.visible = false; // the preview stands in for the label
            }
            else if (previewApp >= 0)
            {
                preview.Clear();
                previewApp = -1;
            }
        }
        else if (preview.Visible() && hovered >= 0 && hovered != previewApp)
        {
            // Moved to another icon: that app's preview follows immediately
            // (Atrium's kPreviewSwapMs).
            std::vector<ClientWindow> wins;
            if (hovered < int(apps.size()))
                wins = WindowsForApp(clientWindows, apps[size_t(hovered)].startupClass,
                                     apps[size_t(hovered)].exec, apps[size_t(hovered)].desktopId);
            if (!wins.empty() && preview.SetWindows(wins, d))
            {
                const IconRect r = IconRectAt(mat, layout, wave, hovered, winW, winH);
                preview.Layout(r.x + r.size * 0.5f, float(winH - barH), win.info.monW);
                previewApp = hovered;
                label.visible = false;
            }
            else
            {
                preview.Clear();
                previewApp = -1;
            }
        }

        // Clicks are handled before the preview's leave timer: a click that
        // arrives in the same frame the pointer drifted off must still reach
        // the card the user was aiming at (the timer has 320 ms of grace).
        // A click launches the app whose icon is under it. The wave is settled
        // by now (Update ran this frame), so the hit rect matches the frame the
        // user clicked on.
        for (const Click& c : clicks)
        {
            // Wheel steps scroll the open menu (4 up, 5 down).
            if (c.press && (c.button == 4 || c.button == 5))
            {
                if (menu.Visible())
                    menu.Wheel(c.button == 4 ? 1.f : -1.f);
                continue;
            }

            // Right press: open the context menu — the app's on an icon (its
            // name, 打开, the desktop file's actions, the close group), the
            // dock's own on the empty capsule.
            if (c.press && c.button == 3)
            {
                int iconAt = -1;
                for (size_t i = 0; i < apps.size(); ++i)
                {
                    const IconRect r = IconRectAt(mat, layout, wave, int(i), winW, winH);
                    if (r.Contains(float(c.x), float(c.y)))
                    {
                        iconAt = int(i);
                        break;
                    }
                }
                std::vector<MenuEntry> entries;
                if (iconAt >= 0 && !apps[size_t(iconAt)].exec.empty())
                {
                    const std::vector<ClientWindow> wins = WindowsForApp(
                        ListClientWindows(d), apps[size_t(iconAt)].startupClass,
                        apps[size_t(iconAt)].exec, apps[size_t(iconAt)].desktopId);
                    bool hasPid = false;
                    for (const ClientWindow& w : wins)
                        hasPid = hasPid || w.pid > 0;
                    entries = BuildAppMenu(apps[size_t(iconAt)], wins.size(), hasPid,
                                           AppPinned(apps[size_t(iconAt)].desktopId));
                    menuPid = !wins.empty() && wins.front().pid > 0 ? wins.front().pid : 0;
                    menuApp = iconAt;
                    // Atrium closes the preview when its jump list opens.
                    if (preview.Visible())
                    {
                        preview.Clear();
                        previewApp = -1;
                    }
                }
                else
                {
                    entries = BuildBarMenu();
                    menuPid = 0;
                    menuApp = -1;
                }
                menu.Open(std::move(entries), float(c.x), float(winH - barH), winW);
                menuPressRow = -1;
                printf("[menu] open app=%d rows=%zu at %.0f,%.0f size %.0fx%.0f\n", iconAt,
                       menu.entries().size(), menu.left(), menu.top(), menu.width(),
                       menu.height());
                continue;
            }

            // The open menu has the pointer: a pick is a press and a release
            // on the same row (Atrium's GlassMenu); a press outside it closes
            // the menu and swallows the click — the menu is modal for the dock.
            if (menu.Visible())
            {
                if (c.button != 1)
                    continue;
                const int row = menu.RowAt(float(c.x), float(c.y));
                if (c.press)
                {
                    menuPressRow = row;
                    menu.SetHover(row);
                    menu.SetPressed(row);
                    if (row < 0)
                        menu.Close();
                }
                else
                {
                    menu.SetPressed(-1);
                    if (row >= 0 && row == menuPressRow)
                    {
                        const int id = menu.entries()[size_t(row)].id;
                        if (id == 101 && menuApp >= 0)
                        {
                            // Atrium's force close asks first: the menu is
                            // replaced in place with the confirm pair.
                            menu.Open(BuildForceCloseMenu(apps[size_t(menuApp)].name),
                                      menu.left() + menu.width() * 0.5f, float(winH - barH),
                                      winW);
                        }
                        else
                        {
                            menu.Close();
                            std::string err;
                            if (id == 1) // 打开
                            {
                                const std::vector<ClientWindow> wins = WindowsForApp(
                                    ListClientWindows(d), apps[size_t(menuApp)].startupClass,
                                    apps[size_t(menuApp)].exec,
                                    apps[size_t(menuApp)].desktopId);
                                if (wins.empty())
                                {
                                    if (!LaunchExec(apps[size_t(menuApp)].exec, std::string(), &err))
                                        fprintf(stderr, "[dock] launch %s: %s\n",
                                                apps[size_t(menuApp)].name.c_str(), err.c_str());
                                }
                                else
                                {
                                    ActivateWindow(d, wins.front().id);
                                }
                            }
                            else if (id >= 10 && id < 10 + 16) // a desktop action
                            {
                                const size_t a = size_t(id - 10);
                                if (menuApp >= 0 && a < apps[size_t(menuApp)].actions.size() &&
                                    !LaunchExec(apps[size_t(menuApp)].actions[a].exec,
                                                std::string(), &err))
                                    fprintf(stderr, "[dock] action: %s\n", err.c_str());
                            }
                            else if (id == 100) // 关闭窗口 / 关闭所有窗口
                            {
                                if (menuApp >= 0)
                                    for (const ClientWindow& w : WindowsForApp(
                                             ListClientWindows(d),
                                             apps[size_t(menuApp)].startupClass,
                                             apps[size_t(menuApp)].exec,
                                             apps[size_t(menuApp)].desktopId))
                                        CloseWindow(d, w.id);
                            }
                            else if (id == 110 || id == 111) // 在 Dock 中保留 / 从 Dock 中移除
                            {
                                if (menuApp >= 0 && menuApp < int(apps.size()))
                                {
                                    const std::string& app = apps[size_t(menuApp)].desktopId;
                                    if (id == 110)
                                    {
                                        pins.push_back(app);
                                        printf("[dock] pinned %s\n", app.c_str());
                                    }
                                    else
                                        for (size_t k = 0; k < pins.size(); ++k)
                                            if (pins[k] == app)
                                            {
                                                pins.erase(pins.begin() + long(k));
                                                printf("[dock] unpinned %s\n", app.c_str());
                                                break;
                                            }
                                    ApplyPins();
                                }
                            }
                            else if (id == 102) // 强制退出, confirmed
                            {
                                if (menuPid > 0)
                                {
                                    kill(menuPid, SIGKILL);
                                    printf("[dock] force closed pid %d\n", menuPid);
                                }
                            }
                            else if (id == 200) // 显示桌面
                            {
                                for (const ClientWindow& w : ListClientWindows(d))
                                    if (!w.minimized)
                                        MinimizeWindow(d, w.id);
                            }
                            else if (id == 201) // 任务管理器
                            {
                                if (!LaunchExec("deepin-taskmanager", std::string(), &err))
                                {
                                    err.clear();
                                    if (!LaunchExec("deepin-system-monitor", std::string(), &err))
                                        fprintf(stderr, "[dock] task manager: %s\n", err.c_str());
                                }
                            }
                            else if (id == 203) // 控制中心
                            {
                                ToggleCC();
                            }
                            else if (id == 204) // 设置…
                            {
                                ToggleSettings();
                            }
                            else if (id == 202) // 退出 Atrium Shell
                            {
                                running = false;
                            }
                            // id 103 (取消) and anything else: just close.
                            clientWindows = ListClientWindows(d);
                            windowsAgeMs = 0;
                        }
                    }
                    menuPressRow = -1;
                }
                continue;
            }

            // Everything below acts on left presses only; releases are
            // recorded for the menu.
            if (!c.press || c.button != 1)
                continue;

            // A card of the open preview takes the click first: raise that
            // window, or close it when the close button was hit (Atrium's
            // OnButtonUp). The panel hangs above the icons, so the icon test
            // below would never see these clicks.
            if (preview.Visible())
            {
                const int card = preview.CardAt(float(c.x), float(c.y));
                if (card >= 0)
                {
                    const PreviewCard* pc = preview.Card(card);
                    if (pc)
                    {
                        if (preview.InClose(card, float(c.x), float(c.y)))
                            CloseWindow(d, pc->window);
                        else
                            ActivateWindow(d, pc->window);
                    }
                    continue;
                }
            }

            for (size_t i = 0; i < apps.size(); ++i)
            {
                const IconRect r = IconRectAt(mat, layout, wave, int(i), winW, winH);
                if (!r.Contains(float(c.x), float(c.y)))
                    continue;

                // Tile 0 is the Launchpad: it opens it instead of an app.
                if (i == 0 && apps[0].exec.empty())
                {
                    ToggleLaunchpad();
                    break;
                }

                // Clicking a running app's icon, Atrium's rule
                // (TaskModel::Impl::Activate) — the Windows taskbar's:
                //   no windows      -> start the app;
                //   one window      -> minimize it when it is already in front,
                //                      otherwise bring it to the front;
                //   several windows -> cycle: bring up the next one in turn.
                const std::vector<ClientWindow> wins =
                    WindowsForApp(ListClientWindows(d), apps[i].startupClass, apps[i].exec,
                                  apps[i].desktopId);
                if (wins.empty())
                {
                    std::string err;
                    if (!LaunchExec(apps[i].exec, std::string(), &err))
                        fprintf(stderr, "[dock] launch %s: %s\n", apps[i].name.c_str(),
                                err.c_str());
                    else
                        printf("[dock] launched %s\n", apps[i].name.c_str());
                }
                else if (wins.size() == 1)
                {
                    if (wins[0].id == ActiveWindow(d) && !wins[0].minimized)
                    {
                        MinimizeWindow(d, wins[0].id);
                        printf("[dock] minimized %s\n", apps[i].name.c_str());
                    }
                    else
                    {
                        ActivateWindow(d, wins[0].id);
                        printf("[dock] raised %s\n", apps[i].name.c_str());
                    }
                }
                else
                {
                    // The list is topmost first, i.e. most recently raised
                    // first, so its last entry is the least recently used one:
                    // raising that cycles the app's windows in turn. When the
                    // front window belongs to another app, jump straight to
                    // this app's most recent one.
                    const unsigned long active = ActiveWindow(d);
                    bool inGroup = false;
                    for (const ClientWindow& w : wins)
                        inGroup = inGroup || w.id == active;
                    const unsigned long next = (inGroup ? wins.back() : wins.front()).id;
                    ActivateWindow(d, next);
                    printf("[dock] cycled %s -> 0x%lx (%zu windows)\n", apps[i].name.c_str(),
                           next, wins.size());
                }
                // The click just changed the window stack: refresh the cache so
                // the preview and the next click see it without waiting for the
                // 500 ms timer.
                clientWindows = ListClientWindows(d);
                windowsAgeMs = 0;
                break;
            }
        }

        if (preview.Visible())
        {
            // Where is the pointer relative to the panel? It is INSIDE the dock
            // window only over the capsule (the input shape); a pointer over
            // the panel reports root coordinates.
            Display* dd = (Display*)win.display;
            Window rootRet = 0, childRet = 0;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned int msk = 0;
            bool overPanel = false;
            int pxInPanel = 0, pyInPanel = 0;
            if (XQueryPointer(dd, win.window, &rootRet, &childRet, &rx, &ry, &wx, &wy, &msk))
            {
                pxInPanel = rx - win.info.winX;
                pyInPanel = ry - win.info.winY;
                overPanel = pxInPanel >= preview.left() && pxInPanel < preview.left() + preview.width() &&
                            pyInPanel >= preview.top() && pyInPanel < preview.top() + preview.height();
            }
            // Does the pointer stay on the capsule's icon or move onto the
            // panel? Between them is the gap above the capsule; passing through
            // it must not close the preview (Atrium's kLeaveMs grace covers
            // the same transit).
            const bool overIcon =
                hovered >= 0 && hovered == previewApp && pointerX >= 0.f;
            previewPointerIn = overPanel || overIcon;
            preview.NotePointer(previewPointerIn, dt);
            previewHover = overPanel ? preview.CardAt(float(pxInPanel), float(pyInPanel)) : -1;
            preview.SetHover(previewHover,
                             preview.InClose(previewHover, float(pxInPanel), float(pyInPanel)));
            preview.RefreshThumbs(dd, dt);
            if (preview.ShouldClose())
            {
                preview.Clear();
                previewApp = -1;
            }
        }
        else
        {
            previewPointerIn = false;
            previewHover = -1;
        }

        // The menu's pointer bookkeeping: which row is hovered, and Atrium's
        // linger rule — a menu the pointer left for kLeaveMs closes itself.
        // Coordinates come from the frame's pointer query in root space (the
        // menu sits above the capsule, outside the pointerX band).
        if (menu.Visible())
        {
            const int mx = rootX - win.info.winX;
            const int my = rootY - win.info.winY;
            const bool insideMenu = mx >= std::floor(menu.left()) &&
                                    mx < menu.left() + menu.width() &&
                                    my >= std::floor(menu.top()) && my < menu.top() + menu.height();
            // The menu opened from the bar, so the bar keeps it alive too: the
            // pointer may sit on the icon it opened from, or travel back down
            // to pick another one, without the menu vanishing under it.
            const bool inside =
                insideMenu || (mx >= capBandX && mx < capBandX + capBandW && my >= winH - barH);
            const int hoverRow = menu.RowAt(float(mx), float(my));
            menu.SetHover(hoverRow);
            if (hoverRow >= 0)
                menu.MarkVisible();
            menu.NotePointer(inside, dt);
            if (menu.ShouldClose())
                menu.Close();
        }

        // The sheet window (the Launchpad, the control centre or the settings
        // panel): input, animation. While it is up it covers the monitor and
        // owns the clicks; the dock below just renders.
        if (launchpad.Visible() || cc.Visible() || settings.Visible())
        {
            sheetEvents.clear();
            if (!sheet.Pump(&sheetEvents))
                running = false;
        }
        // The sheet's render-on-demand signal. Any input event redraws; the
        // per-surface blocks below add hover changes and animation steps,
        // and the render site adds a fresh backdrop frame.
        bool sheetNeeds = !sheetEvents.empty();
        if (launchpad.Visible())
        {
            {
                Display* sd = (Display*)sheet.display;
                Window rr = 0, cr = 0;
                int rx = 0, ry = 0, wx = 0, wy = 0;
                unsigned int msk = 0;
                if (XQueryPointer(sd, sheet.window, &rr, &cr, &rx, &ry, &wx, &wy, &msk))
                    launchpad.SetHover(launchpad.TileAt(float(wx), float(wy)));
                else
                    launchpad.SetHover(-1);
            }
            if (launchpad.Hover() != lpHoverPrev)
            {
                sheetNeeds = true; // hover is polled, not pumped: catch the change
                lpHoverPrev = launchpad.Hover();
            }
            for (const SheetWindow::Event& e : sheetEvents)
            {
                if (e.escape)
                {
                    if (launchpad.Escape())
                        printf("[launchpad] esc\n");
                }
                else if (e.backspace)
                {
                    launchpad.Backspace();
                }
                else if (e.enter)
                {
                    // Enter opens the best match (the first one shown).
                    const int pick = launchpad.EnterPick();
                    if (pick >= 0)
                    {
                        std::string err;
                        if (!LaunchExec(launchpad.Shown()[size_t(pick)].exec, std::string(), &err))
                            fprintf(stderr, "[launchpad] launch: %s\n", err.c_str());
                        launchpad.Close();
                    }
                }
                else if (!e.key.empty())
                {
                    launchpad.Type(e.key);
                }
                else if (e.press && (e.button == 4 || e.button == 5))
                {
                    launchpad.Wheel(e.button == 5 ? 1 : -1); // wheel down: next page
                }
                else if (e.press && e.button == 1)
                {
                    LaunchpadModel::Pick what = LaunchpadModel::Pick::Miss;
                    const int tile = launchpad.Press(float(e.x), float(e.y), &what);
                    if (what == LaunchpadModel::Pick::Launch && tile >= 0)
                    {
                        std::string err;
                        if (!LaunchExec(launchpad.Shown()[size_t(tile)].exec, std::string(), &err))
                            fprintf(stderr, "[launchpad] launch: %s\n", err.c_str());
                        launchpad.Close();
                    }
                    else if (what == LaunchpadModel::Pick::Dismiss)
                    {
                        launchpad.Close();
                    }
                }
            }
            if (!launchpad.Step(float(dt)))
            {
                if (!cc.Visible()) // the sheet and its helper serve CC too
                {
                    sheet.Hide();
                    if (sheetHelperUp)
                    {
                        // The bracket keeps this pattern from matching itself.
                        (void)system("pkill -f 'atrium-shell-capture .*atrium-shel[l]-backdrop-sheet'");
                        sheetHelperUp = false;
                    }
                }
                printf("[launchpad] closed\n");
            }
            const double amt = launchpad.OpenAmount();
            if (std::fabs(amt - lpAmountPrev) > 1e-3)
            {
                sheetNeeds = true; // the open/close fade is running
                lpAmountPrev = amt;
            }
        }
        else if (cc.Visible())
        {
            // Hover and (mid-drag) the pointer's position, polled per frame —
            // the sheet pump records no motion events.
            {
                Display* sd = (Display*)sheet.display;
                Window rr = 0, cr = 0;
                int rx = 0, ry = 0, wx = 0, wy = 0;
                unsigned int msk = 0;
                if (XQueryPointer(sd, sheet.window, &rr, &cr, &rx, &ry, &wx, &wy, &msk))
                {
                    cc.SetHover(cc.HitAt(float(wx), float(wy)));
                    if (ccDragging)
                        cc.DragAt(float(wx));
                }
                else
                    cc.SetHover({});
            }
            if (cc.Hover() != ccHoverPrev)
            {
                sheetNeeds = true;
                ccHoverPrev = cc.Hover();
            }
            for (const SheetWindow::Event& e : sheetEvents)
            {
                if (e.escape)
                {
                    cc.Escape();
                    printf("[cc] esc\n");
                }
                else if (e.press && e.button == 1)
                {
                    const std::string id = cc.HitAt(float(e.x), float(e.y));
                    ccPressId = id;
                    cc.SetPressed(id);
                    if (id.empty())
                    {
                        cc.Close(); // a press outside the panel dismisses it
                    }
                    else
                    {
                        ccDragging = cc.BeginDrag(id, float(e.x));
                    }
                }
                else if (!e.press && e.button == 1)
                {
                    // A pick is a press and a release on the same hit; a
                    // slider drag just ends.
                    const std::string id = cc.HitAt(float(e.x), float(e.y));
                    const bool wasDrag = ccDragging;
                    ccDragging = false;
                    cc.ClearPressed();
                    if (!wasDrag && !ccPressId.empty() && id == ccPressId)
                        cc.Activate(id);
                    ccPressId.clear();
                }
            }
            // The ink tones follow the glass behind the panel (Theme::For):
            // the renderer measured the backdrop last frame.
            if (sheetOk)
                cc.SetInk(glSheet.SheetInkDark(mat));
            if (!cc.Step(dt))
            {
                if (!launchpad.Visible() && !settings.Visible())
                {
                    sheet.Hide();
                    if (sheetHelperUp)
                    {
                        (void)system("pkill -f 'atrium-shell-capture .*atrium-shel[l]-backdrop-sheet'");
                        sheetHelperUp = false;
                    }
                }
                ccDragging = false;
                ccPressId.clear();
                printf("[cc] closed\n");
            }
            const double amt = cc.OpenAmount();
            if (std::fabs(amt - ccAmountPrev) > 1e-3)
            {
                sheetNeeds = true;
                ccAmountPrev = amt;
            }
            if (ccDragging)
                sheetNeeds = true; // the slider follows the polled pointer
        }
        else if (settings.Visible())
        {
            // Hover, polled per frame (the pump records no motion events).
            {
                Display* sd = (Display*)sheet.display;
                Window rr = 0, cr = 0;
                int rx = 0, ry = 0, wx = 0, wy = 0;
                unsigned int msk = 0;
                if (XQueryPointer(sd, sheet.window, &rr, &cr, &rx, &ry, &wx, &wy, &msk))
                    settings.SetHover(settings.HitAt(float(wx), float(wy)));
                else
                    settings.SetHover({});
            }
            if (settings.Hover() != settingsHoverPrev)
            {
                sheetNeeds = true;
                settingsHoverPrev = settings.Hover();
            }
            for (const SheetWindow::Event& e : sheetEvents)
            {
                if (e.escape)
                {
                    settings.Escape();
                    printf("[settings] esc\n");
                }
                else if (e.press && (e.button == 4 || e.button == 5))
                {
                    settings.Wheel(e.button == 5 ? 1 : -1);
                }
                else if (e.press && e.button == 1)
                {
                    settingsPress = settings.HitAt(float(e.x), float(e.y));
                    settings.SetPressed(settingsPress);
                    if (settingsPress.empty())
                        settings.Close(); // a press outside the panel dismisses it
                }
                else if (!e.press && e.button == 1)
                {
                    const std::string id = settings.HitAt(float(e.x), float(e.y));
                    settings.ClearPressed();
                    if (!settingsPress.empty() && id == settingsPress)
                        settings.Activate(id);
                    settingsPress.clear();
                }
            }
            if (sheetOk)
                settings.SetInk(glSheet.SheetInkDark(mat));
            if (!settings.Step(dt))
            {
                if (!launchpad.Visible() && !cc.Visible()) // the sheet serves all three
                {
                    sheet.Hide();
                    if (sheetHelperUp)
                    {
                        (void)system("pkill -f 'atrium-shell-capture .*atrium-shel[l]-backdrop-sheet'");
                        sheetHelperUp = false;
                    }
                }
                settingsPress.clear();
                printf("[settings] closed\n");
            }
            const double amt = settings.OpenAmount();
            if (std::fabs(amt - stAmountPrev) > 1e-3)
            {
                sheetNeeds = true;
                stAmountPrev = amt;
            }
            if (settings.TakePinsDirty())
            {
                pins = settings.Pins();
                ApplyPins();
            }
        }

        // The stage strip follows the control centre's 舞台管理器 switch: a
        // narrow always-on-top window at the screen's left, the desktop
        // around and under it staying interactive.
        if (stageOk)
        {
            if (cc.StageOn() && !stageUp)
            {
                stageModel.Open(win.info.monH);
                stageWin.Show(false); // no keyboard grab: other apps keep typing
                stageUp = true;
                stageRectN = -1;
                printf("[stage] on\n");
            }
            else if (!cc.StageOn() && stageUp && !stageModel.Closing())
                stageModel.Close(); // the fade below hides the window when done
        }
        if (stageUp)
        {
            std::vector<SheetWindow::Event> stageEvents;
            if (!stageWin.Pump(&stageEvents))
                running = false;
            if (stageModel.Visible())
            {
                // Hover, polled per frame (the pump records no motion).
                {
                    Display* sd = (Display*)stageWin.display;
                    Window rr = 0, cr = 0;
                    int rx = 0, ry = 0, wx = 0, wy = 0;
                    unsigned int msk = 0;
                    if (XQueryPointer(sd, stageWin.window, &rr, &cr, &rx, &ry, &wx, &wy, &msk))
                        stageModel.SetHover(stageModel.CardAt(float(wx), float(wy)));
                    else
                        stageModel.SetHover(-1);
                }
                for (const SheetWindow::Event& e : stageEvents)
                {
                    if (e.press && e.button == 4)
                        stageModel.Wheel(-1); // wheel up: earlier cards
                    else if (e.press && e.button == 5)
                        stageModel.Wheel(1);
                    else if (e.button == 1)
                    {
                        const int card = stageModel.CardAt(float(e.x), float(e.y));
                        if (e.press)
                        {
                            stageCardPress =
                                card >= 0 ? stageModel.cards()[size_t(card)].window : 0;
                            printf("[stage] press card=%d -> 0x%lx\n", card, stageCardPress);
                        }
                        else if (card >= 0 &&
                                 stageModel.cards()[size_t(card)].window == stageCardPress)
                        {
                            printf("[stage] click 0x%lx\n", stageCardPress);
                            stageModel.Click(card, (Display*)stageWin.display);
                        }
                    }
                }
                if (!stageModel.Step(dt, (Display*)stageWin.display))
                {
                    stageWin.Hide();
                    stageUp = false;
                    stageRectN = -1;
                    printf("[stage] off\n");
                }
                // The cards' boxes are the strip's only input; everything
                // else passes through to the desktop beneath.
                SheetWindow::InputRect rects[stage::kMaxEntries];
                int n = 0;
                for (const StageModel::BoxRect& r : stageModel.HitRects())
                {
                    if (n >= stage::kMaxEntries)
                        break;
                    rects[n++] = {int(r.x), int(r.y), int(r.w), int(r.h)};
                }
                bool same = n == stageRectN;
                for (int i = 0; same && i < n; ++i)
                    same = rects[i].x == stageRects[i].x && rects[i].y == stageRects[i].y &&
                           rects[i].w == stageRects[i].w && rects[i].h == stageRects[i].h;
                if (!same)
                {
                    stageWin.SetInputRects(rects, n);
                    stageRectN = n;
                    for (int i = 0; i < n; ++i)
                        stageRects[i] = rects[i];
                }
            }
        }

        // The input shape follows what is on screen: the capsule band always,
        // the preview panel while it is up, and the open menu. The rest of the
        // monitor-wide window stays click-through. Re-shape only when a rect
        // actually changed: the request goes to the compositor.
        {
            OverlayWindow::InputRect rects[3];
            int n = 0;
            rects[n++] = {capBandX, winH - barH, capBandW, barH};
            if (preview.Visible())
                rects[n++] = {int(std::floor(preview.left())), int(std::floor(preview.top())),
                              int(std::ceil(preview.width())), int(std::ceil(preview.height()))};
            if (menu.Visible())
                rects[n++] = {int(std::floor(menu.left())), int(std::floor(menu.top())),
                              int(std::ceil(menu.width())), int(std::ceil(menu.height()))};
            bool same = n == inputN;
            for (int i = 0; same && i < n; ++i)
                same = rects[i].x == inputRects[i].x && rects[i].y == inputRects[i].y &&
                       rects[i].w == inputRects[i].w && rects[i].h == inputRects[i].h;
            if (!same)
            {
                win.SetInputRects(rects, n);
                inputN = n;
                for (int i = 0; i < n; ++i)
                    inputRects[i] = rects[i];
            }
        }

        // Render on demand. An unconditional swap makes the compositor
        // re-composite this window every frame for an identical picture, and
        // that constant background GPU load is what turned every backdrop
        // readback into a pipeline stall — with a sheet open (a full-monitor
        // window on top) it stalled the whole desktop. The last swapped frame
        // stays on screen, so fewer swaps cannot flicker. Redraw while
        // anything visible is live (pointer, label, preview, menu, a fresh
        // backdrop frame) and once on every busy<->idle transition — the
        // frame that erases a closing label or menu must still be drawn.
        // The 500 ms floor keeps the backdrop's stale-reattach check (it runs
        // inside the upload) alive when the helper dies under an idle window.
        // It walks on its own clock, regardless of the gates below.
        const bool floorDue = ms - lastFloorMs >= 500.0;
        if (floorDue)
            lastFloorMs = ms;
        // "Live" = user-facing state that keeps moving. BackdropFresh is
        // deliberately NOT part of it: consuming a fresh backdrop frame must
        // not count as a busy<->idle transition (that would render twice per
        // publish); a fresh frame simply forces the one redraw below.
        const bool dockLive =
            pointerX >= 0.f || wave.Amount() > 0.001f || label.visible ||
            preview.Visible() || menu.Visible() || !clicks.empty() || dockDirty;
        // 30 fps ceiling for everything but the interactive wave. The wave's
        // decay after the pointer left, the busy<->idle transitions and a
        // fresh backdrop used to render at loop rate (~140 fps) for the first
        // few hundred ms of every sheet open — a burst of fullscreen recom-
        // positions the whole desktop hiccuped on. A capped-out frame is
        // skipped with dockLivePrev NOT updated, so a pending transition
        // renders as soon as the cap allows (a dropped erase frame would
        // leave a stale label or menu for up to the 500 ms floor otherwise).
        const bool dockCappedOk = pointerX >= 0.f || ms - lastDockSwapMs >= 33.0;
        if ((dockLive || dockLive != dockLivePrev || gl.BackdropFresh() || floorDue) &&
            dockCappedOk)
        {
            if (dbgRender)
            {
                if (dockLive)
                {
                    ++dbgBusy;
                    if (dbgBusy == 1)
                        printf("[render] live frame: px %.0f wave %.3f label %d prev %d menu %d"
                               " clicks %zu fresh %d dirty %d\n",
                               pointerX, wave.Amount(), int(label.visible),
                               int(preview.Visible()), int(menu.Visible()), clicks.size(),
                               int(gl.BackdropFresh()), int(dockDirty));
                }
                else if (dockLive != dockLivePrev)
                    ++dbgTrans;
                else
                    ++dbgFloor;
            }
            gl.RenderFrame(mat, layout, apps, wave, pointerX, float(ms), label, preview, menu);
            win.MakeCurrent();
            win.SwapBuffers();
            dockDirty = false;
            lastDockSwapMs = ms;
            dockLivePrev = dockLive;
            ++dockSwaps;
        }

        // The sheet renders above the dock while either surface is up — on
        // demand like the dock: input, a hover change, an animation step, a
        // fresh backdrop frame, or the idle floor. Static otherwise; the
        // compositor keeps showing the last frame.
        const bool sheetVisible = launchpad.Visible() || cc.Visible() || settings.Visible();
        // 30 fps ceiling like the dock's, with the redraw requests latched:
        // a capped-out frame keeps its request (the open/close fade, a
        // click's pressed state) for the next frame instead of dropping it.
        sheetNeedsLatch = sheetNeedsLatch || sheetNeeds;
        if (sheetVisible &&
            (sheetNeedsLatch || glSheet.BackdropFresh() || floorDue) &&
            ms - lastSheetSwapMs >= 33.0)
        {
            if (launchpad.Visible())
            {
                glSheet.RenderSheet(mat, launchpad);
                sheet.MakeCurrent();
                sheet.SwapBuffers();
            }
            else if (cc.Visible())
            {
                glSheet.RenderCC(mat, cc);
                sheet.MakeCurrent();
                sheet.SwapBuffers();
            }
            else if (settings.Visible())
            {
                glSheet.RenderSettings(mat, settings);
                sheet.MakeCurrent();
                sheet.SwapBuffers();
            }
            sheetNeedsLatch = false;
            lastSheetSwapMs = ms;
            ++sheetSwaps;
        }

        dbgAgeMs += dt;
        if (dbgRender && dbgAgeMs >= 3000.0)
        {
            printf("[render] dock %.1f/s, sheet %.1f/s (px %.0f wave %.3f label %d prev %d "
                   "menu %d clicks %zu fresh %d dirty %d | busy %lu trans %lu floor %lu)\n",
                   double(dockSwaps) / (dbgAgeMs / 1000.0),
                   double(sheetSwaps) / (dbgAgeMs / 1000.0), pointerX, wave.Amount(),
                   int(label.visible), int(preview.Visible()), int(menu.Visible()),
                   clicks.size(), int(gl.BackdropFresh()), int(dockDirty),
                   dbgBusy, dbgTrans, dbgFloor);
            dockSwaps = 0;
            dbgBusy = dbgTrans = dbgFloor = 0;
            sheetSwaps = 0;
            dbgAgeMs = 0;
        }
        // The stage renders on its own (it is not the sheet): both it and a
        // sheet surface can draw in the same frame.
        if (stageUp && stageModel.Visible() && !launchpad.Visible() && !cc.Visible() &&
            !settings.Visible())
        {
            glStage.RenderStage(mat, stageModel);
            stageWin.MakeCurrent();
            stageWin.SwapBuffers();
        }

        // The top bar: input, the clock tick, and its map/strut state —
        // mapped unless a sheet covers the monitor or a window is fullscreen
        // (then it retreats and the workarea grows back). Redraw only on
        // demand: a minute tick, a hover or press change, an expose.
        if (topbarOk)
        {
            std::vector<TopBarWindow::Event> tbEvents;
            if (!topbar.Pump(&tbEvents))
                running = false;
            for (const TopBarWindow::Event& e : tbEvents)
            {
                if (e.expose)
                {
                    topbarDirty = true;
                }
                else if (e.enter || e.leave || e.motion)
                {
                    topbarModel.SetHover(e.leave ? -1
                                                 : topbarModel.ItemAt(float(e.x), float(e.y)));
                }
                else if (e.press)
                {
                    topbarModel.SetPress(topbarModel.ItemAt(float(e.x), float(e.y)));
                    topbarDirty = true;
                }
                else
                {
                    // A click is a press and a release on the same item.
                    const int item = topbarModel.ItemAt(float(e.x), float(e.y));
                    if (item >= 0 && item == topbarModel.Press())
                    {
                        if (item == TopBarModel::kAtrium)
                            ToggleSettings();
                        else if (item == TopBarModel::kClock)
                            ToggleCC();
                    }
                    topbarModel.SetPress(-1);
                    topbarDirty = true;
                }
            }
            if (topbarModel.Hover() != topbarHoverPrev)
            {
                topbarHoverPrev = topbarModel.Hover();
                topbarDirty = true;
            }
            if (topbarModel.TickClock())
                topbarDirty = true;

            const bool wantMap = !sheetVisible && !fullscreenAny;
            if (wantMap != topbarUp)
            {
                if (wantMap)
                {
                    topbar.Map();
                    printf("[topbar] shown (strut top=%d, x %d..%d)\n", 44, win.info.monX,
                           win.info.monX + win.info.monW - 1);
                }
                else
                {
                    topbar.Unmap();
                    printf("[topbar] retreated (%s)\n",
                           fullscreenAny ? "fullscreen" : "sheet open");
                }
                topbarUp = wantMap;
                topbarDirty = true;
            }
            if (topbarUp && topbarDirty)
            {
                topbar.Redraw(topbarModel);
                topbarDirty = false;
            }
        }

        struct timespec ts{0, 7000000};
        nanosleep(&ts, nullptr);
    }

    printf("[dock] exit\n");
    return 0;
}
