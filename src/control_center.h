// The control centre, ported from Atrium's control_center (native/core/ui):
// small pieces of the bar's glass under macOS's, opened from the dock. The
// model owns every measure and produces the frame's draw list; the renderer
// executes it against the sheet window. The system's readings (radios, audio,
// networks, brightness) run on one worker thread — the model only ever posts
// popen jobs and collects their results on the main thread.
//
// Port scope: the main page (connections, battery, sound, the modules row,
// the brightness and sound sliders), the Wi-Fi page (nmcli), the Bluetooth
// page (bluetoothctl) and the sound page (pactl, outputs + per-app mixer).
// Windows' cast page has no X11 counterpart and is left out; its card slot
// shows the sound output instead.
#pragma once

#include "launchpad.h" // LaunchpadModel::Rect
#include "text.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace atrium {

// Atrium's control centre measures, DIP (control_layout.h + control_center.h).
namespace cc {
constexpr float kW = 340, kGap = 10, kTopH = 150, kPad = 14;
constexpr float kModuleH = 58, kRowH = 44;
constexpr float kSliderH = 68, kHeader = 58, kFooter = 46, kSection = 30;
constexpr float kAppRowH = 50;
constexpr int kMaxRows = 6, kMaxOutputs = 4, kMaxApps = 5;
constexpr double kPageMs = 320;
constexpr float kRadius = 30, kModR = 22;
} // namespace cc

class ControlCenterModel
{
public:
    enum class Page { Main, Wifi, Bt, Sound };

    // One drawing command; the renderer turns it into glass, plates, icons
    // and text. Colours are premultiplied RGBA bytes.
    struct Draw
    {
        enum class Kind { Glass, Plate, Text, Icon };
        Kind kind;
        LaunchpadModel::Rect rect;              // sheet px
        float radius = 0;
        uint32_t rgba = 0;                      // premultiplied, for Plate/Text/Icon
        std::string text;                       // Text
        float textPx = 13;                      // Text
        bool bold = false;                      // Text
        int align = 0;                          // Text: 0 left, 1 centre, 2 right
        std::string icon;                       // Icon: a CcIcon key
        float fade = 1;                         // Glass only: the piece's opacity
    };

    // --- state the dock reads ---------------------------------------------
    bool Visible() const { return visible_; }
    bool Closing() const { return closing_; }
    double OpenAmount() const { return amount_; }
    uint32_t Gen() const { return gen_; } // bumped whenever the state changed
    Page page() const { return page_; }

    // Where the panel sits (sheet px): right-aligned, its bottom above the dock.
    float left() const { return x0_; }
    float right() const { return x0_ + cc::kW; }
    float bottom() const { return bottom_; }
    float shownH() const { return shownH_; }

    const std::vector<Draw>& frame() const { return draw_; }
    // 0..1 while the pages swap: the content fades and slides over it.
    float PageFade() const;

    // The ink tones follow the glass behind the panel (Theme::For): the
    // renderer measures the backdrop and hands the verdict here, before Step.
    void SetInk(bool dark) { darkInk_ = dark; }

    // --- lifecycle ----------------------------------------------------------
    void Open(int monW, int monH, float dockTopY); // dockTopY: the capsule's top, sheet px
    void Close();
    bool Step(double dtMs); // false when the close finished

    // --- pointer ------------------------------------------------------------
    struct Rect { float x, y, w, h; };
    struct Hit { Rect r; std::string id; };
    std::string HitAt(float px, float py) const; // the id under the point, "" outside
    const std::vector<Hit>& hits() const { return hits_; }

    void SetHover(const std::string& id) { hover_ = id; }
    const std::string& Hover() const { return hover_; }
    void SetPressed(const std::string& id) { pressed_ = id; }
    void ClearPressed() { pressed_.clear(); }
    // A press on a slider starts dragging it; moves feed DragAt.
    bool BeginDrag(const std::string& id, float px); // true when `id` is a slider
    void DragAt(float px);                           // while dragging_
    void EndDrag() { dragging_.clear(); }

