// Stage Manager, after macOS's — ported from atrium-desktop's stage_* modules
// (MIT License). The window in front stays where it is; the others wait in a
// strip at the left of the screen, each on a card of its own: the window's
// live picture with rounded corners, a soft shadow and its app's icon at the
// lower left (two windows of one app are two cards). A click there brings
// that window to the front and the sets swap; the wheel glides the strip when
// more windows wait than the column holds.
//
// Port scope: the strip as a switcher. The reference also parks minimized
// windows in the strip and flies their pictures in and out; here nothing is
// ever moved or minimized, so switching Stage Manager off just hides the
// strip — every window is exactly where its owner put it.
#pragma once

#include "apps.h"
#include "motion.h"
#include "windows.h"

#include <string>
#include <vector>

namespace atrium {

// Atrium's stage measures, DIP (stage_merge.h + stage_layout.cpp).
namespace stage {
constexpr float kEdge = 22, kBoxW = 172, kBoxH = 112, kSlotGap = 36;
constexpr float kStripW = kEdge + kBoxW + 44;   // 238
constexpr float kVPad = 24, kBarRoom = 90;      // the dock floats over the bottom
constexpr float kSlot = kBoxH + kSlotGap;
constexpr int kMaxEntries = 6;
constexpr int kMinCardW = 104;                  // the picture keeps the window's aspect
constexpr double kInMs = 380, kOutMs = 210, kStaggerMs = 32;
constexpr float kHoverGrow = 0.12f, kHoverShift = 10; // facing the viewer under the pointer
constexpr float kRadius = 12, kIcon = 34, kIconInset = 3;
constexpr float kShadowDrop = 5, kShadowAlpha = 0.32f;
constexpr double kPollMs = 300, kThumbMs = 250; // window list / pictures refresh
constexpr float kOpenFrom = 60;                 // the strip slides in from this far left
} // namespace stage

class StageModel
{
public:
    struct Card
    {
        unsigned long window = 0;
        int appIndex = -1;              // the badge's icon texture, -1 none
        // The picture's rect — the window's aspect inside the box, strip px.
        float x = 0, y = 0, w = 0, h = 0;
        float slot = 0;                 // the column position; glides on scroll
        bool shown = false;             // its slot is one of the column's on show
        float hover = 0;                // 0..1, follows the pointer
        Thumbnail thumb;                // premultiplied RGBA, `w`x`h`
        unsigned tex = 0;               // the renderer's texture holding `thumb`
        bool thumbDirty = true;
        int srcW = 1, srcH = 1;         // the window's size, for the aspect
    };

    // The apps list stays owned by the caller (it lives as long as the dock).
    void SetApps(const std::vector<AppIcon>* apps) { apps_ = apps; }

    void Open(int monH);
    void Close();
    // Advances the fade, the scroll and the hover, and re-reads the window
    // list / the pictures on their slow timers. False when the close finished.
    bool Step(double dtMs, void* display);

    bool Visible() const { return visible_; }
    bool Closing() const { return closing_; }
    double OpenAmount() const { return amount_; }

    const std::vector<Card>& cards() const { return cards_; }
    // Mutable: the renderer uploads thumbs into the cards' textures (the
    // preview's pattern).
    std::vector<Card>& cards() { return cards_; }
    // Textures whose windows are gone; the renderer deletes them.
    std::vector<unsigned> TakeDead();
    int VisibleCount() const { return visibleCount_; }

    int CardAt(float px, float py) const; // -1 outside
    void SetHover(int card);
    void Click(int card, void* display);  // brings that window to the front
    void Wheel(int steps);                // +1 toward later cards

    // The hit boxes of the cards on show (strip px), in CardAt's order —
    // the window's input shape is exactly these.
    struct BoxRect { float x, y, w, h; };
    std::vector<BoxRect> HitRects() const;

    StageModel() = default;
    ~StageModel();
    StageModel(const StageModel&) = delete;
    StageModel& operator=(const StageModel&) = delete;

private:
    void Refresh(void* display);   // the window list -> cards (thumbs kept)
    void RefreshThumbs(void* display);
    void Layout();                 // the column's boxes from the card count

    const std::vector<AppIcon>* apps_ = nullptr;
    bool visible_ = false, closing_ = false;
    double amount_ = 0, clock_ = 0;
    int monH_ = 0;
    int visibleCount_ = 1;
    float columnTop_ = 0;
    std::vector<Card> cards_;
    std::vector<unsigned> dead_;
    int hover_ = -1;
    motion::Spring scroll_;
    double pollMs_ = 0, thumbMs_ = 0;
};

} // namespace atrium
