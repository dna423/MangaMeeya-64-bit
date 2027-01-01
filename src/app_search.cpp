#include "app_state.h"
#include "app_navigation.h"
#include "logger.h"
#include "path_sort.h"
#include "shell_os.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// 1. Search Bar Win32 Subclass & Lifecycle
namespace {

LRESULT CALLBACK SearchEditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<ViewerApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!app || !app->search.origEditProc) return DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_KEYDOWN) {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (wp == VK_ESCAPE) {
            app->CloseSearchBar(true);
            return 0;
        }
        if (wp == VK_RETURN || wp == VK_DOWN) {
            SetFocus(app->hwnd);
            if (!app->thumb.items.empty() && app->thumb.selected < 0) {
                app->SelectThumbIndex(0, true, false);
            }
            return 0;
        }
        if (ctrl && (wp == 'F' || wp == 'A')) {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
    } else if (msg == WM_CHAR && (wp == VK_ESCAPE || wp == VK_RETURN)) {
        return 0; // Suppress Win32 single-line EDIT beep on Esc/Enter
    }
    return CallWindowProcW(app->search.origEditProc, hwnd, msg, wp, lp);
}

} // namespace

bool ViewerApp::IsSearchActive() const {
    return search.barOpen && !search.query.empty();
}

void ViewerApp::RecreateSearchEditFont() {
    int fontH = -mm::ScalePxForDpi(14, ui.dpi);
    HFONT newFont = CreateFontW(fontH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    if (!newFont) return;
    if (search.editHwnd) {
        SendMessageW(search.editHwnd, WM_SETFONT, (WPARAM)newFont, TRUE);
    }
    if (search.editFont) DeleteObject(search.editFont);
    search.editFont = newFont;
}

void ViewerApp::LayoutSearchEditControl() {
    if (!search.editHwnd) return;
    if (!search.barOpen || viewMode == AppViewMode::ImageView) {
        ShowWindow(search.editHwnd, SW_HIDE);
        return;
    }
    auto r = mm::ComputeThumbSearchBarRects(renderer.ViewportW(), renderer.DpiScale());
    MoveWindow(search.editHwnd, (int)r.inputX, (int)r.inputY,
               std::max(40, (int)r.inputW), std::max(18, (int)r.inputH), TRUE);
    ShowWindow(search.editHwnd, SW_SHOW);
}

void ViewerApp::OpenSearchBar() {
    if (viewMode == AppViewMode::ImageView) return;
    if (!search.editHwnd) {
        search.editBrush = CreateSolidBrush(RGB(36, 41, 51));
        RecreateSearchEditFont();
        search.editHwnd = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | ES_AUTOHSCROLL | ES_LEFT,
            16, 8, 300, 22,
            hwnd, (HMENU)(UINT_PTR)IDC_THUMB_SEARCH_EDIT,
            GetModuleHandleW(nullptr), nullptr);
        if (search.editHwnd) {
            if (search.editFont) SendMessageW(search.editHwnd, WM_SETFONT, (WPARAM)search.editFont, TRUE);
            SendMessageW(search.editHwnd, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(2, 2));
            SetWindowLongPtrW(search.editHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            search.origEditProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(search.editHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(SearchEditSubclassProc)));
        }
    }
    bool wasOpen = search.barOpen;
    search.barOpen = true;
    search.subfolders = (cfg.thumbSearchSubfolders != 0);
    if (!wasOpen) {
        SaveCurrentThumbScroll();
        RecomputeThumbLayout();
    }
    LayoutSearchEditControl();
    if (search.editHwnd) {
        SetFocus(search.editHwnd);
        SendMessageW(search.editHwnd, EM_SETSEL, 0, -1);
    }
    if (thumb.favoritesView) {
        if (!search.crawlStarted) {
            StartFavoritesIndexLoadAndReconcile();
        }
        if (search.favIndexReady.load(std::memory_order_acquire)) {
            DrainFavoritesIndexSnapshot();
        }
    } else if (search.subfolders && viewMode == AppViewMode::FolderThumbs && !thumb.containerView && !search.crawlStarted) {
        StartRecursiveSearchCrawl();
    }
    dirty = true;
}

