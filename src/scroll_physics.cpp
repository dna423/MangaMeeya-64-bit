#include "scroll_physics.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cmath>

namespace mm {

// 1. Exact MangaMeeya7 Kinematics (FUN_00495bd0 + FUN_004959e0)
ScrollTickResult SmoothScroller::AddDelta(double dx, double dy, double nowSec) {
    ScrollTickResult res;
    if (std::fabs(dx) < 1e-6 && std::fabs(dy) < 1e-6) {
        res.active = active_;
        return res;
    }

    if (!params_.smoothScroll) {
        Cancel();
        res.dx = dx;
        res.dy = dy;
        res.active = false;
        res.finished = true;
        return res;
    }

    if (!active_) {
        active_ = true;
        startTimeSec_ = nowSec;
        lastTickSec_ = nowSec;
        traveled_ = 0.0;
        targetX_ = dx;
        targetY_ = dy;
        doneX_ = 0.0;
        doneY_ = 0.0;
        res.active = true;
        return res;
    }

    // Match FUN_00495bd0 exactly:
    // - If reversing remaining direction on either axis, reset startTime & traveled.
    // - If same direction, preserve startTime & traveled and fold remaining delta so velocity ramps up!
    double remX = targetX_ - doneX_;
    double remY = targetY_ - doneY_;
    bool revX = (std::fabs(remX) > 1e-6 && std::fabs(dx) > 1e-6 && ((remX > 0.0) != (dx > 0.0)));
    bool revY = (std::fabs(remY) > 1e-6 && std::fabs(dy) > 1e-6 && ((remY > 0.0) != (dy > 0.0)));

    if (revX || revY) {
        startTimeSec_ = nowSec;
        lastTickSec_ = nowSec;
        traveled_ = 0.0;
        targetX_ = dx;
        targetY_ = dy;
        doneX_ = 0.0;
        doneY_ = 0.0;
    } else {
        targetX_ = remX + dx;
        targetY_ = remY + dy;
        doneX_ = 0.0;
        doneY_ = 0.0;
    }

    res.active = true;
    return res;
}

ScrollTickResult SmoothScroller::Tick(double nowSec) {
    ScrollTickResult res;
    if (!active_) return res;

    double dtTotal = std::max(0.0, nowSec - startTimeSec_);
    double frameDt = std::clamp(nowSec - lastTickSec_, 0.0, params_.maxFrameDtSec);
    lastTickSec_ = nowSec;

    // Analytic distance: s(t) = (v0 + 0.5 * a * t) * t
    // Matches FUN_004959e0: (((a * dt_ms) / 2000) + v0) * dt_ms / 1000
    double desired = (params_.initialSpeedPxPerSec + 0.5 * params_.accelPxPerSec2 * dtTotal) * dtTotal;
    double step = std::max(0.0, desired - traveled_);

    if (params_.maxSpeedPxPerSec > 0.0) {
        double maxStep = params_.maxSpeedPxPerSec * frameDt;
        if (step > maxStep) step = maxStep;
    }

    // Clamp step to remaining vector length so traveled_ never races far ahead of target.
    double remX = targetX_ - doneX_;
    double remY = targetY_ - doneY_;
    double remLen = std::hypot(remX, remY);
    if (remLen <= 1e-4) {
        active_ = false;
        res.finished = true;
        return res;
    }
    if (step > remLen) step = remLen;

    traveled_ += step;

    double sx = 0.0, sy = 0.0;
    if (std::fabs(remX) <= 1e-6) {
        sy = (remY >= 0.0) ? step : -step;
    } else if (std::fabs(remY) <= 1e-6) {
        sx = (remX >= 0.0) ? step : -step;
    } else {
        sx = step * (remX / remLen);
        sy = step * (remY / remLen);
    }

    // Anti-overshoot clamp per axis
    if ((remX >= 0.0 && sx > remX) || (remX < 0.0 && sx < remX)) sx = remX;
    if ((remY >= 0.0 && sy > remY) || (remY < 0.0 && sy < remY)) sy = remY;

    doneX_ += sx;
    doneY_ += sy;

    res.dx = sx;
    res.dy = sy;
    if (std::fabs(targetX_ - doneX_) <= 1e-4 && std::fabs(targetY_ - doneY_) <= 1e-4) {
        active_ = false;
        res.active = false;
        res.finished = true;
    } else {
        res.active = true;
    }
    return res;
}

void SmoothScroller::Cancel() {
    active_ = false;
    traveled_ = 0.0;
    targetX_ = targetY_ = 0.0;
    doneX_ = doneY_ = 0.0;
}

// 2. ScrollUnit Resolver
double ResolveScrollStepPx(int scrollUnit, double viewportSize, double contentSize, double speed) {
    switch (scrollUnit) {
        case 0: return (viewportSize * speed) / 100.0; // % of viewport (nPage)
        case 1: return (contentSize * speed) / 100.0;  // % of scaled image (nMax)
        case 2: return speed;                          // literal pixels
        default: return (viewportSize * speed) / 100.0;
    }
}

// 3. Optional Hold-to-Scroll State Machine
bool HoldScrollTracker::OnKeyDown(HoldDir dir, double nowSec, bool isAutoRepeat) {
    if (isAutoRepeat) return false;
    int idx = (int)dir;
    if (idx < 0 || idx >= 4) return false;
    if (!held_[idx]) {
        held_[idx] = true;
        downTimeSec_[idx] = nowSec;
        return true;
    }
    return false;
}

void HoldScrollTracker::OnKeyUp(HoldDir dir) {
    int idx = (int)dir;
    if (idx < 0 || idx >= 4) return;
    held_[idx] = false;
}

void HoldScrollTracker::ResetAll() {
    for (int i = 0; i < 4; i++) {
        held_[i] = false;
        downTimeSec_[i] = 0.0;
    }
}

bool HoldScrollTracker::IsAnyHeld() const {
    return held_[0] || held_[1] || held_[2] || held_[3];
}

HoldScrollDelta HoldScrollTracker::Tick(double nowSec, double frameDtSec, double delayMs, double holdSpeedPxPerSec) {
    HoldScrollDelta out;
    double dt = std::clamp(frameDtSec, 0.0, 0.05);
    double delaySec = std::max(0.0, delayMs / 1000.0);
    constexpr double kRampSec = 0.06;

    auto axisVel = [&](HoldDir dir) -> double {
        int i = (int)dir;
        if (!held_[i]) return 0.0;
        double heldFor = nowSec - downTimeSec_[i];
        if (heldFor < delaySec) return 0.0;
        double ramp = std::clamp((heldFor - delaySec) / kRampSec, 0.2, 1.0);
        return holdSpeedPxPerSec * ramp;
    };

    double vy = axisVel(HoldDir::Down) - axisVel(HoldDir::Up);
    double vx = axisVel(HoldDir::Right) - axisVel(HoldDir::Left);
    if (std::fabs(vx) > 1e-6 || std::fabs(vy) > 1e-6) {
        out.dx = vx * dt;
        out.dy = vy * dt;
        out.holding = true;
    }
    return out;
}

// 4. Monotonic QPC Clock
double GetMonotonicTimeSec() {
    static double s_invFreq = []() {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return (freq.QuadPart > 0) ? (1.0 / (double)freq.QuadPart) : (1.0 / 1000.0);
    }();
    LARGE_INTEGER cnt{};
    QueryPerformanceCounter(&cnt);
    return (double)cnt.QuadPart * s_invFreq;
}

} // namespace mm
