#include "config.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace mm {

// 1. INI Parsing Helpers
namespace {

std::string Trim(std::string s) {
    auto isWs = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && isWs((unsigned char)s.front())) s.erase(s.begin());
    while (!s.empty() && isWs((unsigned char)s.back())) s.pop_back();
    return s;
}

bool ParseInt(const std::string& v, int& out) {
    if (v.empty()) return false;
    char* end = nullptr;
    long val = std::strtol(v.c_str(), &end, 10);
    if (end == v.c_str()) return false;
    out = (int)val;
    return true;
}

bool ParseDouble(const std::string& v, double& out) {
    if (v.empty()) return false;
    char* end = nullptr;
    double val = std::strtod(v.c_str(), &end);
    if (end == v.c_str()) return false;
    out = val;
    return true;
}

bool ReadFileUtf8(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(ToWin32LongPath(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (8LL * 1024 * 1024)) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD total = 0;
    while (total < out.size()) {
        DWORD chunk = 0;
        if (!ReadFile(h, out.data() + total, (DWORD)(out.size() - total), &chunk, nullptr) || chunk == 0) {
            CloseHandle(h);
            return false;
        }
        total += chunk;
    }
    CloseHandle(h);
    // Strip optional UTF-8 BOM
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF &&
        (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF) {
        out.erase(0, 3);
    }
    return true;
}

} // namespace

void ClampConfig(AppConfig& c) {
    c.scaleMode = std::clamp(c.scaleMode, 0, 2);
    c.origin = std::clamp(c.origin, 0, 1);
    c.viewingPosition = std::clamp(c.viewingPosition, 0, 6);
    c.centering = std::clamp(c.centering, 0, 1);
    c.autoRead = std::clamp(c.autoRead, 0, 1);
    c.continuousBrowsing = std::clamp(c.continuousBrowsing, 0, 1);
    c.linearLightLanczos = std::clamp(c.linearLightLanczos, 0, 1);
    c.antiRinging = std::clamp(c.antiRinging, 0.0f, 1.0f);
    c.showOsd = std::clamp(c.showOsd, 0, 1);
    c.osdFontSize = std::clamp(c.osdFontSize, 11, 36);
    c.scrubBarEdge = std::clamp(c.scrubBarEdge, 0, 3);
    c.imageSidebarMode = std::clamp(c.imageSidebarMode, 0, 2);
    c.twoPageMode = std::clamp(c.twoPageMode, 0, 1);
    c.twoPageRtl = std::clamp(c.twoPageRtl, 0, 1);
    c.twoPageCoverSingle = std::clamp(c.twoPageCoverSingle, 0, 1);
    c.twoPageGapPx = std::clamp(c.twoPageGapPx, 0, 64);
    c.lensSizePx = std::clamp(c.lensSizePx, 80, 600);
    c.lensZoom = std::clamp(c.lensZoom, 1.2f, 8.0f);
    c.pageJumpCount = std::clamp(c.pageJumpCount, 1, 500);
    c.winW = std::clamp(c.winW, 320, 16384);
    c.winH = std::clamp(c.winH, 240, 16384);
    c.winMaximized = std::clamp(c.winMaximized, 0, 1);
    c.allowMultiInstance = std::clamp(c.allowMultiInstance, 0, 1);
    c.scrollUnit = std::clamp(c.scrollUnit, 0, 2);
    c.keyBoardHScrollSpeed = std::clamp(c.keyBoardHScrollSpeed, 1, 10000);
    c.keyBoardVScrollSpeed = std::clamp(c.keyBoardVScrollSpeed, 1, 10000);
    c.mouseWheelHScrollSpeed = std::clamp(c.mouseWheelHScrollSpeed, 1, 10000);
    c.mouseWheelVScrollSpeed = std::clamp(c.mouseWheelVScrollSpeed, 1, 10000);
    c.smoothScrollAccel = std::max(100.0, c.smoothScrollAccel);
    c.smoothScrollSpeed = std::max(0.0, c.smoothScrollSpeed);
    c.maxSpeedPxPerSec = std::max(0.0, c.maxSpeedPxPerSec);
    c.holdToScrollEnabled = std::clamp(c.holdToScrollEnabled, 0, 1);
    c.holdDelayMs = std::clamp(c.holdDelayMs, 0, 2000);
    c.mangaHoldSpeedPxPerSec = std::max(100.0, c.mangaHoldSpeedPxPerSec);
    c.webtoonFitWidthPct = std::clamp(c.webtoonFitWidthPct, 25, 100);
    c.wtScrollUnit = std::clamp(c.wtScrollUnit, 0, 2);
    c.webtoonScrollStepPct = std::clamp(c.webtoonScrollStepPct, 1, c.wtScrollUnit == 2 ? 10000 : 500);
    c.webtoonWheelStepPct = std::clamp(c.webtoonWheelStepPct, 1, c.wtScrollUnit == 2 ? 10000 : 500);
    c.webtoonHoldSpeedPxPerSec = std::max(100.0, c.webtoonHoldSpeedPxPerSec);
    c.webtoonGapPx = std::clamp(c.webtoonGapPx, 0, 200);
    c.wtSmoothScroll = std::clamp(c.wtSmoothScroll, 0, 1);
    c.wtSmoothScrollAccel = std::max(100.0, c.wtSmoothScrollAccel);
    c.wtMaxSpeedPxPerSec = std::max(0.0, c.wtMaxSpeedPxPerSec);
    c.wtKeyBoardHScrollSpeed = std::clamp(c.wtKeyBoardHScrollSpeed, 1, c.wtScrollUnit == 2 ? 10000 : 500);
    c.wtHoldToScrollEnabled = std::clamp(c.wtHoldToScrollEnabled, 0, 1);
    c.wtHoldDelayMs = std::clamp(c.wtHoldDelayMs, 0, 2000);
    c.gestureThresholdPx = std::clamp(c.gestureThresholdPx, 10, 200);
    c.gamepadEnabled = std::clamp(c.gamepadEnabled, 0, 1);
    c.padStickMaxSpeed = std::clamp(c.padStickMaxSpeed, 50.0, 20000.0);
    c.padStickAccel = std::clamp(c.padStickAccel, 100.0, 100000.0);
    c.padRightStickSpeed = std::clamp(c.padRightStickSpeed, 200.0, 2500.0);
    c.padStickDeadzone = std::clamp(c.padStickDeadzone, 0.05, 0.55);
    c.padStickXMode = std::clamp(c.padStickXMode, 0, 1);
    c.padAllowDiagonals = std::clamp(c.padAllowDiagonals, 0, 1);
    c.padDpadScrollPct = std::clamp(c.padDpadScrollPct, 1, 200);
    c.padDpadAccel = std::clamp(c.padDpadAccel, 100.0, 100000.0);
    c.padDpadMaxSpeed = std::clamp(c.padDpadMaxSpeed, 0.0, 100000.0);
    auto clampAct = [](int& a) {
        bool ok = false;
        for (const auto& m : GetActionMetaList()) {
            if ((int)m.id == a && m.allowPad) { ok = true; break; }
        }
        if (!ok) a = (int)PadAction::None;
    };
    clampAct(c.padBtnA); clampAct(c.padBtnB); clampAct(c.padBtnX); clampAct(c.padBtnY);
    clampAct(c.padBtnLB); clampAct(c.padBtnRB); clampAct(c.padBtnLT); clampAct(c.padBtnRT);
    clampAct(c.padBtnStart); clampAct(c.padBtnBack);
    clampAct(c.padBtnL3); clampAct(c.padBtnR3);
    clampAct(c.padDpadUp); clampAct(c.padDpadDown); clampAct(c.padDpadLeft); clampAct(c.padDpadRight);
    auto clampGest = [](int& a) {
        bool ok = false;
        for (const auto& m : GetActionMetaList()) {
            if ((int)m.id == a && m.allowGesture) { ok = true; break; }
        }
        if (!ok) a = (int)PadAction::None;
    };
    clampGest(c.gestureUp); clampGest(c.gestureDown); clampGest(c.gestureLeft); clampGest(c.gestureRight);
    c.thumbColumn = std::clamp(c.thumbColumn, 1, 20);
    c.thumbWidth = std::clamp(c.thumbWidth, 48, 1024);
    c.thumbHeight = std::clamp(c.thumbHeight, 48, 1024);
    c.thScrollUnit = std::clamp(c.thScrollUnit, 0, 2);
    c.thumbScrollSpeedPct = std::clamp(c.thumbScrollSpeedPct, 1, c.thScrollUnit == 2 ? 10000 : 100);
    c.thSmoothScroll = std::clamp(c.thSmoothScroll, 0, 1);
    c.thSmoothScrollAccel = std::clamp(c.thSmoothScrollAccel, 100.0, 500000.0);
    c.thMaxSpeedPxPerSec = std::max(0.0, c.thMaxSpeedPxPerSec);
    c.thumbSearchSubfolders = std::clamp(c.thumbSearchSubfolders, 0, 1);
    c.startInFavorites = std::clamp(c.startInFavorites, 0, 1);
    c.cacheDecodedMB = std::clamp(c.cacheDecodedMB, 64, 16384);
    c.cacheVramMB = std::clamp(c.cacheVramMB, 64, 8192);
    c.cacheCompressedMB = std::clamp(c.cacheCompressedMB, 32, 8192);
    c.thumbPreloadPages = std::clamp(c.thumbPreloadPages, 0, 10);
    c.warmParentThumbs = std::clamp(c.warmParentThumbs, 0, 1);
    c.solidSinglePassMaxMB = std::clamp(c.solidSinglePassMaxMB, 16, 1024);
}