void ViewerApp::CloseSearchBar(bool restoreFocus) {
    bool wasOpen = search.barOpen;
    bool hadQuery = !search.query.empty();
    search.barOpen = false;
    search.clearHover = false;
    search.subHover = false;
    search.query.clear();
    if (search.editHwnd) {
        SetWindowTextW(search.editHwnd, L"");
        ShowWindow(search.editHwnd, SW_HIDE);
        if (restoreFocus && hwnd) SetFocus(hwnd);
    }
    if (hadQuery && viewMode != AppViewMode::ImageView) {
        thumb.items = search.allItems;
        thumb.cells = search.allCells;
        search.filteredMapToAll.resize(search.allItems.size());
        for (size_t i = 0; i < search.allItems.size(); i++) search.filteredMapToAll[i] = (int)i;
        thumb.selected = -1;
        SyncThumbSelectionFlags();
    }
    if (wasOpen) {
        RecomputeThumbLayout();
        if (viewMode == AppViewMode::FolderThumbs && !thumb.folderPath.empty()) {
            auto sit = thumb.savedScrollY.find(mm::app::NormalizeFolderKey(thumb.folderPath));
            if (sit != thumb.savedScrollY.end()) {
                thumb.scrollY = sit->second;
                ClampThumbScroll();
            }
        }
        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        std::vector<bool> skip(thumb.cells.size(), false);
        for (size_t i = 0; i < thumb.cells.size(); i++) skip[i] = (thumb.cells[i].frame != nullptr);
        thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
        if (hadQuery && viewMode == AppViewMode::FolderThumbs) ScheduleThumbArchivePreloads();
        dirty = true;
    }
}

void ViewerApp::ClearSearchQuery() {
    if (!search.editHwnd) return;
    SetWindowTextW(search.editHwnd, L"");
    SetFocus(search.editHwnd);
}

void ViewerApp::ToggleSearchSubfolders() {
    search.subfolders = !search.subfolders;
    cfg.thumbSearchSubfolders = search.subfolders ? 1 : 0;
    if (search.subfolders && viewMode == AppViewMode::FolderThumbs && !thumb.containerView && !search.crawlStarted) {
        StartRecursiveSearchCrawl();
    }
    ApplySearchFilter(true);
    if (search.editHwnd) SetFocus(search.editHwnd);
}

// 2. Background Recursive Crawl & Persistent Favorites SQLite Index
void ViewerApp::CancelRecursiveSearchCrawl() {
    search.crawlGen.fetch_add(1, std::memory_order_acq_rel);
    if (search.crawlThread.joinable()) search.crawlThread.join();
    {
        std::lock_guard<std::mutex> lock(search.crawlMtx);
        search.crawlPendingBatch.clear();
        search.crawlPendingDeletePaths.clear();
    }
    {
        std::lock_guard<std::mutex> lock(search.favSnapMtx);
        search.pendingFavSnapshot.reset();
    }
    search.favIndexReady.store(false, std::memory_order_release);
    search.crawlRootFolder.clear();
    search.crawlStarted = false;
    search.crawlComplete = false;
    search.crawledSubItems.clear();
    search.crawledDirTable.Clear();
    search.crawledSubEntries.clear();
    search.crawledTombstoneCount = 0;
    search.sessionDeletedPaths.clear();
    search.crawledSubFrameCache.clear();
    search.crawledSubFrameLru.clear();
}

