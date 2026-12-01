// Atrium's motion vocabulary, ported from atrium-desktop/native/core/motion.h.
// MIT License, Copyright (c) 2026 wynter-yaxley and Atrium Desktop contributors.
//
// One ease-out curve for fades and short slides, an exponential approach for
// states that follow the pointer (hover, press), and springs for whatever
// moves into place. Springs are given the way Apple gives them: `response`,
// the period in seconds of the undamped oscillation, and `damping`, 1 for
// none past the target, less for a small overshoot.
#pragma once

#include <algorithm>
#include <cmath>

namespace atrium {

namespace motion {

// Cubic ease-out over t in 0..1: fast start, soft landing.
inline float EaseOut(float t)
{
    t = std::clamp(t, 0.f, 1.f);
    const float u = 1 - t;
    return 1 - u * u * u;
}

// Ease-out that passes the end by a little before settling (10%).
inline float EaseOutBack(float t, float overshoot = 1.70158f)
{
    t = std::clamp(t, 0.f, 1.f) - 1;
    return 1 + (overshoot + 1) * t * t * t + overshoot * t * t;
}

// Moves v towards target by the share `rate` per second closes, whatever the frame time.
inline float Approach(float v, float target, double dtMs, float rate)
{
    return v + (target - v) * (1 - std::exp(-static_cast<float>(dtMs) / 1000.f * rate));
}

// Hover and press washes: in quickly, out a little slower, as on macOS (per second).
constexpr float kHoverIn = 20, kHoverOut = 11;

// A 0..1 state that follows a flag from frame to frame (a hover wash);
// `moving` until it has landed.
struct Follow {
    float value = 0;
    double lastMs = 0;
    bool moving = false;

    float Step(bool on, double nowMs)
    {
        const double dt = lastMs > 0 ? std::clamp(nowMs - lastMs, 0.0, 100.0) : 0;
        lastMs = nowMs;
        const float target = on ? 1.f : 0.f;
        value = Approach(value, target, dt, on ? kHoverIn : kHoverOut);
        moving = std::abs(target - value) > 0.001f;
        if (!moving)
            value = target;
        return value;
    }
};

// Spring in Apple's terms: `response` = period (s) of the undamped oscillation,
// `damping` = 1 no overshoot. Mass 1, so stiffness k = (2pi/response)^2 and
// damping coefficient c = 4pi*damping/response. Solved analytically, so the
// same position is reached at any frame rate.
struct Spring {
    float value = 0;
    float target = 0;
    float velocity = 0;
    double response = 0.35;
    double damping = 0.82;
    double lastMs = 0;

    void Set(float v)
    {
        value = v;
        target = v;
        velocity = 0;
    }

    void To(float t) { target = t; }

    // Advances the spring to `nowMs`; returns the position. `moving` until settled.
    float Step(double nowMs, bool* moving = nullptr)
    {
        const double dt = lastMs > 0 ? std::clamp(nowMs - lastMs, 0.0, 100.0) : 0;
        lastMs = nowMs;
        if (dt > 0)
        {
            const double w0 = 2 * M_PI / std::max(response, 1e-4);
            const double zeta = std::clamp(damping, 0.0, 1.0);
            // Sub-step so a long frame stays stable.
            const int steps = std::max(1, int(std::ceil(dt / 8.0)));
            const double h = dt / steps / 1000.0;
            for (int i = 0; i < steps; ++i)
            {
                const double x = value - target;
                const double a = -w0 * w0 * x - 2.0 * zeta * w0 * velocity;
                velocity += static_cast<float>(a * h);
                value += static_cast<float>(velocity * h);
            }
            // A critically damped spring never quite reaches; snap when close and slow.
            if (std::abs(value - target) < 0.0005f && std::abs(velocity) < 0.01f)
            {
                value = target;
                velocity = 0;
            }
        }
        if (moving)
            *moving = !(value == target && velocity == 0.0f);
        return value;
    }
};

} // namespace motion
} // namespace atrium