namespace {

struct KeyNameEntry {
    uint32_t vk;
    const char* name;
};

constexpr KeyNameEntry kKeyNames[] = {
    { VK_MBUTTON, "MButton" },
    { VK_XBUTTON1, "XButton1" },
    { VK_XBUTTON2, "XButton2" },
    { VK_BACK, "Back" },
    { VK_TAB, "Tab" },
    { VK_RETURN, "Enter" },
    { VK_SPACE, "Space" },
    { VK_PRIOR, "PgUp" },
    { VK_NEXT, "PgDn" },
    { VK_END, "End" },
    { VK_HOME, "Home" },
    { VK_LEFT, "Left" },
    { VK_UP, "Up" },
    { VK_RIGHT, "Right" },
    { VK_DOWN, "Down" },
    { VK_INSERT, "Insert" },
    { VK_DELETE, "Delete" },
    { VK_ESCAPE, "Esc" },
    { VK_OEM_PLUS, "=" },
    { VK_OEM_MINUS, "-" },
    { VK_OEM_COMMA, "," },
    { VK_OEM_PERIOD, "." },
    { VK_OEM_4, "[" },
    { VK_OEM_6, "]" },
    { VK_OEM_2, "/" },
    { VK_OEM_5, "\\" },
    { VK_OEM_1, ";" },
    { VK_OEM_7, "'" },
    { VK_OEM_3, "`" },
};

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
    }
    return s;
}

uint32_t ParseSingleKeyName(const std::string& tok) {
    std::string low = ToLowerAscii(Trim(tok));
    if (low.empty() || low == "none" || low == "unbound") return 0;
    if (low.size() == 1) {
        char c = low[0];
        if (c >= 'a' && c <= 'z') return (uint32_t)(c - 32);
        if (c >= '0' && c <= '9') return (uint32_t)c;
    }
    if (low.size() >= 2 && low[0] == 'f') {
        int fn = 0;
        if (ParseInt(low.substr(1), fn) && fn >= 1 && fn <= 24) {
            return (uint32_t)(VK_F1 + fn - 1);
        }
    }
    if (low.rfind("vk", 0) == 0) {
        char* end = nullptr;
        unsigned long hex = std::strtoul(low.c_str() + 2, &end, 16);
        if (end != low.c_str() + 2 && hex > 0 && hex < 256) return (uint32_t)hex;
    }
    for (const auto& e : kKeyNames) {
        if (low == ToLowerAscii(e.name)) return e.vk;
    }
    if (low == "backspace") return VK_BACK;
    if (low == "del") return VK_DELETE;
    if (low == "pageup") return VK_PRIOR;
    if (low == "pagedown") return VK_NEXT;
    if (low == "return") return VK_RETURN;
    if (low == "middleclick" || low == "mbtn" || low == "midclick") return VK_MBUTTON;
    return 0;
}

std::string VkToString(uint32_t vk) {
    if (vk == 0) return "None";
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::string(1, (char)vk);
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return "F" + std::to_string((int)(vk - VK_F1 + 1));
    }
    for (const auto& e : kKeyNames) {
        if (e.vk == vk) return e.name;
    }
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "VK%02X", (unsigned)(vk & 0xFFu));
    return buf;
}

uint32_t Win32BgrToRgb(int colorref) {
    uint32_t c = (uint32_t)colorref;
    uint32_t r = c & 0xFFu;
    uint32_t g = (c >> 8) & 0xFFu;
    uint32_t b = (c >> 16) & 0xFFu;
    return (r << 16) | (g << 8) | b;
}

} // namespace

