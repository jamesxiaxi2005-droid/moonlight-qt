#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// Scales the relative mouse motion sent to the host and carries the fractional
// remainder between events.
//
// Why it exists: the host replays forwarded deltas through its own pointer
// acceleration curve and Pointer Speed setting, so a client whose Pointer
// Speed differs from the host's feels a different speed as soon as the session
// window has focus. Nothing in either side compensated for that, the client
// just sent SDL's deltas and the host injected them verbatim.
//
// Why the remainder: truncating a scaled delta drops whatever was left over.
// At 25% speed a delta of 1 becomes 0 every time and the pointer appears to
// stick; carrying the fraction lets the same stream of small moves add up to
// the right distance.
struct MouseSpeedScaler
{
    // Kept well inside the range the settings page offers, so a value arriving
    // from a hand-edited config cannot invert or freeze the pointer.
    static constexpr float MIN_SCALE = 0.1f;
    static constexpr float MAX_SCALE = 3.0f;

    float scale = 1.0f;
    float residualX = 0.0f;
    float residualY = 0.0f;

    void setScale(float value)
    {
        scale = std::isfinite(value) ? std::clamp(value, MIN_SCALE, MAX_SCALE) : 1.0f;
    }

    // Scales one motion event. Returns the deltas to send; both are zero only
    // when the input was zero or the scaled result has not yet reached a pixel.
    void apply(std::int32_t inX, std::int32_t inY, std::int32_t& outX, std::int32_t& outY)
    {
        if (scale == 1.0f) {
            // Unscaled: nothing to carry, and a stale remainder from an earlier
            // scale must not leak into this one.
            residualX = 0.0f;
            residualY = 0.0f;
            outX = inX;
            outY = inY;
            return;
        }
        if (inX == 0 && inY == 0) {
            // No motion: leave the carry alone so a later event still adds up.
            outX = 0;
            outY = 0;
            return;
        }

        const float scaledX = static_cast<float>(inX) * scale + residualX;
        const float scaledY = static_cast<float>(inY) * scale + residualY;
        // Truncation toward zero keeps the carried remainder in (-1, 1), which
        // is what makes a run of small moves accumulate instead of vanishing.
        outX = static_cast<std::int32_t>(scaledX);
        outY = static_cast<std::int32_t>(scaledY);
        residualX = scaledX - static_cast<float>(outX);
        residualY = scaledY - static_cast<float>(outY);
    }
};
