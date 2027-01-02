#pragma once

#include "archive_7z.h"
#include "cache_pool.h"
#include "config.h"
#include "decoder.h"
#include "gamepad.h"
#include "renderer_d3d11.h"
#include "rotation_store.h"
#include "scroll_physics.h"
#include "thumb_browser.h"
#include "thumb_search.h"
#include "thumb_store.h"
#include "webm_decoder.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// 1. Shared Constants & Menu IDs
enum MenuCmd : UINT {
    IDM_TOGGLE_WEBTOON = 1001,
    IDM_TOGGLE_LINEAR = 1002,
    IDM_SCALE_ORIGINAL = 1003,
    IDM_SCALE_FITWIDTH = 1004,
    IDM_SCALE_FITWIN = 1005,
    IDM_TOGGLE_FULLSCREEN = 1006,
    IDM_OPEN_FOLDER = 1007,
    IDM_SAVE_CONFIG = 1008,
    IDM_EXIT = 1009,
    IDM_ARCHIVE_THUMBS = 1010,
    IDM_FOLDER_THUMBS = 1011,
    IDM_OPEN_FOLDER_DLG = 1012,
    IDM_COPY_NAME = 1013,
    IDM_COPY_PATH = 1014,
    IDM_DELETE_RECYCLE = 1015,
    IDM_IMPORT_CONFIG = 1016,
    IDM_EXPORT_CONFIG = 1017,
    IDM_IMPORT_LEGACY = 1018,
    IDM_REGISTER_SHELL = 1019,
    IDM_UNREGISTER_SHELL = 1020,
    IDM_SETTINGS_DLG = 1021,
    IDM_IMAGE_PROPS = 1022,
    IDM_TOGGLE_TWOPAGE = 1023,
    IDM_TWOPAGE_RTL = 1024,
    IDM_TWOPAGE_LTR = 1025,
    IDM_TWOPAGE_COVER = 1026,
    IDM_TOGGLE_OSD = 1027,
    IDM_ASSOC_EXTENSIONS = 1028,
    IDM_ROTATE_CW = 1029,
    IDM_VIEWPOS_READING = 1030,
    IDM_VIEWPOS_LEFT = 1031,
    IDM_VIEWPOS_RIGHT = 1032,
    IDM_VIEWPOS_CENTER_H = 1033,
    IDM_VIEWPOS_CENTER_V = 1034,
    IDM_VIEWPOS_CENTER_MID = 1035,
    IDM_VIEWPOS_PANLOCK = 1036,
    IDM_SIDEBAR_NONE = 1037,
    IDM_SIDEBAR_AUTOHIDE = 1038,
    IDM_SIDEBAR_SHOW = 1039,
    IDM_FAVORITES_VIEW = 1040,
    IDM_TOGGLE_FAVORITE = 1041,
    IDM_ROTATE_CCW = 1042,
};

constexpr UINT WM_APP_PAGE_DECODED = WM_APP + 10;
constexpr UINT WM_APP_THUMB_DECODED = WM_APP + 11;
constexpr UINT WM_APP_SEARCH_BATCH = WM_APP + 12;
constexpr UINT WM_APP_SEARCH_READINGS = WM_APP + 13;
constexpr UINT WM_APP_SHOW_CTX_MENU = WM_APP + 14;
constexpr UINT IDC_THUMB_SEARCH_EDIT = 4001;
constexpr UINT_PTR kAnimModalTimerId = 9101;
constexpr ULONG_PTR kCopyDataOpenTag = 0x4D4D5836UL; // "MMX6"
constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\MangaMeeyaX64_SingleInstance";
constexpr double kFullscreenCursorHideSec = 5.0;

// 2. Shared Application Types
enum class AppViewMode { ImageView, FolderThumbs, ArchiveThumbs };

struct ThumbResultMsg {
    uint64_t gen = 0;
    int index = 0;
    std::shared_ptr<mm::DecodedFrame> frame;
    bool cacheHit = false;
};

