#include "dialogs.h"
#include "path_sort.h"
#include "shell_os.h"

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

HFONT CreateUiFont(int ptHeight, bool bold = false) {
    return CreateFontW(-ptHeight, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE,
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

// 3. Settings Dialog
enum SettingsCtrlId : int {
    IDC_S_SCALE = 3001,
    IDC_S_ORIGIN = 3002,
    IDC_S_TWOPAGE = 3003,
    IDC_S_TWOPAGE_RTL = 3004,
    IDC_S_COVER_SINGLE = 3005,
    IDC_S_SHOW_OSD = 3006,
    IDC_S_OSD_FONT = 3007,
    IDC_S_LINEAR = 3008,
    IDC_S_ANTIRING = 3009,

    IDC_S_SMOOTH = 3010,
    IDC_S_ACCEL = 3011,
    IDC_S_MAXSPD = 3012,
    IDC_S_SCROLLUNIT = 3013,
    IDC_S_KEYV = 3014,
    IDC_S_KEYH = 3015,
    IDC_S_WHEELV = 3016,
    IDC_S_HOLDEN = 3017,
    IDC_S_HOLDDELAY = 3018,
    IDC_S_PROF_NORMAL = 3040,
    IDC_S_PROF_WEBTOON = 3041,

    IDC_S_WTRATIO = 3019,
    IDC_S_WTWIDTH = 3020,
    IDC_S_WTGAP = 3023,

    IDC_S_THCOLS = 3024,
    IDC_S_THSIZE = 3025,
    IDC_S_THPRELOAD = 3026,
    IDC_S_WARMPARENT = 3027,
    IDC_S_T1MB = 3028,
    IDC_S_T2MB = 3029,
    IDC_S_VRAMMB = 3030,
    IDC_S_MULTI_INST = 3031,

    IDC_S_IMPORT = 3101,
    IDC_S_EXPORT = 3102,
    IDC_S_OK = 3103,
    IDC_S_CANCEL = 3104,
};

struct SettingsState {
    bool done = false;
    bool accepted = false;
    bool editingWebtoonProfile = false;
    HWND hwnd = nullptr;
    HWND tooltip = nullptr;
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

void LoadScrollProfileControls(HWND dlg, const AppConfig& c, bool webtoon) {
    CheckDlgButton(dlg, IDC_S_PROF_NORMAL, !webtoon ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_S_PROF_WEBTOON, webtoon ? BST_CHECKED : BST_UNCHECKED);
    if (!webtoon) {
        CheckDlgButton(dlg, IDC_S_SMOOTH, c.smoothScroll ? BST_CHECKED : BST_UNCHECKED);
        SetDoubleText(dlg, IDC_S_ACCEL, c.smoothScrollAccel, L"%.0f");
        SetDoubleText(dlg, IDC_S_MAXSPD, c.maxSpeedPxPerSec, L"%.0f");
        SendDlgItemMessageW(dlg, IDC_S_SCROLLUNIT, CB_SETCURSEL, (WPARAM)c.scrollUnit, 0);
        SetIntText(dlg, IDC_S_KEYV, c.keyBoardVScrollSpeed);
        SetIntText(dlg, IDC_S_KEYH, c.keyBoardHScrollSpeed);
        SetIntText(dlg, IDC_S_WHEELV, c.mouseWheelVScrollSpeed);
        CheckDlgButton(dlg, IDC_S_HOLDEN, c.holdToScrollEnabled ? BST_CHECKED : BST_UNCHECKED);
        SetIntText(dlg, IDC_S_HOLDDELAY, c.holdDelayMs);
    } else {
        CheckDlgButton(dlg, IDC_S_SMOOTH, c.wtSmoothScroll ? BST_CHECKED : BST_UNCHECKED);
        SetDoubleText(dlg, IDC_S_ACCEL, c.wtSmoothScrollAccel, L"%.0f");
        SetDoubleText(dlg, IDC_S_MAXSPD, c.wtMaxSpeedPxPerSec, L"%.0f");
        SendDlgItemMessageW(dlg, IDC_S_SCROLLUNIT, CB_SETCURSEL, (WPARAM)c.wtScrollUnit, 0);
        SetIntText(dlg, IDC_S_KEYV, c.webtoonScrollStepPct);
        SetIntText(dlg, IDC_S_KEYH, c.wtKeyBoardHScrollSpeed);
        SetIntText(dlg, IDC_S_WHEELV, c.webtoonWheelStepPct);
        CheckDlgButton(dlg, IDC_S_HOLDEN, c.wtHoldToScrollEnabled ? BST_CHECKED : BST_UNCHECKED);
        SetIntText(dlg, IDC_S_HOLDDELAY, c.wtHoldDelayMs);
    }
}

void SaveScrollProfileControls(HWND dlg, AppConfig& c, bool webtoon) {
    int sm = IsDlgButtonChecked(dlg, IDC_S_SMOOTH) == BST_CHECKED ? 1 : 0;
    double ac = GetDoubleText(dlg, IDC_S_ACCEL, webtoon ? c.wtSmoothScrollAccel : c.smoothScrollAccel);
    double mx = GetDoubleText(dlg, IDC_S_MAXSPD, webtoon ? c.wtMaxSpeedPxPerSec : c.maxSpeedPxPerSec);
    int su = (int)SendDlgItemMessageW(dlg, IDC_S_SCROLLUNIT, CB_GETCURSEL, 0, 0);
    int kv = GetIntText(dlg, IDC_S_KEYV, webtoon ? c.webtoonScrollStepPct : c.keyBoardVScrollSpeed);
    int kh = GetIntText(dlg, IDC_S_KEYH, webtoon ? c.wtKeyBoardHScrollSpeed : c.keyBoardHScrollSpeed);
    int wv = GetIntText(dlg, IDC_S_WHEELV, webtoon ? c.webtoonWheelStepPct : c.mouseWheelVScrollSpeed);
    int he = IsDlgButtonChecked(dlg, IDC_S_HOLDEN) == BST_CHECKED ? 1 : 0;
    int hd = GetIntText(dlg, IDC_S_HOLDDELAY, webtoon ? c.wtHoldDelayMs : c.holdDelayMs);
    if (!webtoon) {
        c.smoothScroll = sm;
        c.smoothScrollAccel = ac;
        c.maxSpeedPxPerSec = mx;
        if (su >= 0) c.scrollUnit = su;
        c.keyBoardVScrollSpeed = kv;
        c.keyBoardHScrollSpeed = kh;
        c.mouseWheelVScrollSpeed = wv;
        c.holdToScrollEnabled = he;
        c.holdDelayMs = hd;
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
    }
}

void PopulateSettingsControls(HWND dlg, const AppConfig& c, bool webtoonProfile) {
    SendDlgItemMessageW(dlg, IDC_S_SCALE, CB_SETCURSEL, (WPARAM)c.scaleMode, 0);
    SendDlgItemMessageW(dlg, IDC_S_ORIGIN, CB_SETCURSEL, (WPARAM)c.origin, 0);
    CheckDlgButton(dlg, IDC_S_TWOPAGE, c.twoPageMode ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_S_TWOPAGE_RTL, c.twoPageRtl ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_S_COVER_SINGLE, c.twoPageCoverSingle ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_S_SHOW_OSD, c.showOsd ? BST_CHECKED : BST_UNCHECKED);
    SetIntText(dlg, IDC_S_OSD_FONT, c.osdFontSize);
    CheckDlgButton(dlg, IDC_S_LINEAR, c.linearLightLanczos ? BST_CHECKED : BST_UNCHECKED);
    SetDoubleText(dlg, IDC_S_ANTIRING, c.antiRinging, L"%.2f");

    LoadScrollProfileControls(dlg, c, webtoonProfile);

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
    CheckDlgButton(dlg, IDC_S_MULTI_INST, c.allowMultiInstance ? BST_CHECKED : BST_UNCHECKED);
}

void ReadSettingsControls(HWND dlg, AppConfig& c, bool webtoonProfile) {
    int sm = (int)SendDlgItemMessageW(dlg, IDC_S_SCALE, CB_GETCURSEL, 0, 0);
    if (sm >= 0) c.scaleMode = sm;
    int ori = (int)SendDlgItemMessageW(dlg, IDC_S_ORIGIN, CB_GETCURSEL, 0, 0);
    if (ori >= 0) c.origin = ori;
    c.twoPageMode = IsDlgButtonChecked(dlg, IDC_S_TWOPAGE) == BST_CHECKED ? 1 : 0;
    c.twoPageRtl = IsDlgButtonChecked(dlg, IDC_S_TWOPAGE_RTL) == BST_CHECKED ? 1 : 0;
    c.twoPageCoverSingle = IsDlgButtonChecked(dlg, IDC_S_COVER_SINGLE) == BST_CHECKED ? 1 : 0;
    c.showOsd = IsDlgButtonChecked(dlg, IDC_S_SHOW_OSD) == BST_CHECKED ? 1 : 0;
    c.osdFontSize = GetIntText(dlg, IDC_S_OSD_FONT, c.osdFontSize);
    c.linearLightLanczos = IsDlgButtonChecked(dlg, IDC_S_LINEAR) == BST_CHECKED ? 1 : 0;
    c.antiRinging = (float)GetDoubleText(dlg, IDC_S_ANTIRING, c.antiRinging);

    SaveScrollProfileControls(dlg, c, webtoonProfile);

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
    c.allowMultiInstance = IsDlgButtonChecked(dlg, IDC_S_MULTI_INST) == BST_CHECKED ? 1 : 0;
}

void AddTooltipW(HWND tt, HWND dlg, HWND target, const wchar_t* text) {
    if (!tt || !dlg || !target || !text) return;
    TOOLINFOW ti{};
    // Fallback to TTTOOLINFOW_V1_SIZE when comctl32 v5 is loaded (no v6 manifest)!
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

HWND AddHelpBadge(HWND parent, HWND tt, HFONT boldFont, int x, int y, const wchar_t* tip) {
    HWND b = CreateWindowExW(0, L"STATIC", L"(?)",
                             WS_CHILD | WS_VISIBLE | SS_NOTIFY,
                             x, y, 22, 18, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (b && boldFont) SendMessageW(b, WM_SETFONT, (WPARAM)boldFont, TRUE);
    AddTooltipW(tt, parent, b, tip);
    return b;
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (SettingsState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_COMMAND:
            if (!st) break;
            switch (LOWORD(wp)) {
                case IDC_S_PROF_NORMAL:
                    if (st->editingWebtoonProfile) {
                        SaveScrollProfileControls(hwnd, st->working, true);
                        st->editingWebtoonProfile = false;
                        LoadScrollProfileControls(hwnd, st->working, false);
                    }
                    return 0;
                case IDC_S_PROF_WEBTOON:
                    if (!st->editingWebtoonProfile) {
                        SaveScrollProfileControls(hwnd, st->working, false);
                        st->editingWebtoonProfile = true;
                        LoadScrollProfileControls(hwnd, st->working, true);
                    }
                    return 0;
                case IDC_S_OK:
                case IDOK:
                    ReadSettingsControls(hwnd, st->working, st->editingWebtoonProfile);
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
                            PopulateSettingsControls(hwnd, st->working, st->editingWebtoonProfile);
                            MessageBoxW(hwnd, L"Configuration loaded into dialog. Click OK to apply & save.",
                                        L"Import Config", MB_ICONINFORMATION);
                        } else {
                            MessageBoxW(hwnd, L"Failed to read INI file.", L"Import Config", MB_ICONERROR);
                        }
                    }
                    return 0;
                }
                case IDC_S_EXPORT: {
                    ReadSettingsControls(hwnd, st->working, st->editingWebtoonProfile);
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
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND AddCtrl(HWND parent, HFONT font, const wchar_t* cls, const wchar_t* text,
             DWORD style, int x, int y, int w, int h, int id = 0) {
    HWND c = CreateWindowExW(
        (std::wcscmp(cls, L"EDIT") == 0) ? WS_EX_CLIENTEDGE : 0,
        cls, text, WS_CHILD | WS_VISIBLE | style,
        x, y, w, h, parent, (HMENU)(intptr_t)id, GetModuleHandleW(nullptr), nullptr);
    if (c && font) SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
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

    int W = 620, H = 370;
    int X = 100, Y = 100;
    CenterOverOwner((HWND)hwndOwner, W, H, X, Y);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, L"MMX64PropsDlg", L"Image Properties",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, X, Y, W, H,
        (HWND)hwndOwner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) return;

    PropsState st;
    st.info = &info;
    SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);

    HFONT font = CreateUiFont(15, false);
    HWND lv = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_NOSORTHEADER | LVS_SINGLESEL | WS_TABSTOP,
        12, 12, W - 40, H - 96, dlg, (HMENU)(intptr_t)IDC_PROPS_LIST, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(lv, WM_SETFONT, (WPARAM)font, TRUE);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_GRIDLINES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

    LVCOLUMNW col{};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = 140;
    col.pszText = const_cast<wchar_t*>(L"Property");
    SendMessageW(lv, LVM_INSERTCOLUMNW, 0, (LPARAM)&col);
    col.cx = W - 188;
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

    AddCtrl(dlg, font, L"BUTTON", L"Copy Name", BS_PUSHBUTTON | WS_TABSTOP, 12, H - 72, 110, 28, IDC_PROPS_COPY_NAME);
    AddCtrl(dlg, font, L"BUTTON", L"Copy Path", BS_PUSHBUTTON | WS_TABSTOP, 130, H - 72, 110, 28, IDC_PROPS_COPY_PATH);
    AddCtrl(dlg, font, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, W - 128, H - 72, 100, 28, IDC_PROPS_OK);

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

    int W = 660, H = 600;
    int X = 100, Y = 80;
    CenterOverOwner((HWND)hwndOwner, W, H, X, Y);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, L"MMX64SettingsDlg", L"MangaMeeyaX64 Settings",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, X, Y, W, H,
        (HWND)hwndOwner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) return false;

    SettingsState st;
    st.hwnd = dlg;
    st.working = cfg;
    st.configPath = activeConfigPath;
    SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&st);

    HWND tt = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                              WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                              CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                              dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (tt) {
        SetWindowPos(tt, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SendMessageW(tt, TTM_SETMAXTIPWIDTH, 0, 360);
        SendMessageW(tt, TTM_SETDELAYTIME, TTDT_INITIAL, 120);
        SendMessageW(tt, TTM_SETDELAYTIME, TTDT_AUTOPOP, 20000);
        SendMessageW(tt, TTM_ACTIVATE, TRUE, 0);
    }
    st.tooltip = tt;

    HFONT font = CreateUiFont(14, false);
    HFONT bold = CreateUiFont(14, true);

    // Left column: Viewport & Scroll
    int lx = 14, lw = 304;
    AddCtrl(dlg, bold, L"BUTTON", L"Viewport & Display", BS_GROUPBOX, lx, 10, lw, 240);
    AddCtrl(dlg, font, L"STATIC", L"Scale mode:", 0, lx + 12, 34, 96, 20);
    HWND cbScale = AddCtrl(dlg, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, lx + 114, 30, 162, 120, IDC_S_SCALE);
    SendMessageW(cbScale, CB_ADDSTRING, 0, (LPARAM)L"Original (100%)");
    SendMessageW(cbScale, CB_ADDSTRING, 0, (LPARAM)L"Fit Width");
    SendMessageW(cbScale, CB_ADDSTRING, 0, (LPARAM)L"Fit Window");

    AddCtrl(dlg, font, L"STATIC", L"Origin anchor:", 0, lx + 12, 62, 96, 20);
    HWND cbOri = AddCtrl(dlg, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, lx + 114, 58, 162, 120, IDC_S_ORIGIN);
    SendMessageW(cbOri, CB_ADDSTRING, 0, (LPARAM)L"Top-Left (LTR)");
    SendMessageW(cbOri, CB_ADDSTRING, 0, (LPARAM)L"Top-Right (RTL)");

    AddCtrl(dlg, font, L"BUTTON", L"Two-Page Spread Mode (D)", BS_AUTOCHECKBOX | WS_TABSTOP, lx + 12, 88, 250, 20, IDC_S_TWOPAGE);
    AddCtrl(dlg, font, L"BUTTON", L"Two-Page RTL (Right = First)", BS_AUTOCHECKBOX | WS_TABSTOP, lx + 12, 110, 250, 20, IDC_S_TWOPAGE_RTL);
    AddCtrl(dlg, font, L"BUTTON", L"Cover Page Alone in Spread", BS_AUTOCHECKBOX | WS_TABSTOP, lx + 12, 132, 250, 20, IDC_S_COVER_SINGLE);
    AddCtrl(dlg, font, L"BUTTON", L"Show Archive Name Overlay (5s)", BS_AUTOCHECKBOX | WS_TABSTOP, lx + 12, 154, 255, 20, IDC_S_SHOW_OSD);

    AddCtrl(dlg, font, L"STATIC", L"Overlay font px:", 0, lx + 12, 180, 108, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 124, 177, 50, 22, IDC_S_OSD_FONT);
    AddCtrl(dlg, font, L"STATIC", L"Anti-ring:", 0, lx + 184, 180, 56, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 242, 177, 36, 22, IDC_S_ANTIRING);
    AddCtrl(dlg, font, L"BUTTON", L"Linear-Light Lanczos-3 (L)", BS_AUTOCHECKBOX | WS_TABSTOP, lx + 12, 206, 220, 20, IDC_S_LINEAR);
    AddHelpBadge(dlg, tt, bold, lx + 266, 207,
                 L"Resizes manga halftones in true linear brightness so gray screentones don't turn dark or muddy.");

    AddCtrl(dlg, bold, L"BUTTON", L"Scroll Physics", BS_GROUPBOX, lx, 260, lw, 252);
    AddCtrl(dlg, font, L"BUTTON", L"Normal", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, lx + 14, 282, 90, 20, IDC_S_PROF_NORMAL);
    AddCtrl(dlg, font, L"BUTTON", L"Webtoon", BS_AUTORADIOBUTTON | WS_TABSTOP, lx + 114, 282, 100, 20, IDC_S_PROF_WEBTOON);
    AddHelpBadge(dlg, tt, bold, lx + 266, 283,
                 L"Pick Normal or Webtoon to edit each mode's own scroll speed and feel separately. Both start identical.");

    AddCtrl(dlg, font, L"BUTTON", L"Smooth Scroll Enabled", BS_AUTOCHECKBOX | WS_TABSTOP, lx + 12, 308, 220, 20, IDC_S_SMOOTH);
    AddCtrl(dlg, font, L"STATIC", L"Accel (px/s^2):", 0, lx + 12, 334, 108, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 126, 331, 80, 22, IDC_S_ACCEL);
    AddCtrl(dlg, font, L"STATIC", L"Max speed (0=off):", 0, lx + 12, 360, 112, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 126, 357, 80, 22, IDC_S_MAXSPD);

    AddCtrl(dlg, font, L"STATIC", L"Scroll unit:", 0, lx + 12, 387, 96, 20);
    HWND cbUnit = AddCtrl(dlg, font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, lx + 114, 383, 148, 120, IDC_S_SCROLLUNIT);
    SendMessageW(cbUnit, CB_ADDSTRING, 0, (LPARAM)L"% of Viewport");
    SendMessageW(cbUnit, CB_ADDSTRING, 0, (LPARAM)L"% of Image");
    SendMessageW(cbUnit, CB_ADDSTRING, 0, (LPARAM)L"Literal Pixels");
    AddHelpBadge(dlg, tt, bold, lx + 266, 386,
                 L"% of Viewport = fraction of your screen height. % of Image = fraction of the whole page. Literal Pixels = exact pixel jump.");

    AddCtrl(dlg, font, L"STATIC", L"Key V / H / Wheel:", 0, lx + 12, 415, 118, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 132, 412, 38, 22, IDC_S_KEYV);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 176, 412, 38, 22, IDC_S_KEYH);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 220, 412, 38, 22, IDC_S_WHEELV);
    AddHelpBadge(dlg, tt, bold, lx + 266, 415,
                 L"How far each tap scrolls (using the Scroll unit above):\n"
                 L"- Key V = Up / Down arrow keys\n"
                 L"- Key H = Left / Right arrows (when zoomed wider than the window)\n"
                 L"- Wheel = mouse wheel notch");

    AddCtrl(dlg, font, L"BUTTON", L"Hold-to-Scroll (Override Windows)", BS_AUTOCHECKBOX | WS_TABSTOP, lx + 12, 442, 248, 20, IDC_S_HOLDEN);
    AddHelpBadge(dlg, tt, bold, lx + 266, 443,
                 L"Replaces Windows' built-in key-repeat pause when holding arrow keys. Leave off if you tune Windows repeat delay directly.");
    AddCtrl(dlg, font, L"STATIC", L"Hold delay (ms):", 0, lx + 12, 468, 112, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, lx + 126, 465, 66, 22, IDC_S_HOLDDELAY);

    // Right column: Webtoon, Mouse Click & Cache/Thumbs
    int rx = 330, rw = 304;
    AddCtrl(dlg, bold, L"BUTTON", L"Webtoon Strip Mode (W)", BS_GROUPBOX, rx, 10, rw, 134);
    AddCtrl(dlg, font, L"STATIC", L"Auto-detect ratio (0=off):", 0, rx + 12, 36, 154, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 33, 66, 22, IDC_S_WTRATIO);
    AddHelpBadge(dlg, tt, bold, rx + 262, 36,
                 L"If a page is super tall and skinny (height divided by width >= this number), Webtoon vertical strip mode turns on automatically. Set 0 to turn it off.");

    AddCtrl(dlg, font, L"STATIC", L"Column width (%):", 0, rx + 12, 66, 140, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 63, 66, 22, IDC_S_WTWIDTH);
    AddHelpBadge(dlg, tt, bold, rx + 262, 66,
                 L"How wide the comic strip is compared to your window. 100 = fills screen width; 60-75 = comfy centered column on big monitors.");

    AddCtrl(dlg, font, L"STATIC", L"Page gap (px):", 0, rx + 12, 96, 140, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 93, 66, 22, IDC_S_WTGAP);
    AddHelpBadge(dlg, tt, bold, rx + 262, 96,
                 L"Empty space between stitched images in Webtoon mode. 0 = images touch seamlessly like one giant scroll.");

    AddCtrl(dlg, bold, L"BUTTON", L"App Behavior", BS_GROUPBOX, rx, 154, rw, 58);
    AddCtrl(dlg, font, L"BUTTON", L"Allow Multiple Instances", BS_AUTOCHECKBOX | WS_TABSTOP, rx + 12, 180, 240, 20, IDC_S_MULTI_INST);

    AddCtrl(dlg, bold, L"BUTTON", L"Thumbnails & Memory", BS_GROUPBOX, rx, 224, rw, 288);
    AddCtrl(dlg, font, L"STATIC", L"Grid columns:", 0, rx + 12, 254, 140, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 251, 66, 22, IDC_S_THCOLS);
    AddCtrl(dlg, font, L"STATIC", L"Thumbnail size (px):", 0, rx + 12, 284, 140, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 281, 66, 22, IDC_S_THSIZE);
    AddCtrl(dlg, font, L"STATIC", L"Preload pages/zip:", 0, rx + 12, 314, 140, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 311, 66, 22, IDC_S_THPRELOAD);
    AddHelpBadge(dlg, tt, bold, rx + 262, 314,
                 L"While you browse thumbnails, quietly pre-loads the first few pages of visible zips so opening one feels instant.");

    AddCtrl(dlg, font, L"BUTTON", L"Preload parent folder thumbnails", BS_AUTOCHECKBOX | WS_TABSTOP, rx + 12, 346, 246, 20, IDC_S_WARMPARENT);
    AddHelpBadge(dlg, tt, bold, rx + 262, 347,
                 L"While you're reading a manga, quietly creates thumbnails for the folder it sits in so pressing Backspace opens the folder grid instantly.");

    AddCtrl(dlg, font, L"STATIC", L"Tier-1 Decoded (MB):", 0, rx + 12, 384, 146, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 381, 74, 22, IDC_S_T1MB);
    AddHelpBadge(dlg, tt, bold, rx + 262, 384,
                 L"Regular RAM storing ready-to-draw pages for instant 0 ms flips. Higher = more pages stay instant; lower = less RAM used.");

    AddCtrl(dlg, font, L"STATIC", L"Tier-2 Archive (MB):", 0, rx + 12, 416, 146, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 413, 74, 22, IDC_S_T2MB);
    AddHelpBadge(dlg, tt, bold, rx + 262, 416,
                 L"Regular RAM storing raw zipped files (JPG/WebP/PNG) already pulled out of .zip/.7z/.rar so we don't unpack them twice. Much smaller than Tier-1.");

    AddCtrl(dlg, font, L"STATIC", L"VRAM Tiles (MB):", 0, rx + 12, 448, 146, 20);
    AddCtrl(dlg, font, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, rx + 174, 445, 74, 22, IDC_S_VRAMMB);
    AddHelpBadge(dlg, tt, bold, rx + 262, 448,
                 L"Graphics card memory holding crisp resized pictures so scrolling stays sharp and shimmer-free.");

    // Bottom buttons
    AddCtrl(dlg, font, L"BUTTON", L"Import INI...", BS_PUSHBUTTON | WS_TABSTOP, 14, H - 76, 110, 28, IDC_S_IMPORT);
    AddCtrl(dlg, font, L"BUTTON", L"Export INI...", BS_PUSHBUTTON | WS_TABSTOP, 132, H - 76, 110, 28, IDC_S_EXPORT);
    AddCtrl(dlg, font, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, W - 242, H - 76, 100, 28, IDC_S_OK);
    AddCtrl(dlg, font, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, W - 134, H - 76, 100, 28, IDC_S_CANCEL);

    PopulateSettingsControls(dlg, st.working, st.editingWebtoonProfile);
    RunModalLoop((HWND)hwndOwner, dlg, st.done);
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

    const int W = 600;
    const int H = 456;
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

    HFONT font = CreateUiFont(14, false);
    HFONT bold = CreateUiFont(14, true);

    AddCtrl(dlg, bold, L"STATIC", L"Choose image formats to associate with MangaMeeyaX64:", 0, 16, 14, cw - 32, 22);
    AddCtrl(dlg, font, L"BUTTON", L"Image Extensions", BS_GROUPBOX, 14, 40, cw - 28, 222);

    const int half = (int)((exts.size() + 1) / 2);
    const int colW = (cw - 64) / 2;
    for (size_t i = 0; i < exts.size(); i++) {
        int col = ((int)i < half) ? 0 : 1;
        int row = ((int)i < half) ? (int)i : ((int)i - half);
        int cx = (col == 0) ? 28 : (36 + colW);
        int cy = 66 + row * 23;
        AddCtrl(dlg, font, L"BUTTON", exts[i].label.c_str(), BS_AUTOCHECKBOX | WS_TABSTOP,
                cx, cy, colW, 21, (int)(IDC_A_CHECK_BASE + i));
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
            0, 16, 272, cw - 32, 54);

    int row1Y = ch - 78;
    int row2Y = ch - 42;
    AddCtrl(dlg, font, L"BUTTON", L"Select All", BS_PUSHBUTTON | WS_TABSTOP, 14, row1Y, 96, 26, IDC_A_SELECT_ALL);
    AddCtrl(dlg, font, L"BUTTON", L"Clear All", BS_PUSHBUTTON | WS_TABSTOP, 118, row1Y, 96, 26, IDC_A_CLEAR_ALL);
    AddCtrl(dlg, font, L"BUTTON", L"Open Default Apps", BS_PUSHBUTTON | WS_TABSTOP, cw - 170, row1Y, 156, 26, IDC_A_DEFAULTAPPS);

    AddCtrl(dlg, font, L"BUTTON", L"Apply", BS_DEFPUSHBUTTON | WS_TABSTOP, cw - 216, row2Y, 96, 28, IDC_A_APPLY);
    AddCtrl(dlg, font, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, cw - 110, row2Y, 96, 28, IDC_A_CANCEL);

    RunModalLoop((HWND)hwndOwner, dlg, st.done);
    DeleteObject(font);
    DeleteObject(bold);
    return st.applied;
}

} // namespace mm
