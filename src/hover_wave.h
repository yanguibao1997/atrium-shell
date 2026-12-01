// Dock magnification wave, ported from
// atrium-desktop/native/core/render/hover_wave.{h,cpp} (MIT License).
//
// MapX() is the core of the macOS-style Dock: the pointer position maps to a
// displacement that is the integral of a raised cosine. Because it is an
// integral of a smooth bump rather than a per-icon scale, neighbouring icons
// stretch continuously instead of stepping, and pushing the pointer across the
// dock makes the wave travel with it. Scale() is the local derivative, so an
// icon's on-screen size is the true stretch of the mapping under it.
#pragma once

#include "motion.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace atrium {

class HoverWave {
public:
    // Advances the follow state. `pointerX` < 0 means the pointer is away.
    bool Update(float pointerX, float dtMs, float magnify, float range)
    {
        const bool hovering = pointerX >= 0 && magnify > 1.001f;
        mag_ = std::max(1.f, magnify);
        range_ = std::max(1.f, range);
        if (hovering)
            centre_ = pointerX;
        const float amount = Approach(amount_, hovering ? 1.f : 0.f, dtMs);
        const bool moving = amount != amount_;
        amount_ = amount;
        return moving;
    }

    // Horizontal mapping: where the point at bar-space x lands on screen.
    float MapX(float x) const
    {
        const float k = (mag_ - 1) * amount_;
        if (k <= 0)
            return x;
        return x + k * range_ * WaveArea((x - centre_) / range_);
    }

    // Local scale of the mapping for an icon of `width` centred at `x`.
    float Scale(float x, float width) const
    {
        width = std::max(1.f, width);
        return (MapX(x + width / 2) - MapX(x - width / 2)) / width;
    }

    float Amount() const { return amount_; }
    float Centre() const { return centre_; }

private:
    // Integral of the raised cosine over [-1, 1], from zero to x.
    static float WaveArea(float x)
    {
        constexpr float kPi = std::numbers::pi_v<float>;
        if (x >= 1)
            return 0.5f;
        if (x <= -1)
            return -0.5f;
        return x / 2 + std::sin(kPi * x) / (2 * kPi);
    }

    static float Approach(float value, float target, double dtMs)
    {
        value = motion::Approach(value, target, dtMs, 13);
        return std::fabs(target - value) < 0.002f ? target : value;
    }

    float amount_ = 0, centre_ = 0, mag_ = 1, range_ = 1;
};

} // namespace atrium
