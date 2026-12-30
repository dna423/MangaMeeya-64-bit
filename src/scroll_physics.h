#pragma once

#include <algorithm>
#include <cstdint>

namespace mm {

// 1. Scroll Physics (Exact MangaMeeya7 FUN_00495bd0/9e0 + SmoothDamped anti-stutter mode)
enum class ScrollCurveMode : uint8_t {
    MangaMeeyaExact = 0, // Exact FUN_00495bd0 + FUN_004959e0 analytic curve
    SmoothDamped = 1,    // Velocity-continuous damped glide + rate-matched key-repeat pacing
};

struct ScrollPhysicsParams {
    bool smoothScroll = true;
    ScrollCurveMode curveMode = ScrollCurveMode::MangaMeeyaExact;
    double initialSpeedPxPerSec = 0.0;    // SmoothScrollSpeed = 0
    double accelPxPerSec2 = 30000.0;      // SmoothScrollAccel = 30000
    double maxSpeedPxPerSec = 30000.0;    // 0 = uncapped
    double maxFrameDtSec = 0.05;          // Prevents window-drag teleport
    double dampTauSec = 0.068;            // Exponential ease-out time constant for SmoothDamped
    double holdReleaseCoastTauSec = 0.11; // Bounded exponential coast tau when releasing held key-repeat scroll
    double initialRepeatDtSec = 0.042;    // Expected repeat interval (0.042s keyboard, 0.11s gamepad D-Pad)
};

struct ScrollTickResult {
    double dx = 0.0;
    double dy = 0.0;
    bool active = false;
    bool finished = false;
};

class SmoothScroller {
public:
    void SetParams(const ScrollPhysicsParams& p) {
        params_ = p;
        if (!active_) repDtEmaSec_ = std::max(0.015, p.initialRepeatDtSec);
    }
    const ScrollPhysicsParams& Params() const { return params_; }

    // Queues a scroll delta (already clamped against scroll bounds by caller).
    // Returns immediate delta if smoothScroll is disabled.
    // Set isKeyRepeat=true for WM_KEYDOWN auto-repeats (bit 30) to pace smoothly without starvation.
    // Set allowRepeatBuffer=false when the delta was clamped against a scroll bound so 1.5x buffering never overshoots.
    // maxRemMag (>= 0) further caps the 1.5x repeat buffer so scrollPos + remaining never exceeds the bound.
    ScrollTickResult AddDelta(double dx, double dy, double nowSec, bool isKeyRepeat = false,
                              bool allowRepeatBuffer = true, double maxRemMag = -1.0);

    // Call on WM_KEYUP to switch from key-repeat pacing into full damped ease-out without chopping remaining distance.
    void NotifyKeyUp();

    // Advances physics to nowSec. Returns pixel delta to apply this frame.
    ScrollTickResult Tick(double nowSec);

    void Cancel();
    bool IsActive() const { return active_; }
    double RemainingX() const { return active_ ? (targetX_ - doneX_) : 0.0; }
    double RemainingY() const { return active_ ? (targetY_ - doneY_) : 0.0; }
    double TraveledDist() const { return traveled_; }

private:
    ScrollPhysicsParams params_;
    bool active_ = false;
    double startTimeSec_ = 0.0;
    double lastTickSec_ = 0.0;
    double traveled_ = 0.0;
    double targetX_ = 0.0;
    double targetY_ = 0.0;
    double doneX_ = 0.0;
    double doneY_ = 0.0;
    // Momentum carryover for MangaMeeyaExact mode
    double lastFinishTimeSec_ = -1.0;
    double lastSpeedPxPerSec_ = 0.0;
    double lastDirX_ = 0.0;
    double lastDirY_ = 0.0;
    // State for SmoothDamped mode (velocity-continuous glide + key-repeat supply-rate pacing)
    double vel_ = 0.0;
    bool holdActive_ = false;
    bool coasting_ = false;
    double holdCapPxPerSec_ = 0.0;
    double holdExpireSec_ = -1.0;
    double lastRepeatTimeSec_ = -1.0;
    double lastMaxRemMag_ = -1.0;
    double repDtEmaSec_ = 0.042;
    double lastRepeatStep_ = 0.0;
};

// 2. ScrollUnit Resolver (verified against SCROLLINFO offsets in FUN_004a8ef0 / FUN_00473f60)
double ResolveScrollStepPx(int scrollUnit, double viewportSize, double contentSize, double speed);

// 3. Optional Hold-to-Scroll State Machine (disabled by default via config holdToScrollEnabled=0)
enum class HoldDir : int { Up = 0, Down = 1, Left = 2, Right = 3 };

struct HoldScrollDelta {
    double dx = 0.0;
    double dy = 0.0;
    bool holding = false;
};

class HoldScrollTracker {
public:
    // Call on WM_KEYDOWN. Returns true ONLY for initial press (ignores lParam bit 30 auto-repeats).
    bool OnKeyDown(HoldDir dir, double nowSec, bool isAutoRepeat);
    void OnKeyUp(HoldDir dir);
    // Call on WM_KILLFOCUS / WM_ACTIVATE(WA_INACTIVE) to prevent stuck scrolling.
    void ResetAll();
    bool IsAnyHeld() const;

    HoldScrollDelta Tick(double nowSec, double frameDtSec, double delayMs, double holdSpeedPxPerSec);

private:
    bool held_[4]{};
    double downTimeSec_[4]{};
};

// 4. Monotonic High-Resolution Clock (QueryPerformanceCounter)
double GetMonotonicTimeSec();

} // namespace mm
