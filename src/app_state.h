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
#include <condition_variable>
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
    mm::GamepadInput gamepad;
    mm::SmoothScroller padScroller;
    double padStickVelX = 0.0;
    double padStickVelY = 0.0;
    bool padStickMoving = false;
    bool padDpadScrollActive = false;

    AppViewMode viewMode = AppViewMode::ImageView;
    std::wstring activeCacheFolder;
    std::wstring thumbFolderPath;
    bool thumbContainerView = false; // True when FolderThumbs displays contents of an outer archive (e.g. test.zip)
    bool thumbFavoritesView = false; // True when FolderThumbs displays the cross-drive Favorites collection
    bool enteredFromFavorites = false;
    std::wstring favoriteReturnRootNorm;
    std::vector<mm::ThumbItem> thumbItems;
    std::vector<mm::ThumbCellInput> thumbCells;
    // Ctrl+F thumbnail search snapshot & recursive background crawl cache (freezes preload trims while active!)
    bool searchBarOpen = false;
    bool searchSubfolders = true;
    bool searchClearHover = false;
    bool searchSubHover = false;
    HWND searchEditHwnd = nullptr;
    HFONT searchEditFont = nullptr;
    HBRUSH searchEditBrush = nullptr;
    WNDPROC origSearchEditProc = nullptr;
    std::wstring searchQuery;
    std::vector<mm::ThumbItem> allThumbItems;
    std::vector<mm::ThumbCellInput> allThumbCells;
    mm::DirSearchTable allDirTable;
    std::vector<mm::CompactSearchEntry> allSearchEntries;
    std::vector<int> filteredMapToAll;   // For displayed index i -> index in allThumbItems (or <= -2 if from crawl)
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
    std::condition_variable favSnapCv;
    std::unique_ptr<FavIndexSnapshot> pendingFavSnapshot;
    std::atomic<bool> favIndexReady{false};
    std::atomic<bool> imeCacheSeeded{false};
    uint64_t searchThumbKeyBase = 0;
    bool searchRefilterPending = false;
    double searchNextRefilterSec = 0.0;
    int lastSearchThumbVisStart = -1;
    int lastSearchThumbVisEnd = -1;
    mm::JpImeReadingWorker imeWorker;
    std::atomic<uint64_t> imeGen{0};
    std::mutex imeResMtx;
    std::vector<std::pair<uint64_t, std::vector<mm::ImeReadingResult>>> imeCompletedBatches;
    mm::ThumbGridLayout thumbLayout;
    uint64_t thumbViewGen = 0;
    int thumbSelected = -1;
    int thumbLastVisited = -1;
    double thumbScrollY = 0.0;
    bool thumbScrollBarHover = false;
    bool thumbScrollBarDrag = false;
    double thumbScrollDragGrabOffsetY = 0.0;
    std::unordered_map<std::wstring, double> savedThumbScrollY;
    double lastThumbOpenTimeSec = 0.0;
    mm::SmoothScroller thumbScroller;
    std::mutex thumbResMtx;
    std::deque<ThumbResultMsg> thumbCompleted;
    std::unordered_set<std::wstring> thumbPreloadedT1;
    std::unordered_set<std::wstring> thumbPreloadedT2;
    int lastThumbVisStart = -1;
    int lastThumbVisEnd = -1;
    int lastThumbFocusIdx = -1;
    int thumbHits = 0;
    int thumbMisses = 0;
    double thumbEnterTimeSec = 0.0;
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

    ViewerDoc doc;
    int currentPage = 0;
    bool webtoonMode = false;
    bool webtoonManualMode = false;
    bool webtoonAutoTriggered = false;
    bool webtoonPageLockedToStep = false; // Prevents FrameTick midY sync from snapping past short (<vh/2) pages after StepPage
    std::shared_ptr<EarlyPreloadState> pendingPreloadSiblings;
    uint64_t pendingPreloadDocGen = 0;
    static constexpr int kMaxAnimTracks = 8;
    struct AnimTrack {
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
    AnimTrack animTracks[kMaxAnimTracks];
    int modalAnimDepth = 0;
    bool inModalRender = false;
    double userZoom = 1.0;
    double scrollX = 0.0;
    double scrollY = 0.0;
    double panLockFracX = 0.5;
    double panLockFracY = 0.0;
    bool interactiveZoom = false;
    double zoomSettleDeadlineSec = 0.0;
    double lastLoopTimeSec = 0.0;

    // Hold-previous-frame swap state (prevents grey flash on cold archive/page hops)
    bool heldFrameValid = false;
    mm::PageInput heldPage;
    int heldDstW = 0;
    int heldDstH = 0;
    double heldScrollX = 0.0;
    double heldScrollY = 0.0;
    bool heldWebtoonMode = false;
    std::vector<mm::PageInput> heldWebtoonPages;
    std::vector<mm::WebtoonLayoutItem> heldWebtoonLayout;
    int heldWebtoonTargetW = 0;

    bool fullscreen = false;
    WINDOWPLACEMENT savedPlacement{};
    DWORD savedStyle = 0;
    HMENU mainMenu = nullptr;
    bool fsMenuShown = false;
    bool inMenuLoop = false;

    // Input state
    bool leftDragging = false;
    bool leftMoved = false;
    POINT leftDownPt{};
    POINT leftDragLast{};
    bool rightDown = false;
    POINT rightDownPt{};

    // Hybrid MangaDex/MangaMeeya scrub bar state
    bool scrubVisible = false;
    bool scrubHovering = false;
    bool scrubDragging = false;
    int scrubHoverPage = -1;
    double scrubHoverPct = 0.0;
    bool imgScrollBarReveal = false;
    bool imgScrollBarHover = false;
    bool imgScrollBarDrag = false;
    double imgScrollDragGrabOffsetY = 0.0;
    bool mouseLeaveTracked = false;
    bool cursorHidden = false;
    POINT lastMouseScreenPt{};
    bool hasLastMouseScreenPt = false;
    double lastMouseMoveSec = 0.0;

    // OSD flash & 5-second archive-name banner
    std::wstring osdFlashText;
    double osdFlashUntilSec = 0.0;
    double archiveOsdUntilSec = 0.0;
    bool osdWasVisible = false;

    // Smoke test & profiling state
    bool smokeTest = false;
    double smokeStartSec = 0.0;
    int smokeFramesPresented = 0;
    bool profileStartup = false;
    double profStartSec = 0.0;
    bool profFirstPresentLogged = false;
    bool profFirstImageLogged = false;

    std::mutex archiveInitMtx;
    std::mutex thumbStoreMtx;
    std::atomic<bool> thumbStoreOpened{false};
    std::thread lazyThumbOpenThread;
    std::atomic<bool> lazyThumbOpenStarted{false};

    std::mutex resMtx;
    std::deque<DecodedResultMsg> completed;
    std::deque<PageSizeMsg> completedSizes;

    bool dirty = true;

    // 3a. Lifecycle & Workers (src/main.cpp)
    mm::CachePoolConfig MakeCacheConfig() const;
    void EnsureArchiveInitialized();
    void EnsureThumbStoreOpen();
    void ScheduleLazyThumbStoreOpen();
    void JoinLazyThumbStoreOpen();
    void StartWorkers();
    void StopWorkers();

    // 3b. Navigation, Archives, Rotation & Thumbnail Browser (src/app_navigation.cpp)
    bool OpenPath(const std::wstring& rawPath, bool startAtLastPage = false, bool allowNestedFallback = true, bool enterNestedOnReverse = true);
    bool OpenFromPreload(const EarlyPreloadState& pre);
    bool OpenSiblingContainer(int delta, bool startAtLastPage, bool allowFolderThumbs = false, bool enterNestedFromOuter = false);
    void RotateCurrentPage(int delta);
    void RotateCurrentPageCW();
    void StepPage(int delta, bool allowContinuous = true);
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
    void EnterArchiveThumbs();
    bool IsFavoritePath(const std::wstring& path) const;
    bool IsPathInsideFavorites(const std::wstring& path) const;
    void ToggleFavoritePath(const std::wstring& path);
    void ToggleFavoriteCurrent();
    void ReturnToImageView(int pageIdx);
    void OpenSelectedThumbItem();
    void HandleBackspace();
    bool HopSiblingFolderInThumbs(int delta);
    bool HopParentLevelFolderInThumbs(int delta);
    void HandleF5();
    void DrainCompletedThumbs();
    bool IsSearchActive() const;
    void OpenSearchBar();
    void CloseSearchBar(bool restoreFocus = true);
    void ClearSearchQuery();
    void ToggleSearchSubfolders();
    void ApplySearchFilter(bool resetScroll = true);
    void EnsureVisibleSearchThumbsLoaded();
    void LayoutSearchEditControl();
    void SeedImeCacheFromStore();
    void StartRecursiveSearchCrawl();
    void StartFavoritesIndexLoadAndReconcile();
    void CancelRecursiveSearchCrawl();
    void DrainFavoritesIndexSnapshot();
    void DrainSearchCrawlBatch();
    void DrainImeReadings();
    void QueueImeReadingsForBaseItems(uint64_t gen);
    void OnSearchEditTextChanged();
    void CopyCurrentName(bool fullPath = false);
    void DeleteCurrentTarget();

    // 3c. Webtoon, Viewport, Prefetch, Scrub & Render Loop (src/app_webtoon.cpp)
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
    bool HasPendingOsdTimer(double nowSec) const;
    double AnimNextWaitMs(double nowSec) const;
    void ResetAnimTrack(int slot);
    void ResetAllAnimTracks();
    void StepAnimations(double nowSec);
    void BeginModalAnim();
    void EndModalAnim();
    void RenderCurrentFrameOnly(double nowSec);
    void FrameTick();

    // 3d. Menus, Window State, Cursor Auto-Hide & Gamepad (src/app_input.cpp)
    void SetCursorHidden(bool hide);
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
    void UpdateGamepad(double now, double frameDt);
};