// 2. Keybind & Unified Action Helpers
const std::vector<ActionMeta>& GetActionMetaList() {
    static const std::vector<ActionMeta> kList = {
        { PadAction::None,              L"None",                      true, true,  false },
        { PadAction::NextPage,          L"Next Page",                 true, true,  true  },
        { PadAction::PrevPage,          L"Prev Page",                 true, true,  true  },
        { PadAction::ScrollDown,        L"Scroll Down",               true, true,  true  },
        { PadAction::ScrollUp,          L"Scroll Up",                 true, true,  true  },
        { PadAction::NextContainer,     L"Next Zip/Folder",           true, true,  false },
        { PadAction::PrevContainer,     L"Prev Zip/Folder",           true, true,  false },
        { PadAction::DrillUp,           L"Back / Parent Grid",        true, true,  false },
        { PadAction::ToggleThumbs,      L"Toggle Thumbnails",         true, true,  false },
        { PadAction::ToggleWebtoon,     L"Toggle Webtoon",            true, true,  false },
        { PadAction::ToggleFullscreen,  L"Toggle Fullscreen",         true, true,  false },
        { PadAction::RotateCW,          L"Rotate 90\u00B0 CW",        true, true,  false },
        { PadAction::MarkFavorite,      L"Mark Favorite",             true, true,  false },
        { PadAction::FavoritesView,     L"Favorites View",            true, true,  false },
        { PadAction::ToggleZoomLens,    L"Zoom Lens (toggle)",        true, true,  false },
        { PadAction::CycleScaleMode,    L"Cycle Scale Mode",          true, true,  false },
        { PadAction::MouseLeftClick,    L"Left Click (Cursor)",       true, false, false },
        { PadAction::SmartThumbsOrBack, L"Thumbnails / Back (Smart)", true, true,  false },
        { PadAction::RotateCCW,         L"Rotate 90\u00B0 CCW",       true, true,  false },
        { PadAction::ToggleTwoPage,     L"Two-Page Spread",           true, true,  false },
        { PadAction::ToggleLinear,      L"Linear Lanczos-3",          false, true,  false },
        { PadAction::PageJumpFwd,       L"Jump Forward X Pages",      true,  true,  true  },
        { PadAction::PageJumpBack,      L"Jump Back X Pages",         true,  true,  true  },
        { PadAction::FirstPage,         L"First Page",                true,  true,  false },
        { PadAction::LastPage,          L"Last Page",                 true,  true,  false },
        { PadAction::ImageProps,        L"Image Properties",          false, true,  false },
        { PadAction::OpenSettings,      L"Open Settings",             true,  true,  false },
        { PadAction::ContextMenu,       L"Context Menu",              true,  true,  false },
        { PadAction::CopyName,          L"Copy Archive/Folder Name",  false, true,  false },
        { PadAction::RecycleImage,      L"Recycle Loose Image",       false, true,  false },
        { PadAction::SearchThumbs,      L"Search Thumbnails (Ctrl+F)",false, true,  false },
    };
    return kList;
}

bool IsRepeatablePadAction(int action) {
    for (const auto& m : GetActionMetaList()) {
        if ((int)m.id == action) return m.repeatable;
    }
    return false;
}

std::string FormatKeybind(uint32_t kb) {
    uint32_t vk = kb & kKeyVkMask;
    if (vk == 0) return "None";
    std::string out;
    if (kb & kKeyModCtrl)  out += "Ctrl+";
    if (kb & kKeyModShift) out += "Shift+";
    if (kb & kKeyModAlt)   out += "Alt+";
    out += VkToString(vk);
    return out;
}

std::wstring FormatKeybindW(uint32_t kb) {
    return Utf8ToWide(FormatKeybind(kb));
}

uint32_t ParseKeybind(const std::string& text) {
    std::string s = Trim(text);
    if (s.empty()) return 0;
    bool ctrl = false, shift = false, alt = false;
    uint32_t vk = 0;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t plus = s.find('+', pos);
        std::string tok = Trim((plus == std::string::npos) ? s.substr(pos) : s.substr(pos, plus - pos));
        std::string low = ToLowerAscii(tok);
        if (low == "ctrl" || low == "control") ctrl = true;
        else if (low == "shift") shift = true;
        else if (low == "alt" || low == "menu") alt = true;
        else if (!tok.empty()) vk = ParseSingleKeyName(tok);
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }
    return (vk == 0) ? 0u : MakeKeybind(vk, ctrl, shift, alt);
}

bool MatchesKeybind(uint32_t kb, uint32_t vk, bool ctrl, bool shift, bool alt) {
    uint32_t targetVk = kb & kKeyVkMask;
    if (targetVk == 0 || targetVk != (vk & kKeyVkMask)) return false;
    return (((kb & kKeyModCtrl) != 0) == ctrl) &&
           (((kb & kKeyModShift) != 0) == shift) &&
           (((kb & kKeyModAlt) != 0) == alt);
}

void ResetDefaultKeybinds(AppConfig& cfg) {
    AppConfig def;
    cfg.kbNextPage      = def.kbNextPage;
    cfg.kbPrevPage      = def.kbPrevPage;
    cfg.kbScrollDown    = def.kbScrollDown;
    cfg.kbScrollUp      = def.kbScrollUp;
    cfg.kbNextContainer = def.kbNextContainer;
    cfg.kbPrevContainer = def.kbPrevContainer;
    cfg.kbPageJumpFwd   = def.kbPageJumpFwd;
    cfg.kbPageJumpBack  = def.kbPageJumpBack;
    cfg.kbFirstPage     = def.kbFirstPage;
    cfg.kbLastPage      = def.kbLastPage;
    cfg.kbDrillUp       = def.kbDrillUp;
    cfg.kbToggleThumbs  = def.kbToggleThumbs;
    cfg.kbFullscreen    = def.kbFullscreen;
    cfg.kbToggleWebtoon = def.kbToggleWebtoon;
    cfg.kbToggleTwoPage = def.kbToggleTwoPage;
    cfg.kbToggleLinear  = def.kbToggleLinear;
    cfg.kbScaleOrig     = def.kbScaleOrig;
    cfg.kbScaleFitW     = def.kbScaleFitW;
    cfg.kbScaleFitWin   = def.kbScaleFitWin;
    cfg.kbImageProps    = def.kbImageProps;
    cfg.kbCopyName      = def.kbCopyName;
    cfg.kbDeleteFile    = def.kbDeleteFile;
    cfg.kbRotateCW       = def.kbRotateCW;
    cfg.kbRotateCCW      = def.kbRotateCCW;
    cfg.kbToggleFavorite = def.kbToggleFavorite;
    cfg.kbFavoritesView  = def.kbFavoritesView;
    cfg.kbSearch         = def.kbSearch;
    cfg.kbZoomLens       = def.kbZoomLens;
    cfg.pageJumpCount    = def.pageJumpCount;
}

void ResetDefaultGestures(AppConfig& cfg) {
    AppConfig def;
    cfg.gestureThresholdPx = def.gestureThresholdPx;
    cfg.gestureUp = def.gestureUp;
    cfg.gestureDown = def.gestureDown;
    cfg.gestureLeft = def.gestureLeft;
    cfg.gestureRight = def.gestureRight;
}

