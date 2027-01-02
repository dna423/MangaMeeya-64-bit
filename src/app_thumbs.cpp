#include "app_state.h"
#include "app_navigation.h"
#include "logger.h"
#include "path_sort.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>
#include <unordered_set>
#include <vector>

// 1. Thumbnail Layout, Selection & Priority Archive Preloading
void ViewerApp::ScheduleThumbArchivePreloads() {
    if (viewMode != AppViewMode::FolderThumbs || cfg.thumbPreloadPages <= 0 || thumb.items.empty()) return;
    // Freeze TrimThumbPreloads & speculative preloads while Ctrl+F search is active so typos/0-match queries never wipe warm caches!
    if (search.barOpen && (!search.query.empty() || thumb.items.empty())) return;
    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    int focusIdx = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;

    // Strictly bound BOTH Tier-1 decoded covers (vs-2..ve+2) AND Tier-2 compressed bytes (vs-10..ve+15)
    // so scrolling a 127+ archive folder top->bottom->top stays flat with zero zombie re-insertions!
    int keepT1Lo = std::max(0, vs - 2);
    int keepT1Hi = std::min((int)thumb.items.size() - 1, ve + 2);
    int nearLo = std::max(0, vs - 10);
    int nearHi = std::min((int)thumb.items.size() - 1, ve + 15);
    std::vector<std::wstring> keepT1Paths;
    std::vector<std::wstring> keepT2Paths;
    keepT1Paths.reserve((size_t)(keepT1Hi - keepT1Lo + 2));
    keepT2Paths.reserve((size_t)(nearHi - nearLo + 2));
    std::unordered_set<std::wstring> keepT1Set;
    std::unordered_set<std::wstring> keepT2Set;
    for (int i = keepT1Lo; i <= keepT1Hi; i++) {
        if (thumb.items[i].kind == mm::ThumbItemKind::Archive) {
            keepT1Paths.push_back(thumb.items[i].path);
            keepT1Set.insert(thumb.items[i].path);
        }
    }
    for (int i = nearLo; i <= nearHi; i++) {
        if (thumb.items[i].kind == mm::ThumbItemKind::Archive) {
            keepT2Paths.push_back(thumb.items[i].path);
            keepT2Set.insert(thumb.items[i].path);
        }
    }
    if (focusIdx >= 0 && focusIdx < (int)thumb.items.size() && thumb.items[focusIdx].kind == mm::ThumbItemKind::Archive) {
        if (keepT1Set.insert(thumb.items[focusIdx].path).second) {
            keepT1Paths.push_back(thumb.items[focusIdx].path);
        }
        if (keepT2Set.insert(thumb.items[focusIdx].path).second) {
            keepT2Paths.push_back(thumb.items[focusIdx].path);
        }
    }
    cachePool.TrimThumbPreloads(keepT1Paths, keepT2Paths);
    for (auto it = thumb.preloadedT1.begin(); it != thumb.preloadedT1.end(); ) {
        if (keepT1Set.count(*it) == 0) it = thumb.preloadedT1.erase(it);
        else ++it;
    }
    for (auto it = thumb.preloadedT2.begin(); it != thumb.preloadedT2.end(); ) {
        if (keepT2Set.count(*it) == 0) it = thumb.preloadedT2.erase(it);
        else ++it;
    }

    if (focusIdx >= 0 && focusIdx < (int)thumb.items.size()) {
        const auto& fi = thumb.items[focusIdx];
        if (fi.kind == mm::ThumbItemKind::Archive) {
            // Hover: cover page 0 in Tier-1 + remaining pages in cheap Tier-2 (prevents sweep blowups!)
            cachePool.EnqueueContainerHeadPages(fi.path, true, cfg.thumbPreloadPages,
                                                mm::kPrioThumbHovered, true, true, 1);
            thumb.preloadedT1.insert(fi.path);
        }
    }
    for (int i = vs; i <= ve && i < (int)thumb.items.size(); i++) {
        const auto& it = thumb.items[i];
        if (it.kind != mm::ThumbItemKind::Archive) continue;
        if (thumb.preloadedT1.count(it.path) != 0) continue;
        thumb.preloadedT1.insert(it.path);
        int dist = (focusIdx >= 0) ? std::abs(i - focusIdx) : (i - vs);
        // Decode cover page 0 only into Tier-1; keep pages 1..N-1 in cheap Tier-2 compressed bytes!
        cachePool.EnqueueContainerHeadPages(it.path, true, cfg.thumbPreloadPages,
                                            mm::kPrioThumbVisible + dist, true, true, 1);
    }
    for (int i = nearLo; i <= nearHi; i++) {
        if (i >= vs && i <= ve) continue;
        const auto& it = thumb.items[i];
        if (it.kind != mm::ThumbItemKind::Archive) continue;
        if (thumb.preloadedT2.count(it.path) != 0 || thumb.preloadedT1.count(it.path) != 0) continue;
        thumb.preloadedT2.insert(it.path);
        int dist = (i < vs) ? (vs - i) : (i - ve);
        cachePool.EnqueueContainerHeadPages(it.path, true, cfg.thumbPreloadPages,
                                            mm::kPrioThumbNearbyT2 + dist, false, true);
    }
    thumb.lastVisStart = vs;
    thumb.lastVisEnd = ve;
    thumb.lastFocusIdx = focusIdx;
}