void ViewerApp::StartFavoritesIndexLoadAndReconcile() {
    if (viewMode != AppViewMode::FolderThumbs || !thumb.favoritesView) return;
    CancelRecursiveSearchCrawl();
    search.crawlRootFolder = L"::FAVORITES::";
    search.crawlStarted = true;
    search.crawlComplete = false;
    search.favIndexReady.store(false, std::memory_order_release);

    std::vector<std::wstring> roots;
    for (const auto& fp : cfg.favoritePaths) {
        if (mm::app::IsDirectoryW(fp)) roots.push_back(mm::app::TrimTrailingSlashesW(fp));
    }
    if (roots.empty()) {
        search.favIndexReady.store(true, std::memory_order_release);
        search.crawlComplete = true;
        return;
    }

    uint64_t gen = search.crawlGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    int maxDim = std::max(cfg.thumbWidth, cfg.thumbHeight);
    search.crawlThread = std::thread([this, roots, maxDim, gen]() {
        auto cancelled = [&]() {
            return search.crawlGen.load(std::memory_order_acquire) != gen;
        };
        double t0 = mm::GetMonotonicTimeSec();
        EnsureThumbStoreOpen();

        // Phase A: Load cached MS-IME readings + persisted favorites_index rows off the UI thread.
        auto imePairs = thumbStore.LoadAllImeReadings();
        std::unordered_map<std::wstring, std::wstring> imeMap;
        imeMap.reserve(imePairs.size() + 64);
        for (const auto& kv : imePairs) imeMap[kv.first] = kv.second;
        if (!imePairs.empty()) {
            search.imeWorker.SeedCache(imePairs);
            search.imeCacheSeeded.store(true, std::memory_order_release);
        }

        auto existingRows = thumbStore.LoadFavoritesIndex(roots);
        if (cancelled()) {
            search.favIndexReady.store(true, std::memory_order_release);
            return;
        }

        auto snap = std::make_unique<SearchState::FavIndexSnapshot>();
        snap->gen = gen;
        snap->items.reserve(existingRows.size());
        snap->entries.reserve(existingRows.size());

        std::vector<std::wstring> rootKeys;
        rootKeys.reserve(roots.size());
        std::unordered_map<std::wstring, size_t> rootIdxByKey;
        for (size_t i = 0; i < roots.size(); i++) {
            std::wstring rk = mm::app::NormalizeFolderKey(roots[i]);
            rootKeys.push_back(rk);
            rootIdxByKey[rk] = i;
        }
        std::vector<std::vector<mm::FavIndexRow>> existingByRoot(roots.size());

        for (size_t i = 0; i < existingRows.size(); i++) {
            if ((i & 4095u) == 0 && cancelled()) {
                search.favIndexReady.store(true, std::memory_order_release);
                return;
            }
            const auto& r = existingRows[i];
            int subIdx = (int)snap->items.size();
            size_t prevDirCount = snap->dirTable.dirs.size();
            int dirIdx = snap->dirTable.Intern(r.relDir);
            if (dirIdx >= 0 && snap->dirTable.dirs.size() > prevDirCount) {
                auto dit = imeMap.find(r.relDir);
                if (dit != imeMap.end()) {
                    snap->dirTable.SetReading(dirIdx, dit->second);
                } else if (mm::ContainsKanjiW(r.relDir)) {
                    snap->imeReqs.push_back({ dirIdx, {}, r.relDir, true });
                }
            }

            mm::CompactSearchEntry ce = mm::MakeCompactSearchEntry(-(subIdx + 2), dirIdx, r.name);
            auto nit = imeMap.find(r.name);
            if (nit != imeMap.end()) {
                mm::SetCompactSearchEntryReading(ce, nit->second);
            } else if (mm::ContainsKanjiW(r.name)) {
                snap->imeReqs.push_back({ -(subIdx + 2), r.name, {}, false });
            }

            mm::ThumbItem ti;
            ti.kind = (mm::ThumbItemKind)std::clamp(r.kind, 0, 2);
            ti.path = r.path;
            ti.name = r.name;
            if (ti.kind == mm::ThumbItemKind::Folder) ti.badge = L"DIR";
            else if (ti.kind == mm::ThumbItemKind::Archive) {
                std::wstring ext = mm::GetExtensionLowerW(r.name);
                ti.badge = (ext == L".zip" || ext == L".cbz") ? L"ZIP"
                         : (ext == L".7z" || ext == L".cb7") ? L"7Z"
                         : (ext == L".rar" || ext == L".cbr") ? L"RAR" : L"ARC";
            }
            ti.fileSize = r.fileSize;
            ti.lastWriteUtc = r.lastWriteUtc;
            // Keep ti.relDir and ti.cacheKey empty in RAM (resolved lazily via crawledDirTable / LoadOrGenerateThumbForItem).
            snap->items.push_back(std::move(ti));
            snap->entries.push_back(std::move(ce));

            auto rit = rootIdxByKey.find(mm::app::NormalizeFolderKey(r.rootKey));
            if (rit != rootIdxByKey.end()) {
                existingByRoot[rit->second].push_back(r);
            }
        }
        existingRows.clear();
        existingRows.shrink_to_fit();

        double loadMs = (mm::GetMonotonicTimeSec() - t0) * 1000.0;
        mm::LogFmt(mm::LogLevel::Info, "FAV_INDEX_LOADED rows=%zu dirs=%zu imeCached=%zu imePending=%zu ms=%.1f",
                   snap->items.size(), snap->dirTable.dirs.size(), imeMap.size(), snap->imeReqs.size(), loadMs);

        {
            std::lock_guard<std::mutex> lock(search.favSnapMtx);
            if (!cancelled()) {
                search.pendingFavSnapshot = std::move(snap);
            }
            search.favIndexReady.store(true, std::memory_order_release);
        }
        if (!cancelled() && hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 2);

        // Phase B: Silent background disk reconcile (zero BCrypt hashing, skips offline roots safely!).
        auto prefixes = mm::MakeFavoriteRootPrefixes(roots);
        double recT0 = mm::GetMonotonicTimeSec();
        size_t totalUpserts = 0, totalDeletes = 0;

        for (size_t ri = 0; ri < roots.size(); ri++) {
            if (cancelled()) return;
            const auto& rootRows = existingByRoot[ri];
            std::unordered_map<std::wstring, size_t> rowMap;
            rowMap.reserve(rootRows.size() + 64);
            for (size_t j = 0; j < rootRows.size(); j++) {
                rowMap[mm::app::NormalizeFolderKey(rootRows[j].path)] = j;
            }
            std::vector<uint8_t> seen(rootRows.size(), 0);
            std::vector<mm::FavIndexRow> upserts;
            std::vector<mm::ThumbItem> uiAdds;
            std::vector<std::wstring> uiDels;

            auto pushUiDelta = [&]() {
                if (uiAdds.empty() && uiDels.empty()) return;
                if (cancelled()) return;
                {
                    std::lock_guard<std::mutex> lock(search.crawlMtx);
                    for (auto& p : uiDels) search.crawlPendingDeletePaths.push_back(std::move(p));
                    for (auto& it : uiAdds) search.crawlPendingBatch.push_back(std::move(it));
                }
                uiDels.clear();
                uiAdds.clear();
                if (hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 0);
            };

            bool fullyOk = mm::CrawlSingleRootThumbItemsRecursive(
                roots[ri], prefixes[ri], maxDim, &search.crawlGen, gen, 12, 1000000, true, false,
                [&](std::vector<mm::ThumbItem>&& batch) {
                    if (cancelled()) return;
                    for (auto& it : batch) {
                        std::wstring pk = mm::app::NormalizeFolderKey(it.path);
                        auto mit = rowMap.find(pk);
                        bool needUpsert = true;
                        if (mit != rowMap.end()) {
                            size_t idx = mit->second;
                            seen[idx] = 1;
                            const auto& ex = rootRows[idx];
                            if (ex.kind == (int)it.kind &&
                                ex.fileSize == it.fileSize &&
                                ex.lastWriteUtc == it.lastWriteUtc &&
                                ex.name == it.name &&
                                ex.relDir == it.relDir) {
                                needUpsert = false;
                            } else {
                                uiDels.push_back(ex.path);
                            }
                        }
                        if (needUpsert) {
                            mm::FavIndexRow ur;
                            ur.rootKey = rootKeys[ri];
                            ur.path = it.path;
                            ur.name = it.name;
                            ur.relDir = it.relDir;
                            ur.kind = (int)it.kind;
                            ur.fileSize = it.fileSize;
                            ur.lastWriteUtc = it.lastWriteUtc;
                            upserts.push_back(std::move(ur));
                            uiAdds.push_back(std::move(it));
                            totalUpserts++;
                        }
                    }
                    if (upserts.size() >= 4096) {
                        thumbStore.ApplyFavoritesIndexDelta(upserts, {}, &search.crawlGen, gen);
                        upserts.clear();
                    }
                    if (uiAdds.size() >= 512 || uiDels.size() >= 128) {
                        pushUiDelta();
                    }
                });

            std::vector<std::wstring> deletes;
            if (fullyOk && !cancelled()) {
                for (size_t j = 0; j < rootRows.size(); j++) {
                    if (!seen[j]) {
                        deletes.push_back(rootRows[j].path);
                        uiDels.push_back(rootRows[j].path);
                        totalDeletes++;
                    }
                }
            }
            if (!upserts.empty() || !deletes.empty()) {
                thumbStore.ApplyFavoritesIndexDelta(upserts, deletes, &search.crawlGen, gen);
            }
            pushUiDelta();
            existingByRoot[ri].clear();
        }

        double recMs = (mm::GetMonotonicTimeSec() - recT0) * 1000.0;
        mm::LogFmt(mm::LogLevel::Info, "FAV_INDEX_RECONCILE roots=%zu upserts=%zu deletes=%zu ms=%.1f",
                   roots.size(), totalUpserts, totalDeletes, recMs);
        if (!cancelled() && hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 1);
    });
}