struct ViewerDoc {
    uint64_t gen = 0;
    bool isArchive = false;
    std::wstring sourcePath;
    std::wstring parentDir;
    std::wstring displayTitle;
    bool hasNestedArchives = false;
    std::wstring outerContainerPath; // Non-empty when viewing outer.zip|inner.zip
    uint64_t arcFileSize = 0;
    uint64_t arcMtimeUtc = 0;
    std::wstring prevSiblingPath;
    std::wstring nextSiblingPath;
    std::vector<mm::ArchiveEntry> arcEntries;
    std::vector<std::wstring> filePaths;
    std::vector<std::pair<uint64_t, uint64_t>> fileMetas;
    std::vector<mm::PageInput> pages;
    std::vector<mm::WebtoonLayoutItem> webtoonLayout;
    int64_t totalStripH = 0;
    bool webtoonFullPrefetchQueued = false;
};

struct DecodedResultMsg {
    uint64_t gen = 0;
    uint64_t pageId = 0;
    int pageIndex = 0;
    std::shared_ptr<const mm::DecodedFrame> frame;
    std::string err;
};

struct PageSizeMsg {
    uint64_t gen = 0;
    uint64_t pageId = 0;
    int pageIndex = -1;
    int width = 0;
    int height = 0;
};

struct EarlyPreloadState {
    std::mutex mtx;
    std::condition_variable cv;
    bool ready = false;            // True once Page 0 extract+decode (or fallback determination) finished
    bool done = false;             // True once worker thread finished siblings scan too
    bool ok = false;
    bool isDirFallbackToThumbs = false;
    bool isArchive = false;
    bool hasNestedArchives = false;
    std::wstring outerContainerPath;
    std::wstring containerPath;
    std::wstring parentDir;
    std::vector<std::wstring> filePaths;
    std::vector<std::pair<uint64_t, uint64_t>> fileMetas;
    std::vector<mm::ArchiveEntry> arcEntries;
    uint64_t arcFileSize = 0;
    uint64_t arcMtimeUtc = 0;
    int initialPage = 0;
    std::shared_ptr<const mm::DecodedFrame> frame;
    std::string err;
    std::wstring prevSiblingPath;
    std::wstring nextSiblingPath;
    bool siblingsReady = false;
    // Timing telemetry (ms)
    double initMs = 0.0;
    double indexMs = 0.0;
    double extractMs = 0.0;
    double decodeMs = 0.0;
    double siblingsMs = 0.0;
    size_t siblingCount = 0;
    size_t encodedBytes = 0;
    std::string formatName;
    bool isCmyk = false;
    bool hasIcc = false;
};

// 3. Viewer Application Context
class ViewerApp {
public:
    // Subsystem state groups (keep core engines declared BEFORE these for safe reverse-order teardown!)
    struct GamepadState {
        mm::GamepadInput input;
        mm::SmoothScroller scroller;
        double stickVelX = 0.0;
        double stickVelY = 0.0;
        bool stickMoving = false;
        double rightStickVelX = 0.0;
        double rightStickVelY = 0.0;
        double cursorAccumX = 0.0;
        double cursorAccumY = 0.0;
        bool rightStickMoving = false;
        bool mouseLeftDown = false;
        double modalLastTickSec = 0.0;
        bool modalNavUsedDpad = false;
        bool thumbNavUsedDpad = false;
        double modalWheelAccum = 0.0;
        bool dpadScrollActive = false;
    };

