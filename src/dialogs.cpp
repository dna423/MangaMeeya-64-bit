#include "dialogs.h"
#include "path_sort.h"
#include "shell_os.h"
#include <algorithm>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace mm {

// 1. Helpers
namespace {

void EnsureCommonControls() {
    static bool inited = false;
    if (!inited) {
        INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
        InitCommonControlsEx(&icc);
        inited = true;
    }
}

HFONT CreateUiFont(int ptHeight, bool bold = false, unsigned int dpi = 96) {
    return CreateFontW(-ScalePxForDpi(ptHeight, dpi), 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Yu Gothic UI");
}

void RunModalLoop(HWND owner, HWND dlg, bool& done) {
    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    MSG msg{};
    while (!done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            PostMessageW(dlg, WM_CLOSE, 0, 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (IsWindow(dlg)) DestroyWindow(dlg);
}

// 2. Image Properties Dialog
struct PropsState {
    bool done = false;
    const ImagePropsInfo* info = nullptr;
};

constexpr int IDC_PROPS_LIST = 2001;
constexpr int IDC_PROPS_COPY_NAME = 2002;
constexpr int IDC_PROPS_COPY_PATH = 2003;
constexpr int IDC_PROPS_OK = 2004;

LRESULT CALLBACK PropsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (PropsState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_COMMAND:
            if (!st || !st->info) break;
            if (LOWORD(wp) == IDC_PROPS_OK || LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
                st->done = true;
                return 0;
            }
            if (LOWORD(wp) == IDC_PROPS_COPY_NAME) {
                CopyTextToClipboardW(hwnd, st->info->copyName.empty() ? st->info->fileName : st->info->copyName);
                return 0;
            }
            if (LOWORD(wp) == IDC_PROPS_COPY_PATH) {
                CopyTextToClipboardW(hwnd, st->info->fullPath);
                return 0;
            }
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void AddLvRow(HWND lv, int row, const wchar_t* key, const std::wstring& val) {
    LVITEMW item{};
    item.mask = LVIF_TEXT;
    item.iItem = row;
    item.iSubItem = 0;
    item.pszText = const_cast<wchar_t*>(key);
    SendMessageW(lv, LVM_INSERTITEMW, 0, (LPARAM)&item);
    LVITEMW sub{};
    sub.iSubItem = 1;
    sub.pszText = const_cast<wchar_t*>(val.c_str());
    SendMessageW(lv, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&sub);
}

// 3. Settings Dialog (5-Tab Layout: General, Smooth Scroll, Webtoon, Memory, Keybinds)
enum SettingsCtrlId : int {
    IDC_S_TAB = 3000,

    // General
    IDC_S_SCALE = 3001,
    IDC_S_ORIGIN = 3002,
    IDC_S_VIEWPOS = 3035,
    IDC_S_TWOPAGE = 3003,
    IDC_S_TWOPAGE_RTL = 3004,
    IDC_S_COVER_SINGLE = 3005,
    IDC_S_SHOW_OSD = 3006,
    IDC_S_OSD_FONT = 3007,
    IDC_S_LINEAR = 3008,
    IDC_S_ANTIRING = 3009,
    IDC_S_SCRUB_EDGE = 3032,
    IDC_S_MULTI_INST = 3031,
    IDC_S_GAMEPAD = 3034,
    IDC_S_LENSSIZE = 3045,
    IDC_S_LENSZOOM = 3046,

    // Smooth Scroll
    IDC_S_SCROLL_TAB = 3044,
    IDC_S_SMOOTH = 3010,
    IDC_S_ACCEL = 3011,
    IDC_S_MAXSPD = 3012,
    IDC_S_SCROLLUNIT = 3013,
    IDC_S_KEYV = 3014,
    IDC_S_KEYH = 3015,
    IDC_S_WHEELV = 3016,
    IDC_S_HOLDEN = 3017,
    IDC_S_HOLDDELAY = 3018,
    IDC_S_HOLDSPD = 3042,

    // Webtoon
    IDC_S_WTRATIO = 3019,
    IDC_S_WTWIDTH = 3020,
    IDC_S_WTGAP = 3023,

    // Memory / Thumbnails
    IDC_S_THCOLS = 3024,
    IDC_S_THSIZE = 3025,
    IDC_S_THSCROLL = 3033,
    IDC_S_THPRELOAD = 3026,
    IDC_S_WARMPARENT = 3027,
    IDC_S_T1MB = 3028,
    IDC_S_T2MB = 3029,
    IDC_S_VRAMMB = 3030,

    // Keybinds
    IDC_S_KB_BTN_BASE = 3200,
    IDC_S_KB_CLR_BASE = 3250,
    IDC_S_KB_RESET = 3290,

    // Controller
    IDC_S_PAD_SPD = 3301,
    IDC_S_PAD_ACCEL = 3302,
    IDC_S_PAD_DZ = 3303,
    IDC_S_PAD_XMODE = 3304,
    IDC_S_PAD_DPAD_PCT = 3305,
    IDC_S_PAD_DPAD_ACC = 3306,
    IDC_S_PAD_DPAD_MAX = 3307,
    IDC_S_PAD_RESET = 3308,
    IDC_S_PAD_DIAG = 3309,
    IDC_S_PAD_MAP_BASE = 3320,

    // Footer
    IDC_S_IMPORT = 3101,
    IDC_S_EXPORT = 3102,
    IDC_S_OK = 3103,
    IDC_S_CANCEL = 3104,
};

struct KeybindFieldDesc {
    const wchar_t* label;
    uint32_t AppConfig::* member;
};

constexpr KeybindFieldDesc kKeybindFields[] = {
    { L"Next page / pan R",   &AppConfig::kbNextPage },
    { L"Prev page / pan L",   &AppConfig::kbPrevPage },
    { L"Scroll down",         &AppConfig::kbScrollDown },
    { L"Scroll up",           &AppConfig::kbScrollUp },
    { L"Next zip / folder",   &AppConfig::kbNextContainer },
    { L"Prev zip / folder",   &AppConfig::kbPrevContainer },
    { L"Page jump forward",   &AppConfig::kbPageJumpFwd },
    { L"Page jump back",      &AppConfig::kbPageJumpBack },
    { L"First page",          &AppConfig::kbFirstPage },
    { L"Last page",           &AppConfig::kbLastPage },
    { L"Back / parent grid",  &AppConfig::kbDrillUp },
    { L"Toggle thumbnails",   &AppConfig::kbToggleThumbs },
    { L"Toggle fullscreen",   &AppConfig::kbFullscreen },
    { L"Toggle Webtoon",      &AppConfig::kbToggleWebtoon },
    { L"Two-page spread",     &AppConfig::kbToggleTwoPage },
    { L"Linear Lanczos-3",    &AppConfig::kbToggleLinear },
    { L"Scale: Original",     &AppConfig::kbScaleOrig },
    { L"Scale: Fit Width",    &AppConfig::kbScaleFitW },
    { L"Scale: Fit Window",   &AppConfig::kbScaleFitWin },
    { L"Image properties",    &AppConfig::kbImageProps },
    { L"Copy archive name",   &AppConfig::kbCopyName },
    { L"Recycle loose image", &AppConfig::kbDeleteFile },
    { L"Rotate 90\u00B0 CW",  &AppConfig::kbRotateCW },
    { L"Rotate 90\u00B0 CCW", &AppConfig::kbRotateCCW },
    { L"Mark Favorite",       &AppConfig::kbToggleFavorite },
    { L"Favorites view",      &AppConfig::kbFavoritesView },
    { L"Search thumbnails",   &AppConfig::kbSearch },
    { L"Zoom lens (toggle)",  &AppConfig::kbZoomLens },
};
constexpr int kKeybindCount = (int)(sizeof(kKeybindFields) / sizeof(kKeybindFields[0]));

struct PadMapDesc {
    const wchar_t* label;
    int AppConfig::* member;
};

constexpr PadMapDesc kPadMapFields[] = {
    { L"A",           &AppConfig::padBtnA },
    { L"B",           &AppConfig::padBtnB },
    { L"X",           &AppConfig::padBtnX },
    { L"Y",           &AppConfig::padBtnY },
    { L"LB",          &AppConfig::padBtnLB },
    { L"RB",          &AppConfig::padBtnRB },
    { L"LT",          &AppConfig::padBtnLT },
    { L"RT",          &AppConfig::padBtnRT },
    { L"Start",       &AppConfig::padBtnStart },
    { L"Back",        &AppConfig::padBtnBack },
    { L"D-Pad Up",    &AppConfig::padDpadUp },
    { L"D-Pad Down",  &AppConfig::padDpadDown },
    { L"D-Pad Left",  &AppConfig::padDpadLeft },
    { L"D-Pad Right", &AppConfig::padDpadRight },
};
constexpr int kPadMapCount = (int)(sizeof(kPadMapFields) / sizeof(kPadMapFields[0]));

constexpr const wchar_t* kPadActionNames[] = {
    L"None",
    L"Next Page",
    L"Prev Page",
    L"Scroll Down",
    L"Scroll Up",
    L"Next Zip/Folder",
    L"Prev Zip/Folder",
    L"Back / Parent Grid",
    L"Toggle Thumbnails",
    L"Toggle Webtoon",
    L"Toggle Fullscreen",
    L"Rotate 90\u00B0 CW",
    L"Mark Favorite",
    L"Favorites View",
    L"Zoom Lens (toggle)",
    L"Cycle Scale Mode",
};
constexpr int kPadActionCount = (int)(sizeof(kPadActionNames) / sizeof(kPadActionNames[0]));

constexpr int kSettingsTabCount = 6;
int g_lastSettingsTab = 0;    // Session-only (resets on app restart)
int g_lastScrollProfile = 0;  // 0 = Normal, 1 = Webtoon, 2 = Thumbnails (session-only)

struct SettingsState {
    bool done = false;
    bool accepted = false;
    int scrollProfile = 0;
    int activeTab = 0;
    int capturingKeyIdx = -1;
    unsigned int dpi = 96;
    HWND hwnd = nullptr;
    HWND tab = nullptr;
    HWND scrollTab = nullptr;
    HWND tooltip = nullptr;
    HBRUSH tabPaneBrush = nullptr;
    bool ownsTabPaneBrush = false;
    std::vector<HWND> tabCtrls[kSettingsTabCount];
    AppConfig working;
    std::wstring configPath;
};

std::wstring GetCtrlTextW(HWND dlg, int id) {
    wchar_t buf[256]{};
    GetDlgItemTextW(dlg, id, buf, 256);
    return buf;
}

void SetIntText(HWND dlg, int id, int v) {
    SetDlgItemTextW(dlg, id, std::to_wstring(v).c_str());
}

void SetDoubleText(HWND dlg, int id, double v, const wchar_t* fmt = L"%.2f") {
    wchar_t buf[64]{};
    std::swprintf(buf, 64, fmt, v);
    SetDlgItemTextW(dlg, id, buf);
}

int GetIntText(HWND dlg, int id, int fallback) {
    std::wstring s = GetCtrlTextW(dlg, id);
    if (s.empty()) return fallback;
    wchar_t* end = nullptr;
    long v = std::wcstol(s.c_str(), &end, 10);
    return (end == s.c_str()) ? fallback : (int)v;
}

double GetDoubleText(HWND dlg, int id, double fallback) {
    std::wstring s = GetCtrlTextW(dlg, id);
    if (s.empty()) return fallback;
    wchar_t* end = nullptr;
    double v = std::wcstod(s.c_str(), &end);
    return (end == s.c_str()) ? fallback : v;
}

void RefreshKeybindButtons(HWND dlg, const AppConfig& c, int capturingIdx) {
    for (int i = 0; i < kKeybindCount; i++) {
        std::wstring txt = (i == capturingIdx)
            ? L"Press key..."
            : FormatKeybindW(c.*(kKeybindFields[i].member));
        SetDlgItemTextW(dlg, IDC_S_KB_BTN_BASE + i, txt.c_str());
    }
}

void SwitchSettingsTab(SettingsState& st, int newTab) {
    newTab = std::clamp(newTab, 0, kSettingsTabCount - 1);
    if (st.capturingKeyIdx >= 0) {
        st.capturingKeyIdx = -1;
        RefreshKeybindButtons(st.hwnd, st.working, -1);
    }
    st.activeTab = newTab;
    g_lastSettingsTab = newTab;
    for (int t = 0; t < kSettingsTabCount; t++) {
        int sw = (t == newTab) ? SW_SHOW : SW_HIDE;
        for (HWND h : st.tabCtrls[t]) {
            if (h) ShowWindow(h, sw);
        }
    }
    if (st.hwnd) InvalidateRect(st.hwnd, nullptr, TRUE);
}

void LoadScrollProfileControls(HWND dlg, const AppConfig& c, int profile) {
    profile = std::clamp(profile, 0, 2);
    bool isThumb = (profile == 2);
    EnableWindow(GetDlgItem(dlg, IDC_S_KEYV), !isThumb);
    EnableWindow(GetDlgItem(dlg, IDC_S_KEYH), !isThumb);
    EnableWindow(GetDlgItem(dlg, IDC_S_HOLDEN), !isThumb);
    EnableWindow(GetDlgItem(dlg, IDC_S_HOLDDELAY), !isThumb);
    EnableWindow(GetDlgItem(dlg, IDC_S_HOLDSPD), !isThumb);

    if (profile == 0) {
        CheckDlgButton(dlg, IDC_S_SMOOTH, c.smoothScroll ? BST_CHECKED : BST_UNCHECKED);
        SetDoubleText(dlg, IDC_S_ACCEL, c.smoothScrollAccel, L"%.0f");
        SetDoubleText(dlg, IDC_S_MAXSPD, c.maxSpeedPxPerSec, L"%.0f");
        SendDlgItemMessageW(dlg, IDC_S_SCROLLUNIT, CB_SETCURSEL, (WPARAM)c.scrollUnit, 0);
        SetIntText(dlg, IDC_S_KEYV, c.keyBoardVScrollSpeed);
        SetIntText(dlg, IDC_S_KEYH, c.keyBoardHScrollSpeed);
        SetIntText(dlg, IDC_S_WHEELV, c.mouseWheelVScrollSpeed);
        CheckDlgButton(dlg, IDC_S_HOLDEN, c.holdToScrollEnabled ? BST_CHECKED : BST_UNCHECKED);
        SetIntText(dlg, IDC_S_HOLDDELAY, c.holdDelayMs);
        SetDoubleText(dlg, IDC_S_HOLDSPD, c.mangaHoldSpeedPxPerSec, L"%.0f");
    } else if (profile == 1) {
        CheckDlgButton(dlg, IDC_S_SMOOTH, c.wtSmoothScroll ? BST_CHECKED : BST_UNCHECKED);
        SetDoubleText(dlg, IDC_S_ACCEL, c.wtSmoothScrollAccel, L"%.0f");
        SetDoubleText(dlg, IDC_S_MAXSPD, c.wtMaxSpeedPxPerSec, L"%.0f");
        SendDlgItemMessageW(dlg, IDC_S_SCROLLUNIT, CB_SETCURSEL, (WPARAM)c.wtScrollUnit, 0);
        SetIntText(dlg, IDC_S_KEYV, c.webtoonScrollStepPct);
        SetIntText(dlg, IDC_S_KEYH, c.wtKeyBoardHScrollSpeed);
        SetIntText(dlg, IDC_S_WHEELV, c.webtoonWheelStepPct);
        CheckDlgButton(dlg, IDC_S_HOLDEN, c.wtHoldToScrollEnabled ? BST_CHECKED : BST_UNCHECKED);
        SetIntText(dlg, IDC_S_HOLDDELAY, c.wtHoldDelayMs);
        SetDoubleText(dlg, IDC_S_HOLDSPD, c.webtoonHoldSpeedPxPerSec, L"%.0f");
    } else {
        CheckDlgButton(dlg, IDC_S_SMOOTH, c.thSmoothScroll ? BST_CHECKED : BST_UNCHECKED);
        SetDoubleText(dlg, IDC_S_ACCEL, c.thSmoothScrollAccel, L"%.0f");
        SetDoubleText(dlg, IDC_S_MAXSPD, c.thMaxSpeedPxPerSec, L"%.0f");
        SendDlgItemMessageW(dlg, IDC_S_SCROLLUNIT, CB_SETCURSEL, (WPARAM)c.thScrollUnit, 0);
        SetIntText(dlg, IDC_S_KEYV, 0);
        SetIntText(dlg, IDC_S_KEYH, 0);
        SetIntText(dlg, IDC_S_WHEELV, c.thumbScrollSpeedPct);
        CheckDlgButton(dlg, IDC_S_HOLDEN, BST_UNCHECKED);
        SetIntText(dlg, IDC_S_HOLDDELAY, 0);
        SetDoubleText(dlg, IDC_S_HOLDSPD, 0.0, L"%.0f");
    }
}

void SaveScrollProfileControls(HWND dlg, AppConfig& c, int profile) {
    profile = std::clamp(profile, 0, 2);
    int sm = IsDlgButtonChecked(dlg, IDC_S_SMOOTH) == BST_CHECKED ? 1 : 0;
    double defAc = (profile == 0) ? c.smoothScrollAccel : (profile == 1 ? c.wtSmoothScrollAccel : c.thSmoothScrollAccel);
    double defMx = (profile == 0) ? c.maxSpeedPxPerSec : (profile == 1 ? c.wtMaxSpeedPxPerSec : c.thMaxSpeedPxPerSec);
    double ac = GetDoubleText(dlg, IDC_S_ACCEL, defAc);
    double mx = GetDoubleText(dlg, IDC_S_MAXSPD, defMx);
    int su = (int)SendDlgItemMessageW(dlg, IDC_S_SCROLLUNIT, CB_GETCURSEL, 0, 0);
    int defWv = (profile == 0) ? c.mouseWheelVScrollSpeed : (profile == 1 ? c.webtoonWheelStepPct : c.thumbScrollSpeedPct);
    int wv = GetIntText(dlg, IDC_S_WHEELV, defWv);

    if (profile == 2) {
        c.thSmoothScroll = sm;
        c.thSmoothScrollAccel = ac;
        c.thMaxSpeedPxPerSec = mx;
        if (su >= 0) c.thScrollUnit = su;
        c.thumbScrollSpeedPct = wv;
        return;
    }
    int kv = GetIntText(dlg, IDC_S_KEYV, profile == 1 ? c.webtoonScrollStepPct : c.keyBoardVScrollSpeed);
    int kh = GetIntText(dlg, IDC_S_KEYH, profile == 1 ? c.wtKeyBoardHScrollSpeed : c.keyBoardHScrollSpeed);
    int he = IsDlgButtonChecked(dlg, IDC_S_HOLDEN) == BST_CHECKED ? 1 : 0;
    int hd = GetIntText(dlg, IDC_S_HOLDDELAY, profile == 1 ? c.wtHoldDelayMs : c.holdDelayMs);
    double hs = GetDoubleText(dlg, IDC_S_HOLDSPD, profile == 1 ? c.webtoonHoldSpeedPxPerSec : c.mangaHoldSpeedPxPerSec);
    if (profile == 0) {
        c.smoothScroll = sm;
        c.smoothScrollAccel = ac;
        c.maxSpeedPxPerSec = mx;
        if (su >= 0) c.scrollUnit = su;
        c.keyBoardVScrollSpeed = kv;
        c.keyBoardHScrollSpeed = kh;
        c.mouseWheelVScrollSpeed = wv;
        c.holdToScrollEnabled = he;
        c.holdDelayMs = hd;
        c.mangaHoldSpeedPxPerSec = hs;
    } else {
        c.wtSmoothScroll = sm;
        c.wtSmoothScrollAccel = ac;
        c.wtMaxSpeedPxPerSec = mx;
        if (su >= 0) c.wtScrollUnit = su;
        c.webtoonScrollStepPct = kv;
        c.wtKeyBoardHScrollSpeed = kh;
        c.webtoonWheelStepPct = wv;
        c.wtHoldToScrollEnabled = he;
        c.wtHoldDelayMs = hd;
        c.webtoonHoldSpeedPxPerSec = hs;
    }
}

void PopulateSettingsControls(HWND dlg, const AppConfig& c, int scrollProfile) {
    SendDlgItemMessageW(dlg, IDC_S_SCALE, CB_SETCURSEL, (WPARAM)c.scaleMode, 0);
    SendDlgItemMessageW(dlg, IDC_S_ORIGIN, CB_SETCURSEL, (WPARAM)c.origin, 0);
    SendDlgItemMessageW(dlg, IDC_S_VIEWPOS, CB_SETCURSEL, (WPARAM)std::clamp(c.viewingPosition, 0, 6), 0);
    CheckDlgButton(dlg, IDC_S_TWOPAGE, c.twoPageMode ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_S_TWOPAGE_RTL, c.twoPageRtl ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_S_COVER_SINGLE, c.twoPageCoverSingle ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_S_SHOW_OSD, c.showOsd ? BST_CHECKED : BST_UNCHECKED);
    SetIntText(dlg, IDC_S_OSD_FONT, c.osdFontSize);
    CheckDlgButton(dlg, IDC_S_LINEAR, c.linearLightLanczos ? BST_CHECKED : BST_UNCHECKED);
    SetDoubleText(dlg, IDC_S_ANTIRING, c.antiRinging, L"%.2f");
    SendDlgItemMessageW(dlg, IDC_S_SCRUB_EDGE, CB_SETCURSEL, (WPARAM)std::clamp(c.scrubBarEdge, 0, 3), 0);
    CheckDlgButton(dlg, IDC_S_MULTI_INST, c.allowMultiInstance ? BST_CHECKED : BST_UNCHECKED);
    SetIntText(dlg, IDC_S_LENSSIZE, c.lensSizePx);
    SetDoubleText(dlg, IDC_S_LENSZOOM, c.lensZoom, L"%.2f");
    CheckDlgButton(dlg, IDC_S_GAMEPAD, c.gamepadEnabled ? BST_CHECKED : BST_UNCHECKED);

    LoadScrollProfileControls(dlg, c, scrollProfile);

    SetDoubleText(dlg, IDC_S_WTRATIO, c.autoWebtoonRatio, L"%.2f");
    SetIntText(dlg, IDC_S_WTWIDTH, c.webtoonFitWidthPct);
    SetIntText(dlg, IDC_S_WTGAP, c.webtoonGapPx);

    SetIntText(dlg, IDC_S_THCOLS, c.thumbColumn);
    SetIntText(dlg, IDC_S_THSIZE, c.thumbWidth);
    SetIntText(dlg, IDC_S_THPRELOAD, c.thumbPreloadPages);
    CheckDlgButton(dlg, IDC_S_WARMPARENT, c.warmParentThumbs ? BST_CHECKED : BST_UNCHECKED);
    SetIntText(dlg, IDC_S_T1MB, c.cacheDecodedMB);
    SetIntText(dlg, IDC_S_T2MB, c.cacheCompressedMB);
    SetIntText(dlg, IDC_S_VRAMMB, c.cacheVramMB);

    RefreshKeybindButtons(dlg, c, -1);

    SetDoubleText(dlg, IDC_S_PAD_SPD, c.padStickMaxSpeed, L"%.0f");
    SetDoubleText(dlg, IDC_S_PAD_ACCEL, c.padStickAccel, L"%.0f");
    SetDoubleText(dlg, IDC_S_PAD_DZ, c.padStickDeadzone, L"%.2f");
    SendDlgItemMessageW(dlg, IDC_S_PAD_XMODE, CB_SETCURSEL, (WPARAM)std::clamp(c.padStickXMode, 0, 1), 0);
    CheckDlgButton(dlg, IDC_S_PAD_DIAG, c.padAllowDiagonals ? BST_CHECKED : BST_UNCHECKED);
    SetIntText(dlg, IDC_S_PAD_DPAD_PCT, c.padDpadScrollPct);
    SetDoubleText(dlg, IDC_S_PAD_DPAD_ACC, c.padDpadAccel, L"%.0f");
    SetDoubleText(dlg, IDC_S_PAD_DPAD_MAX, c.padDpadMaxSpeed, L"%.0f");
    for (int i = 0; i < kPadMapCount; i++) {
        int val = std::clamp(c.*(kPadMapFields[i].member), 0, kPadActionCount - 1);
        SendDlgItemMessageW(dlg, IDC_S_PAD_MAP_BASE + i, CB_SETCURSEL, (WPARAM)val, 0);
    }
}

void ReadSettingsControls(HWND dlg, AppConfig& c, int scrollProfile) {
    int sm = (int)SendDlgItemMessageW(dlg, IDC_S_SCALE, CB_GETCURSEL, 0, 0);
    if (sm >= 0) c.scaleMode = sm;
    int ori = (int)SendDlgItemMessageW(dlg, IDC_S_ORIGIN, CB_GETCURSEL, 0, 0);
    if (ori >= 0) c.origin = ori;
    int vp = (int)SendDlgItemMessageW(dlg, IDC_S_VIEWPOS, CB_GETCURSEL, 0, 0);
    if (vp >= 0) c.viewingPosition = std::clamp(vp, 0, 6);
    c.twoPageMode = IsDlgButtonChecked(dlg, IDC_S_TWOPAGE) == BST_CHECKED ? 1 : 0;
    c.twoPageRtl = IsDlgButtonChecked(dlg, IDC_S_TWOPAGE_RTL) == BST_CHECKED ? 1 : 0;
    c.twoPageCoverSingle = IsDlgButtonChecked(dlg, IDC_S_COVER_SINGLE) == BST_CHECKED ? 1 : 0;
    c.showOsd = IsDlgButtonChecked(dlg, IDC_S_SHOW_OSD) == BST_CHECKED ? 1 : 0;
    c.osdFontSize = GetIntText(dlg, IDC_S_OSD_FONT, c.osdFontSize);
    c.linearLightLanczos = IsDlgButtonChecked(dlg, IDC_S_LINEAR) == BST_CHECKED ? 1 : 0;
    c.antiRinging = (float)GetDoubleText(dlg, IDC_S_ANTIRING, c.antiRinging);
    int se = (int)SendDlgItemMessageW(dlg, IDC_S_SCRUB_EDGE, CB_GETCURSEL, 0, 0);
    if (se >= 0) c.scrubBarEdge = std::clamp(se, 0, 3);
    c.allowMultiInstance = IsDlgButtonChecked(dlg, IDC_S_MULTI_INST) == BST_CHECKED ? 1 : 0;
    c.lensSizePx = GetIntText(dlg, IDC_S_LENSSIZE, c.lensSizePx);
    c.lensZoom = (float)GetDoubleText(dlg, IDC_S_LENSZOOM, c.lensZoom);
    c.gamepadEnabled = IsDlgButtonChecked(dlg, IDC_S_GAMEPAD) == BST_CHECKED ? 1 : 0;

    SaveScrollProfileControls(dlg, c, scrollProfile);

    c.autoWebtoonRatio = (float)GetDoubleText(dlg, IDC_S_WTRATIO, c.autoWebtoonRatio);
    c.webtoonFitWidthPct = GetIntText(dlg, IDC_S_WTWIDTH, c.webtoonFitWidthPct);
    c.webtoonGapPx = GetIntText(dlg, IDC_S_WTGAP, c.webtoonGapPx);

    c.thumbColumn = GetIntText(dlg, IDC_S_THCOLS, c.thumbColumn);
    int tsz = GetIntText(dlg, IDC_S_THSIZE, c.thumbWidth);
    c.thumbWidth = tsz;
    c.thumbHeight = tsz;
    c.thumbPreloadPages = GetIntText(dlg, IDC_S_THPRELOAD, c.thumbPreloadPages);
    c.warmParentThumbs = IsDlgButtonChecked(dlg, IDC_S_WARMPARENT) == BST_CHECKED ? 1 : 0;
    c.cacheDecodedMB = GetIntText(dlg, IDC_S_T1MB, c.cacheDecodedMB);
    c.cacheCompressedMB = GetIntText(dlg, IDC_S_T2MB, c.cacheCompressedMB);
    c.cacheVramMB = GetIntText(dlg, IDC_S_VRAMMB, c.cacheVramMB);

    c.padStickMaxSpeed = GetDoubleText(dlg, IDC_S_PAD_SPD, c.padStickMaxSpeed);
    c.padStickAccel = GetDoubleText(dlg, IDC_S_PAD_ACCEL, c.padStickAccel);
    c.padStickDeadzone = GetDoubleText(dlg, IDC_S_PAD_DZ, c.padStickDeadzone);
    int xm = (int)SendDlgItemMessageW(dlg, IDC_S_PAD_XMODE, CB_GETCURSEL, 0, 0);
    if (xm >= 0) c.padStickXMode = std::clamp(xm, 0, 1);
    c.padAllowDiagonals = IsDlgButtonChecked(dlg, IDC_S_PAD_DIAG) == BST_CHECKED ? 1 : 0;
    c.padDpadScrollPct = GetIntText(dlg, IDC_S_PAD_DPAD_PCT, c.padDpadScrollPct);
    c.padDpadAccel = GetDoubleText(dlg, IDC_S_PAD_DPAD_ACC, c.padDpadAccel);
    c.padDpadMaxSpeed = GetDoubleText(dlg, IDC_S_PAD_DPAD_MAX, c.padDpadMaxSpeed);
    for (int i = 0; i < kPadMapCount; i++) {
        int sel = (int)SendDlgItemMessageW(dlg, IDC_S_PAD_MAP_BASE + i, CB_GETCURSEL, 0, 0);
        if (sel >= 0 && sel < kPadActionCount) c.*(kPadMapFields[i].member) = sel;
    }
}

void AddTooltipW(HWND tt, HWND dlg, HWND target, const wchar_t* text) {
    if (!tt || !dlg || !target || !text) return;
    TOOLINFOW ti{};
    ti.cbSize = sizeof(TOOLINFOW);
    ti.hwnd = dlg;
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.uId = (UINT_PTR)target;
    ti.lpszText = const_cast<wchar_t*>(text);
    if (!SendMessageW(tt, TTM_ADDTOOLW, 0, (LPARAM)&ti)) {
        ti.cbSize = TTTOOLINFOW_V1_SIZE;
        SendMessageW(tt, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    }
}

HWND AddHelpBadge(HWND parent, HWND tt, HFONT boldFont, int x, int y, const wchar_t* tip, unsigned int dpi = 96) {
    HWND b = CreateWindowExW(0, L"STATIC", L"(?)",
                             WS_CHILD | WS_VISIBLE | SS_NOTIFY,
                             x, y, ScalePxForDpi(22, dpi), ScalePxForDpi(18, dpi), parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (b && boldFont) SendMessageW(b, WM_SETFONT, (WPARAM)boldFont, TRUE);
    AddTooltipW(tt, parent, b, tip);
    return b;
}

HWND AddCtrl(HWND parent, HFONT font, const wchar_t* cls, const wchar_t* text,
             DWORD style, int x, int y, int w, int h, int id = 0) {
    DWORD exStyle = 0;
    if (std::wcscmp(cls, L"EDIT") == 0) exStyle = WS_EX_CLIENTEDGE;
    else if (std::wcscmp(cls, L"BUTTON") == 0 && (style & BS_TYPEMASK) == BS_GROUPBOX) exStyle = WS_EX_TRANSPARENT;
    HWND c = CreateWindowExW(
        exStyle,
        cls, text, WS_CHILD | WS_VISIBLE | style,
        x, y, w, h, parent, (HMENU)(intptr_t)id, GetModuleHandleW(nullptr), nullptr);
    if (c && font) SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

HWND AddTabCtrl(SettingsState& st, int tabIdx, HFONT font, const wchar_t* cls, const wchar_t* text,
                DWORD style, int x, int y, int w, int h, int id = 0) {
    HWND c = AddCtrl(st.hwnd, font, cls, text, style, x, y, w, h, id);
    if (c && tabIdx >= 0 && tabIdx < kSettingsTabCount) st.tabCtrls[tabIdx].push_back(c);
    return c;
}

HWND AddTabHelpBadge(SettingsState& st, int tabIdx, HFONT boldFont, int x, int y, const wchar_t* tip) {
    HWND b = AddHelpBadge(st.hwnd, st.tooltip, boldFont, x, y, tip, st.dpi);
    if (b && tabIdx >= 0 && tabIdx < kSettingsTabCount) st.tabCtrls[tabIdx].push_back(b);
    return b;
}

void RunSettingsModalLoop(HWND owner, HWND dlg, SettingsState& st) {
    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (st.capturingKeyIdx >= 0 && (msg.message == WM_MBUTTONDOWN || msg.message == WM_XBUTTONDOWN)) {
            uint32_t vk = (msg.message == WM_MBUTTONDOWN)
                ? VK_MBUTTON
                : ((HIWORD(msg.wParam) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2);
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
            st.working.*(kKeybindFields[st.capturingKeyIdx].member) = MakeKeybind(vk, ctrl, shift, alt);
            st.capturingKeyIdx = -1;
            RefreshKeybindButtons(dlg, st.working, -1);
            continue;
        }
        if (st.capturingKeyIdx >= 0 && (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN)) {
            uint32_t vk = (uint32_t)msg.wParam;
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) {
                continue;
            }
            if (vk == VK_ESCAPE) {
                st.capturingKeyIdx = -1;
                RefreshKeybindButtons(dlg, st.working, -1);
                continue;
            }
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
            st.working.*(kKeybindFields[st.capturingKeyIdx].member) = MakeKeybind(vk, ctrl, shift, alt);
            st.capturingKeyIdx = -1;
            RefreshKeybindButtons(dlg, st.working, -1);
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            PostMessageW(dlg, WM_CLOSE, 0, 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (IsWindow(dlg)) DestroyWindow(dlg);
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (SettingsState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_NOTIFY:
            if (st && lp) {
                auto* hdr = (NMHDR*)lp;
                if (hdr->idFrom == IDC_S_TAB && hdr->code == TCN_SELCHANGE) {
                    int sel = (int)SendMessageW(st->tab, TCM_GETCURSEL, 0, 0);
                    SwitchSettingsTab(*st, sel);
                    return 0;
                }
                if (hdr->idFrom == IDC_S_SCROLL_TAB && hdr->code == TCN_SELCHANGE) {
                    int nextProf = std::clamp((int)SendMessageW(st->scrollTab, TCM_GETCURSEL, 0, 0), 0, 2);
                    if (st->scrollProfile != nextProf) {
                        SaveScrollProfileControls(hwnd, st->working, st->scrollProfile);
                        st->scrollProfile = nextProf;
                        g_lastScrollProfile = nextProf;
                        LoadScrollProfileControls(hwnd, st->working, nextProf);
                    }
                    return 0;
                }
            }
            break;
        case WM_COMMAND:
            if (!st) break;
            {
                int id = LOWORD(wp);
                if (id >= IDC_S_KB_BTN_BASE && id < IDC_S_KB_BTN_BASE + kKeybindCount) {
                    int idx = id - IDC_S_KB_BTN_BASE;
                    st->capturingKeyIdx = (st->capturingKeyIdx == idx) ? -1 : idx;
                    RefreshKeybindButtons(hwnd, st->working, st->capturingKeyIdx);
                    return 0;
                }
                if (id >= IDC_S_KB_CLR_BASE && id < IDC_S_KB_CLR_BASE + kKeybindCount) {
                    int idx = id - IDC_S_KB_CLR_BASE;
                    st->working.*(kKeybindFields[idx].member) = 0;
                    st->capturingKeyIdx = -1;
                    RefreshKeybindButtons(hwnd, st->working, -1);
                    return 0;
                }
                switch (id) {
                    case IDC_S_KB_RESET:
                        st->capturingKeyIdx = -1;
                        ResetDefaultKeybinds(st->working);
                        RefreshKeybindButtons(hwnd, st->working, -1);
                        return 0;
                    case IDC_S_PAD_RESET:
                        ResetDefaultControllerBindings(st->working);
                        SetDoubleText(hwnd, IDC_S_PAD_SPD, st->working.padStickMaxSpeed, L"%.0f");
                        SetDoubleText(hwnd, IDC_S_PAD_ACCEL, st->working.padStickAccel, L"%.0f");
                        SetDoubleText(hwnd, IDC_S_PAD_DZ, st->working.padStickDeadzone, L"%.2f");
                        SendDlgItemMessageW(hwnd, IDC_S_PAD_XMODE, CB_SETCURSEL, (WPARAM)st->working.padStickXMode, 0);
                        CheckDlgButton(hwnd, IDC_S_PAD_DIAG, st->working.padAllowDiagonals ? BST_CHECKED : BST_UNCHECKED);
                        SetIntText(hwnd, IDC_S_PAD_DPAD_PCT, st->working.padDpadScrollPct);
                        SetDoubleText(hwnd, IDC_S_PAD_DPAD_ACC, st->working.padDpadAccel, L"%.0f");
                        SetDoubleText(hwnd, IDC_S_PAD_DPAD_MAX, st->working.padDpadMaxSpeed, L"%.0f");
                        for (int i = 0; i < kPadMapCount; i++) {
                            int val = std::clamp(st->working.*(kPadMapFields[i].member), 0, kPadActionCount - 1);
                            SendDlgItemMessageW(hwnd, IDC_S_PAD_MAP_BASE + i, CB_SETCURSEL, (WPARAM)val, 0);
                        }
                        return 0;
                    case IDC_S_OK:
                    case IDOK:
                        ReadSettingsControls(hwnd, st->working, st->scrollProfile);
                        ClampConfig(st->working);
                        st->accepted = true;
                        st->done = true;
                        return 0;
                    case IDC_S_CANCEL:
                    case IDCANCEL:
                        st->done = true;
                        return 0;
                    case IDC_S_IMPORT: {
                        std::wstring p;
                        if (PickOpenIniFile(hwnd, p, L"Import Settings INI")) {
                            if (LoadConfigIni(p, st->working)) {
                                PopulateSettingsControls(hwnd, st->working, st->scrollProfile);
                                MessageBoxW(hwnd, L"Configuration loaded into dialog. Click OK to apply & save.",
                                            L"Import Config", MB_ICONINFORMATION);
                            } else {
                                MessageBoxW(hwnd, L"Failed to read INI file.", L"Import Config", MB_ICONERROR);
                            }
                        }
                        return 0;
                    }
                    case IDC_S_EXPORT: {
                        ReadSettingsControls(hwnd, st->working, st->scrollProfile);
                        ClampConfig(st->working);
                        std::wstring p;
                        if (PickSaveIniFile(hwnd, p, L"MangaMeeyaX64_config.ini")) {
                            if (SaveConfigIni(p, st->working)) {
                                MessageBoxW(hwnd, L"Configuration exported successfully.",
                                            L"Export Config", MB_ICONINFORMATION);
                            } else {
                                MessageBoxW(hwnd, L"Failed to write INI file.", L"Export Config", MB_ICONERROR);
                            }
                        }
                        return 0;
                    }
                }
            }
            break;
        case WM_CTLCOLORSTATIC:
            if (st && st->activeTab >= 0 && st->activeTab < kSettingsTabCount) {
                HWND ctrl = (HWND)lp;
                const auto& ctrls = st->tabCtrls[st->activeTab];
                if (ctrl != st->tab && ctrl != st->scrollTab &&
                    std::find(ctrls.begin(), ctrls.end(), ctrl) != ctrls.end()) {
                    wchar_t cls[16]{};
                    if (GetClassNameW(ctrl, cls, 16) > 0 && _wcsicmp(cls, L"EDIT") == 0) {
                        break;
                    }
                    HDC hdc = (HDC)wp;
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));
                    return (LRESULT)(st->tabPaneBrush ? st->tabPaneBrush : GetSysColorBrush(COLOR_WINDOW));
                }
            }
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void CenterOverOwner(HWND owner, int w, int h, int& outX, int& outY) {
    RECT rc{};
    if (owner && GetWindowRect(owner, &rc)) {
        outX = rc.left + ((rc.right - rc.left) - w) / 2;
        outY = rc.top + ((rc.bottom - rc.top) - h) / 2;
    } else {
        outX = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
        outY = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    }
    if (outX < 20) outX = 20;
    if (outY < 20) outY = 20;
}

} // namespace

void ShowImagePropertiesDialog(void* hwndOwner, const ImagePropsInfo& info) {
    EnsureCommonControls();
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PropsWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.lpszClassName = L"MMX64PropsDlg";
        RegisterClassExW(&wc);
        registered = true;
    }

    unsigned int dpi = GetWindowDpiSafe(hwndOwner);
    auto S = [dpi](int v) { return ScalePxForDpi(v, dpi); };

    int W = S(620), H = S(370);
    int X = 100, Y = 100;
    CenterOverOwner((HWND)hwndOwner, W, H, X, Y);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, L"MMX64PropsDlg", L"Image Properties",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, X, Y, W, H,
        (HWND)hwndOwner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) return;

    RECT cli{};
    GetClientRect(dlg, &cli);
    int cw = cli.right - cli.left;
    int ch = cli.bottom - cli.top;

    PropsState st;
    st.info = &info;
    SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);

    HFONT font = CreateUiFont(15, false, dpi);
    HWND lv = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_NOSORTHEADER | LVS_SINGLESEL | WS_TABSTOP,
        S(12), S(12), cw - S(24), ch - S(64), dlg, (HMENU)(intptr_t)IDC_PROPS_LIST, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(lv, WM_SETFONT, (WPARAM)font, TRUE);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_GRIDLINES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

    LVCOLUMNW col{};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = S(140);
    col.pszText = const_cast<wchar_t*>(L"Property");
    SendMessageW(lv, LVM_INSERTCOLUMNW, 0, (LPARAM)&col);
    col.cx = std::max(S(180), cw - S(24) - S(144));
    col.pszText = const_cast<wchar_t*>(L"Value");
    SendMessageW(lv, LVM_INSERTCOLUMNW, 1, (LPARAM)&col);

    wchar_t resBuf[128]{};
    std::swprintf(resBuf, 128, L"%dx%d 32[bpp] %s", info.srcW, info.srcH, info.formatLabel.c_str());
    wchar_t afBuf[128]{};
    std::swprintf(afBuf, 128, L"%dx%d 32[bpp]", info.afterFilterW, info.afterFilterH);
    wchar_t curBuf[128]{};
    std::swprintf(curBuf, 128, L"%dx%d 32[bpp]", info.currentDisplayW, info.currentDisplayH);
    wchar_t cacheBuf[128]{};
    std::swprintf(cacheBuf, 128, L"T1: %s [byte]   T2: %s [byte]",
                  FormatBytesWithCommasW(info.cacheDecodedBytes).c_str(),
                  FormatBytesWithCommasW(info.cacheCompressedBytes).c_str());
    wchar_t timeBuf[64]{};
    std::swprintf(timeBuf, 64, L"%.1f [ms]", info.decodeMs);

    int r = 0;
    AddLvRow(lv, r++, L"Filename", info.fileName);
    AddLvRow(lv, r++, L"Path", info.fullPath);
    AddLvRow(lv, r++, L"Size of file", FormatBytesWithCommasW(info.fileSizeBytes) + L" [byte]");
    AddLvRow(lv, r++, L"Changed", FormatFileTimeUtcLocalW(info.lastWriteUtc));
    AddLvRow(lv, r++, L"Resolution", resBuf);
    AddLvRow(lv, r++, L"After filter Res", afBuf);
    AddLvRow(lv, r++, L"Current R.", curBuf);
    AddLvRow(lv, r++, L"Size in Cache", cacheBuf);
    AddLvRow(lv, r++, L"Loading Time", timeBuf);
    AddLvRow(lv, r++, L"Container", info.archiveLabel);

    AddCtrl(dlg, font, L"BUTTON", L"Copy Name", BS_PUSHBUTTON | WS_TABSTOP, S(12), ch - S(40), S(110), S(28), IDC_PROPS_COPY_NAME);
    AddCtrl(dlg, font, L"BUTTON", L"Copy Path", BS_PUSHBUTTON | WS_TABSTOP, S(130), ch - S(40), S(110), S(28), IDC_PROPS_COPY_PATH);
    AddCtrl(dlg, font, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, cw - S(112), ch - S(40), S(100), S(28), IDC_PROPS_OK);

    RunModalLoop((HWND)hwndOwner, dlg, st.done);
    DeleteObject(font);
}

bool ShowSettingsDialog(void* hwndOwner, AppConfig& cfg, const std::wstring& activeConfigPath) {
    EnsureCommonControls();
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = SettingsWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.lpszClassName = L"MMX64SettingsDlg";
        RegisterClassExW(&wc);
        registered = true;
    }

    unsigned int dpi = GetWindowDpiSafe(hwndOwner);
    auto S = [dpi](int v) { return ScalePxForDpi(v, dpi); };

    int W = S(680), H = S(660);
    int X = 100, Y = 80;
    CenterOverOwner((HWND)hwndOwner, W, H, X, Y);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, L"MMX64SettingsDlg", L"MangaMeeyaX64 Settings",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, X, Y, W, H,
        (HWND)hwndOwner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) return false;

    RECT cli{};
    GetClientRect(dlg, &cli);
    int CW = cli.right - cli.left;
    int CH = cli.bottom - cli.top;

    SettingsState st;
    st.dpi = dpi;
    st.hwnd = dlg;
    st.working = cfg;
    st.configPath = activeConfigPath;
    // Match ComCtl32 v6 Win11 light TABP_PANE (#F9F9F9) without gray COLOR_BTNFACE (#F0F0F0) or bright #FFFFFF boxes.
    if (GetSysColor(COLOR_WINDOW) == RGB(255, 255, 255)) {
        st.tabPaneBrush = CreateSolidBrush(RGB(249, 249, 249));
        st.ownsTabPaneBrush = (st.tabPaneBrush != nullptr);
    } else {
        st.tabPaneBrush = GetSysColorBrush(COLOR_WINDOW);
    }
    SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);

    HWND tt = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                              WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                              CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                              dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (tt) {
        SetWindowPos(tt, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SendMessageW(tt, TTM_SETMAXTIPWIDTH, 0, S(380));
        SendMessageW(tt, TTM_SETDELAYTIME, TTDT_INITIAL, 120);
        SendMessageW(tt, TTM_SETDELAYTIME, TTDT_AUTOPOP, 20000);
        SendMessageW(tt, TTM_ACTIVATE, TRUE, 0);
    }
    st.tooltip = tt;

    HFONT font = CreateUiFont(14, false, dpi);
    HFONT bold = CreateUiFont(14, true, dpi);

    HWND tab = CreateWindowExW(0, WC_TABCONTROLW, L"",
                               WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP,
                               S(12), S(10), CW - S(24), CH - S(62), dlg, (HMENU)(intptr_t)IDC_S_TAB,
                               GetModuleHandleW(nullptr), nullptr);
    SendMessageW(tab, WM_SETFONT, (WPARAM)bold, TRUE);
    st.tab = tab;

    const wchar_t* kTabNames[kSettingsTabCount] = {
        L"General", L"Smooth Scroll", L"Webtoon", L"Memory", L"Keybinds", L"Controller"
    };
    for (int i = 0; i < kSettingsTabCount; i++) {
        TCITEMW tie{};
        tie.mask = TCIF_TEXT;
        tie.pszText = const_cast<wchar_t*>(kTabNames[i]);
        SendMessageW(tab, TCM_INSERTITEMW, (WPARAM)i, (LPARAM)&tie);
    }

    RECT pageRc = { S(12), S(10), S(12) + (CW - S(24)), S(10) + (CH - S(62)) };
    TabCtrl_AdjustRect(tab, FALSE, &pageRc);
    int px = pageRc.left + S(8);
    int py = pageRc.top + S(8);
    int pw = (pageRc.right - pageRc.left) - S(16);

    // --- Tab 0: General (Viewport & Display + Multiple Instances + Zoom Lens) ---
    AddTabCtrl(st, 0, bold, L"BUTTON", L"Viewport && Display", BS_GROUPBOX, px, py, pw, S(438));
    int gx = px + S(18), gy = py + S(30);
    AddTabCtrl(st, 0, font, L"STATIC", L"Scale mode:", 0, gx, gy, S(130), S(20));
    HWND cbScale = AddTabCtrl(st, 0, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, gx + S(140), gy - S(4), S(210), S(120), IDC_S_SCALE);
    SendMessageW(cbScale, CB_ADDSTRING, 0, (LPARAM)L"Original (100%)");
    SendMessageW(cbScale, CB_ADDSTRING, 0, (LPARAM)L"Fit Width");
    SendMessageW(cbScale, CB_ADDSTRING, 0, (LPARAM)L"Fit Window");

    gy += S(34);
    AddTabCtrl(st, 0, font, L"STATIC", L"Reading direction:", 0, gx, gy, S(130), S(20));
    HWND cbOri = AddTabCtrl(st, 0, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, gx + S(140), gy - S(4), S(210), S(120), IDC_S_ORIGIN);
    SendMessageW(cbOri, CB_ADDSTRING, 0, (LPARAM)L"Top-Left (LTR)");
    SendMessageW(cbOri, CB_ADDSTRING, 0, (LPARAM)L"Top-Right (RTL)");

    gy += S(34);
    AddTabCtrl(st, 0, font, L"STATIC", L"Viewing position:", 0, gx, gy, S(130), S(20));
    HWND cbVp = AddTabCtrl(st, 0, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, gx + S(140), gy - S(4), S(240), S(200), IDC_S_VIEWPOS);
    SendMessageW(cbVp, CB_ADDSTRING, 0, (LPARAM)L"Reading-Direction Dependent");
    SendMessageW(cbVp, CB_ADDSTRING, 0, (LPARAM)L"Center Left");
    SendMessageW(cbVp, CB_ADDSTRING, 0, (LPARAM)L"Center Right");
    SendMessageW(cbVp, CB_ADDSTRING, 0, (LPARAM)L"Center Horizontally");
    SendMessageW(cbVp, CB_ADDSTRING, 0, (LPARAM)L"Center Vertically");
    SendMessageW(cbVp, CB_ADDSTRING, 0, (LPARAM)L"Center Middle");
    SendMessageW(cbVp, CB_ADDSTRING, 0, (LPARAM)L"Pan Lock (hold last position)");
    AddTabHelpBadge(st, 0, bold, gx + S(388), gy,
                    L"Where each newly opened page starts scrolled. Center Horizontally (default) centers wide spreads while keeping portrait pages at the top. Pan Lock keeps the previous page's relative scroll %.");

    gy += S(34);
    AddTabCtrl(st, 0, font, L"BUTTON", L"Two-Page Spread Mode (D)", BS_AUTOCHECKBOX | WS_TABSTOP, gx, gy, S(290), S(22), IDC_S_TWOPAGE);
    AddTabCtrl(st, 0, font, L"BUTTON", L"Two-Page RTL (Right = First)", BS_AUTOCHECKBOX | WS_TABSTOP, gx + S(300), gy, S(270), S(22), IDC_S_TWOPAGE_RTL);
    gy += S(28);
    AddTabCtrl(st, 0, font, L"BUTTON", L"Cover Page Alone in Spread", BS_AUTOCHECKBOX | WS_TABSTOP, gx, gy, S(290), S(22), IDC_S_COVER_SINGLE);
    AddTabCtrl(st, 0, font, L"BUTTON", L"Show Archive Name Overlay (5s)", BS_AUTOCHECKBOX | WS_TABSTOP, gx + S(300), gy, S(270), S(22), IDC_S_SHOW_OSD);

    gy += S(34);
    AddTabCtrl(st, 0, font, L"STATIC", L"Overlay font px:", 0, gx, gy, S(130), S(20));
    AddTabCtrl(st, 0, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, gx + S(140), gy - S(3), S(72), S(24), IDC_S_OSD_FONT);

    gy += S(34);
    AddTabCtrl(st, 0, font, L"STATIC", L"Anti-ring (0.0-1.0):", 0, gx, gy, S(130), S(20));
    AddTabCtrl(st, 0, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, gx + S(140), gy - S(3), S(72), S(24), IDC_S_ANTIRING);
    AddTabHelpBadge(st, 0, bold, gx + S(220), gy,
                    L"Anti-ringing strength (0.00 to 1.00) when resizing with Lanczos-3. "
                    L"Suppresses bright white halos around crisp black manga ink lines. "
                    L"Keep at 1.00 for clean ink; lower toward 0.00 for slightly sharper edges with more ringing.");

    gy += S(34);
    AddTabCtrl(st, 0, font, L"BUTTON", L"Linear-Light Lanczos-3 (L)", BS_AUTOCHECKBOX | WS_TABSTOP, gx, gy, S(230), S(22), IDC_S_LINEAR);
    AddTabHelpBadge(st, 0, bold, gx + S(236), gy + S(1),
                    L"Resizes manga halftones in true linear brightness so gray screentones don't turn dark or muddy.");

    gy += S(34);
    AddTabCtrl(st, 0, font, L"STATIC", L"Jump/scrub bar:", 0, gx, gy, S(130), S(20));
    HWND cbScrub = AddTabCtrl(st, 0, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, gx + S(140), gy - S(4), S(160), S(120), IDC_S_SCRUB_EDGE);
    SendMessageW(cbScrub, CB_ADDSTRING, 0, (LPARAM)L"Off");
    SendMessageW(cbScrub, CB_ADDSTRING, 0, (LPARAM)L"Bottom");
    SendMessageW(cbScrub, CB_ADDSTRING, 0, (LPARAM)L"Left");
    SendMessageW(cbScrub, CB_ADDSTRING, 0, (LPARAM)L"Right");
    AddTabHelpBadge(st, 0, bold, gx + S(310), gy,
                    L"Auto-hiding page/progress bar (hover near the chosen edge to reveal, click or hold-drag to scrub).");

    gy += S(40);
    AddTabCtrl(st, 0, font, L"BUTTON", L"Allow Multiple Instances", BS_AUTOCHECKBOX | WS_TABSTOP, gx, gy, S(240), S(22), IDC_S_MULTI_INST);
    AddTabHelpBadge(st, 0, bold, gx + S(246), gy + S(1),
                    L"When unchecked, opening another file/archive reuses this window instead of spawning a second MangaMeeyaX64 process.");

    gy += S(38);
    AddTabCtrl(st, 0, font, L"STATIC", L"Zoom lens (px / x):", 0, gx, gy, S(130), S(20));
    AddTabCtrl(st, 0, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, gx + S(140), gy - S(3), S(72), S(24), IDC_S_LENSSIZE);
    AddTabCtrl(st, 0, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, gx + S(220), gy - S(3), S(72), S(24), IDC_S_LENSZOOM);
    AddTabHelpBadge(st, 0, bold, gx + S(300), gy,
                    L"Diameter (80-600 px) and magnification (1.2-8.0x) for the Zoom Lens (default: Middle Click; rebindable in Keybinds). "
                    L"Hold Ctrl+Scroll while the lens is active to adjust magnification live.");

    // --- Tab 1: Smooth Scroll (with inner Normal / Webtoon / Thumbnails profile tabs) ---
    HWND sTab = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD | WS_TABSTOP,
                                px, py, pw, S(372), dlg, (HMENU)(intptr_t)IDC_S_SCROLL_TAB,
                                GetModuleHandleW(nullptr), nullptr);
    SendMessageW(sTab, WM_SETFONT, (WPARAM)bold, TRUE);
    TCITEMW sti{};
    sti.mask = TCIF_TEXT;
    const wchar_t* sNames[3] = { L"Normal", L"Webtoon", L"Thumbnails" };
    for (int i = 0; i < 3; i++) {
        sti.pszText = const_cast<wchar_t*>(sNames[i]);
        SendMessageW(sTab, TCM_INSERTITEMW, (WPARAM)i, (LPARAM)&sti);
    }
    st.scrollTab = sTab;
    st.tabCtrls[1].push_back(sTab);

    int sx = px + S(20), sy = py + S(44);
    AddTabCtrl(st, 1, font, L"BUTTON", L"Smooth Scroll Enabled", BS_AUTOCHECKBOX | WS_TABSTOP, sx, sy, S(230), S(22), IDC_S_SMOOTH);
    AddTabHelpBadge(st, 1, bold, sx + S(238), sy + S(1),
                    L"Each tab (Normal, Webtoon, Thumbnails) stores its own independent scroll speed and feel. "
                    L"Arrow keys in Thumbnails move selection, so only Wheel/Accel/Max speed apply there.");

    sy += S(34);
    AddTabCtrl(st, 1, font, L"STATIC", L"Accel (px/s^2):", 0, sx, sy, S(140), S(20));
    AddTabCtrl(st, 1, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, sx + S(150), sy - S(3), S(110), S(24), IDC_S_ACCEL);

    sy += S(34);
    AddTabCtrl(st, 1, font, L"STATIC", L"Max speed (0=off):", 0, sx, sy, S(140), S(20));
    AddTabCtrl(st, 1, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, sx + S(150), sy - S(3), S(110), S(24), IDC_S_MAXSPD);
    AddTabHelpBadge(st, 1, bold, sx + S(268), sy,
                    L"Peak scroll velocity in pixels/sec (0 = uncapped). Also caps Hold-to-Scroll speed when Hold-to-Scroll is enabled.");

    sy += S(34);
    AddTabCtrl(st, 1, font, L"STATIC", L"Scroll unit:", 0, sx, sy, S(140), S(20));
    HWND cbUnit = AddTabCtrl(st, 1, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, sx + S(150), sy - S(4), S(180), S(120), IDC_S_SCROLLUNIT);
    SendMessageW(cbUnit, CB_ADDSTRING, 0, (LPARAM)L"% of Viewport");
    SendMessageW(cbUnit, CB_ADDSTRING, 0, (LPARAM)L"% of Image");
    SendMessageW(cbUnit, CB_ADDSTRING, 0, (LPARAM)L"Literal Pixels");
    AddTabHelpBadge(st, 1, bold, sx + S(340), sy,
                    L"% of Viewport = fraction of screen height. % of Image = fraction of whole page. Literal Pixels = exact pixel jump.");

    sy += S(36);
    AddTabCtrl(st, 1, font, L"STATIC", L"Key V / H / Wheel:", 0, sx, sy, S(140), S(20));
    AddTabCtrl(st, 1, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, sx + S(150), sy - S(3), S(56), S(24), IDC_S_KEYV);
    AddTabCtrl(st, 1, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, sx + S(214), sy - S(3), S(56), S(24), IDC_S_KEYH);
    AddTabCtrl(st, 1, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, sx + S(278), sy - S(3), S(56), S(24), IDC_S_WHEELV);
    AddTabHelpBadge(st, 1, bold, sx + S(344), sy,
                    L"How far each tap scrolls (using Scroll unit above):\n"
                    L"- Key V = Up / Down arrow keys\n"
                    L"- Key H = Left / Right arrows (when zoomed wider than the window)\n"
                    L"- Wheel = mouse wheel notch");

    sy += S(38);
    AddTabCtrl(st, 1, font, L"BUTTON", L"Hold-to-Scroll (Override Windows)", BS_AUTOCHECKBOX | WS_TABSTOP, sx, sy, S(265), S(22), IDC_S_HOLDEN);
    AddTabHelpBadge(st, 1, bold, sx + S(272), sy + S(1),
                    L"Replaces Windows' built-in key-repeat pause when holding arrow keys. "
                    L"Speed smoothly ramps up to Hold speed, always capped by Max speed (if > 0).");

    sy += S(32);
    AddTabCtrl(st, 1, font, L"STATIC", L"Hold delay (ms):", 0, sx, sy, S(140), S(20));
    AddTabCtrl(st, 1, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, sx + S(150), sy - S(3), S(86), S(24), IDC_S_HOLDDELAY);

    sy += S(32);
    AddTabCtrl(st, 1, font, L"STATIC", L"Hold speed (px/s):", 0, sx, sy, S(140), S(20));
    AddTabCtrl(st, 1, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, sx + S(150), sy - S(3), S(86), S(24), IDC_S_HOLDSPD);
    AddTabHelpBadge(st, 1, bold, sx + S(246), sy,
                    L"Target pixels/sec while holding an arrow key with Hold-to-Scroll enabled. Automatically capped by Max speed when Max speed > 0.");

    // --- Tab 2: Webtoon ---
    AddTabCtrl(st, 2, bold, L"BUTTON", L"Webtoon Strip Mode (W)", BS_GROUPBOX, px, py, pw, S(220));
    int wx = px + S(18), wy = py + S(34);
    AddTabCtrl(st, 2, font, L"STATIC", L"Auto-detect ratio (0=off):", 0, wx, wy, S(175), S(20));
    AddTabCtrl(st, 2, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, wx + S(185), wy - S(3), S(86), S(24), IDC_S_WTRATIO);
    AddTabHelpBadge(st, 2, bold, wx + S(281), wy,
                    L"If a page is tall and skinny (height / width >= this number), Webtoon vertical strip mode turns on automatically. Set 0 to disable.");

    wy += S(38);
    AddTabCtrl(st, 2, font, L"STATIC", L"Column width (%):", 0, wx, wy, S(175), S(20));
    AddTabCtrl(st, 2, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, wx + S(185), wy - S(3), S(86), S(24), IDC_S_WTWIDTH);
    AddTabHelpBadge(st, 2, bold, wx + S(281), wy,
                    L"How wide the strip is compared to your window. 100 = fills screen width; 60-75 = comfy centered column on wide monitors.");

    wy += S(38);
    AddTabCtrl(st, 2, font, L"STATIC", L"Page gap (px):", 0, wx, wy, S(175), S(20));
    AddTabCtrl(st, 2, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, wx + S(185), wy - S(3), S(86), S(24), IDC_S_WTGAP);
    AddTabHelpBadge(st, 2, bold, wx + S(281), wy,
                    L"Empty space between stitched images in Webtoon mode. 0 = images touch seamlessly like one continuous scroll.");

    wy += S(46);
    AddTabCtrl(st, 2, font, L"STATIC",
               L"Tip: Webtoon scroll speed, Max speed, and Hold-to-Scroll are configured under Smooth Scroll -> Webtoon.",
               0, wx, wy, pw - S(36), S(36));

    // --- Tab 3: Memory & Thumbnails ---
    AddTabCtrl(st, 3, bold, L"BUTTON", L"Thumbnails && Memory", BS_GROUPBOX, px, py, pw, S(340));
    int mx = px + S(18), my = py + S(32);
    AddTabCtrl(st, 3, font, L"STATIC", L"Grid columns:", 0, mx, my, S(175), S(20));
    AddTabCtrl(st, 3, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, mx + S(185), my - S(3), S(86), S(24), IDC_S_THCOLS);

    my += S(34);
    AddTabCtrl(st, 3, font, L"STATIC", L"Thumbnail size (px):", 0, mx, my, S(175), S(20));
    AddTabCtrl(st, 3, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, mx + S(185), my - S(3), S(86), S(24), IDC_S_THSIZE);

    my += S(34);
    AddTabCtrl(st, 3, font, L"STATIC", L"Thumbnail scroll feel is configured under Smooth Scroll -> Thumbnails.",
               0, mx, my, pw - S(36), S(22));

    my += S(34);
    AddTabCtrl(st, 3, font, L"STATIC", L"Preload pages/zip:", 0, mx, my, S(175), S(20));
    AddTabCtrl(st, 3, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, mx + S(185), my - S(3), S(86), S(24), IDC_S_THPRELOAD);
    AddTabHelpBadge(st, 3, bold, mx + S(281), my,
                    L"While browsing thumbnails, quietly pre-loads the cover (Tier-1) and next pages (Tier-2 compressed) of visible zips for instant opening.");

    my += S(34);
    AddTabCtrl(st, 3, font, L"BUTTON", L"Preload parent folder thumbnails", BS_AUTOCHECKBOX | WS_TABSTOP, mx, my, S(270), S(22), IDC_S_WARMPARENT);
    AddTabHelpBadge(st, 3, bold, mx + S(281), my + S(1),
                    L"While reading, quietly caches thumbnails for the parent folder in SQLite so Backspace opens the grid immediately.");

    my += S(38);
    AddTabCtrl(st, 3, font, L"STATIC", L"Tier-1 Decoded (MB):", 0, mx, my, S(175), S(20));
    AddTabCtrl(st, 3, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, mx + S(185), my - S(3), S(96), S(24), IDC_S_T1MB);
    AddTabHelpBadge(st, 3, bold, mx + S(291), my,
                    L"Regular RAM storing ready-to-draw pages for instant 0 ms flips. Higher = more pages stay instant; lower = less RAM used.");

    my += S(34);
    AddTabCtrl(st, 3, font, L"STATIC", L"Tier-2 Archive (MB):", 0, mx, my, S(175), S(20));
    AddTabCtrl(st, 3, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, mx + S(185), my - S(3), S(96), S(24), IDC_S_T2MB);
    AddTabHelpBadge(st, 3, bold, mx + S(291), my,
                    L"Regular RAM storing raw zipped files (JPG/WebP/PNG) already pulled out of .zip/.7z/.rar so we don't unpack them twice.");

    my += S(34);
    AddTabCtrl(st, 3, font, L"STATIC", L"VRAM Tiles (MB):", 0, mx, my, S(175), S(20));
    AddTabCtrl(st, 3, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, mx + S(185), my - S(3), S(96), S(24), IDC_S_VRAMMB);
    AddTabHelpBadge(st, 3, bold, mx + S(291), my,
                    L"Graphics card memory holding crisp resized pictures so scrolling stays sharp and shimmer-free.");

    // --- Tab 4: Keybinds (28 actions, 2 columns x 14 rows) ---
    AddTabCtrl(st, 4, font, L"STATIC",
               L"Click a key button, press a key or middle/side mouse click (Esc cancels).\nMouse: L=next, R=prev, X1/X2=menu.",
               0, px + S(4), py + S(2), pw - S(142), S(36));
    AddTabCtrl(st, 4, font, L"BUTTON", L"Reset Defaults", BS_PUSHBUTTON | WS_TABSTOP,
               px + pw - S(130), py + S(5), S(126), S(26), IDC_S_KB_RESET);

    int colW = (pw - S(18)) / 2;
    for (int i = 0; i < kKeybindCount; i++) {
        int col = i / 14;
        int row = i % 14;
        int bx = px + S(4) + col * (colW + S(14));
        int by = py + S(46) + row * S(30);
        AddTabCtrl(st, 4, font, L"STATIC", kKeybindFields[i].label, 0, bx, by + S(3), S(146), S(20));
        AddTabCtrl(st, 4, font, L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP,
                   bx + S(150), by, S(114), S(24), IDC_S_KB_BTN_BASE + i);
        AddTabCtrl(st, 4, font, L"BUTTON", L"x", BS_PUSHBUTTON | WS_TABSTOP,
                   bx + S(268), by, S(24), S(24), IDC_S_KB_CLR_BASE + i);
    }

    // --- Tab 5: Controller (XInput physics + remappable buttons) ---
    AddTabCtrl(st, 5, bold, L"BUTTON", L"Controller Settings && Sensitivity", BS_GROUPBOX, px, py, pw, S(182));
    int cx = px + S(14), cy = py + S(24);
    AddTabCtrl(st, 5, font, L"BUTTON", L"Enable XInput Gamepad", BS_AUTOCHECKBOX | WS_TABSTOP, cx, cy, S(220), S(22), IDC_S_GAMEPAD);
    AddTabHelpBadge(st, 5, bold, cx + S(226), cy + S(1),
                    L"Dynamically loads xinput1_4.dll for Xbox / Steam Deck / XInput controllers. Uses 0% CPU when disconnected or unfocused.");
    AddTabCtrl(st, 5, font, L"BUTTON", L"Reset Defaults", BS_PUSHBUTTON | WS_TABSTOP,
               px + pw - S(140), cy - S(2), S(126), S(26), IDC_S_PAD_RESET);

    cy += S(32);
    AddTabCtrl(st, 5, font, L"STATIC", L"Stick max speed (px/s):", 0, cx, cy + S(2), S(152), S(20));
    AddTabCtrl(st, 5, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, cx + S(156), cy - S(1), S(76), S(24), IDC_S_PAD_SPD);
    AddTabCtrl(st, 5, font, L"STATIC", L"Stick accel (px/s^2):", 0, cx + S(260), cy + S(2), S(134), S(20));
    AddTabCtrl(st, 5, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, cx + S(400), cy - S(1), S(86), S(24), IDC_S_PAD_ACCEL);

    cy += S(32);
    AddTabCtrl(st, 5, font, L"STATIC", L"Stick deadzone (0.05-0.55):", 0, cx, cy + S(2), S(168), S(20));
    AddTabCtrl(st, 5, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, cx + S(172), cy - S(1), S(60), S(24), IDC_S_PAD_DZ);
    AddTabCtrl(st, 5, font, L"STATIC", L"Left stick X:", 0, cx + S(260), cy + S(2), S(96), S(20));
    HWND cbStickX = AddTabCtrl(st, 5, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, cx + S(358), cy - S(2), S(174), S(100), IDC_S_PAD_XMODE);
    SendMessageW(cbStickX, CB_ADDSTRING, 0, (LPARAM)L"Prev / Next Page");
    SendMessageW(cbStickX, CB_ADDSTRING, 0, (LPARAM)L"Pan Horizontal");

    cy += S(32);
    AddTabCtrl(st, 5, font, L"STATIC", L"D-Pad step (%):", 0, cx, cy + S(2), S(112), S(20));
    AddTabCtrl(st, 5, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, cx + S(114), cy - S(1), S(56), S(24), IDC_S_PAD_DPAD_PCT);
    AddTabCtrl(st, 5, font, L"STATIC", L"D-Pad accel:", 0, cx + S(190), cy + S(2), S(92), S(20));
    AddTabCtrl(st, 5, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, cx + S(284), cy - S(1), S(84), S(24), IDC_S_PAD_DPAD_ACC);
    AddTabCtrl(st, 5, font, L"STATIC", L"Max:", 0, cx + S(388), cy + S(2), S(38), S(20));
    AddTabCtrl(st, 5, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, cx + S(428), cy - S(1), S(84), S(24), IDC_S_PAD_DPAD_MAX);

    cy += S(30);
    AddTabCtrl(st, 5, font, L"BUTTON", L"Allow diagonal inputs (D-Pad / Left Stick)",
               BS_AUTOCHECKBOX | WS_TABSTOP, cx, cy, S(300), S(22), IDC_S_PAD_DIAG);
    AddTabHelpBadge(st, 5, bold, cx + S(306), cy + S(1),
                    L"Off by default: while holding one direction (e.g. Down), overlapping directions (e.g. Left) "
                    L"are ignored so thumb roll does not flip pages. Enable to allow simultaneous diagonals.");

    int my0 = py + S(192);
    AddTabCtrl(st, 5, bold, L"BUTTON", L"Button Mapping (Image View)", BS_GROUPBOX, px, my0, pw, S(250));
    int pColW = (pw - S(24)) / 2;
    for (int i = 0; i < kPadMapCount; i++) {
        int col = i / 7;
        int row = i % 7;
        int bx = px + S(14) + col * (pColW + S(8));
        int by = my0 + S(26) + row * S(31);
        AddTabCtrl(st, 5, font, L"STATIC", kPadMapFields[i].label, 0, bx, by + S(3), S(92), S(20));
        HWND cb = AddTabCtrl(st, 5, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP,
                             bx + S(96), by - S(1), S(184), S(220), IDC_S_PAD_MAP_BASE + i);
        for (int a = 0; a < kPadActionCount; a++) {
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)kPadActionNames[a]);
        }
    }
    AddTabCtrl(st, 5, font, L"STATIC",
               L"Thumbnails: D-Pad always moves selection like arrow keys; A opens, B goes back, LT/RT hops folders. (Steam Deck trackpad = mouse.)",
               0, px + S(6), my0 + S(258), pw - S(12), S(48));

    // Bottom buttons (always visible outside tabs)
    AddCtrl(dlg, font, L"BUTTON", L"Import INI...", BS_PUSHBUTTON | WS_TABSTOP, S(12), CH - S(42), S(110), S(30), IDC_S_IMPORT);
    AddCtrl(dlg, font, L"BUTTON", L"Export INI...", BS_PUSHBUTTON | WS_TABSTOP, S(130), CH - S(42), S(110), S(30), IDC_S_EXPORT);
    AddCtrl(dlg, font, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, CW - S(224), CH - S(42), S(100), S(30), IDC_S_OK);
    AddCtrl(dlg, font, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, CW - S(114), CH - S(42), S(100), S(30), IDC_S_CANCEL);

    // Keep Z-order strictly: [tab controls] > [inner scrollTab] > [outer tab].
    if (st.scrollTab) SetWindowPos(st.scrollTab, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (st.tab) SetWindowPos(st.tab, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    st.scrollProfile = g_lastScrollProfile;
    if (st.scrollTab) SendMessageW(st.scrollTab, TCM_SETCURSEL, (WPARAM)st.scrollProfile, 0);
    PopulateSettingsControls(dlg, st.working, st.scrollProfile);
    SendMessageW(st.tab, TCM_SETCURSEL, (WPARAM)g_lastSettingsTab, 0);
    SwitchSettingsTab(st, g_lastSettingsTab);
    RunSettingsModalLoop((HWND)hwndOwner, dlg, st);
    if (st.ownsTabPaneBrush && st.tabPaneBrush) DeleteObject(st.tabPaneBrush);
    DeleteObject(font);
    DeleteObject(bold);

    if (st.accepted) {
        cfg = st.working;
        SaveConfigIni(activeConfigPath, cfg);
        return true;
    }
    return false;
}

// 3. Image-Only File Associations Dialog
namespace {

enum AssocCtrlId : int {
    IDC_A_CHECK_BASE = 5100,
    IDC_A_SELECT_ALL = 5201,
    IDC_A_CLEAR_ALL  = 5202,
    IDC_A_DEFAULTAPPS = 5203,
    IDC_A_APPLY      = 5204,
    IDC_A_CANCEL     = 5205,
};

struct AssocDialogState {
    std::wstring exePath;
    size_t count = 0;
    bool done = false;
    bool applied = false;
};

LRESULT CALLBACK AssocDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (AssocDialogState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = (CREATESTRUCTW*)lp;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return TRUE;
        }
        case WM_COMMAND: {
            if (!st) break;
            WORD id = LOWORD(wp);
            if (id == IDC_A_SELECT_ALL) {
                for (size_t i = 0; i < st->count; i++) {
                    CheckDlgButton(hwnd, (int)(IDC_A_CHECK_BASE + i), BST_CHECKED);
                }
                return 0;
            }
            if (id == IDC_A_CLEAR_ALL) {
                for (size_t i = 0; i < st->count; i++) {
                    CheckDlgButton(hwnd, (int)(IDC_A_CHECK_BASE + i), BST_UNCHECKED);
                }
                return 0;
            }
            if (id == IDC_A_DEFAULTAPPS) {
                OpenWindowsDefaultAppsSettings();
                return 0;
            }
            if (id == IDC_A_APPLY || id == IDOK) {
                const auto& exts = GetSupportedImageAssocExtensions();
                std::vector<std::wstring> selected;
                for (size_t i = 0; i < exts.size(); i++) {
                    if (IsDlgButtonChecked(hwnd, (int)(IDC_A_CHECK_BASE + i)) == BST_CHECKED) {
                        selected.push_back(exts[i].ext);
                    }
                }
                std::string err;
                if (!ApplyImageFileAssociations(st->exePath, selected, err)) {
                    MessageBoxW(hwnd, Utf8ToWide(err).c_str(), L"File Associations Error", MB_ICONERROR);
                    return 0;
                }
                st->applied = true;
                st->done = true;
                if (!selected.empty()) {
                    wchar_t msgBuf[256]{};
                    swprintf(msgBuf, 256,
                             L"Registered %zu image extension(s) for MangaMeeyaX64.\n\n"
                             L"On Windows 10/11, confirm the default in Settings -> Default Apps "
                             L"(click 'Open Default Apps') or via Explorer -> Open with -> Always.",
                             selected.size());
                    MessageBoxW(hwnd, msgBuf, L"Image File Associations", MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, L"Removed all MangaMeeyaX64 image file associations.",
                                L"Image File Associations", MB_ICONINFORMATION);
                }
                return 0;
            }
            if (id == IDC_A_CANCEL || id == IDCANCEL) {
                st->done = true;
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            if (st) st->done = true;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool ShowFileAssociationsDialog(void* hwndOwner, const std::wstring& exePath) {
    static bool s_reg = false;
    if (!s_reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = AssocDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"MMX64_AssocDlg";
        RegisterClassExW(&wc);
        s_reg = true;
    }

    const auto& exts = GetSupportedImageAssocExtensions();
    auto current = GetCurrentlyAssociatedImageExtensions();

    AssocDialogState st;
    st.exePath = exePath;
    st.count = exts.size();

    unsigned int dpi = GetWindowDpiSafe(hwndOwner);
    auto S = [dpi](int v) { return ScalePxForDpi(v, dpi); };

    const int W = S(600);
    const int H = S(456);
    RECT ownerRc{};
    if (hwndOwner) GetWindowRect((HWND)hwndOwner, &ownerRc);
    else SystemParametersInfoW(SPI_GETWORKAREA, 0, &ownerRc, 0);
    int X = ownerRc.left + ((ownerRc.right - ownerRc.left) - W) / 2;
    int Y = ownerRc.top + ((ownerRc.bottom - ownerRc.top) - H) / 2;
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MMX64_AssocDlg",
        L"Associate Image Extensions",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        X, Y, W, H,
        (HWND)hwndOwner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;

    RECT cli{};
    GetClientRect(dlg, &cli);
    int cw = cli.right - cli.left;
    int ch = cli.bottom - cli.top;

    HFONT font = CreateUiFont(14, false, dpi);
    HFONT bold = CreateUiFont(14, true, dpi);

    AddCtrl(dlg, bold, L"STATIC", L"Choose image formats to associate with MangaMeeyaX64:", 0, S(16), S(14), cw - S(32), S(22));
    AddCtrl(dlg, font, L"BUTTON", L"Image Extensions", BS_GROUPBOX, S(14), S(40), cw - S(28), S(222));

    const int half = (int)((exts.size() + 1) / 2);
    const int colW = (cw - S(64)) / 2;
    for (size_t i = 0; i < exts.size(); i++) {
        int col = ((int)i < half) ? 0 : 1;
        int row = ((int)i < half) ? (int)i : ((int)i - half);
        int cx = (col == 0) ? S(28) : (S(36) + colW);
        int cy = S(66) + row * S(23);
        AddCtrl(dlg, font, L"BUTTON", exts[i].label.c_str(), BS_AUTOCHECKBOX | WS_TABSTOP,
                cx, cy, colW, S(21), (int)(IDC_A_CHECK_BASE + i));
        bool isChecked = false;
        for (const auto& cur : current) {
            if (_wcsicmp(cur.c_str(), exts[i].ext.c_str()) == 0) { isChecked = true; break; }
        }
        if (isChecked) CheckDlgButton(dlg, (int)(IDC_A_CHECK_BASE + i), BST_CHECKED);
    }

    AddCtrl(dlg, font, L"STATIC",
            L"Note: Archives (.zip/.rar/.7z/.epub) are excluded — they stay right-click only.\n"
            L"After clicking Apply, click 'Open Default Apps' to jump straight to MangaMeeyaX64's\n"
            L"extension list, or right-click an image -> Open with -> Always.",
            0, S(16), S(272), cw - S(32), S(54));

    int row1Y = ch - S(78);
    int row2Y = ch - S(42);
    AddCtrl(dlg, font, L"BUTTON", L"Select All", BS_PUSHBUTTON | WS_TABSTOP, S(14), row1Y, S(96), S(26), IDC_A_SELECT_ALL);
    AddCtrl(dlg, font, L"BUTTON", L"Clear All", BS_PUSHBUTTON | WS_TABSTOP, S(118), row1Y, S(96), S(26), IDC_A_CLEAR_ALL);
    AddCtrl(dlg, font, L"BUTTON", L"Open Default Apps", BS_PUSHBUTTON | WS_TABSTOP, cw - S(170), row1Y, S(156), S(26), IDC_A_DEFAULTAPPS);

    AddCtrl(dlg, font, L"BUTTON", L"Apply", BS_DEFPUSHBUTTON | WS_TABSTOP, cw - S(216), row2Y, S(96), S(28), IDC_A_APPLY);
    AddCtrl(dlg, font, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, cw - S(110), row2Y, S(96), S(28), IDC_A_CANCEL);

    RunModalLoop((HWND)hwndOwner, dlg, st.done);
    DeleteObject(font);
    DeleteObject(bold);
    return st.applied;
}

} // namespace mm