void ViewerApp::StartRecursiveSearchCrawl() {
    if (viewMode != AppViewMode::FolderThumbs || thumb.containerView) return;
    if (thumb.favoritesView) {
        StartFavoritesIndexLoadAndReconcile();
        return;
    }
    if (thumb.folderPath.empty()) return;
    CancelRecursiveSearchCrawl();
    search.crawlRootFolder = thumb.folderPath;
    search.crawlStarted = true;
    search.crawlComplete = false;
    search.favIndexReady.store(true, std::memory_order_release);
    uint64_t gen = search.crawlGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    int maxDim = std::max(cfg.thumbWidth, cfg.thumbHeight);
    std::wstring root = thumb.folderPath;
    search.crawlThread = std::thread([this, root, maxDim, gen]() {
        mm::CrawlFolderThumbItemsRecursive(
            root, maxDim, &search.crawlGen, gen, 12, 1000000,
            [this, gen](std::vector<mm::ThumbItem>&& batch) {
                if (search.crawlGen.load(std::memory_order_acquire) != gen) return;
                {
                    std::lock_guard<std::mutex> lock(search.crawlMtx);
                    for (auto& it : batch) search.crawlPendingBatch.push_back(std::move(it));
                }
                if (hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 0);
            },
            true, false);
        if (search.crawlGen.load(std::memory_order_acquire) == gen) {
            if (hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 1);
        }
    });
}