    struct ThumbState {
        std::wstring folderPath;
        bool containerView = false; // True when FolderThumbs displays contents of an outer archive (e.g. test.zip)
        bool favoritesView = false; // True when FolderThumbs displays the cross-drive Favorites collection
        bool enteredFromFavorites = false;
        std::wstring favoriteReturnRootNorm;
        bool favReturnValid = false;
        AppViewMode favReturnMode = AppViewMode::ImageView;
        bool favReturnContainer = false;
        std::wstring favReturnFolder;
        std::wstring favReturnImagePath;
        std::vector<mm::ThumbItem> items;
        std::vector<mm::ThumbCellInput> cells;
        mm::ThumbGridLayout layout;
        uint64_t viewGen = 0;
        int selected = -1;
        int lastVisited = -1;
        double scrollY = 0.0;
        bool scrollBarHover = false;
        bool scrollBarDrag = false;
        double scrollDragGrabOffsetY = 0.0;
        std::unordered_map<std::wstring, double> savedScrollY;
        double lastOpenTimeSec = 0.0;
        mm::SmoothScroller scroller;
        std::mutex resMtx;
        std::deque<ThumbResultMsg> completed;
        std::unordered_set<std::wstring> preloadedT1;
        std::unordered_set<std::wstring> preloadedT2;
        int lastVisStart = -1;
        int lastVisEnd = -1;
        int lastFocusIdx = -1;
        int hits = 0;
        int misses = 0;
        double enterTimeSec = 0.0;
    };

    // Ctrl+F thumbnail search snapshot & recursive background crawl cache (freezes preload trims while active!)
    struct SearchState {
        bool barOpen = false;
        bool subfolders = true;
        bool clearHover = false;
        bool subHover = false;
        HWND editHwnd = nullptr;
        HFONT editFont = nullptr;
        HBRUSH editBrush = nullptr;
        WNDPROC origEditProc = nullptr;
        std::wstring query;
        std::vector<mm::ThumbItem> allItems;
        std::vector<mm::ThumbCellInput> allCells;
        mm::DirSearchTable allDirTable;
        std::vector<mm::CompactSearchEntry> allEntries;
        std::vector<int> filteredMapToAll;   // For displayed index i -> index in allItems (or <= -2 if from crawl)
        std::wstring crawlRootFolder;
        std::atomic<uint64_t> crawlGen{0};
        bool crawlStarted = false;
        bool crawlComplete = false;
        std::thread crawlThread;
        std::mutex crawlMtx;
        std::vector<mm::ThumbItem> crawlPendingBatch;
        std::vector<std::wstring> crawlPendingDeletePaths;
        std::vector<mm::ThumbItem> crawledSubItems;
        mm::DirSearchTable crawledDirTable;
        std::vector<mm::CompactSearchEntry> crawledSubEntries;
        size_t crawledTombstoneCount = 0;
        std::unordered_set<std::wstring> sessionDeletedPaths;
        std::unordered_map<int, std::shared_ptr<mm::DecodedFrame>> crawledSubFrameCache;
        std::deque<int> crawledSubFrameLru;
        struct FavIndexSnapshot {
            uint64_t gen = 0;
            std::vector<mm::ThumbItem> items;
            mm::DirSearchTable dirTable;
            std::vector<mm::CompactSearchEntry> entries;
            std::vector<mm::ImeReadingReq> imeReqs;
        };
        std::mutex favSnapMtx;
        std::unique_ptr<FavIndexSnapshot> pendingFavSnapshot;
        std::atomic<bool> favIndexReady{false};
        std::atomic<bool> imeCacheSeeded{false};
        bool refilterPending = false;
        double nextRefilterSec = 0.0;
        int lastThumbVisStart = -1;
        int lastThumbVisEnd = -1;
        mm::JpImeReadingWorker imeWorker;
        std::atomic<uint64_t> imeGen{0};
        std::mutex imeResMtx;
        std::vector<std::pair<uint64_t, std::vector<mm::ImeReadingResult>>> imeCompletedBatches;
    };

    struct AnimState {
        static constexpr int kMaxTracks = 8;
        struct Track {
            uint64_t pageKey = 0;
            int pageIndex = -1;
            int frameIdx = 0;
            double nextFrameSec = 0.0;
            std::unique_ptr<mm::WebpAnimStream> stream;
            std::unique_ptr<mm::WebmAnimStream> webmStream;
            mm::DecodedFrame streamFrame;
            int streamSerial = 0;
            bool streamFailed = false;
        };
        Track tracks[kMaxTracks];
        int modalDepth = 0;
        bool inModalRender = false;
    };

