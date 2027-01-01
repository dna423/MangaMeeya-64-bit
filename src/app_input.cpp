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
    if (hide == ui.cursorHidden) return;
    ui.cursorHidden = hide;
    if (hide && cfg.imageSidebarMode == 1 && !overlay.imgScrollBarDrag && (overlay.imgScrollBarReveal || overlay.imgScrollBarHover)) {
        overlay.imgScrollBarReveal = false;
        overlay.imgScrollBarHover = false;
        dirty = true;
    }
    if (!hwnd) return;
    POINT pt{};
    RECT rc{};
    if (GetCursorPos(&pt) && GetClientRect(hwnd, &rc)) {
        ScreenToClient(hwnd, &pt);
        if (PtInRect(&rc, pt)) {
            SetCursor((hide || (ui.lensActive && ui.lensInsideClient && viewMode == AppViewMode::ImageView))
                ? nullptr : LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
            // Force Windows to re-evaluate WM_SETCURSOR immediately without waiting for mouse move or redraw.
            SendMessageW(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        }
    }
}

void ViewerApp::SetLensActive(bool active) {
    if (active && (viewMode != AppViewMode::ImageView || doc.pages.empty())) return;
    if (active && hwnd) {
        POINT pt{};
        RECT rc{};
        if (GetCursorPos(&pt) && GetClientRect(hwnd, &rc)) {
            ScreenToClient(hwnd, &pt);
            ui.lensCursorX = (float)pt.x;
            ui.lensCursorY = (float)pt.y;
            ui.lensInsideClient = (PtInRect(&rc, pt) != 0);
        }
    }
    if (active == ui.lensActive) return;
    ui.lensActive = active;
    if (hwnd) {
        SendMessageW(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
    dirty = true;
}

void ViewerApp::ToggleZoomLens() {
    SetLensActive(!ui.lensActive);
}

void ViewerApp::ResetCursorIdleTimer() {
    POINT pt{};
    if (GetCursorPos(&pt)) {
        ui.lastMouseScreenPt = pt;
        ui.hasLastMouseScreenPt = true;
    }
    ui.lastMouseMoveSec = mm::GetMonotonicTimeSec();
}

void ViewerApp::UpdateCursorAutoHide(double now) {
    // Auto-hide cursor in fullscreen after 5s without real mouse movement
    if (ui.fullscreen && !ui.cursorHidden && !ui.inMenuLoop && !ui.fsMenuShown &&
        !overlay.scrubDragging && !overlay.imgScrollBarDrag && !thumb.scrollBarDrag &&
        !diag.smokeTest && hwnd && GetForegroundWindow() == hwnd &&
        (now - ui.lastMouseMoveSec) >= kFullscreenCursorHideSec) {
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
    if (!ui.fullscreen) {
        ui.savedStyle = (DWORD)GetWindowLongW(hwnd, GWL_STYLE);
        ui.savedPlacement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(hwnd, &ui.savedPlacement);
        HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hm, &mi);
        SetWindowLongW(hwnd, GWL_STYLE, ui.savedStyle & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE));
        if (ui.mainMenu) SetMenu(hwnd, nullptr);
        ui.fsMenuShown = false;
        SetWindowPos(hwnd, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        ui.fullscreen = true;
        SetCursorHidden(false);
        ResetCursorIdleTimer();
    } else {
        SetWindowLongW(hwnd, GWL_STYLE, ui.savedStyle);
        if (ui.mainMenu) SetMenu(hwnd, ui.mainMenu);
        ui.fsMenuShown = false;
        SetWindowPlacement(hwnd, &ui.savedPlacement);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        ui.fullscreen = false;
        ui.dpi = mm::GetWindowDpiSafe(hwnd);
        renderer.SetDpiScale((float)ui.dpi / 96.0f);
        SetCursorHidden(false);
    }
    SyncMenuChecks();
    dirty = true;
}

void ViewerApp::SaveWindowPlacementToConfig() {
    if (!hwnd || diag.smokeTest) return;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (ui.fullscreen && ui.savedPlacement.length == sizeof(WINDOWPLACEMENT)) {
        wp = ui.savedPlacement;
    } else if (!GetWindowPlacement(hwnd, &wp)) {
        return;
    }
    cfg.winX = wp.rcNormalPosition.left;
    cfg.winY = wp.rcNormalPosition.top;
    cfg.winW = std::max(320, (int)(wp.rcNormalPosition.right - wp.rcNormalPosition.left));
    cfg.winH = std::max(240, (int)(wp.rcNormalPosition.bottom - wp.rcNormalPosition.top));
    cfg.winMaximized = (wp.showCmd == SW_SHOWMAXIMIZED) ? 1 : 0;
    cfg.startFullscreen = ui.fullscreen ? 1 : 0;
    if ((viewMode == AppViewMode::FolderThumbs && thumb.favoritesView) || thumb.enteredFromFavorites) {
        cfg.startInFavorites = 1;
    } else {
        std::wstring activePath = (viewMode == AppViewMode::ImageView || viewMode == AppViewMode::ArchiveThumbs)
            ? doc.sourcePath
            : thumb.folderPath;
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
    AppendMenuW(mView, MF_STRING, IDM_FAVORITES_VIEW, L"Favorites\t/");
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
    if (!ui.mainMenu) return;
    auto chk = [&](UINT id, bool on) { CheckMenuItem(ui.mainMenu, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED)); };
    chk(IDM_SCALE_ORIGINAL, cfg.scaleMode == 0);
    chk(IDM_SCALE_FITWIDTH, cfg.scaleMode == 1);
    chk(IDM_SCALE_FITWIN, cfg.scaleMode == 2);
    CheckMenuRadioItem(ui.mainMenu, IDM_VIEWPOS_READING, IDM_VIEWPOS_PANLOCK,
                       IDM_VIEWPOS_READING + std::clamp(cfg.viewingPosition, 0, 6), MF_BYCOMMAND);
    CheckMenuRadioItem(ui.mainMenu, IDM_SIDEBAR_NONE, IDM_SIDEBAR_SHOW,
                       IDM_SIDEBAR_NONE + std::clamp(cfg.imageSidebarMode, 0, 2), MF_BYCOMMAND);
    chk(IDM_TOGGLE_TWOPAGE, cfg.twoPageMode != 0);
    chk(IDM_TWOPAGE_RTL, cfg.twoPageRtl != 0);
    chk(IDM_TWOPAGE_LTR, cfg.twoPageRtl == 0);
    chk(IDM_TWOPAGE_COVER, cfg.twoPageCoverSingle != 0);
    chk(IDM_TOGGLE_WEBTOON, webtoonMode);
    chk(IDM_TOGGLE_LINEAR, cfg.linearLightLanczos != 0);
    chk(IDM_TOGGLE_OSD, cfg.showOsd != 0);
    chk(IDM_TOGGLE_FULLSCREEN, ui.fullscreen);
    chk(IDM_FAVORITES_VIEW, viewMode == AppViewMode::FolderThumbs && thumb.favoritesView);
}

namespace {
struct ModalAnimGuard {
    ViewerApp& app;
    explicit ModalAnimGuard(ViewerApp& a) : app(a) {
        app.SetLensActive(false);
        app.BeginModalAnim();
    }
    ~ModalAnimGuard() { app.EndModalAnim(); }
};
} // namespace

void ViewerApp::ShowCurrentImageProperties() {
    ModalAnimGuard animGuard(*this);
    if (doc.pages.empty() || currentPage < 0 || currentPage >= (int)doc.pages.size()) return;
    const auto& pg = doc.pages[currentPage];
    mm::ImagePropsInfo info;
    if (doc.isArchive) {
        if (currentPage < 0 || currentPage >= (int)doc.arcEntries.size()) return;
        info.fileName = doc.arcEntries[currentPage].foldedFile;
        info.fullPath = doc.sourcePath + L" :: " + doc.arcEntries[currentPage].rawFullPath;
        info.fileSizeBytes = doc.arcEntries[currentPage].uncompressedSize;
        info.lastWriteUtc = doc.arcMtimeUtc;
    } else {
        if (currentPage < 0 || currentPage >= (int)doc.filePaths.size()) return;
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
    AppendMenuW(m, MF_STRING | ((viewMode == AppViewMode::FolderThumbs && thumb.favoritesView) ? MF_CHECKED : 0),
                IDM_FAVORITES_VIEW, L"View Favorites\t/");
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
    AppendMenuW(m, MF_STRING | (ui.fullscreen ? MF_CHECKED : 0), IDM_TOGGLE_FULLSCREEN, L"Fullscreen\tF11");
    AppendMenuW(m, MF_STRING, IDM_OPEN_FOLDER, L"Open Parent in Explorer");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    SetCursorHidden(false);
    {
        ModalAnimGuard animGuard(*this);
        SetForegroundWindow(hwnd);
        TrackPopupMenu(m, TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr);
    }
    DestroyMenu(m);
    ResetCursorIdleTimer();
}

void ViewerApp::ShowThumbContextMenu(POINT screenPt) {
    HMENU m = CreatePopupMenu();
    std::wstring targetPath;
    bool hasItem = (thumb.selected >= 0 && thumb.selected < (int)thumb.items.size());
    bool isLoose = false;
    if (hasItem) {
        targetPath = thumb.items[thumb.selected].path;
        isLoose = (thumb.items[thumb.selected].kind == mm::ThumbItemKind::LooseImage);
    } else if (viewMode == AppViewMode::FolderThumbs && !thumb.favoritesView && !thumb.containerView) {
        targetPath = thumb.folderPath;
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
    AppendMenuW(m, MF_STRING | ((viewMode == AppViewMode::FolderThumbs && thumb.favoritesView) ? MF_CHECKED : 0),
                IDM_FAVORITES_VIEW, L"View Favorites\t/");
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
    UINT cmd = 0;
    {
        ModalAnimGuard animGuard(*this);
        SetForegroundWindow(hwnd);
        cmd = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr);
    }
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
            if (viewMode == AppViewMode::FolderThumbs && thumb.favoritesView) {
                if (thumb.favReturnValid) {
                    AppViewMode retMode = thumb.favReturnMode;
                    bool retContainer = thumb.favReturnContainer;
                    std::wstring retFolder = thumb.favReturnFolder;
                    std::wstring retImg = thumb.favReturnImagePath;
                    thumb.favReturnValid = false;
                    // Disengage favorite lock so exiting via '/' or unchecking "View Favorites"
                    // cleanly drops back into normal folder browsing (parent folder for archives/images).
                    thumb.enteredFromFavorites = false;
                    thumb.favoriteReturnRootNorm.clear();
                    if (retMode == AppViewMode::FolderThumbs && !retFolder.empty()) {
                        if (retContainer) EnterContainerThumbs(retFolder, L"");
                        else EnterFolderThumbs(retFolder, L"");
                    } else if ((retMode == AppViewMode::ImageView || retMode == AppViewMode::ArchiveThumbs) && !retImg.empty()) {
                        std::wstring disk = mm::app::TrimTrailingSlashesW(mm::GetOuterDiskFilePath(retImg));
                        std::wstring parent = mm::app::TrimTrailingSlashesW(mm::app::GetParentDirW(disk));
                        if (!parent.empty() && _wcsicmp(parent.c_str(), disk.c_str()) != 0) {
                            EnterFolderThumbs(parent, disk);
                        } else if (!ExitFavoritesToParent()) {
                            FlashOsd(L"Already at drive root", 1.0);
                        }
                    } else if (!ExitFavoritesToParent()) {
                        FlashOsd(L"Select a favorite to exit to its folder", 1.5);
                    }
                } else if (!ExitFavoritesToParent()) {
                    FlashOsd(L"Select a favorite to exit to its folder", 1.5);
                }
            } else {
                AppViewMode prevMode = viewMode;
                bool prevContainer = thumb.containerView;
                std::wstring prevFolder = thumb.folderPath;
                std::wstring prevImg = doc.sourcePath;
                EnterFavoritesThumbs();
                bool hasOrigin = (prevMode == AppViewMode::FolderThumbs && !prevFolder.empty()) ||
                                 ((prevMode == AppViewMode::ImageView || prevMode == AppViewMode::ArchiveThumbs) && !prevImg.empty());
                if (hasOrigin) {
                    thumb.favReturnValid = true;
                    thumb.favReturnMode = prevMode;
                    thumb.favReturnContainer = prevContainer;
                    thumb.favReturnFolder = std::move(prevFolder);
                    thumb.favReturnImagePath = std::move(prevImg);
                }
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
                thumb.enteredFromFavorites = false;
                thumb.favoriteReturnRootNorm.clear();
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
            ModalAnimGuard animGuard(*this);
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
            ModalAnimGuard animGuard(*this);
            SaveWindowPlacementToConfig();
            std::wstring p;
            if (mm::PickSaveIniFile(hwnd, p, L"MangaMeeyaX64_config.ini")) {
                if (mm::SaveConfigIni(p, cfg)) FlashOsd(L"Exported config INI", 1.5);
                else FlashOsd(L"Export failed", 1.8);
            }
            break;
        }
        case IDM_IMPORT_LEGACY: {
            ModalAnimGuard animGuard(*this);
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
            ModalAnimGuard animGuard(*this);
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
            ModalAnimGuard animGuard(*this);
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
                overlay.archiveOsdUntilSec = mm::GetMonotonicTimeSec() + 5.0;
            } else {
                overlay.archiveOsdUntilSec = 0.0;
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
            overlay.imgScrollBarReveal = (cfg.imageSidebarMode == 2);
            overlay.imgScrollBarHover = false;
            overlay.imgScrollBarDrag = false;
            SyncMenuChecks();
            mm::SaveConfigIni(configPath, cfg);
            dirty = true;
            break;
        case IDM_TOGGLE_FULLSCREEN: ToggleFullscreen(); break;
        case IDM_OPEN_FOLDER: {
            std::wstring target;
            if (viewMode == AppViewMode::FolderThumbs) {
                if (thumb.favoritesView && thumb.selected >= 0 && thumb.selected < (int)thumb.items.size()) {
                    std::wstring disk = mm::GetOuterDiskFilePath(thumb.items[thumb.selected].path);
                    target = mm::app::IsDirectoryW(disk) ? disk : mm::app::GetParentDirW(disk);
                } else if (!thumb.folderPath.empty()) {
                    std::wstring disk = mm::GetOuterDiskFilePath(thumb.folderPath);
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

// 3. Unified Action Dispatch (Controller & Mouse Gestures) & Gamepad Polling
namespace {

bool IsWindowInOurProcess(HWND w) {
    if (!w) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

bool IsAnyMouseClickPadButtonHeld(const mm::AppConfig& c, const mm::GamepadEvents& gp) {
    auto ck = [&](int action, bool down) {
        return down && action == (int)mm::PadAction::MouseLeftClick;
    };
    uint16_t b = gp.buttonsHeldMask;
    return ck(c.padBtnA, (b & 0x1000u) != 0) ||
           ck(c.padBtnB, (b & 0x2000u) != 0) ||
           ck(c.padBtnX, (b & 0x4000u) != 0) ||
           ck(c.padBtnY, (b & 0x8000u) != 0) ||
           ck(c.padBtnLB, (b & 0x0100u) != 0) ||
           ck(c.padBtnRB, (b & 0x0200u) != 0) ||
           ck(c.padBtnStart, (b & 0x0010u) != 0) ||
           ck(c.padBtnBack, (b & 0x0020u) != 0) ||
           ck(c.padBtnL3, (b & 0x0040u) != 0) ||
           ck(c.padBtnR3, (b & 0x0080u) != 0) ||
           ck(c.padDpadUp, (b & 0x0001u) != 0) ||
           ck(c.padDpadDown, (b & 0x0002u) != 0) ||
           ck(c.padDpadLeft, (b & 0x0004u) != 0) ||
           ck(c.padDpadRight, (b & 0x0008u) != 0) ||
           ck(c.padBtnLT, gp.ltHeld) ||
           ck(c.padBtnRT, gp.rtHeld);
}

bool IsAnyMouseClickEdgeFired(const mm::AppConfig& c, const mm::GamepadEvents& gp) {
    auto ck = [&](int action, bool fired, bool isRepeat = false) {
        return fired && !isRepeat && action == (int)mm::PadAction::MouseLeftClick;
    };
    return ck(c.padBtnA, gp.btnA) ||
           ck(c.padBtnB, gp.btnB) ||
           ck(c.padBtnX, gp.btnX) ||
           ck(c.padBtnY, gp.btnY) ||
           ck(c.padBtnLB, gp.btnLB, gp.btnLBRepeat) ||
           ck(c.padBtnRB, gp.btnRB, gp.btnRBRepeat) ||
           ck(c.padBtnLT, gp.btnLT) ||
           ck(c.padBtnRT, gp.btnRT) ||
           ck(c.padBtnStart, gp.btnStart) ||
           ck(c.padBtnBack, gp.btnBack) ||
           ck(c.padBtnL3, gp.btnL3) ||
           ck(c.padBtnR3, gp.btnR3) ||
           ck(c.padDpadUp, gp.dpadUp, (gp.dpadRepeatMask & 8) != 0) ||
           ck(c.padDpadDown, gp.dpadDown, (gp.dpadRepeatMask & 4) != 0) ||
           ck(c.padDpadLeft, gp.dpadLeft, (gp.dpadRepeatMask & 2) != 0) ||
           ck(c.padDpadRight, gp.dpadRight, (gp.dpadRepeatMask & 1) != 0);
}

bool GetSafeVisibleWindowRect(HWND w, RECT& outRc) {
    if (!w) return false;
    RECT winRc{};
    RECT cliRc{};
    if (!GetWindowRect(w, &winRc) || !GetClientRect(w, &cliRc)) return false;
    MapWindowPoints(w, nullptr, (POINT*)&cliRc, 2);
    RECT combined{};
    combined.left = cliRc.left;
    combined.top = winRc.top;
    combined.right = cliRc.right;
    combined.bottom = cliRc.bottom;
    HMONITOR hMon = MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        if (!IntersectRect(&outRc, &combined, &mi.rcMonitor)) return false;
        return outRc.right > outRc.left && outRc.bottom > outRc.top;
    }
    outRc = combined;
    return outRc.right > outRc.left && outRc.bottom > outRc.top;
}

struct ModalBoundsCtx {
    RECT unionRc{};
    bool hasRect = false;
};

BOOL CALLBACK EnumModalPopupBoundsProc(HWND w, LPARAM lp) {
    if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
    wchar_t cls[32]{};
    if (GetClassNameW(w, cls, 32) <= 0) return TRUE;
    if (_wcsicmp(cls, L"#32768") == 0 || _wcsicmp(cls, L"ComboLBox") == 0) {
        RECT r{};
        if (GetWindowRect(w, &r) && r.right > r.left && r.bottom > r.top) {
            auto* ctx = (ModalBoundsCtx*)lp;
            if (!ctx->hasRect) {
                ctx->unionRc = r;
                ctx->hasRect = true;
            } else {
                RECT merged{};
                UnionRect(&merged, &ctx->unionRc, &r);
                ctx->unionRc = merged;
            }
        }
    }
    return TRUE;
}

void StepRightStickCursor(ViewerApp& app, const mm::GamepadEvents& gp,
                          double now, double frameDt, HWND activeWnd, bool modalMode) {
    double dScale = (double)app.renderer.DpiScale();
    double cursorMaxSpeed = app.cfg.padRightStickSpeed * dScale;
    double cursorAccel = app.cfg.padRightStickSpeed * 12.0 * dScale;
    double targetRVX = gp.rightStickX * cursorMaxSpeed;
    double targetRVY = gp.rightStickY * cursorMaxSpeed;
    app.pad.rightStickVelX = mm::GamepadInput::StepAnalogVelocity(
        app.pad.rightStickVelX, targetRVX, cursorAccel, frameDt, 0.035);
    app.pad.rightStickVelY = mm::GamepadInput::StepAnalogVelocity(
        app.pad.rightStickVelY, targetRVY, cursorAccel, frameDt, 0.035);
    if (!gp.rightStickActive &&
        std::fabs(app.pad.rightStickVelX) <= 1.0 &&
        std::fabs(app.pad.rightStickVelY) <= 1.0) {
        app.pad.cursorAccumX = 0.0;
        app.pad.cursorAccumY = 0.0;
        return;
    }

    app.pad.rightStickMoving = true;
    app.pad.cursorAccumX += app.pad.rightStickVelX * frameDt;
    app.pad.cursorAccumY += app.pad.rightStickVelY * frameDt;
    int dx = (int)app.pad.cursorAccumX;
    int dy = (int)app.pad.cursorAccumY;
    app.pad.cursorAccumX -= (double)dx;
    app.pad.cursorAccumY -= (double)dy;
    if ((dx == 0 && dy == 0) || !app.hwnd) return;

    POINT cur{};
    if (!GetCursorPos(&cur)) return;

    RECT clampRc{};
    bool gotClamp = false;
    if (modalMode) {
        HWND baseWnd = activeWnd ? activeWnd : app.hwnd;
        ModalBoundsCtx ctx{};
        RECT baseRc{};
        if (GetSafeVisibleWindowRect(baseWnd, baseRc)) {
            ctx.unionRc = baseRc;
            ctx.hasRect = true;
        }
        EnumThreadWindows(GetCurrentThreadId(), EnumModalPopupBoundsProc, (LPARAM)&ctx);
        if (ctx.hasRect) {
            HMONITOR hMon = MonitorFromWindow(baseWnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (hMon && GetMonitorInfoW(hMon, &mi)) {
                gotClamp = (IntersectRect(&clampRc, &ctx.unionRc, &mi.rcMonitor) != 0);
            } else {
                clampRc = ctx.unionRc;
                gotClamp = true;
            }
        }
    } else {
        gotClamp = GetSafeVisibleWindowRect(app.hwnd, clampRc);
    }
    if (!gotClamp || clampRc.right <= clampRc.left || clampRc.bottom <= clampRc.top) return;

    int nx = std::clamp((int)cur.x + dx, (int)clampRc.left, std::max((int)clampRc.left, (int)clampRc.right - 1));
    int ny = std::clamp((int)cur.y + dy, (int)clampRc.top, std::max((int)clampRc.top, (int)clampRc.bottom - 1));
    if (nx == cur.x && ny == cur.y) return;

    SetCursorPos(nx, ny);
    app.pad.thumbNavUsedDpad = false;
    app.ui.lastMouseScreenPt = { nx, ny };
    app.ui.hasLastMouseScreenPt = true;
    app.ui.lastMouseMoveSec = now;
    if (!app.ui.lensActive && app.ui.cursorHidden) app.SetCursorHidden(false);

    if (!modalMode && app.anim.modalDepth == 0 && !app.ui.inMenuLoop && !app.pad.mouseLeftDown) {
        POINT cliPt{ nx, ny };
        RECT cliRc{};
        if (ScreenToClient(app.hwnd, &cliPt) && GetClientRect(app.hwnd, &cliRc)) {
            if (app.ui.fullscreen && app.ui.mainMenu && cliPt.y <= 6 && !app.ui.fsMenuShown) {
                SetMenu(app.hwnd, app.ui.mainMenu);
                app.ui.fsMenuShown = true;
            }
            if (PtInRect(&cliRc, cliPt)) {
                mm::app::HandleMouseMove(app, app.hwnd, MAKELPARAM(cliPt.x, cliPt.y));
            }
        }
    }
}

} // namespace

void ViewerApp::ReleaseGamepadMouseLeft() {
    if (!pad.mouseLeftDown) return;
    pad.mouseLeftDown = false;
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(1, &in, sizeof(in));
}

void ViewerApp::PerformGamepadLeftClick() {
    if (!hwnd || pad.mouseLeftDown) return;
    if (viewMode != AppViewMode::ImageView && anim.modalDepth == 0 && !ui.inMenuLoop && pad.thumbNavUsedDpad) {
        pad.thumbNavUsedDpad = false;
        if (thumb.selected < 0) thumb.selected = std::max(0, thumb.lastVisited);
        OpenSelectedThumbItem();
        return;
    }
    POINT pt{};
    if (GetCursorPos(&pt)) {
        HWND under = WindowFromPoint(pt);
        if (under && IsWindowInOurProcess(under)) {
            HWND root = GetAncestor(under, GA_ROOT);
            if (!root) root = under;
            if (!IsWindowEnabled(root)) return;
            LRESULT ht = SendMessageW(under, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y));
            switch (ht) {
                case HTCLOSE:
                    PostMessageW(root, WM_SYSCOMMAND, SC_CLOSE, 0);
                    return;
                case HTMINBUTTON:
                    if ((GetWindowLongW(root, GWL_STYLE) & WS_MINIMIZEBOX) != 0) {
                        PostMessageW(root, WM_SYSCOMMAND, SC_MINIMIZE, 0);
                    }
                    return;
                case HTMAXBUTTON:
                    if ((GetWindowLongW(root, GWL_STYLE) & WS_MAXIMIZEBOX) != 0) {
                        PostMessageW(root, WM_SYSCOMMAND, IsZoomed(root) ? SC_RESTORE : SC_MAXIMIZE, 0);
                    }
                    return;
                case HTCAPTION:
                case HTSYSMENU:
                case HTBORDER:
                case HTGROWBOX:
                case HTLEFT:
                case HTRIGHT:
                case HTTOP:
                case HTTOPLEFT:
                case HTTOPRIGHT:
                case HTBOTTOM:
                case HTBOTTOMLEFT:
                case HTBOTTOMRIGHT:
                    return;
                default:
                    break;
            }
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
            if (SendInput(1, &in, sizeof(in)) == 1) {
                pad.mouseLeftDown = true;
            }
            return;
        }
    }
    if (anim.modalDepth > 0 || ui.inMenuLoop) return;
    // Cursor outside our process windows: fall back safely without clicking another app or monitor.
    if (viewMode == AppViewMode::ImageView) {
        StepPage(1, true);
    } else {
        if (thumb.selected < 0) thumb.selected = std::max(0, thumb.lastVisited);
        OpenSelectedThumbItem();
    }
}

void ViewerApp::ExecutePadAction(int action, bool isRepeat) {
    bool inImage = (viewMode == AppViewMode::ImageView);
    switch ((mm::PadAction)action) {
        case mm::PadAction::NextPage:
            if (inImage) {
                StepPage(1, true);
            } else if (!thumb.items.empty()) {
                bool hasAnchor = (thumb.selected >= 0 || thumb.lastVisited >= 0);
                int base = (thumb.selected >= 0) ? thumb.selected : std::max(0, thumb.lastVisited);
                SelectThumbIndex(hasAnchor ? base + 1 : 0);
            }
            break;
        case mm::PadAction::PrevPage:
            if (inImage) {
                StepPage(-1, true);
            } else if (!thumb.items.empty()) {
                bool hasAnchor = (thumb.selected >= 0 || thumb.lastVisited >= 0);
                int base = (thumb.selected >= 0) ? thumb.selected : std::max(0, thumb.lastVisited);
                SelectThumbIndex(hasAnchor ? base - 1 : 0);
            }
            break;
        case mm::PadAction::ScrollDown:
        case mm::PadAction::ScrollUp: {
            double sign = (action == (int)mm::PadAction::ScrollDown) ? 1.0 : -1.0;
            double vh = (double)std::max(1, renderer.ViewportH());
            if (!inImage) {
                double maxY = std::max(0.0, (double)thumb.layout.totalH - vh);
                double step = std::max(20.0, mm::ResolveScrollStepPx(
                    cfg.thScrollUnit, vh, (double)thumb.layout.totalH, (double)cfg.thumbScrollSpeedPct));
                double curTY = thumb.scrollY + thumb.scroller.RemainingY();
                double reqDY = sign * step;
                double nextTY = std::clamp(curTY + reqDY, 0.0, maxY);
                double applyDY = (reqDY > 0.0) ? std::max(0.0, nextTY - curTY)
                               : (reqDY < 0.0) ? std::min(0.0, nextTY - curTY) : 0.0;
                if (std::fabs(applyDY) >= 1e-6) {
                    thumb.scroller.AddDelta(0.0, applyDY, mm::GetMonotonicTimeSec(), isRepeat, false);
                    dirty = true;
                }
                break;
            }
            double vw = (double)std::max(1, renderer.ViewportW());
            double maxX = 0.0, maxY = 0.0;
            GetScrollBounds(maxX, maxY);
            webtoonPageLockedToStep = false;
            if (mm::ShouldRedirectVerticalToHorizontal(webtoonMode, maxX, maxY)) {
                double hBasis = std::min(vw, vh);
                double step = mm::ResolveScrollStepPx(0, hBasis, maxX + vw, (double)cfg.padDpadScrollPct);
                double hDir = mm::HorizontalScrollDirForVerticalInput(cfg.viewingPosition, cfg.origin);
                double dx = sign * step * hDir;
                double curTargetX = scrollX + pad.scroller.RemainingX();
                double nextX = std::clamp(curTargetX + dx, 0.0, maxX);
                double applyDX = (dx > 0.0) ? std::max(0.0, nextX - curTargetX)
                               : (dx < 0.0) ? std::min(0.0, nextX - curTargetX) : 0.0;
                if (std::fabs(applyDX) >= 1e-6) {
                    bool clampedByBound = (std::fabs(applyDX) < std::fabs(dx) - 1e-6);
                    double maxRemX = (dx > 0.0) ? std::max(0.0, maxX - scrollX) : std::max(0.0, scrollX);
                    pad.scroller.AddDelta(applyDX, 0.0, mm::GetMonotonicTimeSec(),
                                         isRepeat, !clampedByBound, maxRemX);
                    pad.dpadScrollActive = true;
                    dirty = true;
                }
            } else {
                double step = mm::ResolveScrollStepPx(0, vh, maxY + vh, (double)cfg.padDpadScrollPct);
                double dy = sign * step;
                double curTargetY = scrollY + pad.scroller.RemainingY();
                double nextY = std::clamp(curTargetY + dy, 0.0, maxY);
                double applyDY = (dy > 0.0) ? std::max(0.0, nextY - curTargetY)
                               : (dy < 0.0) ? std::min(0.0, nextY - curTargetY) : 0.0;
                if (std::fabs(applyDY) >= 1e-6) {
                    bool clampedByBound = (std::fabs(applyDY) < std::fabs(dy) - 1e-6);
                    double maxRemY = (dy > 0.0) ? std::max(0.0, maxY - scrollY) : std::max(0.0, scrollY);
                    pad.scroller.AddDelta(0.0, applyDY, mm::GetMonotonicTimeSec(),
                                         isRepeat, !clampedByBound, maxRemY);
                    pad.dpadScrollActive = true;
                    if (webtoonMode) SchedulePrefetch();
                    dirty = true;
                }
            }
            break;
        }
        case mm::PadAction::NextContainer:
            if (viewMode == AppViewMode::FolderThumbs) HopSiblingFolderInThumbs(1);
            else OpenSiblingContainer(1, false, true);
            break;
        case mm::PadAction::PrevContainer:
            if (viewMode == AppViewMode::FolderThumbs) HopSiblingFolderInThumbs(-1);
            else OpenSiblingContainer(-1, false, true);
            break;
        case mm::PadAction::DrillUp: HandleBackspace(); break;
        case mm::PadAction::ToggleThumbs: HandleF5(); break;
        case mm::PadAction::ToggleWebtoon:
            if (inImage) { ToggleWebtoonMode(); SyncMenuChecks(); }
            break;
        case mm::PadAction::ToggleFullscreen: ToggleFullscreen(); break;
        case mm::PadAction::RotateCW:
            if (inImage) RotateCurrentPage(1);
            break;
        case mm::PadAction::RotateCCW:
            if (inImage) RotateCurrentPage(-1);
            break;
        case mm::PadAction::MarkFavorite: ToggleFavoriteCurrent(); break;
        case mm::PadAction::FavoritesView: HandleCommand(IDM_FAVORITES_VIEW); break;
        case mm::PadAction::ToggleZoomLens:
            if (!inImage) break;
            if (!ui.lensActive && hwnd) {
                POINT pt{};
                RECT rc{};
                if (GetClientRect(hwnd, &rc) && GetCursorPos(&pt)) {
                    ScreenToClient(hwnd, &pt);
                    if (!PtInRect(&rc, pt) && rc.right > rc.left && rc.bottom > rc.top) {
                        POINT ctr{ (rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2 };
                        ClientToScreen(hwnd, &ctr);
                        SetCursorPos(ctr.x, ctr.y);
                    }
                }
            }
            ToggleZoomLens();
            break;
        case mm::PadAction::CycleScaleMode: {
            if (!inImage) break;
            int next = (cfg.scaleMode + 1) % 3;
            HandleCommand(next == 0 ? IDM_SCALE_ORIGINAL : (next == 1 ? IDM_SCALE_FITWIDTH : IDM_SCALE_FITWIN));
            FlashOsd(next == 0 ? L"Scale: Original (100%)" :
                     (next == 1 ? L"Scale: Fit Width" : L"Scale: Fit Window"), 1.0);
            break;
        }
        case mm::PadAction::MouseLeftClick:
            if (!isRepeat) PerformGamepadLeftClick();
            break;
        case mm::PadAction::SmartThumbsOrBack:
            if (inImage && !doc.pages.empty()) EnterArchiveThumbs();
            else HandleBackspace();
            break;
        case mm::PadAction::ToggleTwoPage:
            if (inImage) HandleCommand(IDM_TOGGLE_TWOPAGE);
            break;
        case mm::PadAction::ToggleLinear:
            if (inImage) HandleCommand(IDM_TOGGLE_LINEAR);
            break;
        case mm::PadAction::PageJumpFwd:
            JumpPages(cfg.pageJumpCount);
            break;
        case mm::PadAction::PageJumpBack:
            JumpPages(-cfg.pageJumpCount);
            break;
        case mm::PadAction::FirstPage:
            if (!inImage) {
                if (!thumb.items.empty()) SelectThumbIndex(0);
            } else if (!doc.pages.empty()) {
                CancelAllScrolls();
                webtoonPageLockedToStep = false;
                currentPage = 0;
                scrollY = 0.0;
                AnchorPageScroll();
                SchedulePrefetch();
                UpdateWindowTitle();
                dirty = true;
            }
            break;
        case mm::PadAction::LastPage:
            if (!inImage) {
                if (!thumb.items.empty()) SelectThumbIndex((int)thumb.items.size() - 1);
            } else if (!doc.pages.empty()) {
                CancelAllScrolls();
                webtoonPageLockedToStep = false;
                currentPage = (int)doc.pages.size() - 1;
                if (webtoonMode) {
                    double maxX = 0.0, maxY = 0.0;
                    GetScrollBounds(maxX, maxY);
                    scrollY = maxY;
                } else {
                    AnchorPageScroll();
                }
                SchedulePrefetch();
                UpdateWindowTitle();
                dirty = true;
            }
            break;
        case mm::PadAction::ImageProps:
            if (inImage && hwnd) PostMessageW(hwnd, WM_COMMAND, IDM_IMAGE_PROPS, 0);
            break;
        case mm::PadAction::OpenSettings:
            if (hwnd) PostMessageW(hwnd, WM_COMMAND, IDM_SETTINGS_DLG, 0);
            break;
        case mm::PadAction::ContextMenu:
            if (hwnd) PostMessageW(hwnd, WM_APP_SHOW_CTX_MENU, 0, 0);
            break;
        case mm::PadAction::CopyName:
            CopyCurrentName(false);
            break;
        case mm::PadAction::RecycleImage:
            DeleteCurrentTarget();
            break;
        case mm::PadAction::SearchThumbs:
            if (!inImage) OpenSearchBar();
            break;
        default: break;
    }
}

void ViewerApp::UpdateGamepad(double now, double frameDt) {
    // Lazy XInput Gamepad polling (after Frame 1; 0% CPU when disconnected or unfocused)
    pad.stickMoving = false;
    pad.rightStickMoving = false;
    if (!diag.smokeTest && cfg.gamepadEnabled != 0) {
        HWND activeWnd = GetForegroundWindow();
        bool focused = (activeWnd && IsWindowInOurProcess(activeWnd));
        auto gp = pad.input.Poll(now, true, focused, cfg.padStickDeadzone,
                               cfg.padAllowDiagonals != 0, cfg.padStickXMode == 0);
        if (gp.connected) {
            if (pad.mouseLeftDown && !IsAnyMouseClickPadButtonHeld(cfg, gp)) {
                ReleaseGamepadMouseLeft();
            }
            StepRightStickCursor(*this, gp, now, frameDt, activeWnd, anim.modalDepth > 0 || ui.inMenuLoop);

            auto runBtn = [&](bool fired, int action, bool isRepeat = false) {
                if (!fired || action == (int)mm::PadAction::None) return;
                if (isRepeat && !mm::IsRepeatablePadAction(action)) return;
                ExecutePadAction(action, isRepeat);
            };

            if (viewMode != AppViewMode::ImageView) {
                int cols = std::max(1, thumb.layout.cols);
                bool hasAnchor = (thumb.selected >= 0 || thumb.lastVisited >= 0);
                int base = (thumb.selected >= 0) ? thumb.selected : std::max(0, thumb.lastVisited);

                runBtn(gp.btnA, cfg.padBtnA);
                runBtn(gp.btnB, cfg.padBtnB);
                runBtn(gp.btnX, cfg.padBtnX);
                runBtn(gp.btnY, cfg.padBtnY);
                runBtn(gp.btnLB, cfg.padBtnLB, gp.btnLBRepeat);
                runBtn(gp.btnRB, cfg.padBtnRB, gp.btnRBRepeat);
                runBtn(gp.btnLT, cfg.padBtnLT);
                runBtn(gp.btnRT, cfg.padBtnRT);
                runBtn(gp.btnStart, cfg.padBtnStart);
                runBtn(gp.btnBack, cfg.padBtnBack);
                runBtn(gp.btnL3, cfg.padBtnL3);
                runBtn(gp.btnR3, cfg.padBtnR3);

                // D-Pad & Left Stick X always navigate thumbnails cleanly like arrow keys!
                if (viewMode != AppViewMode::ImageView) {
                    if (gp.dpadRight || gp.stickRightStep) { SelectThumbIndex(hasAnchor ? base + 1 : 0); pad.thumbNavUsedDpad = true; }
                    if (gp.dpadLeft  || gp.stickLeftStep)  { SelectThumbIndex(hasAnchor ? base - 1 : 0); pad.thumbNavUsedDpad = true; }
                    if (gp.dpadDown) { SelectThumbIndex(hasAnchor ? base + cols : 0); pad.thumbNavUsedDpad = true; }
                    if (gp.dpadUp)   { SelectThumbIndex(hasAnchor ? base - cols : 0); pad.thumbNavUsedDpad = true; }

                    double targetVY = gp.stickY * cfg.padStickMaxSpeed;
                    pad.stickVelY = mm::GamepadInput::StepAnalogVelocity(pad.stickVelY, targetVY, cfg.padStickAccel, frameDt);
                    pad.stickVelX = 0.0;
                    pad.dpadScrollActive = false;
                    if (std::fabs(pad.stickVelY) > 1.0) {
                        pad.stickMoving = true;
                        double maxY = std::max(0.0, (double)thumb.layout.totalH - (double)renderer.ViewportH());
                        thumb.scroller.Cancel();
                        thumb.scrollY = std::clamp(thumb.scrollY + pad.stickVelY * frameDt, 0.0, maxY);
                        int vs = 0, ve = 0;
                        GetVisibleThumbRange(vs, ve);
                        int focusIdx = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;
                        if (vs != thumb.lastVisStart || ve != thumb.lastVisEnd || focusIdx != thumb.lastFocusIdx) {
                            thumbPool.Reprioritize(thumb.viewGen, vs, ve);
                            ScheduleThumbArchivePreloads();
                        }
                        dirty = true;
                    }
                }
            } else {
                runBtn(gp.btnA, cfg.padBtnA);
                runBtn(gp.btnB, cfg.padBtnB);
                runBtn(gp.btnX, cfg.padBtnX);
                runBtn(gp.btnY, cfg.padBtnY);
                runBtn(gp.btnLB, cfg.padBtnLB, gp.btnLBRepeat);
                runBtn(gp.btnRB, cfg.padBtnRB, gp.btnRBRepeat);
                runBtn(gp.btnLT, cfg.padBtnLT);
                runBtn(gp.btnRT, cfg.padBtnRT);
                runBtn(gp.btnStart, cfg.padBtnStart);
                runBtn(gp.btnBack, cfg.padBtnBack);
                runBtn(gp.btnL3, cfg.padBtnL3);
                runBtn(gp.btnR3, cfg.padBtnR3);
                runBtn(gp.dpadUp, cfg.padDpadUp, (gp.dpadRepeatMask & 8) != 0);
                runBtn(gp.dpadDown, cfg.padDpadDown, (gp.dpadRepeatMask & 4) != 0);
                runBtn(gp.dpadLeft, cfg.padDpadLeft, (gp.dpadRepeatMask & 2) != 0);
                runBtn(gp.dpadRight, cfg.padDpadRight, (gp.dpadRepeatMask & 1) != 0);
                if (pad.dpadScrollActive && !gp.dpadHeld) {
                    pad.scroller.NotifyKeyUp();
                    pad.dpadScrollActive = false;
                }

                if (cfg.padStickXMode == 0) {
                    if (gp.stickRightStep) StepPage(1, true);
                    if (gp.stickLeftStep) StepPage(-1, true);
                }

                // Smooth velocity-ramped analog stick scroll with inertial release coast (144Hz VSync!)
                double targetVY = gp.stickY * cfg.padStickMaxSpeed;
                double targetVX = (cfg.padStickXMode == 1) ? (gp.stickX * cfg.padStickMaxSpeed) : 0.0;
                pad.stickVelY = mm::GamepadInput::StepAnalogVelocity(pad.stickVelY, targetVY, cfg.padStickAccel, frameDt);
                pad.stickVelX = mm::GamepadInput::StepAnalogVelocity(pad.stickVelX, targetVX, cfg.padStickAccel, frameDt);

                if (std::fabs(pad.stickVelX) > 1.0 || std::fabs(pad.stickVelY) > 1.0) {
                    pad.stickMoving = true;
                    webtoonPageLockedToStep = false;
                    scroller.Cancel();
                    pad.scroller.Cancel();
                    double maxX = 0.0, maxY = 0.0;
                    GetScrollBounds(maxX, maxY);
                    if (mm::ShouldRedirectVerticalToHorizontal(webtoonMode, maxX, maxY)) {
                        double hDir = mm::HorizontalScrollDirForVerticalInput(cfg.viewingPosition, cfg.origin);
                        scrollX += (pad.stickVelX + pad.stickVelY * hDir) * frameDt;
                    } else {
                        scrollX += pad.stickVelX * frameDt;
                        scrollY += pad.stickVelY * frameDt;
                    }
                    ClampScroll();
                    if (webtoonMode) SchedulePrefetch();
                    dirty = true;
                }
            }
        } else {
            ReleaseGamepadMouseLeft();
            pad.stickVelX = pad.stickVelY = 0.0;
            pad.rightStickVelX = pad.rightStickVelY = 0.0;
            pad.cursorAccumX = pad.cursorAccumY = 0.0;
            pad.dpadScrollActive = false;
            pad.thumbNavUsedDpad = false;
        }
    } else {
        ReleaseGamepadMouseLeft();
        pad.stickVelX = pad.stickVelY = 0.0;
        pad.rightStickVelX = pad.rightStickVelY = 0.0;
        pad.cursorAccumX = pad.cursorAccumY = 0.0;
        pad.dpadScrollActive = false;
        pad.thumbNavUsedDpad = false;
    }
}

void SendVirtualKeyTap(WORD vk) {
    bool extended = (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT ||
                     vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
                     vk == VK_INSERT || vk == VK_DELETE);
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    DWORD baseFlags = extended ? KEYEVENTF_EXTENDEDKEY : 0;
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = vk;
    inputs[0].ki.wScan = (WORD)scan;
    inputs[0].ki.dwFlags = baseFlags;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[1].ki.wScan = (WORD)scan;
    inputs[1].ki.dwFlags = baseFlags | KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

static bool IsModalComboOrMenuOpen(HWND activeWnd, bool& outMenuOpen, bool& outComboOpen) {
    outMenuOpen = false;
    outComboOpen = false;
    if (!activeWnd) return false;
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    DWORD tid = GetWindowThreadProcessId(activeWnd, nullptr);
    if (!GetGUIThreadInfo(tid, &gti)) return false;
    if (gti.hwndMenuOwner != nullptr) {
        outMenuOpen = true;
        return true;
    }
    wchar_t cls[32]{};
    if (gti.hwndCapture && GetClassNameW(gti.hwndCapture, cls, 32) > 0 &&
        _wcsicmp(cls, L"ComboLBox") == 0) {
        outComboOpen = true;
        return true;
    }
    cls[0] = L'\0';
    if (gti.hwndFocus && GetClassNameW(gti.hwndFocus, cls, 32) > 0 &&
        _wcsicmp(cls, L"ComboBox") == 0 &&
        SendMessageW(gti.hwndFocus, CB_GETDROPPEDSTATE, 0, 0) != 0) {
        outComboOpen = true;
        return true;
    }
    return false;
}

static void FocusHoveredModalControlForDpad(HWND activeWnd) {
    if (!activeWnd) return;
    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    HWND under = WindowFromPoint(pt);
    if (!under || under == activeWnd || !IsChild(activeWnd, under)) return;
    if (!IsWindowEnabled(under) || !IsWindowVisible(under)) return;
    if ((GetWindowLongW(under, GWL_STYLE) & WS_TABSTOP) == 0) return;

    wchar_t cls[32]{};
    GetClassNameW(under, cls, 32);
    // Do not steal focus onto a SysTabControl32 unless hovering an actual tab button header.
    if (_wcsicmp(cls, L"SysTabControl32") == 0) {
        POINT tpt = pt;
        ScreenToClient(under, &tpt);
        struct TCHitTestInfoLocal { POINT pt; UINT flags; };
        TCHitTestInfoLocal hti{ tpt, 0 };
        constexpr UINT kTcmHitTest = 0x130Du;
        if ((int)SendMessageW(under, kTcmHitTest, 0, (LPARAM)&hti) < 0) return;
    }
    if (GetFocus() != under) {
        SetFocus(under);
    }
}

void SendModalWheelNotches(int notches) {
    if (notches == 0) return;
    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    HWND under = WindowFromPoint(pt);
    if (!under || !IsWindowInOurProcess(under)) return;
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    in.mi.mouseData = (DWORD)(notches * WHEEL_DELTA);
    SendInput(1, &in, sizeof(in));
}

void ViewerApp::UpdateGamepadModal(double now, double frameDt) {
    if (!hwnd || diag.smokeTest || cfg.gamepadEnabled == 0) {
        ReleaseGamepadMouseLeft();
        pad.rightStickVelX = pad.rightStickVelY = 0.0;
        pad.cursorAccumX = pad.cursorAccumY = 0.0;
        pad.modalNavUsedDpad = false;
        pad.modalWheelAccum = 0.0;
        return;
    }
    HWND activeWnd = GetForegroundWindow();
    bool focused = (activeWnd && IsWindowInOurProcess(activeWnd));
    auto gp = pad.input.Poll(now, true, focused, cfg.padStickDeadzone,
                           cfg.padAllowDiagonals != 0, cfg.padStickXMode == 0);
    if (!gp.connected) {
        ReleaseGamepadMouseLeft();
        pad.rightStickVelX = pad.rightStickVelY = 0.0;
        pad.cursorAccumX = pad.cursorAccumY = 0.0;
        pad.modalNavUsedDpad = false;
        pad.modalWheelAccum = 0.0;
        return;
    }
    pad.rightStickMoving = false;
    StepRightStickCursor(*this, gp, now, frameDt, activeWnd, true);

    if (mm::IsSettingsCapturingKeybind()) {
        ReleaseGamepadMouseLeft();
        pad.modalWheelAccum = 0.0;
        if (gp.btnB) SendVirtualKeyTap(VK_ESCAPE);
        return;
    }
    if (gp.rightStickActive) {
        pad.modalNavUsedDpad = false;
    }
    bool anyDpad = (gp.dpadUp || gp.dpadDown || gp.dpadLeft || gp.dpadRight);
    bool menuOpen = false, comboOpen = false;
    IsModalComboOrMenuOpen(activeWnd, menuOpen, comboOpen);
    if (anyDpad && !menuOpen && !comboOpen) {
        FocusHoveredModalControlForDpad(activeWnd);
    }
    if (gp.dpadUp)    { SendVirtualKeyTap(VK_UP);    pad.modalNavUsedDpad = true; }
    if (gp.dpadDown)  { SendVirtualKeyTap(VK_DOWN);  pad.modalNavUsedDpad = true; }
    if (gp.dpadLeft)  { SendVirtualKeyTap(VK_LEFT);  pad.modalNavUsedDpad = true; }
    if (gp.dpadRight) { SendVirtualKeyTap(VK_RIGHT); pad.modalNavUsedDpad = true; }

    if (pad.mouseLeftDown && !IsAnyMouseClickPadButtonHeld(cfg, gp)) {
        ReleaseGamepadMouseLeft();
    }
    if (IsAnyMouseClickEdgeFired(cfg, gp)) {
        if (pad.modalNavUsedDpad && (menuOpen || comboOpen)) {
            SendVirtualKeyTap(VK_RETURN);
            pad.modalNavUsedDpad = false;
        } else {
            PerformGamepadLeftClick();
        }
    }
    if (std::fabs(gp.stickY) > 0.001) {
        pad.modalWheelAccum += (-gp.stickY) * 14.0 * frameDt;
        if (std::fabs(pad.modalWheelAccum) >= 1.0) {
            int notches = (int)pad.modalWheelAccum;
            pad.modalWheelAccum -= (double)notches;
            SendModalWheelNotches(notches);
        }
    } else {
        pad.modalWheelAccum = 0.0;
    }
    if (gp.btnB) {
        SendVirtualKeyTap(VK_ESCAPE);
    }
}

// 4. Win32 Input, Drag-Drop & IPC Message Handlers
namespace mm::app {

LRESULT HandleDropFiles(ViewerApp& app, WPARAM wp) {
    HDROP hd = (HDROP)wp;
    wchar_t buf[MAX_PATH * 4]{};
    if (DragQueryFileW(hd, 0, buf, (UINT)(sizeof(buf) / sizeof(wchar_t))) > 0) {
        app.thumb.enteredFromFavorites = false;
        app.thumb.favoriteReturnRootNorm.clear();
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
        app.thumb.enteredFromFavorites = false;
        app.thumb.favoriteReturnRootNorm.clear();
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
    app.ui.leftDragging = false;
    app.overlay.scrubDragging = false;
    app.thumb.scrollBarDrag = false;
    app.thumb.scrollBarHover = false;
    app.overlay.imgScrollBarDrag = false;
    app.overlay.imgScrollBarHover = false;
    app.SetLensActive(false);
    app.SetCursorHidden(false);
    return 0;
}

LRESULT HandleWindowActivate(ViewerApp& app, WPARAM wp) {
    if (LOWORD(wp) == WA_INACTIVE) {
        app.holdTracker.ResetAll();
        app.ui.leftDragging = false;
        app.overlay.scrubDragging = false;
        app.thumb.scrollBarDrag = false;
        app.thumb.scrollBarHover = false;
        app.overlay.imgScrollBarDrag = false;
        app.overlay.imgScrollBarHover = false;
        app.SetLensActive(false);
        app.SetCursorHidden(false);
    } else {
        app.ResetCursorIdleTimer();
    }
    return 0;
}

LRESULT HandleSetCursor(ViewerApp& app, HWND hwnd, WPARAM wp, LPARAM lp) {
    if (LOWORD(lp) == HTCLIENT) {
        bool hideForLens = (app.ui.lensActive && app.ui.lensInsideClient &&
                            app.viewMode == AppViewMode::ImageView &&
                            !app.ui.inMenuLoop && GetForegroundWindow() == hwnd);
        bool hideForFs = (app.ui.fullscreen && app.ui.cursorHidden && !app.ui.inMenuLoop && GetForegroundWindow() == hwnd);
        if (hideForLens || hideForFs) {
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
        float dScale = app.renderer.DpiScale();
        if (app.search.barOpen && (float)my < mm::kThumbSearchBarHeightPx * dScale) {
            auto sr = mm::ComputeThumbSearchBarRects(app.renderer.ViewportW(), dScale);
            if ((float)mx >= sr.clearX && (float)mx <= sr.clearX + sr.clearW &&
                (float)my >= sr.clearY && (float)my <= sr.clearY + sr.clearH) {
                app.ClearSearchQuery();
            } else if ((float)mx >= sr.subX && (float)mx <= sr.subX + sr.subW &&
                       (float)my >= sr.subY && (float)my <= sr.subY + sr.subH) {
                app.ToggleSearchSubfolders();
            } else if (app.search.editHwnd) {
                SetFocus(app.search.editHwnd);
            }
            return 0;
        }
        float sbTop = app.search.barOpen ? (mm::kThumbSearchBarHeightPx * dScale) : 0.0f;
        auto sb = mm::ComputeThumbScrollbarRects(
            app.renderer.ViewportW(), app.renderer.ViewportH(), app.thumb.layout.totalH, app.thumb.scrollY, sbTop, dScale);
        if (sb.visible && (float)mx >= sb.barX) {
            app.thumb.scroller.Cancel();
            double maxY = std::max(0.0, (double)app.thumb.layout.totalH - (double)app.renderer.ViewportH());
            double rowStep = std::max(60.0, (double)(app.thumb.layout.cellH + 10.0f));
            if ((float)my < sb.trackY) {
                app.thumb.scrollY = std::clamp(app.thumb.scrollY - rowStep, 0.0, maxY);
            } else if ((float)my > sb.trackY + sb.trackH) {
                app.thumb.scrollY = std::clamp(app.thumb.scrollY + rowStep, 0.0, maxY);
            } else {
                if ((float)my >= sb.thumbY && (float)my <= sb.thumbY + sb.thumbH) {
                    app.thumb.scrollDragGrabOffsetY = (double)my - (double)sb.thumbY;
                } else {
                    app.thumb.scrollDragGrabOffsetY = (double)sb.thumbH * 0.5;
                    double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
                    double frac = std::clamp(((double)my - app.thumb.scrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
                    app.thumb.scrollY = frac * maxY;
                }
                app.thumb.scrollBarDrag = true;
                app.thumb.scrollBarHover = true;
                SetCapture(hwnd);
            }
            int vs = 0, ve = 0;
            app.GetVisibleThumbRange(vs, ve);
            int focusIdx = (app.thumb.selected >= 0) ? app.thumb.selected : app.thumb.lastVisited;
            if (vs != app.thumb.lastVisStart || ve != app.thumb.lastVisEnd || focusIdx != app.thumb.lastFocusIdx) {
                app.thumbPool.Reprioritize(app.thumb.viewGen, vs, ve);
                app.ScheduleThumbArchivePreloads();
            }
            app.dirty = true;
            return 0;
        }
        int hit = mm::HitTestThumbGrid(app.thumb.layout, (float)mx, (float)my, app.thumb.scrollY);
        if (hit >= 0) {
            app.SelectThumbIndex(hit, false);
            app.thumb.lastOpenTimeSec = mm::GetMonotonicTimeSec();
            app.OpenSelectedThumbItem();
        }
        return 0;
    }
    if (app.viewMode == AppViewMode::ImageView && app.cfg.imageSidebarMode != 0 && !app.doc.pages.empty() &&
        !(app.cfg.scrubBarEdge == 3 && app.overlay.scrubVisible)) {
        int mx = GET_X_LPARAM(lp);
        int my = GET_Y_LPARAM(lp);
        double maxX = 0.0, maxY = 0.0;
        app.GetScrollBounds(maxX, maxY);
        float totalH = (float)(maxY + (double)std::max(1, app.renderer.ViewportH()));
        auto sb = mm::ComputeThumbScrollbarRects(app.renderer.ViewportW(), app.renderer.ViewportH(), totalH, app.scrollY, 0.0f, app.renderer.DpiScale());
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
                    app.overlay.imgScrollDragGrabOffsetY = (double)my - (double)sb.thumbY;
                } else {
                    app.overlay.imgScrollDragGrabOffsetY = (double)sb.thumbH * 0.5;
                    double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
                    double frac = std::clamp(((double)my - app.overlay.imgScrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
                    app.scrollY = frac * maxY;
                }
                app.overlay.imgScrollBarDrag = true;
                app.overlay.imgScrollBarReveal = true;
                app.overlay.imgScrollBarHover = true;
                SetCapture(hwnd);
            }
            app.ClampScroll();
            if (app.webtoonMode) app.SchedulePrefetch();
            app.dirty = true;
            return 0;
        }
    }
    if (app.viewMode == AppViewMode::ImageView && app.overlay.scrubVisible) {
        double frac = 0.0;
        int pg = 0;
        if (app.HitTestScrubBar(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), frac, pg, false)) {
            app.overlay.scrubDragging = true;
            app.overlay.scrubHovering = true;
            app.ApplyScrubAtCursor(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            SetCapture(hwnd);
            return 0;
        }
    }
    app.ui.leftDragging = true;
    app.ui.leftMoved = false;
    app.ui.leftDownPt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    app.ui.leftDragLast = app.ui.leftDownPt;
    SetCapture(hwnd);
    return 0;
}

LRESULT HandleLButtonUp(ViewerApp& app) {
    if (app.overlay.imgScrollBarDrag) {
        app.overlay.imgScrollBarDrag = false;
        ReleaseCapture();
        app.dirty = true;
        return 0;
    }
    if (app.thumb.scrollBarDrag) {
        app.thumb.scrollBarDrag = false;
        ReleaseCapture();
        app.dirty = true;
        return 0;
    }
    if (app.overlay.scrubDragging) {
        app.overlay.scrubDragging = false;
        ReleaseCapture();
        app.dirty = true;
        return 0;
    }
    if (app.ui.leftDragging) {
        bool wasMoved = app.ui.leftMoved;
        app.ui.leftDragging = false;
        app.ui.leftMoved = false;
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
    app.ui.lensCursorX = (float)mx;
    app.ui.lensCursorY = (float)my;
    app.ui.lensInsideClient = true;
    if (app.ui.lensActive && app.viewMode == AppViewMode::ImageView) {
        app.dirty = true;
    }
    POINT screenPt{};
    bool gotScreen = (GetCursorPos(&screenPt) != 0);
    if (gotScreen) {
        if (!app.ui.hasLastMouseScreenPt) {
            app.ui.lastMouseScreenPt = screenPt;
            app.ui.hasLastMouseScreenPt = true;
            app.ui.lastMouseMoveSec = mm::GetMonotonicTimeSec();
        } else if (screenPt.x != app.ui.lastMouseScreenPt.x || screenPt.y != app.ui.lastMouseScreenPt.y) {
            app.pad.thumbNavUsedDpad = false;
            app.ui.lastMouseScreenPt = screenPt;
            app.ui.lastMouseMoveSec = mm::GetMonotonicTimeSec();
            if (app.ui.cursorHidden) app.SetCursorHidden(false);
        } else if (app.ui.cursorHidden) {
            // Ignore phantom WM_MOUSEMOVE synthesized by focus/menu/redraw so thumbnails stay put.
            return 0;
        }
    }
    if (!app.ui.mouseLeaveTracked) {
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        app.ui.mouseLeaveTracked = true;
    }
    if (app.ui.fullscreen && app.ui.mainMenu && !app.ui.inMenuLoop) {
        if (my <= 6 && !app.ui.fsMenuShown) {
            SetMenu(hwnd, app.ui.mainMenu);
            app.ui.fsMenuShown = true;
        } else if (my > 52 && app.ui.fsMenuShown) {
            SetMenu(hwnd, nullptr);
            app.ui.fsMenuShown = false;
        }
    }
    if (app.viewMode != AppViewMode::ImageView) {
        app.overlay.scrubVisible = false;
        app.overlay.scrubHovering = false;
        float dScale = app.renderer.DpiScale();
        if (app.search.barOpen) {
            auto sr = mm::ComputeThumbSearchBarRects(app.renderer.ViewportW(), dScale);
            bool inBar = (float)my < sr.barH;
            bool hc = inBar && (float)mx >= sr.clearX && (float)mx <= sr.clearX + sr.clearW &&
                      (float)my >= sr.clearY && (float)my <= sr.clearY + sr.clearH;
            bool hs = inBar && (float)mx >= sr.subX && (float)mx <= sr.subX + sr.subW &&
                      (float)my >= sr.subY && (float)my <= sr.subY + sr.subH;
            if (hc != app.search.clearHover || hs != app.search.subHover) {
                app.search.clearHover = hc;
                app.search.subHover = hs;
                app.dirty = true;
            }
            if (inBar) {
                if (app.thumb.scrollBarHover) { app.thumb.scrollBarHover = false; app.dirty = true; }
                return 0;
            }
        }
        float sbTop = app.search.barOpen ? (mm::kThumbSearchBarHeightPx * dScale) : 0.0f;
        auto sb = mm::ComputeThumbScrollbarRects(
            app.renderer.ViewportW(), app.renderer.ViewportH(), app.thumb.layout.totalH, app.thumb.scrollY, sbTop, dScale);
        if (app.thumb.scrollBarDrag && sb.visible) {
            app.thumb.scroller.Cancel();
            double maxY = std::max(0.0, (double)app.thumb.layout.totalH - (double)app.renderer.ViewportH());
            double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
            double frac = std::clamp(((double)my - app.thumb.scrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
            app.thumb.scrollY = frac * maxY;
            int vs = 0, ve = 0;
            app.GetVisibleThumbRange(vs, ve);
            int focusIdx = (app.thumb.selected >= 0) ? app.thumb.selected : app.thumb.lastVisited;
            if (vs != app.thumb.lastVisStart || ve != app.thumb.lastVisEnd || focusIdx != app.thumb.lastFocusIdx) {
                app.thumbPool.Reprioritize(app.thumb.viewGen, vs, ve);
                app.ScheduleThumbArchivePreloads();
            }
            app.dirty = true;
            return 0;
        }
        bool overSb = sb.visible && (float)mx >= sb.barX;
        if (overSb != app.thumb.scrollBarHover) {
            app.thumb.scrollBarHover = overSb;
            app.dirty = true;
        }
        if (overSb) {
            if (app.thumb.selected != -1) {
                app.thumb.selected = -1;
                app.SyncThumbSelectionFlags();
                app.UpdateWindowTitle();
                app.dirty = true;
            }
            return 0;
        }
        int hit = mm::HitTestThumbGrid(app.thumb.layout, (float)mx, (float)my, app.thumb.scrollY);
        if (hit != app.thumb.selected) {
            app.thumb.selected = hit;
            app.SyncThumbSelectionFlags();
            if (hit >= 0) app.ScheduleThumbArchivePreloads();
            app.UpdateWindowTitle();
            app.dirty = true;
        }
        return 0;
    }
    if (app.overlay.imgScrollBarDrag) {
        double maxX = 0.0, maxY = 0.0;
        app.GetScrollBounds(maxX, maxY);
        float totalH = (float)(maxY + (double)std::max(1, app.renderer.ViewportH()));
        auto sb = mm::ComputeThumbScrollbarRects(app.renderer.ViewportW(), app.renderer.ViewportH(), totalH, app.scrollY, 0.0f, app.renderer.DpiScale());
        if (sb.visible) {
            app.scroller.Cancel();
            app.pad.scroller.Cancel();
            app.webtoonPageLockedToStep = false;
            double usable = std::max(1.0, (double)(sb.trackH - sb.thumbH));
            double frac = std::clamp(((double)my - app.overlay.imgScrollDragGrabOffsetY - (double)sb.trackY) / usable, 0.0, 1.0);
            app.scrollY = frac * maxY;
            app.ClampScroll();
            if (app.webtoonMode) app.SchedulePrefetch();
            app.dirty = true;
        }
        return 0;
    }
    if (app.overlay.scrubDragging) {
        app.ApplyScrubAtCursor(mx, my);
        return 0;
    }
    if (app.cfg.imageSidebarMode != 0 && !app.doc.pages.empty()) {
        double maxX = 0.0, maxY = 0.0;
        app.GetScrollBounds(maxX, maxY);
        float totalH = (float)(maxY + (double)std::max(1, app.renderer.ViewportH()));
        auto sb = mm::ComputeThumbScrollbarRects(app.renderer.ViewportW(), app.renderer.ViewportH(), totalH, app.scrollY, 0.0f, app.renderer.DpiScale());
        bool wantReveal = sb.visible && !(app.cfg.scrubBarEdge == 3 && app.overlay.scrubVisible) &&
                          ((app.cfg.imageSidebarMode == 2) ||
                           (app.cfg.imageSidebarMode == 1 && mx >= app.renderer.ViewportW() - 48));
        bool overSb = wantReveal && (float)mx >= sb.barX;
        if (wantReveal != app.overlay.imgScrollBarReveal || overSb != app.overlay.imgScrollBarHover) {
            app.overlay.imgScrollBarReveal = wantReveal;
            app.overlay.imgScrollBarHover = overSb;
            app.dirty = true;
        }
    } else if (app.overlay.imgScrollBarReveal || app.overlay.imgScrollBarHover) {
        app.overlay.imgScrollBarReveal = false;
        app.overlay.imgScrollBarHover = false;
        app.dirty = true;
    }
    {
        bool shouldShow = app.IsInScrubRevealZone(mx, my);
        double frac = 0.0;
        int pg = -1;
        bool overBar = (shouldShow || app.overlay.scrubVisible) && app.HitTestScrubBar(mx, my, frac, pg, false);
        if (overBar) shouldShow = true;
        if (shouldShow != app.overlay.scrubVisible || overBar != app.overlay.scrubHovering ||
            (overBar && (pg != app.overlay.scrubHoverPage || std::fabs(frac - app.overlay.scrubHoverPct) > 0.002))) {
            app.overlay.scrubVisible = shouldShow;
            app.overlay.scrubHovering = overBar;
            if (overBar) {
                app.overlay.scrubHoverPage = pg;
                app.overlay.scrubHoverPct = frac;
            }
            app.dirty = true;
        }
    }
    if (app.ui.leftDragging) {
        if (!app.ui.leftMoved && (std::abs(mx - app.ui.leftDownPt.x) >= 6 || std::abs(my - app.ui.leftDownPt.y) >= 6)) {
            app.ui.leftMoved = true;
        }
        if (app.ui.leftMoved) {
            app.webtoonPageLockedToStep = false;
            app.CancelAllScrolls();
            app.scrollX -= (double)(mx - app.ui.leftDragLast.x);
            app.scrollY -= (double)(my - app.ui.leftDragLast.y);
            app.ClampScroll();
            if (app.webtoonMode) app.SchedulePrefetch();
            app.dirty = true;
        }
        app.ui.leftDragLast = { mx, my };
    }
    return 0;
}

LRESULT HandleRButtonDown(ViewerApp& app, HWND hwnd, LPARAM lp) {
    app.ui.rightDown = true;
    app.ui.rightDownPt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    SetCapture(hwnd);
    return 0;
}

LRESULT HandleRButtonUp(ViewerApp& app, LPARAM lp) {
    if (app.ui.rightDown) {
        app.ui.rightDown = false;
        ReleaseCapture();
        POINT cur = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int dx = cur.x - app.ui.rightDownPt.x;
        int dy = cur.y - app.ui.rightDownPt.y;
        int thresh = std::max(10, (int)std::lround((float)app.cfg.gestureThresholdPx * app.renderer.DpiScale()));
        if (std::max(std::abs(dx), std::abs(dy)) >= thresh) {
            const char* dirName = "";
            int chosenAction = (int)mm::PadAction::None;
            if (std::abs(dy) >= std::abs(dx)) {
                if (dy < 0) { dirName = "UP"; chosenAction = app.cfg.gestureUp; }
                else        { dirName = "DOWN"; chosenAction = app.cfg.gestureDown; }
            } else {
                if (dx < 0) { dirName = "LEFT"; chosenAction = app.cfg.gestureLeft; }
                else        { dirName = "RIGHT"; chosenAction = app.cfg.gestureRight; }
            }
            mm::LogFmt(mm::LogLevel::Info, "Gesture %s -> action=%d (dx=%d dy=%d thresh=%d)",
                       dirName, chosenAction, dx, dy, thresh);
            app.ExecutePadAction(chosenAction, false);
        } else if (app.viewMode == AppViewMode::ImageView) {
            // Short right-click -> previous page (matches MangaMeeya; context menu is XButton1/2)
            app.StepPage(-1, true);
        } else {
            // Short right-click in Thumbnail View -> select hovered card and show context menu (Favorite / Open / etc.)
            int hit = mm::HitTestThumbGrid(app.thumb.layout, (float)cur.x, (float)cur.y, app.thumb.scrollY);
            if (hit >= 0 && hit != app.thumb.selected) {
                app.thumb.selected = hit;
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

LRESULT HandleMButtonDown(ViewerApp& app, HWND hwnd, LPARAM lp) {
    if (app.viewMode != AppViewMode::ImageView) return 0;
    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    if (mm::MatchesKeybind(app.cfg.kbZoomLens, VK_MBUTTON, ctrl, shift, alt)) {
        app.ui.lensCursorX = (float)GET_X_LPARAM(lp);
        app.ui.lensCursorY = (float)GET_Y_LPARAM(lp);
        app.ui.lensInsideClient = true;
        app.ToggleZoomLens();
        if (app.hwnd && app.ui.lensActive) {
            SendMessageW(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        }
    }
    return 0;
}

LRESULT HandleXButtonUp(ViewerApp& app, HWND hwnd, WPARAM wp, LPARAM lp) {
    uint32_t xvk = (GET_XBUTTON_WPARAM(wp) == XBUTTON2) ? VK_XBUTTON2 : VK_XBUTTON1;
    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    if (app.viewMode == AppViewMode::ImageView && mm::MatchesKeybind(app.cfg.kbZoomLens, xvk, ctrl, shift, alt)) {
        app.ui.lensCursorX = (float)GET_X_LPARAM(lp);
        app.ui.lensCursorY = (float)GET_Y_LPARAM(lp);
        app.ui.lensInsideClient = true;
        app.ToggleZoomLens();
        return TRUE;
    }
    POINT sp = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    ClientToScreen(hwnd, &sp);
    app.ShowContextMenu(sp);
    return TRUE;
}

LRESULT HandleMouseWheel(ViewerApp& app, WPARAM wp, LPARAM lp) {
    if (app.hwnd) {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(app.hwnd, &pt);
        // Ignore wheel events over the non-client title bar or auto-revealed fullscreen menu bar.
        if (pt.y < 0) return 0;
        if (app.viewMode != AppViewMode::ImageView && app.search.barOpen &&
            (float)pt.y < mm::kThumbSearchBarHeightPx * app.renderer.DpiScale()) {
            return 0;
        }
    }
    int wheelDelta = GET_WHEEL_DELTA_WPARAM(wp);
    double notches = (double)wheelDelta / 120.0;
    if (app.viewMode != AppViewMode::ImageView) {
        double maxY = std::max(0.0, (double)app.thumb.layout.totalH - (double)app.renderer.ViewportH());
        double curTY = app.thumb.scrollY + app.thumb.scroller.RemainingY();
        double vh = (double)std::max(1, app.renderer.ViewportH());
        double step = std::max(20.0, mm::ResolveScrollStepPx(
            app.cfg.thScrollUnit, vh, (double)app.thumb.layout.totalH, (double)app.cfg.thumbScrollSpeedPct));
        double reqDY = -notches * step;
        double nextTY = std::clamp(curTY + reqDY, 0.0, maxY);
        double applyDY = (reqDY > 0.0) ? std::max(0.0, nextTY - curTY)
                       : (reqDY < 0.0) ? std::min(0.0, nextTY - curTY) : 0.0;
        if (std::fabs(applyDY) >= 1e-6) {
            app.thumb.scroller.AddDelta(0.0, applyDY, mm::GetMonotonicTimeSec(), false, false);
            app.dirty = true;
        }
        return 0;
    }
    if ((GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0) {
        if (app.ui.lensActive) {
            app.cfg.lensZoom = std::clamp(app.cfg.lensZoom * (float)std::pow(1.12, notches), 1.2f, 8.0f);
            wchar_t lbuf[64]{};
            std::swprintf(lbuf, 64, L"Lens zoom: %.1fx", app.cfg.lensZoom);
            app.FlashOsd(lbuf, 0.8);
            app.dirty = true;
            return 0;
        }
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
    if (mm::MatchesKeybind(c.kbFavoritesView, vk, ctrlDown, shiftDown, altDown)) { app.HandleCommand(IDM_FAVORITES_VIEW); return 0; }
    if (mm::MatchesKeybind(c.kbPageJumpFwd, vk, ctrlDown, shiftDown, altDown)) { app.JumpPages(c.pageJumpCount); return 0; }
    if (mm::MatchesKeybind(c.kbPageJumpBack, vk, ctrlDown, shiftDown, altDown)) { app.JumpPages(-c.pageJumpCount); return 0; }
    if (mm::MatchesKeybind(c.kbFullscreen, vk, ctrlDown, shiftDown, altDown) || wp == VK_F11) { app.ToggleFullscreen(); return 0; }
    if (wp == VK_ESCAPE) {
        if (app.ui.lensActive) app.SetLensActive(false);
        else if (app.search.barOpen) app.CloseSearchBar(true);
        else if (app.ui.fullscreen) app.ToggleFullscreen();
        else if (app.viewMode == AppViewMode::ArchiveThumbs) {
            app.ReturnToImageView(app.thumb.selected >= 0 ? app.thumb.selected : std::max(0, app.thumb.lastVisited));
        }
        return 0;
    }

    if (app.viewMode != AppViewMode::ImageView) {
        if (mm::MatchesKeybind(c.kbSearch, vk, ctrlDown, shiftDown, altDown)) {
            app.OpenSearchBar();
            return 0;
        }
        if (app.viewMode == AppViewMode::FolderThumbs && !app.thumb.containerView && shiftDown && (wp == VK_LEFT || wp == VK_RIGHT)) {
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

        int cols = std::max(1, app.thumb.layout.cols);
        bool hasAnchor = (app.thumb.selected >= 0 || app.thumb.lastVisited >= 0);
        int base = (app.thumb.selected >= 0) ? app.thumb.selected : std::max(0, app.thumb.lastVisited);
        if (wp == VK_LEFT) app.SelectThumbIndex(hasAnchor ? base - 1 : 0);
        else if (wp == VK_RIGHT) app.SelectThumbIndex(hasAnchor ? base + 1 : 0);
        else if (wp == VK_UP) app.SelectThumbIndex(hasAnchor ? base - cols : 0);
        else if (wp == VK_DOWN) app.SelectThumbIndex(hasAnchor ? base + cols : 0);
        else if (wp == VK_PRIOR) app.SelectThumbIndex(base - cols * 3);
        else if (wp == VK_NEXT) app.SelectThumbIndex(base + cols * 3);
        else if (wp == VK_HOME) app.SelectThumbIndex(0);
        else if (wp == VK_END) app.SelectThumbIndex((int)app.thumb.items.size() - 1);
        else if (wp == VK_RETURN) {
            if (app.thumb.selected < 0) app.thumb.selected = std::max(0, app.thumb.lastVisited);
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
    if (!ctrlDown && !shiftDown && !altDown && wp == VK_SPACE) {
        if (app.webtoonMode) app.IssueScrollStep(0.0, vh * 0.9);
        else app.StepPage(1, true);
        return 0;
    }
    if (mm::MatchesKeybind(c.kbFirstPage, vk, ctrlDown, shiftDown, altDown)) {
        app.CancelAllScrolls();
        app.webtoonPageLockedToStep = false;
        app.currentPage = 0;
        app.scrollY = 0.0;
        app.AnchorPageScroll();
        app.SchedulePrefetch();
        app.UpdateWindowTitle();
        app.dirty = true;
        return 0;
    }
    if (mm::MatchesKeybind(c.kbLastPage, vk, ctrlDown, shiftDown, altDown)) {
        app.CancelAllScrolls();
        app.webtoonPageLockedToStep = false;
        if (!app.doc.pages.empty()) {
            app.currentPage = (int)app.doc.pages.size() - 1;
        }
        if (app.webtoonMode) {
            app.GetScrollBounds(maxX, maxY);
            app.scrollY = maxY;
        } else if (!app.doc.pages.empty()) {
            app.AnchorPageScroll();
        }
        app.SchedulePrefetch();
        app.UpdateWindowTitle();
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
    if (mm::MatchesKeybind(c.kbZoomLens, vk, ctrlDown, shiftDown, altDown)) { app.ToggleZoomLens(); return 0; }
    return 0;
}

LRESULT HandleKeyUp(ViewerApp& app, WPARAM wp) {
    uint32_t vk = (uint32_t)wp;
    const auto& c = app.cfg;
    if (vk == (c.kbScrollDown & mm::kKeyVkMask) || vk == VK_DOWN) { app.holdTracker.OnKeyUp(mm::HoldDir::Down); app.scroller.NotifyKeyUp(); app.thumb.scroller.NotifyKeyUp(); }
    if (vk == (c.kbScrollUp & mm::kKeyVkMask)   || vk == VK_UP)   { app.holdTracker.OnKeyUp(mm::HoldDir::Up); app.scroller.NotifyKeyUp(); app.thumb.scroller.NotifyKeyUp(); }
    if (vk == (c.kbPrevPage & mm::kKeyVkMask)   || vk == VK_LEFT) { app.holdTracker.OnKeyUp(mm::HoldDir::Left); app.scroller.NotifyKeyUp(); app.thumb.scroller.NotifyKeyUp(); }
    if (vk == (c.kbNextPage & mm::kKeyVkMask)   || vk == VK_RIGHT){ app.holdTracker.OnKeyUp(mm::HoldDir::Right); app.scroller.NotifyKeyUp(); app.thumb.scroller.NotifyKeyUp(); }
    return 0;
}

} // namespace mm::app
