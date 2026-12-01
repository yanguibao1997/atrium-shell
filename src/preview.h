// The window preview: a panel of glass above the dock listing an app's open
// windows, each as a live thumbnail with its title and a close button.
// Clicking a picture raises that window; clicking its close button closes it.
//
// Ported from atrium-desktop/native/core/ui/window_preview.cpp (MIT License).
// Windows uses DWM thumbnails; here each thumbnail is one XRender composite of
// the foreign window into a small pixmap, refreshed on a slow timer because the
// pictures only need to be fresh, not per-frame.
//
// This module owns the cards and their layout; GlRenderer::DrawPreview paints
// them with the same glass and text shaders as the bar, into the dock's own
// window (the dock's window is tall enough to hold the panel, and the capture
// helper already covers that area).
#pragma once

#include "windows.h"

#include <string>
#include <vector>

namespace atrium {

// Atrium's preview metrics (window_preview.cpp).
namespace preview {
constexpr float kRadius = 18, kPad = 8, kGap = 6, kCardPad = 8, kTitleH = 28;
constexpr float kImageH = 124, kMinImageW = 150, kMaxImageW = 228;
constexpr float kCardR = kRadius - kPad; // concentric with the glass
constexpr float kGapAboveDock = 8;       // between the capsule and the panel
constexpr float kThumbRefreshMs = 250;   // how often the pictures are re-read
constexpr float kLeaveMs = 320;          // Atrium kLeaveMs: grace to move onto the panel
constexpr int kMinImageH = 48;           // Layout() stops shrinking here
} // namespace preview

struct PreviewCard {
    unsigned long window = 0;
    std::string title;
    // All rects in dock-window px.
    float x = 0, y = 0, w = 0, h = 0;
    float imageX = 0, imageY = 0, imageW = 0, imageH = 0;
    float closeX = 0, closeY = 0, closeW = 0, closeH = 0;
    Thumbnail thumb;       // the last captured picture
    int sourceW = 1, sourceH = 1; // the window's own size, for the aspect fit
    unsigned tex = 0;      // GL texture holding `thumb`
    bool thumbDirty = true;
    unsigned titleTex = 0; // GL texture holding the rasterised title
    int titleW = 0, titleH = 0;
    float titleMaxW = 0;   // width the title was trimmed to, px
    std::string titleShown; // the text the texture holds (titles change: tabs)
};

// One app's open windows, laid out as a panel.
class PreviewModel {
public:
    // Builds the cards for `windows`, keeping thumbnails of windows that were
    // already shown. Returns false when there are none.
    bool SetWindows(const std::vector<ClientWindow>& windows, void* display);

    // Places the panel's body in the dock window: centred on `centreX`, its
    // bottom `preview::kGapAboveDock` above the capsule top, clamped to
    // [0, spanW]. `spanW` is the width the panel may grow across — the
    // monitor's work area, not the dock window's (Atrium's Place(): the panel
    // expands toward the screen width first and only then starts shrinking
    // the pictures, 4 px at a time, Atrium's Layout()).
    void Layout(float centreX, float capTop, int spanW);

    // Captures every card's thumbnail if `dtMs` since the last refresh is due.
    void RefreshThumbs(void* display, double dtMs);

    void MarkVisible() { sinceLeaveMs_ = 0; }
    void SetHover(int index, bool overClose = false)
    {
        hover_ = index;
        overClose_ = overClose;
    }
    int Hover() const { return hover_; }
    bool OverClose() const { return overClose_; }
    void NotePointer(bool overPanel, double dtMs);
    bool ShouldClose() const { return sinceLeaveMs_ >= preview::kLeaveMs; }

    bool Visible() const { return visible_; }
    void SetVisible(bool v) { visible_ = v; }
    void Clear();

    float left() const { return left_; }
    float top() const { return top_; }
    float width() const { return panelW_; }
    float height() const { return panelH_; }

    int CardAt(float px, float py) const;
    bool InClose(int index, float px, float py) const;
    const PreviewCard* Card(int index) const;
    std::vector<PreviewCard>& cards() { return cards_; }

    // GL textures of cards that went away. This module has no GL context, so
    // the renderer deletes them: a dock that runs for days must not leak one
    // texture per window that was ever previewed.
    const std::vector<unsigned>& DeadTextures() const { return deadTex_; }
    void ClearDeadTextures() { deadTex_.clear(); }

private:
    std::vector<PreviewCard> cards_;
    float left_ = 0, top_ = 0, panelW_ = 0, panelH_ = 0;
    bool visible_ = false;
    double sinceThumbMs_ = 1e9;
    double sinceLeaveMs_ = 0;
    int hover_ = -1;
    bool overClose_ = false;
    std::vector<unsigned> deadTex_;
};

} // namespace atrium
