// Atrium Shell — a macOS-style dock for Linux/X11, ported from Atrium Desktop.
//
// What this first build does: an always-on-top glass capsule at the bottom of
// the screen that refracts the live desktop behind it, with the Dock's
// pointer magnification wave and app icons.
#include "app_gl.h"
#include "apps.h"
#include "backdrop.h"
#include "hover_wave.h"
#include "launch.h"
#include "overlay.h"
#include "preview.h"
#include "windows.h"

#include <X11/Xlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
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

} // namespace

int main()
{
    // stdout is a pipe/file when the dock is started from a script, where it
    // is fully buffered and every log line would sit unseen until exit.
    setvbuf(stdout, nullptr, _IOLBF, 0);

    Material mat;
    auto apps = LoadDesktopApps(128);
    if (apps.empty())
    {
        fprintf(stderr, "no desktop entries found\n");
        return 1;
    }
    constexpr int kMaxApps = 16;
    if (int(apps.size()) > kMaxApps)
        apps.resize(kMaxApps);

    const float scale = 1.f; // DIP -> px, 96 dpi assumed for now
    const DockLayout layout = ComputeLayout(mat, apps, scale);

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
    const int headroom =
        int(mat.iconSize * scale * (mat.magnify - 1.f) + 40 * scale) + std::max(labelRoom, previewRoom);
    // Magnification pushes the outermost icons outwards by (mag-1)*range*0.5 on
    // each side; the glass has to be that much wider or the edge icons get
    // clipped (Atrium's StretchForMagnify). This is the width the CAPSULE
    // needs — the window itself widens to the whole monitor inside Create(),
    // so the preview panel can expand toward the screen width.
    const float stretchMax = (mat.magnify - 1.f) * layout.pitch * 2.3f;
    const int capBandW = std::max(int(layout.barW + stretchMax + layout.inset * 2), 1);
    const int winH = barH + headroom;

    OverlayWindow win;
    std::string error;
    if (!win.Create(capBandW, barH, int(mat.margin), headroom, &error))
    {
        fprintf(stderr, "overlay: %s\n", error.c_str());
        return 1;
    }
    const int winW = win.info.winW; // the monitor's width
    // The capsule band, centred: the only part of the wide window that is the
    // dock. Everything beside it is empty and stays click-through.
    const int capBandX = (winW - capBandW) / 2;
    // Only the capsule takes pointer input; the headroom above it — where the
    // magnified icons and the hover label rise — is click-through, as Atrium's
    // separate input surface is.
    win.SetInputRect(capBandX, winH - barH, capBandW, barH);

    // Launch the capture helper for this window's region plus the backdrop
    // margin: the glass displaces its samples by up to Refract px, so it needs
    // real pixels beyond the window edge (Atrium's GlassRenderer::kPad = 64).
    // The region is clamped to the virtual screen: a monitor at an edge (or
    // the primary one furthest right) pushes the padded rect past it, and
    // XGetImage fails on anything outside. The helper records the region it
    // actually captured, and the renderer maps through that, so a clamp on
    // any side stays correct.
    {
        const int capX = std::max(0, win.info.winX - kBackdropPad);
        const int capY = std::max(0, win.info.winY - kBackdropPad);
        const int capR = std::min(win.info.winX + win.info.winW + kBackdropPad, win.info.screenW);
        const int capB = std::min(win.info.winY + win.info.winH + kBackdropPad, win.info.screenH);
        const int capW = std::max(1, capR - capX);
        const int capH = std::max(1, capB - capY);
        char cmd[576];
        snprintf(cmd, sizeof(cmd), "%s/atrium-shell-capture %d %d %d %d 10 %lu &", kHelperDir, capX,
                 capY, capW, capH, (unsigned long)win.window);
        (void)system(cmd);
    }

    GlRenderer gl;
    if (!gl.Init(win, winW, winH))
    {
        fprintf(stderr, "gl: %s\n", gl.error().c_str());
        return 1;
    }
    gl.UploadIcons(apps);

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
    int previewApp = -1;      // the app whose windows the preview shows
    bool previewPointerIn = false;
    int previewHover = -1;
    int inputPreviewApp = -1; // which app's panel is in the input shape

    while (running)
    {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - start).count();
        const double dt = ms - lastMs;
        lastMs = ms;

        clicks.clear();
        running = win.Pump(&clicks);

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

        // The input shape follows what is on screen: the capsule band, and the
        // preview panel while it is up. Anything else in the (monitor-wide)
        // window is click-through to the windows below.
        {
            if (preview.Visible())
            {
                const OverlayWindow::InputRect rects[2] = {
                    {capBandX, winH - barH, capBandW, barH},
                    {int(std::floor(preview.left())), int(std::floor(preview.top())),
                     int(std::ceil(preview.width())), int(std::ceil(preview.height()))}};
                // Only re-shape when the region actually changed: the request
                // goes to the compositor.
                if (previewApp != inputPreviewApp)
                {
                    win.SetInputRects(rects, 2);
                    inputPreviewApp = previewApp;
                }
            }
            else if (inputPreviewApp != -1)
            {
                win.SetInputRect(capBandX, winH - barH, capBandW, barH);
                inputPreviewApp = -1;
            }
        }

        gl.RenderFrame(mat, layout, apps, wave, pointerX, float(ms), label, preview);

        win.MakeCurrent();
        win.SwapBuffers();

        struct timespec ts{0, 7000000};
        nanosleep(&ts, nullptr);
    }

    printf("[dock] exit\n");
    return 0;
}
