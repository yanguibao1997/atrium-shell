#include "preview.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace atrium {

namespace {

// The picture's width for a window of `srcW`x`srcH` at height `h`: its own
// proportions, clamped the way Atrium clamps (kMinImageW/kMaxImageW at the
// nominal height, scaled with `h`).
float ImageWidth(int srcW, int srcH, float h)
{
    const float w = float(std::max(1, srcW)), hh = float(std::max(1, srcH));
    const float scale = h / preview::kImageH;
    return std::clamp(h * w / hh, preview::kMinImageW * scale, preview::kMaxImageW * scale);
}

} // namespace

bool PreviewModel::SetWindows(const std::vector<ClientWindow>& windows, void* display)
{
    if (windows.empty())
    {
        Clear();
        return false;
    }

    // Keep the pictures of windows that are still there: a window added or
    // closed must not blank the others.
    std::unordered_map<unsigned long, PreviewCard> old;
    for (PreviewCard& c : cards_)
        old.emplace(c.window, std::move(c));

    std::vector<PreviewCard> next;
    next.reserve(windows.size());
    for (const ClientWindow& w : windows)
    {
        PreviewCard c;
        c.window = w.id;
        c.title = w.wmName;
        c.sourceW = std::max(1, w.width);
        c.sourceH = std::max(1, w.height);
        auto it = old.find(w.id);
        if (it != old.end())
        {
            c.thumb = std::move(it->second.thumb);
            c.tex = it->second.tex;
            c.thumbDirty = it->second.thumbDirty;
            c.sourceW = it->second.sourceW;
            c.sourceH = it->second.sourceH;
            // The rasterised title stays valid: the text and the size have
            // not changed, and re-rasterising into a fresh texture would leak
            // the old one (preview.cpp has no GL context to delete it).
            c.titleTex = it->second.titleTex;
            c.titleW = it->second.titleW;
            c.titleH = it->second.titleH;
            c.titleMaxW = it->second.titleMaxW;
            c.titleShown = it->second.titleShown;
            // The textures now belong to the NEW card. Take them out of `old`
            // (zero them), or the dead-texture sweep below would queue them
            // for deletion while a live card still holds the names — the next
            // glGenTextures would reissue a deleted name to some other
            // texture, and the title quad would sample THAT (an opaque
            // thumbnail or the backdrop) and paint a solid bar.
            it->second.tex = 0;
            it->second.titleTex = 0;
        }
        next.push_back(std::move(c));
    }
    // Cards that went away hand their GL textures to the renderer, which is
    // the only place with a context to delete them from.
    for (auto& kv : old)
    {
        if (kv.second.tex)
            deadTex_.push_back(kv.second.tex);
        if (kv.second.titleTex)
            deadTex_.push_back(kv.second.titleTex);
    }
    cards_ = std::move(next);
    (void)display;
    return true;
}

void PreviewModel::Clear()
{
    for (const PreviewCard& c : cards_)
    {
        if (c.tex)
            deadTex_.push_back(c.tex);
        if (c.titleTex)
            deadTex_.push_back(c.titleTex);
    }
    cards_.clear();
    panelW_ = panelH_ = 0;
    left_ = top_ = 0;
    visible_ = false;
    sinceThumbMs_ = 1e9;
}

void PreviewModel::Layout(float centreX, float capTop, int spanW)
{
    if (cards_.empty())
        return;

    // One picture height for every card, shrinking the strip to fit the span
    // (Atrium's Layout(): while (imageH > 48 && total > maxSpan), maxSpan =
    // monitor work width - 24). With a handful of windows the strip stays at
    // full height and simply spreads toward the screen width; only when it
    // runs out of span do the pictures start shrinking, 4 px at a time.
    const float maxSpan = float(spanW) - 24.f;
    const float pad = preview::kPad, gap = preview::kGap, cardPad = preview::kCardPad;
    const float titleH = preview::kTitleH;
    auto total = [&](float imageH) {
        float sum = 2 * pad + float(cards_.size() > 0 ? cards_.size() - 1 : 0) * gap;
        for (const PreviewCard& c : cards_)
            sum += ImageWidth(c.sourceW, c.sourceH, imageH) + 2 * cardPad;
        return sum;
    };
    float imageH = preview::kImageH;
    while (imageH > preview::kMinImageH && total(imageH) > maxSpan)
        imageH -= 4.f;

    float x = pad;
    for (PreviewCard& c : cards_)
    {
        const float w = ImageWidth(c.sourceW, c.sourceH, imageH) + 2 * cardPad;
        c.x = x;
        c.y = pad;
        c.w = w;
        c.h = cardPad + titleH + imageH + cardPad;
        c.imageX = c.x + cardPad;
        c.imageY = c.y + cardPad + titleH;
        c.imageW = w - 2 * cardPad;
        c.imageH = imageH;
        c.closeX = c.x + c.w - cardPad - 24;
        c.closeY = c.y + cardPad + 1;
        c.closeW = 24;
        c.closeH = 24;
        x += w + gap;
    }
    panelW_ = x - gap + pad;
    panelH_ = pad + cardPad + titleH + imageH + cardPad + pad;

    // Centre on the icon, bottom above the capsule, inside the span (the dock
    // window is as wide as the span, so this keeps the panel on screen).
    left_ = std::clamp(centreX - panelW_ * 0.5f, 0.f, std::max(0.f, float(spanW) - panelW_));
    top_ = std::max(0.f, capTop - preview::kGapAboveDock - panelH_);

    // The cards were laid out from 0; shift them into place. `left_`/`top_`
    // are then the panel's own origin.
    for (PreviewCard& c : cards_)
    {
        c.x += left_;
        c.y += top_;
        c.imageX += left_;
        c.imageY += top_;
        c.closeX += left_;
        c.closeY += top_;
    }
}

void PreviewModel::RefreshThumbs(void* display, double dtMs)
{
    sinceThumbMs_ += dtMs;
    if (sinceThumbMs_ < preview::kThumbRefreshMs)
        return;
    sinceThumbMs_ = 0;
    auto* d = (Display*)display;
    for (PreviewCard& c : cards_)
    {
        if (!c.window)
            continue;
        const int tw = std::max(1, int(std::lround(c.imageW)));
        const int th = std::max(1, int(std::lround(c.imageH)));
        Thumbnail t;
        if (CaptureWindowThumbnail(d, c.window, tw, th, &t))
        {
            c.thumb = std::move(t);
            c.thumbDirty = true;
        }
    }
}

void PreviewModel::NotePointer(bool overPanel, double dtMs)
{
    if (overPanel)
        sinceLeaveMs_ = 0;
    else
        sinceLeaveMs_ += dtMs;
}

int PreviewModel::CardAt(float px, float py) const
{
    for (size_t i = 0; i < cards_.size(); ++i)
    {
        const PreviewCard& c = cards_[i];
        if (px >= c.x && px < c.x + c.w && py >= c.y && py < c.y + c.h)
            return int(i);
    }
    return -1;
}

bool PreviewModel::InClose(int index, float px, float py) const
{
    if (index < 0 || size_t(index) >= cards_.size())
        return false;
    const PreviewCard& c = cards_[size_t(index)];
    return px >= c.closeX - 2 && px < c.closeX + c.closeW + 2 && py >= c.closeY - 2 &&
           py < c.closeY + c.closeH + 2;
}

const PreviewCard* PreviewModel::Card(int index) const
{
    if (index < 0 || size_t(index) >= cards_.size())
        return nullptr;
    return &cards_[size_t(index)];
}

} // namespace atrium