void ViewerApp::DrainFavoritesIndexSnapshot() {
    std::unique_ptr<SearchState::FavIndexSnapshot> snap;
    {
        std::lock_guard<std::mutex> lock(search.favSnapMtx);
        snap = std::move(search.pendingFavSnapshot);
    }
    if (!snap) return;
    if (snap->gen != search.crawlGen.load(std::memory_order_acquire)) return;

    search.crawledSubItems = std::move(snap->items);
    search.crawledDirTable = std::move(snap->dirTable);
    search.crawledSubEntries = std::move(snap->entries);
    search.crawledTombstoneCount = 0;
    if (!search.sessionDeletedPaths.empty()) {
        size_t n = std::min(search.crawledSubItems.size(), search.crawledSubEntries.size());
        for (size_t i = 0; i < n; i++) {
            if (search.crawledSubEntries[i].index != -1 &&
                search.sessionDeletedPaths.count(mm::app::NormalizeFolderKey(search.crawledSubItems[i].path)) != 0) {
                search.crawledSubEntries[i].index = -1;
                search.crawledTombstoneCount++;
            }
        }
    }
    search.crawledSubFrameCache.clear();
    search.crawledSubFrameLru.clear();

    if (!snap->imeReqs.empty()) {
        uint64_t g = search.imeGen.load(std::memory_order_acquire);
        search.imeWorker.Enqueue(g, std::move(snap->imeReqs));
    }
    if (search.barOpen && search.subfolders && !search.query.empty()) {
        ApplySearchFilter(false);
    } else {
        dirty = true;
    }
}

