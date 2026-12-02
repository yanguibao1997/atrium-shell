#include "settings.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>

namespace atrium {

namespace {

using st::kBtn, st::kHeader, st::kPad, st::kRadius, st::kRowGap, st::kRowH, st::kSectionH,
    st::kTileCols, st::kTileGap, st::kTileH, st::kW;

// The ink tones follow the glass behind the panel (Theme::For), as the
// control centre's do: BuildFrame copies the model's verdict into this flag
// so every Grey() during the build picks the right tone.
bool g_darkInk = false;

// Premultiplied ink or wash at alpha a, as bytes (A<<24|B<<16|G<<8|R).
uint32_t Grey(float a)
{
    const uint32_t al = uint32_t(std::lround(std::clamp(a, 0.f, 1.f) * 255.f));
    if (!g_darkInk)
        return al << 24 | al << 16 | al << 8 | al;
    auto pm = [al](float c) {
        return uint32_t(std::lround(c * float(al)));
    };
    return al << 24 | pm(0x17 / 255.f) << 16 | pm(0x13 / 255.f) << 8 | pm(0x11 / 255.f);
}

#define kText Grey(0.96f)
#define kSub Grey(0.76f)
#define kFaint Grey(0.56f)
constexpr float kHover = 0.20f, kPress = 0.28f, kDivider = 0.24f;

} // namespace

// --- pins -------------------------------------------------------------------

void SettingsModel::SetApps(const std::vector<AppIcon>* apps)
{
    apps_ = apps;
    Reindex();
}

void SettingsModel::SetPins(const std::vector<std::string> pins)
{
    pins_ = std::move(pins);
    pinsDirty_ = false;
    Reindex();
    sc_ = std::clamp(sc_, 0.f, std::max(0.f, contentH_ - viewH_));
}

bool SettingsModel::TakePinsDirty()
{
    const bool dirty = pinsDirty_;
    pinsDirty_ = false;
    return dirty;
}

void SettingsModel::Reindex()
{
    pinnedIdx_.clear();
    unpinnedIdx_.clear();
    if (!apps_)
        return;
    // Pinned rows follow the pins order; ids with no entry (uninstalled)
    // simply do not show. Everything else is a tile, in the list's own order.
    for (const std::string& id : pins_)
        for (size_t i = 0; i < apps_->size(); ++i)
            if ((*apps_)[i].desktopId == id)
            {
                pinnedIdx_.push_back(int(i));
                break;
            }
    for (size_t i = 0; i < apps_->size(); ++i)
    {
        bool pinned = false;
        for (const int p : pinnedIdx_)
            pinned = pinned || p == int(i);
        if (!pinned)
            unpinnedIdx_.push_back(int(i));
    }
    contentH_ = ContentHeight();
}

// --- lifecycle ----------------------------------------------------------------

void SettingsModel::Open(int monW, int monH)
{
    monW_ = monW;
    monH_ = monH;
    visible_ = true;
    closing_ = false;
    amount_ = 0.001;
    hover_.clear();
    pressed_.clear();
    sc_ = 0;
    // The viewport: the content's worth, up to what fits between the screen's
    // edges with room for the dock below.
    viewH_ = std::clamp(float(monH_) - 240.f, 380.f, 700.f);
    contentH_ = ContentHeight();
    h_ = kHeader + viewH_;
    x0_ = (float(monW_) - kW) * 0.5f;
    top_ = (float(monH_) - h_) * 0.5f;
}

void SettingsModel::Close()
{
    if (!visible_ || closing_)
        return;
    closing_ = true;
    hover_.clear();
    pressed_.clear();
}

bool SettingsModel::Step(double dtMs)
{
    if (!visible_)
        return false;
    if (closing_)
    {
        amount_ -= dtMs / st::kFadeMs;
        if (amount_ <= 0)
        {
            amount_ = 0;
            visible_ = closing_ = false;
            return false;
        }
    }
    else
        amount_ = std::min(amount_ + dtMs / st::kFadeMs, 1.0);
    BuildFrame(); // the frame follows the fade (and any pin change)
    return true;
}

// --- layout ---------------------------------------------------------------------

float SettingsModel::ContentHeight() const
{
    const float rows = float(pinnedIdx_.size());
    float y = kSectionH;
    y += rows * (kRowH + kRowGap);
    y += 10 + kSectionH; // the divider's gap + the tiles' section label
    const int gridRows = (int(unpinnedIdx_.size()) + kTileCols - 1) / kTileCols;
    y += float(gridRows) * (kTileH + kTileGap) + 12;
    return y;
}

void SettingsModel::BuildFrame()
{
    g_darkInk = darkInk_; // the tones follow the glass for this build
    draw_.clear();
    hits_.clear();
    if (!apps_)
        return;
    const float a = float(amount_);
    const float e = a * a * (3 - 2 * a); // smoothstep, as motion::EaseOut reads
    const float rise = st::kOpenFrom * (1 - e);

    // The content viewport's band: nothing of the list draws into the header
    // or past the glass's bottom edge. Plates clip; pictures and text only
    // draw whole (a half icon at the fold is skipped until it scrolls in).
    // The header draws before the band narrows.
    float clipT = -1e9f, clipB = 1e9f;

    auto plate = [&](float l, float t, float r, float b, float radius, uint32_t rgba,
                     float alpha = 1) {
        t = std::max(t, clipT);
        b = std::min(b, clipB);
        if (r - l > 0.01f && b - t > 0.01f)
            draw_.push_back({Draw::Kind::Plate, {l, t + rise, r - l, b - t}, radius, rgba, {},
                             0, false, 0, {}, -1, alpha});
    };
    auto text = [&](const std::string& s, float l, float t, float r, float b, float px,
                    uint32_t rgba, bool bold = false, int align = 0) {
        if (t < clipT || b > clipB)
            return;
        draw_.push_back({Draw::Kind::Text, {l, t + rise, r - l, b - t}, 0, rgba, s,
                         px, bold, align, {}, -1, 1});
    };
    auto icon = [&](const std::string& key, float l, float t, float r, float b, uint32_t rgba,
                    float alpha = 1) {
        if (t < clipT || b > clipB)
            return;
        draw_.push_back({Draw::Kind::Icon, {l, t + rise, r - l, b - t}, 0, rgba, {},
                         0, false, 0, key, -1, alpha});
    };
    auto appicon = [&](int appIndex, float l, float t, float side, float alpha = 1) {
        if (t < clipT || t + side > clipB)
            return;
        draw_.push_back({Draw::Kind::AppIcon, {l, t + rise, side, side}, 8, 0, {},
                         0, false, 0, {}, appIndex, alpha});
    };
    auto hit = [&](float l, float t, float r, float b, const std::string& id) {
        t = std::max(t, clipT);
        b = std::min(b, clipB);
        if (b - t > 0.01f)
            hits_.push_back({{l, t + rise, r - l, b - t}, id});
    };

    // The panel: one piece of glass, header inside it, the content scrolling
    // under a soft fade at the header's edge.
    draw_.push_back({Draw::Kind::Glass, {x0_, top_ + rise, kW, h_}, kRadius, 0, {},
                     0, false, 0, {}, -1, 1});

    // Header: the title and the close button.
    text("设置", x0_ + kPad, top_ + 10, x0_ + 200, top_ + kHeader - 10, 15, kText, true);
    const float cb = top_ + kHeader / 2;
    const float cl = x0_ + kW - kPad - kBtn;
    const float ch = hover_ == "close" ? kHover : pressed_ == "close" ? kPress : 0.f;
    if (ch > 0.001f)
        plate(cl, cb - kBtn / 2, cl + kBtn, cb + kBtn / 2, kBtn / 2, Grey(ch));
    icon("close", cl + 6, cb - 10, cl + kBtn - 6, cb + 10, kSub);
    hit(cl - 3, cb - kBtn / 2 - 3, cl + kBtn + 3, cb + kBtn / 2 + 3, "close");
    plate(x0_ + kPad, top_ + kHeader - 0.5f, x0_ + kW - kPad, top_ + kHeader + 0.5f, 0,
          Grey(kDivider * 0.35f));

    // From here on, the list scrolls inside its viewport.
    clipT = top_ + kHeader;
    clipB = top_ + h_;

    // The content, scrolled. `y` runs in content space; sy is its screen y.
    const float vy = top_ + kHeader - sc_;
    float y = 0;
    auto sy = [&](float contentY) { return vy + contentY; };

    // --- pinned ---
    text("固定在 Dock", x0_ + kPad, sy(y), x0_ + 200, sy(y) + kSectionH, 12, kSub, true);
    text(std::to_string(pinnedIdx_.size()), x0_ + kW - kPad - 40, sy(y), x0_ + kW - kPad,
         sy(y) + kSectionH, 11.5, kFaint, false, 2);
    y += kSectionH;
    for (size_t i = 0; i < pinnedIdx_.size(); ++i)
    {
        const int ai = pinnedIdx_[i];
        const AppIcon& app = (*apps_)[size_t(ai)];
        const float ry = sy(y), rb = ry + kRowH;
        const float hv = hover_ == "row:" + std::to_string(i) || pressed_ == "row:" + std::to_string(i);
        if (hv)
            plate(x0_ + kPad - 4, ry, x0_ + kW - kPad + 4, rb, 12,
                  Grey(pressed_ == "row:" + std::to_string(i) ? kPress : kHover));
        hit(x0_ + kPad - 4, ry, x0_ + kW - kPad + 4, rb, "row:" + std::to_string(i));

        appicon(ai, x0_ + kPad + 4, ry + (kRowH - 32) / 2, 32);
        text(app.name, x0_ + kPad + 48, ry + 8, x0_ + kW - kPad - 120, rb - 8, 13, kText);

        // The row's buttons: up, down, remove (first/last grey out).
        const bool canUp = i > 0, canDown = i + 1 < pinnedIdx_.size();
        const float bs = kBtn, gap = 6;
        const float bx[3] = {x0_ + kW - kPad - 3 * bs - 2 * gap, x0_ + kW - kPad - 2 * bs - gap,
                             x0_ + kW - kPad - bs};
        const char* keys[3] = {"chev-up", "chev-down", "close"};
        const bool enabled[3] = {canUp, canDown, true};
        const char* ids[3] = {"up:", "down:", "rm:"};
        for (int k = 0; k < 3; ++k)
        {
            const std::string id = ids[k] + std::to_string(i);
            const float on = hover_ == id ? 1.f : 0.f;
            const float alpha = enabled[k] ? 1.f : 0.35f;
            if ((on > 0.001f || pressed_ == id) && enabled[k])
                plate(bx[k] - 2, ry + (kRowH - bs) / 2 - 2, bx[k] + bs + 2,
                      ry + (kRowH + bs) / 2 + 2, (bs + 4) / 2,
                      Grey(pressed_ == id ? kPress : kHover * on));
            icon(keys[k], bx[k] + 5, ry + (kRowH - bs) / 2 + 5, bx[k] + bs - 5,
                 ry + (kRowH + bs) / 2 - 5, enabled[k] ? kText : kFaint, alpha);
            hit(bx[k] - 4, ry + 4, bx[k] + bs + 4, rb - 4, id);
        }
        y += kRowH + kRowGap;
    }
    if (pinnedIdx_.empty())
    {
        text("还没有固定的应用 — 从下面把常用的钉进来。", x0_ + kPad, sy(y), x0_ + kW - kPad,
             sy(y) + kRowH, 12.5, kFaint, false, 1);
        y += kRowH;
    }

    // --- the tiles ---
    y += 10;
    plate(x0_ + kPad, sy(y), x0_ + kW - kPad, sy(y) + 0.5f, 0, Grey(kDivider * 0.35f));
    y += 4;
    text("可添加的应用", x0_ + kPad, sy(y), x0_ + 200, sy(y) + kSectionH, 12, kSub, true);
    y += kSectionH;

    const float tw = (kW - 2 * kPad - (kTileCols - 1) * kTileGap) / float(kTileCols);
    for (size_t j = 0; j < unpinnedIdx_.size(); ++j)
    {
        const int col = int(j) % kTileCols, row = int(j) / kTileCols;
        const float tx = x0_ + kPad + float(col) * (tw + kTileGap);
        const float ty = sy(y + float(row) * (kTileH + kTileGap));
        const std::string id = "tile:" + std::to_string(j);
        const float on = hover_ == id ? 1.f : 0.f;
        if (on > 0.001f || pressed_ == id)
            plate(tx, ty, tx + tw, ty + kTileH, 10, Grey(pressed_ == id ? kPress : kHover * on));
        const AppIcon& app = (*apps_)[size_t(unpinnedIdx_[j])];
        appicon(unpinnedIdx_[j], tx + (tw - 40) / 2, ty + 8, 40);
        text(app.name, tx + 2, ty + 52, tx + tw - 2, ty + kTileH - 4, 11, kText, false, 1);
        hit(tx, ty, tx + tw, ty + kTileH, id);
    }

    // The scroll bounds follow the content (a pin change can shrink it).
    contentH_ = ContentHeight();
    sc_ = std::clamp(sc_, 0.f, std::max(0.f, contentH_ - viewH_));
}

// --- pointer ---------------------------------------------------------------------

std::string SettingsModel::HitAt(float px, float py) const
{
    // Buttons are emitted after their row, tiles after the section: the last
    // hit under the point wins (iterate from the back).
    for (size_t i = hits_.size(); i-- > 0;)
    {
        const Hit& h = hits_[i];
        if (px >= h.r.x && px < h.r.x + h.r.w && py >= h.r.y && py < h.r.y + h.r.h)
            return h.id;
    }
    return {};
}

void SettingsModel::Activate(const std::string& id)
{
    auto changed = [&] {
        pinsDirty_ = true;
        Reindex();
        sc_ = std::clamp(sc_, 0.f, std::max(0.f, contentH_ - viewH_));
    };
    if (id == "close")
    {
        Close();
        return;
    }
    if (id.rfind("up:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 3);
        if (i > 0 && i < int(pins_.size()))
        {
            std::swap(pins_[size_t(i - 1)], pins_[size_t(i)]);
            changed();
        }
        return;
    }
    if (id.rfind("down:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 5);
        if (i >= 0 && i + 1 < int(pins_.size()))
        {
            std::swap(pins_[size_t(i)], pins_[size_t(i + 1)]);
            changed();
        }
        return;
    }
    if (id.rfind("rm:", 0) == 0)
    {
        const int i = atoi(id.c_str() + 3);
        if (i >= 0 && i < int(pins_.size()))
        {
            pins_.erase(pins_.begin() + i);
            changed();
        }
        return;
    }
    if (id.rfind("tile:", 0) == 0)
    {
        const int j = atoi(id.c_str() + 5);
        if (j >= 0 && j < int(unpinnedIdx_.size()))
        {
            pins_.push_back((*apps_)[size_t(unpinnedIdx_[size_t(j)])].desktopId);
            changed();
        }
        return;
    }
}

void SettingsModel::Wheel(int steps)
{
    // One notch is about half a pinned row; the clamp lives in BuildFrame too.
    sc_ = std::clamp(sc_ + float(steps) * 36.f, 0.f, std::max(0.f, contentH_ - viewH_));
}

} // namespace atrium