    // A click (press + release on the same hit) — the actions.
    void Activate(const std::string& id);
    // Esc: close (there is no query to clear).
    void Escape() { Close(); }

    // --- the stage switch (Stage Manager wires in later) --------------------
    bool StageOn() const { return stageOn_; }

    ControlCenterModel() = default;
    ~ControlCenterModel();
    ControlCenterModel(const ControlCenterModel&) = delete;
    ControlCenterModel& operator=(const ControlCenterModel&) = delete;

private:
    // --- async plumbing -----------------------------------------------------
    void Post(std::function<void()> task, std::string key = {}); // dedupe by key
    void PostResult(std::function<void()> fn);                   // runs on main
    void TakeResults();                                          // each Step
    // A system write on the worker, then `after` back on the main thread.
    template <typename F> void Write(std::string cmd, F&& after);

    // --- readings -----------------------------------------------------------
    void ReadAll();        // radios + battery + brightness + modules + audio
    void ReadBtDevices();  // the Bluetooth page's rows
    void Scan(bool rescan);
    void ReadAudio();

    // --- layout (the draw list) ---------------------------------------------
    void BuildFrame();
    void BuildPage(Page page);
    void ShowPage(Page page);
    float MainHeight() const;
    float PageHeight(Page page) const;
    std::vector<Rect> ModuleRects() const;

    // --- worker -------------------------------------------------------------
    std::thread worker_;
    std::mutex lock_, resultLock_;
    std::condition_variable cv_;
    std::deque<std::pair<std::string, std::function<void()>>> tasks_;
    std::vector<std::function<void()>> results_;
    bool stop_ = false;

    // --- ui state -----------------------------------------------------------
    bool visible_ = false, closing_ = false;
    bool darkInk_ = false; // the ink tone set the current build uses
    float amount_ = 0; // 0 hidden .. 1 open
    uint32_t gen_ = 1;
    int monW_ = 0, monH_ = 0;
    float x0_ = 0, bottom_ = 0;

    Page page_ = Page::Main, fromPage_ = Page::Main;
    double clock_ = 0;  // the model's ms clock (Step feeds it)
    double pageMs_ = 0; // the page swap's clock (height glide + content fade)
    float shownH_ = 0, fromH_ = 0, toH_ = 0;

    std::string hover_, pressed_; // hit ids ("" none)
    std::string dragging_;        // "bright" / "slider" / "app:N"
    std::vector<Hit> hits_;
    std::vector<Draw> draw_;

    // --- system readings ----------------------------------------------------
    struct RadioState
    {
        bool read = false;
        bool wifiPresent = false, wifiOn = false;
        bool btPresent = false, btOn = false;
        std::string wifiSsid; // the connected network, "" when none
        int batteryPct = -1;  // -1: no battery (plugged in desktop)
        bool batteryCharging = false;
        int brightness = -2; // -1 not adjustable, -2 not read yet
        std::optional<bool> darkOn;
    } radios_;

    struct Net { std::string ssid; int signal = 0; bool secured = false, connected = false, saved = false; };
    std::vector<Net> nets_;
    bool scanning_ = false, scanned_ = false, netsRead_ = false;
    std::string connectingSsid_;

    struct BtDev { std::string mac, name; bool connected = false; };
    std::vector<BtDev> btDevs_;
    bool btDevsRead_ = false;

    struct AudioOut { std::string sink, name; bool isDefault = false; };
    struct AudioApp { std::string name; int index = 0, volume = 0; bool muted = false; };
    std::vector<AudioOut> outs_;
    std::vector<AudioApp> apps_;
    bool audioRead_ = false;
    int volume_ = 0;
    bool muted_ = false, audioPresent_ = false;

    bool stageOn_ = false;
    std::string moduleBusy_; // a switch on its way

    // Slider tracks (sheet px), for DragAt.
    Rect brightTrack_{}, volumeTrack_{};
    std::vector<Rect> appTracks_;

    std::string outputIntent_;
};

} // namespace atrium
