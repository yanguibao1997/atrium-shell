#include "menu.h"

#include <algorithm>
#include <cmath>

namespace atrium {

void MenuModel::Open(std::vector<MenuEntry> entries, float pointX, float capTop, int winW)
{
    entries_ = std::move(entries);

    // Rows and the content height (Atrium Size()): rasters first, so the
    // width fits the widest row's own text.
    rasters_.assign(entries_.size(), TextImage());
    rows_.assign(entries_.size(), Row());
    float textW = 0;
    float y = menu::kPad;
    for (size_t i = 0; i < entries_.size(); ++i)
    {
        const MenuEntry& e = entries_[i];
        const float rowH = e.text.empty() ? menu::kSepH : e.header ? menu::kHeaderH : menu::kRowH;
        rows_[i] = {menu::kPad, y, 0, rowH};
        y += rowH;
        if (!e.text.empty())
        {
            rasters_[i] = RenderText(e.text, e.header ? menu::kHeaderPx : menu::kTextPx, "Sans");
            if (rasters_[i].width > 0)
                textW = std::max(textW, float(rasters_[i].width));
        }
    }
    contentH_ = y + menu::kPad;

    w_ = std::clamp(std::ceil(textW) + 2 * menu::kPad + 2 * 12, menu::kMinW, menu::kMaxW);
    // No taller than the room above the capsule (Atrium clamps to the work
    // area); a longer menu scrolls instead.
    h_ = std::min(contentH_, std::max(1.f, capTop - menu::kGap));
    scroll_ = 0;

    x_ = std::clamp(pointX - w_ * 0.5f, 0.f, std::max(0.f, float(winW) - w_));
    y_ = std::max(0.f, capTop - menu::kGap - h_);

    // Rows are laid out from the menu's origin: shift them into place.
    for (Row& r : rows_)
        r.w = w_ - 2 * menu::kPad;
    hover_ = pressed_ = -1;
    visible_ = true;
    ++gen_;
    sinceLeaveMs_ = 0;
}

void MenuModel::Close()
{
    if (!visible_)
        return;
    visible_ = false;
    entries_.clear();
    rasters_.clear();
    rows_.clear();
    hover_ = pressed_ = -1;
}

int MenuModel::RowAt(float px, float py) const
{
    const float x = px - x_, y = py - y_;
    for (size_t i = 0; i < rows_.size() && i < entries_.size(); ++i)
    {
        const Row& r = rows_[i];
        const float top = r.y - scroll_, bottom = top + r.h;
        if (x >= r.x && x < r.x + r.w && y >= top && y < bottom && Choosable(entries_[i]))
            return int(i);
    }
    return -1;
}

bool MenuModel::Wheel(float delta)
{
    if (!visible_)
        return false;
    const float view = h_ - menu::kPad * 2;
    if (contentH_ <= view)
        return false;
    scroll_ = std::clamp(scroll_ - delta * menu::kRowH, 0.f, contentH_ - h_);
    return true;
}

} // namespace atrium
