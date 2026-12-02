#include "launchpad.h"

#include <algorithm>
#include <cmath>

namespace atrium {

LaunchpadGrid ComputeLaunchpadGrid(float wDip, float hDip, bool fullscreen)
{
    // Atrium's constants (launchpad_model.h): the reserves and cell caps the
    // surface's own size implies. Fullscreen works from the monitor, so the
    // reserves grow (the search field sits higher over a taller grid) and a
    // bigger icon is allowed (the clamp tops out at 104 DIP).
    const float kTopReserve = fullscreen ? 154.f : 126.f;
    const float kBottomReserve = fullscreen ? 140.f : 64.f;
    const float kMaxCellW = fullscreen ? 240.f : 168.f;
    const float kMaxCellH = fullscreen ? 184.f : 144.f;

    LaunchpadGrid grid;
    if (fullscreen)
    {
        grid.cols = 7;
        grid.rows = 5;
        grid.iconDip = std::clamp(std::min(wDip / 7.f * 0.42f,
                                           (hDip - kTopReserve - kBottomReserve) / 5.f * 0.6f),
                                  64.f, 104.f);
    }
    else if (wDip >= 1200 && hDip >= 720)
    {
        grid.cols = 7;
        grid.rows = 5;
        grid.iconDip = 64;
    }
    else if (wDip >= 900 && hDip >= 540)
    {
        grid.cols = 6;
        grid.rows = 4;
        grid.iconDip = 56;
    }
    else
    {
        grid.cols = 5;
        grid.rows = 4;
        grid.iconDip = 52;
    }
    grid.perPage = grid.cols * grid.rows;

    const float sideMargin = fullscreen ? wDip * 0.1f : std::clamp(wDip * 0.06f, 16.f, 96.f);
    const float availW = std::max(1.f, wDip - 2 * sideMargin);
    const float availH = std::max(1.f, hDip - kTopReserve - kBottomReserve);
    grid.cellW = std::min(availW / float(grid.cols), kMaxCellW);
    grid.cellH = std::min(availH / float(grid.rows), kMaxCellH);
    const float gridW = float(grid.cols) * grid.cellW;
    const float gridH = float(grid.rows) * grid.cellH;
    grid.gridLeft = (wDip - gridW) * 0.5f;
    grid.gridTop = kTopReserve + (availH - gridH) * 0.5f;
    grid.maxCellW = kMaxCellW;
    return grid;
}

void LaunchpadModel::SetApps(std::vector<AppIcon> apps)
{
    // Launchable = a desktop entry with an Exec line; the pages keep the
    // caller's order (name order), as Atrium's catalog does among equals.
    apps_.clear();
    for (AppIcon& a : apps)
        if (!a.exec.empty())
            apps_.push_back(std::move(a));
    Filter();
}

void LaunchpadModel::Open(float monW, float monH)
{
    monW_ = monW;
    monH_ = monH;
    // Atrium's Size(), fullscreen branch: the sheet IS the monitor — the
    // glass runs to its edges and the grid reserves what the search field
    // and the page dots need.
    sheetX_ = 0;
    sheetY_ = 0;
    sheetW_ = monW;
    sheetH_ = monH;
    grid_ = ComputeLaunchpadGrid(monW, monH, true);
    query_.clear();
    Filter();
    page_ = 0;
    hover_ = -1;
    closing_ = false;
    amount_ = 0; // the opening plays from here
    visible_ = true;
}

void LaunchpadModel::Close()
{
    if (!visible_)
        return;
    closing_ = true;
    hover_ = -1;
}

bool LaunchpadModel::Step(float dtMs)
{
    if (!visible_)
        return false;
    if (closing_)
    {
        amount_ -= dtMs / launchpad::kCloseMs;
        if (amount_ <= 0)
        {
            amount_ = 0;
            visible_ = false;
            closing_ = false;
            query_.clear();
            Filter();
            return false;
        }
    }
    else if (amount_ < 1)
    {
        amount_ += dtMs / launchpad::kOpenMs;
        amount_ = std::min(amount_, 1.f);
    }
    return true;
}

void LaunchpadModel::Filter()
{
    // A case-insensitive substring over the names; CJK passes through
    // byte-for-byte, which is what its users type anyway.
    shown_.clear();
    if (query_.empty())
        return;
    std::string q;
    q.reserve(query_.size());
    for (char c : query_)
        q.append(1, char(std::tolower((unsigned char)c)));
    shownSrc_.clear();
    for (size_t aIdx = 0; aIdx < apps_.size(); ++aIdx)
    {
        const AppIcon& a = apps_[aIdx];
        if (a.name.size() < q.size())
            continue;
        for (size_t i = 0; i + q.size() <= a.name.size(); ++i)
        {
            bool same = true;
            for (size_t k = 0; k < q.size() && same; ++k)
                same = std::tolower((unsigned char)a.name[i + k]) == q[k];
            if (same)
            {
                shown_.push_back(a);
                shownSrc_.push_back(int(aIdx));
                break;
            }
        }
    }
    printf("[launchpad] filter '%s' -> %zu matches\n", q.c_str(), shown_.size());
    page_ = 0;
}

int LaunchpadModel::Pages() const
{
    const size_t n = Shown().size();
    if (n == 0 || grid_.perPage <= 0)
        return 1;
    return int((n + size_t(grid_.perPage) - 1) / size_t(grid_.perPage));
}

void LaunchpadModel::SetPage(int page)
{
    page_ = std::clamp(page, 0, std::max(0, Pages() - 1));
}

LaunchpadModel::Rect LaunchpadModel::CellRect(int slot) const
{
    const int row = slot / grid_.cols, col = slot % grid_.cols;
    const float x = grid_.gridLeft + float(col) * grid_.cellW;
    const float y = grid_.gridTop + float(row) * grid_.cellH;
    return {x, y, grid_.cellW, grid_.cellH};
}

LaunchpadModel::Rect LaunchpadModel::SearchRect() const
{
    return {sheetW_ * 0.5f - launchpad::kSearchW * 0.5f, launchpad::kSearchTop, launchpad::kSearchW,
            launchpad::kSearchH};
}

float LaunchpadModel::DotsX0() const
{
    return sheetW_ * 0.5f - float(Pages() - 1) * launchpad::kDotStep * 0.5f;
}

int LaunchpadModel::TileAt(float px, float py) const
{
    const float lx = px - sheetX_, ly = py - sheetY_;
    const int pages = Pages();
    if (page_ >= pages)
        return -1;
    // Inside this page's grid cells only (Atrium's hits are the cells).
    const int first = page_ * grid_.perPage;
    const int count = std::min(grid_.perPage, int(Shown().size()) - first);
    for (int s = 0; s < count; ++s)
    {
        const Rect c = CellRect(s);
        if (lx >= c.x && lx < c.x + c.w && ly >= c.y && ly < c.y + c.h)
            return first + s;
    }
    return -1;
}

int LaunchpadModel::DotAt(float px, float py) const
{
    const float lx = px - sheetX_, ly = py - sheetY_;
    const float y = DotsY();
    if (ly < y - 12 || ly > y + 12 || Pages() <= 1)
        return -1;
    for (int p = 0; p < Pages(); ++p)
    {
        const float x = DotsX0() + float(p) * launchpad::kDotStep;
        if (lx >= x - launchpad::kDotStep * 0.5f && lx < x + launchpad::kDotStep * 0.5f)
            return p;
    }
    return -1;
}

bool LaunchpadModel::InSheet(float px, float py) const
{
    return px >= sheetX_ && px < sheetX_ + sheetW_ && py >= sheetY_ && py < sheetY_ + sheetH_;
}

int LaunchpadModel::Press(float px, float py, Pick* what)
{
    Pick k = Pick::Miss;
    int tile = -1;
    if (!InSheet(px, py))
    {
        k = Pick::Dismiss; // a click on the glass outside the sheet closes
    }
    else if ((tile = DotAt(px, py)) >= 0)
    {
        SetPage(tile);
        k = Pick::Page;
    }
    else if ((tile = TileAt(px, py)) >= 0)
    {
        k = Pick::Launch;
    }
    // A press on the search field (or anywhere else on the sheet): nothing —
    // the field is always focused.
    if (what)
        *what = k;
    return tile; // the tile index when k == Pick::Launch, else -1
}

void LaunchpadModel::Wheel(int steps)
{
    SetPage(page_ + steps);
}

bool LaunchpadModel::Type(const std::string& ch)
{
    if (ch.empty() || !visible_)
        return false;
    query_ += ch;
    Filter();
    hover_ = -1;
    return true;
}

bool LaunchpadModel::Backspace()
{
    if (!visible_ || query_.empty())
        return false;
    // Strip one UTF-8 character: the continuation bytes 10xxxxxx belong to it.
    while (!query_.empty() && (query_.back() & 0xC0) == 0x80)
        query_.pop_back();
    if (!query_.empty())
        query_.pop_back();
    Filter();
    hover_ = -1;
    return true;
}

bool LaunchpadModel::Escape()
{
    if (!visible_)
        return false;
    if (!query_.empty())
    {
        query_.clear();
        Filter();
        hover_ = -1;
        return false; // stays open
    }
    Close();
    return true;
}

int LaunchpadModel::EnterPick() const
{
    // Enter opens the best match (Atrium: sel_ = 0 once a query is typed).
    return query_.empty() || Shown().empty() ? -1 : 0;
}

} // namespace atrium