void ResetDefaultControllerBindings(AppConfig& cfg) {
    AppConfig def;
    cfg.padStickMaxSpeed = def.padStickMaxSpeed;
    cfg.padStickAccel = def.padStickAccel;
    cfg.padRightStickSpeed = def.padRightStickSpeed;
    cfg.padStickDeadzone = def.padStickDeadzone;
    cfg.padStickXMode = def.padStickXMode;
    cfg.padAllowDiagonals = def.padAllowDiagonals;
    cfg.padDpadScrollPct = def.padDpadScrollPct;
    cfg.padDpadAccel = def.padDpadAccel;
    cfg.padDpadMaxSpeed = def.padDpadMaxSpeed;
    cfg.padBtnA = def.padBtnA; cfg.padBtnB = def.padBtnB;
    cfg.padBtnX = def.padBtnX; cfg.padBtnY = def.padBtnY;
    cfg.padBtnLB = def.padBtnLB; cfg.padBtnRB = def.padBtnRB;
    cfg.padBtnLT = def.padBtnLT; cfg.padBtnRT = def.padBtnRT;
    cfg.padBtnStart = def.padBtnStart; cfg.padBtnBack = def.padBtnBack;
    cfg.padBtnL3 = def.padBtnL3; cfg.padBtnR3 = def.padBtnR3;
    cfg.padDpadUp = def.padDpadUp; cfg.padDpadDown = def.padDpadDown;
    cfg.padDpadLeft = def.padDpadLeft; cfg.padDpadRight = def.padDpadRight;
}

// 3. Public API
std::wstring GetDefaultConfigPath(const std::wstring& exeDir) {
    if (exeDir.empty()) return L"config.ini";
    return exeDir + L"\\config.ini";
}

