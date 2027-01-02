#include "app_input.h"
#include "app_navigation.h"
#include "app_state.h"
#include "app_webtoon.h"
#include "logger.h"
#include "path_sort.h"
#include "shell_os.h"

#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

// 1. Worker & Cache Lifecycle Methods on ViewerApp
mm::CachePoolConfig ViewerApp::MakeCacheConfig() const {
    mm::CachePoolConfig cc;
    cc.decodedBudgetBytes = (size_t)cfg.cacheDecodedMB * 1024ULL * 1024ULL;
    cc.compressedBudgetBytes = (size_t)cfg.cacheCompressedMB * 1024ULL * 1024ULL;
    cc.solidSinglePassMaxBytes = (size_t)cfg.solidSinglePassMaxMB * 1024ULL * 1024ULL;
    cc.maxDecodeEdge = cfg.maxDecodeEdge;
    return cc;
}

bool ViewerApp::EnsureArchiveInitialized() {
    std::lock_guard<std::mutex> lock(archiveInitMtx);
    if (!archive.IsInitialized()) {
        std::string err;
        if (!archive.Initialize(exeDir, err)) {
            mm::LogFmt(mm::LogLevel::Error, "ArchiveEngine::Initialize failed: %s", err.c_str());
            return false;
        }
    }
    return true;
}