    // Hold-previous-frame swap state (prevents grey flash on cold archive/page hops)
    struct HeldFrameState {
        bool valid = false;
        mm::PageInput page;
        int dstW = 0;
        int dstH = 0;
        double scrollX = 0.0;
        double scrollY = 0.0;
        bool twoPageMode = false;
        mm::PageInput rightPage;
        int leftDstW = 0;
        int leftDstH = 0;
        int rightDstW = 0;
        int rightDstH = 0;
        int gapPx = 0;
        bool webtoonMode = false;
        std::vector<mm::PageInput> webtoonPages;
        std::vector<mm::WebtoonLayoutItem> webtoonLayout;
        int webtoonTargetW = 0;
    };

    struct WindowInputState {
        bool fullscreen = false;
        WINDOWPLACEMENT savedPlacement{};
        DWORD savedStyle = 0;
        HMENU mainMenu = nullptr;
        bool fsMenuShown = false;
        bool inMenuLoop = false;
        bool leftDragging = false;
        bool leftMoved = false;
        POINT leftDownPt{};
        POINT leftDragLast{};
        bool rightDown = false;
        POINT rightDownPt{};
        bool mouseLeaveTracked = false;
        bool cursorHidden = false;
        POINT lastMouseScreenPt{};
        bool hasLastMouseScreenPt = false;
        double lastMouseMoveSec = 0.0;
        UINT dpi = 96;
        bool pendingResize = false;
        int pendingResizeW = 0;
        int pendingResizeH = 0;
        bool inSizeMove = false;
        bool deviceLostPending = false;
        double nextDeviceRetrySec = 0.0;
        bool lensActive = false;
        bool lensInsideClient = false;
        float lensCursorX = 0.0f;
        float lensCursorY = 0.0f;
    };

    // Hybrid MangaDex/MangaMeeya scrub bar, scrollbar reveal & OSD flash banners
    struct OverlayState {
        bool scrubVisible = false;
        bool scrubHovering = false;
        bool scrubDragging = false;
        int scrubHoverPage = -1;
        double scrubHoverPct = 0.0;
        bool imgScrollBarReveal = false;
        bool imgScrollBarHover = false;
        bool imgScrollBarDrag = false;
        double imgScrollDragGrabOffsetY = 0.0;
        std::wstring osdFlashText;
        double osdFlashUntilSec = 0.0;
        double archiveOsdUntilSec = 0.0;
        bool osdWasVisible = false;
    };

    // Smoke test & startup profiling state
    struct DiagState {
        bool smokeTest = false;
        double smokeStartSec = 0.0;
        int smokeFramesPresented = 0;
        bool smokeThumbsMode = false;
        bool smokeThumbsLogged = false;
        bool smokeHopMode = false;
        int smokeHopCount = 0;
        int smokeHopLimit = 20;
        int smokeHopInstantHits = 0;
        int smokeHopHeldFrames = 0;
        int smokeHopGreyFrames = 0;
        int smokeHopStartupFrames = 0;
        double smokeHopNextSec = 0.0;
        bool profileStartup = false;
        double profStartSec = 0.0;
        bool profFirstPresentLogged = false;
        bool profFirstImageLogged = false;
    };

    // Core engines, window identity, active document & viewport state
    HWND hwnd = nullptr;
    std::wstring exeDir;
    std::wstring configPath;
    mm::AppConfig cfg;
    mm::ArchiveEngine archive;
    mm::CachePool cachePool;
    mm::RendererD3D11 renderer;
    mm::SmoothScroller scroller;
    mm::HoldScrollTracker holdTracker;
    mm::ThumbStore thumbStore;
    mm::ThumbLoaderPool thumbPool;
    mm::RotationStore rotationStore;

