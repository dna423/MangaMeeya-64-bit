#include "scroll_physics.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cmath>

namespace mm {

// 1. Scroll Physics (Exact MangaMeeya7 FUN_00495bd0/9e0 + SmoothDamped anti-stutter mode)
ScrollTickResult SmoothScroller::AddDelta(double dx, double dy, double nowSec, bool isKeyRepeat,
                                          bool allowRepeatBuffer, double maxRemMag) {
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

    if (params_.curveMode == ScrollCurveMode::SmoothDamped) {
        double remX = active_ ? (targetX_ - doneX_) : 0.0;
        double remY = active_ ? (targetY_ - doneY_) : 0.0;
        bool revX = (std::fabs(remX) > 1e-6 && std::fabs(dx) > 1e-6 && ((remX > 0.0) != (dx > 0.0)));
        bool revY = (std::fabs(remY) > 1e-6 && std::fabs(dy) > 1e-6 && ((remY > 0.0) != (dy > 0.0)));
        if (revX || revY) {
            remX = 0.0;
            remY = 0.0;
            vel_ = 0.0;
            holdActive_ = false;
            coasting_ = false;
            lastRepeatTimeSec_ = -1.0;
        }
        coasting_ = false;
        lastMaxRemMag_ = maxRemMag;

        double mag = std::hypot(dx, dy);
        if (isKeyRepeat && allowRepeatBuffer && mag > 1e-6) {
            if (lastRepeatTimeSec_ >= 0.0) {
                double rdt = nowSec - lastRepeatTimeSec_;
                if (rdt >= 0.015 && rdt <= 0.12) {
                    repDtEmaSec_ = repDtEmaSec_ * 0.7 + rdt * 0.3;
                }
            }
            lastRepeatTimeSec_ = nowSec;
            lastRepeatStep_ = mag;
            double supplyV = mag / std::max(0.015, repDtEmaSec_);
            holdCapPxPerSec_ = (params_.maxSpeedPxPerSec > 0.0)
                ? std::min(params_.maxSpeedPxPerSec, supplyV)
                : supplyV;
            holdExpireSec_ = nowSec + repDtEmaSec_ * 2.5;
            holdActive_ = true;

            // Maintain ~1.5x repeat step buffered (capped to maxRemMag so target never overshoots bounds!).
            double desiredRem = mag * 1.5;
            if (maxRemMag >= 0.0) desiredRem = std::min(desiredRem, maxRemMag);
            double curRemLen = std::hypot(remX, remY);
            if (curRemLen < desiredRem && mag > 1e-6) {
                double scale = desiredRem / mag;
                targetX_ = dx * scale;
                targetY_ = dy * scale;
            } else {
                targetX_ = remX;
                targetY_ = remY;
            }
            doneX_ = 0.0;
            doneY_ = 0.0;
        } else {
            holdActive_ = false;
            lastRepeatTimeSec_ = -1.0;
            targetX_ = remX + dx;
            targetY_ = remY + dy;
            doneX_ = 0.0;
            doneY_ = 0.0;
        }

        if (!active_) {
            startTimeSec_ = nowSec;
            lastTickSec_ = nowSec;
            traveled_ = 0.0;
            vel_ = params_.initialSpeedPxPerSec;
            active_ = true;
        }
        res.active = true;
        return res;
    }

    if (!active_) {
        active_ = true;
        double mag = std::hypot(dx, dy);
        double dirX = (mag > 1e-6) ? (dx / mag) : 0.0;
        double dirY = (mag > 1e-6) ? (dy / mag) : 0.0;
        bool sameDir = (dirX * lastDirX_ + dirY * lastDirY_) > 0.7;
        double gapSec = (lastFinishTimeSec_ >= 0.0) ? (nowSec - lastFinishTimeSec_) : 999.0;

        if (sameDir && gapSec >= 0.0 && gapSec <= 0.12 && params_.accelPxPerSec2 > 1.0 && lastSpeedPxPerSec_ > 1.0) {
            // Resume velocity seamlessly instead of snapping to 0 on every caught-up key repeat!
            double carryV = std::max(params_.initialSpeedPxPerSec, lastSpeedPxPerSec_ * (1.0 - gapSec * 2.0));
            if (params_.maxSpeedPxPerSec > 0.0) carryV = std::min(carryV, params_.maxSpeedPxPerSec);
            double tEq = std::max(0.0, (carryV - params_.initialSpeedPxPerSec) / params_.accelPxPerSec2);
            startTimeSec_ = nowSec - tEq;
            lastTickSec_ = nowSec;
            traveled_ = (params_.initialSpeedPxPerSec + 0.5 * params_.accelPxPerSec2 * tEq) * tEq;
        } else {
            startTimeSec_ = nowSec;
            lastTickSec_ = nowSec;
            traveled_ = 0.0;
            lastSpeedPxPerSec_ = 0.0;
        }
        lastDirX_ = dirX;
        lastDirY_ = dirY;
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

    if (params_.curveMode == ScrollCurveMode::SmoothDamped) {
        double remX = targetX_ - doneX_;
        double remY = targetY_ - doneY_;
        double remLen = std::hypot(remX, remY);
        if (remLen <= 0.25) {
            if (remLen > 1e-6) {
                res.dx = remX;
                res.dy = remY;
            }
            doneX_ = targetX_;
            doneY_ = targetY_;
            vel_ = 0.0;
            holdActive_ = false;
            coasting_ = false;
            lastMaxRemMag_ = -1.0;
            active_ = false;
            res.active = false;
            res.finished = true;
            return res;
        }
        if (frameDt <= 0.0) {
            res.active = true;
            return res;
        }

        if (holdActive_ && nowSec > holdExpireSec_) {
            holdActive_ = false;
        }
        double targetV = 0.0;
        if (holdActive_) {
            targetV = (remLen < 1.0) ? 0.0 : holdCapPxPerSec_;
        } else {
            double tau = coasting_
                ? std::max(0.025, params_.holdReleaseCoastTauSec)
                : std::max(0.025, params_.dampTauSec);
            targetV = remLen / tau;
            if (params_.maxSpeedPxPerSec > 0.0) {
                targetV = std::min(targetV, params_.maxSpeedPxPerSec);
            }
        }
        double maxDv = std::max(500.0, params_.accelPxPerSec2) * frameDt;
        if (targetV > vel_) {
            vel_ = std::min(targetV, vel_ + maxDv);
        } else {
            vel_ = targetV;
        }
        double step = std::min(remLen, vel_ * frameDt);
        traveled_ += step;
        if (lastMaxRemMag_ >= 0.0) {
            lastMaxRemMag_ = std::max(0.0, lastMaxRemMag_ - step);
        }

        double sx = 0.0, sy = 0.0;
        if (std::fabs(remX) <= 1e-6) {
            sy = (remY >= 0.0) ? step : -step;
        } else if (std::fabs(remY) <= 1e-6) {
            sx = (remX >= 0.0) ? step : -step;
        } else {
            sx = step * (remX / remLen);
            sy = step * (remY / remLen);
        }
        if ((remX >= 0.0 && sx > remX) || (remX < 0.0 && sx < remX)) sx = remX;
        if ((remY >= 0.0 && sy > remY) || (remY < 0.0 && sy < remY)) sy = remY;
        doneX_ += sx;
        doneY_ += sy;
        res.dx = sx;
        res.dy = sy;
        if (std::hypot(targetX_ - doneX_, targetY_ - doneY_) <= 0.25) {
            vel_ = 0.0;
            holdActive_ = false;
            coasting_ = false;
            lastMaxRemMag_ = -1.0;
            active_ = false;
            res.active = false;
            res.finished = true;
        } else {
            res.active = true;
        }
        return res;
    }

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
        double curV = params_.initialSpeedPxPerSec + params_.accelPxPerSec2 * dtTotal;
        if (params_.maxSpeedPxPerSec > 0.0) curV = std::min(curV, params_.maxSpeedPxPerSec);
        lastFinishTimeSec_ = nowSec;
        lastSpeedPxPerSec_ = curV;
        active_ = false;
        res.active = false;
        res.finished = true;
    } else {
        res.active = true;
    }
    return res;
}

void SmoothScroller::NotifyKeyUp() {
    if (params_.curveMode != ScrollCurveMode::SmoothDamped || !holdActive_) return;
    holdActive_ = false;
    lastRepeatTimeSec_ = -1.0;
    if (!active_) return;
    double remX = targetX_ - doneX_;
    double remY = targetY_ - doneY_;
    double remLen = std::hypot(remX, remY);
    if (remLen <= 1e-6) return;
    double coastTau = std::max(0.025, params_.holdReleaseCoastTauSec);
    // Match release speed (targetV = vel_*tau / tau = vel_) for zero-jerk exponential settle.
    double desiredCoast = std::max(remLen, vel_ * coastTau);
    if (lastMaxRemMag_ >= 0.0) {
        desiredCoast = std::min(desiredCoast, std::max(remLen, lastMaxRemMag_));
    }
    if (desiredCoast > remLen) {
        double scale = desiredCoast / remLen;
        targetX_ = remX * scale;
        targetY_ = remY * scale;
        doneX_ = 0.0;
        doneY_ = 0.0;
    }
    coasting_ = true;
}

void SmoothScroller::Cancel() {
    active_ = false;
    traveled_ = 0.0;
    targetX_ = targetY_ = 0.0;
    doneX_ = doneY_ = 0.0;
    lastFinishTimeSec_ = -1.0;
    lastSpeedPxPerSec_ = 0.0;
    lastDirX_ = 0.0;
    lastDirY_ = 0.0;
    vel_ = 0.0;
    holdActive_ = false;
    coasting_ = false;
    holdCapPxPerSec_ = 0.0;
    holdExpireSec_ = -1.0;
    lastRepeatTimeSec_ = -1.0;
    lastMaxRemMag_ = -1.0;
    repDtEmaSec_ = std::max(0.015, params_.initialRepeatDtSec);
    lastRepeatStep_ = 0.0;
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
        double ramp = std::clamp((heldFor - delaySec) / kRampSec, 0.0, 1.0);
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
