#include "app_input.h"
#include "app_navigation.h"
#include "dialogs.h"
#include "logger.h"
#include "path_sort.h"
#include "shell_os.h"

#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

// 1. Cursor Auto-Hide, Fullscreen & Window Placement
void ViewerApp::SetCursorHidden(bool hide) {
    if (hide == cursorHidden) return;
    cursorHidden = hide;
    if (hide && cfg.imageSidebarMode == 1 && !imgScrollBarDrag && (imgScrollBarReveal || imgScrollBarHover)) {
        imgScrollBarReveal = false;
        imgScrollBarHover = false;
        dirty = true;
    }
    if (!hwnd) return;
    POINT pt{};
    RECT rc{};
    if (GetCursorPos(&pt) && GetClientRect(hwnd, &rc)) {
        ScreenToClient(hwnd, &pt);
        if (PtInRect(&rc, pt)) {
            SetCursor(hide ? nullptr : LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
            // Force Windows to re-evaluate WM_SETCURSOR immediately without waiting for mouse move or redraw.
            SendMessageW(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        }
    }
}

void ViewerApp::ResetCursorIdleTimer() {
    POINT pt{};
    if (GetCursorPos(&pt)) {
        lastMouseScreenPt = pt;
        hasLastMouseScreenPt = true;
    }
    lastMouseMoveSec = mm::GetMonotonicTimeSec();
}

void ViewerApp::UpdateCursorAutoHide(double now) {
    // Auto-hide cursor in fullscreen after 5s without real mouse movement
    if (fullscreen && !cursorHidden && !inMenuLoop && !fsMenuShown &&
        !scrubDragging && !imgScrollBarDrag && !thumbScrollBarDrag &&
        !smokeTest && hwnd && GetForegroundWindow() == hwnd &&
        (now - lastMouseMoveSec) >= kFullscreenCursorHideSec) {
        POINT pt{};
        RECT rc{};
        if (GetCursorPos(&pt) && GetClientRect(hwnd, &rc)) {
            ScreenToClient(hwnd, &pt);
            if (PtInRect(&rc, pt)) {
                SetCursorHidden(true);
            }
        }
    }
}

void ViewerApp::ToggleFullscreen() {
    if (!hwnd) return;
    if (!fullscreen) {
        savedStyle = (DWORD)GetWindowLongW(hwnd, GWL_STYLE);
        savedPlacement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(hwnd, &savedPlacement);
        HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hm, &mi);
        SetWindowLongW(hwnd, GWL_STYLE, savedStyle & ~WS_OVERLAPPEDWINDOW);
        if (mainMenu) SetMenu(hwnd, nullptr);
        fsMenuShown = false;
        SetWindowPos(hwnd, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen = true;
        SetCursorHidden(false);
        ResetCursorIdleTimer();
    } else {
        SetWindowLongW(hwnd, GWL_STYLE, savedStyle);
        if (mainMenu) SetMenu(hwnd, mainMenu);
        fsMenuShown = false;
        SetWindowPlacement(hwnd, &savedPlacement);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen = false;
        SetCursorHidden(false);
    }
    SyncMenuChecks();
    dirty = true;
}

void ViewerApp::SaveWindowPlacementToConfig() {
    if (!hwnd || smokeTest) return;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (fullscreen && savedPlacement.length == sizeof(WINDOWPLACEMENT)) {
        wp = savedPlacement;
    } else if (!GetWindowPlacement(hwnd, &wp)) {
        return;
    }
    cfg.winX = wp.rcNormalPosition.left;
    cfg.winY = wp.rcNormalPosition.top;
    cfg.winW = std::max(320, (int)(wp.rcNormalPosition.right - wp.rcNormalPosition.left));
    cfg.winH = std::max(240, (int)(wp.rcNormalPosition.bottom - wp.rcNormalPosition.top));
    cfg.winMaximized = (wp.showCmd == SW_SHOWMAXIMIZED) ? 1 : 0;
    cfg.startFullscreen = fullscreen ? 1 : 0;
    if ((viewMode == AppViewMode::FolderThumbs && thumbFavoritesView) || enteredFromFavorites) {
        cfg.startInFavorites = 1;
    } else {
        std::wstring activePath = (viewMode == AppViewMode::ImageView || viewMode == AppViewMode::ArchiveThumbs)
            ? doc.sourcePath
            : thumbFolderPath;
        cfg.startInFavorites = (!activePath.empty() && IsPathInsideFavorites(activePath)) ? 1 : 0;
    }
}

// 2. Menus, Dialogs & Command Dispatch
static HMENU BuildViewingPositionMenu(int curPos) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_VIEWPOS_READING, L"Reading-Direction Dependent");
    AppendMenuW(m, MF_STRING, IDM_VIEWPOS_LEFT, L"Center Left");
    AppendMenuW(m, MF_STRING, IDM_VIEWPOS_RIGHT, L"Center Right");
    AppendMenuW(m, MF_STRING, IDM_VIEWPOS_CENTER_H, L"Center Horizontally");
    AppendMenuW(m, MF_STRING, IDM_VIEWPOS_CENTER_V, L"Center Vertically");
    AppendMenuW(m, MF_STRING, IDM_VIEWPOS_CENTER_MID, L"Center Middle");
    AppendMenuW(m, MF_STRING, IDM_VIEWPOS_PANLOCK, L"Pan Lock (hold last position)");
    int sel = IDM_VIEWPOS_READING + std::clamp(curPos, 0, 6);
    CheckMenuRadioItem(m, IDM_VIEWPOS_READING, IDM_VIEWPOS_PANLOCK, sel, MF_BYCOMMAND);
    return m;
}

static HMENU BuildSidebarMenu(int mode) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_SIDEBAR_NONE, L"None");
    AppendMenuW(m, MF_STRING, IDM_SIDEBAR_AUTOHIDE, L"Auto-Hide");
    AppendMenuW(m, MF_STRING, IDM_SIDEBAR_SHOW, L"Show");
    int sel = IDM_SIDEBAR_NONE + std::clamp(mode, 0, 2);
    CheckMenuRadioItem(m, IDM_SIDEBAR_NONE, IDM_SIDEBAR_SHOW, sel, MF_BYCOMMAND);
    return m;
}

HMENU ViewerApp::BuildMainMenu() {
    HMENU bar = CreateMenu();

    HMENU mFile = CreatePopupMenu();
    AppendMenuW(mFile, MF_STRING, IDM_OPEN_FOLDER_DLG, L"Open Folder...");
    AppendMenuW(mFile, MF_STRING, IDM_OPEN_FOLDER, L"Open Parent in Explorer");
    AppendMenuW(mFile, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mFile, MF_STRING, IDM_COPY_NAME, L"Copy Archive/Folder Name\tCtrl+C");
    AppendMenuW(mFile, MF_STRING, IDM_COPY_PATH, L"Copy Full Path");
    AppendMenuW(mFile, MF_STRING, IDM_DELETE_RECYCLE, L"Recycle Image\tDel");
    AppendMenuW(mFile, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mFile, MF_STRING, IDM_IMPORT_CONFIG, L"Import Config INI...");
    AppendMenuW(mFile, MF_STRING, IDM_EXPORT_CONFIG, L"Export Config INI...");
    AppendMenuW(mFile, MF_STRING, IDM_IMPORT_LEGACY, L"Import Legacy MangaMeeya.ini...");
    AppendMenuW(mFile, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mFile, MF_STRING, IDM_ASSOC_EXTENSIONS, L"Associate Image Extensions...");
    AppendMenuW(mFile, MF_STRING, IDM_REGISTER_SHELL, L"Register Explorer Context Menu");
    AppendMenuW(mFile, MF_STRING, IDM_UNREGISTER_SHELL, L"Unregister Explorer Context Menu");
    AppendMenuW(mFile, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mFile, MF_STRING, IDM_EXIT, L"Exit");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)mFile, L"&File");

    HMENU mView = CreatePopupMenu();
    AppendMenuW(mView, MF_STRING, IDM_FAVORITES_VIEW, L"Favorites");
    AppendMenuW(mView, MF_STRING, IDM_TOGGLE_FAVORITE, L"Add / Remove Favorite\tX");
    AppendMenuW(mView, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mView, MF_STRING, IDM_FOLDER_THUMBS, L"Folder Thumbnails\tBackspace");
    AppendMenuW(mView, MF_STRING, IDM_ARCHIVE_THUMBS, L"Archive Thumbnails\tF5");
    AppendMenuW(mView, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mView, MF_STRING, IDM_SCALE_ORIGINAL, L"Original Size (100%)\t1");
    AppendMenuW(mView, MF_STRING, IDM_SCALE_FITWIDTH, L"Fit Width\t2");
    AppendMenuW(mView, MF_STRING, IDM_SCALE_FITWIN, L"Fit Window\t3");
    AppendMenuW(mView, MF_POPUP, (UINT_PTR)BuildViewingPositionMenu(cfg.viewingPosition), L"Viewing Position");
    AppendMenuW(mView, MF_POPUP, (UINT_PTR)BuildSidebarMenu(cfg.imageSidebarMode), L"Sidebar");
    AppendMenuW(mView, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mView, MF_STRING, IDM_TOGGLE_TWOPAGE, L"Two-Page Spread\tD");
    AppendMenuW(mView, MF_STRING, IDM_TWOPAGE_RTL, L"Spread Order: Right-to-Left (Manga)");
    AppendMenuW(mView, MF_STRING, IDM_TWOPAGE_LTR, L"Spread Order: Left-to-Right");
    AppendMenuW(mView, MF_STRING, IDM_TWOPAGE_COVER, L"Show Cover Page Alone");
    AppendMenuW(mView, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mView, MF_STRING, IDM_TOGGLE_WEBTOON, L"Webtoon Strip Mode\tW");
    AppendMenuW(mView, MF_STRING, IDM_ROTATE_CW, L"Rotate 90\u00B0 CW\tR");
    AppendMenuW(mView, MF_STRING, IDM_ROTATE_CCW, L"Rotate 90\u00B0 CCW\tShift+R");
    AppendMenuW(mView, MF_STRING, IDM_TOGGLE_LINEAR, L"Linear-Light Lanczos-3\tL");
    AppendMenuW(mView, MF_STRING, IDM_TOGGLE_OSD, L"Show Archive Name Overlay");
    AppendMenuW(mView, MF_STRING, IDM_TOGGLE_FULLSCREEN, L"Fullscreen\tF / F11");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)mView, L"&View");

    HMENU mOpt = CreatePopupMenu();
    AppendMenuW(mOpt, MF_STRING, IDM_SETTINGS_DLG, L"Settings... (Scroll / Scale / Cache)");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)mOpt, L"&Options");

    HMENU mImg = CreatePopupMenu();
    AppendMenuW(mImg, MF_STRING, IDM_IMAGE_PROPS, L"Image Properties...\tI");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)mImg, L"&Image");
    return bar;
}

