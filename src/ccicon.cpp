#include "ccicon.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace atrium {

namespace {

// A painter returns true when the sample point is inside the mark. Glyphs are
// evaluated 2x2 per pixel and the coverage is the fraction inside — enough
// anti-aliasing for marks this small.
using Paint = bool (*)(float x, float y);

float S = 64;          // the raster's size, set before each pass
Paint* CUR = nullptr;  // the active painters (AND of none = false)

bool Any(float x, float y)
{
    for (Paint* p = CUR; *p; ++p)
        if ((*p)(x, y))
            return true;
    return false;
}

bool InDisc(float x, float y, float cx, float cy, float r)
{
    const float dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}

// An arc band of a circle, from a0 to a1 radians clockwise in screen space
// (y down), 12 o'clock being -pi/2. A full circle when the span covers 2pi.
bool InRing(float x, float y, float cx, float cy, float r, float w, float a0, float a1)
{
    const float dx = x - cx, dy = y - cy;
    const float d = std::sqrt(dx * dx + dy * dy);
    if (d < r - w * 0.5f || d > r + w * 0.5f)
        return false;
    float a = std::atan2(dy, dx); // -pi..pi
    float span = a1 - a0;
    while (span > float(2 * M_PI))
        span -= float(2 * M_PI);
    while (span < 0)
        span += float(2 * M_PI);
    float rel = a - a0;
    while (rel < 0)
        rel += float(2 * M_PI);
    return rel <= span;
}

bool InSeg(float x, float y, float x0, float y0, float x1, float y1, float w)
{
    const float dx = x1 - x0, dy = y1 - y0;
    const float len2 = dx * dx + dy * dy;
    float t = len2 > 0 ? ((x - x0) * dx + (y - y0) * dy) / len2 : 0.f;
    t = std::clamp(t, 0.f, 1.f);
    const float px = x0 + t * dx, py = y0 + t * dy;
    const float ex = x - px, ey = y - py;
    return ex * ex + ey * ey <= w * w;
}

bool InRrect(float x, float y, float l, float t, float r, float b, float rad)
{
    if (x < l || x > r || y < t || y > b)
        return false;
    const float cx = std::clamp(x, l + rad, r - rad), cy = std::clamp(y, t + rad, b - rad);
    const float dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= rad * rad;
}

bool InPoly(float x, float y, const float* pts, int n)
{
    bool inside = false;
    for (int i = 0, j = n - 2; i < n; j = i, i += 2)
    {
        const float xi = pts[i], yi = pts[i + 1], xj = pts[j], yj = pts[j + 1];
        if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi)
            inside = !inside;
    }
    return inside;
}

// Painters must stay trivially usable through the Paint pointer, so the
// parameterised ones are written as small local classes... instead, every
// glyph is expanded into a static function taking no state by binding its
// parameters through tiny filescope structs.
struct Params
{
    int a = 0, b = 0;
};

Params P;

// --- the glyphs -----------------------------------------------------------

bool pWifi(float x, float y)
{
    const int bars = P.a;
    const float cx = 0.5f, cy = 0.78f;
    // The fan opens upward: a quarter wedge around 12 o'clock (-pi/2).
    if (InDisc(x, y, cx, cy, 0.055f))
        return true;
    if (bars >= 2 && InRing(x, y, cx, cy, 0.24f, 0.085f, -M_PI * 0.75f, -M_PI * 0.25f))
        return true;
    if (bars >= 3 && InRing(x, y, cx, cy, 0.42f, 0.085f, -M_PI * 0.75f, -M_PI * 0.25f))
        return true;
    return false;
}

bool pBt(float x, float y)
{
    // The rune: a vertical stroke, then from the bottom tip a diagonal up to
    // the right, back across to the left mid, and up to the top tip.
    if (InSeg(x, y, 0.5f, 0.08f, 0.5f, 0.92f, 0.045f))
        return true;
    if (InSeg(x, y, 0.5f, 0.92f, 0.72f, 0.72f, 0.045f))
        return true;
    if (InSeg(x, y, 0.72f, 0.72f, 0.3f, 0.36f, 0.045f))
        return true;
    if (InSeg(x, y, 0.3f, 0.36f, 0.5f, 0.14f, 0.045f))
        return true;
    return false;
}

