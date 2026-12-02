// The context menu: a short list on a piece of the bar's glass, in place of
// the system's menus. One at a time; it pops above the point it was opened
// at, closes on a pick or a click elsewhere, and reports the pick afterwards.
//
// Ported from atrium-desktop/native/core/ui/glass_menu.{h,cpp} (MIT License).
// Windows runs the menu in its own layered window driven by mouse messages;
// here it is drawn into the dock's window like the preview panel, and the
// pointer rules (hover, press, pick on release) are driven from the main loop.
#pragma once

#include "text.h"

#include <string>
#include <vector>

namespace atrium {

// Atrium's menu metrics (glass_menu.cpp), DIP at our fixed 1x scale.
namespace menu {
constexpr float kRadius = 14, kPad = 6, kRowH = 32, kSepH = 11, kHeaderH = 28;
constexpr float kTextPx = 13.5f, kHeaderPx = 12.f;
constexpr float kMinW = 200, kMaxW = 360;
constexpr float kGap = 4;    // between the menu and what it pops from
constexpr float kLeaveMs = 320; // grace before a menu left behind closes
} // namespace menu

struct MenuEntry {
    std::string text;    // empty: a separator
    int id = 0;
    bool disabled = false;
    bool header = false; // a title row (not a choice)
};

// One open menu's entries, geometry and pointer state. This module owns no
// GL context; GlRenderer::DrawMenu paints it, the main loop feeds the pointer.
class MenuModel {
public:
    // Builds the rows, rasters their text (the painter uploads each raster
    // once), and places the menu above the capsule: centred on `pointX`,
    // its bottom `menu::kGap` above `capTop`, clamped into [0, winW]; no
    // taller than `capTop` allows (a long list scrolls).
    void Open(std::vector<MenuEntry> entries, float pointX, float capTop, int winW);

    void Close();

    bool Visible() const { return visible_; }
    const std::vector<MenuEntry>& entries() const { return entries_; }
    const std::vector<TextImage>& rasters() const { return rasters_; }

    float left() const { return x_; }
    float top() const { return y_; }
    float width() const { return w_; }
    float height() const { return h_; }
    float scroll() const { return scroll_; } // rows sit at r.y - scroll()

    // The row rects in dock-window px, one per entry (separators too), after
    // scrolling. A row outside the menu body (scrolled away) is empty.
    struct Row {
        float x = 0, y = 0, w = 0, h = 0;
    };
    const std::vector<Row>& rows() const { return rows_; }

    // Choosable = not a separator, not disabled, not a header.
    static bool Choosable(const MenuEntry& e) { return !e.text.empty() && !e.disabled && !e.header; }
    int RowAt(float px, float py) const;
    int Hover() const { return hover_; }
    int Pressed() const { return pressed_; }
    void SetHover(int index) { hover_ = index; }
    void SetPressed(int index) { pressed_ = index; }

    // Mouse wheel: negative delta scrolls up. Returns true when the menu took it.
    bool Wheel(float delta);

    void NotePointer(bool inside, double dtMs) { inside ? sinceLeaveMs_ = 0 : sinceLeaveMs_ += dtMs; }
    bool ShouldClose() const { return sinceLeaveMs_ >= menu::kLeaveMs; }
    void MarkVisible() { sinceLeaveMs_ = 0; }

    uint32_t gen() const { return gen_; } // bumped at every Open, for the painter

private:
    std::vector<MenuEntry> entries_;
    std::vector<TextImage> rasters_; // per entry, empty for separators
    std::vector<Row> rows_;
    float x_ = 0, y_ = 0, w_ = 0, h_ = 0, contentH_ = 0, scroll_ = 0;
    bool visible_ = false;
    int hover_ = -1, pressed_ = -1;
    uint32_t gen_ = 0;
    double sinceLeaveMs_ = 0;
};

} // namespace atrium