void ViewerApp::EnsureThumbStoreOpen() {
    if (thumbStoreOpened.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(thumbStoreMtx);
    if (thumbStoreOpened.load(std::memory_order_relaxed)) return;
    double t0 = mm::GetMonotonicTimeSec();
    std::wstring dbPath = mm::GetDefaultThumbDbPath(exeDir, cfg.portableCache != 0);
    if (!thumbStore.Open(dbPath)) {
        mm::LogFmt(mm::LogLevel::Warn, "ThumbStore::Open failed for '%s'; quarantining to *.corrupt and retrying once",
                   mm::WideToUtf8(dbPath).c_str());
        bool movedAll = true;
        for (const wchar_t* suffix : { L"", L"-wal", L"-shm" }) {
            std::wstring src = mm::ToWin32LongPath(dbPath + suffix);
            if (GetFileAttributesW(src.c_str()) != INVALID_FILE_ATTRIBUTES) {
                std::wstring dst = mm::ToWin32LongPath(dbPath + suffix + L".corrupt");
                if (!MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    mm::LogFmt(mm::LogLevel::Warn, "Failed to quarantine '%s' -> '%s' (err=%lu)",
                               mm::WideToUtf8(src).c_str(), mm::WideToUtf8(dst).c_str(), GetLastError());
                    movedAll = false;
                }
            }
        }
        if (movedAll) {
            thumbStore.Open(dbPath);
        }
    }
    thumbStoreOpened.store(true, std::memory_order_release);
    if (diag.profileStartup) {
        mm::LogFmt(mm::LogLevel::Info, "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                   "lazy_sqlite_open", (mm::GetMonotonicTimeSec() - t0) * 1000.0,
                   (mm::GetMonotonicTimeSec() - diag.profStartSec) * 1000.0);
    }
}

void ViewerApp::ScheduleLazyThumbStoreOpen() {
    if (thumbStoreOpened.load(std::memory_order_acquire)) return;
    bool expected = false;
    if (lazyThumbOpenStarted.compare_exchange_strong(expected, true)) {
        lazyThumbOpenThread = std::thread([this]() {
            EnsureThumbStoreOpen();
        });
    }
}

void ViewerApp::JoinLazyThumbStoreOpen() {
    if (lazyThumbOpenThread.joinable()) lazyThumbOpenThread.join();
}

void ViewerApp::StartWorkers() {
    cachePool.Start(&archive, &thumbStore, MakeCacheConfig(),
        [this](uint64_t imageGen, uint64_t pageId, int pageIndex,
               std::shared_ptr<const mm::DecodedFrame> frame, const std::string& err) {
            DecodedResultMsg msg;
            msg.gen = imageGen;
            msg.pageId = pageId;
            msg.pageIndex = pageIndex;
            msg.frame = std::move(frame);
            msg.err = err;
            {
                std::lock_guard<std::mutex> lock(resMtx);
                completed.push_back(std::move(msg));
            }
            if (hwnd) PostMessageW(hwnd, WM_APP_PAGE_DECODED, 0, 0);
        });
    cachePool.SetPageSizeCallback(
        [this](uint64_t imageGen, uint64_t pageId, int pageIndex, int w, int h) {
            PageSizeMsg sm{ imageGen, pageId, pageIndex, w, h };
            {
                std::lock_guard<std::mutex> lock(resMtx);
                completedSizes.push_back(sm);
            }
            if (hwnd) PostMessageW(hwnd, WM_APP_PAGE_DECODED, 0, 0);
        });
}

void ViewerApp::StopWorkers() {
    cachePool.Stop();
}

// 2. Thin Win32 Window Procedure Delegation
namespace {

ViewerApp* g_app = nullptr;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ViewerApp* app = g_app;
    if (!app) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_ENTERSIZEMOVE:
            app->ReleaseGamepadMouseLeft();
            app->ui.inSizeMove = true;
            return 0;
        case WM_EXITSIZEMOVE:
            app->ui.inSizeMove = false;
            if (app->ui.pendingResize) {
                int rw = app->ui.pendingResizeW;
                int rh = app->ui.pendingResizeH;
                app->ui.pendingResize = false;
                mm::app::HandleWindowResize(*app, rw, rh);
            }
            return 0;
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                app->ui.pendingResize = true;
                app->ui.pendingResizeW = LOWORD(lp);
                app->ui.pendingResizeH = HIWORD(lp);
                app->dirty = true;
            }
            return 0;
        case WM_DPICHANGED: {
            UINT newDpi = HIWORD(wp);
            if (newDpi == 0) newDpi = mm::GetWindowDpiSafe(hwnd);
            app->ui.dpi = newDpi;
            if (lp) {
                const auto* suggested = reinterpret_cast<const RECT*>(lp);
                SetWindowPos(hwnd, nullptr,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            app->renderer.SetDpiScale((float)newDpi / 96.0f);
            app->RecreateSearchEditFont();
            if (app->viewMode != AppViewMode::ImageView) {
                app->RecomputeThumbLayout();
                app->LayoutSearchEditControl();
            } else if (app->webtoonMode) {
                app->RecomputeWebtoonLayout(true);
            } else {
                app->ClampScroll();
            }
            app->dirty = true;
            return 0;
        }
        case WM_DISPLAYCHANGE:
            app->ui.dpi = mm::GetWindowDpiSafe(hwnd);
            app->renderer.SetDpiScale((float)app->ui.dpi / 96.0f);
            if (app->ui.fullscreen) {
                HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(hm, &mi)) {
                    SetWindowPos(hwnd, HWND_TOP,
                                 mi.rcMonitor.left, mi.rcMonitor.top,
                                 mi.rcMonitor.right - mi.rcMonitor.left,
                                 mi.rcMonitor.bottom - mi.rcMonitor.top,
                                 SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
                }
            }
            app->dirty = true;
            break;
        case WM_DROPFILES:        return mm::app::HandleDropFiles(*app, wp);
        case WM_APP_PAGE_DECODED: app->DrainCompletedDecodes(); return 0;
        case WM_APP_THUMB_DECODED:app->DrainCompletedThumbs(); return 0;
        case WM_APP_SEARCH_BATCH:
            if ((uint64_t)wp == app->search.crawlGen.load(std::memory_order_acquire)) {
                if (lp == 2) {
                    app->DrainFavoritesIndexSnapshot();
                } else {
                    app->DrainSearchCrawlBatch();
                    if (lp == 1) {
                        app->search.crawlComplete = true;
                        app->dirty = true;
                    }
                }
            }
            return 0;
        case WM_APP_SEARCH_READINGS:
            app->DrainImeReadings();
            return 0;
        case WM_CTLCOLOREDIT:
            if (app->search.editHwnd && (HWND)lp == app->search.editHwnd && app->search.editBrush) {
                HDC hdc = (HDC)wp;
                SetTextColor(hdc, RGB(242, 245, 250));
                SetBkColor(hdc, RGB(36, 41, 51));
                return (LRESULT)app->search.editBrush;
            }
            break;
        case WM_KILLFOCUS:        return mm::app::HandleKillFocus(*app);
        case WM_CAPTURECHANGED:
            app->overlay.scrubDragging = false;
            app->thumb.scrollBarDrag = false;
            app->overlay.imgScrollBarDrag = false;
            return 0;
        case WM_MOUSELEAVE:
            app->ui.mouseLeaveTracked = false;
            app->ui.lensInsideClient = false;
            if (app->ui.lensActive) app->dirty = true;
            if (!app->overlay.scrubDragging && (app->overlay.scrubVisible || app->overlay.scrubHovering)) {
                app->overlay.scrubVisible = false;
                app->overlay.scrubHovering = false;
                app->dirty = true;
            }
            if (!app->thumb.scrollBarDrag && app->thumb.scrollBarHover) {
                app->thumb.scrollBarHover = false;
                app->dirty = true;
            }
            if (!app->overlay.imgScrollBarDrag && (app->overlay.imgScrollBarHover || (app->cfg.imageSidebarMode == 1 && app->overlay.imgScrollBarReveal))) {
                app->overlay.imgScrollBarHover = false;
                if (app->cfg.imageSidebarMode == 1) app->overlay.imgScrollBarReveal = false;
                app->dirty = true;
            }
            return 0;
        case WM_ACTIVATEAPP:
            if (wp == FALSE) app->ReleaseGamepadMouseLeft();
            return 0;
        case WM_ACTIVATE:         return mm::app::HandleWindowActivate(*app, wp);
        case WM_SETCURSOR:        return mm::app::HandleSetCursor(*app, hwnd, wp, lp);
        case WM_COMMAND:
            if (LOWORD(wp) == IDC_THUMB_SEARCH_EDIT && HIWORD(wp) == EN_CHANGE) {
                app->OnSearchEditTextChanged();
                return 0;
            }
            if (lp == 0) {
                app->HandleCommand(LOWORD(wp));
                return 0;
            }
            break;
        case WM_COPYDATA:         return mm::app::HandleCopyData(*app, hwnd, lp);
        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONDOWN:      return mm::app::HandleLButtonDown(*app, hwnd, lp);
        case WM_LBUTTONUP:        return mm::app::HandleLButtonUp(*app);
        case WM_MOUSEMOVE:        return mm::app::HandleMouseMove(*app, hwnd, lp);
        case WM_RBUTTONDBLCLK:
        case WM_RBUTTONDOWN:      return mm::app::HandleRButtonDown(*app, hwnd, lp);
        case WM_RBUTTONUP:        return mm::app::HandleRButtonUp(*app, lp);
        case WM_MBUTTONDBLCLK:
        case WM_MBUTTONDOWN:      return mm::app::HandleMButtonDown(*app, hwnd, lp);
        case WM_XBUTTONUP:        return mm::app::HandleXButtonUp(*app, hwnd, wp, lp);
        case WM_MOUSEWHEEL:       return mm::app::HandleMouseWheel(*app, wp, lp);
        case WM_APP_SHOW_CTX_MENU: {
            POINT sp{};
            RECT wrc{};
            GetCursorPos(&sp);
            if (GetWindowRect(hwnd, &wrc) && wrc.right > wrc.left && wrc.bottom > wrc.top) {
                sp.x = std::clamp((int)sp.x, (int)wrc.left, (int)wrc.right - 1);
                sp.y = std::clamp((int)sp.y, (int)wrc.top, (int)wrc.bottom - 1);
            }
            if (app->viewMode == AppViewMode::ImageView) app->ShowContextMenu(sp);
            else app->ShowThumbContextMenu(sp);
            return 0;
        }
        case WM_ENTERMENULOOP:    app->ui.inMenuLoop = true; app->SetLensActive(false); app->SetCursorHidden(false); app->BeginModalAnim(); return 0;
        case WM_EXITMENULOOP:     app->ui.inMenuLoop = false; app->pad.modalLastTickSec = 0.0; app->EndModalAnim(); app->ResetCursorIdleTimer(); return 0;
        case WM_TIMER:
            if (wp == kAnimModalTimerId && app->anim.modalDepth > 0) {
                double now = mm::GetMonotonicTimeSec();
                double dt = (app->pad.modalLastTickSec > 0.0)
                    ? std::clamp(now - app->pad.modalLastTickSec, 0.001, 0.05)
                    : 0.016;
                app->pad.modalLastTickSec = now;
                app->UpdateGamepadModal(now, dt);
                if (app->viewMode == AppViewMode::ImageView) {
                    app->StepAnimations(now);
                    if (app->dirty) app->RenderCurrentFrameOnly(now);
                }
                return 0;
            }
            break;
        case WM_SYSKEYDOWN:
            if (wp == VK_RETURN) { app->ToggleFullscreen(); return 0; }
            break;
        case WM_KEYDOWN:          return mm::app::HandleKeyDown(*app, wp, lp);
        case WM_KEYUP:            return mm::app::HandleKeyUp(*app, wp);
        case WM_DEVICECHANGE:     app->pad.input.ForceRescan(); break;
        case WM_CLOSE:
            app->SaveWindowPlacementToConfig();
            if (!app->diag.smokeTest) mm::SaveConfigIni(app->configPath, app->cfg);
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            app->ReleaseGamepadMouseLeft();
            KillTimer(hwnd, kAnimModalTimerId);
            app->CancelRecursiveSearchCrawl();
            if (app->search.editHwnd) {
                DestroyWindow(app->search.editHwnd);
                app->search.editHwnd = nullptr;
            }
            if (app->search.editFont) {
                DeleteObject(app->search.editFont);
                app->search.editFont = nullptr;
            }
            if (app->search.editBrush) {
                DeleteObject(app->search.editBrush);
                app->search.editBrush = nullptr;
            }
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

// 3. Application Entrypoint & Lifecycle
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmdShow) {
    // Capture process creation -> wWinMain entry latency immediately
    FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{}, ftNow{};
    GetProcessTimes(GetCurrentProcess(), &ftCreate, &ftExit, &ftKernel, &ftUser);
    GetSystemTimeAsFileTime(&ftNow);
    auto ftTo100ns = [](const FILETIME& ft) -> uint64_t {
        return (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
    };
    double preWinMainMs = (double)(ftTo100ns(ftNow) - ftTo100ns(ftCreate)) / 10000.0;
    double profT0 = mm::GetMonotonicTimeSec();
    double profPrev = profT0;
    auto profMark = [&](const char* label) {
        double cur = mm::GetMonotonicTimeSec();
        mm::LogFmt(mm::LogLevel::Info, "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                   label, (cur - profPrev) * 1000.0, (cur - profT0) * 1000.0);
        profPrev = cur;
    };

    // Initialize STA COM once for UI thread lifetime (IFileDialog, IFileOperation, drag-drop, IMFSourceReader)
    HRESULT hrUiCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uiComOwned = (hrUiCom == S_OK || hrUiCom == S_FALSE);

    // Per-Monitor DPI v2 awareness (dynamic lookup for MinGW headers + Windows 10/11 compatibility)
    {
        using SetDpiCtxFn = BOOL(WINAPI*)(HANDLE);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        auto fn = u32 ? (SetDpiCtxFn)GetProcAddress(u32, "SetProcessDpiAwarenessContext") : nullptr;
        if (!fn || !fn((HANDLE)(intptr_t)-4)) { // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = -4
            SetProcessDPIAware();
        }
    }
    double profAfterDpi = mm::GetMonotonicTimeSec();

    ViewerApp app;
    g_app = &app;
    app.diag.profStartSec = profT0;
    app.exeDir = mm::app::GetExeDirW();
    app.configPath = mm::GetDefaultConfigPath(app.exeDir);
    mm::LoadConfigIni(app.configPath, app.cfg);
    app.rotationStore.Load(mm::GetDefaultRotationStorePath(app.exeDir, app.cfg.portableCache != 0));

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring openTarget;
    bool openInThumbs = false;
    bool quietCli = false;
    int shellAction = 0; // 1 = register, 2 = unregister
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--quiet") {
            quietCli = true;
        } else if (a == L"--register") {
            shellAction = 1;
        } else if (a == L"--unregister") {
            shellAction = 2;
        } else if (a == L"--import-ini" && i + 1 < argc) {
            std::string summary;
            bool ok = mm::ImportLegacyMangaMeeyaIni(argv[++i], app.cfg, summary);
            mm::LogFmt(ok ? mm::LogLevel::Info : mm::LogLevel::Warn, "%s", summary.c_str());
            mm::SaveConfigIni(app.configPath, app.cfg);
        } else if (a == L"--profile-startup") {
            app.diag.profileStartup = true;
        } else if (a == L"--smoke-test") {
            app.diag.smokeTest = true;
        } else if (a == L"--smoke-test-thumbs") {
            app.diag.smokeTest = true;
            app.diag.smokeThumbsMode = true;
            openInThumbs = true;
        } else if (a == L"--smoke-test-hop") {
            app.diag.smokeTest = true;
            app.diag.smokeHopMode = true;
        } else if (a == L"--thumbs") {
            openInThumbs = true;
        } else if (a == L"--webtoon") {
            app.webtoonMode = true;
            app.webtoonManualMode = true;
        } else if (openTarget.empty()) {
            openTarget = a;
        }
    }
    if (argv) LocalFree(argv);

    if (app.diag.profileStartup) {
        mm::InitLogger(app.exeDir + L"\\startup_profile.log", false);
        mm::LogFmt(mm::LogLevel::Info, "=== STARTUP PROFILE BEGIN (target='%s') ===",
                   mm::WideToUtf8(openTarget).c_str());
        mm::LogFmt(mm::LogLevel::Info, "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                   "pre_wWinMain_OS_to_entry", preWinMainMs, 0.0);
        mm::LogFmt(mm::LogLevel::Info, "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                   "dpi_aware", (profAfterDpi - profT0) * 1000.0, (profAfterDpi - profT0) * 1000.0);
        profPrev = profAfterDpi;
        profMark("config_cli_logger_init");
    } else if (app.cfg.debugLog) {
        mm::InitLogger(app.exeDir + L"\\mmx64.log", false);
    }

    if (shellAction != 0) {
        std::string err;
        bool ok = false;
        if (shellAction == 1) {
            wchar_t selfPath[MAX_PATH * 2]{};
            GetModuleFileNameW(nullptr, selfPath, (DWORD)(sizeof(selfPath) / sizeof(wchar_t)));
            ok = mm::RegisterShellContextMenu(selfPath, err);
            if (!quietCli) {
                MessageBoxW(nullptr,
                            ok ? L"Registered Explorer right-click menu for archives & folders." : mm::Utf8ToWide(err).c_str(),
                            L"MangaMeeyaX64 Shell Integration", ok ? MB_ICONINFORMATION : MB_ICONERROR);
            }
        } else {
            ok = mm::UnregisterShellContextMenu(err);
            if (!quietCli) {
                MessageBoxW(nullptr,
                            ok ? L"Unregistered MangaMeeyaX64 Explorer context menu." : mm::Utf8ToWide(err).c_str(),
                            L"MangaMeeyaX64 Shell Integration", ok ? MB_ICONINFORMATION : MB_ICONERROR);
            }
        }
        mm::ShutdownLogger();
        return ok ? 0 : 1;
    }

    // Right-clicking/opening/passing a folder always opens Thumbnail View (also sent as 'T|' over WM_COPYDATA).
    if (shellAction == 0 && !openTarget.empty() && mm::app::IsDirectoryW(openTarget)) {
        openInThumbs = true;
    }

    // Single-instance check (disabled only when allowMultiInstance=1 or during automated smoke tests)
    HANDLE singleInstMutex = nullptr;
    if (!app.diag.smokeTest && app.cfg.allowMultiInstance == 0) {
        singleInstMutex = CreateMutexW(nullptr, FALSE, kSingleInstanceMutexName);
        if (singleInstMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND existing = FindWindowW(L"MangaMeeyaX64Wnd", nullptr);
            if (existing) {
                DWORD pid = 0;
                GetWindowThreadProcessId(existing, &pid);
                if (pid) AllowSetForegroundWindow(pid);
                if (!openTarget.empty()) {
                    wchar_t prefix = openInThumbs ? L'T' : (app.webtoonMode ? L'W' : L'O');
                    std::wstring payload;
                    payload.push_back(prefix);
                    payload.push_back(L'|');
                    payload += openTarget;
                    COPYDATASTRUCT cds{};
                    cds.dwData = kCopyDataOpenTag;
                    cds.cbData = (DWORD)((payload.size() + 1) * sizeof(wchar_t));
                    cds.lpData = (void*)payload.c_str();
                    DWORD_PTR copyRes = 0;
                    SendMessageTimeoutW(existing, WM_COPYDATA, 0, (LPARAM)&cds,
                                        SMTO_ABORTIFHUNG | SMTO_NORMAL, 1500, &copyRes);
                } else {
                    if (IsIconic(existing)) ShowWindow(existing, SW_RESTORE);
                    SetForegroundWindow(existing);
                }
                CloseHandle(singleInstMutex);
                mm::ShutdownLogger();
                return 0;
            }
        }
    }

    if (app.diag.profileStartup) profMark("single_instance_check");
    app.ApplyScrollConfig();

    // Launch Page 0 preload worker in parallel when opening directly into ImageView
    auto preload = std::make_shared<EarlyPreloadState>();
    std::thread preloadThread;
    bool usePreload = (!openInThumbs && !openTarget.empty() && !app.diag.smokeHopMode);
    if (usePreload) {
        preloadThread = std::thread(mm::app::RunEarlyPreloadWorker,
                                    std::ref(app), preload, openTarget, app.cfg.maxDecodeEdge);
    }

    // Defer SQLite open when launching into ImageView / empty launch
    if (openInThumbs) {
        app.EnsureThumbStoreOpen();
        if (app.diag.profileStartup) profMark("thumb_store_open_sqlite_eager");
    }

    // Run window-independent D3D11 device setup in parallel with window_class_menu_create!
    std::string devErr;
    bool devOk = false;
    double devThreadMs = 0.0;
    std::thread devThread([&app, &devErr, &devOk, &devThreadMs]() {
        double dt0 = mm::GetMonotonicTimeSec();
        devOk = app.renderer.InitializeDeviceOnly(devErr);
        devThreadMs = (mm::GetMonotonicTimeSec() - dt0) * 1000.0;
    });

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = nullptr; // Managed explicitly in HandleSetCursor so fullscreen auto-hide works immediately
    wc.lpszClassName = L"MangaMeeyaX64Wnd";
    wc.style = CS_DBLCLKS;
    RegisterClassExW(&wc);

    int winX = (app.cfg.winX <= -30000) ? CW_USEDEFAULT : app.cfg.winX;
    int winY = (app.cfg.winY <= -30000) ? CW_USEDEFAULT : app.cfg.winY;
    int winW = std::clamp(app.cfg.winW, 320, 16384);
    int winH = std::clamp(app.cfg.winH, 240, 16384);
    // Keep window reachable if a previously attached monitor was disconnected
    if (winX != CW_USEDEFAULT && winY != CW_USEDEFAULT) {
        RECT checkRc{ winX, winY, winX + winW, winY + winH };
        if (!MonitorFromRect(&checkRc, MONITOR_DEFAULTTONULL)) {
            winX = CW_USEDEFAULT;
            winY = CW_USEDEFAULT;
        }
    }
    app.ui.mainMenu = app.BuildMainMenu();
    app.SyncMenuChecks();
    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"MangaMeeyaX64",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        winX, winY, winW, winH,
        nullptr, app.ui.mainMenu, hInst, nullptr);
    if (!hwnd) {
        if (devThread.joinable()) devThread.join();
        if (preloadThread.joinable()) preloadThread.join();
        return 1;
    }
    app.hwnd = hwnd;
    app.ui.dpi = mm::GetWindowDpiSafe(hwnd);
    DragAcceptFiles(hwnd, TRUE);
    {
        using ChangeFilterExFn = BOOL(WINAPI*)(HWND, UINT, DWORD, void*);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        auto filterFn = u32 ? reinterpret_cast<ChangeFilterExFn>(GetProcAddress(u32, "ChangeWindowMessageFilterEx")) : nullptr;
        if (filterFn) {
            constexpr DWORD kMsgFltAllow = 1; // MSGFLT_ALLOW
            filterFn(hwnd, WM_COPYDATA, kMsgFltAllow, nullptr);
            filterFn(hwnd, WM_DROPFILES, kMsgFltAllow, nullptr);
            filterFn(hwnd, 0x0049u /* WM_COPYGLOBALDATA */, kMsgFltAllow, nullptr);
        }
    }
    if (app.diag.profileStartup) profMark("window_class_menu_create");

    // Join device thread on main thread before binding HWND swap chain
    double joinT0 = mm::GetMonotonicTimeSec();
    if (devThread.joinable()) devThread.join();
    if (app.diag.profileStartup) {
        mm::LogFmt(mm::LogLevel::Info,
                   "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms (devThread=%.2fms)",
                   "d3d_device_join_wait",
                   (mm::GetMonotonicTimeSec() - joinT0) * 1000.0,
                   (mm::GetMonotonicTimeSec() - profT0) * 1000.0,
                   devThreadMs);
        profPrev = mm::GetMonotonicTimeSec();
    }
    if (!devOk) {
        if (preloadThread.joinable()) preloadThread.join();
        mm::LogFmt(mm::LogLevel::Error, "RendererD3D11::InitializeDeviceOnly failed: %s", devErr.c_str());
        MessageBoxA(hwnd, devErr.c_str(), "MangaMeeyaX64 - D3D11 Init Error", MB_ICONERROR);
        return 2;
    }

    RECT rc{};
    GetClientRect(hwnd, &rc);
    std::string err;
    if (!app.renderer.AttachWindow(hwnd, rc.right - rc.left, rc.bottom - rc.top, err)) {
        if (preloadThread.joinable()) preloadThread.join();
        mm::LogFmt(mm::LogLevel::Error, "RendererD3D11::AttachWindow failed: %s", err.c_str());
        MessageBoxA(hwnd, err.c_str(), "MangaMeeyaX64 - D3D11 Attach Error", MB_ICONERROR);
        return 2;
    }
    app.renderer.SetDpiScale((float)app.ui.dpi / 96.0f);
    if (app.diag.profileStartup) profMark("renderer_attach_window");
    if (app.diag.smokeTest) app.renderer.SetDiagCaptureEnabled(true);

    app.StartWorkers();
    app.thumbPool.Start(&app.archive, &app.thumbStore, [&app](uint64_t gen, int index, std::shared_ptr<mm::DecodedFrame> frame, bool hit) {
        {
            std::lock_guard<std::mutex> lock(app.thumb.resMtx);
            app.thumb.completed.push_back({ gen, index, std::move(frame), hit });
        }
        if (app.hwnd) PostMessageW(app.hwnd, WM_APP_THUMB_DECODED, 0, 0);
    });
    // Automatically detect Windows Japanese IME (IFELanguage) in background on launch (0 ms startup impact).
    app.search.imeWorker.Start([&app](uint64_t gen, std::vector<mm::ImeReadingResult>&& results) {
        {
            std::lock_guard<std::mutex> lock(app.search.imeResMtx);
            app.search.imeCompletedBatches.emplace_back(gen, std::move(results));
        }
        if (app.hwnd) PostMessageW(app.hwnd, WM_APP_SEARCH_READINGS, 0, 0);
    });
    if (app.diag.profileStartup) profMark("workers_start");

    int showFlag = (!app.diag.smokeTest && app.cfg.winMaximized != 0) ? SW_SHOWMAXIMIZED : nCmdShow;
    if (app.cfg.startFullscreen && !app.diag.smokeTest) {
        app.ToggleFullscreen();
        if (app.cfg.winMaximized != 0) {
            app.ui.savedPlacement.showCmd = SW_SHOWMAXIMIZED;
        }
        showFlag = SW_SHOW;
    }

    // Bounded wait (up to 50 ms) for Page 0 preload, then Present(0, 0) BEFORE ShowWindow
    bool presentedFrame1WithImage = false;
    bool handledPreload = false;
    if (usePreload) {
        double waitT0 = mm::GetMonotonicTimeSec();
        bool gotReady = false;
        {
            std::unique_lock<std::mutex> lock(preload->mtx);
            gotReady = preload->cv.wait_for(lock, std::chrono::milliseconds(50), [&]() { return preload->ready; });
        }
        if (app.diag.profileStartup) {
            mm::LogFmt(mm::LogLevel::Info,
                       "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms (ready=%d)",
                       "preload_wait_on_main",
                       (mm::GetMonotonicTimeSec() - waitT0) * 1000.0,
                       (mm::GetMonotonicTimeSec() - profT0) * 1000.0,
                       gotReady ? 1 : 0);
            profPrev = mm::GetMonotonicTimeSec();
        }
        if (gotReady) {
            std::lock_guard<std::mutex> lock(preload->mtx);
            if (app.diag.profileStartup) {
                mm::LogFmt(mm::LogLevel::Info,
                           "PROF_PRELOAD init=%.2fms index=%.2fms extract=%.2fms decode=%.2fms "
                           "fmt=%s encBytes=%zu cmyk=%d icc=%d ok=%d",
                           preload->initMs, preload->indexMs, preload->extractMs, preload->decodeMs,
                           preload->formatName.c_str(), preload->encodedBytes,
                           preload->isCmyk ? 1 : 0, preload->hasIcc ? 1 : 0, preload->ok ? 1 : 0);
            }
            if (preload->isDirFallbackToThumbs) {
                handledPreload = true;
                app.EnterFolderThumbs(preload->containerPath, L"");
            } else if (preload->ok && app.OpenFromPreload(*preload)) {
                handledPreload = true;
                if (!preload->siblingsReady) {
                    app.pendingPreloadSiblings = preload;
                    app.pendingPreloadDocGen = app.doc.gen;
                }
                app.SchedulePrefetch();
                // Present Frame 1 immediately with Present(0, 0) BEFORE ShowWindow (no blank flash!)
                app.renderer.SetNextPresentSyncInterval(0);
                app.lastLoopTimeSec = mm::GetMonotonicTimeSec();
                app.diag.smokeStartSec = app.lastLoopTimeSec;
                app.FrameTick();
                presentedFrame1WithImage = true;
            }
        }
    }

    ShowWindow(hwnd, showFlag);
    UpdateWindow(hwnd);
    if (app.diag.profileStartup) profMark("show_and_update_window");

    bool openedFavoritesOnStart = false;
    if (!openTarget.empty() && !handledPreload) {
        if (openInThumbs) {
            app.EnterFolderThumbs(openTarget, L"");
        } else if (app.OpenPath(openTarget)) {
            app.SchedulePrefetch();
        }
        if (app.diag.profileStartup) profMark("open_path_and_prefetch");
    } else if (openTarget.empty() && !app.diag.smokeTest && app.cfg.startInFavorites != 0) {
        app.EnterFavoritesThumbs();
        openedFavoritesOnStart = true;
    }

    // Lazily open SQLite thumbs.db on a background thread now that Frame 1 is up
    if (!openInThumbs && !openedFavoritesOnStart) {
        app.ScheduleLazyThumbStoreOpen();
    }

    if (!presentedFrame1WithImage) {
        app.lastLoopTimeSec = mm::GetMonotonicTimeSec();
        app.diag.smokeStartSec = app.lastLoopTimeSec;
    }

    MSG msg{};
    bool running = true;
    while (running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running) break;

        if (!app.dirty && !app.scroller.IsActive() && !app.pad.scroller.IsActive() && !app.thumb.scroller.IsActive() &&
            !app.pad.stickMoving && !app.pad.rightStickMoving && !app.holdTracker.IsAnyHeld() && !app.interactiveZoom && !app.diag.smokeTest) {
            DWORD waitMs = app.pad.input.IsConnected() ? 8u : 16u;
            double animWaitMs = app.AnimNextWaitMs(mm::GetMonotonicTimeSec());
            if (animWaitMs > 0.0 && animWaitMs < (double)waitMs) {
                waitMs = (DWORD)std::max(1.0, std::ceil(animWaitMs));
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
        }
        app.FrameTick();
    }

    if (preloadThread.joinable()) preloadThread.join();
    app.JoinLazyThumbStoreOpen();
    app.search.imeWorker.Stop();
    app.thumbPool.Stop();
    app.StopWorkers();
    app.ResetAllAnimTracks();
    app.thumbStore.Close();
    if (singleInstMutex) CloseHandle(singleInstMutex);
    mm::ShutdownLogger();
    g_app = nullptr;
    if (uiComOwned) CoUninitialize();
    return 0;
}
