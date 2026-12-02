// The Launchpad: the installed apps on a sheet of the bar's glass covering
// the whole monitor (Atrium's launchpadLayout fullscreen), in pages of a
// grid, with a search field above and the page dots below. Ported from
// atrium-desktop's Launchpad (ui/launchpad.*, MIT License); its categories,
// folders and drag-arranging stay there — this keeps the sheet, the pages,
// the search and the launch. The window that carries the sheet is
// SheetWindow (overlay.h); this model owns the geometry and the state,
// GlRenderer::DrawLaunchpad paints it, main.cpp feeds input.
#pragma once

#include "apps.h"

#include <string>
#include <vector>

namespace atrium {

// Atrium's launchpad metrics (launchpad.cpp), DIP at our fixed 1x scale.
namespace launchpad {
constexpr float kMinW = 680, kMaxW = 960, kMinH = 480, kMaxH = 660;
constexpr float kMinRadius = 26, kClear = 24;
constexpr float kSearchW = 280, kSearchH = 34, kSearchTop = 34;
constexpr float kLabel = 12.5f, kLabelH = 18, kLabelGap = 8;
constexpr float kMaxCellW = 168; // windowed: a tile's widest content
constexpr float kDotsFromBottom = 40, kDotStep = 18, kDot = 4;
constexpr float kOpenMs = 300, kCloseMs = 200;
} // namespace launchpad

struct LaunchpadGrid {
    int cols = 0, rows = 0, perPage = 0;
    float iconDip = 0, cellW = 0, cellH = 0, gridLeft = 0, gridTop = 0;
    float maxCellW = 0; // the tile-content ellipsis cap this layout implies
};

// Atrium's ComputeLaunchpadGrid (launchpad_model.h): the windowed branch
// sizes from a centred sheet; the fullscreen branch from the whole monitor
// (seven by five, icons 64..104, 10% side margins, 154/140 reserves).
LaunchpadGrid ComputeLaunchpadGrid(float wDip, float hDip, bool fullscreen = false);

class LaunchpadModel {
public:
    // All the launchable entries, in the order the pages show them.
    void SetApps(std::vector<AppIcon> apps);

    // Opens on a monitor of `monW` x `monH` (the sheet is sized from it and
    // centred; coordinates below are window px = monitor px).
    void Open(float monW, float monH);
    void Close();               // plays the closing; Visible turns false at 0
    bool Visible() const { return visible_; }
    bool Closing() const { return closing_; }

    // Advances the open/close animation. Returns false once the closing has
    // fully played (the window may be hidden then).
    bool Step(float dtMs);
    float OpenAmount() const { return amount_; }

    // The apps the pages show: all of them, or the search's matches.
    const std::vector<AppIcon>& Shown() const { return query_.empty() ? apps_ : shown_; }
    const std::string& Query() const { return query_; }

    float SheetX() const { return sheetX_; }
    float SheetY() const { return sheetY_; }
    float SheetW() const { return sheetW_; }
    float SheetH() const { return sheetH_; }
    // Fullscreen layout: the sheet is the monitor, corners and all.
    float Radius() const { return 0.f; }
    const LaunchpadGrid& grid() const { return grid_; }

    int Page() const { return page_; }
    int Pages() const;
    void SetPage(int page);

    // Sheet-local rects.
    struct Rect { float x = 0, y = 0, w = 0, h = 0; };
    Rect CellRect(int slot) const;  // a slot of the current page, in sheet coords
    Rect SearchRect() const;
    float DotsY() const { return sheetH_ - launchpad::kDotsFromBottom; }
    float DotsX0() const;           // centred: first dot's x

    // The tile under a point (window px), or -1. The hit is the icon's cell,
    // as Atrium's hits are the cells themselves.
    int TileAt(float px, float py) const;
    int DotAt(float px, float py) const; // the page a dot stands for, or -1
    bool InSheet(float px, float py) const;

    // Input from the SheetWindow pump. Returns what happened.
    // (not "None": X11 defines that as a macro)
    enum class Pick { Miss, Tile, Page, Launch, Dismiss };
    // A click (press): a tile launches, a dot turns the page, the glass
    // outside the sheet closes the Launchpad.
    int Press(float px, float py, Pick* what);
    void Wheel(int steps); // positive = towards the later pages
    // Typing: one UTF-8 character, a backspace, or Enter (launches the best
    // match). Returns true when the query changed.
    bool Type(const std::string& ch);
    bool Backspace();
    bool Escape(); // clears a search first, then closes (Atrium's rule)
    int EnterPick() const; // Shown() index Enter launches, or -1

    int Hover() const { return hover_; }
    void SetHover(int index) { hover_ = index; }

    // Where a shown tile's content lives: while filtered, shown index i comes
    // from apps_[shownSrc_[i]]; unfiltered, the identity. The sheet renderer
    // keys its icon textures and cached label rasters by this, so a filtered
    // tile shows ITS app's picture, not slot i's.
    int SourceIndex(int shownIndex) const
    {
        return query_.empty() || shownIndex < 0 || shownIndex >= int(shownSrc_.size())
                   ? shownIndex
                   : shownSrc_[size_t(shownIndex)];
    }
    // The full app list — the tile content a SourceIndex points into. While a
    // filter is on, Shown() is a subset and must not be indexed by source idx.
    const std::vector<AppIcon>& AllApps() const { return apps_; }

private:
    void Filter();

    std::vector<AppIcon> apps_, shown_;
    std::vector<int> shownSrc_; // Shown() i -> apps_ index, valid while filtered
    std::string query_;
    LaunchpadGrid grid_;
    float monW_ = 0, monH_ = 0, sheetX_ = 0, sheetY_ = 0, sheetW_ = 0, sheetH_ = 0;
    int page_ = 0;
    int hover_ = -1;
    bool visible_ = false, closing_ = false;
    float amount_ = 0; // 0 hidden .. 1 open
};

} // namespace atrium