void ViewerApp::RecomputeThumbLayout() {
    int vw = renderer.ViewportW();
    float dScale = renderer.DpiScale();
    float topOffset = search.barOpen ? (mm::kThumbSearchBarHeightPx * dScale) : 0.0f;
    int labelH = std::max(34, (int)std::lround(34.0f * dScale));
    int gap = std::max(10, (int)std::lround(10.0f * dScale));
    int sbW = (int)std::lround(mm::kThumbScrollbarWidthPx * dScale);
    int cellMaxW = std::max(48, (int)std::lround((float)cfg.thumbWidth * dScale));
    int cellMaxH = std::max(48, (int)std::lround((float)cfg.thumbHeight * dScale));
    thumb.layout = mm::ComputeThumbGridLayout(
        vw, cfg.thumbColumn,
        cellMaxW, cellMaxH, labelH, gap, (int)thumb.items.size());
    if (thumb.layout.totalH + topOffset > (float)renderer.ViewportH() + 1.0f && vw > 220) {
        thumb.layout = mm::ComputeThumbGridLayout(
            vw - sbW, cfg.thumbColumn,
            cellMaxW, cellMaxH, labelH, gap, (int)thumb.items.size());
    }
    if (topOffset > 0.0f) {
        for (auto& c : thumb.layout.cells) {
            c.cellY += topOffset;
            c.imgBoxY += topOffset;
            c.labelY += topOffset;
        }
        thumb.layout.totalH += topOffset;
    }
    ClampThumbScroll();
}

void ViewerApp::ClampThumbScroll() {
    double maxY = std::max(0.0, (double)thumb.layout.totalH - (double)renderer.ViewportH());
    thumb.scrollY = std::clamp(thumb.scrollY, 0.0, maxY);
}

void ViewerApp::GetVisibleThumbRange(int& visStart, int& visEnd) const {
    visStart = 0;
    visEnd = 0;
    if (thumb.layout.cells.empty()) return;
    float top = (float)thumb.scrollY;
    float bot = top + (float)renderer.ViewportH();
    bool found = false;
    for (const auto& c : thumb.layout.cells) {
        if (c.cellY + c.cellH >= top && c.cellY <= bot) {
            if (!found) { visStart = c.index; found = true; }
            visEnd = c.index;
        }
    }
    if (!found) {
        visStart = std::clamp(thumb.selected, 0, (int)thumb.layout.cells.size() - 1);
        visEnd = std::min((int)thumb.layout.cells.size() - 1, visStart + std::max(1, thumb.layout.cols * 2));
    }
}

void ViewerApp::EnsureThumbSelectedVisible(bool smooth) {
    int anchor = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;
    if (anchor < 0 || anchor >= (int)thumb.layout.cells.size()) return;
    const auto& c = thumb.layout.cells[anchor];
    double vh = (double)std::max(1, renderer.ViewportH());
    double maxY = std::max(0.0, (double)thumb.layout.totalH - vh);

    double baseY = (smooth && cfg.thSmoothScroll != 0) ? (thumb.scrollY + thumb.scroller.RemainingY()) : thumb.scrollY;
    double topPad = search.barOpen ? (double)(mm::kThumbSearchBarHeightPx * renderer.DpiScale()) + 4.0 : 4.0;
    double targetY = baseY;
    if (c.cellY - topPad < baseY) {
        targetY = (double)c.cellY - topPad;
    } else if (c.cellY + c.cellH + 10.0 > baseY + vh) {
        targetY = (double)c.cellY + (double)c.cellH + 10.0 - vh;
    }
    targetY = std::clamp(targetY, 0.0, maxY);

    if (std::fabs(targetY - baseY) < 0.5) return;
    if (smooth && cfg.thSmoothScroll != 0) {
        thumb.scroller.AddDelta(0.0, targetY - baseY, mm::GetMonotonicTimeSec());
    } else {
        thumb.scroller.Cancel();
        thumb.scrollY = targetY;
        ClampThumbScroll();
    }
}

void ViewerApp::SyncThumbSelectionFlags() {
    for (size_t i = 0; i < thumb.cells.size(); i++) {
        thumb.cells[i].selected = ((int)i == thumb.selected);
        thumb.cells[i].lastVisited = ((int)i == thumb.lastVisited);
    }
}

void ViewerApp::SelectThumbIndex(int idx, bool ensureVisible, bool smooth) {
    if (thumb.items.empty()) return;
    thumb.selected = std::clamp(idx, 0, (int)thumb.items.size() - 1);
    SyncThumbSelectionFlags();
    if (ensureVisible) EnsureThumbSelectedVisible(smooth);
    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    thumbPool.Reprioritize(thumb.viewGen, vs, ve);
    ScheduleThumbArchivePreloads();
    UpdateWindowTitle();
    dirty = true;
}