void ViewerApp::DrainSearchCrawlBatch() {
    // Ensure Phase A SQLite snapshot is applied before any Phase B delta batch!
    DrainFavoritesIndexSnapshot();

    std::vector<mm::ThumbItem> batch;
    std::vector<std::wstring> delPaths;
    {
        std::lock_guard<std::mutex> lock(search.crawlMtx);
        batch.swap(search.crawlPendingBatch);
        delPaths.swap(search.crawlPendingDeletePaths);
    }

    bool changed = false;
    if (!delPaths.empty()) {
        std::unordered_set<std::wstring> delSet;
        delSet.reserve(delPaths.size() + 8);
        for (const auto& p : delPaths) delSet.insert(mm::app::NormalizeFolderKey(p));
        for (size_t i = 0; i < search.crawledSubItems.size(); i++) {
            if (search.crawledSubEntries[i].index == -1) continue;
            if (delSet.count(mm::app::NormalizeFolderKey(search.crawledSubItems[i].path)) != 0) {
                search.crawledSubEntries[i].index = -1;
                search.crawledTombstoneCount++;
                int ci = (int)i;
                search.crawledSubFrameCache.erase(ci);
                auto lit = std::find(search.crawledSubFrameLru.begin(), search.crawledSubFrameLru.end(), ci);
                if (lit != search.crawledSubFrameLru.end()) search.crawledSubFrameLru.erase(lit);
                changed = true;
            }
        }
    }

    if (!batch.empty()) {
        std::vector<mm::ImeReadingReq> imeReqs;
        for (auto& it : batch) {
            if (!search.sessionDeletedPaths.empty() &&
                search.sessionDeletedPaths.count(mm::app::NormalizeFolderKey(it.path)) != 0) {
                continue;
            }
            int subIdx = (int)search.crawledSubItems.size();
            size_t prevDirs = search.crawledDirTable.dirs.size();
            int dirIdx = search.crawledDirTable.Intern(it.relDir);
            if (dirIdx >= 0 && search.crawledDirTable.dirs.size() > prevDirs && mm::ContainsKanjiW(it.relDir)) {
                imeReqs.push_back({ dirIdx, {}, it.relDir, true });
            }
            if (mm::ContainsKanjiW(it.name)) {
                imeReqs.push_back({ -(subIdx + 2), it.name, {}, false });
            }
            search.crawledSubEntries.push_back(mm::MakeCompactSearchEntry(-(subIdx + 2), dirIdx, it.name));
            it.relDir.clear();
            search.crawledSubItems.push_back(std::move(it));
        }
        changed = true;
        if (!imeReqs.empty()) {
            uint64_t g = search.imeGen.load(std::memory_order_acquire);
            search.imeWorker.Enqueue(g, std::move(imeReqs));
        }
    }

    if (changed) {
        if (search.barOpen && search.subfolders && !search.query.empty()) {
            search.refilterPending = true;
        } else {
            dirty = true;
        }
    }
}

// 3. MS-IME Kanji Reading Orchestration
void ViewerApp::SeedImeCacheFromStore() {
    if (search.imeCacheSeeded.load(std::memory_order_acquire)) return;
    if (!thumbStore.IsOpen()) return;
    auto pairs = thumbStore.LoadAllImeReadings();
    if (!pairs.empty()) search.imeWorker.SeedCache(pairs);
    search.imeCacheSeeded.store(true, std::memory_order_release);
}


void ViewerApp::QueueImeReadingsForBaseItems(uint64_t gen) {
    search.imeWorker.SetGeneration(gen);
    {
        std::lock_guard<std::mutex> lock(search.imeResMtx);
        search.imeCompletedBatches.clear();
    }
    std::vector<mm::ImeReadingReq> reqs;
    reqs.reserve(search.allItems.size());
    for (size_t i = 0; i < search.allItems.size(); i++) {
        if (mm::ContainsKanjiW(search.allItems[i].name) || mm::ContainsKanjiW(search.allItems[i].relDir)) {
            reqs.push_back({ (int)i, search.allItems[i].name, search.allItems[i].relDir, false });
        }
    }
    if (!reqs.empty()) search.imeWorker.Enqueue(gen, std::move(reqs));
}