bool pBatteryBg(float x, float y)
{
    return InRing(x, y, 0.5f, 0.5f, 0.34f, 0.1f, -M_PI / 2, -M_PI / 2 + float(2 * M_PI) - 0.001f);
}

bool pBatteryFg(float x, float y)
{
    const float sweep = float(2 * M_PI) * std::clamp(P.a, 0, 100) / 100.f;
    return InRing(x, y, 0.5f, 0.5f, 0.34f, 0.1f, -M_PI / 2, -M_PI / 2 + sweep);
}

bool pSpk(float x, float y)
{
    // Box + cone, one polygon.
    const float pts[12] = {0.12f, 0.42f, 0.3f, 0.42f, 0.48f, 0.22f, 0.48f, 0.78f,
                           0.3f, 0.58f, 0.12f, 0.58f};
    return InPoly(x, y, pts, 12);
}

bool pSpkWaves(float x, float y)
{
    const int level = P.a;
    if (level >= 1 && InRing(x, y, 0.46f, 0.5f, 0.16f, 0.07f, -M_PI / 5, M_PI / 5))
        return true;
    if (level >= 2 && InRing(x, y, 0.46f, 0.5f, 0.3f, 0.07f, -M_PI / 5, M_PI / 5))
        return true;
    if (level >= 3 && InRing(x, y, 0.46f, 0.5f, 0.44f, 0.07f, -M_PI / 5, M_PI / 5))
        return true;
    return false;
}

bool pSpkMute(float x, float y)
{
    return InSeg(x, y, 0.2f, 0.14f, 0.8f, 0.86f, 0.055f);
}

bool pSun(float x, float y)
{
    if (InDisc(x, y, 0.5f, 0.5f, 0.17f))
        return true;
    for (int i = 0; i < 8; ++i)
    {
        const float a = float(i) * float(M_PI) / 4.f;
        if (InSeg(x, y, 0.5f + 0.28f * std::cos(a), 0.5f + 0.28f * std::sin(a),
                  0.5f + 0.42f * std::cos(a), 0.5f + 0.42f * std::sin(a), 0.04f))
            return true;
    }
    return false;
}

bool pMoon(float x, float y)
{
    return InDisc(x, y, 0.46f, 0.5f, 0.3f) && !InDisc(x, y, 0.66f, 0.4f, 0.26f);
}

bool pChevL(float x, float y)
{
    return InSeg(x, y, 0.6f, 0.2f, 0.4f, 0.5f, 0.055f) || InSeg(x, y, 0.4f, 0.5f, 0.6f, 0.8f, 0.055f);
}

bool pChevR(float x, float y)
{
    return InSeg(x, y, 0.4f, 0.2f, 0.6f, 0.5f, 0.055f) || InSeg(x, y, 0.6f, 0.5f, 0.4f, 0.8f, 0.055f);
}

bool pChevU(float x, float y)
{
    return InSeg(x, y, 0.2f, 0.6f, 0.5f, 0.4f, 0.055f) || InSeg(x, y, 0.5f, 0.4f, 0.8f, 0.6f, 0.055f);
}

bool pChevD(float x, float y)
{
    return InSeg(x, y, 0.2f, 0.4f, 0.5f, 0.6f, 0.055f) || InSeg(x, y, 0.5f, 0.6f, 0.8f, 0.4f, 0.055f);
}

bool pClose(float x, float y)
{
    return InSeg(x, y, 0.27f, 0.27f, 0.73f, 0.73f, 0.06f) ||
           InSeg(x, y, 0.73f, 0.27f, 0.27f, 0.73f, 0.06f);
}

bool pRefresh(float x, float y)
{
    if (InRing(x, y, 0.5f, 0.5f, 0.3f, 0.08f, -M_PI / 2 + 0.7f, -M_PI / 2 + float(2 * M_PI) - 0.7f))
        return true;
    // The arrow head at the arc's end (top, pointing right).
    const float pts[6] = {0.76f, 0.2f, 0.52f, 0.18f, 0.68f, 0.4f};
    return InPoly(x, y, pts, 6);
}

bool pLock(float x, float y)
{
    if (InRrect(x, y, 0.28f, 0.46f, 0.72f, 0.82f, 0.06f))
        return true;
    return InRing(x, y, 0.5f, 0.5f, 0.15f, 0.06f, M_PI, float(2 * M_PI));
}

