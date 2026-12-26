// Shared Apple Watch watch-face long-press motion model.
//
// One normalized progress p in [0, 1] drives every channel (scale, rise,
// opacity, slide). The progress is the exact closed-form damped spring from
// motion.h, so the trajectory is independent of frame rate and can be
// interrupted mid-flight with its velocity intact.
//
// Reference parameters (engineering values, not measured Apple constants):
//   damping ratio        zeta   = 0.82   (slight overshoot)
//   natural frequency    omega  = 18 rad/s  (response 0.349 s)
//   channel easing       E(p)   = 6p^5 - 15p^4 + 10p^3  (smootherstep)
#pragma once

#include "motion.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace wm {

// Honors the desktop's reduced-motion accessibility switch. When set, the
// carousel and studio jump to their end state without a spring.
inline bool reducedMotion() {
    static const bool on = [] {
        const char* e = std::getenv("WIN11WM_REDUCED_MOTION");
        if (!e || !e[0]) return false;
        return e[0] == '1' || e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y';
    }();
    return on;
}

// Surface-independent channel values. Each surface maps these to its own
// pixels or alpha; the motion itself stays identical on X11 and Wayland.
inline constexpr float kWatchScaleFrom = 0.94f;
inline constexpr float kWatchScaleTo = 1.00f;
inline constexpr float kWatchRisePx = 26.0f;
inline constexpr float kWatchPanelSlidePx = 16.0f;

struct WatchMotion {
    static constexpr double kZeta = 0.82;
    static constexpr double kOmegaN = 18.0;  // rad/s
    static constexpr double kFrequency = kOmegaN / (2.0 * motion::kPi);

    static double smootherstep(double p) {
        return p * p * p * (p * (p * 6.0 - 15.0) + 10.0);
    }

    motion::Spring spring;
    bool target = false;
    double progress = 0.0;

    WatchMotion() { spring.configure(kFrequency, kZeta); }

    // Start a fresh open from p = 0.
    void beginOpen() {
        target = true;
        progress = 0.0;
        spring.configure(kFrequency, kZeta);
        spring.adopt(0.0, true);
    }

    // Close keeps the current value and velocity, so a tap during the opening
    // spring reverses direction smoothly instead of restarting.
    void beginClose() { target = false; }

    bool settled() const { return spring.settled(target ? 1.0 : 0.0); }

    // Returns true while the progress changed this frame.
    bool step(double dtSec) {
        const double goal = target ? 1.0 : 0.0;
        if (reducedMotion()) {
            if (progress == goal) return false;
            progress = goal;
            spring.adopt(goal, true);
            return true;
        }
        if (spring.settled(goal)) {
            if (progress == goal) return false;
            progress = goal;
            return true;
        }
        spring.step(goal, dtSec);
        progress = spring.value;
        return true;
    }
};

// Channel mappings for a progress value produced by WatchMotion.
inline float watchEased(double p) { return float(WatchMotion::smootherstep(p)); }
inline float watchAlpha(double p) { return std::clamp(watchEased(p), 0.0f, 1.0f); }
inline float watchScale(double p) {
    return kWatchScaleFrom + (kWatchScaleTo - kWatchScaleFrom) * watchEased(p);
}
inline float watchRise(double p) { return kWatchRisePx * (1.0f - watchEased(p)); }
inline float watchPanelSlide(double p, float extentPx) {
    return (1.0f - watchAlpha(p)) * (extentPx + kWatchPanelSlidePx);
}

}  // namespace wm