void ViewerApp::DrainImeReadings() {
    std::vector<std::pair<uint64_t, std::vector<mm::ImeReadingResult>>> batches;
    {
        std::lock_guard<std::mutex> lock(search.imeResMtx);
        batches.swap(search.imeCompletedBatches);
    }
    uint64_t curGen = search.imeGen.load(std::memory_order_acquire);
    bool updated = false;
    std::vector<std::pair<std::wstring, std::wstring>> persistPairs;
    for (auto& [g, list] : batches) {
        if (g != curGen) continue;
        for (const auto& r : list) {
            if (r.isDir) {
                if (r.code >= 0 && r.code < (int)search.crawledDirTable.dirs.size() && !r.relDirReading.empty()) {
                    search.crawledDirTable.SetReading(r.code, r.relDirReading);
                    updated = true;
                }
                if (r.relDirIsNew && !r.relDirOrig.empty() && !r.relDirReading.empty()) {
                    persistPairs.emplace_back(r.relDirOrig, r.relDirReading);
                }
            } else if (r.code >= 0 && r.code < (int)search.allEntries.size()) {
                if (!r.nameReading.empty()) {
                    mm::SetCompactSearchEntryReading(search.allEntries[r.code], r.nameReading);
                    updated = true;
                }
                if (!r.relDirReading.empty() && search.allEntries[r.code].dirIdx >= 0) {
                    search.allDirTable.SetReading(search.allEntries[r.code].dirIdx, r.relDirReading);
                    updated = true;
                }
                if (r.nameIsNew && !r.nameOrig.empty() && !r.nameReading.empty()) {
                    persistPairs.emplace_back(r.nameOrig, r.nameReading);
                }
                if (r.relDirIsNew && !r.relDirOrig.empty() && !r.relDirReading.empty()) {
                    persistPairs.emplace_back(r.relDirOrig, r.relDirReading);
                }
            } else if (r.code <= -2) {
                size_t ci = (size_t)(-(r.code + 2));
                if (ci < search.crawledSubEntries.size() && !r.nameReading.empty()) {
                    mm::SetCompactSearchEntryReading(search.crawledSubEntries[ci], r.nameReading);
                    updated = true;
                }
                if (r.nameIsNew && !r.nameOrig.empty() && !r.nameReading.empty()) {
                    persistPairs.emplace_back(r.nameOrig, r.nameReading);
                }
            }
        }
    }
    if (!persistPairs.empty() && thumbStore.IsOpen()) {
        thumbStore.PutImeReadingsAsync(std::move(persistPairs));
    }
    if (updated && search.barOpen && !search.query.empty()) {
        search.refilterPending = true;
    }
}

// 4. Query Filtering & Windowed Thumbnail Loading
void ViewerApp::OnSearchEditTextChanged() {
    if (!search.editHwnd) return;
    int len = GetWindowTextLengthW(search.editHwnd);
    std::wstring txt;
    if (len > 0) {
        txt.resize((size_t)len);
        GetWindowTextW(search.editHwnd, txt.data(), len + 1);
    }
    if (txt == search.query) return;
    search.query = std::move(txt);
    ApplySearchFilter(true);
}

void ViewerApp::EnsureVisibleSearchThumbsLoaded() {
    if (viewMode == AppViewMode::ImageView || thumb.items.empty()) return;
    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    int winLo = std::max(0, vs - 5);
    int winHi = std::min((int)thumb.items.size() - 1, ve + 15);
    if (vs == search.lastThumbVisStart && ve == search.lastThumbVisEnd) return;
    search.lastThumbVisStart = vs;
    search.lastThumbVisEnd = ve;

    bool anyMissing = false;
    for (int i = winLo; i <= winHi; i++) {
        if (!thumb.cells[i].frame) { anyMissing = true; break; }
    }
    if (!anyMissing) return;

    std::vector<bool> skip(thumb.cells.size(), true);
    for (int i = winLo; i <= winHi; i++) {
        skip[i] = (thumb.cells[i].frame != nullptr);
    }
    thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
}

