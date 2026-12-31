#include "app_navigation.h"
#include "logger.h"
#include "path_sort.h"
#include "shell_os.h"

#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace mm::app {

// 1. Filesystem, Path & Sibling Container Helpers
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

std::wstring TrimTrailingSlashesW(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

std::wstring NormalizeFolderKey(const std::wstring& p) {
    std::wstring s = TrimTrailingSlashesW(p);
    for (wchar_t& c : s) {
        if (c == L'/') c = L'\\';
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    }
    return s;
}

bool IsSameOrAncestorKey(const std::wstring& candNorm, const std::wstring& activeNorm) {
    if (candNorm.empty() || activeNorm.empty()) return false;
    if (candNorm == activeNorm) return true;
    return candNorm.size() > 3 &&
           activeNorm.size() > candNorm.size() &&
           activeNorm.compare(0, candNorm.size(), candNorm) == 0 &&
           activeNorm[candNorm.size()] == L'\\';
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

// 2. Cold-Launch Parallel Preload Worker
void RunEarlyPreloadWorker(
    ViewerApp& app,
    std::shared_ptr<EarlyPreloadState> preload,
    std::wstring targetCopy,
    int maxEdge)
{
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
}

} // namespace mm::app

// 3. Archive / Folder Opening, Sibling Hopping & Page Stepping
bool ViewerApp::OpenPath(const std::wstring& rawPath, bool startAtLastPage, bool allowNestedFallback) {
    using namespace mm::app;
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

    CancelAllScrolls();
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

bool ViewerApp::OpenFromPreload(const EarlyPreloadState& pre) {
    using namespace mm::app;
    if (!pre.ok) return false;
    SnapshotHeldFrame();
    CancelAllScrolls();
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

bool ViewerApp::OpenSiblingContainer(int delta, bool startAtLastPage, bool allowFolderThumbs) {
    using namespace mm::app;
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
    if (viewMode == AppViewMode::ImageView && !webtoonMode) {
        SavePanLockPosition();
    }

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

void ViewerApp::RotateCurrentPageCW() {
    if (viewMode != AppViewMode::ImageView || doc.pages.empty() ||
        currentPage < 0 || currentPage >= (int)doc.pages.size()) {
        return;
    }
    if (webtoonMode) {
        FlashOsd(L"Rotate disabled in Webtoon mode", 1.4);
        return;
    }
    SavePanLockPosition();
    auto& pg = doc.pages[currentPage];
    pg.rotation = (uint8_t)((pg.rotation + 1u) & 3u);
    bool saved = false;
    if (!pg.contentHash.empty()) {
        saved = rotationStore.Set(pg.contentHash, pg.rotation);
    }
    heldFrameValid = false;
    CancelAllScrolls();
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

void ViewerApp::StepPage(int delta, bool allowContinuous) {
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
    if (!webtoonMode) SavePanLockPosition();
    currentPage = target;
    if (doc.pages[currentPage].frame) {
        heldFrameValid = false;
    }
    CancelAllScrolls();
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

// 4. Thumbnail Browser State Machine & Priority Preloading
void ViewerApp::ScheduleThumbArchivePreloads() {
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

void ViewerApp::RecomputeThumbLayout() {
    int vw = renderer.ViewportW();
    thumbLayout = mm::ComputeThumbGridLayout(
        vw, cfg.thumbColumn,
        cfg.thumbWidth, cfg.thumbHeight, 34, 10, (int)thumbItems.size());
    if (thumbLayout.totalH > (float)renderer.ViewportH() + 1.0f && vw > 220) {
        thumbLayout = mm::ComputeThumbGridLayout(
            vw - (int)mm::kThumbScrollbarWidthPx, cfg.thumbColumn,
            cfg.thumbWidth, cfg.thumbHeight, 34, 10, (int)thumbItems.size());
    }
    ClampThumbScroll();
}

void ViewerApp::ClampThumbScroll() {
    double maxY = std::max(0.0, (double)thumbLayout.totalH - (double)renderer.ViewportH());
    thumbScrollY = std::clamp(thumbScrollY, 0.0, maxY);
}

void ViewerApp::GetVisibleThumbRange(int& visStart, int& visEnd) const {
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

void ViewerApp::EnsureThumbSelectedVisible(bool smooth) {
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

void ViewerApp::SyncThumbSelectionFlags() {
    for (size_t i = 0; i < thumbCells.size(); i++) {
        thumbCells[i].selected = ((int)i == thumbSelected);
        thumbCells[i].lastVisited = ((int)i == thumbLastVisited);
    }
}

void ViewerApp::SelectThumbIndex(int idx, bool ensureVisible, bool smooth) {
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

void ViewerApp::SaveCurrentThumbScroll() {
    if (viewMode == AppViewMode::FolderThumbs && !thumbFolderPath.empty()) {
        savedThumbScrollY[mm::app::NormalizeFolderKey(thumbFolderPath)] = thumbScrollY;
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

void ViewerApp::EnterFolderThumbs(const std::wstring& folderPath, const std::wstring& selectChildPath) {
    using namespace mm::app;
    if (folderPath.empty()) return;
    EnsureThumbStoreOpen();
    EnsureArchiveInitialized();
    SaveCurrentThumbScroll();
    heldFrameValid = false;
    thumbScrollBarHover = false;
    thumbScrollBarDrag = false;
    CancelAllScrolls();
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

void ViewerApp::EnterArchiveThumbs() {
    if (doc.pages.empty()) return;
    EnsureThumbStoreOpen();
    heldFrameValid = false;
    thumbScrollBarHover = false;
    thumbScrollBarDrag = false;
    CancelAllScrolls();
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

void ViewerApp::ReturnToImageView(int pageIdx) {
    thumbScrollBarHover = false;
    thumbScrollBarDrag = false;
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

void ViewerApp::HandleBackspace() {
    using namespace mm::app;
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

bool ViewerApp::HopSiblingFolderInThumbs(int delta) {
    using namespace mm::app;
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

bool ViewerApp::HopParentLevelFolderInThumbs(int delta) {
    using namespace mm::app;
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

void ViewerApp::HandleF5() {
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

void ViewerApp::DrainCompletedThumbs() {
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

// 5. File Actions (Copy Name / Safe Recycle Loose Image)
void ViewerApp::CopyCurrentName(bool fullPath) {
    using namespace mm::app;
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

void ViewerApp::DeleteCurrentTarget() {
    using namespace mm::app;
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
