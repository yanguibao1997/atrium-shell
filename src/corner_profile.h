// Analytic G3 corner family, ported verbatim from
// atrium-desktop/native/core/render/corner_profile.h (MIT License).
// See atrium-desktop/docs/DESIGN.md §2 for the endpoint proof:
// F(x,y) = f(x) + f(y) - 1; f(t) = t^4 / (a + (1-a)t^2).
// a is positive whenever straight joins exist: departure there is O(t^4).
#pragma once

#include <algorithm>
#include <cmath>

namespace atrium {

struct CornerProfile {
    float reach = 0, a = 0.02f;
};

inline CornerProfile CornerFor(float width, float height, float radius)
{
    const float half = std::max(0.f, std::min(width, height) * 0.5f);
    radius = std::clamp(radius, 0.f, half);
    const float reach = std::min(radius * 1.6f, half);
    if (reach <= 0)
        return {};
    // Figma's iOS reference extends the transition by 60%. Keep the same
    // 45-degree inset as R, tapering the extension when the sides run out.
    const float v = 1 - 0.2928932188134525f * radius / reach;
    const float v2 = v * v;
    if (width == height && radius == half)
        return {reach, 0}; // a whole circle has no straight joins
    return {reach, std::max(0.02f, (2 * v2 * v2 - v2) / (1 - v2))};
}

inline float CornerF(float t, float a)
{
    const float t2 = t * t;
    return t2 * t2 / (a + (1 - a) * t2);
}

} // namespace atrium