void ViewerApp::SyncMenuChecks() {
    if (!mainMenu) return;
    auto chk = [&](UINT id, bool on) { CheckMenuItem(mainMenu, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED)); };
    chk(IDM_SCALE_ORIGINAL, cfg.scaleMode == 0);
    chk(IDM_SCALE_FITWIDTH, cfg.scaleMode == 1);
    chk(IDM_SCALE_FITWIN, cfg.scaleMode == 2);
    CheckMenuRadioItem(mainMenu, IDM_VIEWPOS_READING, IDM_VIEWPOS_PANLOCK,
                       IDM_VIEWPOS_READING + std::clamp(cfg.viewingPosition, 0, 6), MF_BYCOMMAND);
    CheckMenuRadioItem(mainMenu, IDM_SIDEBAR_NONE, IDM_SIDEBAR_SHOW,
                       IDM_SIDEBAR_NONE + std::clamp(cfg.imageSidebarMode, 0, 2), MF_BYCOMMAND);
    chk(IDM_TOGGLE_TWOPAGE, cfg.twoPageMode != 0);
    chk(IDM_TWOPAGE_RTL, cfg.twoPageRtl != 0);
    chk(IDM_TWOPAGE_LTR, cfg.twoPageRtl == 0);
    chk(IDM_TWOPAGE_COVER, cfg.twoPageCoverSingle != 0);
    chk(IDM_TOGGLE_WEBTOON, webtoonMode);
    chk(IDM_TOGGLE_LINEAR, cfg.linearLightLanczos != 0);
    chk(IDM_TOGGLE_OSD, cfg.showOsd != 0);
    chk(IDM_TOGGLE_FULLSCREEN, fullscreen);
    chk(IDM_FAVORITES_VIEW, viewMode == AppViewMode::FolderThumbs && thumbFavoritesView);
}

namespace {
struct ModalAnimGuard {
    ViewerApp& app;
    explicit ModalAnimGuard(ViewerApp& a) : app(a) { app.BeginModalAnim(); }
    ~ModalAnimGuard() { app.EndModalAnim(); }
};
} // namespace

void ViewerApp::ShowCurrentImageProperties() {
    ModalAnimGuard animGuard(*this);
    if (doc.pages.empty() || currentPage < 0 || currentPage >= (int)doc.pages.size()) return;
    const auto& pg = doc.pages[currentPage];
    mm::ImagePropsInfo info;
    if (doc.isArchive) {
        info.fileName = doc.arcEntries[currentPage].foldedFile;
        info.fullPath = doc.sourcePath + L" :: " + doc.arcEntries[currentPage].rawFullPath;
        info.fileSizeBytes = doc.arcEntries[currentPage].uncompressedSize;
        info.lastWriteUtc = doc.arcMtimeUtc;
    } else {
        info.fileName = mm::app::GetLeafNameW(doc.filePaths[currentPage]);
        info.fullPath = doc.filePaths[currentPage];
        if (currentPage < (int)doc.fileMetas.size()) {
            info.fileSizeBytes = doc.fileMetas[currentPage].first;
            info.lastWriteUtc = doc.fileMetas[currentPage].second;
        }
    }
    info.srcW = pg.srcW;
    info.srcH = pg.srcH;
    info.afterFilterW = pg.srcW;
    info.afterFilterH = pg.srcH;
    GetCurrentScaledSize(info.currentDisplayW, info.currentDisplayH);
    if (pg.frame) {
        size_t extraBytes = (pg.frame->anim ? pg.frame->anim->totalBytes : 0u) +
                            (pg.frame->animWebpBytes ? pg.frame->animWebpBytes->size() : 0u) +
                            (pg.frame->animWebmBytes ? pg.frame->animWebmBytes->size() : 0u);
        info.cacheDecodedBytes = pg.frame->bgra.size() + extraBytes;
        info.cacheCompressedBytes = pg.frame->encodedBytes;
        info.decodeMs = pg.frame->decodeMs;
        std::wstring fmt = mm::Utf8ToWide(pg.frame->formatName.empty() ? "IMAGE" : pg.frame->formatName);
        if (pg.frame->isCmyk) fmt += L" CMYK";
        if (pg.frame->hasIcc) fmt += L" + ICC";
        info.formatLabel = fmt;
    } else {
        info.formatLabel = L"(not decoded yet)";
    }
    wchar_t arcBuf[256]{};
    std::swprintf(arcBuf, 256, L"%s  [%d/%zu]",
                  doc.displayTitle.c_str(), currentPage + 1, doc.pages.size());
    info.archiveLabel = arcBuf;
    info.copyName = doc.displayTitle;
    mm::ShowImagePropertiesDialog(hwnd, info);
}

void ViewerApp::ShowContextMenu(POINT screenPt) {
    HMENU m = CreatePopupMenu();
    bool isFav = !doc.sourcePath.empty() && IsFavoritePath(doc.sourcePath);
    AppendMenuW(m, MF_STRING, IDM_TOGGLE_FAVORITE, isFav ? L"Remove from Favorites\tX" : L"Add to Favorites\tX");
    AppendMenuW(m, MF_STRING | ((viewMode == AppViewMode::FolderThumbs && thumbFavoritesView) ? MF_CHECKED : 0),
                IDM_FAVORITES_VIEW, L"View Favorites");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_FOLDER_THUMBS, L"Folder Thumbnails\tBackspace");
    AppendMenuW(m, MF_STRING, IDM_ARCHIVE_THUMBS, L"Archive Thumbnails\tF5");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_COPY_NAME, L"Copy Archive/Folder Name\tCtrl+C");
    AppendMenuW(m, MF_STRING, IDM_IMAGE_PROPS, L"Image Properties...\tI");
    AppendMenuW(m, MF_STRING, IDM_DELETE_RECYCLE, L"Recycle Image\tDel");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (cfg.twoPageMode ? MF_CHECKED : 0), IDM_TOGGLE_TWOPAGE, L"Two-Page Spread\tD");
    AppendMenuW(m, MF_STRING | (webtoonMode ? MF_CHECKED : 0), IDM_TOGGLE_WEBTOON, L"Webtoon Strip Mode\tW");
    AppendMenuW(m, MF_STRING, IDM_ROTATE_CW, L"Rotate 90\u00B0 CW\tR");
    AppendMenuW(m, MF_STRING, IDM_ROTATE_CCW, L"Rotate 90\u00B0 CCW\tShift+R");
    AppendMenuW(m, MF_STRING | (cfg.linearLightLanczos ? MF_CHECKED : 0), IDM_TOGGLE_LINEAR, L"Linear-Light Lanczos-3\tL");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (cfg.scaleMode == 0 ? MF_CHECKED : 0), IDM_SCALE_ORIGINAL, L"Original Size (100%)\t1");
    AppendMenuW(m, MF_STRING | (cfg.scaleMode == 1 ? MF_CHECKED : 0), IDM_SCALE_FITWIDTH, L"Fit Width\t2");
    AppendMenuW(m, MF_STRING | (cfg.scaleMode == 2 ? MF_CHECKED : 0), IDM_SCALE_FITWIN, L"Fit Window\t3");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildViewingPositionMenu(cfg.viewingPosition), L"Viewing Position");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSidebarMenu(cfg.imageSidebarMode), L"Sidebar");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_SETTINGS_DLG, L"Settings...");
    AppendMenuW(m, MF_STRING | (fullscreen ? MF_CHECKED : 0), IDM_TOGGLE_FULLSCREEN, L"Fullscreen\tF11");
    AppendMenuW(m, MF_STRING, IDM_OPEN_FOLDER, L"Open Parent in Explorer");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    SetCursorHidden(false);
    {
        ModalAnimGuard animGuard(*this);
        TrackPopupMenu(m, TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr);
    }
    DestroyMenu(m);
    ResetCursorIdleTimer();
}

void ViewerApp::ShowThumbContextMenu(POINT screenPt) {
    HMENU m = CreatePopupMenu();
    std::wstring targetPath;
    bool hasItem = (thumbSelected >= 0 && thumbSelected < (int)thumbItems.size());
    bool isLoose = false;
    if (hasItem) {
        targetPath = thumbItems[thumbSelected].path;
        isLoose = (thumbItems[thumbSelected].kind == mm::ThumbItemKind::LooseImage);
    } else if (viewMode == AppViewMode::FolderThumbs && !thumbFavoritesView && !thumbContainerView) {
        targetPath = thumbFolderPath;
    } else if (viewMode == AppViewMode::ArchiveThumbs) {
        targetPath = doc.sourcePath;
    }
    if (hasItem) {
        AppendMenuW(m, MF_STRING, IDM_OPEN_FOLDER_DLG + 5000, L"Open");
    }
    if (!targetPath.empty() && !isLoose) {
        bool isFav = IsFavoritePath(targetPath);
        AppendMenuW(m, MF_STRING, IDM_TOGGLE_FAVORITE,
                    isFav ? L"Remove from Favorites\tX" : L"Add to Favorites\tX");
    }
    AppendMenuW(m, MF_STRING | ((viewMode == AppViewMode::FolderThumbs && thumbFavoritesView) ? MF_CHECKED : 0),
                IDM_FAVORITES_VIEW, L"View Favorites");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_COPY_NAME, L"Copy Name\tCtrl+C");
    AppendMenuW(m, MF_STRING, IDM_COPY_PATH, L"Copy Full Path");
    AppendMenuW(m, MF_STRING, IDM_ARCHIVE_THUMBS, L"Refresh\tF5");
    if (isLoose) {
        AppendMenuW(m, MF_STRING, IDM_DELETE_RECYCLE, L"Recycle Image\tDel");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_SETTINGS_DLG, L"Settings...");
    SetCursorHidden(false);
    UINT cmd = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    ResetCursorIdleTimer();
    if (cmd == IDM_OPEN_FOLDER_DLG + 5000) {
        OpenSelectedThumbItem();
    } else if (cmd != 0) {
        HandleCommand(cmd);
    }
}