bool LoadConfigIni(const std::wstring& path, AppConfig& cfg) {
    std::string text;
    if (!ReadFileUtf8(path, text)) return false;

    std::string section;
    bool clearedFavorites = false;
    bool sawGesturesThreshold = false;
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = Trim(line.substr(1, line.size() - 2));
            if (section == "Favorites" && !clearedFavorites) {
                cfg.favoritePaths.clear();
                clearedFavorites = true;
            }
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));

        int iv = 0;
        double dv = 0.0;
        if (section == "Viewport") {
            if (key == "scaleMode" && ParseInt(val, iv)) cfg.scaleMode = iv;
            else if (key == "origin" && ParseInt(val, iv)) cfg.origin = iv;
            else if (key == "viewingPosition" && ParseInt(val, iv)) cfg.viewingPosition = iv;
            else if (key == "centering" && ParseInt(val, iv)) cfg.centering = iv;
            else if (key == "autoRead" && ParseInt(val, iv)) cfg.autoRead = iv;
            else if (key == "continuousBrowsing" && ParseInt(val, iv)) cfg.continuousBrowsing = iv;
            else if (key == "linearLightLanczos" && ParseInt(val, iv)) cfg.linearLightLanczos = iv;
            else if (key == "antiRinging" && ParseDouble(val, dv)) cfg.antiRinging = (float)dv;
            else if (key == "bgColorRgb") {
                char* end = nullptr;
                unsigned long rgb = std::strtoul(val.c_str(), &end, 16);
                if (end != val.c_str()) cfg.bgColorRgb = (uint32_t)(rgb & 0xFFFFFFu);
            } else if (key == "startFullscreen" && ParseInt(val, iv)) cfg.startFullscreen = iv;
            else if (key == "showOsd" && ParseInt(val, iv)) cfg.showOsd = iv;
            else if (key == "osdFontSize" && ParseInt(val, iv)) cfg.osdFontSize = iv;
            else if (key == "scrubBarEdge" && ParseInt(val, iv)) cfg.scrubBarEdge = iv;
            else if (key == "imageSidebarMode" && ParseInt(val, iv)) cfg.imageSidebarMode = iv;
            else if (key == "twoPageMode" && ParseInt(val, iv)) cfg.twoPageMode = iv;
            else if (key == "twoPageRtl" && ParseInt(val, iv)) cfg.twoPageRtl = iv;
            else if (key == "twoPageCoverSingle" && ParseInt(val, iv)) cfg.twoPageCoverSingle = iv;
            else if (key == "twoPageGapPx" && ParseInt(val, iv)) cfg.twoPageGapPx = iv;
            else if (key == "lensSizePx" && ParseInt(val, iv)) cfg.lensSizePx = iv;
            else if (key == "lensZoom" && ParseDouble(val, dv)) cfg.lensZoom = (float)dv;
            else if (key == "pageJumpCount" && ParseInt(val, iv)) cfg.pageJumpCount = iv;
        } else if (section == "Window") {
            if (key == "winX" && ParseInt(val, iv)) cfg.winX = iv;
            else if (key == "winY" && ParseInt(val, iv)) cfg.winY = iv;
            else if (key == "winW" && ParseInt(val, iv)) cfg.winW = iv;
            else if (key == "winH" && ParseInt(val, iv)) cfg.winH = iv;
            else if (key == "winMaximized" && ParseInt(val, iv)) cfg.winMaximized = iv;
            else if (key == "allowMultiInstance" && ParseInt(val, iv)) cfg.allowMultiInstance = iv;
        } else if (section == "Scroll") {
            if (key == "smoothScroll" && ParseInt(val, iv)) cfg.smoothScroll = iv;
            else if (key == "smoothScrollSpeed" && ParseDouble(val, dv)) cfg.smoothScrollSpeed = dv;
            else if (key == "smoothScrollAccel" && ParseDouble(val, dv)) cfg.smoothScrollAccel = dv;
            else if (key == "maxSpeedPxPerSec" && ParseDouble(val, dv)) cfg.maxSpeedPxPerSec = dv;
            else if (key == "scrollUnit" && ParseInt(val, iv)) cfg.scrollUnit = iv;
            else if (key == "keyBoardHScrollSpeed" && ParseInt(val, iv)) cfg.keyBoardHScrollSpeed = iv;
            else if (key == "keyBoardVScrollSpeed" && ParseInt(val, iv)) cfg.keyBoardVScrollSpeed = iv;
            else if (key == "mouseWheelHScrollSpeed" && ParseInt(val, iv)) cfg.mouseWheelHScrollSpeed = iv;
            else if (key == "mouseWheelVScrollSpeed" && ParseInt(val, iv)) cfg.mouseWheelVScrollSpeed = iv;
            else if (key == "holdToScrollEnabled" && ParseInt(val, iv)) cfg.holdToScrollEnabled = iv;
            else if (key == "holdDelayMs" && ParseInt(val, iv)) cfg.holdDelayMs = iv;
            else if (key == "mangaHoldSpeedPxPerSec" && ParseDouble(val, dv)) cfg.mangaHoldSpeedPxPerSec = dv;
            else if (key == "gestureThresholdPx" && ParseInt(val, iv)) {
                if (!sawGesturesThreshold) cfg.gestureThresholdPx = iv;
            }
            else if (key == "gamepadEnabled" && ParseInt(val, iv)) cfg.gamepadEnabled = iv;
        } else if (section == "Gestures") {
            if (key == "up" && ParseInt(val, iv)) cfg.gestureUp = iv;
            else if (key == "down" && ParseInt(val, iv)) cfg.gestureDown = iv;
            else if (key == "left" && ParseInt(val, iv)) cfg.gestureLeft = iv;
            else if (key == "right" && ParseInt(val, iv)) cfg.gestureRight = iv;
            else if (key == "thresholdPx" && ParseInt(val, iv)) {
                cfg.gestureThresholdPx = iv;
                sawGesturesThreshold = true;
            }
        } else if (section == "Webtoon") {
            if (key == "autoWebtoonRatio" && ParseDouble(val, dv)) cfg.autoWebtoonRatio = (float)dv;
            else if (key == "webtoonFitWidthPct" && ParseInt(val, iv)) cfg.webtoonFitWidthPct = iv;
            else if (key == "webtoonScrollStepPct" && ParseInt(val, iv)) cfg.webtoonScrollStepPct = iv;
            else if (key == "webtoonWheelStepPct" && ParseInt(val, iv)) cfg.webtoonWheelStepPct = iv;
            else if (key == "webtoonHoldSpeedPxPerSec" && ParseDouble(val, dv)) cfg.webtoonHoldSpeedPxPerSec = dv;
            else if (key == "webtoonGapPx" && ParseInt(val, iv)) cfg.webtoonGapPx = iv;
            else if (key == "wtSmoothScroll" && ParseInt(val, iv)) cfg.wtSmoothScroll = iv;
            else if (key == "wtSmoothScrollAccel" && ParseDouble(val, dv)) cfg.wtSmoothScrollAccel = dv;
            else if (key == "wtMaxSpeedPxPerSec" && ParseDouble(val, dv)) cfg.wtMaxSpeedPxPerSec = dv;
            else if (key == "wtScrollUnit" && ParseInt(val, iv)) cfg.wtScrollUnit = iv;
            else if (key == "wtKeyBoardHScrollSpeed" && ParseInt(val, iv)) cfg.wtKeyBoardHScrollSpeed = iv;
            else if (key == "wtHoldToScrollEnabled" && ParseInt(val, iv)) cfg.wtHoldToScrollEnabled = iv;
            else if (key == "wtHoldDelayMs" && ParseInt(val, iv)) cfg.wtHoldDelayMs = iv;
        } else if (section == "Thumbnail") {
            if (key == "thumbColumn" && ParseInt(val, iv)) cfg.thumbColumn = iv;
            else if (key == "thumbWidth" && ParseInt(val, iv)) cfg.thumbWidth = iv;
            else if (key == "thumbHeight" && ParseInt(val, iv)) cfg.thumbHeight = iv;
            else if (key == "thumbNameMode" && ParseInt(val, iv)) cfg.thumbNameMode = iv;
            else if (key == "thumbScrollSpeedPct" && ParseInt(val, iv)) cfg.thumbScrollSpeedPct = iv;
            else if (key == "thSmoothScroll" && ParseInt(val, iv)) cfg.thSmoothScroll = iv;
            else if (key == "thSmoothScrollAccel" && ParseDouble(val, dv)) cfg.thSmoothScrollAccel = dv;
            else if (key == "thMaxSpeedPxPerSec" && ParseDouble(val, dv)) cfg.thMaxSpeedPxPerSec = dv;
            else if (key == "thScrollUnit" && ParseInt(val, iv)) cfg.thScrollUnit = iv;
            else if (key == "thumbSearchSubfolders" && ParseInt(val, iv)) cfg.thumbSearchSubfolders = iv;
            else if (key == "startInFavorites" && ParseInt(val, iv)) cfg.startInFavorites = iv;
        } else if (section == "Cache") {
            if (key == "prepageForward" && ParseInt(val, iv)) cfg.prepageForward = iv;
            else if (key == "prepageBackward" && ParseInt(val, iv)) cfg.prepageBackward = iv;
            else if (key == "prepageDebounceMs" && ParseInt(val, iv)) cfg.prepageDebounceMs = iv;
            else if (key == "cacheDecodedMB" && ParseInt(val, iv)) cfg.cacheDecodedMB = iv;
            else if (key == "cacheVramMB" && ParseInt(val, iv)) cfg.cacheVramMB = iv;
            else if (key == "cacheCompressedMB" && ParseInt(val, iv)) cfg.cacheCompressedMB = iv;
            else if (key == "maxDecodeEdge" && ParseInt(val, iv)) cfg.maxDecodeEdge = iv;
            else if (key == "thumbPreloadPages" && ParseInt(val, iv)) cfg.thumbPreloadPages = iv;
            else if (key == "warmParentThumbs" && ParseInt(val, iv)) cfg.warmParentThumbs = iv;
            else if (key == "solidSinglePassMaxMB" && ParseInt(val, iv)) cfg.solidSinglePassMaxMB = iv;
            else if (key == "portableCache" && ParseInt(val, iv)) cfg.portableCache = iv;
            else if (key == "debugLog" && ParseInt(val, iv)) cfg.debugLog = iv;
        } else if (section == "Keybinds") {
            uint32_t kb = ParseKeybind(val);
            if (key == "nextPage") cfg.kbNextPage = kb;
            else if (key == "prevPage") cfg.kbPrevPage = kb;
            else if (key == "scrollDown") cfg.kbScrollDown = kb;
            else if (key == "scrollUp") cfg.kbScrollUp = kb;
            else if (key == "nextContainer") cfg.kbNextContainer = kb;
            else if (key == "prevContainer") cfg.kbPrevContainer = kb;
            else if (key == "pageJumpFwd") cfg.kbPageJumpFwd = kb;
            else if (key == "pageJumpBack") cfg.kbPageJumpBack = kb;
            else if (key == "firstPage") cfg.kbFirstPage = kb;
            else if (key == "lastPage") cfg.kbLastPage = kb;
            else if (key == "drillUp") cfg.kbDrillUp = kb;
            else if (key == "toggleThumbs") cfg.kbToggleThumbs = kb;
            else if (key == "fullscreen") cfg.kbFullscreen = kb;
            else if (key == "toggleWebtoon") cfg.kbToggleWebtoon = kb;
            else if (key == "toggleTwoPage") cfg.kbToggleTwoPage = kb;
            else if (key == "toggleLinear") cfg.kbToggleLinear = kb;
            else if (key == "scaleOrig") cfg.kbScaleOrig = kb;
            else if (key == "scaleFitW") cfg.kbScaleFitW = kb;
            else if (key == "scaleFitWin") cfg.kbScaleFitWin = kb;
            else if (key == "imageProps") cfg.kbImageProps = kb;
            else if (key == "copyName") cfg.kbCopyName = kb;
            else if (key == "deleteFile") cfg.kbDeleteFile = kb;
            else if (key == "rotateCW") cfg.kbRotateCW = kb;
            else if (key == "rotateCCW") cfg.kbRotateCCW = kb;
            else if (key == "toggleFavorite") cfg.kbToggleFavorite = kb;
            else if (key == "favoritesView") cfg.kbFavoritesView = kb;
            else if (key == "search") cfg.kbSearch = kb;
            else if (key == "zoomLens") cfg.kbZoomLens = kb;
        } else if (section == "Favorites") {
            if (key.rfind("item", 0) == 0 && !val.empty()) {
                std::wstring wp = Utf8ToWide(val);
                if (!wp.empty()) cfg.favoritePaths.push_back(std::move(wp));
            }
        } else if (section == "Controller") {
            if (key == "stickMaxSpeed" && ParseDouble(val, dv)) cfg.padStickMaxSpeed = dv;
            else if (key == "stickAccel" && ParseDouble(val, dv)) cfg.padStickAccel = dv;
            else if (key == "rightStickSpeed" && ParseDouble(val, dv)) cfg.padRightStickSpeed = dv;
            else if (key == "stickDeadzone" && ParseDouble(val, dv)) cfg.padStickDeadzone = dv;
            else if (key == "stickXMode" && ParseInt(val, iv)) cfg.padStickXMode = iv;
            else if (key == "allowDiagonals" && ParseInt(val, iv)) cfg.padAllowDiagonals = iv;
            else if (key == "dpadScrollPct" && ParseInt(val, iv)) cfg.padDpadScrollPct = iv;
            else if (key == "dpadAccel" && ParseDouble(val, dv)) cfg.padDpadAccel = dv;
            else if (key == "dpadMaxSpeed" && ParseDouble(val, dv)) cfg.padDpadMaxSpeed = dv;
            else if (key == "btnA" && ParseInt(val, iv)) cfg.padBtnA = iv;
            else if (key == "btnB" && ParseInt(val, iv)) cfg.padBtnB = iv;
            else if (key == "btnX" && ParseInt(val, iv)) cfg.padBtnX = iv;
            else if (key == "btnY" && ParseInt(val, iv)) cfg.padBtnY = iv;
            else if (key == "btnLB" && ParseInt(val, iv)) cfg.padBtnLB = iv;
            else if (key == "btnRB" && ParseInt(val, iv)) cfg.padBtnRB = iv;
            else if (key == "btnLT" && ParseInt(val, iv)) cfg.padBtnLT = iv;
            else if (key == "btnRT" && ParseInt(val, iv)) cfg.padBtnRT = iv;
            else if (key == "btnStart" && ParseInt(val, iv)) cfg.padBtnStart = iv;
            else if (key == "btnBack" && ParseInt(val, iv)) cfg.padBtnBack = iv;
            else if (key == "btnL3" && ParseInt(val, iv)) cfg.padBtnL3 = iv;
            else if (key == "btnR3" && ParseInt(val, iv)) cfg.padBtnR3 = iv;
            else if (key == "dpadUp" && ParseInt(val, iv)) cfg.padDpadUp = iv;
            else if (key == "dpadDown" && ParseInt(val, iv)) cfg.padDpadDown = iv;
            else if (key == "dpadLeft" && ParseInt(val, iv)) cfg.padDpadLeft = iv;
            else if (key == "dpadRight" && ParseInt(val, iv)) cfg.padDpadRight = iv;
        }
    }
    ClampConfig(cfg);
    return true;
}

