#include "archive_7z.h"
#include "cache_pool.h"
#include "config.h"
#include "decoder.h"
#include "dialogs.h"
#include "gamepad.h"
#include "logger.h"
#include "path_sort.h"
#include "renderer_d3d11.h"
#include "rotation_store.h"
#include "scroll_physics.h"
#include "shell_os.h"
#include "thumb_browser.h"
#include "thumb_store.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shellapi.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// 1. Helpers
std::wstring GetExeDirW() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(wchar_t)));
    if (n == 0) return L".";
    std::wstring s(buf, n);
    size_t sl = s.find_last_of(L"\\/");
    return (sl == std::wstring::npos) ? L"." : s.substr(0, sl);
}

bool IsDirectoryW(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return (a != INVALID_FILE_ATTRIBUTES) && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

std::wstring GetParentDirW(const std::wstring& path) {
    std::wstring p = path;
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    size_t sl = p.find_last_of(L"\\/");
    if (sl == std::wstring::npos) return L".";
    if (sl == 2 && p[1] == L':') return p.substr(0, 3);
    return p.substr(0, sl);
}

std::wstring GetLeafNameW(const std::wstring& path) {
    size_t sl = path.find_last_of(L"\\/");
    return (sl == std::wstring::npos) ? path : path.substr(sl + 1);
}

std::vector<std::wstring> ListFolderImages(const std::wstring& folder) {
    std::vector<mm::ArchiveSortKey> keys;
    std::vector<std::wstring> fullPaths;
    std::wstring pat = folder;
    if (!pat.empty() && pat.back() != L'\\' && pat.back() != L'/') pat.push_back(L'\\');
    pat.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t fsz = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
        if (!mm::ShouldIncludeArchiveEntryW(name, fsz, isDir, false)) continue;

        mm::ArchiveSortKey sk;
        sk.fileName = mm::FoldJapaneseDakutenNFC(name);
        sk.rawIndex = (uint32_t)fullPaths.size();
        keys.push_back(std::move(sk));
        std::wstring fp = folder;
        if (!fp.empty() && fp.back() != L'\\' && fp.back() != L'/') fp.push_back(L'\\');
        fp += name;
        fullPaths.push_back(std::move(fp));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(keys.begin(), keys.end(), mm::LessArchiveSortKey);
    std::vector<std::wstring> sorted;
    sorted.reserve(keys.size());
    for (const auto& k : keys) sorted.push_back(std::move(fullPaths[k.rawIndex]));
    return sorted;
}

std::wstring TrimTrailingSlashesW(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

std::vector<std::wstring> ListSiblingContainers(const std::wstring& parentDir) {
    std::vector<mm::ArchiveSortKey> folderKeys;
    std::vector<std::wstring> folderPaths;
    std::vector<mm::ArchiveSortKey> arcKeys;
    std::vector<std::wstring> arcPaths;
    std::wstring base = TrimTrailingSlashesW(parentDir);
    std::wstring pat = base;
    if (!pat.empty() && pat.back() != L'\\') pat.push_back(L'\\');
    pat.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t fsz = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
        std::wstring fp = base;
        if (!fp.empty() && fp.back() != L'\\') fp.push_back(L'\\');
        fp += name;

        if (isDir) {
            if (_wcsicmp(name.c_str(), L"__MACOSX") == 0 ||
                _wcsicmp(name.c_str(), L"backups") == 0 ||
                name[0] == L'.') {
                continue;
            }
            mm::ArchiveSortKey sk;
            sk.fileName = mm::FoldJapaneseDakutenNFC(name);
            sk.rawIndex = (uint32_t)folderPaths.size();
            folderKeys.push_back(std::move(sk));
            folderPaths.push_back(std::move(fp));
        } else if (mm::IsSupportedArchiveExtW(name) && fsz > 0) {
            mm::ArchiveSortKey sk;
            sk.fileName = mm::FoldJapaneseDakutenNFC(name);
            sk.rawIndex = (uint32_t)arcPaths.size();
            arcKeys.push_back(std::move(sk));
            arcPaths.push_back(std::move(fp));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    // Match ListFolderThumbItems: folders first (naturally sorted), then archives (naturally sorted).
    std::sort(folderKeys.begin(), folderKeys.end(), mm::LessArchiveSortKey);
    std::sort(arcKeys.begin(), arcKeys.end(), mm::LessArchiveSortKey);
    std::vector<std::wstring> sorted;
    sorted.reserve(folderKeys.size() + arcKeys.size());
    for (const auto& k : folderKeys) sorted.push_back(std::move(folderPaths[k.rawIndex]));
    for (const auto& k : arcKeys) sorted.push_back(std::move(arcPaths[k.rawIndex]));
    return sorted;
}

bool IsViewableContainerPath(const std::wstring& path) {
    if (IsDirectoryW(path)) return mm::FolderHasDirectImages(path);
    return mm::IsSupportedArchiveExtW(path);
}

void FindAdjacentViewableSiblings(
    const std::vector<std::wstring>& siblings,
    const std::wstring& currentPath,
    std::wstring& outPrev,
    std::wstring& outNext)
{
    outPrev.clear();
    outNext.clear();
    std::wstring cur = TrimTrailingSlashesW(currentPath);
    int curIdx = -1;
    for (size_t i = 0; i < siblings.size(); i++) {
        if (_wcsicmp(TrimTrailingSlashesW(siblings[i]).c_str(), cur.c_str()) == 0) {
            curIdx = (int)i;
            break;
        }
    }
    if (curIdx < 0) return;
    for (int i = curIdx - 1; i >= 0; i--) {
        if (IsViewableContainerPath(siblings[i])) {
            outPrev = siblings[i];
            break;
        }
    }
    for (int i = curIdx + 1; i < (int)siblings.size(); i++) {
        if (IsViewableContainerPath(siblings[i])) {
            outNext = siblings[i];
            break;
        }
    }
}

std::vector<std::wstring> ListSiblingFolders(const std::wstring& parentDir) {
    std::vector<mm::ArchiveSortKey> keys;
    std::vector<std::wstring> fullPaths;
    std::wstring base = TrimTrailingSlashesW(parentDir);
    std::wstring pat = base;
    if (!pat.empty() && pat.back() != L'\\') pat.push_back(L'\\');
    pat.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        if (_wcsicmp(name.c_str(), L"__MACOSX") == 0 ||
            _wcsicmp(name.c_str(), L"backups") == 0 ||
            name[0] == L'.') {
            continue;
        }
        mm::ArchiveSortKey sk;
        sk.fileName = mm::FoldJapaneseDakutenNFC(name);
        sk.rawIndex = (uint32_t)fullPaths.size();
        keys.push_back(std::move(sk));

        std::wstring fp = base;
        if (!fp.empty() && fp.back() != L'\\') fp.push_back(L'\\');
        fp += name;
        fullPaths.push_back(std::move(fp));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(keys.begin(), keys.end(), mm::LessArchiveSortKey);
    std::vector<std::wstring> sorted;
    sorted.reserve(keys.size());
    for (const auto& k : keys) sorted.push_back(std::move(fullPaths[k.rawIndex]));
    return sorted;
}

// 2. Context Menu IDs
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
};

constexpr UINT WM_APP_PAGE_DECODED = WM_APP + 10;
constexpr UINT WM_APP_THUMB_DECODED = WM_APP + 11;
constexpr ULONG_PTR kCopyDataOpenTag = 0x4D4D5836UL; // "MMX6"
constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\MangaMeeyaX64_SingleInstance";

enum class AppViewMode { ImageView, FolderThumbs, ArchiveThumbs };

struct ThumbResultMsg {
    uint64_t gen = 0;
    int index = 0;
    std::shared_ptr<mm::DecodedFrame> frame;
    bool cacheHit = false;
};

// 3. Viewer Application State (Phase 2 Viewport + Lightweight Background Decode)
struct ViewerDoc {
    uint64_t gen = 0;
    bool isArchive = false;
    std::wstring sourcePath;
    std::wstring parentDir;
    std::wstring displayTitle;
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
    std::wstring containerPath;
    std::wstring parentDir;
    std::vector<std::wstring> filePaths;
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

bool ReadWholeFileBytesMain(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 256LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD totalRead = 0;
    while (totalRead < (DWORD)out.size()) {
        DWORD chunk = 0;
        if (!ReadFile(h, out.data() + totalRead, (DWORD)(out.size() - totalRead), &chunk, nullptr) || chunk == 0) {
            CloseHandle(h);
            out.clear();
            return false;
        }
        totalRead += chunk;
    }
    CloseHandle(h);
    return true;
}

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

    AppViewMode viewMode = AppViewMode::ImageView;
    std::wstring activeCacheFolder;
    std::wstring thumbFolderPath;
    std::vector<mm::ThumbItem> thumbItems;
    std::vector<mm::ThumbCellInput> thumbCells;
    mm::ThumbGridLayout thumbLayout;
    uint64_t thumbViewGen = 0;
    int thumbSelected = -1;
    int thumbLastVisited = -1;
    double thumbScrollY = 0.0;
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
    bool webtoonAutoTriggered = false;
    bool webtoonPageLockedToStep = false; // Prevents FrameTick midY sync from snapping past short (<vh/2) pages after StepPage
    double userZoom = 1.0;
    double scrollX = 0.0;
    double scrollY = 0.0;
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

    // Smoke test mode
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

    mm::CachePoolConfig MakeCacheConfig() const {
        mm::CachePoolConfig cc;
        cc.decodedBudgetBytes = (size_t)cfg.cacheDecodedMB * 1024ULL * 1024ULL;
        cc.compressedBudgetBytes = (size_t)cfg.cacheCompressedMB * 1024ULL * 1024ULL;
        cc.solidSinglePassMaxBytes = (size_t)cfg.solidSinglePassMaxMB * 1024ULL * 1024ULL;
        cc.maxDecodeEdge = cfg.maxDecodeEdge;
        return cc;
    }

    void EnsureArchiveInitialized() {
        std::lock_guard<std::mutex> lock(archiveInitMtx);
        if (!archive.IsInitialized()) {
            std::string err;
            archive.Initialize(exeDir, err);
        }
    }

    void EnsureThumbStoreOpen() {
        if (thumbStoreOpened.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(thumbStoreMtx);
        if (thumbStoreOpened.load(std::memory_order_relaxed)) return;
        double t0 = mm::GetMonotonicTimeSec();
        thumbStore.Open(mm::GetDefaultThumbDbPath(exeDir, cfg.portableCache != 0));
        thumbStoreOpened.store(true, std::memory_order_release);
        if (profileStartup) {
            mm::LogFmt(mm::LogLevel::Info, "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                       "lazy_sqlite_open", (mm::GetMonotonicTimeSec() - t0) * 1000.0,
                       (mm::GetMonotonicTimeSec() - profStartSec) * 1000.0);
        }
    }

    void ScheduleLazyThumbStoreOpen() {
        if (thumbStoreOpened.load(std::memory_order_acquire)) return;
        bool expected = false;
        if (lazyThumbOpenStarted.compare_exchange_strong(expected, true)) {
            lazyThumbOpenThread = std::thread([this]() {
                EnsureThumbStoreOpen();
            });
        }
    }

    void JoinLazyThumbStoreOpen() {
        if (lazyThumbOpenThread.joinable()) lazyThumbOpenThread.join();
    }

    void StartWorkers() {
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

    void StopWorkers() {
        cachePool.Stop();
    }

    void SnapshotHeldFrame() {
        if (viewMode != AppViewMode::ImageView || doc.pages.empty()) return;
        if (webtoonMode) {
            bool anyDecoded = false;
            for (const auto& p : doc.pages) {
                if (p.frame) { anyDecoded = true; break; }
            }
            if (!anyDecoded) return;
            heldFrameValid = true;
            heldWebtoonMode = true;
            heldWebtoonPages = doc.pages;
            heldWebtoonLayout = doc.webtoonLayout;
            heldWebtoonTargetW = GetWebtoonTargetW();
            heldScrollY = scrollY;
            heldPage = mm::PageInput{};
        } else {
            if (currentPage < 0 || currentPage >= (int)doc.pages.size()) return;
            if (!doc.pages[currentPage].frame) return;
            heldFrameValid = true;
            heldWebtoonMode = false;
            heldPage = doc.pages[currentPage];
            GetCurrentScaledSize(heldDstW, heldDstH);
            heldScrollX = scrollX;
            heldScrollY = scrollY;
            heldWebtoonPages.clear();
            heldWebtoonLayout.clear();
        }
    }

    void ApplyScrollConfig() {
        mm::ScrollPhysicsParams p;
        p.curveMode = mm::ScrollCurveMode::SmoothDamped;
        p.dampTauSec = 0.068;
        if (webtoonMode) {
            p.smoothScroll = (cfg.wtSmoothScroll != 0);
            p.initialSpeedPxPerSec = cfg.smoothScrollSpeed;
            p.accelPxPerSec2 = cfg.wtSmoothScrollAccel;
            p.maxSpeedPxPerSec = cfg.wtMaxSpeedPxPerSec;
        } else {
            p.smoothScroll = (cfg.smoothScroll != 0);
            p.initialSpeedPxPerSec = cfg.smoothScrollSpeed;
            p.accelPxPerSec2 = cfg.smoothScrollAccel;
            p.maxSpeedPxPerSec = cfg.maxSpeedPxPerSec;
        }
        scroller.SetParams(p);

        // Separate thumbnail scroll profile (silky damped glide; default thumbScrollSpeedPct=12 = half of old 25%/turbo speed)
        mm::ScrollPhysicsParams tp;
        tp.curveMode = mm::ScrollCurveMode::SmoothDamped;
        tp.dampTauSec = 0.088;
        tp.smoothScroll = (cfg.smoothScroll != 0);
        tp.initialSpeedPxPerSec = 0.0;
        double speedScale = std::clamp((double)cfg.thumbScrollSpeedPct / 24.0, 0.1, 4.0);
        tp.accelPxPerSec2 = std::max(2000.0, cfg.smoothScrollAccel * speedScale);
        tp.maxSpeedPxPerSec = (cfg.maxSpeedPxPerSec > 0.0)
            ? std::max(800.0, cfg.maxSpeedPxPerSec * speedScale)
            : (15000.0 * speedScale);
        thumbScroller.SetParams(tp);

        // Separate controller D-Pad scroll profile (independent from keyboard/mouse!)
        mm::ScrollPhysicsParams pp;
        pp.curveMode = mm::ScrollCurveMode::SmoothDamped;
        pp.dampTauSec = 0.068;
        pp.smoothScroll = true;
        pp.initialSpeedPxPerSec = 0.0;
        pp.accelPxPerSec2 = cfg.padDpadAccel;
        pp.maxSpeedPxPerSec = cfg.padDpadMaxSpeed;
        padScroller.SetParams(pp);
    }

    void FlashOsd(const std::wstring& msg, double sec = 1.8) {
        osdFlashText = msg;
        osdFlashUntilSec = mm::GetMonotonicTimeSec() + sec;
        dirty = true;
    }

    void QueuePage(int idx, int priority, bool speculative = false) {
        if (idx < 0 || idx >= (int)doc.pages.size()) return;
        if (doc.pages[idx].frame) return;
        mm::CachedPageRequest req;
        req.pageId = doc.pages[idx].pageKey;
        req.imageGen = doc.gen;
        req.pageIndex = idx;
        req.isArchive = doc.isArchive;
        req.containerPath = doc.sourcePath;
        req.containerSize = doc.arcFileSize;
        req.containerMtime = doc.arcMtimeUtc;
        if (doc.isArchive) req.rawIndex = doc.arcEntries[idx].rawIndex;
        else req.looseFilePath = doc.filePaths[idx];
        req.priority = priority;
        req.decodeToTier1 = true;
        req.speculative = speculative;
        req.category = mm::CacheJobCategory::ImagePage;
        cachePool.Enqueue(req);
    }

    void GetCurrentSpreadIndices(int& outFirst, int& outSecond, int& outLeft, int& outRight) const {
        outFirst = -1;
        outSecond = -1;
        outLeft = -1;
        outRight = -1;
        int n = (int)doc.pages.size();
        if (n <= 0 || currentPage < 0 || currentPage >= n) return;
        outFirst = currentPage;
        if (cfg.twoPageMode != 0 && !webtoonMode) {
            bool singleCover = (cfg.twoPageCoverSingle != 0 && currentPage == 0);
            if (!singleCover && (currentPage + 1) < n) {
                outSecond = currentPage + 1;
            }
        }
        if (outSecond >= 0 && cfg.twoPageRtl != 0) {
            outLeft = outSecond;
            outRight = outFirst;
        } else {
            outLeft = outFirst;
            outRight = outSecond;
        }
    }

    void SchedulePrefetch() {
        if (doc.pages.empty()) return;
        if (!webtoonMode) {
            int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
            GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
            if (p1 >= 0) QueuePage(p1, mm::kPrioCurrentPage);
            if (p2 >= 0) QueuePage(p2, mm::kPrioCurrentPage);
            if (cfg.autoRead == 0) return;
            int stepSpan = (cfg.twoPageMode != 0) ? 2 : 1;
            int maxSpan = std::max(cfg.prepageForward, cfg.prepageBackward) * stepSpan;
            for (int d = 1; d <= maxSpan; d++) {
                if (d <= cfg.prepageForward * stepSpan) QueuePage(currentPage + d, mm::kPrioCurrentPrefetch + d * 2 - 1);
                if (d <= cfg.prepageBackward * stepSpan) QueuePage(currentPage - d, mm::kPrioCurrentPrefetch + d * 2);
            }
            // Cross-archive edge pre-decoding (boosted above +/-3 when near start/end!)
            bool nearEnd = (currentPage >= (int)doc.pages.size() - 3 * stepSpan);
            bool nearStart = (currentPage <= 2 * stepSpan);
            if (!doc.nextSiblingPath.empty()) {
                cachePool.EnqueueSiblingEdges(
                    doc.gen, doc.nextSiblingPath, false, nearEnd ? 2 : 1,
                    nearEnd ? mm::kPrioBoundaryEdge : mm::kPrioSiblingEdge);
            }
            if (!doc.prevSiblingPath.empty()) {
                cachePool.EnqueueSiblingEdges(
                    doc.gen, doc.prevSiblingPath, true, 1,
                    nearStart ? mm::kPrioBoundaryEdge : mm::kPrioSiblingEdge);
                cachePool.EnqueueSiblingEdges(
                    doc.gen, doc.prevSiblingPath, false, 1,
                    mm::kPrioSiblingEdge + 1);
            }
        } else {
            // Queue visible webtoon pages + 3 ahead / 1 behind
            int vh = std::max(1, renderer.ViewportH());
            double top = scrollY - vh;
            double bot = scrollY + vh * 2.5;
            int firstVis = -1, lastVis = -1;
            for (const auto& it : doc.webtoonLayout) {
                if ((double)(it.yTop + it.scaledH) >= top && (double)it.yTop <= bot) {
                    if (firstVis < 0) firstVis = it.pageIndex;
                    lastVis = it.pageIndex;
                    QueuePage(it.pageIndex, mm::kPrioCurrentPage);
                }
            }
            if (cfg.autoRead != 0) {
                int anchorLo = (firstVis >= 0) ? firstVis : std::clamp(currentPage, 0, (int)doc.pages.size() - 1);
                int anchorHi = (lastVis >= 0) ? lastVis : anchorLo;
                if (firstVis < 0) QueuePage(anchorLo, mm::kPrioCurrentPage, false);
                for (int d = 1; d <= 3; d++) QueuePage(anchorHi + d, mm::kPrioCurrentPrefetch + d, false);
                QueuePage(anchorLo - 1, mm::kPrioCurrentPrefetch + 4, false);
                // Prefetch all remaining webtoon pages outward so scrubber % settles to exact strip height
                // (speculative=true keeps Tier-1 capped at 75% of cacheDecodedMB on gigantic archives).
                int nPages = (int)doc.pages.size();
                for (int d = 1; d < nPages; d++) {
                    int fwd = anchorHi + 3 + d;
                    int bwd = anchorLo - 1 - d;
                    if (fwd < nPages) QueuePage(fwd, mm::kPrioCurrentPrefetch + 10 + d, true);
                    if (bwd >= 0) QueuePage(bwd, mm::kPrioCurrentPrefetch + 12 + d, true);
                }
                if (!doc.nextSiblingPath.empty() && anchorHi >= nPages - 3) {
                    cachePool.EnqueueSiblingEdges(doc.gen, doc.nextSiblingPath, false, 2, mm::kPrioBoundaryEdge);
                }
            }
        }
    }

    void ScheduleThumbArchivePreloads() {
        if (viewMode != AppViewMode::FolderThumbs || cfg.thumbPreloadPages <= 0 || thumbItems.empty()) return;
        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        int focusIdx = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;

        // Strictly bound BOTH Tier-1 decoded covers (vs-2..ve+2) AND Tier-2 compressed bytes (vs-10..ve+15)
        // so scrolling a 127+ archive folder top->bottom->top stays flat with zero zombie re-insertions!
        int keepT1Lo = std::max(0, vs - 2);
        int keepT1Hi = std::min((int)thumbItems.size() - 1, ve + 2);
        int nearLo = std::max(0, vs - 10);
        int nearHi = std::min((int)thumbItems.size() - 1, ve + 15);
        std::vector<std::wstring> keepT1Paths;
        std::vector<std::wstring> keepT2Paths;
        keepT1Paths.reserve((size_t)(keepT1Hi - keepT1Lo + 2));
        keepT2Paths.reserve((size_t)(nearHi - nearLo + 2));
        std::unordered_set<std::wstring> keepT1Set;
        std::unordered_set<std::wstring> keepT2Set;
        for (int i = keepT1Lo; i <= keepT1Hi; i++) {
            if (thumbItems[i].kind == mm::ThumbItemKind::Archive) {
                keepT1Paths.push_back(thumbItems[i].path);
                keepT1Set.insert(thumbItems[i].path);
            }
        }
        for (int i = nearLo; i <= nearHi; i++) {
            if (thumbItems[i].kind == mm::ThumbItemKind::Archive) {
                keepT2Paths.push_back(thumbItems[i].path);
                keepT2Set.insert(thumbItems[i].path);
            }
        }
        if (focusIdx >= 0 && focusIdx < (int)thumbItems.size() && thumbItems[focusIdx].kind == mm::ThumbItemKind::Archive) {
            if (keepT1Set.insert(thumbItems[focusIdx].path).second) {
                keepT1Paths.push_back(thumbItems[focusIdx].path);
            }
            if (keepT2Set.insert(thumbItems[focusIdx].path).second) {
                keepT2Paths.push_back(thumbItems[focusIdx].path);
            }
        }
        cachePool.TrimThumbPreloads(keepT1Paths, keepT2Paths);
        for (auto it = thumbPreloadedT1.begin(); it != thumbPreloadedT1.end(); ) {
            if (keepT1Set.count(*it) == 0) it = thumbPreloadedT1.erase(it);
            else ++it;
        }
        for (auto it = thumbPreloadedT2.begin(); it != thumbPreloadedT2.end(); ) {
            if (keepT2Set.count(*it) == 0) it = thumbPreloadedT2.erase(it);
            else ++it;
        }

        if (focusIdx >= 0 && focusIdx < (int)thumbItems.size()) {
            const auto& fi = thumbItems[focusIdx];
            if (fi.kind == mm::ThumbItemKind::Archive) {
                // Hover: cover page 0 in Tier-1 + remaining pages in cheap Tier-2 (prevents sweep blowups!)
                cachePool.EnqueueContainerHeadPages(fi.path, true, cfg.thumbPreloadPages,
                                                    mm::kPrioThumbHovered, true, true, 1);
                thumbPreloadedT1.insert(fi.path);
            }
        }
        for (int i = vs; i <= ve && i < (int)thumbItems.size(); i++) {
            const auto& it = thumbItems[i];
            if (it.kind != mm::ThumbItemKind::Archive) continue;
            if (thumbPreloadedT1.count(it.path) != 0) continue;
            thumbPreloadedT1.insert(it.path);
            int dist = (focusIdx >= 0) ? std::abs(i - focusIdx) : (i - vs);
            // Decode cover page 0 only into Tier-1; keep pages 1..N-1 in cheap Tier-2 compressed bytes!
            cachePool.EnqueueContainerHeadPages(it.path, true, cfg.thumbPreloadPages,
                                                mm::kPrioThumbVisible + dist, true, true, 1);
        }
        for (int i = nearLo; i <= nearHi; i++) {
            if (i >= vs && i <= ve) continue;
            const auto& it = thumbItems[i];
            if (it.kind != mm::ThumbItemKind::Archive) continue;
            if (thumbPreloadedT2.count(it.path) != 0 || thumbPreloadedT1.count(it.path) != 0) continue;
            thumbPreloadedT2.insert(it.path);
            int dist = (i < vs) ? (vs - i) : (i - ve);
            cachePool.EnqueueContainerHeadPages(it.path, true, cfg.thumbPreloadPages,
                                                mm::kPrioThumbNearbyT2 + dist, false, true);
        }
        lastThumbVisStart = vs;
        lastThumbVisEnd = ve;
        lastThumbFocusIdx = focusIdx;
    }

    int GetWebtoonTargetW() const {
        int vw = std::max(64, renderer.ViewportW());
        return std::max(64, (int)std::llround((double)vw * (double)cfg.webtoonFitWidthPct / 100.0 * userZoom));
    }

    void RecomputeWebtoonLayout(bool anchorScroll) {
        if (!webtoonMode || doc.pages.empty()) return;
        std::vector<mm::WebtoonLayoutItem> oldLayout = doc.webtoonLayout;
        int64_t newTotal = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
        (void)anchorScroll;
        doc.totalStripH = newTotal;
        ClampScroll();
    }

    bool OpenPath(const std::wstring& rawPath, bool startAtLastPage = false, bool allowNestedFallback = true) {
        std::wstring path = rawPath;
        if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
            path = path.substr(1, path.size() - 2);
        }
        path = TrimTrailingSlashesW(path);
        if (path.empty()) return false;

        // Pre-validate before tearing down the currently displayed document!
        bool targetIsDir = IsDirectoryW(path);
        bool targetIsArc = (!targetIsDir && mm::IsSupportedArchiveExtW(path));
        bool targetIsImg = (!targetIsDir && !targetIsArc && mm::IsKnownImageExtensionW(path));
        if (!targetIsDir && !targetIsArc && !targetIsImg) {
            FlashOsd(L"Unsupported file type");
            return false;
        }
        double opT0 = mm::GetMonotonicTimeSec();
        double opT1 = opT0, opT2 = opT0, opT3 = opT0;

        std::vector<std::wstring> preFiles;
        std::vector<mm::ArchiveEntry> preArcEntries;
        uint64_t preArcSize = 0, preArcMtime = 0;
        std::wstring containerPath = path;
        int initialPage = 0;

        if (targetIsDir) {
            preFiles = ListFolderImages(path);
            opT1 = mm::GetMonotonicTimeSec();
            if (!preFiles.empty()) {
                if (startAtLastPage) initialPage = (int)preFiles.size() - 1;
            } else {
                // During sibling hopping, never descend into child archives (traps navigation)
                // or switch into empty FolderThumbs (black screen + folder-only loop).
                if (!allowNestedFallback) return false;
                // Direct user open: try first direct archive (sorted), else fall back to thumbnail view.
                auto siblings = ListSiblingContainers(path);
                for (const auto& cand : siblings) {
                    if (!IsDirectoryW(cand) && mm::IsSupportedArchiveExtW(cand)) {
                        return OpenPath(cand, startAtLastPage, true);
                    }
                }
                EnterFolderThumbs(path, L"");
                return true;
            }
        } else if (targetIsArc) {
            EnsureArchiveInitialized();
            opT1 = mm::GetMonotonicTimeSec();
            auto res = cachePool.GetArchiveIndex(path);
            opT2 = mm::GetMonotonicTimeSec();
            if (!res || !res->ok || res->entries.empty()) {
                FlashOsd((res && res->ok) ? L"No supported images in archive" : L"Archive open failed");
                mm::LogFmt(mm::LogLevel::Error, "OpenAndIndex failed: %s", res ? res->error.c_str() : "null");
                return false;
            }
            preArcEntries = res->entries;
            preArcSize = res->key.fileSize;
            preArcMtime = res->key.lastWriteUtc;
            if (startAtLastPage) initialPage = (int)preArcEntries.size() - 1;
        } else {
            // Single image file -> open its parent folder starting on this image!
            std::wstring parent = GetParentDirW(path);
            containerPath = TrimTrailingSlashesW(parent);
            preFiles = ListFolderImages(containerPath);
            opT1 = mm::GetMonotonicTimeSec();
            if (preFiles.empty()) return false;
            for (size_t i = 0; i < preFiles.size(); i++) {
                if (_wcsicmp(preFiles[i].c_str(), path.c_str()) == 0) {
                    initialPage = (int)i;
                    break;
                }
            }
        }

        // Hold the currently displayed frame until the incoming page finishes decoding (zero grey flash!)
        SnapshotHeldFrame();

        scroller.Cancel();
        thumbPool.CancelAll();
        // Keep any in-flight preload for containerPath alive while aborting unrelated offscreen archives
        cachePool.BumpThumbPreloadGen(containerPath);
        renderer.ClearThumbTextures();
        viewMode = AppViewMode::ImageView;
        uint64_t newGen = cachePool.BumpImageGen();

        // Populate new doc with collision-free page IDs (Lanczos-3 VRAM tiles survive A -> B -> A!)
        ViewerDoc nd;
        nd.gen = newGen;
        nd.sourcePath = containerPath;
        nd.parentDir = GetParentDirW(containerPath);
        SwitchActiveCacheFolder(nd.parentDir);
        nd.displayTitle = GetLeafNameW(containerPath);
        nd.isArchive = targetIsArc;
        nd.arcFileSize = preArcSize;
        nd.arcMtimeUtc = preArcMtime;

        // Resolve sibling neighbors once per container open (skip empty / archive-only folders)
        {
            double s0 = mm::GetMonotonicTimeSec();
            auto siblings = ListSiblingContainers(nd.parentDir);
            FindAdjacentViewableSiblings(siblings, containerPath, nd.prevSiblingPath, nd.nextSiblingPath);
            opT3 = mm::GetMonotonicTimeSec();
            if (profileStartup) {
                mm::LogFmt(mm::LogLevel::Info,
                           "PROF_OPEN_SUB initOrList=%.2fms arcIndex=%.2fms siblings=%.2fms (count=%zu) totalPre=%.2fms",
                           (opT1 - opT0) * 1000.0,
                           (opT2 > opT1 ? (opT2 - opT1) * 1000.0 : 0.0),
                           (opT3 - s0) * 1000.0,
                           siblings.size(),
                           (opT3 - opT0) * 1000.0);
            }
        }

        if (targetIsArc) {
            nd.arcEntries = std::move(preArcEntries);
            nd.pages.resize(nd.arcEntries.size());
            for (size_t i = 0; i < nd.arcEntries.size(); i++) {
                nd.pages[i].pageKey = cachePool.GetOrAssignPageId(
                    containerPath, preArcSize, preArcMtime, true, nd.arcEntries[i].rawIndex);
                nd.pages[i].pageIndex = (int)i;
            }
        } else {
            nd.filePaths = std::move(preFiles);
            nd.fileMetas.resize(nd.filePaths.size());
            nd.pages.resize(nd.filePaths.size());
            for (size_t i = 0; i < nd.filePaths.size(); i++) {
                uint64_t fsz = 0, mt = 0;
                mm::QueryFileMeta(nd.filePaths[i], fsz, mt);
                nd.fileMetas[i] = { fsz, mt };
                nd.pages[i].pageKey = cachePool.GetOrAssignPageId(nd.filePaths[i], fsz, mt, false, 0);
                nd.pages[i].pageIndex = (int)i;
            }
        }

        // Notify cache pool of active container's sorted page list (keeps current+prev full,
        // trims #3..15 to head(2)+tail(1), and evicts >15 containers + matching VRAM tiles).
        {
            std::vector<uint64_t> ordIds;
            ordIds.reserve(nd.pages.size());
            for (const auto& pg : nd.pages) ordIds.push_back(pg.pageKey);
            auto evictedIds = cachePool.OnContainerActivated(containerPath, ordIds, 15);
            if (!evictedIds.empty()) renderer.EvictPageKeys(evictedIds);
        }

        // Synchronous Tier-1 cache attach for 0 ms frame-1 display!
        bool initialCacheHit = false;
        for (size_t i = 0; i < nd.pages.size(); i++) {
            auto hit = cachePool.GetDecoded(nd.pages[i].pageKey);
            if (hit) {
                nd.pages[i].srcW = hit->width;
                nd.pages[i].srcH = hit->height;
                nd.pages[i].contentHash = hit->contentHash;
                nd.pages[i].rotation = rotationStore.Get(hit->contentHash);
                nd.pages[i].frame = std::move(hit);
                if ((int)i == initialPage) initialCacheHit = true;
            }
        }

        doc = std::move(nd);
        currentPage = std::clamp(initialPage, 0, std::max(0, (int)doc.pages.size() - 1));
        scrollX = scrollY = 0.0;
        userZoom = 1.0;
        webtoonAutoTriggered = false;

        if (initialCacheHit && doc.pages[currentPage].frame) {
            heldFrameValid = false;
            const auto& p = doc.pages[currentPage];
            if (!webtoonMode && cfg.autoWebtoonRatio > 0.1f && p.srcW > 0 &&
                ((float)p.srcH / (float)p.srcW) >= cfg.autoWebtoonRatio) {
                webtoonMode = true;
                webtoonAutoTriggered = true;
            }
        }
        if (webtoonMode) {
            doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
            if (currentPage < (int)doc.webtoonLayout.size()) {
                scrollY = (double)doc.webtoonLayout[currentPage].yTop;
            }
        } else if (initialCacheHit) {
            AnchorPageScroll();
        }
        ClampScroll();

        // Low-priority parent folder thumbnail warming so Backspace is instant!
        if (cfg.warmParentThumbs != 0) {
            cachePool.ScheduleParentFolderThumbWarm(doc.parentDir, std::max(cfg.thumbWidth, cfg.thumbHeight));
        }

        if (cfg.showOsd != 0) {
            archiveOsdUntilSec = mm::GetMonotonicTimeSec() + 5.0;
        } else {
            archiveOsdUntilSec = 0.0;
        }
        osdFlashUntilSec = 0.0;
        osdFlashText.clear();
        dirty = true;
        UpdateWindowTitle();
        mm::LogFmt(mm::LogLevel::Info, "Opened '%s' pages=%zu startPage=%d archive=%d t1Hit=%d",
                   mm::WideToUtf8(doc.displayTitle).c_str(), doc.pages.size(), currentPage + 1,
                   doc.isArchive ? 1 : 0, initialCacheHit ? 1 : 0);
        return true;
    }

    bool OpenFromPreload(const EarlyPreloadState& pre) {
        if (!pre.ok) return false;
        SnapshotHeldFrame();
        scroller.Cancel();
        thumbPool.CancelAll();
        cachePool.BumpThumbPreloadGen(pre.containerPath);
        renderer.ClearThumbTextures();
        viewMode = AppViewMode::ImageView;
        uint64_t newGen = cachePool.BumpImageGen();

        ViewerDoc nd;
        nd.gen = newGen;
        nd.sourcePath = pre.containerPath;
        nd.parentDir = pre.parentDir;
        SwitchActiveCacheFolder(nd.parentDir);
        nd.displayTitle = GetLeafNameW(pre.containerPath);
        nd.isArchive = pre.isArchive;
        nd.arcFileSize = pre.arcFileSize;
        nd.arcMtimeUtc = pre.arcMtimeUtc;
        if (pre.siblingsReady) {
            nd.prevSiblingPath = pre.prevSiblingPath;
            nd.nextSiblingPath = pre.nextSiblingPath;
        }

        if (pre.isArchive) {
            nd.arcEntries = pre.arcEntries;
            nd.pages.resize(nd.arcEntries.size());
            for (size_t i = 0; i < nd.arcEntries.size(); i++) {
                nd.pages[i].pageKey = cachePool.GetOrAssignPageId(
                    pre.containerPath, pre.arcFileSize, pre.arcMtimeUtc, true, nd.arcEntries[i].rawIndex);
                nd.pages[i].pageIndex = (int)i;
            }
        } else {
            nd.filePaths = pre.filePaths;
            nd.fileMetas.resize(nd.filePaths.size());
            nd.pages.resize(nd.filePaths.size());
            for (size_t i = 0; i < nd.filePaths.size(); i++) {
                uint64_t fsz = 0, mt = 0;
                mm::QueryFileMeta(nd.filePaths[i], fsz, mt);
                nd.fileMetas[i] = { fsz, mt };
                nd.pages[i].pageKey = cachePool.GetOrAssignPageId(nd.filePaths[i], fsz, mt, false, 0);
                nd.pages[i].pageIndex = (int)i;
            }
        }

        int initIdx = std::clamp(pre.initialPage, 0, std::max(0, (int)nd.pages.size() - 1));
        bool initialHit = false;
        if (pre.frame && initIdx < (int)nd.pages.size()) {
            nd.pages[initIdx].srcW = pre.frame->width;
            nd.pages[initIdx].srcH = pre.frame->height;
            nd.pages[initIdx].contentHash = pre.frame->contentHash;
            nd.pages[initIdx].rotation = rotationStore.Get(pre.frame->contentHash);
            nd.pages[initIdx].frame = pre.frame;
            cachePool.PutDecodedForTest(nd.pages[initIdx].pageKey, pre.frame);
            initialHit = true;
        }
        {
            std::vector<uint64_t> ordIds;
            ordIds.reserve(nd.pages.size());
            for (const auto& pg : nd.pages) ordIds.push_back(pg.pageKey);
            auto evictedIds = cachePool.OnContainerActivated(pre.containerPath, ordIds, 15);
            if (!evictedIds.empty()) renderer.EvictPageKeys(evictedIds);
        }

        doc = std::move(nd);
        currentPage = initIdx;
        scrollX = scrollY = 0.0;
        userZoom = 1.0;
        webtoonAutoTriggered = false;
        webtoonPageLockedToStep = false;
        heldFrameValid = false;

        if (initialHit && doc.pages[currentPage].frame) {
            const auto& p = doc.pages[currentPage];
            if (!webtoonMode && cfg.autoWebtoonRatio > 0.1f && p.srcW > 0 &&
                ((float)p.srcH / (float)p.srcW) >= cfg.autoWebtoonRatio) {
                webtoonMode = true;
                webtoonAutoTriggered = true;
            }
        }
        if (webtoonMode) {
            doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
            if (currentPage < (int)doc.webtoonLayout.size()) {
                scrollY = (double)doc.webtoonLayout[currentPage].yTop;
            }
        } else if (initialHit) {
            AnchorPageScroll();
        }
        ClampScroll();

        if (cfg.showOsd != 0) archiveOsdUntilSec = mm::GetMonotonicTimeSec() + 5.0;
        else archiveOsdUntilSec = 0.0;
        osdFlashUntilSec = 0.0;
        osdFlashText.clear();
        dirty = true;
        UpdateWindowTitle();
        mm::LogFmt(mm::LogLevel::Info, "Opened (preloaded) '%s' pages=%zu startPage=%d archive=%d t1Hit=%d",
                   mm::WideToUtf8(doc.displayTitle).c_str(), doc.pages.size(), currentPage + 1,
                   doc.isArchive ? 1 : 0, initialHit ? 1 : 0);
        return true;
    }

    bool OpenSiblingContainer(int delta, bool startAtLastPage, bool allowFolderThumbs = false) {
        if (doc.sourcePath.empty() || delta == 0) return false;
        std::wstring cur = TrimTrailingSlashesW(doc.sourcePath);
        std::wstring parent = GetParentDirW(cur);
        auto siblings = ListSiblingContainers(parent);
        if (siblings.empty()) return false;

        int curIdx = -1;
        for (size_t i = 0; i < siblings.size(); i++) {
            if (_wcsicmp(TrimTrailingSlashesW(siblings[i]).c_str(), cur.c_str()) == 0) {
                curIdx = (int)i;
                break;
            }
        }
        if (curIdx < 0) return false;

        int step = (delta > 0) ? 1 : -1;
        int tries = 0;
        for (int idx = curIdx + step; idx >= 0 && idx < (int)siblings.size() && tries < 12; idx += step) {
            const auto& cand = siblings[idx];
            if (IsDirectoryW(cand) && !mm::FolderHasDirectImages(cand)) {
                if (!allowFolderThumbs) continue;
                EnterFolderThumbs(cand, L"");
                if (!thumbItems.empty()) FlashOsd(GetLeafNameW(cand), 1.3);
                mm::LogFmt(mm::LogLevel::Info, "ImageView Shift-hop (%d) -> DIR '%s'", step, mm::WideToUtf8(cand).c_str());
                return true;
            }
            tries++;
            if (OpenPath(cand, startAtLastPage, false)) {
                SchedulePrefetch();
                return true;
            }
        }
        FlashOsd(step > 0 ? L"Last archive/folder" : L"First archive/folder", 1.2);
        return false;
    }

    void DrainCompletedSizes() {
        std::deque<PageSizeMsg> local;
        {
            std::lock_guard<std::mutex> lock(resMtx);
            local.swap(completedSizes);
        }
        if (local.empty() || !webtoonMode || doc.pages.empty()) return;

        bool changed = false;
        int64_t anchorScrollY = (int64_t)std::floor(scrollY);
        int64_t heightDeltaAbove = 0;
        for (const auto& sm : local) {
            if (sm.gen != doc.gen || sm.width <= 0 || sm.height <= 0) continue;
            int idx = sm.pageIndex;
            if (idx < 0 || idx >= (int)doc.pages.size() ||
                (sm.pageId != 0 && doc.pages[idx].pageKey != sm.pageId)) {
                idx = -1;
                if (sm.pageId != 0) {
                    for (size_t i = 0; i < doc.pages.size(); i++) {
                        if (doc.pages[i].pageKey == sm.pageId) { idx = (int)i; break; }
                    }
                }
            }
            if (idx < 0) continue;
            auto& p = doc.pages[idx];
            if (p.srcW > 0 && p.srcH > 0) continue;
            if (idx < (int)doc.webtoonLayout.size()) {
                int64_t oldH = doc.webtoonLayout[idx].scaledH;
                int64_t oldY = doc.webtoonLayout[idx].yTop;
                int tw = doc.webtoonLayout[idx].scaledW;
                int64_t newH = std::max<int64_t>(1, (int64_t)std::llround((double)sm.height * (double)tw / (double)sm.width));
                if (!webtoonPageLockedToStep && oldY + oldH <= anchorScrollY + 1) {
                    heightDeltaAbove += (newH - oldH);
                }
            }
            p.srcW = sm.width;
            p.srcH = sm.height;
            changed = true;
        }
        if (changed) {
            doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
            if (webtoonPageLockedToStep && currentPage >= 0 && currentPage < (int)doc.webtoonLayout.size()) {
                scrollY = (double)doc.webtoonLayout[currentPage].yTop;
            } else if (heightDeltaAbove != 0) {
                scrollY += (double)heightDeltaAbove;
            }
            ClampScroll();
            dirty = true;
        }
    }

    void DrainCompletedDecodes() {
        std::deque<DecodedResultMsg> local;
        {
            std::lock_guard<std::mutex> lock(resMtx);
            local.swap(completed);
        }
        if (local.empty()) return;

        for (auto& m : local) {
            if (m.gen != doc.gen || m.pageIndex < 0 || m.pageIndex >= (int)doc.pages.size()) continue;
            if (m.pageId != 0 && doc.pages[m.pageIndex].pageKey != m.pageId) continue;
            if (!m.frame) {
                mm::LogFmt(mm::LogLevel::Warn, "Decode failed page=%d err=%s", m.pageIndex, m.err.c_str());
                continue;
            }
            auto& p = doc.pages[m.pageIndex];
            int64_t oldScaledH = 0;
            int64_t oldYTop = 0;
            bool hadItem = (webtoonMode && m.pageIndex < (int)doc.webtoonLayout.size());
            if (hadItem) {
                oldScaledH = doc.webtoonLayout[m.pageIndex].scaledH;
                oldYTop = doc.webtoonLayout[m.pageIndex].yTop;
            }

            p.srcW = m.frame->width;
            p.srcH = m.frame->height;
            p.contentHash = m.frame->contentHash;
            p.rotation = rotationStore.Get(m.frame->contentHash);
            p.frame = m.frame;
            if (m.pageIndex == currentPage || webtoonMode) {
                heldFrameValid = false;
            }

            // Optional auto-detect Webtoon Mode on first decoded page
            if (!webtoonMode && !webtoonAutoTriggered && m.pageIndex == currentPage &&
                cfg.autoWebtoonRatio > 0.1f && p.srcW > 0 &&
                ((float)p.srcH / (float)p.srcW) >= cfg.autoWebtoonRatio) {
                webtoonMode = true;
                webtoonAutoTriggered = true;
                doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, (double)p.srcH / p.srcW, doc.webtoonLayout);
                scrollX = 0.0;
                scrollY = (currentPage < (int)doc.webtoonLayout.size()) ? (double)doc.webtoonLayout[currentPage].yTop : 0.0;
                mm::LogFmt(mm::LogLevel::Info, "Auto Webtoon triggered: %dx%d ratio=%.2f",
                           p.srcW, p.srcH, (float)p.srcH / (float)p.srcW);
            } else if (webtoonMode) {
                // Zero-jump anchor: shift scrollY if a page above current scrollY changed from estimate -> real height!
                doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
                if (webtoonPageLockedToStep && currentPage >= 0 && currentPage < (int)doc.webtoonLayout.size()) {
                    scrollY = (double)doc.webtoonLayout[currentPage].yTop;
                } else if (hadItem && m.pageIndex < (int)doc.webtoonLayout.size()) {
                    int64_t newScaledH = doc.webtoonLayout[m.pageIndex].scaledH;
                    if (oldYTop + oldScaledH <= (int64_t)std::floor(scrollY) + 1) {
                        scrollY += (double)(newScaledH - oldScaledH);
                    }
                }
            } else if (m.pageIndex == currentPage) {
                AnchorPageScroll();
            }
            dirty = true;
        }
        ClampScroll();
        SchedulePrefetch();
        UpdateWindowTitle();
    }

    void GetCurrentScaledSize(int& dstW, int& dstH) const {
        if (doc.pages.empty() || currentPage < 0 || currentPage >= (int)doc.pages.size()) {
            dstW = dstH = 0;
            return;
        }
        if (cfg.twoPageMode != 0 && !webtoonMode) {
            int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
            GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
            int lw = 0, lh = 0, rw = 0, rh = 0;
            auto effSize = [&](int idx, int& w, int& h) {
                if (idx < 0) { w = h = 0; return; }
                const auto& pg = doc.pages[idx];
                bool odd = ((pg.rotation & 1u) != 0);
                w = odd ? pg.srcH : pg.srcW;
                h = odd ? pg.srcW : pg.srcH;
            };
            int lsW = 0, lsH = 0, rsW = 0, rsH = 0;
            effSize(lIdx, lsW, lsH);
            effSize(rIdx, rsW, rsH);
            mm::ComputeTwoPageScaledSizes(lsW, lsH, rsW, rsH, renderer.ViewportW(), renderer.ViewportH(),
                                          cfg.scaleMode, cfg.twoPageGapPx, userZoom, lw, lh, rw, rh);
            int gap = (lw > 0 && rw > 0) ? cfg.twoPageGapPx : 0;
            dstW = lw + gap + rw;
            dstH = std::max(lh, rh);
            return;
        }
        const auto& p = doc.pages[currentPage];
        bool odd = ((p.rotation & 1u) != 0);
        int sw = odd ? p.srcH : p.srcW;
        int sh = odd ? p.srcW : p.srcH;
        mm::ComputeScaledPageSize(sw, sh, renderer.ViewportW(), renderer.ViewportH(),
                                  cfg.scaleMode, userZoom, dstW, dstH);
    }

    void RotateCurrentPageCW() {
        if (viewMode != AppViewMode::ImageView || doc.pages.empty() ||
            currentPage < 0 || currentPage >= (int)doc.pages.size()) {
            return;
        }
        if (webtoonMode) {
            FlashOsd(L"Rotate disabled in Webtoon mode", 1.4);
            return;
        }
        auto& pg = doc.pages[currentPage];
        pg.rotation = (uint8_t)((pg.rotation + 1u) & 3u);
        bool saved = false;
        if (!pg.contentHash.empty()) {
            saved = rotationStore.Set(pg.contentHash, pg.rotation);
        }
        heldFrameValid = false;
        scroller.Cancel();
        AnchorPageScroll();
        ClampScroll();
        static const wchar_t* kLabels[4] = {
            L"Rotation reset (0\u00B0)", L"Rotated 90\u00B0 CW",
            L"Rotated 180\u00B0", L"Rotated 270\u00B0 CW"
        };
        FlashOsd(kLabels[pg.rotation], 1.3);
        mm::LogFmt(mm::LogLevel::Info, "Rotate page=%d rot=%u saved=%d hash=%s",
                   currentPage, (unsigned)pg.rotation, saved ? 1 : 0,
                   pg.contentHash.empty() ? "<none>" : pg.contentHash.substr(0, 12).c_str());
        dirty = true;
    }

    void GetScrollBounds(double& maxX, double& maxY) const {
        int vw = std::max(1, renderer.ViewportW());
        int vh = std::max(1, renderer.ViewportH());
        if (webtoonMode) {
            maxX = 0.0;
            maxY = std::max(0.0, (double)doc.totalStripH - (double)vh);
        } else {
            int dw = 0, dh = 0;
            GetCurrentScaledSize(dw, dh);
            maxX = std::max(0.0, (double)dw - (double)vw);
            maxY = std::max(0.0, (double)dh - (double)vh);
        }
    }

    void ClampScroll() {
        double maxX = 0.0, maxY = 0.0;
        GetScrollBounds(maxX, maxY);
        scrollX = std::clamp(scrollX, 0.0, maxX);
        scrollY = std::clamp(scrollY, 0.0, maxY);
    }

    void AnchorPageScroll() {
        double maxX = 0.0, maxY = 0.0;
        GetScrollBounds(maxX, maxY);
        // Origin=1 (RTL): top-right anchor
        scrollX = (cfg.origin == 1) ? maxX : 0.0;
        scrollY = 0.0;
    }

    void StepPage(int delta, bool allowContinuous = true) {
        if (doc.pages.empty()) return;
        int n = (int)doc.pages.size();
        int target = currentPage;
        if (cfg.twoPageMode != 0 && !webtoonMode) {
            if (delta > 0) {
                if (cfg.twoPageCoverSingle != 0 && currentPage == 0) target = 1;
                else target = currentPage + 2;
            } else if (delta < 0) {
                if (cfg.twoPageCoverSingle != 0 && currentPage == 1) target = 0;
                else if (cfg.twoPageCoverSingle != 0 && currentPage == 2) target = 1;
                else target = currentPage - 2;
            }
            if (delta < 0 && currentPage > 0 && target < 0) target = 0;
        } else {
            target = currentPage + delta;
        }
        if (target >= n) {
            if (allowContinuous && cfg.continuousBrowsing != 0) {
                OpenSiblingContainer(1, false);
            } else {
                FlashOsd(L"End of archive", 1.0);
            }
            return;
        }
        if (target < 0) {
            if (allowContinuous && cfg.continuousBrowsing != 0) {
                OpenSiblingContainer(-1, true);
            } else {
                FlashOsd(L"Start of archive", 1.0);
            }
            return;
        }
        if (!doc.pages[target].frame) {
            SnapshotHeldFrame();
        }
        currentPage = target;
        if (doc.pages[currentPage].frame) {
            heldFrameValid = false;
        }
        scroller.Cancel();
        if (webtoonMode && currentPage < (int)doc.webtoonLayout.size()) {
            scrollY = (double)doc.webtoonLayout[currentPage].yTop;
            webtoonPageLockedToStep = true;
        } else {
            webtoonPageLockedToStep = false;
            AnchorPageScroll();
        }
        ClampScroll();
        SchedulePrefetch();
        ApplyScrollConfig();
        UpdateWindowTitle();
        dirty = true;
    }

    void IssueScrollStep(double dx, double dy, bool isKeyRepeat = false) {
        webtoonPageLockedToStep = false;
        double maxX = 0.0, maxY = 0.0;
        GetScrollBounds(maxX, maxY);
        double curTargetX = scrollX + scroller.RemainingX();
        double curTargetY = scrollY + scroller.RemainingY();

        double clampedTargetX = std::clamp(curTargetX + dx, 0.0, maxX);
        double clampedTargetY = std::clamp(curTargetY + dy, 0.0, maxY);
        // Never reverse scroll direction if residual target slightly exceeds bounds (e.g. post-resize).
        double applyDX = (dx > 0.0) ? std::max(0.0, clampedTargetX - curTargetX)
                       : (dx < 0.0) ? std::min(0.0, clampedTargetX - curTargetX) : 0.0;
        double applyDY = (dy > 0.0) ? std::max(0.0, clampedTargetY - curTargetY)
                       : (dy < 0.0) ? std::min(0.0, clampedTargetY - curTargetY) : 0.0;
        if (std::fabs(applyDX) < 1e-6 && std::fabs(applyDY) < 1e-6) {
            if (scroller.IsActive()) {
                bool excessX = (dx > 0.0 && curTargetX > maxX) || (dx < 0.0 && curTargetX < 0.0);
                bool excessY = (dy > 0.0 && curTargetY > maxY) || (dy < 0.0 && curTargetY < 0.0);
                if (excessX || excessY) scroller.Cancel();
            }
            return;
        }
        bool clampedByBound = (std::fabs(applyDX) < std::fabs(dx) - 1e-6) ||
                              (std::fabs(applyDY) < std::fabs(dy) - 1e-6);

        auto res = scroller.AddDelta(applyDX, applyDY, mm::GetMonotonicTimeSec(), isKeyRepeat, !clampedByBound);
        if (!scroller.Params().smoothScroll) {
            scrollX += res.dx;
            scrollY += res.dy;
            ClampScroll();
        }
        dirty = true;
    }

    bool IsInScrubRevealZone(int mx, int my) const {
        if (cfg.scrubBarEdge == 0 || viewMode != AppViewMode::ImageView || doc.pages.empty()) return false;
        int vw = std::max(1, renderer.ViewportW());
        int vh = std::max(1, renderer.ViewportH());
        constexpr int kZonePx = 64;
        if (cfg.scrubBarEdge == 1) return my >= vh - kZonePx;
        if (cfg.scrubBarEdge == 2) return mx <= kZonePx;
        if (cfg.scrubBarEdge == 3) return mx >= vw - kZonePx;
        return false;
    }

    bool HitTestScrubBar(int mx, int my, double& outFrac, int& outPage, bool clampToTrack = false) const {
        outFrac = 0.0;
        outPage = 0;
        if (cfg.scrubBarEdge == 0 || viewMode != AppViewMode::ImageView || doc.pages.empty()) return false;
        auto r = mm::ComputeScrubBarRects(renderer.ViewportW(), renderer.ViewportH(), cfg.scrubBarEdge);
        if (!clampToTrack) {
            if (mx < (int)r.barX - 4 || mx > (int)(r.barX + r.barW) + 4 ||
                my < (int)r.barY - 4 || my > (int)(r.barY + r.barH) + 4) {
                return false;
            }
        }
        float frac = r.vertical
            ? ((float)my - r.trackY) / std::max(1.0f, r.trackH)
            : ((float)mx - r.trackX) / std::max(1.0f, r.trackW);
        frac = std::clamp(frac, 0.0f, 1.0f);
        outFrac = (double)frac;
        int n = (int)doc.pages.size();
        outPage = std::clamp((int)std::floor(frac * (double)n), 0, std::max(0, n - 1));
        return true;
    }

    std::wstring FormatScrubTooltip(int pageIdx, double pct) const {
        if (webtoonMode) {
            return std::to_wstring((int)std::lround(std::clamp(pct, 0.0, 1.0) * 100.0)) + L"%";
        }
        int n = (int)doc.pages.size();
        int idx = std::clamp(pageIdx, 0, std::max(0, n - 1));
        std::wstring label = std::to_wstring(idx + 1) + L"/" + std::to_wstring(n);
        std::wstring fn;
        if (doc.isArchive && idx < (int)doc.arcEntries.size()) fn = doc.arcEntries[idx].foldedFile;
        else if (!doc.isArchive && idx < (int)doc.filePaths.size()) fn = GetLeafNameW(doc.filePaths[idx]);
        if (!fn.empty()) label += L" : " + fn;
        return label;
    }

    void ApplyScrubAtCursor(int mx, int my) {
        if (doc.pages.empty()) return;
        double frac = 0.0;
        int page = 0;
        HitTestScrubBar(mx, my, frac, page, true);
        scrubHoverPct = frac;
        scrubHoverPage = page;
        if (webtoonMode) {
            webtoonPageLockedToStep = false;
            double maxX = 0.0, maxY = 0.0;
            GetScrollBounds(maxX, maxY);
            scroller.Cancel();
            scrollY = std::clamp(frac * maxY, 0.0, maxY);
            SchedulePrefetch();
            dirty = true;
        } else if (page != currentPage) {
            if (!doc.pages[page].frame) SnapshotHeldFrame();
            currentPage = page;
            if (doc.pages[currentPage].frame) heldFrameValid = false;
            scroller.Cancel();
            AnchorPageScroll();
            ClampScroll();
            SchedulePrefetch();
            UpdateWindowTitle();
            dirty = true;
        } else {
            dirty = true;
        }
    }

    mm::ScrubBarState BuildScrubBarState() const {
        mm::ScrubBarState st;
        if (cfg.scrubBarEdge == 0 || viewMode != AppViewMode::ImageView || doc.pages.empty()) return st;
        st.visible = scrubVisible || scrubDragging;
        if (!st.visible) return st;
        st.edge = cfg.scrubBarEdge;
        st.webtoonMode = webtoonMode;
        st.currentPage = currentPage;
        st.totalPages = (int)doc.pages.size();
        if (webtoonMode) {
            double maxX = 0.0, maxY = 0.0;
            GetScrollBounds(maxX, maxY);
            st.webtoonPct = (maxY > 1.0) ? std::clamp(scrollY / maxY, 0.0, 1.0) : 0.0;
        }
        st.hovering = scrubHovering;
        st.hoverPage = scrubHoverPage;
        st.hoverPct = scrubHoverPct;
        st.dragging = scrubDragging;
        if (scrubHovering || scrubDragging) {
            st.tooltipText = FormatScrubTooltip(scrubHoverPage >= 0 ? scrubHoverPage : currentPage,
                                                scrubDragging ? (webtoonMode ? st.webtoonPct : scrubHoverPct) : scrubHoverPct);
        }
        return st;
    }

    void ToggleWebtoonMode() {
        webtoonMode = !webtoonMode;
        webtoonAutoTriggered = true;
        scroller.Cancel();
        if (webtoonMode) {
            doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
            scrollX = 0.0;
            scrollY = (currentPage < (int)doc.webtoonLayout.size()) ? (double)doc.webtoonLayout[currentPage].yTop : 0.0;
        } else {
            AnchorPageScroll();
        }
        SchedulePrefetch();
        ApplyScrollConfig();
        UpdateWindowTitle();
        dirty = true;
    }

    static constexpr double kFullscreenCursorHideSec = 5.0;

    void SetCursorHidden(bool hide) {
        if (hide == cursorHidden) return;
        cursorHidden = hide;
        if (!hwnd) return;
        POINT pt{};
        RECT rc{};
        if (GetCursorPos(&pt) && GetClientRect(hwnd, &rc)) {
            ScreenToClient(hwnd, &pt);
            if (PtInRect(&rc, pt)) {
                SetCursor(hide ? nullptr : LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
            }
        }
    }

    void ResetCursorIdleTimer() {
        POINT pt{};
        if (GetCursorPos(&pt)) {
            lastMouseScreenPt = pt;
            hasLastMouseScreenPt = true;
        }
        lastMouseMoveSec = mm::GetMonotonicTimeSec();
    }

    void ToggleFullscreen() {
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

    void SaveWindowPlacementToConfig() {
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
    }

    HMENU BuildMainMenu() {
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
        AppendMenuW(mView, MF_STRING, IDM_FOLDER_THUMBS, L"Folder Thumbnails\tBackspace");
        AppendMenuW(mView, MF_STRING, IDM_ARCHIVE_THUMBS, L"Archive Thumbnails\tF5");
        AppendMenuW(mView, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(mView, MF_STRING, IDM_SCALE_ORIGINAL, L"Original Size (100%)\t1");
        AppendMenuW(mView, MF_STRING, IDM_SCALE_FITWIDTH, L"Fit Width\t2");
        AppendMenuW(mView, MF_STRING, IDM_SCALE_FITWIN, L"Fit Window\t3");
        AppendMenuW(mView, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(mView, MF_STRING, IDM_TOGGLE_TWOPAGE, L"Two-Page Spread\tD");
        AppendMenuW(mView, MF_STRING, IDM_TWOPAGE_RTL, L"Spread Order: Right-to-Left (Manga)");
        AppendMenuW(mView, MF_STRING, IDM_TWOPAGE_LTR, L"Spread Order: Left-to-Right");
        AppendMenuW(mView, MF_STRING, IDM_TWOPAGE_COVER, L"Show Cover Page Alone");
        AppendMenuW(mView, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(mView, MF_STRING, IDM_TOGGLE_WEBTOON, L"Webtoon Strip Mode\tW");
        AppendMenuW(mView, MF_STRING, IDM_ROTATE_CW, L"Rotate 90\u00B0 CW\tR");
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

    void SyncMenuChecks() {
        if (!mainMenu) return;
        auto chk = [&](UINT id, bool on) { CheckMenuItem(mainMenu, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED)); };
        chk(IDM_SCALE_ORIGINAL, cfg.scaleMode == 0);
        chk(IDM_SCALE_FITWIDTH, cfg.scaleMode == 1);
        chk(IDM_SCALE_FITWIN, cfg.scaleMode == 2);
        chk(IDM_TOGGLE_TWOPAGE, cfg.twoPageMode != 0);
        chk(IDM_TWOPAGE_RTL, cfg.twoPageRtl != 0);
        chk(IDM_TWOPAGE_LTR, cfg.twoPageRtl == 0);
        chk(IDM_TWOPAGE_COVER, cfg.twoPageCoverSingle != 0);
        chk(IDM_TOGGLE_WEBTOON, webtoonMode);
        chk(IDM_TOGGLE_LINEAR, cfg.linearLightLanczos != 0);
        chk(IDM_TOGGLE_OSD, cfg.showOsd != 0);
        chk(IDM_TOGGLE_FULLSCREEN, fullscreen);
    }

    void CopyCurrentName(bool fullPath = false) {
        std::wstring target;
        if (viewMode == AppViewMode::FolderThumbs) {
            int idx = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;
            if (idx >= 0 && idx < (int)thumbItems.size()) {
                target = fullPath ? thumbItems[idx].path : thumbItems[idx].name;
            } else {
                target = fullPath ? thumbFolderPath : GetLeafNameW(thumbFolderPath);
            }
        } else if (!doc.sourcePath.empty()) {
            target = fullPath ? doc.sourcePath : doc.displayTitle;
        }
        if (!target.empty() && mm::CopyTextToClipboardW(hwnd, target)) {
            FlashOsd(fullPath ? L"Copied full path" : (L"Copied: " + target), 1.4);
        }
    }

    void DeleteCurrentTarget() {
        // Delete is strictly restricted to individual loose image files (never archives or folders!),
        // with NO confirmation prompt and a brief tooltip toast on completion.
        std::wstring target;
        int deletePageIdx = -1;
        int deleteThumbIdx = -1;

        if (viewMode == AppViewMode::FolderThumbs) {
            int idx = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;
            if (idx < 0 || idx >= (int)thumbItems.size()) return;
            if (thumbItems[idx].kind != mm::ThumbItemKind::LooseImage) {
                FlashOsd(L"Delete disabled for archives/folders", 1.5);
                return;
            }
            target = thumbItems[idx].path;
            deleteThumbIdx = idx;
        } else if (viewMode == AppViewMode::ArchiveThumbs) {
            if (doc.isArchive) {
                FlashOsd(L"Delete disabled for archives", 1.5);
                return;
            }
            int idx = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;
            if (idx < 0 || idx >= (int)doc.filePaths.size()) return;
            target = doc.filePaths[idx];
            deletePageIdx = idx;
        } else {
            if (doc.isArchive) {
                FlashOsd(L"Delete disabled for archives", 1.5);
                return;
            }
            if (currentPage < 0 || currentPage >= (int)doc.filePaths.size()) return;
            target = doc.filePaths[currentPage];
            deletePageIdx = currentPage;
        }
        if (target.empty()) return;

        std::wstring leaf = GetLeafNameW(target);
        cachePool.InvalidateContainer(target);
        heldFrameValid = false;

        std::string err;
        if (!mm::MovePathsToRecycleBin(hwnd, { target }, err)) {
            FlashOsd(L"Recycle failed", 1.8);
            mm::LogFmt(mm::LogLevel::Error, "RecycleBin delete failed: %s", err.c_str());
            return;
        }
        mm::LogFmt(mm::LogLevel::Info, "Recycled loose image: '%s'", mm::WideToUtf8(target).c_str());

        if (deletePageIdx >= 0 && deletePageIdx < (int)doc.pages.size()) {
            doc.filePaths.erase(doc.filePaths.begin() + deletePageIdx);
            if (deletePageIdx < (int)doc.fileMetas.size()) doc.fileMetas.erase(doc.fileMetas.begin() + deletePageIdx);
            doc.pages.erase(doc.pages.begin() + deletePageIdx);
            for (size_t i = 0; i < doc.pages.size(); i++) doc.pages[i].pageIndex = (int)i;

            if (doc.pages.empty()) {
                EnterFolderThumbs(doc.parentDir, L"");
            } else {
                currentPage = std::clamp(deletePageIdx, 0, (int)doc.pages.size() - 1);
                if (webtoonMode) RecomputeWebtoonLayout(false);
                else AnchorPageScroll();
                if (viewMode == AppViewMode::ArchiveThumbs) {
                    EnterArchiveThumbs();
                } else {
                    SchedulePrefetch();
                    UpdateWindowTitle();
                }
            }
        } else if (deleteThumbIdx >= 0 && viewMode == AppViewMode::FolderThumbs) {
            EnterFolderThumbs(thumbFolderPath, L"");
        }
        FlashOsd(L"Recycled: " + leaf, 2.2);
        dirty = true;
    }

    void ShowCurrentImageProperties() {
        if (doc.pages.empty() || currentPage < 0 || currentPage >= (int)doc.pages.size()) return;
        const auto& pg = doc.pages[currentPage];
        mm::ImagePropsInfo info;
        if (doc.isArchive) {
            info.fileName = doc.arcEntries[currentPage].foldedFile;
            info.fullPath = doc.sourcePath + L" :: " + doc.arcEntries[currentPage].rawFullPath;
            info.fileSizeBytes = doc.arcEntries[currentPage].uncompressedSize;
            info.lastWriteUtc = doc.arcMtimeUtc;
        } else {
            info.fileName = GetLeafNameW(doc.filePaths[currentPage]);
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
            info.cacheDecodedBytes = pg.frame->bgra.size();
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

    void UpdateWindowTitle() {
        if (!hwnd) return;
        wchar_t buf[512]{};
        if (viewMode == AppViewMode::FolderThumbs) {
            int disp = (thumbSelected >= 0) ? (thumbSelected + 1) : (thumbLastVisited >= 0 ? (thumbLastVisited + 1) : 0);
            std::swprintf(buf, 512, L"[Thumbs %d/%zu] %s  -  MangaMeeyaX64",
                          thumbItems.empty() ? 0 : disp, thumbItems.size(),
                          GetLeafNameW(thumbFolderPath).c_str());
        } else if (viewMode == AppViewMode::ArchiveThumbs) {
            int disp = (thumbSelected >= 0) ? (thumbSelected + 1) : (thumbLastVisited >= 0 ? (thumbLastVisited + 1) : 0);
            std::swprintf(buf, 512, L"[Pages %d/%zu] %s  -  MangaMeeyaX64",
                          thumbItems.empty() ? 0 : disp, thumbItems.size(),
                          doc.displayTitle.c_str());
        } else if (doc.pages.empty()) {
            std::swprintf(buf, 512, L"MangaMeeyaX64");
        } else {
            std::swprintf(buf, 512, L"[%d/%zu] %s  -  MangaMeeyaX64%s",
                          currentPage + 1, doc.pages.size(), doc.displayTitle.c_str(),
                          webtoonMode ? L" [WEBTOON]" : L"");
        }
        SetWindowTextW(hwnd, buf);
    }

    std::wstring BuildOsdText(double nowSec) const {
        if (nowSec < osdFlashUntilSec && !osdFlashText.empty()) {
            return osdFlashText;
        }
        // Keep thumbnail rows clean & unobstructed (counts live in the window title bar)
        if (viewMode == AppViewMode::FolderThumbs || viewMode == AppViewMode::ArchiveThumbs) {
            return L"";
        }
        if (doc.pages.empty()) return L"Drop an archive or folder to open";
        if (cfg.showOsd == 0 || nowSec >= archiveOsdUntilSec) return L"";
        wchar_t buf[512]{};
        if (cfg.twoPageMode != 0 && !webtoonMode) {
            int p1 = -1, p2 = -1, l = -1, r = -1;
            GetCurrentSpreadIndices(p1, p2, l, r);
            if (p2 >= 0) {
                std::swprintf(buf, 512, L"[%d-%d/%zu]  %s",
                              p1 + 1, p2 + 1, doc.pages.size(), doc.displayTitle.c_str());
                return buf;
            }
        }
        std::swprintf(buf, 512, L"[%d/%zu]  %s",
                      currentPage + 1, doc.pages.size(), doc.displayTitle.c_str());
        return buf;
    }

    bool HasPendingOsdTimer(double nowSec) const {
        return (nowSec < osdFlashUntilSec) ||
               (viewMode == AppViewMode::ImageView && cfg.showOsd != 0 && nowSec < archiveOsdUntilSec);
    }

    // 3b. Thumbnail Browser State Machine & Priority Loading
    void RecomputeThumbLayout() {
        thumbLayout = mm::ComputeThumbGridLayout(
            renderer.ViewportW(), cfg.thumbColumn,
            cfg.thumbWidth, cfg.thumbHeight, 34, 10, (int)thumbItems.size());
        ClampThumbScroll();
    }

    void ClampThumbScroll() {
        double maxY = std::max(0.0, (double)thumbLayout.totalH - (double)renderer.ViewportH());
        thumbScrollY = std::clamp(thumbScrollY, 0.0, maxY);
    }

    void GetVisibleThumbRange(int& visStart, int& visEnd) const {
        visStart = 0;
        visEnd = 0;
        if (thumbLayout.cells.empty()) return;
        float top = (float)thumbScrollY;
        float bot = top + (float)renderer.ViewportH();
        bool found = false;
        for (const auto& c : thumbLayout.cells) {
            if (c.cellY + c.cellH >= top && c.cellY <= bot) {
                if (!found) { visStart = c.index; found = true; }
                visEnd = c.index;
            }
        }
        if (!found) {
            visStart = std::clamp(thumbSelected, 0, (int)thumbLayout.cells.size() - 1);
            visEnd = std::min((int)thumbLayout.cells.size() - 1, visStart + std::max(1, thumbLayout.cols * 2));
        }
    }

    void EnsureThumbSelectedVisible(bool smooth = false) {
        int anchor = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;
        if (anchor < 0 || anchor >= (int)thumbLayout.cells.size()) return;
        const auto& c = thumbLayout.cells[anchor];
        double vh = (double)std::max(1, renderer.ViewportH());
        double maxY = std::max(0.0, (double)thumbLayout.totalH - vh);

        double baseY = (smooth && cfg.smoothScroll != 0) ? (thumbScrollY + thumbScroller.RemainingY()) : thumbScrollY;
        double targetY = baseY;
        if (c.cellY - 4.0 < baseY) {
            targetY = (double)c.cellY - 4.0;
        } else if (c.cellY + c.cellH + 10.0 > baseY + vh) {
            targetY = (double)c.cellY + (double)c.cellH + 10.0 - vh;
        }
        targetY = std::clamp(targetY, 0.0, maxY);

        if (std::fabs(targetY - baseY) < 0.5) return;
        if (smooth && cfg.smoothScroll != 0) {
            thumbScroller.AddDelta(0.0, targetY - baseY, mm::GetMonotonicTimeSec());
        } else {
            thumbScroller.Cancel();
            thumbScrollY = targetY;
            ClampThumbScroll();
        }
    }

    void SyncThumbSelectionFlags() {
        for (size_t i = 0; i < thumbCells.size(); i++) {
            thumbCells[i].selected = ((int)i == thumbSelected);
            thumbCells[i].lastVisited = ((int)i == thumbLastVisited);
        }
    }

    void SelectThumbIndex(int idx, bool ensureVisible = true, bool smooth = true) {
        if (thumbItems.empty()) return;
        thumbSelected = std::clamp(idx, 0, (int)thumbItems.size() - 1);
        SyncThumbSelectionFlags();
        if (ensureVisible) EnsureThumbSelectedVisible(smooth);
        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        thumbPool.Reprioritize(thumbViewGen, vs, ve);
        ScheduleThumbArchivePreloads();
        UpdateWindowTitle();
        dirty = true;
    }

    static std::wstring NormalizeFolderKey(const std::wstring& p) {
        std::wstring s = TrimTrailingSlashesW(p);
        for (wchar_t& c : s) {
            if (c == L'/') c = L'\\';
            if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
        }
        return s;
    }

    void SaveCurrentThumbScroll() {
        if (viewMode == AppViewMode::FolderThumbs && !thumbFolderPath.empty()) {
            savedThumbScrollY[NormalizeFolderKey(thumbFolderPath)] = thumbScrollY;
        }
    }

    static bool IsSameOrAncestorKey(const std::wstring& candNorm, const std::wstring& activeNorm) {
        if (candNorm.empty() || activeNorm.empty()) return false;
        if (candNorm == activeNorm) return true;
        return candNorm.size() > 3 &&
               activeNorm.size() > candNorm.size() &&
               activeNorm.compare(0, candNorm.size(), candNorm) == 0 &&
               activeNorm[candNorm.size()] == L'\\';
    }

    void SwitchActiveCacheFolder(const std::wstring& folderPath) {
        if (folderPath.empty()) return;
        std::wstring nextNorm = NormalizeFolderKey(folderPath);
        if (!activeCacheFolder.empty() && activeCacheFolder != nextNorm) {
            bool enteringSubfolder = IsSameOrAncestorKey(activeCacheFolder, nextNorm);
            cachePool.EvictOutsideFolder(folderPath);
            archive.EvictOutsideFolder(folderPath);
            // Keep parent VRAM tiles when drilling into a subfolder (Folder A -> Folder A\Folder 1).
            if (!enteringSubfolder) {
                renderer.InvalidateAllVramTiles();
            }
            if (!thumbFolderPath.empty() && !IsSameOrAncestorKey(NormalizeFolderKey(thumbFolderPath), nextNorm)) {
                thumbCells.clear();
                thumbItems.clear();
                thumbPreloadedT1.clear();
                thumbPreloadedT2.clear();
                lastThumbVisStart = lastThumbVisEnd = lastThumbFocusIdx = -1;
            }
            mm::LogFmt(mm::LogLevel::Info, "Switched active cache folder -> '%s' (sub=%d)",
                       mm::WideToUtf8(nextNorm).c_str(), enteringSubfolder ? 1 : 0);
        }
        activeCacheFolder = std::move(nextNorm);
    }

    void EnterFolderThumbs(const std::wstring& folderPath, const std::wstring& selectChildPath) {
        if (folderPath.empty()) return;
        EnsureThumbStoreOpen();
        EnsureArchiveInitialized();
        SaveCurrentThumbScroll();
        heldFrameValid = false;
        scroller.Cancel();
        thumbScroller.Cancel();
        renderer.ClearThumbTextures();
        thumbPool.CancelAll();
        cachePool.BumpImageGen();
        cachePool.BumpThumbPreloadGen();
        cachePool.CancelParentWarm();
        SwitchActiveCacheFolder(folderPath);
        thumbPreloadedT1.clear();
        thumbPreloadedT2.clear();
        lastThumbVisStart = lastThumbVisEnd = lastThumbFocusIdx = -1;
        {
            std::lock_guard<std::mutex> lock(thumbResMtx);
            thumbCompleted.clear();
        }

        thumbFolderPath = TrimTrailingSlashesW(folderPath);
        viewMode = AppViewMode::FolderThumbs;
        thumbItems = mm::ListFolderThumbItems(thumbFolderPath, std::max(cfg.thumbWidth, cfg.thumbHeight));
        thumbCells.clear();
        thumbCells.reserve(thumbItems.size());
        thumbSelected = -1;
        thumbLastVisited = -1;
        std::wstring selTarget = TrimTrailingSlashesW(selectChildPath);
        for (size_t i = 0; i < thumbItems.size(); i++) {
            mm::ThumbCellInput ci;
            ci.thumbKey = ((uint64_t)(i + 1) << 32) | 1ULL;
            ci.label = thumbItems[i].name;
            ci.badge = thumbItems[i].badge;
            ci.isFolder = (thumbItems[i].kind == mm::ThumbItemKind::Folder);
            ci.isArchive = (thumbItems[i].kind == mm::ThumbItemKind::Archive);
            if (!selTarget.empty() && _wcsicmp(TrimTrailingSlashesW(thumbItems[i].path).c_str(), selTarget.c_str()) == 0) {
                thumbLastVisited = (int)i; // Crisp white outline on backed-out archive/folder
            }
            thumbCells.push_back(std::move(ci));
        }
        thumbHits = 0;
        thumbMisses = 0;
        thumbEnterTimeSec = mm::GetMonotonicTimeSec();
        smokeThumbsLogged = false;
        RecomputeThumbLayout();
        SyncThumbSelectionFlags();
        auto sit = savedThumbScrollY.find(NormalizeFolderKey(thumbFolderPath));
        if (sit != savedThumbScrollY.end()) {
            thumbScrollY = sit->second;
            ClampThumbScroll();
        } else {
            thumbScrollY = 0.0;
        }
        EnsureThumbSelectedVisible(false);

        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve);
        for (auto& c : thumbCells) {
            c.thumbKey = (thumbViewGen << 32) | (uint64_t)(&c - thumbCells.data());
        }
        ScheduleThumbArchivePreloads();
        if (thumbItems.empty()) {
            FlashOsd(L"Empty folder: " + GetLeafNameW(thumbFolderPath), 2.5);
        }
        mm::LogFmt(mm::LogLevel::Info, "Entered FolderThumbs '%s' items=%zu sel=%d vis=[%d..%d]",
                   mm::WideToUtf8(thumbFolderPath).c_str(), thumbItems.size(), thumbSelected, vs, ve);
        UpdateWindowTitle();
        dirty = true;
    }

    void EnterArchiveThumbs() {
        if (doc.pages.empty()) return;
        EnsureThumbStoreOpen();
        heldFrameValid = false;
        scroller.Cancel();
        thumbScroller.Cancel();
        renderer.ClearThumbTextures();
        thumbPool.CancelAll();
        cachePool.BumpThumbPreloadGen();
        thumbPreloadedT1.clear();
        thumbPreloadedT2.clear();
        lastThumbVisStart = lastThumbVisEnd = lastThumbFocusIdx = -1;
        {
            std::lock_guard<std::mutex> lock(thumbResMtx);
            thumbCompleted.clear();
        }
        viewMode = AppViewMode::ArchiveThumbs;
        thumbItems = mm::ListArchivePageThumbItems(
            doc.sourcePath, doc.isArchive, doc.arcEntries, doc.filePaths,
            std::max(cfg.thumbWidth, cfg.thumbHeight));
        thumbCells.clear();
        thumbCells.reserve(thumbItems.size());
        std::vector<bool> skip(thumbItems.size(), false);
        thumbSelected = -1;
        thumbLastVisited = std::clamp(currentPage, 0, std::max(0, (int)thumbItems.size() - 1));

        for (size_t i = 0; i < thumbItems.size(); i++) {
            mm::ThumbCellInput ci;
            ci.label = thumbItems[i].name;
            if (i < doc.pages.size() && doc.pages[i].frame && !doc.pages[i].frame->bgra.empty()) {
                // Instant reuse of already-decoded pages without touching disk or 7z.dll!
                auto small = mm::DownsampleBgraForThumb(*doc.pages[i].frame, cfg.thumbWidth, cfg.thumbHeight);
                uint8_t rot = doc.pages[i].rotation & 3u;
                if (rot == 1) mm::ApplyExifOrientationBGRA(small, 6);
                else if (rot == 2) mm::ApplyExifOrientationBGRA(small, 3);
                else if (rot == 3) mm::ApplyExifOrientationBGRA(small, 8);
                ci.frame = std::make_shared<mm::DecodedFrame>(std::move(small));
                skip[i] = true;
            }
            thumbCells.push_back(std::move(ci));
        }
        thumbHits = 0;
        thumbMisses = 0;
        thumbEnterTimeSec = mm::GetMonotonicTimeSec();
        RecomputeThumbLayout();
        SyncThumbSelectionFlags();
        thumbScrollY = 0.0;
        EnsureThumbSelectedVisible();

        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
        for (size_t i = 0; i < thumbCells.size(); i++) {
            thumbCells[i].thumbKey = (thumbViewGen << 32) | (uint64_t)i;
        }
        UpdateWindowTitle();
        dirty = true;
    }

    void ReturnToImageView(int pageIdx) {
        thumbPool.CancelAll();
        renderer.ClearThumbTextures();
        viewMode = AppViewMode::ImageView;
        if (!doc.pages.empty()) {
            currentPage = std::clamp(pageIdx, 0, (int)doc.pages.size() - 1);
            if (webtoonMode && currentPage < (int)doc.webtoonLayout.size()) {
                scrollY = (double)doc.webtoonLayout[currentPage].yTop;
            } else {
                AnchorPageScroll();
            }
            ClampScroll();
            SchedulePrefetch();
        }
        UpdateWindowTitle();
        dirty = true;
    }

    void OpenSelectedThumbItem() {
        if (thumbItems.empty() || thumbSelected < 0 || thumbSelected >= (int)thumbItems.size()) return;
        SaveCurrentThumbScroll();
        const auto& it = thumbItems[thumbSelected];
        if (viewMode == AppViewMode::ArchiveThumbs) {
            ReturnToImageView(it.pageIndex >= 0 ? it.pageIndex : thumbSelected);
            return;
        }
        if (it.kind == mm::ThumbItemKind::Folder) {
            if (mm::FolderHasDirectImages(it.path)) {
                if (OpenPath(it.path, false)) SchedulePrefetch();
            } else {
                EnterFolderThumbs(it.path, L"");
            }
        } else {
            if (OpenPath(it.path, false)) SchedulePrefetch();
        }
    }

    void HandleBackspace() {
        if (viewMode == AppViewMode::ImageView || viewMode == AppViewMode::ArchiveThumbs) {
            if (doc.sourcePath.empty()) return;
            std::wstring cur = TrimTrailingSlashesW(doc.sourcePath);
            std::wstring parent = GetParentDirW(cur);
            EnterFolderThumbs(parent, cur);
        } else if (viewMode == AppViewMode::FolderThumbs) {
            std::wstring cur = TrimTrailingSlashesW(thumbFolderPath);
            std::wstring parent = TrimTrailingSlashesW(GetParentDirW(cur));
            if (_wcsicmp(parent.c_str(), cur.c_str()) == 0) {
                FlashOsd(L"Already at drive root", 1.0);
                return;
            }
            EnterFolderThumbs(parent, cur);
        }
    }

    bool HopSiblingFolderInThumbs(int delta) {
        if (viewMode != AppViewMode::FolderThumbs || thumbFolderPath.empty() || delta == 0) return false;
        std::wstring cur = TrimTrailingSlashesW(thumbFolderPath);
        std::wstring parent = TrimTrailingSlashesW(GetParentDirW(cur));
        if (_wcsicmp(parent.c_str(), cur.c_str()) == 0) {
            FlashOsd(L"Already at drive root", 1.0);
            return false;
        }
        auto siblings = ListSiblingContainers(parent);
        int curIdx = -1;
        for (size_t i = 0; i < siblings.size(); i++) {
            if (_wcsicmp(TrimTrailingSlashesW(siblings[i]).c_str(), cur.c_str()) == 0) {
                curIdx = (int)i;
                break;
            }
        }
        int step = (delta > 0) ? 1 : -1;
        if (curIdx < 0) {
            FlashOsd(step > 0 ? L"Last folder/archive" : L"First folder/archive", 1.0);
            return false;
        }
        int tries = 0;
        for (int idx = curIdx + step; idx >= 0 && idx < (int)siblings.size() && tries < 12; idx += step) {
            const std::wstring& target = siblings[idx];
            if (IsDirectoryW(target)) {
                EnterFolderThumbs(target, L"");
                if (!thumbItems.empty()) FlashOsd(GetLeafNameW(target), 1.3);
                mm::LogFmt(mm::LogLevel::Info, "Thumb Shift-hop (%d) -> DIR '%s'", step, mm::WideToUtf8(target).c_str());
                return true;
            }
            tries++;
            if (OpenPath(target, false, false)) {
                SchedulePrefetch();
                mm::LogFmt(mm::LogLevel::Info, "Thumb Shift-hop (%d) -> ARC '%s'", step, mm::WideToUtf8(target).c_str());
                return true;
            }
        }
        FlashOsd(step > 0 ? L"Last folder/archive" : L"First folder/archive", 1.0);
        return false;
    }

    bool HopParentLevelFolderInThumbs(int delta) {
        if (viewMode != AppViewMode::FolderThumbs || thumbFolderPath.empty() || delta == 0) return false;
        std::wstring cur = TrimTrailingSlashesW(thumbFolderPath);
        std::wstring parent = TrimTrailingSlashesW(GetParentDirW(cur));
        std::wstring grandparent = TrimTrailingSlashesW(GetParentDirW(parent));
        if (_wcsicmp(parent.c_str(), cur.c_str()) == 0 ||
            _wcsicmp(grandparent.c_str(), parent.c_str()) == 0) {
            FlashOsd(L"No parent folder level", 1.0);
            return false;
        }
        auto parentSiblings = ListSiblingFolders(grandparent);
        int curIdx = -1;
        for (size_t i = 0; i < parentSiblings.size(); i++) {
            if (_wcsicmp(parentSiblings[i].c_str(), parent.c_str()) == 0) {
                curIdx = (int)i;
                break;
            }
        }
        int step = (delta > 0) ? 1 : -1;
        int nextIdx = curIdx + step;
        if (curIdx < 0 || nextIdx < 0 || nextIdx >= (int)parentSiblings.size()) {
            FlashOsd(step > 0 ? L"Last parent folder" : L"First parent folder", 1.0);
            return false;
        }
        std::wstring nextParent = parentSiblings[nextIdx];
        auto children = ListSiblingFolders(nextParent);
        // Enter first subfolder if the parent collection contains subfolders; otherwise show parent directly.
        std::wstring target = children.empty() ? nextParent : children[0];
        EnterFolderThumbs(target, L"");
        std::wstring label = children.empty()
            ? GetLeafNameW(nextParent)
            : (GetLeafNameW(nextParent) + L" \\ " + GetLeafNameW(target));
        FlashOsd(label, 1.6);
        mm::LogFmt(mm::LogLevel::Info, "Thumb Ctrl-hop (%d) -> '%s'", step, mm::WideToUtf8(target).c_str());
        return true;
    }

    void HandleF5() {
        if (viewMode == AppViewMode::ImageView) {
            EnterArchiveThumbs();
        } else if (viewMode == AppViewMode::ArchiveThumbs) {
            ReturnToImageView(thumbSelected >= 0 ? thumbSelected : std::max(0, thumbLastVisited));
        } else {
            std::wstring keepPath = (thumbSelected >= 0 && thumbSelected < (int)thumbItems.size())
                                        ? thumbItems[thumbSelected].path : L"";
            EnterFolderThumbs(thumbFolderPath, keepPath);
        }
    }

    void DrainCompletedThumbs() {
        std::deque<ThumbResultMsg> local;
        {
            std::lock_guard<std::mutex> lock(thumbResMtx);
            local.swap(thumbCompleted);
        }
        if (local.empty()) return;

        for (auto& m : local) {
            if (m.gen != thumbViewGen || m.index < 0 || m.index >= (int)thumbCells.size()) continue;
            thumbCells[m.index].frame = std::move(m.frame);
            if (m.cacheHit) thumbHits++;
            else thumbMisses++;
            dirty = true;
        }
        if (viewMode != AppViewMode::ImageView && !smokeThumbsLogged) {
            int vs = 0, ve = 0;
            GetVisibleThumbRange(vs, ve);
            int visTotal = (ve >= vs && !thumbCells.empty()) ? (ve - vs + 1) : 0;
            int visLoaded = 0;
            for (int i = vs; i <= ve && i < (int)thumbCells.size(); i++) {
                if (thumbCells[i].frame) visLoaded++;
            }
            if (visTotal > 0 && visLoaded == visTotal) {
                double ms = (mm::GetMonotonicTimeSec() - thumbEnterTimeSec) * 1000.0;
                mm::LogFmt(mm::LogLevel::Info,
                           "THUMB_FIRST_SCREEN vis=%d/%d hits=%d misses=%d elapsed_ms=%.1f",
                           visLoaded, visTotal, thumbHits, thumbMisses, ms);
                smokeThumbsLogged = true;
            }
        }
    }

    void ShowContextMenu(POINT screenPt) {
        HMENU m = CreatePopupMenu();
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
        AppendMenuW(m, MF_STRING | (cfg.linearLightLanczos ? MF_CHECKED : 0), IDM_TOGGLE_LINEAR, L"Linear-Light Lanczos-3\tL");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | (cfg.scaleMode == 0 ? MF_CHECKED : 0), IDM_SCALE_ORIGINAL, L"Original Size (100%)\t1");
        AppendMenuW(m, MF_STRING | (cfg.scaleMode == 1 ? MF_CHECKED : 0), IDM_SCALE_FITWIDTH, L"Fit Width\t2");
        AppendMenuW(m, MF_STRING | (cfg.scaleMode == 2 ? MF_CHECKED : 0), IDM_SCALE_FITWIN, L"Fit Window\t3");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_SETTINGS_DLG, L"Settings...");
        AppendMenuW(m, MF_STRING | (fullscreen ? MF_CHECKED : 0), IDM_TOGGLE_FULLSCREEN, L"Fullscreen\tF11");
        AppendMenuW(m, MF_STRING, IDM_OPEN_FOLDER, L"Open Parent in Explorer");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
        SetCursorHidden(false);
        TrackPopupMenu(m, TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        ResetCursorIdleTimer();
    }

    void HandleCommand(UINT id) {
        switch (id) {
            case IDM_FOLDER_THUMBS: HandleBackspace(); break;
            case IDM_ARCHIVE_THUMBS: HandleF5(); break;
            case IDM_OPEN_FOLDER_DLG: {
                std::wstring fld;
                if (mm::PickFolderDialog(hwnd, fld)) {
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
            case IDM_SETTINGS_DLG:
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
            case IDM_IMAGE_PROPS: ShowCurrentImageProperties(); break;
            case IDM_TOGGLE_TWOPAGE:
                cfg.twoPageMode = cfg.twoPageMode ? 0 : 1;
                if (cfg.twoPageMode) webtoonMode = false;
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
                RotateCurrentPageCW();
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
            case IDM_TOGGLE_FULLSCREEN: ToggleFullscreen(); break;
            case IDM_OPEN_FOLDER:
                if (!doc.sourcePath.empty()) {
                    std::wstring parent = IsDirectoryW(doc.sourcePath) ? doc.sourcePath : GetParentDirW(doc.sourcePath);
                    ShellExecuteW(hwnd, L"open", parent.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                break;
            case IDM_SAVE_CONFIG:
                SaveWindowPlacementToConfig();
                mm::SaveConfigIni(configPath, cfg);
                FlashOsd(L"Saved config.ini");
                break;
            case IDM_EXIT: PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
            default: break;
        }
    }

    void ExecutePadAction(int action) {
        switch ((mm::PadAction)action) {
            case mm::PadAction::NextPage: StepPage(1, true); break;
            case mm::PadAction::PrevPage: StepPage(-1, true); break;
            case mm::PadAction::ScrollDown:
            case mm::PadAction::ScrollUp: {
                double vh = (double)std::max(1, renderer.ViewportH());
                double maxX = 0.0, maxY = 0.0;
                GetScrollBounds(maxX, maxY);
                double step = mm::ResolveScrollStepPx(0, vh, maxY + vh, (double)cfg.padDpadScrollPct);
                double dy = (action == (int)mm::PadAction::ScrollDown) ? step : -step;
                webtoonPageLockedToStep = false;
                double curTargetY = scrollY + padScroller.RemainingY();
                double nextY = std::clamp(curTargetY + dy, 0.0, maxY);
                double applyDY = (dy > 0.0) ? std::max(0.0, nextY - curTargetY)
                               : (dy < 0.0) ? std::min(0.0, nextY - curTargetY) : 0.0;
                if (std::fabs(applyDY) >= 1e-6) {
                    padScroller.AddDelta(0.0, applyDY, mm::GetMonotonicTimeSec(), false, false);
                    if (webtoonMode) SchedulePrefetch();
                    dirty = true;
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

    void FrameTick() {
        double now = mm::GetMonotonicTimeSec();
        double frameDt = std::clamp(now - lastLoopTimeSec, 0.0, 0.05);
        lastLoopTimeSec = now;

        DrainCompletedSizes();
        DrainCompletedDecodes();
        DrainCompletedThumbs();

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
                    double maxDv = std::max(100.0, cfg.padStickAccel) * frameDt;
                    if (padStickVelY < targetVY) padStickVelY = std::min(targetVY, padStickVelY + maxDv);
                    else padStickVelY = std::max(targetVY, padStickVelY - maxDv);
                    padStickVelX = 0.0;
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
                    auto runBtn = [&](bool fired, int action) {
                        if (fired && action != (int)mm::PadAction::None) ExecutePadAction(action);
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
                    runBtn(gp.dpadUp, cfg.padDpadUp);
                    runBtn(gp.dpadDown, cfg.padDpadDown);
                    runBtn(gp.dpadLeft, cfg.padDpadLeft);
                    runBtn(gp.dpadRight, cfg.padDpadRight);

                    if (cfg.padStickXMode == 0) {
                        if (gp.stickRightStep) StepPage(1, true);
                        if (gp.stickLeftStep) StepPage(-1, true);
                    }

                    // Smooth velocity-ramped analog stick scroll (runs at full 144Hz VSync!)
                    double targetVY = gp.stickY * cfg.padStickMaxSpeed;
                    double targetVX = (cfg.padStickXMode == 1) ? (gp.stickX * cfg.padStickMaxSpeed) : 0.0;
                    double maxDv = std::max(100.0, cfg.padStickAccel) * frameDt;
                    if (padStickVelY < targetVY) padStickVelY = std::min(targetVY, padStickVelY + maxDv);
                    else padStickVelY = std::max(targetVY, padStickVelY - maxDv);
                    if (padStickVelX < targetVX) padStickVelX = std::min(targetVX, padStickVelX + maxDv);
                    else padStickVelX = std::max(targetVX, padStickVelX - maxDv);

                    if (std::fabs(padStickVelX) > 1.0 || std::fabs(padStickVelY) > 1.0) {
                        padStickMoving = true;
                        webtoonPageLockedToStep = false;
                        scroller.Cancel();
                        padScroller.Cancel();
                        scrollX += padStickVelX * frameDt;
                        scrollY += padStickVelY * frameDt;
                        ClampScroll();
                        if (webtoonMode) SchedulePrefetch();
                        dirty = true;
                    }
                }
            } else {
                padStickVelX = padStickVelY = 0.0;
            }
        } else {
            padStickVelX = padStickVelY = 0.0;
        }

        if (viewMode == AppViewMode::ImageView && padScroller.IsActive()) {
            auto pr = padScroller.Tick(now);
            scrollX += pr.dx;
            scrollY += pr.dy;
            ClampScroll();
            if (webtoonMode) SchedulePrefetch();
            dirty = true;
        }

        if (interactiveZoom && now >= zoomSettleDeadlineSec) {
            interactiveZoom = false;
            dirty = true;
        }

        if (viewMode != AppViewMode::ImageView) {
            if (thumbScroller.IsActive()) {
                auto r = thumbScroller.Tick(now);
                thumbScrollY += r.dy;
                ClampThumbScroll();
                int vs = 0, ve = 0;
                GetVisibleThumbRange(vs, ve);
                int focusIdx = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;
                if (vs != lastThumbVisStart || ve != lastThumbVisEnd || focusIdx != lastThumbFocusIdx) {
                    thumbPool.Reprioritize(thumbViewGen, vs, ve);
                    ScheduleThumbArchivePreloads();
                }
                dirty = true;
            }
        } else if (scroller.IsActive()) {
            auto r = scroller.Tick(now);
            scrollX += r.dx;
            scrollY += r.dy;
            ClampScroll();
            if (webtoonMode) SchedulePrefetch();
            dirty = true;
        }

        bool activeHoldEnabled = webtoonMode ? (cfg.wtHoldToScrollEnabled != 0) : (cfg.holdToScrollEnabled != 0);
        if (viewMode == AppViewMode::ImageView && activeHoldEnabled && holdTracker.IsAnyHeld()) {
            double spd = webtoonMode ? cfg.webtoonHoldSpeedPxPerSec : cfg.mangaHoldSpeedPxPerSec;
            double maxSpd = webtoonMode ? cfg.wtMaxSpeedPxPerSec : cfg.maxSpeedPxPerSec;
            if (maxSpd > 0.0) spd = std::min(spd, maxSpd);
            double delayMs = (double)(webtoonMode ? cfg.wtHoldDelayMs : cfg.holdDelayMs);
            auto hr = holdTracker.Tick(now, frameDt, delayMs, spd);
            if (hr.holding) {
                webtoonPageLockedToStep = false;
                scroller.Cancel();
                scrollX += hr.dx;
                scrollY += hr.dy;
                ClampScroll();
                if (webtoonMode) SchedulePrefetch();
                dirty = true;
            }
        }

        // Auto-hide cursor in fullscreen after 5s without real mouse movement
        if (fullscreen && !cursorHidden && !inMenuLoop && !fsMenuShown && !scrubDragging &&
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

        // Trigger exactly ONE redraw the instant an active OSD/banner timer expires (fixes frozen toasts!)
        std::wstring osdNow = BuildOsdText(now);
        bool osdNowVisible = !osdNow.empty();
        if (osdWasVisible && !osdNowVisible) {
            dirty = true;
        }

        if (dirty || smokeTest) {
            dirty = false;
            osdWasVisible = osdNowVisible;
            mm::RenderSettings rs;
            rs.linearLightLanczos = (cfg.linearLightLanczos != 0);
            rs.antiRinging = cfg.antiRinging;
            rs.bgColorRgb = cfg.bgColorRgb;
            rs.interactiveZoom = interactiveZoom;
            rs.vramBudgetBytes = (size_t)cfg.cacheVramMB * 1024ULL * 1024ULL;
            rs.osdFontSize = cfg.osdFontSize;

            bool devLost = false;
            const std::wstring& osd = osdNow;
            bool usedHeldFrame = false;
            renderer.SetScrubBarState(BuildScrubBarState());
            bool profMeasureUpload = (profileStartup && !profFirstImageLogged && viewMode == AppViewMode::ImageView &&
                                      !doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
            double profRenderT0 = profMeasureUpload ? mm::GetMonotonicTimeSec() : 0.0;
            if (viewMode != AppViewMode::ImageView) {
                renderer.RenderThumbnailGrid(thumbCells, thumbLayout, thumbScrollY, rs, osd, devLost);
            } else if (webtoonMode) {
                bool anyCurrent = false;
                for (const auto& p : doc.pages) {
                    if (p.frame) { anyCurrent = true; break; }
                }
                if (!anyCurrent && heldFrameValid) {
                    usedHeldFrame = true;
                    if (heldWebtoonMode) {
                        renderer.RenderWebtoonStrip(heldWebtoonPages, heldWebtoonLayout, heldWebtoonTargetW, heldScrollY, rs, osd, devLost);
                    } else {
                        renderer.RenderSinglePage(heldPage, heldDstW, heldDstH, heldScrollX, heldScrollY, rs, osd, devLost);
                    }
                } else {
                    if (anyCurrent) heldFrameValid = false;
                    renderer.RenderWebtoonStrip(doc.pages, doc.webtoonLayout, GetWebtoonTargetW(), scrollY, rs, osd, devLost);
                    // Keep currentPage synced with viewport center during free scrolling
                    // (skip when StepPage just jumped to yTop[target] so short <vh/2 pages don't trap Left!).
                    if (!webtoonPageLockedToStep) {
                        int64_t midY = (int64_t)scrollY + renderer.ViewportH() / 2;
                        for (const auto& it : doc.webtoonLayout) {
                            if (midY >= it.yTop && midY < it.yTop + it.scaledH) {
                                currentPage = it.pageIndex;
                                break;
                            }
                        }
                    }
                }
            } else {
                int dw = 0, dh = 0;
                GetCurrentScaledSize(dw, dh);
                mm::PageInput empty;
                const mm::PageInput& pg = (currentPage >= 0 && currentPage < (int)doc.pages.size()) ? doc.pages[currentPage] : empty;
                if (!pg.frame && heldFrameValid) {
                    usedHeldFrame = true;
                    if (heldWebtoonMode) {
                        renderer.RenderWebtoonStrip(heldWebtoonPages, heldWebtoonLayout, heldWebtoonTargetW, heldScrollY, rs, osd, devLost);
                    } else {
                        renderer.RenderSinglePage(heldPage, heldDstW, heldDstH, heldScrollX, heldScrollY, rs, osd, devLost);
                    }
                } else if (cfg.twoPageMode != 0) {
                    int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
                    GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
                    mm::PageInput empty;
                    const mm::PageInput& lp = (lIdx >= 0) ? doc.pages[lIdx] : empty;
                    const mm::PageInput& rp = (rIdx >= 0) ? doc.pages[rIdx] : empty;
                    if (!lp.frame && !rp.frame && heldFrameValid) {
                        usedHeldFrame = true;
                        if (heldWebtoonMode) {
                            renderer.RenderWebtoonStrip(heldWebtoonPages, heldWebtoonLayout, heldWebtoonTargetW, heldScrollY, rs, osd, devLost);
                        } else {
                            renderer.RenderSinglePage(heldPage, heldDstW, heldDstH, heldScrollX, heldScrollY, rs, osd, devLost);
                        }
                    } else {
                        if (lp.frame || rp.frame) heldFrameValid = false;
                        int lw = 0, lh = 0, rw = 0, rh = 0;
                        auto effSize = [](const mm::PageInput& pg, int& w, int& h) {
                            bool odd = ((pg.rotation & 1u) != 0);
                            w = odd ? pg.srcH : pg.srcW;
                            h = odd ? pg.srcW : pg.srcH;
                        };
                        int lsW = 0, lsH = 0, rsW = 0, rsH = 0;
                        effSize(lp, lsW, lsH);
                        effSize(rp, rsW, rsH);
                        mm::ComputeTwoPageScaledSizes(
                            lsW, lsH, rsW, rsH,
                            renderer.ViewportW(), renderer.ViewportH(),
                            cfg.scaleMode, cfg.twoPageGapPx, userZoom,
                            lw, lh, rw, rh);
                        renderer.RenderTwoPageSpread(lp, rp, lw, lh, rw, rh, cfg.twoPageGapPx, scrollX, scrollY, rs, osd, devLost);
                    }
                } else {
                    if (pg.frame) heldFrameValid = false;
                    renderer.RenderSinglePage(pg, dw, dh, scrollX, scrollY, rs, osd, devLost);
                }
            }

            if (devLost) {
                std::string err;
                if (!renderer.RecreateDevice(err)) {
                    mm::LogFmt(mm::LogLevel::Error, "RecreateDevice failed: %s", err.c_str());
                } else {
                    dirty = true;
                }
            }
            if (profileStartup) {
                double pNow = mm::GetMonotonicTimeSec();
                bool hasFrameNow = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
                if (!profFirstPresentLogged) {
                    profFirstPresentLogged = true;
                    mm::LogFmt(mm::LogLevel::Info,
                               "PROF_FRAME first_present=%.2fms hasFrame=%d viewMode=%d",
                               (pNow - profStartSec) * 1000.0, hasFrameNow ? 1 : 0, (int)viewMode);
                }
                if (hasFrameNow && !profFirstImageLogged) {
                    profFirstImageLogged = true;
                    if (profMeasureUpload) {
                        mm::LogFmt(mm::LogLevel::Info,
                                   "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                                   "first_page_upload_lanczos",
                                   (pNow - profRenderT0) * 1000.0,
                                   (pNow - profStartSec) * 1000.0);
                    }
                    mm::LogFmt(mm::LogLevel::Info,
                               "PROF_FRAME first_image_present=%.2fms page=%d size=%dx%d",
                               (pNow - profStartSec) * 1000.0, currentPage,
                               doc.pages[currentPage].srcW, doc.pages[currentPage].srcH);
                }
            }
            if (smokeTest) {
                smokeFramesPresented++;
                if (smokeHopMode) {
                    bool hasFrame = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
                    uint32_t cRgb = 0, cornerRgb = 0;
                    renderer.GetLastDiagBackBufferRgb(cRgb, cornerRgb);
                    if (smokeHopCount == 0 && !hasFrame) {
                        smokeHopStartupFrames++;
                    } else if (!hasFrame && !usedHeldFrame && cornerRgb == (cfg.bgColorRgb & 0xFFFFFFu)) {
                        smokeHopGreyFrames++;
                    }
                    if (now >= smokeHopNextSec) {
                        if (smokeHopCount == 0 && !hasFrame && (now - smokeStartSec) < 3.0) {
                            // Wait for initial frame before starting rapid Shift+Right mash
                        } else if (smokeHopCount < smokeHopLimit) {
                            bool hopped = OpenSiblingContainer(1, false);
                            if (hopped) {
                                smokeHopCount++;
                                if (doc.pages[currentPage].frame != nullptr) smokeHopInstantHits++;
                                else if (heldFrameValid) smokeHopHeldFrames++;
                                else smokeHopGreyFrames++;
                                smokeHopNextSec = now + 0.08; // ~12.5 Shift+Right taps/sec!
                            } else {
                                smokeHopCount = smokeHopLimit;
                                smokeHopNextSec = now + 0.5;
                            }
                        } else {
                            PROCESS_MEMORY_COUNTERS pmc{};
                            K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
                            auto cs = cachePool.GetStats();
                            mm::LogFmt(mm::LogLevel::Info,
                                       "SMOKE_HOP_DONE hops=%d t1Instant=%d held=%d grey=%d startupFrames=%d frames=%d "
                                       "t1MB=%.1f t2MB=%.1f vramMB=%.1f wsMB=%.1f peakWsMB=%.1f "
                                       "aborted=%llu solidBatches=%llu",
                                       smokeHopCount, smokeHopInstantHits, smokeHopHeldFrames, smokeHopGreyFrames,
                                       smokeHopStartupFrames, smokeFramesPresented,
                                       cs.tier1UsedBytes / (1024.0 * 1024.0),
                                       cs.tier2UsedBytes / (1024.0 * 1024.0),
                                       renderer.VramCacheUsedBytes() / (1024.0 * 1024.0),
                                       pmc.WorkingSetSize / (1024.0 * 1024.0),
                                       pmc.PeakWorkingSetSize / (1024.0 * 1024.0),
                                       (unsigned long long)cs.jobsAborted,
                                       (unsigned long long)cs.solidBatchesRun);
                            PostMessageW(hwnd, WM_CLOSE, 0, 0);
                        }
                    }
                } else if (smokeThumbsMode) {
                    if (smokeThumbsLogged || (now - smokeStartSec) > 8.0 || thumbItems.empty()) {
                        thumbStore.Flush();
                        auto ts = thumbStore.GetStats();
                        mm::LogFmt(mm::LogLevel::Info,
                                   "SMOKE_THUMBS_DONE frames=%d items=%zu hits=%d misses=%d commits=%llu elapsed_ms=%.1f",
                                   smokeFramesPresented, thumbItems.size(), thumbHits, thumbMisses,
                                   (unsigned long long)ts.commits,
                                   (now - thumbEnterTimeSec) * 1000.0);
                        PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    }
                } else {
                    bool hasFrame = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
                    if (hasFrame) {
                        uint32_t cRgb = 0, cornerRgb = 0;
                        renderer.GetLastDiagBackBufferRgb(cRgb, cornerRgb);
                        mm::LogFmt(mm::LogLevel::Info,
                                   "SMOKE_FRAME frames=%d vramTiles=%zu center=%06X corner=%06X",
                                   smokeFramesPresented, renderer.VramCachedTileCount(), cRgb, cornerRgb);
                    }
                    if (doc.pages.empty() || (hasFrame && smokeFramesPresented >= 3) || (now - smokeStartSec) > 3.0) {
                        auto abi = renderer.GetD2DAbiStatus();
                        mm::LogFmt(mm::LogLevel::Info,
                                   "SMOKE_DONE frames=%d hasFrame=%d pages=%zu vramTiles=%zu d2dOk=%d (%.1fx%.1f) warp=%d",
                                   smokeFramesPresented, hasFrame ? 1 : 0, doc.pages.size(),
                                   renderer.VramCachedTileCount(), abi.getSizeOk ? 1 : 0,
                                   abi.reportedW, abi.reportedH, renderer.IsUsingWarp() ? 1 : 0);
                        PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    }
                }
            }
        }
    }
};

ViewerApp* g_app = nullptr;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ViewerApp* app = g_app;
    if (!app) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                app->renderer.Resize(LOWORD(lp), HIWORD(lp));
                if (app->viewMode != AppViewMode::ImageView) {
                    app->RecomputeThumbLayout();
                    app->EnsureThumbSelectedVisible();
                } else if (app->webtoonMode) {
                    app->RecomputeWebtoonLayout(true);
                } else {
                    app->ClampScroll();
                }
                app->dirty = true;
            }
            return 0;

        case WM_DROPFILES: {
            HDROP hd = (HDROP)wp;
            wchar_t buf[MAX_PATH * 4]{};
            if (DragQueryFileW(hd, 0, buf, (UINT)(sizeof(buf) / sizeof(wchar_t))) > 0) {
                if (app->OpenPath(buf)) app->SchedulePrefetch();
            }
            DragFinish(hd);
            return 0;
        }

        case WM_APP_PAGE_DECODED:
            app->DrainCompletedDecodes();
            return 0;

        case WM_APP_THUMB_DECODED:
            app->DrainCompletedThumbs();
            return 0;

        case WM_KILLFOCUS:
            app->holdTracker.ResetAll();
            app->leftDragging = false;
            app->scrubDragging = false;
            app->SetCursorHidden(false);
            return 0;

        case WM_CAPTURECHANGED:
            app->scrubDragging = false;
            return 0;

        case WM_MOUSELEAVE:
            app->mouseLeaveTracked = false;
            if (!app->scrubDragging && (app->scrubVisible || app->scrubHovering)) {
                app->scrubVisible = false;
                app->scrubHovering = false;
                app->dirty = true;
            }
            return 0;

        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                app->holdTracker.ResetAll();
                app->leftDragging = false;
                app->scrubDragging = false;
                app->SetCursorHidden(false);
            } else {
                app->ResetCursorIdleTimer();
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && app->fullscreen && app->cursorHidden &&
                !app->inMenuLoop && GetForegroundWindow() == hwnd) {
                SetCursor(nullptr);
                return TRUE;
            }
            break;

        case WM_COMMAND:
            app->HandleCommand(LOWORD(wp));
            return 0;

        case WM_COPYDATA: {
            const auto* cds = (const COPYDATASTRUCT*)lp;
            if (cds && cds->dwData == kCopyDataOpenTag && cds->lpData && cds->cbData >= sizeof(wchar_t)) {
                size_t wcharCount = cds->cbData / sizeof(wchar_t);
                std::wstring payload((const wchar_t*)cds->lpData, wcharCount);
                while (!payload.empty() && payload.back() == L'\0') payload.pop_back();
                if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
                if (payload.size() >= 2 && payload[1] == L'|') {
                    wchar_t mode = payload[0];
                    std::wstring path = payload.substr(2);
                    if (mode == L'T') {
                        app->EnterFolderThumbs(path, L"");
                    } else {
                        if (mode == L'W') app->webtoonMode = true;
                        if (app->OpenPath(path)) app->SchedulePrefetch();
                    }
                } else if (!payload.empty()) {
                    if (app->OpenPath(payload)) app->SchedulePrefetch();
                }
                return TRUE;
            }
            return FALSE;
        }

        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONDOWN:
            if (app->viewMode != AppViewMode::ImageView) {
                int hit = mm::HitTestThumbGrid(app->thumbLayout, (float)GET_X_LPARAM(lp), (float)GET_Y_LPARAM(lp), app->thumbScrollY);
                if (hit >= 0) {
                    app->SelectThumbIndex(hit, false);
                    app->lastThumbOpenTimeSec = mm::GetMonotonicTimeSec();
                    app->OpenSelectedThumbItem();
                }
                return 0;
            }
            if (app->viewMode == AppViewMode::ImageView && app->scrubVisible) {
                double frac = 0.0;
                int pg = 0;
                if (app->HitTestScrubBar(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), frac, pg, false)) {
                    app->scrubDragging = true;
                    app->scrubHovering = true;
                    app->ApplyScrubAtCursor(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                    SetCapture(hwnd);
                    return 0;
                }
            }
            app->leftDragging = true;
            app->leftMoved = false;
            app->leftDownPt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            app->leftDragLast = app->leftDownPt;
            SetCapture(hwnd);
            return 0;

        case WM_ENTERMENULOOP:
            app->inMenuLoop = true;
            app->SetCursorHidden(false);
            return 0;

        case WM_EXITMENULOOP:
            app->inMenuLoop = false;
            app->ResetCursorIdleTimer();
            return 0;

        case WM_CLOSE:
            app->SaveWindowPlacementToConfig();
            if (!app->smokeTest) {
                mm::SaveConfigIni(app->configPath, app->cfg);
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_MOUSEMOVE: {
            int mx = GET_X_LPARAM(lp);
            int my = GET_Y_LPARAM(lp);
            POINT screenPt{};
            bool gotScreen = (GetCursorPos(&screenPt) != 0);
            bool mouseMoved = false;
            if (gotScreen) {
                if (!app->hasLastMouseScreenPt) {
                    app->lastMouseScreenPt = screenPt;
                    app->hasLastMouseScreenPt = true;
                    app->lastMouseMoveSec = mm::GetMonotonicTimeSec();
                } else if (screenPt.x != app->lastMouseScreenPt.x || screenPt.y != app->lastMouseScreenPt.y) {
                    app->lastMouseScreenPt = screenPt;
                    app->lastMouseMoveSec = mm::GetMonotonicTimeSec();
                    mouseMoved = true;
                    if (app->cursorHidden) app->SetCursorHidden(false);
                } else if (app->cursorHidden) {
                    // Ignore phantom WM_MOUSEMOVE synthesized by focus/menu/redraw so thumbnails stay put.
                    return 0;
                }
            }
            (void)mouseMoved;
            if (!app->mouseLeaveTracked) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                app->mouseLeaveTracked = true;
            }
            if (app->fullscreen && app->mainMenu && !app->inMenuLoop) {
                if (my <= 6 && !app->fsMenuShown) {
                    SetMenu(hwnd, app->mainMenu);
                    app->fsMenuShown = true;
                } else if (my > 52 && app->fsMenuShown) {
                    SetMenu(hwnd, nullptr);
                    app->fsMenuShown = false;
                }
            }
            if (app->viewMode != AppViewMode::ImageView) {
                app->scrubVisible = false;
                app->scrubHovering = false;
                int hit = mm::HitTestThumbGrid(app->thumbLayout, (float)mx, (float)my, app->thumbScrollY);
                if (hit != app->thumbSelected) {
                    app->thumbSelected = hit;
                    app->SyncThumbSelectionFlags();
                    if (hit >= 0) app->ScheduleThumbArchivePreloads();
                    app->UpdateWindowTitle();
                    app->dirty = true;
                }
                return 0;
            }
            if (app->scrubDragging) {
                app->ApplyScrubAtCursor(mx, my);
                return 0;
            }
            {
                bool shouldShow = app->IsInScrubRevealZone(mx, my);
                double frac = 0.0;
                int pg = -1;
                bool overBar = (shouldShow || app->scrubVisible) && app->HitTestScrubBar(mx, my, frac, pg, false);
                if (overBar) shouldShow = true;
                if (shouldShow != app->scrubVisible || overBar != app->scrubHovering ||
                    (overBar && (pg != app->scrubHoverPage || std::fabs(frac - app->scrubHoverPct) > 0.002))) {
                    app->scrubVisible = shouldShow;
                    app->scrubHovering = overBar;
                    if (overBar) {
                        app->scrubHoverPage = pg;
                        app->scrubHoverPct = frac;
                    }
                    app->dirty = true;
                }
            }
            if (app->leftDragging) {
                if (!app->leftMoved && (std::abs(mx - app->leftDownPt.x) >= 6 || std::abs(my - app->leftDownPt.y) >= 6)) {
                    app->leftMoved = true;
                }
                if (app->leftMoved) {
                    app->webtoonPageLockedToStep = false;
                    app->scroller.Cancel();
                    app->scrollX -= (double)(mx - app->leftDragLast.x);
                    app->scrollY -= (double)(my - app->leftDragLast.y);
                    app->ClampScroll();
                    if (app->webtoonMode) app->SchedulePrefetch();
                    app->dirty = true;
                }
                app->leftDragLast = { mx, my };
            }
            return 0;
        }

        case WM_LBUTTONUP:
            if (app->scrubDragging) {
                app->scrubDragging = false;
                ReleaseCapture();
                app->dirty = true;
                return 0;
            }
            if (app->leftDragging) {
                bool wasMoved = app->leftMoved;
                app->leftDragging = false;
                app->leftMoved = false;
                ReleaseCapture();
                if (!wasMoved && app->viewMode == AppViewMode::ImageView) {
                    // Instant 0 ms left-click -> next page (thumbnail click returns early in WM_LBUTTONDOWN)
                    app->StepPage(1, true);
                }
            }
            return 0;

        case WM_RBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
            app->rightDown = true;
            app->rightDownPt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            SetCapture(hwnd);
            return 0;

        case WM_RBUTTONUP:
            if (app->rightDown) {
                app->rightDown = false;
                ReleaseCapture();
                POINT cur = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                int dx = cur.x - app->rightDownPt.x;
                int dy = cur.y - app->rightDownPt.y;
                if (std::abs(dy) >= app->cfg.gestureThresholdPx && std::abs(dy) > std::abs(dx)) {
                    if (dy < 0) {
                        mm::Log(mm::LogLevel::Info, "Gesture UP -> toggle fullscreen");
                        app->ToggleFullscreen();
                    } else {
                        if (app->viewMode == AppViewMode::ImageView && !app->doc.pages.empty()) {
                            mm::Log(mm::LogLevel::Info, "Gesture DOWN -> current archive/folder image thumbs (F5)");
                            app->EnterArchiveThumbs();
                        } else if (app->viewMode == AppViewMode::ArchiveThumbs) {
                            mm::Log(mm::LogLevel::Info, "Gesture DOWN -> toggle back to image view (F5)");
                            app->HandleF5();
                        } else {
                            mm::Log(mm::LogLevel::Info, "Gesture DOWN -> back out to parent folder thumbs");
                            app->HandleBackspace();
                        }
                    }
                } else if (app->viewMode == AppViewMode::ImageView) {
                    // Short right-click -> previous page (matches MangaMeeya; context menu is XButton1/2)
                    app->StepPage(-1, true);
                }
            }
            return 0;

        case WM_XBUTTONUP: {
            POINT sp = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &sp);
            app->ShowContextMenu(sp);
            return TRUE;
        }

        case WM_MOUSEWHEEL: {
            int wheelDelta = GET_WHEEL_DELTA_WPARAM(wp);
            double notches = (double)wheelDelta / 120.0;
            if (app->viewMode != AppViewMode::ImageView) {
                double maxY = std::max(0.0, (double)app->thumbLayout.totalH - (double)app->renderer.ViewportH());
                double curTY = app->thumbScrollY + app->thumbScroller.RemainingY();
                double step = std::max(60.0, (double)app->renderer.ViewportH() * ((double)app->cfg.thumbScrollSpeedPct / 100.0));
                double reqDY = -notches * step;
                double nextTY = std::clamp(curTY + reqDY, 0.0, maxY);
                double applyDY = (reqDY > 0.0) ? std::max(0.0, nextTY - curTY)
                               : (reqDY < 0.0) ? std::min(0.0, nextTY - curTY) : 0.0;
                if (std::fabs(applyDY) >= 1e-6) {
                    app->thumbScroller.AddDelta(0.0, applyDY, mm::GetMonotonicTimeSec(), false, false);
                    app->dirty = true;
                }
                return 0;
            }
            if ((GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0) {
                double factor = std::pow(1.15, notches);
                app->userZoom = std::clamp(app->userZoom * factor, 0.1, 6.0);
                app->interactiveZoom = true;
                app->zoomSettleDeadlineSec = mm::GetMonotonicTimeSec() + 0.12;
                if (app->webtoonMode) app->RecomputeWebtoonLayout(true);
                else app->ClampScroll();
                app->dirty = true;
            } else {
                double vh = (double)std::max(1, app->renderer.ViewportH());
                int unit = app->webtoonMode ? app->cfg.wtScrollUnit : app->cfg.scrollUnit;
                double pct = app->webtoonMode ? (double)app->cfg.webtoonWheelStepPct : (double)app->cfg.mouseWheelVScrollSpeed;
                double contentH = app->webtoonMode ? (double)app->doc.totalStripH : 0.0;
                double step = mm::ResolveScrollStepPx(unit, vh, contentH, pct);
                app->IssueScrollStep(0.0, -notches * step);
                if (app->webtoonMode) app->SchedulePrefetch();
            }
            return 0;
        }

        case WM_SYSKEYDOWN:
            if (wp == VK_RETURN) { app->ToggleFullscreen(); return 0; }
            break;

        case WM_KEYDOWN: {
            uint32_t vk = (uint32_t)wp;
            bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
            const auto& c = app->cfg;

            if (mm::MatchesKeybind(c.kbCopyName, vk, ctrlDown, shiftDown, altDown)) { app->CopyCurrentName(false); return 0; }
            if (mm::MatchesKeybind(c.kbDeleteFile, vk, ctrlDown, shiftDown, altDown)) { app->DeleteCurrentTarget(); return 0; }
            if (mm::MatchesKeybind(c.kbImageProps, vk, ctrlDown, shiftDown, altDown)) { app->ShowCurrentImageProperties(); return 0; }
            if (mm::MatchesKeybind(c.kbDrillUp, vk, ctrlDown, shiftDown, altDown)) { app->HandleBackspace(); return 0; }
            if (mm::MatchesKeybind(c.kbToggleThumbs, vk, ctrlDown, shiftDown, altDown)) { app->HandleF5(); return 0; }
            if (mm::MatchesKeybind(c.kbFullscreen, vk, ctrlDown, shiftDown, altDown) || wp == VK_F11) { app->ToggleFullscreen(); return 0; }
            if (wp == VK_ESCAPE) {
                if (app->fullscreen) app->ToggleFullscreen();
                else if (app->viewMode == AppViewMode::ArchiveThumbs) {
                    app->ReturnToImageView(app->thumbSelected >= 0 ? app->thumbSelected : std::max(0, app->thumbLastVisited));
                }
                return 0;
            }

            if (app->viewMode != AppViewMode::ImageView) {
                if (app->viewMode == AppViewMode::FolderThumbs && shiftDown && (wp == VK_LEFT || wp == VK_RIGHT)) {
                    int delta = (wp == VK_RIGHT) ? 1 : -1;
                    app->HopSiblingFolderInThumbs(delta);
                    return 0;
                } else if (app->viewMode == AppViewMode::ArchiveThumbs &&
                           (mm::MatchesKeybind(c.kbNextContainer, vk, ctrlDown, shiftDown, altDown) ||
                            mm::MatchesKeybind(c.kbPrevContainer, vk, ctrlDown, shiftDown, altDown) ||
                            (shiftDown && (wp == VK_LEFT || wp == VK_RIGHT)))) {
                    bool isNext = mm::MatchesKeybind(c.kbNextContainer, vk, ctrlDown, shiftDown, altDown) || wp == VK_RIGHT;
                    app->OpenSiblingContainer(isNext ? 1 : -1, false, true);
                    return 0;
                }

                int cols = std::max(1, app->thumbLayout.cols);
                bool hasAnchor = (app->thumbSelected >= 0 || app->thumbLastVisited >= 0);
                int base = (app->thumbSelected >= 0) ? app->thumbSelected : std::max(0, app->thumbLastVisited);
                if (wp == VK_LEFT) app->SelectThumbIndex(hasAnchor ? base - 1 : 0);
                else if (wp == VK_RIGHT) app->SelectThumbIndex(hasAnchor ? base + 1 : 0);
                else if (wp == VK_UP) app->SelectThumbIndex(hasAnchor ? base - cols : 0);
                else if (wp == VK_DOWN) app->SelectThumbIndex(hasAnchor ? base + cols : 0);
                else if (wp == VK_PRIOR) app->SelectThumbIndex(base - cols * 3);
                else if (wp == VK_NEXT) app->SelectThumbIndex(base + cols * 3);
                else if (wp == VK_HOME) app->SelectThumbIndex(0);
                else if (wp == VK_END) app->SelectThumbIndex((int)app->thumbItems.size() - 1);
                else if (wp == VK_RETURN) {
                    if (app->thumbSelected < 0) app->thumbSelected = std::max(0, app->thumbLastVisited);
                    app->OpenSelectedThumbItem();
                }
                return 0;
            }

            bool isRepeat = (lp & (1LL << 30)) != 0;
            double now = mm::GetMonotonicTimeSec();
            double vw = (double)std::max(1, app->renderer.ViewportW());
            double vh = (double)std::max(1, app->renderer.ViewportH());
            double maxX = 0.0, maxY = 0.0;
            app->GetScrollBounds(maxX, maxY);
            double contentW = maxX + vw;
            double contentH = maxY + vh;
            int activeUnit = app->webtoonMode ? c.wtScrollUnit : c.scrollUnit;
            double vPct = app->webtoonMode ? (double)c.webtoonScrollStepPct : (double)c.keyBoardVScrollSpeed;
            double hPct = app->webtoonMode ? (double)c.wtKeyBoardHScrollSpeed : (double)c.keyBoardHScrollSpeed;
            double vStep = mm::ResolveScrollStepPx(activeUnit, vh, contentH, vPct);
            double hStep = mm::ResolveScrollStepPx(activeUnit, vw, contentW, hPct);
            bool holdOn = app->webtoonMode ? (c.wtHoldToScrollEnabled != 0) : (c.holdToScrollEnabled != 0);

            if (mm::MatchesKeybind(c.kbNextContainer, vk, ctrlDown, shiftDown, altDown)) {
                app->OpenSiblingContainer(1, false, true);
                return 0;
            }
            if (mm::MatchesKeybind(c.kbPrevContainer, vk, ctrlDown, shiftDown, altDown)) {
                app->OpenSiblingContainer(-1, false, true);
                return 0;
            }
            if (mm::MatchesKeybind(c.kbScrollDown, vk, ctrlDown, shiftDown, altDown)) {
                if (holdOn && !app->holdTracker.OnKeyDown(mm::HoldDir::Down, now, isRepeat)) return 0;
                app->IssueScrollStep(0.0, vStep, isRepeat);
                if (app->webtoonMode) app->SchedulePrefetch();
                return 0;
            }
            if (mm::MatchesKeybind(c.kbScrollUp, vk, ctrlDown, shiftDown, altDown)) {
                if (holdOn && !app->holdTracker.OnKeyDown(mm::HoldDir::Up, now, isRepeat)) return 0;
                app->IssueScrollStep(0.0, -vStep, isRepeat);
                if (app->webtoonMode) app->SchedulePrefetch();
                return 0;
            }
            bool matchNext = mm::MatchesKeybind(c.kbNextPage, vk, ctrlDown, shiftDown, altDown);
            bool matchPrev = mm::MatchesKeybind(c.kbPrevPage, vk, ctrlDown, shiftDown, altDown);
            if (matchNext || matchPrev) {
                bool canPanX = (!app->webtoonMode && maxX > 1.0);
                bool atEdge = matchNext ? (app->scrollX >= maxX - 1.0) : (app->scrollX <= 1.0);
                if (!canPanX || atEdge) {
                    // Always allow holding Left/Right to scrub pages (even when wtHoldToScrollEnabled=1!).
                    app->StepPage(matchNext ? 1 : -1, true);
                } else {
                    mm::HoldDir dir = matchNext ? mm::HoldDir::Right : mm::HoldDir::Left;
                    if (holdOn && !app->holdTracker.OnKeyDown(dir, now, isRepeat)) return 0;
                    app->IssueScrollStep(matchNext ? hStep : -hStep, 0.0, isRepeat);
                }
                if (app->webtoonMode) app->SchedulePrefetch();
                return 0;
            }
            if (mm::MatchesKeybind(c.kbPageJumpFwd, vk, ctrlDown, shiftDown, altDown) ||
                (!ctrlDown && !shiftDown && !altDown && wp == VK_SPACE)) {
                if (app->webtoonMode) app->IssueScrollStep(0.0, vh * 0.9);
                else app->StepPage(1, true);
                return 0;
            }
            if (mm::MatchesKeybind(c.kbPageJumpBack, vk, ctrlDown, shiftDown, altDown)) {
                if (app->webtoonMode) app->IssueScrollStep(0.0, -vh * 0.9);
                else app->StepPage(-1, true);
                return 0;
            }
            if (mm::MatchesKeybind(c.kbFirstPage, vk, ctrlDown, shiftDown, altDown)) {
                app->scroller.Cancel();
                app->currentPage = 0;
                app->scrollY = 0.0;
                app->AnchorPageScroll();
                app->SchedulePrefetch();
                app->dirty = true;
                return 0;
            }
            if (mm::MatchesKeybind(c.kbLastPage, vk, ctrlDown, shiftDown, altDown)) {
                app->scroller.Cancel();
                if (app->webtoonMode) {
                    app->GetScrollBounds(maxX, maxY);
                    app->scrollY = maxY;
                } else if (!app->doc.pages.empty()) {
                    app->currentPage = (int)app->doc.pages.size() - 1;
                    app->AnchorPageScroll();
                }
                app->SchedulePrefetch();
                app->dirty = true;
                return 0;
            }
            if (mm::MatchesKeybind(c.kbToggleWebtoon, vk, ctrlDown, shiftDown, altDown)) { app->ToggleWebtoonMode(); app->SyncMenuChecks(); return 0; }
            if (mm::MatchesKeybind(c.kbToggleTwoPage, vk, ctrlDown, shiftDown, altDown)) { app->HandleCommand(IDM_TOGGLE_TWOPAGE); return 0; }
            if (mm::MatchesKeybind(c.kbToggleLinear, vk, ctrlDown, shiftDown, altDown)) { app->HandleCommand(IDM_TOGGLE_LINEAR); return 0; }
            if (mm::MatchesKeybind(c.kbScaleOrig, vk, ctrlDown, shiftDown, altDown)) { app->HandleCommand(IDM_SCALE_ORIGINAL); return 0; }
            if (mm::MatchesKeybind(c.kbScaleFitW, vk, ctrlDown, shiftDown, altDown)) { app->HandleCommand(IDM_SCALE_FITWIDTH); return 0; }
            if (mm::MatchesKeybind(c.kbScaleFitWin, vk, ctrlDown, shiftDown, altDown)) { app->HandleCommand(IDM_SCALE_FITWIN); return 0; }
            if (mm::MatchesKeybind(c.kbRotateCW, vk, ctrlDown, shiftDown, altDown)) { app->RotateCurrentPageCW(); return 0; }
            return 0;
        }

        case WM_DEVICECHANGE:
            app->gamepad.ForceRescan();
            break;

        case WM_KEYUP: {
            uint32_t vk = (uint32_t)wp;
            const auto& c = app->cfg;
            if (vk == (c.kbScrollDown & mm::kKeyVkMask) || vk == VK_DOWN) { app->holdTracker.OnKeyUp(mm::HoldDir::Down); app->scroller.NotifyKeyUp(); app->thumbScroller.NotifyKeyUp(); }
            if (vk == (c.kbScrollUp & mm::kKeyVkMask)   || vk == VK_UP)   { app->holdTracker.OnKeyUp(mm::HoldDir::Up); app->scroller.NotifyKeyUp(); app->thumbScroller.NotifyKeyUp(); }
            if (vk == (c.kbPrevPage & mm::kKeyVkMask)   || vk == VK_LEFT) { app->holdTracker.OnKeyUp(mm::HoldDir::Left); app->scroller.NotifyKeyUp(); app->thumbScroller.NotifyKeyUp(); }
            if (vk == (c.kbNextPage & mm::kKeyVkMask)   || vk == VK_RIGHT){ app->holdTracker.OnKeyUp(mm::HoldDir::Right); app->scroller.NotifyKeyUp(); app->thumbScroller.NotifyKeyUp(); }
            return 0;
        }

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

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
    app.profStartSec = profT0;
    app.exeDir = GetExeDirW();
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
            app.profileStartup = true;
        } else if (a == L"--smoke-test") {
            app.smokeTest = true;
        } else if (a == L"--smoke-test-thumbs") {
            app.smokeTest = true;
            app.smokeThumbsMode = true;
            openInThumbs = true;
        } else if (a == L"--smoke-test-hop") {
            app.smokeTest = true;
            app.smokeHopMode = true;
        } else if (a == L"--thumbs") {
            openInThumbs = true;
        } else if (a == L"--webtoon") {
            app.webtoonMode = true;
        } else if (openTarget.empty()) {
            openTarget = a;
        }
    }
    if (argv) LocalFree(argv);

    if (app.profileStartup) {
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

    // Single-instance check (disabled only when allowMultiInstance=1 or during automated smoke tests)
    HANDLE singleInstMutex = nullptr;
    if (!app.smokeTest && app.cfg.allowMultiInstance == 0) {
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
                    SendMessageW(existing, WM_COPYDATA, 0, (LPARAM)&cds);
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

    if (app.profileStartup) profMark("single_instance_check");
    app.ApplyScrollConfig();

    // Step 2: Launch Page 0 preload worker in parallel when opening directly into ImageView
    auto preload = std::make_shared<EarlyPreloadState>();
    std::thread preloadThread;
    bool usePreload = (!openInThumbs && !openTarget.empty() && !app.smokeHopMode);
    if (usePreload) {
        std::wstring targetCopy = openTarget;
        int maxEdge = app.cfg.maxDecodeEdge;
        preloadThread = std::thread([&app, preload, targetCopy, maxEdge]() {
            HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            double t0 = mm::GetMonotonicTimeSec();
            std::wstring path = targetCopy;
            if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
                path = path.substr(1, path.size() - 2);
            }
            path = TrimTrailingSlashesW(path);
            bool isDir = IsDirectoryW(path);
            bool isArc = (!isDir && mm::IsSupportedArchiveExtW(path));
            bool isImg = (!isDir && !isArc && mm::IsKnownImageExtensionW(path));
            std::wstring containerPath = path;
            int initIdx = 0;
            std::vector<std::wstring> files;
            std::vector<mm::ArchiveEntry> entries;
            uint64_t fsz = 0, mtime = 0;

            if (isDir) {
                files = ListFolderImages(path);
                if (files.empty()) {
                    auto sibs = ListSiblingContainers(path);
                    bool foundArc = false;
                    for (const auto& cand : sibs) {
                        if (!IsDirectoryW(cand) && mm::IsSupportedArchiveExtW(cand)) {
                            containerPath = cand;
                            isDir = false;
                            isArc = true;
                            foundArc = true;
                            break;
                        }
                    }
                    if (!foundArc) {
                        std::lock_guard<std::mutex> lock(preload->mtx);
                        preload->isDirFallbackToThumbs = true;
                        preload->containerPath = path;
                        preload->ready = true;
                        preload->done = true;
                        preload->cv.notify_all();
                        if (SUCCEEDED(hrCom)) CoUninitialize();
                        return;
                    }
                }
            } else if (isImg) {
                std::wstring parent = TrimTrailingSlashesW(GetParentDirW(path));
                containerPath = parent;
                files = ListFolderImages(containerPath);
                for (size_t i = 0; i < files.size(); i++) {
                    if (_wcsicmp(files[i].c_str(), path.c_str()) == 0) {
                        initIdx = (int)i;
                        break;
                    }
                }
            }

            std::vector<uint8_t> rawBytes;
            bool gotBytes = false;
            std::string err;
            if (isArc) {
                app.EnsureArchiveInitialized();
                double tInit = mm::GetMonotonicTimeSec();
                preload->initMs = (tInit - t0) * 1000.0;
                auto res = app.archive.OpenAndIndex(containerPath);
                double tIdx = mm::GetMonotonicTimeSec();
                preload->indexMs = (tIdx - tInit) * 1000.0;
                if (res.ok && !res.entries.empty()) {
                    entries = res.entries;
                    fsz = res.key.fileSize;
                    mtime = res.key.lastWriteUtc;
                    mm::ExtractOptions eopts;
                    gotBytes = app.archive.ExtractSingle(containerPath, entries[0].rawIndex, rawBytes, eopts, err);
                    double tExt = mm::GetMonotonicTimeSec();
                    preload->extractMs = (tExt - tIdx) * 1000.0;
                } else {
                    err = res.ok ? "No supported images in archive" : res.error;
                }
            } else if (!files.empty()) {
                double tInit = mm::GetMonotonicTimeSec();
                preload->initMs = (tInit - t0) * 1000.0;
                gotBytes = ReadWholeFileBytesMain(files[initIdx], rawBytes);
                double tExt = mm::GetMonotonicTimeSec();
                preload->extractMs = (tExt - tInit) * 1000.0;
                if (!gotBytes) err = "ReadFile failed";
            } else {
                err = "No images found";
            }

            std::shared_ptr<mm::DecodedFrame> frame;
            bool ok = false;
            if (gotBytes && !rawBytes.empty()) {
                preload->encodedBytes = rawBytes.size();
                double tDec0 = mm::GetMonotonicTimeSec();
                mm::DecodeOptions dopts;
                dopts.maxDecodeEdge = maxEdge;
                mm::DecodedImage img;
                ok = mm::DecodeImageFromMemory(rawBytes.data(), rawBytes.size(), dopts, img, err) && !img.Empty();
                preload->decodeMs = (mm::GetMonotonicTimeSec() - tDec0) * 1000.0;
                if (ok) {
                    preload->formatName = img.frames[0].formatName;
                    preload->isCmyk = img.isCmyk;
                    preload->hasIcc = img.hasIcc;
                    frame = std::make_shared<mm::DecodedFrame>(std::move(img.frames[0]));
                    frame->contentHash = mm::ComputeSha256Hex(rawBytes.data(), rawBytes.size());
                }
            }

            std::wstring parentDir = GetParentDirW(containerPath);
            {
                std::lock_guard<std::mutex> lock(preload->mtx);
                preload->ok = ok;
                preload->isArchive = isArc;
                preload->containerPath = containerPath;
                preload->parentDir = parentDir;
                preload->filePaths = std::move(files);
                preload->arcEntries = std::move(entries);
                preload->arcFileSize = fsz;
                preload->arcMtimeUtc = mtime;
                preload->initialPage = initIdx;
                preload->frame = std::move(frame);
                preload->err = std::move(err);
                preload->ready = true;
                preload->cv.notify_all();
            }

            // Enumerate sibling containers AFTER signaling Page 0 ready so it never delays Frame 1!
            if (ok) {
                double ts0 = mm::GetMonotonicTimeSec();
                auto sibs = ListSiblingContainers(parentDir);
                std::wstring prevS, nextS;
                FindAdjacentViewableSiblings(sibs, containerPath, prevS, nextS);
                double ts1 = mm::GetMonotonicTimeSec();
                std::lock_guard<std::mutex> lock(preload->mtx);
                preload->prevSiblingPath = std::move(prevS);
                preload->nextSiblingPath = std::move(nextS);
                preload->siblingCount = sibs.size();
                preload->siblingsMs = (ts1 - ts0) * 1000.0;
                preload->siblingsReady = true;
            }
            {
                std::lock_guard<std::mutex> lock(preload->mtx);
                preload->done = true;
                preload->cv.notify_all();
            }
            if (SUCCEEDED(hrCom)) CoUninitialize();
        });
    }

    // Step 3: Defer SQLite open when launching into ImageView / empty launch
    if (openInThumbs) {
        app.EnsureThumbStoreOpen();
        if (app.profileStartup) profMark("thumb_store_open_sqlite_eager");
    }

    // Step 2b: Run window-independent D3D11 device setup in parallel with window_class_menu_create!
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
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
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
    app.mainMenu = app.BuildMainMenu();
    app.SyncMenuChecks();
    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"MangaMeeyaX64",
        WS_OVERLAPPEDWINDOW,
        winX, winY, winW, winH,
        nullptr, app.mainMenu, hInst, nullptr);
    if (!hwnd) {
        if (devThread.joinable()) devThread.join();
        if (preloadThread.joinable()) preloadThread.join();
        return 1;
    }
    app.hwnd = hwnd;
    DragAcceptFiles(hwnd, TRUE);
    if (app.profileStartup) profMark("window_class_menu_create");

    // Join device thread on main thread before binding HWND swap chain
    double joinT0 = mm::GetMonotonicTimeSec();
    if (devThread.joinable()) devThread.join();
    if (app.profileStartup) {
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
    if (app.profileStartup) profMark("renderer_attach_window");
    if (app.smokeTest) app.renderer.SetDiagCaptureEnabled(true);

    app.StartWorkers();
    app.thumbPool.Start(&app.archive, &app.thumbStore, [&app](uint64_t gen, int index, std::shared_ptr<mm::DecodedFrame> frame, bool hit) {
        {
            std::lock_guard<std::mutex> lock(app.thumbResMtx);
            app.thumbCompleted.push_back({ gen, index, std::move(frame), hit });
        }
        if (app.hwnd) PostMessageW(app.hwnd, WM_APP_THUMB_DECODED, 0, 0);
    });
    if (app.profileStartup) profMark("workers_start");

    int showFlag = (!app.smokeTest && app.cfg.winMaximized != 0) ? SW_SHOWMAXIMIZED : nCmdShow;
    if (app.cfg.startFullscreen && !app.smokeTest) {
        app.ToggleFullscreen();
    }

    // Step 4: Bounded wait (up to 50 ms) for Page 0 preload, then Present(0, 0) BEFORE ShowWindow
    bool presentedFrame1WithImage = false;
    bool handledPreload = false;
    if (usePreload) {
        double waitT0 = mm::GetMonotonicTimeSec();
        bool gotReady = false;
        {
            std::unique_lock<std::mutex> lock(preload->mtx);
            gotReady = preload->cv.wait_for(lock, std::chrono::milliseconds(50), [&]() { return preload->ready; });
        }
        if (app.profileStartup) {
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
            if (app.profileStartup) {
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
                app.SchedulePrefetch();
                // Present Frame 1 immediately with Present(0, 0) BEFORE ShowWindow (no blank flash!)
                app.renderer.SetNextPresentSyncInterval(0);
                app.lastLoopTimeSec = mm::GetMonotonicTimeSec();
                app.smokeStartSec = app.lastLoopTimeSec;
                app.FrameTick();
                presentedFrame1WithImage = true;
            }
        }
    }

    ShowWindow(hwnd, showFlag);
    UpdateWindow(hwnd);
    if (app.profileStartup) profMark("show_and_update_window");

    if (!openTarget.empty() && !handledPreload) {
        if (openInThumbs) {
            app.EnterFolderThumbs(openTarget, L"");
        } else if (app.OpenPath(openTarget)) {
            app.SchedulePrefetch();
        }
        if (app.profileStartup) profMark("open_path_and_prefetch");
    }

    // Lazily open SQLite thumbs.db on a background thread now that Frame 1 is up
    if (!openInThumbs) {
        app.ScheduleLazyThumbStoreOpen();
    }

    if (!presentedFrame1WithImage) {
        app.lastLoopTimeSec = mm::GetMonotonicTimeSec();
        app.smokeStartSec = app.lastLoopTimeSec;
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

        if (!app.dirty && !app.scroller.IsActive() && !app.padScroller.IsActive() && !app.thumbScroller.IsActive() &&
            !app.padStickMoving && !app.holdTracker.IsAnyHeld() && !app.interactiveZoom && !app.smokeTest) {
            DWORD waitMs = app.gamepad.IsConnected() ? 8u : 16u;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
        }
        app.FrameTick();
    }

    if (preloadThread.joinable()) preloadThread.join();
    app.JoinLazyThumbStoreOpen();
    app.thumbPool.Stop();
    app.StopWorkers();
    app.thumbStore.Close();
    if (singleInstMutex) CloseHandle(singleInstMutex);
    mm::ShutdownLogger();
    g_app = nullptr;
    return 0;
}