void ViewerApp::ApplySearchFilter(bool resetScroll) {
    if (viewMode == AppViewMode::ImageView) return;
    search.refilterPending = false;
    double t0 = mm::GetMonotonicTimeSec();
    mm::SearchQuery q = mm::ParseThumbSearchQuery(search.query);
    size_t totalCount = search.allItems.size();
    if (q.Empty()) {
        thumb.items = search.allItems;
        thumb.cells = search.allCells;
        search.filteredMapToAll.resize(search.allItems.size());
        for (size_t i = 0; i < search.allItems.size(); i++) search.filteredMapToAll[i] = (int)i;
    } else {
        bool useSub = (search.subfolders && !thumb.containerView && viewMode == AppViewMode::FolderThumbs);
        if (useSub) totalCount += search.crawledSubItems.size();
        auto matched = mm::FilterCompactSearchEntriesDual(
            q, search.allEntries, &search.allDirTable,
            useSub ? &search.crawledSubEntries : nullptr,
            useSub ? &search.crawledDirTable : nullptr,
            1500);
        thumb.items.clear();
        thumb.cells.clear();
        search.filteredMapToAll.clear();
        thumb.items.reserve(matched.size());
        thumb.cells.reserve(matched.size());
        search.filteredMapToAll.reserve(matched.size());
        for (int code : matched) {
            if (code >= 0 && code < (int)search.allItems.size()) {
                thumb.items.push_back(search.allItems[code]);
                thumb.cells.push_back(search.allCells[code]);
                search.filteredMapToAll.push_back(code);
            } else if (code <= -2) {
                size_t ci = (size_t)(-(code + 2));
                if (ci < search.crawledSubItems.size()) {
                    mm::ThumbItem ti = search.crawledSubItems[ci];
                    int di = search.crawledSubEntries[ci].dirIdx;
                    if (di >= 0 && (size_t)di < search.crawledDirTable.dirs.size()) {
                        ti.relDir = search.crawledDirTable.dirs[di].raw;
                    }
                    mm::ThumbCellInput cell;
                    cell.thumbKey = (thumb.viewGen << 32) | 0x80000000ULL | (uint64_t)ci;
                    cell.label = ti.name;
                    cell.subLabel = ti.relDir;
                    cell.badge = ti.badge;
                    cell.isFolder = (ti.kind == mm::ThumbItemKind::Folder);
                    cell.isArchive = (ti.kind == mm::ThumbItemKind::Archive);
                    auto fit = search.crawledSubFrameCache.find((int)ci);
                    if (fit != search.crawledSubFrameCache.end()) cell.frame = fit->second;
                    thumb.items.push_back(std::move(ti));
                    thumb.cells.push_back(std::move(cell));
                    search.filteredMapToAll.push_back(code);
                }
            }
        }
    }
    thumb.selected = -1;
    thumb.lastVisited = -1;
    if (resetScroll) thumb.scrollY = 0.0;
    RecomputeThumbLayout();
    SyncThumbSelectionFlags();

    // Active queries enqueue only the visible window; cleared queries re-enqueue all unloaded cells so scrolling never stalls on "...".
    search.lastThumbVisStart = -1;
    search.lastThumbVisEnd = -1;
    if (q.Empty()) {
        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        std::vector<bool> skip(thumb.cells.size(), false);
        for (size_t i = 0; i < thumb.cells.size(); i++) skip[i] = (thumb.cells[i].frame != nullptr);
        thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
    } else {
        EnsureVisibleSearchThumbsLoaded();
    }
    double ms = (mm::GetMonotonicTimeSec() - t0) * 1000.0;
    if (!q.Empty()) {
        mm::LogFmt(mm::LogLevel::Info, "SEARCH_FILTER q='%s' hits=%zu total=%zu ms=%.2f",
                   mm::WideToUtf8(search.query).c_str(), thumb.items.size(), totalCount, ms);
    }
    UpdateWindowTitle();
    dirty = true;
}