bool SaveConfigIni(const std::wstring& path, const AppConfig& cfg) {
    AppConfig c = cfg;
    ClampConfig(c);
    static const char* kFmt =
        "; MangaMeeyaX64 configuration\r\n"
        "[Viewport]\r\n"
        "scaleMode=%d\r\n"
        "origin=%d\r\n"
        "viewingPosition=%d\r\n"
        "centering=%d\r\n"
        "autoRead=%d\r\n"
        "continuousBrowsing=%d\r\n"
        "linearLightLanczos=%d\r\n"
        "antiRinging=%.2f\r\n"
        "bgColorRgb=%06X\r\n"
        "startFullscreen=%d\r\n"
        "showOsd=%d\r\n"
        "osdFontSize=%d\r\n"
        "scrubBarEdge=%d\r\n"
        "imageSidebarMode=%d\r\n"
        "twoPageMode=%d\r\n"
        "twoPageRtl=%d\r\n"
        "twoPageCoverSingle=%d\r\n"
        "twoPageGapPx=%d\r\n"
        "lensSizePx=%d\r\n"
        "lensZoom=%.2f\r\n"
        "pageJumpCount=%d\r\n"
        "\r\n[Window]\r\n"
        "winX=%d\r\n"
        "winY=%d\r\n"
        "winW=%d\r\n"
        "winH=%d\r\n"
        "winMaximized=%d\r\n"
        "allowMultiInstance=%d\r\n"
        "\r\n[Scroll]\r\n"
        "smoothScroll=%d\r\n"
        "smoothScrollSpeed=%.1f\r\n"
        "smoothScrollAccel=%.1f\r\n"
        "maxSpeedPxPerSec=%.1f\r\n"
        "scrollUnit=%d\r\n"
        "keyBoardHScrollSpeed=%d\r\n"
        "keyBoardVScrollSpeed=%d\r\n"
        "mouseWheelHScrollSpeed=%d\r\n"
        "mouseWheelVScrollSpeed=%d\r\n"
        "holdToScrollEnabled=%d\r\n"
        "holdDelayMs=%d\r\n"
        "mangaHoldSpeedPxPerSec=%.1f\r\n"
        "gamepadEnabled=%d\r\n"
        "\r\n[Gestures]\r\n"
        "up=%d\r\n"
        "down=%d\r\n"
        "left=%d\r\n"
        "right=%d\r\n"
        "thresholdPx=%d\r\n"
        "\r\n[Webtoon]\r\n"
        "autoWebtoonRatio=%.2f\r\n"
        "webtoonFitWidthPct=%d\r\n"
        "webtoonScrollStepPct=%d\r\n"
        "webtoonWheelStepPct=%d\r\n"
        "webtoonHoldSpeedPxPerSec=%.1f\r\n"
        "webtoonGapPx=%d\r\n"
        "wtSmoothScroll=%d\r\n"
        "wtSmoothScrollAccel=%.1f\r\n"
        "wtMaxSpeedPxPerSec=%.1f\r\n"
        "wtScrollUnit=%d\r\n"
        "wtKeyBoardHScrollSpeed=%d\r\n"
        "wtHoldToScrollEnabled=%d\r\n"
        "wtHoldDelayMs=%d\r\n"
        "\r\n[Thumbnail]\r\n"
        "thumbColumn=%d\r\n"
        "thumbWidth=%d\r\n"
        "thumbHeight=%d\r\n"
        "thumbNameMode=%d\r\n"
        "thumbScrollSpeedPct=%d\r\n"
        "thSmoothScroll=%d\r\n"
        "thSmoothScrollAccel=%.1f\r\n"
        "thMaxSpeedPxPerSec=%.1f\r\n"
        "thScrollUnit=%d\r\n"
        "thumbSearchSubfolders=%d\r\n"
        "startInFavorites=%d\r\n"
        "\r\n[Cache]\r\n"
        "prepageForward=%d\r\n"
        "prepageBackward=%d\r\n"
        "prepageDebounceMs=%d\r\n"
        "cacheDecodedMB=%d\r\n"
        "cacheVramMB=%d\r\n"
        "cacheCompressedMB=%d\r\n"
        "maxDecodeEdge=%d\r\n"
        "thumbPreloadPages=%d\r\n"
        "warmParentThumbs=%d\r\n"
        "solidSinglePassMaxMB=%d\r\n"
        "portableCache=%d\r\n"
        "debugLog=%d\r\n"
        "\r\n[Keybinds]\r\n"
        "nextPage=%s\r\n"
        "prevPage=%s\r\n"
        "scrollDown=%s\r\n"
        "scrollUp=%s\r\n"
        "nextContainer=%s\r\n"
        "prevContainer=%s\r\n"
        "pageJumpFwd=%s\r\n"
        "pageJumpBack=%s\r\n"
        "firstPage=%s\r\n"
        "lastPage=%s\r\n"
        "drillUp=%s\r\n"
        "toggleThumbs=%s\r\n"
        "fullscreen=%s\r\n"
        "toggleWebtoon=%s\r\n"
        "toggleTwoPage=%s\r\n"
        "toggleLinear=%s\r\n"
        "scaleOrig=%s\r\n"
        "scaleFitW=%s\r\n"
        "scaleFitWin=%s\r\n"
        "imageProps=%s\r\n"
        "copyName=%s\r\n"
        "deleteFile=%s\r\n"
        "rotateCW=%s\r\n"
        "rotateCCW=%s\r\n"
        "toggleFavorite=%s\r\n"
        "favoritesView=%s\r\n"
        "search=%s\r\n"
        "zoomLens=%s\r\n"
        "\r\n[Controller]\r\n"
        "stickMaxSpeed=%.1f\r\n"
        "stickAccel=%.1f\r\n"
        "rightStickSpeed=%.0f\r\n"
        "stickDeadzone=%.2f\r\n"
        "stickXMode=%d\r\n"
        "allowDiagonals=%d\r\n"
        "dpadScrollPct=%d\r\n"
        "dpadAccel=%.1f\r\n"
        "dpadMaxSpeed=%.1f\r\n"
        "btnA=%d\r\n"
        "btnB=%d\r\n"
        "btnX=%d\r\n"
        "btnY=%d\r\n"
        "btnLB=%d\r\n"
        "btnRB=%d\r\n"
        "btnLT=%d\r\n"
        "btnRT=%d\r\n"
        "btnStart=%d\r\n"
        "btnBack=%d\r\n"
        "btnL3=%d\r\n"
        "btnR3=%d\r\n"
        "dpadUp=%d\r\n"
        "dpadDown=%d\r\n"
        "dpadLeft=%d\r\n"
        "dpadRight=%d\r\n";
    auto fmtAll = [&](char* dst, size_t cap) -> int {
        return std::snprintf(
            dst, cap, kFmt,
            c.scaleMode, c.origin, c.viewingPosition, c.centering, c.autoRead, c.continuousBrowsing,
            c.linearLightLanczos, c.antiRinging, c.bgColorRgb & 0xFFFFFFu, c.startFullscreen,
            c.showOsd, c.osdFontSize, c.scrubBarEdge, c.imageSidebarMode, c.twoPageMode, c.twoPageRtl, c.twoPageCoverSingle, c.twoPageGapPx,
            c.lensSizePx, c.lensZoom, c.pageJumpCount,
            c.winX, c.winY, c.winW, c.winH, c.winMaximized, c.allowMultiInstance,
            c.smoothScroll, c.smoothScrollSpeed, c.smoothScrollAccel, c.maxSpeedPxPerSec,
            c.scrollUnit, c.keyBoardHScrollSpeed, c.keyBoardVScrollSpeed,
            c.mouseWheelHScrollSpeed, c.mouseWheelVScrollSpeed,
            c.holdToScrollEnabled, c.holdDelayMs, c.mangaHoldSpeedPxPerSec,
            c.gamepadEnabled,
            c.gestureUp, c.gestureDown, c.gestureLeft, c.gestureRight, c.gestureThresholdPx,
            c.autoWebtoonRatio, c.webtoonFitWidthPct, c.webtoonScrollStepPct,
            c.webtoonWheelStepPct, c.webtoonHoldSpeedPxPerSec, c.webtoonGapPx,
            c.wtSmoothScroll, c.wtSmoothScrollAccel, c.wtMaxSpeedPxPerSec,
            c.wtScrollUnit, c.wtKeyBoardHScrollSpeed, c.wtHoldToScrollEnabled, c.wtHoldDelayMs,
            c.thumbColumn, c.thumbWidth, c.thumbHeight, c.thumbNameMode, c.thumbScrollSpeedPct,
            c.thSmoothScroll, c.thSmoothScrollAccel, c.thMaxSpeedPxPerSec, c.thScrollUnit, c.thumbSearchSubfolders, c.startInFavorites,
            c.prepageForward, c.prepageBackward, c.prepageDebounceMs,
            c.cacheDecodedMB, c.cacheVramMB, c.cacheCompressedMB, c.maxDecodeEdge,
            c.thumbPreloadPages, c.warmParentThumbs, c.solidSinglePassMaxMB,
            c.portableCache, c.debugLog,
            FormatKeybind(c.kbNextPage).c_str(),
            FormatKeybind(c.kbPrevPage).c_str(),
            FormatKeybind(c.kbScrollDown).c_str(),
            FormatKeybind(c.kbScrollUp).c_str(),
            FormatKeybind(c.kbNextContainer).c_str(),
            FormatKeybind(c.kbPrevContainer).c_str(),
            FormatKeybind(c.kbPageJumpFwd).c_str(),
            FormatKeybind(c.kbPageJumpBack).c_str(),
            FormatKeybind(c.kbFirstPage).c_str(),
            FormatKeybind(c.kbLastPage).c_str(),
            FormatKeybind(c.kbDrillUp).c_str(),
            FormatKeybind(c.kbToggleThumbs).c_str(),
            FormatKeybind(c.kbFullscreen).c_str(),
            FormatKeybind(c.kbToggleWebtoon).c_str(),
            FormatKeybind(c.kbToggleTwoPage).c_str(),
            FormatKeybind(c.kbToggleLinear).c_str(),
            FormatKeybind(c.kbScaleOrig).c_str(),
            FormatKeybind(c.kbScaleFitW).c_str(),
            FormatKeybind(c.kbScaleFitWin).c_str(),
            FormatKeybind(c.kbImageProps).c_str(),
            FormatKeybind(c.kbCopyName).c_str(),
            FormatKeybind(c.kbDeleteFile).c_str(),
            FormatKeybind(c.kbRotateCW).c_str(),
            FormatKeybind(c.kbRotateCCW).c_str(),
            FormatKeybind(c.kbToggleFavorite).c_str(),
            FormatKeybind(c.kbFavoritesView).c_str(),
            FormatKeybind(c.kbSearch).c_str(),
            FormatKeybind(c.kbZoomLens).c_str(),
            c.padStickMaxSpeed, c.padStickAccel, c.padRightStickSpeed, c.padStickDeadzone, c.padStickXMode,
            c.padAllowDiagonals,
            c.padDpadScrollPct, c.padDpadAccel, c.padDpadMaxSpeed,
            c.padBtnA, c.padBtnB, c.padBtnX, c.padBtnY,
            c.padBtnLB, c.padBtnRB, c.padBtnLT, c.padBtnRT,
            c.padBtnStart, c.padBtnBack,
            c.padBtnL3, c.padBtnR3,
            c.padDpadUp, c.padDpadDown, c.padDpadLeft, c.padDpadRight);
    };
    int needed = fmtAll(nullptr, 0);
    if (needed <= 0) return false;
    std::string out((size_t)needed, '\0');
    int writtenLen = fmtAll(out.data(), (size_t)needed + 1);
    if (writtenLen <= 0 || writtenLen > needed) return false;
    out.resize((size_t)writtenLen);
    out += "\r\n[Favorites]\r\n";
    out += "count=" + std::to_string(cfg.favoritePaths.size()) + "\r\n";
    for (size_t i = 0; i < cfg.favoritePaths.size(); i++) {
        out += "item" + std::to_string(i) + "=" + WideToUtf8(cfg.favoritePaths[i]) + "\r\n";
    }

    std::wstring tmpPath = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    std::wstring tmpLong = ToWin32LongPath(tmpPath);
    HANDLE h = CreateFileW(tmpLong.c_str(), GENERIC_WRITE, 0,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    BOOL flushed = ok ? FlushFileBuffers(h) : FALSE;
    CloseHandle(h);
    if (!ok || !flushed || written != (DWORD)out.size()) {
        DeleteFileW(tmpLong.c_str());
        return false;
    }
    if (!MoveFileExW(tmpLong.c_str(), ToWin32LongPath(path).c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpLong.c_str());
        return false;
    }
    return true;
}

bool ImportLegacyMangaMeeyaIni(const std::wstring& legacyPath, AppConfig& cfg, std::string& summaryOut) {
    std::string raw;
    if (!ReadFileUtf8(legacyPath, raw)) {
        summaryOut = "failed to read legacy MangaMeeya.ini";
        return false;
    }

    int imported = 0;
    std::string section;
    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = Trim(line.substr(1, line.size() - 2));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));
        int iv = 0;
        double dv = 0.0;

        if (section == "Config") {
            if (key == "ScaleMode" && ParseInt(val, iv)) { cfg.scaleMode = iv; imported++; }
            else if (key == "Origin" && ParseInt(val, iv)) { cfg.origin = iv; imported++; }
            else if (key == "Centering" && ParseInt(val, iv)) { cfg.centering = iv; imported++; }
            else if (key == "AutoRead" && ParseInt(val, iv)) { cfg.autoRead = iv; imported++; }
            else if (key == "SmoothScroll" && ParseInt(val, iv)) { cfg.smoothScroll = iv; imported++; }
            else if (key == "SmoothScrollSpeed" && ParseDouble(val, dv)) { cfg.smoothScrollSpeed = dv; imported++; }
            else if (key == "SmoothScrollAccel" && ParseDouble(val, dv)) { cfg.smoothScrollAccel = dv; imported++; }
            else if (key == "ScrollUnit" && ParseInt(val, iv)) { cfg.scrollUnit = iv; imported++; }
            else if (key == "KeyBoardHScrollSpeed" && ParseInt(val, iv)) { cfg.keyBoardHScrollSpeed = iv; imported++; }
            else if (key == "KeyBoardVScrollSpeed" && ParseInt(val, iv)) { cfg.keyBoardVScrollSpeed = iv; imported++; }
            else if (key == "MouseWheelHScrollSpeed" && ParseInt(val, iv)) { cfg.mouseWheelHScrollSpeed = iv; imported++; }
            else if (key == "MouseWheelVScrollSpeed" && ParseInt(val, iv)) { cfg.mouseWheelVScrollSpeed = iv; imported++; }
            else if (key == "PrepageForwardNum" && ParseInt(val, iv)) { cfg.prepageForward = iv; imported++; }
            else if (key == "PrepageBackwardNum" && ParseInt(val, iv)) { cfg.prepageBackward = iv; imported++; }
            else if (key == "PrepageThreadPriority" && ParseInt(val, iv)) {
                static const int kDebounce[] = { 1000, 500, 100, 50, 20 };
                cfg.prepageDebounceMs = kDebounce[std::clamp(iv, 0, 4)];
                imported++;
            }
        } else if (section == "BG") {
            if (key == "Color" && ParseInt(val, iv)) { cfg.bgColorRgb = Win32BgrToRgb(iv); imported++; }
        } else if (section == "ThumbNail4") {
            if (key == "Column" && ParseInt(val, iv)) { cfg.thumbColumn = iv; imported++; }
            else if (key == "Width" && ParseInt(val, iv)) { cfg.thumbWidth = iv; imported++; }
            else if (key == "Height" && ParseInt(val, iv)) { cfg.thumbHeight = iv; imported++; }
            else if (key == "Name" && ParseInt(val, iv)) { cfg.thumbNameMode = iv; imported++; }
        }
    }
    ClampConfig(cfg);
    summaryOut = "imported " + std::to_string(imported) + " keys from legacy MangaMeeya.ini";
    return imported > 0;
}

} // namespace mm