void ViewerApp::HandleCommand(UINT id) {
    switch (id) {
        case IDM_FAVORITES_VIEW:
            if (viewMode == AppViewMode::FolderThumbs && thumbFavoritesView) {
                if (!doc.sourcePath.empty()) OpenPath(doc.sourcePath, false);
                else if (!cfg.favoritePaths.empty()) EnterFolderThumbs(cfg.favoritePaths[0], L"");
            } else {
                EnterFavoritesThumbs();
            }
            SyncMenuChecks();
            break;
        case IDM_TOGGLE_FAVORITE:
            ToggleFavoriteCurrent();
            break;
        case IDM_FOLDER_THUMBS: HandleBackspace(); break;
        case IDM_ARCHIVE_THUMBS: HandleF5(); break;
        case IDM_OPEN_FOLDER_DLG: {
            ModalAnimGuard animGuard(*this);
            std::wstring fld;
            if (mm::PickFolderDialog(hwnd, fld)) {
                enteredFromFavorites = false;
                favoriteReturnRootNorm.clear();
                if (mm::FolderHasDirectImages(fld)) {
                    if (OpenPath(fld, false)) SchedulePrefetch();
                } else {
                    EnterFolderThumbs(fld, L"");
                }
            }
            break;
        }
        case IDM_COPY_NAME: CopyCurrentName(false); break;
        case IDM_COPY_PATH: CopyCurrentName(true); break;
        case IDM_DELETE_RECYCLE: DeleteCurrentTarget(); break;
        case IDM_IMPORT_CONFIG: {
            std::wstring p;
            if (mm::PickOpenIniFile(hwnd, p)) {
                if (mm::LoadConfigIni(p, cfg)) {
                    ApplyScrollConfig();
                    cachePool.UpdateConfig(MakeCacheConfig());
                    mm::SaveConfigIni(configPath, cfg);
                    SyncMenuChecks();
                    dirty = true;
                    FlashOsd(L"Imported config INI", 1.5);
                }
            }
            break;
        }
        case IDM_EXPORT_CONFIG: {
            SaveWindowPlacementToConfig();
            std::wstring p;
            if (mm::PickSaveIniFile(hwnd, p, L"MangaMeeyaX64_config.ini")) {
                if (mm::SaveConfigIni(p, cfg)) FlashOsd(L"Exported config INI", 1.5);
                else FlashOsd(L"Export failed", 1.8);
            }
            break;
        }
        case IDM_IMPORT_LEGACY: {
            std::wstring p;
            if (mm::PickOpenIniFile(hwnd, p, L"Import Legacy MangaMeeya.ini")) {
                std::string summary;
                if (mm::ImportLegacyMangaMeeyaIni(p, cfg, summary)) {
                    ApplyScrollConfig();
                    mm::SaveConfigIni(configPath, cfg);
                    SyncMenuChecks();
                    dirty = true;
                    FlashOsd(mm::Utf8ToWide(summary), 2.0);
                }
            }
            break;
        }
        case IDM_ASSOC_EXTENSIONS: {
            ModalAnimGuard animGuard(*this);
            wchar_t exePath[MAX_PATH * 2]{};
            GetModuleFileNameW(nullptr, exePath, (DWORD)(sizeof(exePath) / sizeof(wchar_t)));
            mm::ShowFileAssociationsDialog(hwnd, exePath);
            break;
        }
        case IDM_REGISTER_SHELL: {
            wchar_t exePath[MAX_PATH * 2]{};
            GetModuleFileNameW(nullptr, exePath, (DWORD)(sizeof(exePath) / sizeof(wchar_t)));
            std::string err;
            if (mm::RegisterShellContextMenu(exePath, err)) {
                MessageBoxW(hwnd, L"Registered Explorer right-click menu for archives & folders.",
                            L"Shell Integration", MB_ICONINFORMATION);
            } else {
                MessageBoxW(hwnd, mm::Utf8ToWide(err).c_str(), L"Shell Integration Error", MB_ICONERROR);
            }
            break;
        }
        case IDM_UNREGISTER_SHELL: {
            std::string err;
            if (mm::UnregisterShellContextMenu(err)) {
                MessageBoxW(hwnd, L"Removed MangaMeeyaX64 Explorer context menu entries.",
                            L"Shell Integration", MB_ICONINFORMATION);
            } else {
                MessageBoxW(hwnd, mm::Utf8ToWide(err).c_str(), L"Shell Integration Error", MB_ICONERROR);
            }
            break;
        }
        case IDM_SETTINGS_DLG: {
            ModalAnimGuard animGuard(*this);
            if (mm::ShowSettingsDialog(hwnd, cfg, configPath)) {
                ApplyScrollConfig();
                cachePool.UpdateConfig(MakeCacheConfig());
                if (viewMode != AppViewMode::ImageView) RecomputeThumbLayout();
                else if (webtoonMode) RecomputeWebtoonLayout(true);
                else AnchorPageScroll();
                SyncMenuChecks();
                SchedulePrefetch();
                dirty = true;
            }
            break;
        }
        case IDM_IMAGE_PROPS: ShowCurrentImageProperties(); break;
        case IDM_TOGGLE_TWOPAGE:
            cfg.twoPageMode = cfg.twoPageMode ? 0 : 1;
            if (cfg.twoPageMode) {
                webtoonMode = false;
                webtoonManualMode = false;
            }
            AnchorPageScroll();
            SchedulePrefetch();
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_TWOPAGE_RTL:
            cfg.twoPageRtl = 1;
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_TWOPAGE_LTR:
            cfg.twoPageRtl = 0;
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_TWOPAGE_COVER:
            cfg.twoPageCoverSingle = cfg.twoPageCoverSingle ? 0 : 1;
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_TOGGLE_OSD:
            cfg.showOsd = cfg.showOsd ? 0 : 1;
            if (cfg.showOsd && viewMode == AppViewMode::ImageView && !doc.pages.empty()) {
                archiveOsdUntilSec = mm::GetMonotonicTimeSec() + 5.0;
            } else {
                archiveOsdUntilSec = 0.0;
            }
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_TOGGLE_WEBTOON:
            ToggleWebtoonMode();
            SyncMenuChecks();
            break;
        case IDM_ROTATE_CW:
            RotateCurrentPage(1);
            break;
        case IDM_ROTATE_CCW:
            RotateCurrentPage(-1);
            break;
        case IDM_TOGGLE_LINEAR:
            cfg.linearLightLanczos = cfg.linearLightLanczos ? 0 : 1;
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_SCALE_ORIGINAL: cfg.scaleMode = 0; userZoom = 1.0; AnchorPageScroll(); SyncMenuChecks(); mm::SaveConfigIni(configPath, cfg); dirty = true; break;
        case IDM_SCALE_FITWIDTH: cfg.scaleMode = 1; userZoom = 1.0; AnchorPageScroll(); SyncMenuChecks(); mm::SaveConfigIni(configPath, cfg); dirty = true; break;
        case IDM_SCALE_FITWIN:   cfg.scaleMode = 2; userZoom = 1.0; AnchorPageScroll(); SyncMenuChecks(); mm::SaveConfigIni(configPath, cfg); dirty = true; break;
        case IDM_VIEWPOS_READING:
        case IDM_VIEWPOS_LEFT:
        case IDM_VIEWPOS_RIGHT:
        case IDM_VIEWPOS_CENTER_H:
        case IDM_VIEWPOS_CENTER_V:
        case IDM_VIEWPOS_CENTER_MID:
        case IDM_VIEWPOS_PANLOCK: {
            int newPos = (int)(id - IDM_VIEWPOS_READING);
            if (newPos == 6) {
                SavePanLockPosition();
                cfg.viewingPosition = 6;
            } else {
                cfg.viewingPosition = newPos;
                if (!webtoonMode) {
                    AnchorPageScroll();
                    ClampScroll();
                }
            }
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        }
        case IDM_SIDEBAR_NONE:
        case IDM_SIDEBAR_AUTOHIDE:
        case IDM_SIDEBAR_SHOW:
            cfg.imageSidebarMode = (int)(id - IDM_SIDEBAR_NONE);
            imgScrollBarReveal = (cfg.imageSidebarMode == 2);
            imgScrollBarHover = false;
            imgScrollBarDrag = false;
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_TOGGLE_FULLSCREEN: ToggleFullscreen(); break;
        case IDM_OPEN_FOLDER: {
            std::wstring target;
            if (viewMode == AppViewMode::FolderThumbs) {
                if (thumbFavoritesView && thumbSelected >= 0 && thumbSelected < (int)thumbItems.size()) {
                    std::wstring disk = mm::GetOuterDiskFilePath(thumbItems[thumbSelected].path);
                    target = mm::app::IsDirectoryW(disk) ? disk : mm::app::GetParentDirW(disk);
                } else if (!thumbFolderPath.empty()) {
                    std::wstring disk = mm::GetOuterDiskFilePath(thumbFolderPath);
                    target = mm::app::IsDirectoryW(disk) ? disk : mm::app::GetParentDirW(disk);
                }
            } else if (!doc.sourcePath.empty()) {
                std::wstring disk = mm::GetOuterDiskFilePath(doc.sourcePath);
                target = mm::app::IsDirectoryW(disk) ? disk : mm::app::GetParentDirW(disk);
            }
            if (!target.empty()) {
                ShellExecuteW(hwnd, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        }
        case IDM_SAVE_CONFIG:
            SaveWindowPlacementToConfig();
            mm::SaveConfigIni(configPath, cfg);
            FlashOsd(L"Saved config.ini");
            break;
        case IDM_EXIT: PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
        default: break;
    }
}

// 3. Gamepad Action Dispatch & Analog Stick Polling
void ViewerApp::ExecutePadAction(int action, bool isRepeat) {
    switch ((mm::PadAction)action) {
        case mm::PadAction::NextPage: StepPage(1, true); break;
        case mm::PadAction::PrevPage: StepPage(-1, true); break;
        case mm::PadAction::ScrollDown:
        case mm::PadAction::ScrollUp: {
            double vw = (double)std::max(1, renderer.ViewportW());
            double vh = (double)std::max(1, renderer.ViewportH());
            double maxX = 0.0, maxY = 0.0;
            GetScrollBounds(maxX, maxY);
            double sign = (action == (int)mm::PadAction::ScrollDown) ? 1.0 : -1.0;
            webtoonPageLockedToStep = false;
            if (mm::ShouldRedirectVerticalToHorizontal(webtoonMode, maxX, maxY)) {
                double hBasis = std::min(vw, vh);
                double step = mm::ResolveScrollStepPx(0, hBasis, maxX + vw, (double)cfg.padDpadScrollPct);
                double hDir = mm::HorizontalScrollDirForVerticalInput(cfg.viewingPosition, cfg.origin);
                double dx = sign * step * hDir;
                double curTargetX = scrollX + padScroller.RemainingX();
                double nextX = std::clamp(curTargetX + dx, 0.0, maxX);
                double applyDX = (dx > 0.0) ? std::max(0.0, nextX - curTargetX)
                               : (dx < 0.0) ? std::min(0.0, nextX - curTargetX) : 0.0;
                if (std::fabs(applyDX) >= 1e-6) {
                    bool clampedByBound = (std::fabs(applyDX) < std::fabs(dx) - 1e-6);
                    double maxRemX = (dx > 0.0) ? std::max(0.0, maxX - scrollX) : std::max(0.0, scrollX);
                    padScroller.AddDelta(applyDX, 0.0, mm::GetMonotonicTimeSec(),
                                         isRepeat, !clampedByBound, maxRemX);
                    padDpadScrollActive = true;
                    dirty = true;
                }
            } else {
                double step = mm::ResolveScrollStepPx(0, vh, maxY + vh, (double)cfg.padDpadScrollPct);
                double dy = sign * step;
                double curTargetY = scrollY + padScroller.RemainingY();
                double nextY = std::clamp(curTargetY + dy, 0.0, maxY);
                double applyDY = (dy > 0.0) ? std::max(0.0, nextY - curTargetY)
                               : (dy < 0.0) ? std::min(0.0, nextY - curTargetY) : 0.0;
                if (std::fabs(applyDY) >= 1e-6) {
                    bool clampedByBound = (std::fabs(applyDY) < std::fabs(dy) - 1e-6);
                    double maxRemY = (dy > 0.0) ? std::max(0.0, maxY - scrollY) : std::max(0.0, scrollY);
                    padScroller.AddDelta(0.0, applyDY, mm::GetMonotonicTimeSec(),
                                         isRepeat, !clampedByBound, maxRemY);
                    padDpadScrollActive = true;
                    if (webtoonMode) SchedulePrefetch();
                    dirty = true;
                }
            }
            break;
        }
        case mm::PadAction::NextContainer: OpenSiblingContainer(1, false, true); break;
        case mm::PadAction::PrevContainer: OpenSiblingContainer(-1, false, true); break;
        case mm::PadAction::DrillUp: HandleBackspace(); break;
        case mm::PadAction::ToggleThumbs: HandleF5(); break;
        case mm::PadAction::ToggleWebtoon: ToggleWebtoonMode(); SyncMenuChecks(); break;
        case mm::PadAction::ToggleFullscreen: ToggleFullscreen(); break;
        case mm::PadAction::RotateCW: RotateCurrentPageCW(); break;
        default: break;
    }
}

void ViewerApp::UpdateGamepad(double now, double frameDt) {
    // Lazy XInput Gamepad polling (after Frame 1; 0% CPU when disconnected or unfocused)
    padStickMoving = false;
    if (!smokeTest && cfg.gamepadEnabled != 0) {
        bool focused = (hwnd && GetForegroundWindow() == hwnd);
        auto gp = gamepad.Poll(now, true, focused, cfg.padStickDeadzone,
                               cfg.padAllowDiagonals != 0, cfg.padStickXMode == 0);
        if (gp.connected) {
            if (viewMode != AppViewMode::ImageView) {
                int cols = std::max(1, thumbLayout.cols);
                bool hasAnchor = (thumbSelected >= 0 || thumbLastVisited >= 0);
                int base = (thumbSelected >= 0) ? thumbSelected : std::max(0, thumbLastVisited);
                if (gp.btnStart) ToggleFullscreen();
                if (gp.btnB) HandleBackspace();
                else if (gp.btnY) HandleF5();
                else if (gp.btnRT && viewMode == AppViewMode::FolderThumbs) HopSiblingFolderInThumbs(1);
                else if (gp.btnLT && viewMode == AppViewMode::FolderThumbs) HopSiblingFolderInThumbs(-1);
                else if (gp.btnRT && viewMode == AppViewMode::ArchiveThumbs) OpenSiblingContainer(1, false, true);
                else if (gp.btnLT && viewMode == AppViewMode::ArchiveThumbs) OpenSiblingContainer(-1, false, true);
                else if (gp.btnA) {
                    if (thumbSelected < 0) thumbSelected = std::max(0, thumbLastVisited);
                    OpenSelectedThumbItem();
                }
                // D-Pad & Left Stick X navigate thumbnails cleanly just like arrow keys!
                if (gp.dpadRight || gp.stickRightStep || gp.btnRB) SelectThumbIndex(hasAnchor ? base + 1 : 0);
                if (gp.dpadLeft  || gp.stickLeftStep  || gp.btnLB) SelectThumbIndex(hasAnchor ? base - 1 : 0);
                if (gp.dpadDown) SelectThumbIndex(hasAnchor ? base + cols : 0);
                if (gp.dpadUp)   SelectThumbIndex(hasAnchor ? base - cols : 0);

                double targetVY = gp.stickY * cfg.padStickMaxSpeed;
                padStickVelY = mm::GamepadInput::StepAnalogVelocity(padStickVelY, targetVY, cfg.padStickAccel, frameDt);
                padStickVelX = 0.0;
                padDpadScrollActive = false;
                if (std::fabs(padStickVelY) > 1.0) {
                    padStickMoving = true;
                    double maxY = std::max(0.0, (double)thumbLayout.totalH - (double)renderer.ViewportH());
                    thumbScroller.Cancel();
                    thumbScrollY = std::clamp(thumbScrollY + padStickVelY * frameDt, 0.0, maxY);
                    int vs = 0, ve = 0;
                    GetVisibleThumbRange(vs, ve);
                    int focusIdx = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;
                    if (vs != lastThumbVisStart || ve != lastThumbVisEnd || focusIdx != lastThumbFocusIdx) {
                        thumbPool.Reprioritize(thumbViewGen, vs, ve);
                        ScheduleThumbArchivePreloads();
                    }
                    dirty = true;
                }
            } else {
                auto runBtn = [&](bool fired, int action, bool isRepeat = false) {
                    if (fired && action != (int)mm::PadAction::None) ExecutePadAction(action, isRepeat);
                };
                runBtn(gp.btnA, cfg.padBtnA);
                runBtn(gp.btnB, cfg.padBtnB);
                runBtn(gp.btnX, cfg.padBtnX);
                runBtn(gp.btnY, cfg.padBtnY);
                runBtn(gp.btnLB, cfg.padBtnLB);
                runBtn(gp.btnRB, cfg.padBtnRB);
                runBtn(gp.btnLT, cfg.padBtnLT);
                runBtn(gp.btnRT, cfg.padBtnRT);
                runBtn(gp.btnStart, cfg.padBtnStart);
                runBtn(gp.btnBack, cfg.padBtnBack);
                runBtn(gp.dpadUp, cfg.padDpadUp, (gp.dpadRepeatMask & 8) != 0);
                runBtn(gp.dpadDown, cfg.padDpadDown, (gp.dpadRepeatMask & 4) != 0);
                runBtn(gp.dpadLeft, cfg.padDpadLeft, (gp.dpadRepeatMask & 2) != 0);
                runBtn(gp.dpadRight, cfg.padDpadRight, (gp.dpadRepeatMask & 1) != 0);
                if (padDpadScrollActive && !gp.dpadHeld) {
                    padScroller.NotifyKeyUp();
                    padDpadScrollActive = false;
                }

                if (cfg.padStickXMode == 0) {
                    if (gp.stickRightStep) StepPage(1, true);
                    if (gp.stickLeftStep) StepPage(-1, true);
                }

                // Smooth velocity-ramped analog stick scroll with inertial release coast (144Hz VSync!)
                double targetVY = gp.stickY * cfg.padStickMaxSpeed;
                double targetVX = (cfg.padStickXMode == 1) ? (gp.stickX * cfg.padStickMaxSpeed) : 0.0;
                padStickVelY = mm::GamepadInput::StepAnalogVelocity(padStickVelY, targetVY, cfg.padStickAccel, frameDt);
                padStickVelX = mm::GamepadInput::StepAnalogVelocity(padStickVelX, targetVX, cfg.padStickAccel, frameDt);

                if (std::fabs(padStickVelX) > 1.0 || std::fabs(padStickVelY) > 1.0) {
                    padStickMoving = true;
                    webtoonPageLockedToStep = false;
                    scroller.Cancel();
                    padScroller.Cancel();
                    double maxX = 0.0, maxY = 0.0;
                    GetScrollBounds(maxX, maxY);
                    if (mm::ShouldRedirectVerticalToHorizontal(webtoonMode, maxX, maxY)) {
                        double hDir = mm::HorizontalScrollDirForVerticalInput(cfg.viewingPosition, cfg.origin);
                        scrollX += (padStickVelX + padStickVelY * hDir) * frameDt;
                    } else {
                        scrollX += padStickVelX * frameDt;
                        scrollY += padStickVelY * frameDt;
                    }
                    ClampScroll();
                    if (webtoonMode) SchedulePrefetch();
                    dirty = true;
                }
            }
        } else {
            padStickVelX = padStickVelY = 0.0;
            padDpadScrollActive = false;
        }
    } else {
        padStickVelX = padStickVelY = 0.0;
        padDpadScrollActive = false;
    }
}

// 4. Win32 Input, Drag-Drop & IPC Message Handlers
namespace mm::app {

LRESULT HandleDropFiles(ViewerApp& app, WPARAM wp) {
    HDROP hd = (HDROP)wp;
    wchar_t buf[MAX_PATH * 4]{};
    if (DragQueryFileW(hd, 0, buf, (UINT)(sizeof(buf) / sizeof(wchar_t))) > 0) {
        app.enteredFromFavorites = false;
        app.favoriteReturnRootNorm.clear();
        if (IsDirectoryW(buf)) app.EnterFolderThumbs(buf, L"");
        else if (app.OpenPath(buf)) app.SchedulePrefetch();
    }
    DragFinish(hd);
    return 0;
}

LRESULT HandleCopyData(ViewerApp& app, HWND hwnd, LPARAM lp) {
    const auto* cds = (const COPYDATASTRUCT*)lp;
    if (cds && cds->dwData == kCopyDataOpenTag && cds->lpData && cds->cbData >= sizeof(wchar_t)) {
        size_t wcharCount = cds->cbData / sizeof(wchar_t);
        std::wstring payload((const wchar_t*)cds->lpData, wcharCount);
        while (!payload.empty() && payload.back() == L'\0') payload.pop_back();
        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
        app.enteredFromFavorites = false;
        app.favoriteReturnRootNorm.clear();
        if (payload.size() >= 2 && payload[1] == L'|') {
            wchar_t mode = payload[0];
            std::wstring path = payload.substr(2);
            if (mode == L'T') {
                app.EnterFolderThumbs(path, L"");
            } else {
                if (mode == L'W') {
                    app.webtoonMode = true;
                    app.webtoonManualMode = true;
                }
                if (app.OpenPath(path)) app.SchedulePrefetch();
            }
        } else if (!payload.empty()) {
            if (app.OpenPath(payload)) app.SchedulePrefetch();
        }
        return TRUE;
    }
    return FALSE;
}

LRESULT HandleKillFocus(ViewerApp& app) {
    app.holdTracker.ResetAll();
    app.leftDragging = false;
    app.scrubDragging = false;
    app.thumbScrollBarDrag = false;
    app.thumbScrollBarHover = false;
    app.imgScrollBarDrag = false;
    app.imgScrollBarHover = false;
    app.SetCursorHidden(false);
    return 0;
}

LRESULT HandleWindowActivate(ViewerApp& app, WPARAM wp) {
    if (LOWORD(wp) == WA_INACTIVE) {
        app.holdTracker.ResetAll();
        app.leftDragging = false;
        app.scrubDragging = false;
        app.thumbScrollBarDrag = false;
        app.thumbScrollBarHover = false;
        app.imgScrollBarDrag = false;
        app.imgScrollBarHover = false;
        app.SetCursorHidden(false);
    } else {
        app.ResetCursorIdleTimer();
    }
    return 0;
}

LRESULT HandleSetCursor(ViewerApp& app, HWND hwnd, WPARAM wp, LPARAM lp) {
    if (LOWORD(lp) == HTCLIENT) {
        if (app.fullscreen && app.cursorHidden && !app.inMenuLoop && GetForegroundWindow() == hwnd) {
            SetCursor(nullptr);
        } else {
            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
        }
        return TRUE;
    }
    return DefWindowProcW(hwnd, WM_SETCURSOR, wp, lp);
}

LRESULT HandleLButtonDown(ViewerApp& app, HWND hwnd, LPARAM lp) {
    if (app.viewMode != AppViewMode::ImageView) {
        int mx = GET_X_LPARAM(lp);
        int my = GET_Y_LPARAM(lp);
        if (app.searchBarOpen && (float)my < mm::kThumbSearchBarHeightPx) {
            auto sr = mm::ComputeThumbSearchBarRects(app.renderer.ViewportW());
            if ((float)mx >= sr.clearX && (float)mx <= sr.clearX + sr.clearW &&
                (float)my >= sr.clearY && (float)my <= sr.clearY + sr.clearH) {
                app.ClearSearchQuery();
            } else if ((float)mx >= sr.subX && (float)mx <= sr.subX + sr.subW &&
                       (float)my >= sr.subY && (float)my <= sr.subY + sr.subH) {
                app.ToggleSearchSubfolders();
            } else if (app.searchEditHwnd) {
                SetFocus(app.searchEditHwnd);
            }
            return 0;
        }
        float sbTop = app.searchBarOpen ? mm::kThumbSearchBarHeightPx : 0.0f;
        auto sb = mm::ComputeThumbScrollbarRects(
            app.renderer.ViewportW(), app.renderer.ViewportH(), app.thumbLayout.totalH, app.thumbScrollY, sbTop);
        if (sb.visible && (float)mx >= sb.barX) {
            app.thumbScroller.Cancel();
            double maxY = std::max(0.0, (double)app.thumbLayout.totalH - (double)app.renderer.ViewportH());
            double rowStep = std::max(60.0, (double)(app.thumbLayout.cellH + 10.0f));
            if ((float)my < sb.trackY) {
                app.thumbScrollY = std::clamp(app.thumbScrollY - rowStep, 0.0, maxY);
            } else if ((float)my > sb.trackY + sb.trackH) {
                app.thumbScrollY = std::clamp(app.thumbScrollY + rowStep, 0.0, maxY);
            } else {
                if ((float)my >= sb.thumbY && (float)my <= sb.thumbY + sb.thumbH) {
                    app.thumbScrollDragGrabOffsetY = (double)my - (double)sb.thumbY;
                } else {
                    app.thumbScrollDragGrabOffsetY = (double)sb.thumbH * 0.5;
                    double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
                    double frac = std::clamp(((double)my - app.thumbScrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
                    app.thumbScrollY = frac * maxY;
                }
                app.thumbScrollBarDrag = true;
                app.thumbScrollBarHover = true;
                SetCapture(hwnd);
            }
            int vs = 0, ve = 0;
            app.GetVisibleThumbRange(vs, ve);
            int focusIdx = (app.thumbSelected >= 0) ? app.thumbSelected : app.thumbLastVisited;
            if (vs != app.lastThumbVisStart || ve != app.lastThumbVisEnd || focusIdx != app.lastThumbFocusIdx) {
                app.thumbPool.Reprioritize(app.thumbViewGen, vs, ve);
                app.ScheduleThumbArchivePreloads();
            }
            app.dirty = true;
            return 0;
        }
        int hit = mm::HitTestThumbGrid(app.thumbLayout, (float)mx, (float)my, app.thumbScrollY);
        if (hit >= 0) {
            app.SelectThumbIndex(hit, false);
            app.lastThumbOpenTimeSec = mm::GetMonotonicTimeSec();
            app.OpenSelectedThumbItem();
        }
        return 0;
    }
    if (app.viewMode == AppViewMode::ImageView && app.cfg.imageSidebarMode != 0 && !app.doc.pages.empty() &&
        !(app.cfg.scrubBarEdge == 3 && app.scrubVisible)) {
        int mx = GET_X_LPARAM(lp);
        int my = GET_Y_LPARAM(lp);
        double maxX = 0.0, maxY = 0.0;
        app.GetScrollBounds(maxX, maxY);
        float totalH = (float)(maxY + (double)std::max(1, app.renderer.ViewportH()));
        auto sb = mm::ComputeThumbScrollbarRects(app.renderer.ViewportW(), app.renderer.ViewportH(), totalH, app.scrollY);
        if (sb.visible && (float)mx >= sb.barX) {
            app.CancelAllScrolls();
            app.webtoonPageLockedToStep = false;
            double vStep = std::max(60.0, (double)app.renderer.ViewportH() * 0.4);
            if ((float)my < sb.trackY) {
                app.scrollY = std::clamp(app.scrollY - vStep, 0.0, maxY);
            } else if ((float)my > sb.trackY + sb.trackH) {
                app.scrollY = std::clamp(app.scrollY + vStep, 0.0, maxY);
            } else {
                if ((float)my >= sb.thumbY && (float)my <= sb.thumbY + sb.thumbH) {
                    app.imgScrollDragGrabOffsetY = (double)my - (double)sb.thumbY;
                } else {
                    app.imgScrollDragGrabOffsetY = (double)sb.thumbH * 0.5;
                    double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
                    double frac = std::clamp(((double)my - app.imgScrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
                    app.scrollY = frac * maxY;
                }
                app.imgScrollBarDrag = true;
                app.imgScrollBarReveal = true;
                app.imgScrollBarHover = true;
                SetCapture(hwnd);
            }
            app.ClampScroll();
            if (app.webtoonMode) app.SchedulePrefetch();
            app.dirty = true;
            return 0;
        }
    }
    if (app.viewMode == AppViewMode::ImageView && app.scrubVisible) {
        double frac = 0.0;
        int pg = 0;
        if (app.HitTestScrubBar(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), frac, pg, false)) {
            app.scrubDragging = true;
            app.scrubHovering = true;
            app.ApplyScrubAtCursor(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            SetCapture(hwnd);
            return 0;
        }
    }
    app.leftDragging = true;
    app.leftMoved = false;
    app.leftDownPt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    app.leftDragLast = app.leftDownPt;
    SetCapture(hwnd);
    return 0;
}

LRESULT HandleLButtonUp(ViewerApp& app) {
    if (app.imgScrollBarDrag) {
        app.imgScrollBarDrag = false;
        ReleaseCapture();
        app.dirty = true;
        return 0;
    }
    if (app.thumbScrollBarDrag) {
        app.thumbScrollBarDrag = false;
        ReleaseCapture();
        app.dirty = true;
        return 0;
    }
    if (app.scrubDragging) {
        app.scrubDragging = false;
        ReleaseCapture();
        app.dirty = true;
        return 0;
    }
    if (app.leftDragging) {
        bool wasMoved = app.leftMoved;
        app.leftDragging = false;
        app.leftMoved = false;
        ReleaseCapture();
        if (!wasMoved && app.viewMode == AppViewMode::ImageView) {
            // Instant 0 ms left-click -> next page (thumbnail click returns early in WM_LBUTTONDOWN)
            app.StepPage(1, true);
        }
    }
    return 0;
}

LRESULT HandleMouseMove(ViewerApp& app, HWND hwnd, LPARAM lp) {
    int mx = GET_X_LPARAM(lp);
    int my = GET_Y_LPARAM(lp);
    POINT screenPt{};
    bool gotScreen = (GetCursorPos(&screenPt) != 0);
    if (gotScreen) {
        if (!app.hasLastMouseScreenPt) {
            app.lastMouseScreenPt = screenPt;
            app.hasLastMouseScreenPt = true;
            app.lastMouseMoveSec = mm::GetMonotonicTimeSec();
        } else if (screenPt.x != app.lastMouseScreenPt.x || screenPt.y != app.lastMouseScreenPt.y) {
            app.lastMouseScreenPt = screenPt;
            app.lastMouseMoveSec = mm::GetMonotonicTimeSec();
            if (app.cursorHidden) app.SetCursorHidden(false);
        } else if (app.cursorHidden) {
            // Ignore phantom WM_MOUSEMOVE synthesized by focus/menu/redraw so thumbnails stay put.
            return 0;
        }
    }
    if (!app.mouseLeaveTracked) {
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        app.mouseLeaveTracked = true;
    }
    if (app.fullscreen && app.mainMenu && !app.inMenuLoop) {
        if (my <= 6 && !app.fsMenuShown) {
            SetMenu(hwnd, app.mainMenu);
            app.fsMenuShown = true;
        } else if (my > 52 && app.fsMenuShown) {
            SetMenu(hwnd, nullptr);
            app.fsMenuShown = false;
        }
    }
    if (app.viewMode != AppViewMode::ImageView) {
        app.scrubVisible = false;
        app.scrubHovering = false;
        if (app.searchBarOpen) {
            auto sr = mm::ComputeThumbSearchBarRects(app.renderer.ViewportW());
            bool inBar = (float)my < sr.barH;
            bool hc = inBar && (float)mx >= sr.clearX && (float)mx <= sr.clearX + sr.clearW &&
                      (float)my >= sr.clearY && (float)my <= sr.clearY + sr.clearH;
            bool hs = inBar && (float)mx >= sr.subX && (float)mx <= sr.subX + sr.subW &&
                      (float)my >= sr.subY && (float)my <= sr.subY + sr.subH;
            if (hc != app.searchClearHover || hs != app.searchSubHover) {
                app.searchClearHover = hc;
                app.searchSubHover = hs;
                app.dirty = true;
            }
            if (inBar) {
                if (app.thumbScrollBarHover) { app.thumbScrollBarHover = false; app.dirty = true; }
                return 0;
            }
        }
        float sbTop = app.searchBarOpen ? mm::kThumbSearchBarHeightPx : 0.0f;
        auto sb = mm::ComputeThumbScrollbarRects(
            app.renderer.ViewportW(), app.renderer.ViewportH(), app.thumbLayout.totalH, app.thumbScrollY, sbTop);
        if (app.thumbScrollBarDrag && sb.visible) {
            app.thumbScroller.Cancel();
            double maxY = std::max(0.0, (double)app.thumbLayout.totalH - (double)app.renderer.ViewportH());
            double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
            double frac = std::clamp(((double)my - app.thumbScrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
            app.thumbScrollY = frac * maxY;
            int vs = 0, ve = 0;
            app.GetVisibleThumbRange(vs, ve);
            int focusIdx = (app.thumbSelected >= 0) ? app.thumbSelected : app.thumbLastVisited;
            if (vs != app.lastThumbVisStart || ve != app.lastThumbVisEnd || focusIdx != app.lastThumbFocusIdx) {
                app.thumbPool.Reprioritize(app.thumbViewGen, vs, ve);
                app.ScheduleThumbArchivePreloads();
            }
            app.dirty = true;
            return 0;
        }
        bool overSb = sb.visible && (float)mx >= sb.barX;
        if (overSb != app.thumbScrollBarHover) {
            app.thumbScrollBarHover = overSb;
            app.dirty = true;
        }
        if (overSb) {
            if (app.thumbSelected != -1) {
                app.thumbSelected = -1;
                app.SyncThumbSelectionFlags();
                app.UpdateWindowTitle();
                app.dirty = true;
            }
            return 0;
        }
        int hit = mm::HitTestThumbGrid(app.thumbLayout, (float)mx, (float)my, app.thumbScrollY);
        if (hit != app.thumbSelected) {
            app.thumbSelected = hit;
            app.SyncThumbSelectionFlags();
            if (hit >= 0) app.ScheduleThumbArchivePreloads();
            app.UpdateWindowTitle();
            app.dirty = true;
        }
        return 0;
    }
    if (app.imgScrollBarDrag) {
        double maxX = 0.0, maxY = 0.0;
        app.GetScrollBounds(maxX, maxY);
        float totalH = (float)(maxY + (double)std::max(1, app.renderer.ViewportH()));
        auto sb = mm::ComputeThumbScrollbarRects(app.renderer.ViewportW(), app.renderer.ViewportH(), totalH, app.scrollY);
        if (sb.visible) {
            app.scroller.Cancel();
            app.padScroller.Cancel();
            app.webtoonPageLockedToStep = false;
            double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
            double frac = std::clamp(((double)my - app.imgScrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
            app.scrollY = frac * maxY;
            app.ClampScroll();
            if (app.webtoonMode) app.SchedulePrefetch();
            app.dirty = true;
        }
        return 0;
    }
    if (app.scrubDragging) {
        app.ApplyScrubAtCursor(mx, my);
        return 0;
    }
    if (app.cfg.imageSidebarMode != 0 && !app.doc.pages.empty()) {
        double maxX = 0.0, maxY = 0.0;
        app.GetScrollBounds(maxX, maxY);
        float totalH = (float)(maxY + (double)std::max(1, app.renderer.ViewportH()));
        auto sb = mm::ComputeThumbScrollbarRects(app.renderer.ViewportW(), app.renderer.ViewportH(), totalH, app.scrollY);
        bool wantReveal = sb.visible && !(app.cfg.scrubBarEdge == 3 && app.scrubVisible) &&
                          ((app.cfg.imageSidebarMode == 2) ||
                           (app.cfg.imageSidebarMode == 1 && mx >= app.renderer.ViewportW() - 48));
        bool overSb = wantReveal && (float)mx >= sb.barX;
        if (wantReveal != app.imgScrollBarReveal || overSb != app.imgScrollBarHover) {
            app.imgScrollBarReveal = wantReveal;
            app.imgScrollBarHover = overSb;
            app.dirty = true;
        }
    } else if (app.imgScrollBarReveal || app.imgScrollBarHover) {
        app.imgScrollBarReveal = false;
        app.imgScrollBarHover = false;
        app.dirty = true;
    }
    {
        bool shouldShow = app.IsInScrubRevealZone(mx, my);
        double frac = 0.0;
        int pg = -1;
        bool overBar = (shouldShow || app.scrubVisible) && app.HitTestScrubBar(mx, my, frac, pg, false);
        if (overBar) shouldShow = true;
        if (shouldShow != app.scrubVisible || overBar != app.scrubHovering ||
            (overBar && (pg != app.scrubHoverPage || std::fabs(frac - app.scrubHoverPct) > 0.002))) {
            app.scrubVisible = shouldShow;
            app.scrubHovering = overBar;
            if (overBar) {
                app.scrubHoverPage = pg;
                app.scrubHoverPct = frac;
            }
            app.dirty = true;
        }
    }
    if (app.leftDragging) {
        if (!app.leftMoved && (std::abs(mx - app.leftDownPt.x) >= 6 || std::abs(my - app.leftDownPt.y) >= 6)) {
            app.leftMoved = true;
        }
        if (app.leftMoved) {
            app.webtoonPageLockedToStep = false;
            app.CancelAllScrolls();
            app.scrollX -= (double)(mx - app.leftDragLast.x);
            app.scrollY -= (double)(my - app.leftDragLast.y);
            app.ClampScroll();
            if (app.webtoonMode) app.SchedulePrefetch();
            app.dirty = true;
        }
        app.leftDragLast = { mx, my };
    }
    return 0;
}

LRESULT HandleRButtonDown(ViewerApp& app, HWND hwnd, LPARAM lp) {
    app.rightDown = true;
    app.rightDownPt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    SetCapture(hwnd);
    return 0;
}

LRESULT HandleRButtonUp(ViewerApp& app, LPARAM lp) {
    if (app.rightDown) {
        app.rightDown = false;
        ReleaseCapture();
        POINT cur = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int dx = cur.x - app.rightDownPt.x;
        int dy = cur.y - app.rightDownPt.y;
        if (std::abs(dy) >= app.cfg.gestureThresholdPx && std::abs(dy) > std::abs(dx)) {
            if (dy < 0) {
                mm::Log(mm::LogLevel::Info, "Gesture UP -> toggle fullscreen");
                app.ToggleFullscreen();
            } else {
                if (app.viewMode == AppViewMode::ImageView && !app.doc.pages.empty()) {
                    mm::Log(mm::LogLevel::Info, "Gesture DOWN -> current archive/folder image thumbs (F5)");
                    app.EnterArchiveThumbs();
                } else {
                    // Both ArchiveThumbs (.zip grid) and FolderThumbs back out cleanly one level!
                    mm::Log(mm::LogLevel::Info, "Gesture DOWN -> back out one level (Backspace)");
                    app.HandleBackspace();
                }
            }
        } else if (app.viewMode == AppViewMode::ImageView) {
            // Short right-click -> previous page (matches MangaMeeya; context menu is XButton1/2)
            app.StepPage(-1, true);
        } else {
            // Short right-click in Thumbnail View -> select hovered card and show context menu (Favorite / Open / etc.)
            int hit = mm::HitTestThumbGrid(app.thumbLayout, (float)cur.x, (float)cur.y, app.thumbScrollY);
            if (hit >= 0 && hit != app.thumbSelected) {
                app.thumbSelected = hit;
                app.SyncThumbSelectionFlags();
                app.UpdateWindowTitle();
                app.dirty = true;
            }
            POINT sp = cur;
            ClientToScreen(app.hwnd, &sp);
            app.ShowThumbContextMenu(sp);
        }
    }
    return 0;
}

LRESULT HandleXButtonUp(ViewerApp& app, HWND hwnd, LPARAM lp) {
    POINT sp = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    ClientToScreen(hwnd, &sp);
    app.ShowContextMenu(sp);
    return TRUE;
}

LRESULT HandleMouseWheel(ViewerApp& app, WPARAM wp) {
    int wheelDelta = GET_WHEEL_DELTA_WPARAM(wp);
    double notches = (double)wheelDelta / 120.0;
    if (app.viewMode != AppViewMode::ImageView) {
        double maxY = std::max(0.0, (double)app.thumbLayout.totalH - (double)app.renderer.ViewportH());
        double curTY = app.thumbScrollY + app.thumbScroller.RemainingY();
        double vh = (double)std::max(1, app.renderer.ViewportH());
        double step = std::max(20.0, mm::ResolveScrollStepPx(
            app.cfg.thScrollUnit, vh, (double)app.thumbLayout.totalH, (double)app.cfg.thumbScrollSpeedPct));
        double reqDY = -notches * step;
        double nextTY = std::clamp(curTY + reqDY, 0.0, maxY);
        double applyDY = (reqDY > 0.0) ? std::max(0.0, nextTY - curTY)
                       : (reqDY < 0.0) ? std::min(0.0, nextTY - curTY) : 0.0;
        if (std::fabs(applyDY) >= 1e-6) {
            app.thumbScroller.AddDelta(0.0, applyDY, mm::GetMonotonicTimeSec(), false, false);
            app.dirty = true;
        }
        return 0;
    }
    if ((GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0) {
        app.CancelAllScrolls();
        double vw = (double)std::max(1, app.renderer.ViewportW());
        double vh = (double)std::max(1, app.renderer.ViewportH());
        double mx = vw * 0.5, my = vh * 0.5;
        POINT pt{};
        if (app.hwnd && GetCursorPos(&pt) && ScreenToClient(app.hwnd, &pt)) {
            if (pt.x >= 0 && pt.x <= (int)vw && pt.y >= 0 && pt.y <= (int)vh) {
                mx = (double)pt.x;
                my = (double)pt.y;
            }
        }
        double factor = std::pow(1.15, notches);
        if (app.webtoonMode) {
            int oldTW = app.GetWebtoonTargetW();
            double oldDrawX0 = (oldTW < (int)vw) ? std::floor((vw - (double)oldTW) * 0.5) : -std::floor(app.scrollX);
            double u = (oldTW > 0) ? std::clamp((mx - oldDrawX0) / (double)oldTW, 0.0, 1.0) : 0.5;
            double oldDocY = app.scrollY + my;
            int anchorIdx = -1;
            double anchorFrac = 0.0;
            if (!app.doc.webtoonLayout.empty()) {
                for (const auto& it : app.doc.webtoonLayout) {
                    if (oldDocY < (double)(it.yTop + it.scaledH + app.cfg.webtoonGapPx) ||
                        it.pageIndex == app.doc.webtoonLayout.back().pageIndex) {
                        anchorIdx = it.pageIndex;
                        anchorFrac = std::clamp((oldDocY - (double)it.yTop) / std::max(1.0, (double)it.scaledH), 0.0, 1.0);
                        break;
                    }
                }
            }
            app.userZoom = std::clamp(app.userZoom * factor, 0.1, 6.0);
            app.interactiveZoom = true;
            app.zoomSettleDeadlineSec = mm::GetMonotonicTimeSec() + 0.12;
            app.RecomputeWebtoonLayout(false);
            int newTW = app.GetWebtoonTargetW();
            app.scrollX = (newTW > (int)vw) ? (u * (double)newTW - mx) : 0.0;
            if (anchorIdx >= 0) {
                for (const auto& it : app.doc.webtoonLayout) {
                    if (it.pageIndex == anchorIdx) {
                        app.scrollY = (double)it.yTop + anchorFrac * (double)it.scaledH - my;
                        break;
                    }
                }
            }
            app.ClampScroll();
        } else {
            int oldW = 0, oldH = 0;
            app.GetCurrentScaledSize(oldW, oldH);
            double oldDrawX0 = (oldW < (int)vw) ? std::floor((vw - (double)oldW) * 0.5) : -std::floor(app.scrollX);
            double oldDrawY0 = (oldH < (int)vh) ? std::floor((vh - (double)oldH) * 0.5) : -std::floor(app.scrollY);
            double u = (oldW > 0) ? std::clamp((mx - oldDrawX0) / (double)oldW, 0.0, 1.0) : 0.5;
            double v = (oldH > 0) ? std::clamp((my - oldDrawY0) / (double)oldH, 0.0, 1.0) : 0.5;
            app.userZoom = std::clamp(app.userZoom * factor, 0.1, 6.0);
            app.interactiveZoom = true;
            app.zoomSettleDeadlineSec = mm::GetMonotonicTimeSec() + 0.12;
            int newW = 0, newH = 0;
            app.GetCurrentScaledSize(newW, newH);
            app.scrollX = (newW > (int)vw) ? (u * (double)newW - mx) : 0.0;
            app.scrollY = (newH > (int)vh) ? (v * (double)newH - my) : 0.0;
            app.ClampScroll();
        }
        app.dirty = true;
    } else {
        double vw = (double)std::max(1, app.renderer.ViewportW());
        double vh = (double)std::max(1, app.renderer.ViewportH());
        double maxX = 0.0, maxY = 0.0;
        app.GetScrollBounds(maxX, maxY);
        int unit = app.webtoonMode ? app.cfg.wtScrollUnit : app.cfg.scrollUnit;
        double pct = app.webtoonMode ? (double)app.cfg.webtoonWheelStepPct : (double)app.cfg.mouseWheelVScrollSpeed;
        if (mm::ShouldRedirectVerticalToHorizontal(app.webtoonMode, maxX, maxY)) {
            double hBasis = std::min(vw, vh);
            double step = mm::ResolveScrollStepPx(unit, hBasis, maxX + vw, pct);
            double hDir = mm::HorizontalScrollDirForVerticalInput(app.cfg.viewingPosition, app.cfg.origin);
            app.IssueScrollStep(-notches * step * hDir, 0.0);
        } else {
            int dw = 0, dh = 0;
            app.GetCurrentScaledSize(dw, dh);
            double contentH = app.webtoonMode ? (double)app.doc.totalStripH : (double)dh;
            double step = mm::ResolveScrollStepPx(unit, vh, contentH, pct);
            app.IssueScrollStep(0.0, -notches * step);
            if (app.webtoonMode) app.SchedulePrefetch();
        }
    }
    return 0;
}

LRESULT HandleKeyDown(ViewerApp& app, WPARAM wp, LPARAM lp) {
    uint32_t vk = (uint32_t)wp;
    bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const auto& c = app.cfg;

    if (mm::MatchesKeybind(c.kbCopyName, vk, ctrlDown, shiftDown, altDown)) { app.CopyCurrentName(false); return 0; }
    if (mm::MatchesKeybind(c.kbDeleteFile, vk, ctrlDown, shiftDown, altDown)) { app.DeleteCurrentTarget(); return 0; }
    if (mm::MatchesKeybind(c.kbImageProps, vk, ctrlDown, shiftDown, altDown)) { app.ShowCurrentImageProperties(); return 0; }
    if (mm::MatchesKeybind(c.kbDrillUp, vk, ctrlDown, shiftDown, altDown)) { app.HandleBackspace(); return 0; }
    if (mm::MatchesKeybind(c.kbToggleThumbs, vk, ctrlDown, shiftDown, altDown)) { app.HandleF5(); return 0; }
    if (mm::MatchesKeybind(c.kbToggleFavorite, vk, ctrlDown, shiftDown, altDown)) { app.ToggleFavoriteCurrent(); return 0; }
    if (mm::MatchesKeybind(c.kbFullscreen, vk, ctrlDown, shiftDown, altDown) || wp == VK_F11) { app.ToggleFullscreen(); return 0; }
    if (wp == VK_ESCAPE) {
        if (app.searchBarOpen) app.CloseSearchBar(true);
        else if (app.fullscreen) app.ToggleFullscreen();
        else if (app.viewMode == AppViewMode::ArchiveThumbs) {
            app.ReturnToImageView(app.thumbSelected >= 0 ? app.thumbSelected : std::max(0, app.thumbLastVisited));
        }
        return 0;
    }

    if (app.viewMode != AppViewMode::ImageView) {
        if (mm::MatchesKeybind(c.kbSearch, vk, ctrlDown, shiftDown, altDown)) {
            app.OpenSearchBar();
            return 0;
        }
        if (app.viewMode == AppViewMode::FolderThumbs && !app.thumbContainerView && shiftDown && (wp == VK_LEFT || wp == VK_RIGHT)) {
            int delta = (wp == VK_RIGHT) ? 1 : -1;
            app.HopSiblingFolderInThumbs(delta);
            return 0;
        } else if (app.viewMode == AppViewMode::ArchiveThumbs &&
                   (mm::MatchesKeybind(c.kbNextContainer, vk, ctrlDown, shiftDown, altDown) ||
                    mm::MatchesKeybind(c.kbPrevContainer, vk, ctrlDown, shiftDown, altDown) ||
                    (shiftDown && (wp == VK_LEFT || wp == VK_RIGHT)))) {
            bool isNext = mm::MatchesKeybind(c.kbNextContainer, vk, ctrlDown, shiftDown, altDown) || wp == VK_RIGHT;
            app.OpenSiblingContainer(isNext ? 1 : -1, false, true);
            return 0;
        }

        int cols = std::max(1, app.thumbLayout.cols);
        bool hasAnchor = (app.thumbSelected >= 0 || app.thumbLastVisited >= 0);
        int base = (app.thumbSelected >= 0) ? app.thumbSelected : std::max(0, app.thumbLastVisited);
        if (wp == VK_LEFT) app.SelectThumbIndex(hasAnchor ? base - 1 : 0);
        else if (wp == VK_RIGHT) app.SelectThumbIndex(hasAnchor ? base + 1 : 0);
        else if (wp == VK_UP) app.SelectThumbIndex(hasAnchor ? base - cols : 0);
        else if (wp == VK_DOWN) app.SelectThumbIndex(hasAnchor ? base + cols : 0);
        else if (wp == VK_PRIOR) app.SelectThumbIndex(base - cols * 3);
        else if (wp == VK_NEXT) app.SelectThumbIndex(base + cols * 3);
        else if (wp == VK_HOME) app.SelectThumbIndex(0);
        else if (wp == VK_END) app.SelectThumbIndex((int)app.thumbItems.size() - 1);
        else if (wp == VK_RETURN) {
            if (app.thumbSelected < 0) app.thumbSelected = std::max(0, app.thumbLastVisited);
            app.OpenSelectedThumbItem();
        }
        return 0;
    }

    bool isRepeat = (lp & (1LL << 30)) != 0;
    double now = mm::GetMonotonicTimeSec();
    double vw = (double)std::max(1, app.renderer.ViewportW());
    double vh = (double)std::max(1, app.renderer.ViewportH());
    double maxX = 0.0, maxY = 0.0;
    app.GetScrollBounds(maxX, maxY);
    double contentW = maxX + vw;
    double contentH = maxY + vh;
    int activeUnit = app.webtoonMode ? c.wtScrollUnit : c.scrollUnit;
    double vPct = app.webtoonMode ? (double)c.webtoonScrollStepPct : (double)c.keyBoardVScrollSpeed;
    double hPct = app.webtoonMode ? (double)c.wtKeyBoardHScrollSpeed : (double)c.keyBoardHScrollSpeed;
    bool wideOnly = mm::ShouldRedirectVerticalToHorizontal(app.webtoonMode, maxX, maxY);
    double vStep = mm::ResolveScrollStepPx(activeUnit, vh, contentH, vPct);
    double hStep = mm::ResolveScrollStepPx(activeUnit, wideOnly ? std::min(vw, vh) : vw, contentW, hPct);
    bool holdOn = app.webtoonMode ? (c.wtHoldToScrollEnabled != 0) : (c.holdToScrollEnabled != 0);

    if (mm::MatchesKeybind(c.kbNextContainer, vk, ctrlDown, shiftDown, altDown)) {
        app.OpenSiblingContainer(1, false, true);
        return 0;
    }
    if (mm::MatchesKeybind(c.kbPrevContainer, vk, ctrlDown, shiftDown, altDown)) {
        app.OpenSiblingContainer(-1, false, true);
        return 0;
    }
    double hDir = mm::HorizontalScrollDirForVerticalInput(c.viewingPosition, c.origin);

    if (mm::MatchesKeybind(c.kbScrollDown, vk, ctrlDown, shiftDown, altDown)) {
        if (holdOn && !app.holdTracker.OnKeyDown(mm::HoldDir::Down, now, isRepeat)) return 0;
        if (wideOnly) app.IssueScrollStep(hStep * hDir, 0.0, isRepeat);
        else app.IssueScrollStep(0.0, vStep, isRepeat);
        if (app.webtoonMode) app.SchedulePrefetch();
        return 0;
    }
    if (mm::MatchesKeybind(c.kbScrollUp, vk, ctrlDown, shiftDown, altDown)) {
        if (holdOn && !app.holdTracker.OnKeyDown(mm::HoldDir::Up, now, isRepeat)) return 0;
        if (wideOnly) app.IssueScrollStep(-hStep * hDir, 0.0, isRepeat);
        else app.IssueScrollStep(0.0, -vStep, isRepeat);
        if (app.webtoonMode) app.SchedulePrefetch();
        return 0;
    }
    bool matchNext = mm::MatchesKeybind(c.kbNextPage, vk, ctrlDown, shiftDown, altDown);
    bool matchPrev = mm::MatchesKeybind(c.kbPrevPage, vk, ctrlDown, shiftDown, altDown);
    if (matchNext || matchPrev) {
        // Pan horizontally with Left/Right when zoomed wider than the window in Webtoon mode,
        // or in Normal mode when BOTH horizontal and vertical scrollbars exist.
        // Wide-only images (e.g. Fit Width spreads) flip pages immediately while Up/Down pan horizontally.
        bool canPanX = (maxX > 1.0 && (app.webtoonMode || maxY > 1.0));
        bool atEdge = matchNext ? (app.scrollX >= maxX - 1.0) : (app.scrollX <= 1.0);
        if (!canPanX || atEdge) {
            // Always allow holding Left/Right to scrub pages (even when wtHoldToScrollEnabled=1!).
            app.StepPage(matchNext ? 1 : -1, true);
        } else {
            mm::HoldDir dir = matchNext ? mm::HoldDir::Right : mm::HoldDir::Left;
            if (holdOn && !app.holdTracker.OnKeyDown(dir, now, isRepeat)) return 0;
            app.IssueScrollStep(matchNext ? hStep : -hStep, 0.0, isRepeat);
        }
        if (app.webtoonMode) app.SchedulePrefetch();
        return 0;
    }
    if (mm::MatchesKeybind(c.kbPageJumpFwd, vk, ctrlDown, shiftDown, altDown) ||
        (!ctrlDown && !shiftDown && !altDown && wp == VK_SPACE)) {
        if (app.webtoonMode) app.IssueScrollStep(0.0, vh * 0.9);
        else app.StepPage(1, true);
        return 0;
    }
    if (mm::MatchesKeybind(c.kbPageJumpBack, vk, ctrlDown, shiftDown, altDown)) {
        if (app.webtoonMode) app.IssueScrollStep(0.0, -vh * 0.9);
        else app.StepPage(-1, true);
        return 0;
    }
    if (mm::MatchesKeybind(c.kbFirstPage, vk, ctrlDown, shiftDown, altDown)) {
        app.CancelAllScrolls();
        app.currentPage = 0;
        app.scrollY = 0.0;
        app.AnchorPageScroll();
        app.SchedulePrefetch();
        app.dirty = true;
        return 0;
    }
    if (mm::MatchesKeybind(c.kbLastPage, vk, ctrlDown, shiftDown, altDown)) {
        app.CancelAllScrolls();
        if (app.webtoonMode) {
            app.GetScrollBounds(maxX, maxY);
            app.scrollY = maxY;
        } else if (!app.doc.pages.empty()) {
            app.currentPage = (int)app.doc.pages.size() - 1;
            app.AnchorPageScroll();
        }
        app.SchedulePrefetch();
        app.dirty = true;
        return 0;
    }
    if (mm::MatchesKeybind(c.kbToggleWebtoon, vk, ctrlDown, shiftDown, altDown)) { app.ToggleWebtoonMode(); app.SyncMenuChecks(); return 0; }
    if (mm::MatchesKeybind(c.kbToggleTwoPage, vk, ctrlDown, shiftDown, altDown)) { app.HandleCommand(IDM_TOGGLE_TWOPAGE); return 0; }
    if (mm::MatchesKeybind(c.kbToggleLinear, vk, ctrlDown, shiftDown, altDown)) { app.HandleCommand(IDM_TOGGLE_LINEAR); return 0; }
    if (mm::MatchesKeybind(c.kbScaleOrig, vk, ctrlDown, shiftDown, altDown)) { app.HandleCommand(IDM_SCALE_ORIGINAL); return 0; }
    if (mm::MatchesKeybind(c.kbScaleFitW, vk, ctrlDown, shiftDown, altDown)) { app.HandleCommand(IDM_SCALE_FITWIDTH); return 0; }
    if (mm::MatchesKeybind(c.kbScaleFitWin, vk, ctrlDown, shiftDown, altDown)) { app.HandleCommand(IDM_SCALE_FITWIN); return 0; }
    if (mm::MatchesKeybind(c.kbRotateCW, vk, ctrlDown, shiftDown, altDown)) { app.RotateCurrentPage(1); return 0; }
    if (mm::MatchesKeybind(c.kbRotateCCW, vk, ctrlDown, shiftDown, altDown)) { app.RotateCurrentPage(-1); return 0; }
    return 0;
}

LRESULT HandleKeyUp(ViewerApp& app, WPARAM wp) {
    uint32_t vk = (uint32_t)wp;
    const auto& c = app.cfg;
    if (vk == (c.kbScrollDown & mm::kKeyVkMask) || vk == VK_DOWN) { app.holdTracker.OnKeyUp(mm::HoldDir::Down); app.scroller.NotifyKeyUp(); app.thumbScroller.NotifyKeyUp(); }
    if (vk == (c.kbScrollUp & mm::kKeyVkMask)   || vk == VK_UP)   { app.holdTracker.OnKeyUp(mm::HoldDir::Up); app.scroller.NotifyKeyUp(); app.thumbScroller.NotifyKeyUp(); }
    if (vk == (c.kbPrevPage & mm::kKeyVkMask)   || vk == VK_LEFT) { app.holdTracker.OnKeyUp(mm::HoldDir::Left); app.scroller.NotifyKeyUp(); app.thumbScroller.NotifyKeyUp(); }
    if (vk == (c.kbNextPage & mm::kKeyVkMask)   || vk == VK_RIGHT){ app.holdTracker.OnKeyUp(mm::HoldDir::Right); app.scroller.NotifyKeyUp(); app.thumbScroller.NotifyKeyUp(); }
    return 0;
}

} // namespace mm::app
