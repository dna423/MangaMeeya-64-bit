#include "gamepad.h"
#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>

namespace mm {

namespace {

#pragma pack(push, 1)
struct RawXInputGamepad {
    uint16_t wButtons;
    uint8_t bLeftTrigger;
    uint8_t bRightTrigger;
    int16_t sThumbLX;
    int16_t sThumbLY;
    int16_t sThumbRX;
    int16_t sThumbRY;
};

struct RawXInputState {
    uint32_t dwPacketNumber;
    RawXInputGamepad Gamepad;
};
#pragma pack(pop)

constexpr uint16_t kBtnDpadUp    = 0x0001u;
constexpr uint16_t kBtnDpadDown  = 0x0002u;
constexpr uint16_t kBtnDpadLeft  = 0x0004u;
constexpr uint16_t kBtnDpadRight = 0x0008u;
constexpr uint16_t kBtnStart     = 0x0010u;
constexpr uint16_t kBtnBack      = 0x0020u;
constexpr uint16_t kBtnLThumb    = 0x0040u;
constexpr uint16_t kBtnRThumb    = 0x0080u;
constexpr uint16_t kBtnLB        = 0x0100u;
constexpr uint16_t kBtnRB        = 0x0200u;
constexpr uint16_t kBtnA         = 0x1000u;
constexpr uint16_t kBtnB         = 0x2000u;
constexpr uint16_t kBtnX         = 0x4000u;
constexpr uint16_t kBtnY         = 0x8000u;

constexpr uint16_t kDpadMask = kBtnDpadUp | kBtnDpadDown | kBtnDpadLeft | kBtnDpadRight;
constexpr double kStickDigitalThresh = 0.55;
constexpr uint8_t kTriggerThresh = 128u;
constexpr double kPollIntervalSec = 0.008; // ~125Hz when active so 144Hz stick scrolling never skips frames
constexpr double kRescanIntervalSec = 1.5;
constexpr double kRepeatDelaySec = 0.34;
constexpr double kRepeatPeriodSec = 0.11;

} // namespace

uint16_t GamepadInput::ApplyDpadLock(uint16_t buttons, uint16_t& lockedDpad, bool allowDiagonals) {
    if (allowDiagonals) {
        lockedDpad = 0;
        return buttons;
    }
    uint16_t dpad = (uint16_t)(buttons & kDpadMask);
    if (dpad == 0) {
        lockedDpad = 0;
        return buttons;
    }
    // First pressed direction stays locked while held; simultaneous ties break vertical-first (Down, Up, Left, Right).
    if (lockedDpad == 0 || (dpad & lockedDpad) == 0) {
        if (dpad & kBtnDpadDown)       lockedDpad = kBtnDpadDown;
        else if (dpad & kBtnDpadUp)    lockedDpad = kBtnDpadUp;
        else if (dpad & kBtnDpadLeft)  lockedDpad = kBtnDpadLeft;
        else if (dpad & kBtnDpadRight) lockedDpad = kBtnDpadRight;
    }
    return (uint16_t)((buttons & ~kDpadMask) | lockedDpad);
}

void GamepadInput::ApplyStickLock(double rawX, double rawY, double deadzone,
                                  bool stickXIsDigital, bool allowDiagonals,
                                  int& lockedAxis, double& outX, double& outY,
                                  bool& allowDigitalX) {
    double dz = std::clamp(deadzone, 0.05, 0.55);
    auto shape = [dz](double v) -> double {
        v = std::clamp(v, -1.0, 1.0);
        double mag = std::fabs(v);
        if (mag <= dz) return 0.0;
        double norm = (mag - dz) / (1.0 - dz);
        double shaped = norm * norm;
        return (v < 0.0) ? -shaped : shaped;
    };
    double sx = shape(rawX);
    double sy = shape(rawY);
    if (allowDiagonals) {
        lockedAxis = 0;
        outX = sx;
        outY = sy;
        allowDigitalX = true;
        return;
    }
    bool xActive = stickXIsDigital ? (std::fabs(rawX) > kStickDigitalThresh) : (std::fabs(sx) > 0.001);
    bool yActive = (std::fabs(sy) > 0.001);
    if (!xActive && !yActive) {
        lockedAxis = 0;
    } else if (lockedAxis == 1 && xActive) {
        // Keep X locked
    } else if (lockedAxis == 2 && yActive) {
        // Keep Y locked
    } else if (xActive && yActive) {
        lockedAxis = (std::fabs(rawY) >= std::fabs(rawX)) ? 2 : 1;
    } else {
        lockedAxis = xActive ? 1 : 2;
    }

    if (lockedAxis == 1) {
        outX = sx;
        outY = 0.0;
        allowDigitalX = true;
    } else if (lockedAxis == 2) {
        outX = 0.0;
        outY = sy;
        allowDigitalX = false;
    } else {
        outX = sx;
        outY = sy;
        allowDigitalX = true;
    }
}

void GamepadInput::ShapeRadialCursorStick(double rawX, double rawY, double deadzone,
                                          double& outX, double& outY) {
    double dz = std::clamp(deadzone, 0.05, 0.55);
    double mag = std::hypot(rawX, rawY);
    if (mag <= dz) {
        outX = 0.0;
        outY = 0.0;
        return;
    }
    double norm = (std::min(1.0, mag) - dz) / (1.0 - dz);
    double shaped = 0.12 * norm + 0.88 * norm * norm * norm;
    outX = (rawX / mag) * shaped;
    outY = (rawY / mag) * shaped;
}

double GamepadInput::StepAnalogVelocity(double curVel, double targetVel,
                                        double accelPxPerSec2, double frameDt,
                                        double releaseCoastTauSec) {
    double dt = std::max(0.0, frameDt);
    double tau = std::max(0.025, releaseCoastTauSec);
    if (std::fabs(targetVel) < 1e-3) {
        double v = curVel * std::exp(-dt / tau);
        return (std::fabs(v) < 1.0) ? 0.0 : v;
    }
    bool reversing = (curVel > 0.0 && targetVel < 0.0) || (curVel < 0.0 && targetVel > 0.0);
    if (reversing || std::fabs(targetVel) >= std::fabs(curVel)) {
        double maxDv = std::max(100.0, accelPxPerSec2) * dt;
        if (curVel < targetVel) return std::min(targetVel, curVel + maxDv);
        return std::max(targetVel, curVel - maxDv);
    }
    double k = 1.0 - std::exp(-dt / tau);
    return curVel + (targetVel - curVel) * k;
}

GamepadInput::~GamepadInput() {
    if (dll_) {
        FreeLibrary((HMODULE)dll_);
        dll_ = nullptr;
    }
}

bool GamepadInput::EnsureLoaded() {
    if (loadAttempted_) return fnGetState_ != nullptr;
    loadAttempted_ = true;
    HMODULE h = LoadLibraryW(L"xinput1_4.dll");
    if (!h) h = LoadLibraryW(L"xinput9_1_0.dll");
    if (!h) {
        Log(LogLevel::Info, "GamepadInput: XInput DLL not available");
        return false;
    }
    auto fn = (FnXInputGetState)GetProcAddress(h, "XInputGetState");
    if (!fn) {
        FreeLibrary(h);
        return false;
    }
    dll_ = (void*)h;
    fnGetState_ = fn;
    Log(LogLevel::Info, "GamepadInput: loaded XInput dynamically");
    return true;
}

void GamepadInput::ResetState() {
    prevButtons_ = 0;
    lockedDpad_ = 0;
    lockedStickAxis_ = 0;
    prevLt_ = false;
    prevRt_ = false;
    cachedEvents_ = GamepadEvents{};
    for (int i = 0; i < 8; i++) {
        holdStartSec_[i] = 0.0;
        nextRepeatSec_[i] = 0.0;
    }
}

GamepadEvents GamepadInput::Poll(double nowSec, bool enabled, bool windowFocused,
                                 double deadzone, bool allowDiagonals,
                                 bool stickXIsDigital) {
    GamepadEvents ev;
    if (!enabled || !windowFocused) {
        ResetState();
        return ev;
    }
    if (!EnsureLoaded()) return ev;

    RawXInputState state{};
    if (activeSlot_ < 0) {
        if (!forceRescan_ && nowSec < nextRescanSec_) return ev;
        forceRescan_ = false;
        nextRescanSec_ = nowSec + kRescanIntervalSec;
        for (unsigned long i = 0; i < 4; i++) {
            if (fnGetState_(i, &state) == ERROR_SUCCESS) {
                activeSlot_ = (int)i;
                nextPollSec_ = nowSec + kPollIntervalSec;
                LogFmt(LogLevel::Info, "GamepadInput: controller connected on slot %lu", i);
                break;
            }
        }
        if (activeSlot_ < 0) return ev;
    } else {
        if (nowSec < nextPollSec_) {
            // Return continuous analog state without re-firing discrete edges between polls
            GamepadEvents held;
            held.connected = true;
            held.stickX = cachedEvents_.stickX;
            held.stickY = cachedEvents_.stickY;
            held.stickActive = cachedEvents_.stickActive;
            held.rightStickX = cachedEvents_.rightStickX;
            held.rightStickY = cachedEvents_.rightStickY;
            held.rightStickActive = cachedEvents_.rightStickActive;
            held.buttonsHeldMask = cachedEvents_.buttonsHeldMask;
            held.ltHeld = cachedEvents_.ltHeld;
            held.rtHeld = cachedEvents_.rtHeld;
            held.dpadHeld = cachedEvents_.dpadHeld;
            return held;
        }
        nextPollSec_ = nowSec + kPollIntervalSec;
        if (fnGetState_((unsigned long)activeSlot_, &state) != ERROR_SUCCESS) {
            LogFmt(LogLevel::Info, "GamepadInput: controller disconnected on slot %d", activeSlot_);
            activeSlot_ = -1;
            ResetState();
            nextRescanSec_ = nowSec + kRescanIntervalSec;
            return ev;
        }
    }

    ev.connected = true;
    const auto& g = state.Gamepad;
    uint16_t b = g.wButtons;
    uint16_t pressed = (uint16_t)(b & ~prevButtons_);
    bool lt = (g.bLeftTrigger >= kTriggerThresh);
    bool rt = (g.bRightTrigger >= kTriggerThresh);

    auto fireRepeat = [&](int idx, bool isDown, bool* outIsRepeat = nullptr) -> bool {
        if (!isDown) {
            holdStartSec_[idx] = 0.0;
            nextRepeatSec_[idx] = 0.0;
            if (outIsRepeat) *outIsRepeat = false;
            return false;
        }
        if (holdStartSec_[idx] <= 0.0) {
            holdStartSec_[idx] = nowSec;
            nextRepeatSec_[idx] = nowSec + kRepeatDelaySec;
            if (outIsRepeat) *outIsRepeat = false;
            return true;
        }
        if (nowSec >= nextRepeatSec_[idx]) {
            nextRepeatSec_[idx] = nowSec + kRepeatPeriodSec;
            if (outIsRepeat) *outIsRepeat = true;
            return true;
        }
        if (outIsRepeat) *outIsRepeat = false;
        return false;
    };

    bool rR = false, rL = false, rD = false, rU = false;
    uint16_t effB = ApplyDpadLock(b, lockedDpad_, allowDiagonals);
    ev.dpadHeld  = (effB & kDpadMask) != 0;
    ev.dpadRight = fireRepeat(0, (effB & kBtnDpadRight) != 0, &rR);
    ev.dpadLeft  = fireRepeat(1, (effB & kBtnDpadLeft) != 0, &rL);
    ev.dpadDown  = fireRepeat(2, (effB & kBtnDpadDown) != 0, &rD);
    ev.dpadUp    = fireRepeat(3, (effB & kBtnDpadUp) != 0, &rU);
    ev.dpadRepeatMask = (uint8_t)((rR ? 1 : 0) | (rL ? 2 : 0) | (rD ? 4 : 0) | (rU ? 8 : 0));
    ev.btnRB     = fireRepeat(4, (b & kBtnRB) != 0, &ev.btnRBRepeat);
    ev.btnLB     = fireRepeat(5, (b & kBtnLB) != 0, &ev.btnLBRepeat);

    ev.btnA     = (pressed & kBtnA) != 0;
    ev.btnB     = (pressed & kBtnB) != 0;
    ev.btnX     = (pressed & kBtnX) != 0;
    ev.btnY     = (pressed & kBtnY) != 0;
    ev.btnStart = (pressed & kBtnStart) != 0;
    ev.btnBack  = (pressed & kBtnBack) != 0;
    ev.btnL3    = (pressed & kBtnLThumb) != 0;
    ev.btnR3    = (pressed & kBtnRThumb) != 0;
    ev.btnRT    = (rt && !prevRt_);
    ev.btnLT    = (lt && !prevLt_);
    ev.buttonsHeldMask = b;
    ev.ltHeld   = lt;
    ev.rtHeld   = rt;

    double rawX = (double)g.sThumbLX / 32767.0;
    double rawY = -(double)g.sThumbLY / 32767.0;
    bool allowDigitalX = true;
    ApplyStickLock(rawX, rawY, deadzone, stickXIsDigital, allowDiagonals,
                   lockedStickAxis_, ev.stickX, ev.stickY, allowDigitalX);
    ev.stickActive = (std::fabs(ev.stickX) > 0.001 || std::fabs(ev.stickY) > 0.001);

    // Distinct edge+repeat page flips for left stick horizontal (> 0.55 raw magnitude)
    ev.stickRightStep = fireRepeat(6, allowDigitalX && rawX > kStickDigitalThresh);
    ev.stickLeftStep  = fireRepeat(7, allowDigitalX && rawX < -kStickDigitalThresh);

    // Right analog stick (radial blended-cubic curve for precise 2D cursor control)
    double rawRX = (double)g.sThumbRX / 32767.0;
    double rawRY = -(double)g.sThumbRY / 32767.0;
    ShapeRadialCursorStick(rawRX, rawRY, deadzone, ev.rightStickX, ev.rightStickY);
    ev.rightStickActive = (std::fabs(ev.rightStickX) > 0.001 || std::fabs(ev.rightStickY) > 0.001);

    prevButtons_ = b;
    prevLt_ = lt;
    prevRt_ = rt;
    cachedEvents_ = ev;
    return ev;
}

} // namespace mm