bool pCheck(float x, float y)
{
    return InSeg(x, y, 0.24f, 0.54f, 0.44f, 0.74f, 0.06f) || InSeg(x, y, 0.44f, 0.74f, 0.78f, 0.3f, 0.06f);
}

bool pSearch(float x, float y)
{
    // A magnifier: the lens ring up-left, the handle to the lower right.
    if (InRing(x, y, 0.42f, 0.42f, 0.22f, 0.09f, 0.f, float(2 * M_PI)))
        return true;
    return InSeg(x, y, 0.59f, 0.59f, 0.82f, 0.82f, 0.09f);
}

bool pStage(float x, float y)
{
    // Two layered windows: the back one minus where the front covers it.
    const bool front = InRrect(x, y, 0.4f, 0.4f, 0.84f, 0.84f, 0.08f);
    if (front)
        return true;
    return InRrect(x, y, 0.16f, 0.16f, 0.6f, 0.6f, 0.08f) && !InRrect(x, y, 0.4f, 0.4f, 0.84f, 0.84f, 0.08f);
}

} // namespace

TextImage CcIcon(const std::string& key, int sizePx)
{
    TextImage img;
    if (sizePx <= 0)
        return img;

    // name[:a[:b]]
    std::string name = key;
    int a = 0, b = 0;
    {
        const size_t c1 = key.find(':');
        if (c1 != std::string::npos)
        {
            name = key.substr(0, c1);
            const size_t c2 = key.find(':', c1 + 1);
            a = atoi(key.substr(c1 + 1, c2 == std::string::npos ? c2 : c2 - c1 - 1).c_str());
            if (c2 != std::string::npos)
                b = atoi(key.substr(c2 + 1).c_str());
        }
    }

    Paint painters[4] = {};
    int n = 0;
    P.a = a;
    P.b = b;

    if (name == "wifi")
    {
        painters[n++] = pWifi;
        if (a <= 0) // no signal: strike through
            painters[n++] = pSpkMute;
    }
    else if (name == "bt")
        painters[n++] = pBt;
    else if (name == "battery-bg")
        painters[n++] = pBatteryBg;
    else if (name == "battery-fg")
        painters[n++] = pBatteryFg;
    else if (name == "spk")
    {
        painters[n++] = pSpk;
        if (a > 0)
            painters[n++] = pSpkWaves;
    }
    else if (name == "spk-mute")
    {
        painters[n++] = pSpk;
        painters[n++] = pSpkMute;
    }
    else if (name == "sun")
        painters[n++] = pSun;
    else if (name == "moon")
        painters[n++] = pMoon;
    else if (name == "chev-left")
        painters[n++] = pChevL;
    else if (name == "chev-right")
        painters[n++] = pChevR;
    else if (name == "chev-up")
        painters[n++] = pChevU;
    else if (name == "chev-down")
        painters[n++] = pChevD;
    else if (name == "close")
        painters[n++] = pClose;
    else if (name == "refresh")
        painters[n++] = pRefresh;
    else if (name == "lock")
        painters[n++] = pLock;
    else if (name == "check")
        painters[n++] = pCheck;
    else if (name == "stage")
        painters[n++] = pStage;
    else if (name == "search")
        painters[n++] = pSearch;
    else
        return img;

    CUR = painters;
    S = float(sizePx);
    img.width = sizePx;
    img.height = sizePx;
    img.rgba.assign(size_t(sizePx) * sizePx * 4, 0);
    for (int y = 0; y < sizePx; ++y)
    {
        for (int x = 0; x < sizePx; ++x)
        {
            int hit = 0;
            for (int sy = 0; sy < 2; ++sy)
                for (int sx = 0; sx < 2; ++sx)
                    if (Any((x + 0.25f + 0.5f * sx) / S, (y + 0.25f + 0.5f * sy) / S))
                        ++hit;
            if (hit > 0)
            {
                // Premultiplied white ink at the coverage (the icon shader
                // expects rgb already scaled by alpha); the renderer tints per
                // state by baking the colour into the uploaded texture.
                const float cov = float(hit) / 4.f;
                const uint8_t v = uint8_t(std::lround(cov * 255.f));
                uint8_t* p = &img.rgba[(size_t(y) * sizePx + x) * 4];
                p[0] = p[1] = p[2] = v;
                p[3] = v;
            }
        }
    }
    return img;
}

} // namespace atrium
