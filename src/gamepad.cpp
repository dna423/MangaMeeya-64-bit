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
constexpr uint16_t kBtnLB        = 0x0100u;
constexpr uint16_t kBtnRB        = 0x0200u;
constexpr uint16_t kBtnA         = 0x1000u;
constexpr uint16_t kBtnB         = 0x2000u;
constexpr uint16_t kBtnX         = 0x4000u;
constexpr uint16_t kBtnY         = 0x8000u;

constexpr uint8_t kTriggerThresh = 128u;
constexpr double kPollIntervalSec = 0.008; // ~125Hz when active so 144Hz stick scrolling never skips frames
constexpr double kRescanIntervalSec = 1.5;
constexpr double kRepeatDelaySec = 0.34;
constexpr double kRepeatPeriodSec = 0.11;

double ShapeStick(int16_t raw, double deadzone) {
    double dz = std::clamp(deadzone, 0.05, 0.55);
    double v = std::clamp((double)raw / 32767.0, -1.0, 1.0);
    double mag = std::fabs(v);
    if (mag <= dz) return 0.0;
    double norm = (mag - dz) / (1.0 - dz);
    double shaped = norm * norm;
    return (v < 0.0) ? -shaped : shaped;
}

} // namespace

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
    prevLt_ = false;
    prevRt_ = false;
    cachedEvents_ = GamepadEvents{};
    for (int i = 0; i < 8; i++) {
        holdStartSec_[i] = 0.0;
        nextRepeatSec_[i] = 0.0;
    }
}

GamepadEvents GamepadInput::Poll(double nowSec, bool enabled, bool windowFocused, double deadzone) {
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

    auto fireRepeat = [&](int idx, bool isDown) -> bool {
        if (!isDown) {
            holdStartSec_[idx] = 0.0;
            nextRepeatSec_[idx] = 0.0;
            return false;
        }
        if (holdStartSec_[idx] <= 0.0) {
            holdStartSec_[idx] = nowSec;
            nextRepeatSec_[idx] = nowSec + kRepeatDelaySec;
            return true;
        }
        if (nowSec >= nextRepeatSec_[idx]) {
            nextRepeatSec_[idx] = nowSec + kRepeatPeriodSec;
            return true;
        }
        return false;
    };

    ev.dpadRight = fireRepeat(0, (b & kBtnDpadRight) != 0);
    ev.dpadLeft  = fireRepeat(1, (b & kBtnDpadLeft) != 0);
    ev.dpadDown  = fireRepeat(2, (b & kBtnDpadDown) != 0);
    ev.dpadUp    = fireRepeat(3, (b & kBtnDpadUp) != 0);
    ev.btnRB     = fireRepeat(4, (b & kBtnRB) != 0);
    ev.btnLB     = fireRepeat(5, (b & kBtnLB) != 0);

    ev.btnA     = (pressed & kBtnA) != 0;
    ev.btnB     = (pressed & kBtnB) != 0;
    ev.btnX     = (pressed & kBtnX) != 0;
    ev.btnY     = (pressed & kBtnY) != 0;
    ev.btnStart = (pressed & kBtnStart) != 0;
    ev.btnBack  = (pressed & kBtnBack) != 0;
    ev.btnRT    = (rt && !prevRt_);
    ev.btnLT    = (lt && !prevLt_);

    ev.stickX = ShapeStick(g.sThumbLX, deadzone);
    ev.stickY = -ShapeStick(g.sThumbLY, deadzone);
    ev.stickActive = (std::fabs(ev.stickX) > 0.001 || std::fabs(ev.stickY) > 0.001);

    // Distinct edge+repeat page flips for left stick horizontal (> 0.55 raw magnitude)
    double rawX = (double)g.sThumbLX / 32767.0;
    ev.stickRightStep = fireRepeat(6, rawX > 0.55);
    ev.stickLeftStep  = fireRepeat(7, rawX < -0.55);

    prevButtons_ = b;
    prevLt_ = lt;
    prevRt_ = rt;
    cachedEvents_ = ev;
    return ev;
}

} // namespace mm