    AppViewMode viewMode = AppViewMode::ImageView;
    std::wstring activeCacheFolder;
    ViewerDoc doc;
    int currentPage = 0;
    bool webtoonMode = false;
    bool webtoonManualMode = false;
    bool webtoonAutoTriggered = false;
    bool webtoonPageLockedToStep = false; // Prevents FrameTick midY sync from snapping past short (<vh/2) pages after StepPage
    std::shared_ptr<EarlyPreloadState> pendingPreloadSiblings;
    uint64_t pendingPreloadDocGen = 0;
    double userZoom = 1.0;
    double scrollX = 0.0;
    double scrollY = 0.0;
    double panLockFracX = 0.5;
    double panLockFracY = 0.0;
    bool interactiveZoom = false;
    double zoomSettleDeadlineSec = 0.0;
    double lastLoopTimeSec = 0.0;
    bool dirty = true;

    std::mutex archiveInitMtx;
    std::mutex thumbStoreMtx;
    std::atomic<bool> thumbStoreOpened{false};
    std::thread lazyThumbOpenThread;
    std::atomic<bool> lazyThumbOpenStarted{false};

    std::mutex resMtx;
    std::deque<DecodedResultMsg> completed;
    std::deque<PageSizeMsg> completedSizes;

    // Grouped subsystem state (destroyed BEFORE core engines above!)
    GamepadState pad;
    ThumbState thumb;
    SearchState search;
    AnimState anim;
    HeldFrameState held;
    WindowInputState ui;
    OverlayState overlay;
    DiagState diag;

    // 3a. Lifecycle & Workers (src/main.cpp)
    mm::CachePoolConfig MakeCacheConfig() const;
    bool EnsureArchiveInitialized();
    void EnsureThumbStoreOpen();
    void ScheduleLazyThumbStoreOpen();
    void JoinLazyThumbStoreOpen();
    void StartWorkers();
    void StopWorkers();

    // 3b. Navigation, Archives, Rotation & File Actions (src/app_navigation.cpp)
    bool OpenPath(const std::wstring& rawPath, bool startAtLastPage = false, bool allowNestedFallback = true, bool enterNestedOnReverse = true);
    bool OpenFromPreload(const EarlyPreloadState& pre);
    bool OpenSiblingContainer(int delta, bool startAtLastPage, bool allowFolderThumbs = false, bool enterNestedFromOuter = false);
    void RotateCurrentPage(int delta);
    void RotateCurrentPageCW();
    void StepPage(int delta, bool allowContinuous = true);
    void JumpPages(int signedCount);
    void CopyCurrentName(bool fullPath = false);
    void DeleteCurrentTarget();

    // 3c. Thumbnail Browser & Favorites (src/app_thumbs.cpp)
    void ScheduleThumbArchivePreloads();
    void RecomputeThumbLayout();
    void ClampThumbScroll();
    void GetVisibleThumbRange(int& visStart, int& visEnd) const;
    void EnsureThumbSelectedVisible(bool smooth = false);
    void SyncThumbSelectionFlags();
    void SelectThumbIndex(int idx, bool ensureVisible = true, bool smooth = true);
    void SaveCurrentThumbScroll();
    void SwitchActiveCacheFolder(const std::wstring& folderPath);
    void EnterFolderThumbs(const std::wstring& folderPath, const std::wstring& selectChildPath);
    void EnterContainerThumbs(const std::wstring& outerArchivePath, const std::wstring& selectChildPath);
    void EnterFavoritesThumbs(const std::wstring& selectPath = L"");
    bool ExitFavoritesToParent();
    void EnterArchiveThumbs();
    void ReturnToImageView(int pageIdx);
    void OpenSelectedThumbItem();
    void HandleBackspace();
    bool HopSiblingFolderInThumbs(int delta);
    void HandleF5();
    void DrainCompletedThumbs();
    bool IsFavoritePath(const std::wstring& path) const;
    std::wstring FindHighestFavoriteRootNorm(const std::wstring& path) const;
    void ReconcileFavoritesAnchorOnHop(const std::wstring& path);
    bool IsPathInsideFavorites(const std::wstring& path) const;
    void ToggleFavoritePath(const std::wstring& path);
    void ToggleFavoriteCurrent();

