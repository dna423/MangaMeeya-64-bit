#pragma once

#include <cstdint>

namespace mm {

// 1. Lazy Dynamic XInput Gamepad (xinput1_4.dll -> xinput9_1_0.dll fallback, zero import-table cost)
//    - Scans empty slots only every 1.5s (or immediately on WM_DEVICECHANGE)
//    - Polls connected slot at ~16ms ONLY when window is focused
//    - Emits distinct physical button events so Thumbnail vs ImageView can map independently
struct GamepadEvents {
    bool connected = false;
    bool dpadUp = false;          // edge + repeat
    bool dpadDown = false;        // edge + repeat
    bool dpadLeft = false;        // edge + repeat
    bool dpadRight = false;       // edge + repeat
    bool dpadHeld = false;        // true while any D-Pad direction is held down (even between polls)
    uint8_t dpadRepeatMask = 0;   // bits: 1=Right, 2=Left, 4=Down, 8=Up when event is auto-repeat
    bool btnA = false;            // edge
    bool btnB = false;            // edge
    bool btnX = false;            // edge
    bool btnY = false;            // edge
    bool btnLB = false;           // edge + repeat
    bool btnRB = false;           // edge + repeat
    bool btnLBRepeat = false;     // true when btnLB fired as auto-repeat
    bool btnRBRepeat = false;     // true when btnRB fired as auto-repeat
    bool btnLT = false;           // edge
    bool btnRT = false;           // edge
    bool btnStart = false;        // edge
    bool btnBack = false;         // edge
    bool btnL3 = false;           // edge (left stick press)
    bool btnR3 = false;           // edge (right stick press)
    uint16_t buttonsHeldMask = 0; // raw XInput wButtons bitmask currently held down
    bool ltHeld = false;          // true while left trigger >= threshold
    bool rtHeld = false;          // true while right trigger >= threshold
    bool stickLeftStep = false;   // left stick X < -thresh (edge + repeat for page flip)
    bool stickRightStep = false;  // left stick X > +thresh (edge + repeat for page flip)
    double stickX = 0.0;          // Left analog [-1..1] with configurable deadzone & quadratic curve
    double stickY = 0.0;          // Left analog [-1..1] (positive = down)
    bool stickActive = false;     // True while stick is pushed beyond deadzone
    double rightStickX = 0.0;     // Right analog [-1..1] (always allows 2D diagonals for cursor movement)
    double rightStickY = 0.0;     // Right analog [-1..1] (positive = down)
    bool rightStickActive = false;// True while right stick is pushed beyond deadzone
};

class GamepadInput {
public:
    GamepadInput() = default;
    ~GamepadInput();
    GamepadInput(const GamepadInput&) = delete;
    GamepadInput& operator=(const GamepadInput&) = delete;

    void ForceRescan() { forceRescan_ = true; }
    bool IsConnected() const { return activeSlot_ >= 0; }
    void ResetState();
    GamepadEvents Poll(double nowSec, bool enabled, bool windowFocused,
                       double deadzone = 0.22, bool allowDiagonals = false,
                       bool stickXIsDigital = true);

    // Pure cardinal-lock helpers (used directly by Poll, exposed for unit tests)
    static uint16_t ApplyDpadLock(uint16_t buttons, uint16_t& lockedDpad, bool allowDiagonals);
    static void ApplyStickLock(double rawX, double rawY, double deadzone,
                               bool stickXIsDigital, bool allowDiagonals,
                               int& lockedAxis, double& outX, double& outY,
                               bool& allowDigitalX);
    // Pure radial blended-cubic curve for cursor control (0.12*norm + 0.88*norm^3, no sqrt(2) diagonal boost).
    static void ShapeRadialCursorStick(double rawX, double rawY, double deadzone,
                                       double& outX, double& outY);
    // Pure velocity stepper: snappy accel/reversal, smooth exponential coast on release/ease-back.
    static double StepAnalogVelocity(double curVel, double targetVel,
                                     double accelPxPerSec2, double frameDt,
                                     double releaseCoastTauSec = 0.11);

private:
    bool EnsureLoaded();

    using FnXInputGetState = unsigned long (__stdcall*)(unsigned long userIndex, void* state);
    void* dll_ = nullptr;
    FnXInputGetState fnGetState_ = nullptr;
    bool loadAttempted_ = false;

    int activeSlot_ = -1;
    bool forceRescan_ = true;
    double nextRescanSec_ = 0.0;
    double nextPollSec_ = 0.0;

    uint16_t prevButtons_ = 0;
    uint16_t lockedDpad_ = 0;
    int lockedStickAxis_ = 0; // 0 = none, 1 = X, 2 = Y
    bool prevLt_ = false;
    bool prevRt_ = false;
    // Repeat slots: 0=DpadR, 1=DpadL, 2=DpadD, 3=DpadU, 4=RB, 5=LB, 6=StickR, 7=StickL
    double holdStartSec_[8]{};
    double nextRepeatSec_[8]{};
    GamepadEvents cachedEvents_;
};

} // namespace mm
