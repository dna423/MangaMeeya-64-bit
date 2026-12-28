#pragma once

#include <cstdint>

namespace mm {

// 1. Exact MangaMeeya7 Smooth-Scroll Physics (FUN_00495bd0 + FUN_004959e0)
struct ScrollPhysicsParams {
    bool smoothScroll = true;
    double initialSpeedPxPerSec = 0.0;    // SmoothScrollSpeed = 0
    double accelPxPerSec2 = 30000.0;      // SmoothScrollAccel = 30000
    double maxSpeedPxPerSec = 30000.0;    // 120px / 4ms w/ timeBeginPeriod(1); 0 = uncapped
    double maxFrameDtSec = 0.05;          // Prevents window-drag teleport
};

struct ScrollTickResult {
    double dx = 0.0;
    double dy = 0.0;
    bool active = false;
    bool finished = false;
};

class SmoothScroller {
public:
    void SetParams(const ScrollPhysicsParams& p) { params_ = p; }
    const ScrollPhysicsParams& Params() const { return params_; }

    // Queues a scroll delta (already clamped against scroll bounds by caller).
    // Returns immediate delta if smoothScroll is disabled.
    ScrollTickResult AddDelta(double dx, double dy, double nowSec);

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
