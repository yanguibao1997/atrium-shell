// The dock's settings panel, after the reference's Atrium.Settings
// DockPinsPage: the pinned-apps manager. One page on the sheet window (it
// shares the Launchpad/control-centre surface and its backdrop helper): the
// pinned list — icon, name, move up / down, remove — and below it every
// unpinned app as a tile, one click to pin. The order here is the dock's
// order; every change persists to the pins file and rebuilds the dock.
//
// Port scope: the pins page only. The reference's displays / system /
// widgets inspectors have no X11 counterpart here.
#pragma once

#include "apps.h"
#include "launchpad.h" // LaunchpadModel::Rect
#include "text.h"

#include <cstdint>
#include <string>
#include <vector>

namespace atrium {

namespace st {
constexpr float kW = 520, kHeader = 56, kPad = 18;
constexpr float kRowH = 54, kRowGap = 4, kSectionH = 34;
constexpr int kTileCols = 6;
constexpr float kTileGap = 8, kTileH = 78;
constexpr float kRadius = 22, kBtn = 26;
constexpr double kFadeMs = 200;
constexpr float kOpenFrom = 14; // the panel slides up from below by this
} // namespace st

class SettingsModel
{
public:
    // One drawing command, in sheet px (the model applies its own offset).
    struct Draw
    {
        enum class Kind { Glass, Plate, Text, Icon, AppIcon };
        Kind kind;
        LaunchpadModel::Rect rect;
        float radius = 0;
        uint32_t rgba = 0;               // premultiplied, Plate/Text/Icon
        std::string text;                // Text
        float textPx = 13;               // Text
        bool bold = false;               // Text
        int align = 0;                   // Text: 0 left, 1 centre, 2 right
        std::string icon;                // Icon: a CcIcon key
        int appIndex = -1;               // AppIcon: the allApps texture index
        float alpha = 1;                 // per-draw multiplier (disabled rows)
    };

    // The launchable list stays owned by the caller.
    void SetApps(const std::vector<AppIcon>* apps);
    // The dock's pins (desktop ids, dock order). Resets the dirty flag.
    void SetPins(const std::vector<std::string> pins);
    const std::vector<std::string>& Pins() const { return pins_; }
    // One shot: true when a panel action changed the pins since the last take.
    bool TakePinsDirty();

    // --- lifecycle ----------------------------------------------------------
    void Open(int monW, int monH);
    void Close();
    bool Step(double dtMs); // false when the close finished
    bool Visible() const { return visible_; }
    bool Closing() const { return closing_; }
    double OpenAmount() const { return amount_; }
    // The ink tones follow the glass behind the panel (Theme::For); the
    // renderer measures the backdrop and hands the verdict here, before Step.
    void SetInk(bool dark) { darkInk_ = dark; }

    // --- pointer ------------------------------------------------------------
    struct Rect { float x, y, w, h; };
    struct Hit { Rect r; std::string id; };
    std::string HitAt(float px, float py) const;
    void SetHover(const std::string& id) { hover_ = id; }
    const std::string& Hover() const { return hover_; }
    void SetPressed(const std::string& id) { pressed_ = id; }
    void ClearPressed() { pressed_.clear(); }
    void Activate(const std::string& id); // the actions (pins mutations)
    void Escape() { Close(); }
    void Wheel(int steps); // -1 up, +1 down

    const std::vector<Draw>& frame() const { return draw_; }
    // Where the panel sits and how tall it is now (sheet px) — the
    // click-outside test and the renderer's fade use them.
    float left() const { return x0_; }
    float top() const { return top_; }
    float height() const { return h_; }

    SettingsModel() = default;
    ~SettingsModel() = default;
    SettingsModel(const SettingsModel&) = delete;
    SettingsModel& operator=(const SettingsModel&) = delete;

private:
    void Reindex();        // pins_/apps_ -> pinnedIdx_ / unpinnedIdx_
    float ContentHeight() const;
    void BuildFrame();

    const std::vector<AppIcon>* apps_ = nullptr;
    std::vector<std::string> pins_;
    std::vector<int> pinnedIdx_;   // indices into apps_, dock order
    std::vector<int> unpinnedIdx_; // indices into apps_, listed order
    bool pinsDirty_ = false;

    bool visible_ = false, closing_ = false;
    bool darkInk_ = false; // the ink tone set the current build uses
    double amount_ = 0;
    int monW_ = 0, monH_ = 0;
    float x0_ = 0, top_ = 0, h_ = 0; // the panel's sheet-px frame
    float viewH_ = 0;                // the content viewport's height
    float sc_ = 0;                   // the content's scroll offset
    float contentH_ = 0;

    std::string hover_, pressed_;
    std::vector<Hit> hits_;
    std::vector<Draw> draw_;
};

} // namespace atrium