    // 3d. Thumbnail Search, Crawl, Favorites SQLite Index & MS-IME (src/app_search.cpp)
    bool IsSearchActive() const;
    void RecreateSearchEditFont();
    void LayoutSearchEditControl();
    void OpenSearchBar();
    void CloseSearchBar(bool restoreFocus = true);
    void ClearSearchQuery();
    void ToggleSearchSubfolders();
    void CancelRecursiveSearchCrawl();
    void StartFavoritesIndexLoadAndReconcile();
    void StartRecursiveSearchCrawl();
    void DrainFavoritesIndexSnapshot();
    void DrainSearchCrawlBatch();
    void SeedImeCacheFromStore();
    void QueueImeReadingsForBaseItems(uint64_t gen);
    void DrainImeReadings();
    void OnSearchEditTextChanged();
    void EnsureVisibleSearchThumbsLoaded();
    void ApplySearchFilter(bool resetScroll = true);

    // 3e. Webtoon, Viewport, Prefetch, Scrub & Render Loop (src/app_webtoon.cpp)
    void ClearHeldFrame();
    void SnapshotHeldFrame();
    void ApplyScrollConfig();
    void CancelAllScrolls();
    void FlashOsd(const std::wstring& msg, double sec = 1.8);
    void QueuePage(int idx, int priority, bool speculative = false);
    void GetCurrentSpreadIndices(int& outFirst, int& outSecond, int& outLeft, int& outRight) const;
    void SchedulePrefetch();
    int GetWebtoonTargetW() const;
    void RecomputeWebtoonLayout(bool anchorScroll);
    void DrainCompletedSizes();
    void DrainCompletedDecodes();
    void GetCurrentScaledSize(int& dstW, int& dstH) const;
    void GetScrollBounds(double& maxX, double& maxY) const;
    void ClampScroll();
    void SavePanLockPosition();
    void AnchorPageScroll();
    void IssueScrollStep(double dx, double dy, bool isKeyRepeat = false);
    bool IsInScrubRevealZone(int mx, int my) const;
    bool HitTestScrubBar(int mx, int my, double& outFrac, int& outPage, bool clampToTrack = false) const;
    std::wstring FormatScrubTooltip(int pageIdx, double pct) const;
    void ApplyScrubAtCursor(int mx, int my);
    mm::ScrubBarState BuildScrubBarState() const;
    void ToggleWebtoonMode();
    void UpdateWindowTitle();
    std::wstring BuildOsdText(double nowSec) const;
    double AnimNextWaitMs(double nowSec) const;
    void ResetAnimTrack(int slot);
    void ResetAllAnimTracks();
    void StepAnimations(double nowSec);
    void BeginModalAnim();
    void EndModalAnim();
    void RenderImageViewScene(const mm::RenderSettings& rs, const std::wstring& osd, bool& devLost, bool allowHeldFrame, bool& outUsedHeldFrame);
    void RenderCurrentFrameOnly(double nowSec);
    void FrameTick();

    // 3f. Menus, Window State, Cursor Auto-Hide & Gamepad (src/app_input.cpp)
    void SetCursorHidden(bool hide);
    void SetLensActive(bool active);
    void ToggleZoomLens();
    void ResetCursorIdleTimer();
    void UpdateCursorAutoHide(double now);
    void ToggleFullscreen();
    void SaveWindowPlacementToConfig();
    HMENU BuildMainMenu();
    void SyncMenuChecks();
    void ShowCurrentImageProperties();
    void ShowContextMenu(POINT screenPt);
    void ShowThumbContextMenu(POINT screenPt);
    void HandleCommand(UINT id);
    void ExecutePadAction(int action, bool isRepeat = false);
    void PerformGamepadLeftClick();
    void ReleaseGamepadMouseLeft();
    void UpdateGamepad(double now, double frameDt);
    void UpdateGamepadModal(double now, double frameDt);
};