void ViewerApp::SaveCurrentThumbScroll() {
    if (viewMode == AppViewMode::FolderThumbs && !thumb.favoritesView && !thumb.folderPath.empty()) {
        thumb.savedScrollY[mm::app::NormalizeFolderKey(thumb.folderPath)] = thumb.scrollY;
    }
}

void ViewerApp::SwitchActiveCacheFolder(const std::wstring& folderPath) {
    using namespace mm::app;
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
        if (!thumb.folderPath.empty() && !IsSameOrAncestorKey(NormalizeFolderKey(thumb.folderPath), nextNorm)) {
            thumb.cells.clear();
            thumb.items.clear();
            thumb.preloadedT1.clear();
            thumb.preloadedT2.clear();
            thumb.lastVisStart = thumb.lastVisEnd = thumb.lastFocusIdx = -1;
        }
        mm::LogFmt(mm::LogLevel::Info, "Switched active cache folder -> '%s' (sub=%d)",
                   mm::WideToUtf8(nextNorm).c_str(), enteringSubfolder ? 1 : 0);
    }
    activeCacheFolder = std::move(nextNorm);
}

// 2. Thumbnail View Transitions, Navigation & Refresh
void ViewerApp::EnterFolderThumbs(const std::wstring& folderPath, const std::wstring& selectChildPath) {
    using namespace mm::app;
    if (folderPath.empty()) return;
    EnsureThumbStoreOpen();
    EnsureArchiveInitialized();
    SaveCurrentThumbScroll();
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumb.containerView = false;
    thumb.favoritesView = false;
    SetLensActive(false);
    if (thumb.enteredFromFavorites) {
        std::wstring nextNorm = NormalizeFolderKey(folderPath);
        bool withinFavRoot = IsSameOrAncestorKey(thumb.favoriteReturnRootNorm, nextNorm) ||
                             (thumb.favoriteReturnRootNorm.size() == 3 && thumb.favoriteReturnRootNorm[2] == L'\\' &&
                              nextNorm.size() >= 3 && nextNorm.compare(0, 3, thumb.favoriteReturnRootNorm) == 0);
        if (!withinFavRoot) {
            thumb.enteredFromFavorites = false;
            thumb.favoriteReturnRootNorm.clear();
        }
    }
    ClearHeldFrame();
    thumb.scrollBarHover = false;
    thumb.scrollBarDrag = false;
    CancelAllScrolls();
    thumb.scroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
    renderer.ClearThumbTextures();
    thumbPool.CancelAll();
    cachePool.BumpImageGen();
    cachePool.BumpThumbPreloadGen();
    cachePool.CancelParentWarm();
    SwitchActiveCacheFolder(folderPath);
    thumb.preloadedT1.clear();
    thumb.preloadedT2.clear();
    thumb.lastVisStart = thumb.lastVisEnd = thumb.lastFocusIdx = -1;
    {
        std::lock_guard<std::mutex> lock(thumb.resMtx);
        thumb.completed.clear();
    }

    thumb.folderPath = TrimTrailingSlashesW(folderPath);
    viewMode = AppViewMode::FolderThumbs;
    thumb.items = mm::ListFolderThumbItems(thumb.folderPath, std::max(cfg.thumbWidth, cfg.thumbHeight));
    thumb.cells.clear();
    thumb.cells.reserve(thumb.items.size());
    thumb.selected = -1;
    thumb.lastVisited = -1;
    std::wstring selTarget = TrimTrailingSlashesW(selectChildPath);
    for (size_t i = 0; i < thumb.items.size(); i++) {
        mm::ThumbCellInput ci;
        ci.thumbKey = ((uint64_t)(i + 1) << 32) | 1ULL;
        ci.label = thumb.items[i].name;
        ci.badge = thumb.items[i].badge;
        ci.isFolder = (thumb.items[i].kind == mm::ThumbItemKind::Folder);
        ci.isArchive = (thumb.items[i].kind == mm::ThumbItemKind::Archive);
        if (!selTarget.empty() && _wcsicmp(TrimTrailingSlashesW(thumb.items[i].path).c_str(), selTarget.c_str()) == 0) {
            thumb.lastVisited = (int)i; // Crisp white outline on backed-out archive/folder
        }
        thumb.cells.push_back(std::move(ci));
    }
    thumb.hits = 0;
    thumb.misses = 0;
    thumb.enterTimeSec = mm::GetMonotonicTimeSec();
    diag.smokeThumbsLogged = false;
    RecomputeThumbLayout();
    SyncThumbSelectionFlags();
    auto sit = thumb.savedScrollY.find(NormalizeFolderKey(thumb.folderPath));
    if (sit != thumb.savedScrollY.end()) {
        thumb.scrollY = sit->second;
        ClampThumbScroll();
    } else {
        thumb.scrollY = 0.0;
    }
    EnsureThumbSelectedVisible(false);

    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve);
    for (size_t i = 0; i < thumb.cells.size(); i++) {
        thumb.cells[i].thumbKey = (thumb.viewGen << 32) | (uint64_t)i;
    }
    // Store immutable unfiltered snapshot for instant, zero-eviction Ctrl+F search!
    search.allItems = thumb.items;
    search.allCells = thumb.cells;
    search.allDirTable.Clear();
    search.allEntries.clear();
    search.allEntries.reserve(search.allItems.size());
    search.filteredMapToAll.resize(search.allItems.size());
    for (size_t i = 0; i < search.allItems.size(); i++) {
        search.allEntries.push_back(mm::MakeCompactSearchEntry((int)i, -1, search.allItems[i].name));
        search.filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    ScheduleThumbArchivePreloads();
    QueueImeReadingsForBaseItems(search.imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    if (thumb.items.empty()) {
        FlashOsd(L"Empty folder: " + GetLeafNameW(thumb.folderPath), 2.5);
    }
    mm::LogFmt(mm::LogLevel::Info, "Entered FolderThumbs '%s' items=%zu sel=%d vis=[%d..%d]",
               mm::WideToUtf8(thumb.folderPath).c_str(), thumb.items.size(), thumb.selected, vs, ve);
    UpdateWindowTitle();
    dirty = true;
}

void ViewerApp::EnterFavoritesThumbs(const std::wstring& selectPath) {
    using namespace mm::app;
    EnsureThumbStoreOpen();
    EnsureArchiveInitialized();
    SaveCurrentThumbScroll();
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumb.containerView = false;
    thumb.favoritesView = true;
    SetLensActive(false);
    thumb.enteredFromFavorites = false;
    thumb.favoriteReturnRootNorm.clear();
    thumb.favReturnValid = false;
    thumb.favReturnContainer = false;
    thumb.favReturnFolder.clear();
    thumb.favReturnImagePath.clear();
    ClearHeldFrame();
    thumb.scrollBarHover = false;
    thumb.scrollBarDrag = false;
    CancelAllScrolls();
    thumb.scroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
    renderer.ClearThumbTextures();
    thumbPool.CancelAll();
    cachePool.BumpImageGen();
    cachePool.BumpThumbPreloadGen();
    cachePool.CancelParentWarm();
    thumb.preloadedT1.clear();
    thumb.preloadedT2.clear();
    thumb.lastVisStart = thumb.lastVisEnd = thumb.lastFocusIdx = -1;
    {
        std::lock_guard<std::mutex> lock(thumb.resMtx);
        thumb.completed.clear();
    }

    thumb.folderPath.clear();
    viewMode = AppViewMode::FolderThumbs;
    thumb.items.clear();
    thumb.cells.clear();
    thumb.selected = -1;
    thumb.lastVisited = -1;
    std::wstring selNorm = selectPath.empty() ? L"" : NormalizeFolderKey(selectPath);
    int maxDim = std::max(cfg.thumbWidth, cfg.thumbHeight);
    for (const auto& fp : cfg.favoritePaths) {
        mm::ThumbItem it;
        if (!mm::MakeThumbItemForPath(fp, maxDim, it)) continue;
        mm::ThumbCellInput ci;
        ci.label = it.name;
        ci.subLabel = it.relDir;
        ci.badge = it.badge;
        ci.isFolder = (it.kind == mm::ThumbItemKind::Folder);
        ci.isArchive = (it.kind == mm::ThumbItemKind::Archive);
        if (!selNorm.empty() && NormalizeFolderKey(it.path) == selNorm) {
            thumb.lastVisited = (int)thumb.items.size();
        }
        thumb.items.push_back(std::move(it));
        thumb.cells.push_back(std::move(ci));
    }

    thumb.hits = 0;
    thumb.misses = 0;
    thumb.enterTimeSec = mm::GetMonotonicTimeSec();
    diag.smokeThumbsLogged = false;
    RecomputeThumbLayout();
    SyncThumbSelectionFlags();
    thumb.scrollY = 0.0;
    EnsureThumbSelectedVisible(false);

    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve);
    for (size_t i = 0; i < thumb.cells.size(); i++) {
        thumb.cells[i].thumbKey = (thumb.viewGen << 32) | (uint64_t)i;
    }
    search.allItems = thumb.items;
    search.allCells = thumb.cells;
    search.allDirTable.Clear();
    search.allEntries.clear();
    search.allEntries.reserve(search.allItems.size());
    search.filteredMapToAll.resize(search.allItems.size());
    for (size_t i = 0; i < search.allItems.size(); i++) {
        int di = search.allDirTable.Intern(search.allItems[i].relDir);
        search.allEntries.push_back(mm::MakeCompactSearchEntry((int)i, di, search.allItems[i].name));
        search.filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    QueueImeReadingsForBaseItems(search.imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    StartFavoritesIndexLoadAndReconcile();
    if (thumb.items.empty()) {
        FlashOsd(L"No favorites yet \u2014 press X or right-click a folder/zip to add", 3.0);
    }
    SyncMenuChecks();
    UpdateWindowTitle();
    dirty = true;
}

bool ViewerApp::ExitFavoritesToParent() {
    using namespace mm::app;
    if (viewMode != AppViewMode::FolderThumbs || !thumb.favoritesView) return false;
    int idx = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;
    if (idx < 0 || idx >= (int)thumb.items.size()) return false;
    std::wstring disk = TrimTrailingSlashesW(mm::GetOuterDiskFilePath(thumb.items[idx].path));
    if (disk.empty()) return false;
    std::wstring parent = TrimTrailingSlashesW(GetParentDirW(disk));
    if (parent.empty() || _wcsicmp(parent.c_str(), disk.c_str()) == 0) {
        FlashOsd(L"Already at drive root", 1.0);
        return true;
    }
    thumb.enteredFromFavorites = false;
    thumb.favoriteReturnRootNorm.clear();
    EnterFolderThumbs(parent, disk);
    SyncMenuChecks();
    return true;
}

void ViewerApp::EnterContainerThumbs(const std::wstring& outerArchivePath, const std::wstring& selectChildPath) {
    using namespace mm::app;
    if (outerArchivePath.empty()) return;
    EnsureThumbStoreOpen();
    EnsureArchiveInitialized();
    SaveCurrentThumbScroll();
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    auto res = cachePool.GetArchiveIndex(outerArchivePath);
    if (!res || !res->ok) {
        EnterFolderThumbs(GetParentDirW(mm::GetOuterDiskFilePath(outerArchivePath)), outerArchivePath);
        return;
    }
    ClearHeldFrame();
    SetLensActive(false);
    thumb.scrollBarHover = false;
    thumb.scrollBarDrag = false;
    CancelAllScrolls();
    thumb.scroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
    renderer.ClearThumbTextures();
    thumbPool.CancelAll();
    cachePool.BumpImageGen();
    cachePool.BumpThumbPreloadGen();
    cachePool.CancelParentWarm();
    SwitchActiveCacheFolder(GetParentDirW(mm::GetOuterDiskFilePath(outerArchivePath)));
    thumb.preloadedT1.clear();
    thumb.preloadedT2.clear();
    thumb.lastVisStart = thumb.lastVisEnd = thumb.lastFocusIdx = -1;
    {
        std::lock_guard<std::mutex> lock(thumb.resMtx);
        thumb.completed.clear();
    }

    thumb.containerView = true;
    thumb.folderPath = outerArchivePath;
    viewMode = AppViewMode::FolderThumbs;
    thumb.items = mm::ListNestedArchiveThumbItems(outerArchivePath, *res, std::max(cfg.thumbWidth, cfg.thumbHeight));
    thumb.cells.clear();
    thumb.cells.reserve(thumb.items.size());
    thumb.selected = -1;
    thumb.lastVisited = -1;
    for (size_t i = 0; i < thumb.items.size(); i++) {
        mm::ThumbCellInput ci;
        ci.thumbKey = ((uint64_t)(i + 1) << 32) | 1ULL;
        ci.label = thumb.items[i].name;
        ci.badge = thumb.items[i].badge;
        ci.isArchive = (thumb.items[i].kind == mm::ThumbItemKind::Archive);
        if (!selectChildPath.empty() && _wcsicmp(thumb.items[i].path.c_str(), selectChildPath.c_str()) == 0) {
            thumb.lastVisited = (int)i;
        }
        thumb.cells.push_back(std::move(ci));
    }
    thumb.hits = 0;
    thumb.misses = 0;
    thumb.enterTimeSec = mm::GetMonotonicTimeSec();
    diag.smokeThumbsLogged = false;
    RecomputeThumbLayout();
    SyncThumbSelectionFlags();
    auto sit = thumb.savedScrollY.find(NormalizeFolderKey(thumb.folderPath));
    thumb.scrollY = (sit != thumb.savedScrollY.end()) ? sit->second : 0.0;
    ClampThumbScroll();
    EnsureThumbSelectedVisible(false);

    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve);
    for (size_t i = 0; i < thumb.cells.size(); i++) {
        thumb.cells[i].thumbKey = (thumb.viewGen << 32) | (uint64_t)i;
    }
    search.allItems = thumb.items;
    search.allCells = thumb.cells;
    search.allDirTable.Clear();
    search.allEntries.clear();
    search.allEntries.reserve(search.allItems.size());
    search.filteredMapToAll.resize(search.allItems.size());
    for (size_t i = 0; i < search.allItems.size(); i++) {
        search.allEntries.push_back(mm::MakeCompactSearchEntry((int)i, -1, search.allItems[i].name));
        search.filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    QueueImeReadingsForBaseItems(search.imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    UpdateWindowTitle();
    dirty = true;
}

void ViewerApp::EnterArchiveThumbs() {
    if (doc.pages.empty()) return;
    EnsureThumbStoreOpen();
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumb.containerView = false;
    thumb.favoritesView = false;
    SetLensActive(false);
    ClearHeldFrame();
    thumb.scrollBarHover = false;
    thumb.scrollBarDrag = false;
    CancelAllScrolls();
    thumb.scroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
    renderer.ClearThumbTextures();
    thumbPool.CancelAll();
    cachePool.BumpThumbPreloadGen();
    thumb.preloadedT1.clear();
    thumb.preloadedT2.clear();
    thumb.lastVisStart = thumb.lastVisEnd = thumb.lastFocusIdx = -1;
    {
        std::lock_guard<std::mutex> lock(thumb.resMtx);
        thumb.completed.clear();
    }
    viewMode = AppViewMode::ArchiveThumbs;
    thumb.items = mm::ListArchivePageThumbItems(
        doc.sourcePath, doc.isArchive, doc.arcEntries, doc.filePaths,
        std::max(cfg.thumbWidth, cfg.thumbHeight));
    thumb.cells.clear();
    thumb.cells.reserve(thumb.items.size());
    std::vector<bool> skip(thumb.items.size(), false);
    thumb.selected = -1;
    thumb.lastVisited = std::clamp(currentPage, 0, std::max(0, (int)thumb.items.size() - 1));

    for (size_t i = 0; i < thumb.items.size(); i++) {
        mm::ThumbCellInput ci;
        ci.label = thumb.items[i].name;
        thumb.cells.push_back(std::move(ci));
    }
    thumb.hits = 0;
    thumb.misses = 0;
    thumb.enterTimeSec = mm::GetMonotonicTimeSec();
    RecomputeThumbLayout();
    SyncThumbSelectionFlags();
    thumb.scrollY = 0.0;
    EnsureThumbSelectedVisible(false);

    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    for (size_t i = 0; i < thumb.items.size(); i++) {
        if (i < doc.pages.size() && doc.pages[i].frame && !doc.pages[i].frame->bgra.empty()) {
            if ((int)i >= vs && (int)i <= ve) {
                // Synchronously downsample only visible first-screen pages for 0 ms initial render.
                auto small = mm::DownsampleBgraForThumb(*doc.pages[i].frame, cfg.thumbWidth, cfg.thumbHeight);
                uint8_t rot = doc.pages[i].rotation & 3u;
                if (rot == 1) mm::ApplyExifOrientationBGRA(small, 6);
                else if (rot == 2) mm::ApplyExifOrientationBGRA(small, 3);
                else if (rot == 3) mm::ApplyExifOrientationBGRA(small, 8);
                thumb.cells[i].frame = std::make_shared<mm::DecodedFrame>(std::move(small));
                skip[i] = true;
            } else {
                // Off-screen decoded pages downsample in parallel on ThumbLoaderPool without touching disk/7z.dll.
                thumb.items[i].preDecodedFrame = doc.pages[i].frame;
                thumb.items[i].rotation = doc.pages[i].rotation & 3u;
            }
        }
    }
    thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
    for (auto& it : thumb.items) {
        it.preDecodedFrame.reset();
    }
    for (size_t i = 0; i < thumb.cells.size(); i++) {
        thumb.cells[i].thumbKey = (thumb.viewGen << 32) | (uint64_t)i;
    }
    search.allItems = thumb.items;
    search.allCells = thumb.cells;
    search.allDirTable.Clear();
    search.allEntries.clear();
    search.allEntries.reserve(search.allItems.size());
    search.filteredMapToAll.resize(search.allItems.size());
    for (size_t i = 0; i < search.allItems.size(); i++) {
        search.allEntries.push_back(mm::MakeCompactSearchEntry((int)i, -1, search.allItems[i].name));
        search.filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    QueueImeReadingsForBaseItems(search.imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    UpdateWindowTitle();
    dirty = true;
}

void ViewerApp::ReturnToImageView(int pageIdx) {
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumb.containerView = false;
    thumb.scrollBarHover = false;
    thumb.scrollBarDrag = false;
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

void ViewerApp::OpenSelectedThumbItem() {
    if (thumb.items.empty() || thumb.selected < 0 || thumb.selected >= (int)thumb.items.size()) return;
    SaveCurrentThumbScroll();
    mm::ThumbItem it = thumb.items[thumb.selected];
    bool wasContainerView = thumb.containerView;
    bool wasFavoritesView = thumb.favoritesView;
    CloseSearchBar(false);
    if (wasFavoritesView) {
        // OpenPath opens a loose image's parent folder as doc.sourcePath, so anchor return root there.
        std::wstring retRoot = (it.kind == mm::ThumbItemKind::LooseImage)
            ? mm::app::GetParentDirW(it.path)
            : it.path;
        std::wstring favRoot = FindHighestFavoriteRootNorm(retRoot);
        if (favRoot.empty()) favRoot = mm::app::NormalizeFolderKey(retRoot);
        thumb.enteredFromFavorites = true;
        thumb.favoriteReturnRootNorm = std::move(favRoot);
    }
    if (viewMode == AppViewMode::ArchiveThumbs) {
        ReturnToImageView(it.pageIndex >= 0 ? it.pageIndex : thumb.selected);
        return;
    }
    if (wasContainerView && it.kind == mm::ThumbItemKind::ArchivePage) {
        if (OpenPath(it.path, false)) {
            currentPage = std::clamp(it.pageIndex, 0, std::max(0, (int)doc.pages.size() - 1));
            AnchorPageScroll();
            ClampScroll();
            SchedulePrefetch();
            UpdateWindowTitle();
            dirty = true;
        }
        return;
    }
    if (it.kind == mm::ThumbItemKind::Folder) {
        EnterFolderThumbs(it.path, L"");
    } else {
        if (OpenPath(it.path, false)) SchedulePrefetch();
    }
}

void ViewerApp::HandleBackspace() {
    using namespace mm::app;
    if (viewMode == AppViewMode::ImageView || viewMode == AppViewMode::ArchiveThumbs) {
        if (doc.sourcePath.empty()) return;
        if (!doc.outerContainerPath.empty()) {
            EnterContainerThumbs(doc.outerContainerPath, doc.sourcePath);
            return;
        }
        if (thumb.enteredFromFavorites && NormalizeFolderKey(doc.sourcePath) == thumb.favoriteReturnRootNorm) {
            EnterFavoritesThumbs(doc.sourcePath);
            return;
        }
        std::wstring cur = TrimTrailingSlashesW(doc.sourcePath);
        std::wstring parent = GetParentDirW(cur);
        EnterFolderThumbs(parent, cur);
    } else if (viewMode == AppViewMode::FolderThumbs) {
        if (thumb.favoritesView) {
            if (!ExitFavoritesToParent()) {
                FlashOsd(L"Already in Favorites", 1.0);
            }
            return;
        }
        if (thumb.enteredFromFavorites && NormalizeFolderKey(thumb.folderPath) == thumb.favoriteReturnRootNorm) {
            EnterFavoritesThumbs(thumb.folderPath);
            return;
        }
        if (thumb.containerView) {
            std::wstring cur = thumb.folderPath;
            if (mm::IsVirtualArchivePathW(cur)) {
                EnterContainerThumbs(mm::GetVirtualOuterPath(cur), cur);
            } else {
                EnterFolderThumbs(GetParentDirW(cur), cur);
            }
            return;
        }
        std::wstring cur = TrimTrailingSlashesW(thumb.folderPath);
        std::wstring parent = TrimTrailingSlashesW(GetParentDirW(cur));
        if (_wcsicmp(parent.c_str(), cur.c_str()) == 0) {
            FlashOsd(L"Already at drive root", 1.0);
            return;
        }
        EnterFolderThumbs(parent, cur);
    }
}

bool ViewerApp::HopSiblingFolderInThumbs(int delta) {
    using namespace mm::app;
    if (viewMode != AppViewMode::FolderThumbs || thumb.containerView || thumb.favoritesView || thumb.folderPath.empty() || delta == 0) return false;
    std::wstring cur = TrimTrailingSlashesW(thumb.folderPath);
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
            ReconcileFavoritesAnchorOnHop(target);
            EnterFolderThumbs(target, L"");
            if (!thumb.items.empty()) FlashOsd(GetLeafNameW(target), 1.3);
            mm::LogFmt(mm::LogLevel::Info, "Thumb Shift-hop (%d) -> DIR '%s'", step, mm::WideToUtf8(target).c_str());
            return true;
        }
        tries++;
        if (OpenPath(target, false, false)) {
            ReconcileFavoritesAnchorOnHop(doc.sourcePath);
            SchedulePrefetch();
            mm::LogFmt(mm::LogLevel::Info, "Thumb Shift-hop (%d) -> ARC '%s'", step, mm::WideToUtf8(target).c_str());
            return true;
        }
    }
    FlashOsd(step > 0 ? L"Last folder/archive" : L"First folder/archive", 1.0);
    return false;
}

void ViewerApp::HandleF5() {
    if (viewMode == AppViewMode::ImageView) {
        EnterArchiveThumbs();
    } else if (viewMode == AppViewMode::ArchiveThumbs) {
        ReturnToImageView(thumb.selected >= 0 ? thumb.selected : std::max(0, thumb.lastVisited));
    } else {
        std::wstring keepPath = (thumb.selected >= 0 && thumb.selected < (int)thumb.items.size())
                                    ? thumb.items[thumb.selected].path : L"";
        if (thumb.favoritesView) EnterFavoritesThumbs(keepPath);
        else if (thumb.containerView) EnterContainerThumbs(thumb.folderPath, keepPath);
        else EnterFolderThumbs(thumb.folderPath, keepPath);
    }
}

void ViewerApp::DrainCompletedThumbs() {
    std::deque<ThumbResultMsg> local;
    {
        std::lock_guard<std::mutex> lock(thumb.resMtx);
        local.swap(thumb.completed);
    }
    if (local.empty()) return;

    for (auto& m : local) {
        if (m.gen != thumb.viewGen || m.index < 0 || m.index >= (int)thumb.cells.size()) continue;
        // Mirror decoded cover into the immutable search backing store so clearing Ctrl+F stays instant!
        if (m.index < (int)search.filteredMapToAll.size()) {
            int mapped = search.filteredMapToAll[m.index];
            if (mapped >= 0 && mapped < (int)search.allCells.size()) {
                search.allCells[mapped].frame = m.frame;
            } else if (mapped <= -2) {
                int ci = -(mapped + 2);
                if (ci >= 0 && ci < (int)search.crawledSubItems.size()) {
                    search.crawledSubFrameCache[ci] = m.frame;
                    auto lit = std::find(search.crawledSubFrameLru.begin(), search.crawledSubFrameLru.end(), ci);
                    if (lit != search.crawledSubFrameLru.end()) search.crawledSubFrameLru.erase(lit);
                    search.crawledSubFrameLru.push_back(ci);
                    while (search.crawledSubFrameLru.size() > 300) {
                        int oldCi = search.crawledSubFrameLru.front();
                        search.crawledSubFrameLru.pop_front();
                        search.crawledSubFrameCache.erase(oldCi);
                    }
                }
            }
        }
        thumb.cells[m.index].frame = std::move(m.frame);
        if (m.cacheHit) thumb.hits++;
        else thumb.misses++;
        dirty = true;
    }
    if (viewMode != AppViewMode::ImageView && !diag.smokeThumbsLogged) {
        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        int visTotal = (ve >= vs && !thumb.cells.empty()) ? (ve - vs + 1) : 0;
        int visLoaded = 0;
        for (int i = vs; i <= ve && i < (int)thumb.cells.size(); i++) {
            if (thumb.cells[i].frame) visLoaded++;
        }
        if (visTotal > 0 && visLoaded == visTotal) {
            double ms = (mm::GetMonotonicTimeSec() - thumb.enterTimeSec) * 1000.0;
            mm::LogFmt(mm::LogLevel::Info,
                       "THUMB_FIRST_SCREEN vis=%d/%d hits=%d misses=%d elapsed_ms=%.1f",
                       visLoaded, visTotal, thumb.hits, thumb.misses, ms);
            diag.smokeThumbsLogged = true;
        }
    }
}

// 3. Cross-Drive Favorites Management
bool ViewerApp::IsFavoritePath(const std::wstring& path) const {
    if (path.empty()) return false;
    std::wstring key = mm::app::NormalizeFolderKey(path);
    for (const auto& f : cfg.favoritePaths) {
        if (mm::app::NormalizeFolderKey(f) == key) return true;
    }
    return false;
}

std::wstring ViewerApp::FindHighestFavoriteRootNorm(const std::wstring& path) const {
    if (path.empty()) return {};
    std::wstring diskPath = mm::GetOuterDiskFilePath(path);
    std::wstring key = mm::app::NormalizeFolderKey(diskPath);
    if (key.empty()) return {};
    std::wstring best;
    for (const auto& f : cfg.favoritePaths) {
        std::wstring fKey = mm::app::NormalizeFolderKey(f);
        if (fKey.empty()) continue;
        bool match = mm::app::IsSameOrAncestorKey(fKey, key) ||
                     (fKey.size() == 3 && fKey[2] == L'\\' &&
                      key.size() >= 3 && key.compare(0, 3, fKey) == 0);
        if (match && (best.empty() || fKey.size() < best.size())) {
            best = std::move(fKey);
        }
    }
    return best;
}

void ViewerApp::ReconcileFavoritesAnchorOnHop(const std::wstring& path) {
    if (!thumb.enteredFromFavorites) return;
    std::wstring nextRoot = FindHighestFavoriteRootNorm(path);
    if (!nextRoot.empty()) {
        thumb.favoriteReturnRootNorm = std::move(nextRoot);
    } else {
        thumb.enteredFromFavorites = false;
        thumb.favoriteReturnRootNorm.clear();
    }
}

bool ViewerApp::IsPathInsideFavorites(const std::wstring& path) const {
    return !FindHighestFavoriteRootNorm(path).empty();
}

void ViewerApp::ToggleFavoritePath(const std::wstring& rawPath) {
    std::wstring path = mm::app::TrimTrailingSlashesW(rawPath);
    if (path.empty()) return;
    std::wstring key = mm::app::NormalizeFolderKey(path);
    bool removed = false;
    for (auto it = cfg.favoritePaths.begin(); it != cfg.favoritePaths.end(); ++it) {
        if (mm::app::NormalizeFolderKey(*it) == key) {
            cfg.favoritePaths.erase(it);
            removed = true;
            break;
        }
    }
    if (!removed) cfg.favoritePaths.push_back(path);
    if (removed) {
        EnsureThumbStoreOpen();
        thumbStore.DeleteFavoritesRoot(path);
    }
    if (!diag.smokeTest) mm::SaveConfigIni(configPath, cfg);
    SyncMenuChecks();
    FlashOsd((removed ? L"Removed from Favorites: " : L"Added to Favorites: ") + mm::app::GetLeafNameW(path), 1.8);
    if (viewMode == AppViewMode::FolderThumbs && thumb.favoritesView) {
        EnterFavoritesThumbs();
    }
}

void ViewerApp::ToggleFavoriteCurrent() {
    std::wstring target;
    if (viewMode == AppViewMode::FolderThumbs) {
        if (thumb.selected >= 0 && thumb.selected < (int)thumb.items.size()) {
            if (thumb.items[thumb.selected].kind == mm::ThumbItemKind::LooseImage) {
                FlashOsd(L"Only folders and archives can be favorited", 1.5);
                return;
            }
            target = thumb.items[thumb.selected].path;
        } else if (!thumb.favoritesView && !thumb.containerView) {
            target = thumb.folderPath;
        } else if (thumb.containerView) {
            target = thumb.folderPath;
        }
    } else if (!doc.sourcePath.empty()) {
        target = doc.sourcePath;
    }
    if (!target.empty()) ToggleFavoritePath(target);
}

