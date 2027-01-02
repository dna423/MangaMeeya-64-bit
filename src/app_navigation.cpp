#include "app_navigation.h"
#include "logger.h"
#include "path_sort.h"
#include "shell_os.h"

#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_set>
#include <utility>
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
    if (mm::IsVirtualArchivePathW(path)) return false;
    DWORD a = GetFileAttributesW(mm::ToWin32LongPath(path).c_str());
    return (a != INVALID_FILE_ATTRIBUTES) && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

std::wstring GetParentDirW(const std::wstring& path) {
    if (mm::IsVirtualArchivePathW(path)) return mm::GetVirtualOuterPath(path);
    std::wstring p = path;
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    size_t sl = p.find_last_of(L"\\/");
    if (sl == std::wstring::npos) return L".";
    if (sl == 2 && p[1] == L':') return p.substr(0, 3);
    return p.substr(0, sl);
}

std::wstring GetLeafNameW(const std::wstring& path) {
    if (mm::IsVirtualArchivePathW(path)) return mm::GetVirtualInnerName(path);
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

static void ListFolderImagesWithMeta(
    const std::wstring& folder,
    std::vector<std::wstring>& outPaths,
    std::vector<std::pair<uint64_t, uint64_t>>& outMetas)
{
    outPaths.clear();
    outMetas.clear();
    std::vector<mm::ArchiveSortKey> keys;
    std::vector<std::wstring> fullPaths;
    std::vector<std::pair<uint64_t, uint64_t>> metas;
    std::wstring pat = folder;
    if (!pat.empty() && pat.back() != L'\\' && pat.back() != L'/') pat.push_back(L'\\');
    pat.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(mm::ToWin32LongPath(pat).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t fsz = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
        uint64_t mt = (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | uint64_t(fd.ftLastWriteTime.dwLowDateTime);
        if (!mm::ShouldIncludeArchiveEntryW(name, fsz, isDir, false)) continue;

        mm::ArchiveSortKey sk;
        sk.fileName = mm::FoldJapaneseDakutenNFC(name);
        sk.rawIndex = (uint32_t)fullPaths.size();
        keys.push_back(std::move(sk));
        std::wstring fp = folder;
        if (!fp.empty() && fp.back() != L'\\' && fp.back() != L'/') fp.push_back(L'\\');
        fp += name;
        fullPaths.push_back(std::move(fp));
        metas.emplace_back(fsz, mt);
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(keys.begin(), keys.end(), mm::LessArchiveSortKey);
    outPaths.reserve(keys.size());
    outMetas.reserve(keys.size());
    for (const auto& k : keys) {
        outPaths.push_back(std::move(fullPaths[k.rawIndex]));
        outMetas.push_back(metas[k.rawIndex]);
    }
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
    HANDLE h = FindFirstFileW(mm::ToWin32LongPath(pat).c_str(), &fd);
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

bool ReadWholeFileBytesMain(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(mm::ToWin32LongPath(path).c_str(), GENERIC_READ,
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
    std::vector<std::pair<uint64_t, uint64_t>> fileMetas;
    std::vector<mm::ArchiveEntry> entries;
    uint64_t fsz = 0, mtime = 0;

    if (isDir) {
        ListFolderImagesWithMeta(path, files, fileMetas);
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
        ListFolderImagesWithMeta(containerPath, files, fileMetas);
        for (size_t i = 0; i < files.size(); i++) {
            if (_wcsicmp(files[i].c_str(), path.c_str()) == 0) {
                initIdx = (int)i;
                break;
            }
        }
    }

    std::vector<uint8_t> rawBytes;
    bool gotBytes = false;
    bool hasNested = false;
    std::wstring outerContainerPath;
    std::wstring nestedNextSib;
    std::string err;
    if (isArc) {
        app.EnsureArchiveInitialized();
        double tInit = mm::GetMonotonicTimeSec();
        preload->initMs = (tInit - t0) * 1000.0;
        auto res = app.archive.OpenAndIndex(containerPath);
        double tIdx = mm::GetMonotonicTimeSec();
        preload->indexMs = (tIdx - tInit) * 1000.0;
        if (res.ok && res.entries.empty() && !res.nestedArchives.empty()) {
            outerContainerPath = containerPath;
            containerPath = mm::MakeVirtualArchivePath(containerPath, res.nestedArchives.front().rawFullPath);
            nestedNextSib = (res.nestedArchives.size() > 1)
                ? mm::MakeVirtualArchivePath(outerContainerPath, res.nestedArchives[1].rawFullPath)
                : L"";
            res = app.archive.OpenAndIndex(containerPath);
        } else if (res.ok && !res.nestedArchives.empty()) {
            hasNested = true;
            nestedNextSib = mm::MakeVirtualArchivePath(containerPath, res.nestedArchives.front().rawFullPath);
        }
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
            frame = mm::FinalizeDecodedImageToFrame(img);
            frame->contentHash = mm::ComputeSha256Hex(rawBytes.data(), rawBytes.size());
        }
    }

    std::wstring diskContainer = mm::GetOuterDiskFilePath(containerPath);
    std::wstring parentDir = GetParentDirW(diskContainer);
    {
        std::lock_guard<std::mutex> lock(preload->mtx);
        preload->ok = ok;
        preload->isArchive = isArc;
        preload->hasNestedArchives = hasNested;
        preload->outerContainerPath = outerContainerPath;
        preload->containerPath = containerPath;
        preload->parentDir = parentDir;
        preload->filePaths = std::move(files);
        preload->fileMetas = std::move(fileMetas);
        preload->arcEntries = std::move(entries);
        preload->arcFileSize = fsz;
        preload->arcMtimeUtc = mtime;
        preload->initialPage = initIdx;
        preload->frame = std::move(frame);
        preload->err = std::move(err);
        if (!nestedNextSib.empty()) {
            preload->nextSiblingPath = nestedNextSib;
            preload->siblingsReady = true;
        }
        preload->ready = true;
        preload->cv.notify_all();
    }

    // Enumerate sibling containers AFTER signaling Page 0 ready so it never delays Frame 1!
    if (ok && nestedNextSib.empty()) {
        double ts0 = mm::GetMonotonicTimeSec();
        auto sibs = ListSiblingContainers(parentDir);
        std::wstring prevS, nextS;
        FindAdjacentViewableSiblings(sibs, diskContainer, prevS, nextS);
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

// 3. Archive / Folder Opening, Sibling Hopping, Rotation & Page Stepping
bool ViewerApp::OpenPath(const std::wstring& rawPath, bool startAtLastPage, bool allowNestedFallback, bool enterNestedOnReverse) {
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
    std::vector<std::pair<uint64_t, uint64_t>> preFileMetas;
    std::vector<mm::ArchiveEntry> preArcEntries;
    std::vector<mm::ArchiveEntry> preNestedArcs;
    uint64_t preArcSize = 0, preArcMtime = 0;
    std::wstring containerPath = path;
    std::wstring outerContainerPath;
    int initialPage = 0;

    if (targetIsDir) {
        ListFolderImagesWithMeta(path, preFiles, preFileMetas);
        opT1 = mm::GetMonotonicTimeSec();
        if (!preFiles.empty()) {
            if (startAtLastPage) initialPage = (int)preFiles.size() - 1;
        } else {
            if (!allowNestedFallback) return false;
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
        if (!EnsureArchiveInitialized()) {
            FlashOsd(L"7z.dll not found \u2014 cannot open archives", 2.5);
            return false;
        }
        opT1 = mm::GetMonotonicTimeSec();
        auto res = cachePool.GetArchiveIndex(path);
        opT2 = mm::GetMonotonicTimeSec();
        if (!res || !res->ok) {
            FlashOsd(L"Archive open failed");
            mm::LogFmt(mm::LogLevel::Error, "OpenAndIndex failed: %s", res ? res->error.c_str() : "null");
            return false;
        }
        preNestedArcs = res->nestedArchives;
        if (res->entries.empty()) {
            if (!preNestedArcs.empty()) {
                size_t pick = startAtLastPage ? (preNestedArcs.size() - 1) : 0;
                std::wstring innerPath = mm::MakeVirtualArchivePath(path, preNestedArcs[pick].rawFullPath);
                return OpenPath(innerPath, startAtLastPage, allowNestedFallback);
            }
            FlashOsd(L"No supported images in archive");
            return false;
        }
        // When stepping backwards from an OUTSIDE sibling into an archive that has inner zips,
        // land at the END of the last inner zip for seamless reverse traversal!
        // When stepping backwards from inner zip 1 back to its OWN outer cover, keep enterNestedOnReverse=false.
        if (startAtLastPage && enterNestedOnReverse && !preNestedArcs.empty() && !mm::IsVirtualArchivePathW(path)) {
            std::wstring lastInner = mm::MakeVirtualArchivePath(path, preNestedArcs.back().rawFullPath);
            return OpenPath(lastInner, true, allowNestedFallback, true);
        }
        preArcEntries = res->entries;
        preArcSize = res->key.fileSize;
        preArcMtime = res->key.lastWriteUtc;
        if (mm::IsVirtualArchivePathW(path)) {
            outerContainerPath = mm::GetVirtualOuterPath(path);
        }
        if (startAtLastPage) initialPage = (int)preArcEntries.size() - 1;
    } else {
        // Single image file -> open its parent folder starting on this image!
        std::wstring parent = GetParentDirW(path);
        containerPath = TrimTrailingSlashesW(parent);
        ListFolderImagesWithMeta(containerPath, preFiles, preFileMetas);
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
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumb.containerView = false;
    thumb.favoritesView = false;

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
    nd.outerContainerPath = outerContainerPath;
    nd.hasNestedArchives = !preNestedArcs.empty();
    std::wstring diskPath = mm::GetOuterDiskFilePath(containerPath);
    nd.parentDir = GetParentDirW(diskPath);
    SwitchActiveCacheFolder(nd.parentDir);
    if (!outerContainerPath.empty()) {
        nd.displayTitle = GetLeafNameW(diskPath) + L" / " + mm::GetVirtualInnerName(containerPath);
    } else {
        nd.displayTitle = GetLeafNameW(containerPath);
    }
    nd.isArchive = targetIsArc;
    nd.arcFileSize = preArcSize;
    nd.arcMtimeUtc = preArcMtime;

    // Resolve sibling neighbors once per container open (nested chapters or outer folder siblings)
    {
        double s0 = mm::GetMonotonicTimeSec();
        size_t sibCount = 0;
        if (!outerContainerPath.empty()) {
            auto outerRes = cachePool.GetArchiveIndex(outerContainerPath);
            if (outerRes && outerRes->ok) {
                std::vector<std::wstring> innerList;
                if (!outerRes->entries.empty()) innerList.push_back(outerContainerPath);
                for (const auto& na : outerRes->nestedArchives) {
                    innerList.push_back(mm::MakeVirtualArchivePath(outerContainerPath, na.rawFullPath));
                }
                sibCount = innerList.size();
                for (size_t i = 0; i < innerList.size(); i++) {
                    if (_wcsicmp(innerList[i].c_str(), containerPath.c_str()) == 0) {
                        if (i > 0) nd.prevSiblingPath = innerList[i - 1];
                        if (i + 1 < innerList.size()) nd.nextSiblingPath = innerList[i + 1];
                        break;
                    }
                }
            }
            if (nd.prevSiblingPath.empty() || nd.nextSiblingPath.empty()) {
                auto outerSibs = ListSiblingContainers(nd.parentDir);
                std::wstring op, on;
                FindAdjacentViewableSiblings(outerSibs, diskPath, op, on);
                if (nd.prevSiblingPath.empty()) nd.prevSiblingPath = op;
                if (nd.nextSiblingPath.empty()) nd.nextSiblingPath = on;
            }
        } else {
            auto siblings = ListSiblingContainers(nd.parentDir);
            sibCount = siblings.size();
            FindAdjacentViewableSiblings(siblings, containerPath, nd.prevSiblingPath, nd.nextSiblingPath);
            if (nd.hasNestedArchives) {
                nd.nextSiblingPath = mm::MakeVirtualArchivePath(containerPath, preNestedArcs.front().rawFullPath);
            }
        }
        opT3 = mm::GetMonotonicTimeSec();
        if (diag.profileStartup) {
            mm::LogFmt(mm::LogLevel::Info,
                       "PROF_OPEN_SUB initOrList=%.2fms arcIndex=%.2fms siblings=%.2fms (count=%zu) totalPre=%.2fms",
                       (opT1 - opT0) * 1000.0,
                       (opT2 > opT1 ? (opT2 - opT1) * 1000.0 : 0.0),
                       (opT3 - s0) * 1000.0,
                       sibCount,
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
        nd.fileMetas = std::move(preFileMetas);
        nd.pages.resize(nd.filePaths.size());
        for (size_t i = 0; i < nd.filePaths.size(); i++) {
            uint64_t fsz = (i < nd.fileMetas.size()) ? nd.fileMetas[i].first : 0;
            uint64_t mt = (i < nd.fileMetas.size()) ? nd.fileMetas[i].second : 0;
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
    doc.webtoonFullPrefetchQueued = false;
    currentPage = std::clamp(initialPage, 0, std::max(0, (int)doc.pages.size() - 1));
    scrollX = scrollY = 0.0;
    userZoom = 1.0;
    webtoonMode = webtoonManualMode;
    webtoonAutoTriggered = false;
    pendingPreloadSiblings.reset();
    pendingPreloadDocGen = 0;
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();

    bool initialEncrypted = (doc.isArchive && currentPage < (int)doc.arcEntries.size() &&
                             doc.arcEntries[currentPage].encrypted);

    if (initialCacheHit && doc.pages[currentPage].frame) {
        ClearHeldFrame();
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

    if (initialEncrypted) {
        FlashOsd(L"Password-protected archive (unsupported)", 3.0);
    } else if (cfg.showOsd != 0) {
        overlay.archiveOsdUntilSec = mm::GetMonotonicTimeSec() + 5.0;
        overlay.osdFlashUntilSec = 0.0;
        overlay.osdFlashText.clear();
    } else {
        overlay.archiveOsdUntilSec = 0.0;
        overlay.osdFlashUntilSec = 0.0;
        overlay.osdFlashText.clear();
    }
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
    nd.outerContainerPath = pre.outerContainerPath;
    nd.hasNestedArchives = pre.hasNestedArchives;
    nd.parentDir = pre.parentDir;
    SwitchActiveCacheFolder(nd.parentDir);
    if (!nd.outerContainerPath.empty()) {
        nd.displayTitle = GetLeafNameW(mm::GetOuterDiskFilePath(pre.containerPath)) + L" / " + mm::GetVirtualInnerName(pre.containerPath);
    } else {
        nd.displayTitle = GetLeafNameW(pre.containerPath);
    }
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
            if (i < pre.fileMetas.size()) {
                fsz = pre.fileMetas[i].first;
                mt = pre.fileMetas[i].second;
            } else {
                mm::QueryFileMeta(nd.filePaths[i], fsz, mt);
            }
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
    doc.webtoonFullPrefetchQueued = false;
    currentPage = initIdx;
    scrollX = scrollY = 0.0;
    userZoom = 1.0;
    webtoonMode = webtoonManualMode;
    webtoonAutoTriggered = false;
    webtoonPageLockedToStep = false;
    ClearHeldFrame();
    pendingPreloadSiblings.reset();
    pendingPreloadDocGen = 0;
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();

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

    if (cfg.showOsd != 0) overlay.archiveOsdUntilSec = mm::GetMonotonicTimeSec() + 5.0;
    else overlay.archiveOsdUntilSec = 0.0;
    overlay.osdFlashUntilSec = 0.0;
    overlay.osdFlashText.clear();
    dirty = true;
    UpdateWindowTitle();
    mm::LogFmt(mm::LogLevel::Info, "Opened (preloaded) '%s' pages=%zu startPage=%d archive=%d t1Hit=%d",
               mm::WideToUtf8(doc.displayTitle).c_str(), doc.pages.size(), currentPage + 1,
               doc.isArchive ? 1 : 0, initialHit ? 1 : 0);
    return true;
}

bool ViewerApp::OpenSiblingContainer(int delta, bool startAtLastPage, bool allowFolderThumbs, bool enterNestedFromOuter) {
    using namespace mm::app;
    if (doc.sourcePath.empty() || delta == 0) return false;
    bool atFavAnchor = thumb.enteredFromFavorites &&
                       (NormalizeFolderKey(doc.sourcePath) == thumb.favoriteReturnRootNorm ||
                        NormalizeFolderKey(mm::GetOuterDiskFilePath(doc.sourcePath)) == thumb.favoriteReturnRootNorm);
    int step = (delta > 0) ? 1 : -1;
    if (viewMode == AppViewMode::ImageView && !webtoonMode) {
        SavePanLockPosition();
    }

    // 1. Inside an outer archive with loose images + nested archives (e.g. test.zip cover):
    //    Next page (enterNestedFromOuter=true) enters 1.zip; Shift+Right (false) skips straight to test2.zip!
    if (enterNestedFromOuter && doc.hasNestedArchives && doc.outerContainerPath.empty() && step > 0) {
        auto outerRes = cachePool.GetArchiveIndex(doc.sourcePath);
        if (outerRes && outerRes->ok && !outerRes->nestedArchives.empty()) {
            std::wstring nextInner = mm::MakeVirtualArchivePath(doc.sourcePath, outerRes->nestedArchives.front().rawFullPath);
            if (OpenPath(nextInner, false, false)) {
                SchedulePrefetch();
                return true;
            }
        }
    }

    // 2. Inside a nested virtual archive (outer.zip|k.zip): step siblings inside outer, then exit to outer folder!
    if (!doc.outerContainerPath.empty()) {
        std::wstring walkOuter = doc.outerContainerPath;
        std::wstring walkCur = doc.sourcePath;
        while (!walkOuter.empty()) {
            auto outerRes = cachePool.GetArchiveIndex(walkOuter);
            if (outerRes && outerRes->ok) {
                std::vector<std::wstring> innerList;
                if (!outerRes->entries.empty()) innerList.push_back(walkOuter);
                for (const auto& na : outerRes->nestedArchives) {
                    innerList.push_back(mm::MakeVirtualArchivePath(walkOuter, na.rawFullPath));
                }
                int curIdx = -1;
                for (size_t i = 0; i < innerList.size(); i++) {
                    if (_wcsicmp(innerList[i].c_str(), walkCur.c_str()) == 0) {
                        curIdx = (int)i;
                        break;
                    }
                }
                if (curIdx >= 0) {
                    for (int idx = curIdx + step; idx >= 0 && idx < (int)innerList.size(); idx += step) {
                        // Returning from inner[0] back to walkOuter's own loose cover must NOT bounce to lastInner!
                        bool enterNested = (_wcsicmp(innerList[idx].c_str(), walkOuter.c_str()) != 0);
                        if (OpenPath(innerList[idx], startAtLastPage, false, enterNested)) {
                            SchedulePrefetch();
                            return true;
                        }
                    }
                }
            }
            // Exhausted this outer archive -> climb out one level.
            walkCur = walkOuter;
            if (mm::IsVirtualArchivePathW(walkOuter)) {
                walkOuter = mm::GetVirtualOuterPath(walkOuter);
            } else {
                break;
            }
        }
        // Now hop siblings in the real filesystem folder containing walkCur!
        std::wstring outerParent = GetParentDirW(mm::GetOuterDiskFilePath(walkCur));
        auto siblings = ListSiblingContainers(outerParent);
        int curIdx = -1;
        for (size_t i = 0; i < siblings.size(); i++) {
            if (_wcsicmp(TrimTrailingSlashesW(siblings[i]).c_str(), TrimTrailingSlashesW(walkCur).c_str()) == 0) {
                curIdx = (int)i;
                break;
            }
        }
        int tries = 0;
        for (int idx = curIdx + step; curIdx >= 0 && idx >= 0 && idx < (int)siblings.size() && tries < 12; idx += step) {
            const auto& cand = siblings[idx];
            if (IsDirectoryW(cand) && !mm::FolderHasDirectImages(cand)) {
                if (!allowFolderThumbs) continue;
                if (atFavAnchor) thumb.favoriteReturnRootNorm = NormalizeFolderKey(cand);
                EnterFolderThumbs(cand, L"");
                if (!thumb.items.empty()) FlashOsd(GetLeafNameW(cand), 1.3);
                return true;
            }
            tries++;
            if (OpenPath(cand, startAtLastPage, false)) {
                if (atFavAnchor) thumb.favoriteReturnRootNorm = NormalizeFolderKey(mm::GetOuterDiskFilePath(doc.sourcePath));
                SchedulePrefetch();
                return true;
            }
        }
        FlashOsd(step > 0 ? L"Last archive/folder" : L"First archive/folder", 1.2);
        return false;
    }

    // 3. Normal top-level container sibling hop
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

    int tries = 0;
    for (int idx = curIdx + step; idx >= 0 && idx < (int)siblings.size() && tries < 12; idx += step) {
        const auto& cand = siblings[idx];
        if (IsDirectoryW(cand) && !mm::FolderHasDirectImages(cand)) {
            if (!allowFolderThumbs) continue;
            if (atFavAnchor) thumb.favoriteReturnRootNorm = NormalizeFolderKey(cand);
            EnterFolderThumbs(cand, L"");
            if (!thumb.items.empty()) FlashOsd(GetLeafNameW(cand), 1.3);
            mm::LogFmt(mm::LogLevel::Info, "ImageView Shift-hop (%d) -> DIR '%s'", step, mm::WideToUtf8(cand).c_str());
            return true;
        }
        tries++;
        if (OpenPath(cand, startAtLastPage, false)) {
            if (atFavAnchor) thumb.favoriteReturnRootNorm = NormalizeFolderKey(mm::GetOuterDiskFilePath(doc.sourcePath));
            SchedulePrefetch();
            return true;
        }
    }
    FlashOsd(step > 0 ? L"Last archive/folder" : L"First archive/folder", 1.2);
    return false;
}

void ViewerApp::RotateCurrentPage(int delta) {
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
    pg.rotation = (uint8_t)(((int)pg.rotation + delta + 4) & 3);
    bool saved = false;
    if (!pg.contentHash.empty()) {
        saved = rotationStore.Set(pg.contentHash, pg.rotation);
    }
    ClearHeldFrame();
    CancelAllScrolls();
    AnchorPageScroll();
    ClampScroll();
    static const wchar_t* kLabels[4] = {
        L"Rotation reset (0\u00B0)", L"Rotated 90\u00B0 CW",
        L"Rotated 180\u00B0", L"Rotated 270\u00B0 CW"
    };
    FlashOsd((delta < 0 && pg.rotation == 3) ? L"Rotated 90\u00B0 CCW" : kLabels[pg.rotation], 1.3);
    mm::LogFmt(mm::LogLevel::Info, "Rotate page=%d delta=%d rot=%u saved=%d hash=%s",
               currentPage, delta, (unsigned)pg.rotation, saved ? 1 : 0,
               pg.contentHash.empty() ? "<none>" : pg.contentHash.substr(0, 12).c_str());
    dirty = true;
}

void ViewerApp::RotateCurrentPageCW() {
    RotateCurrentPage(1);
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
            OpenSiblingContainer(1, false, false, true);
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
        ClearHeldFrame();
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

void ViewerApp::JumpPages(int signedCount) {
    if (signedCount == 0) return;
    if (viewMode != AppViewMode::ImageView) {
        if (thumb.items.empty()) return;
        int cols = std::max(1, thumb.layout.cols);
        int base = (thumb.selected >= 0) ? thumb.selected : std::max(0, thumb.lastVisited);
        int delta = (signedCount > 0 ? 1 : -1) * cols * 3;
        SelectThumbIndex(base + delta);
        return;
    }
    if (doc.pages.empty()) return;
    int n = (int)doc.pages.size();
    int target = currentPage;
    if (signedCount > 0) {
        int lastShown = currentPage;
        if (cfg.twoPageMode != 0 && !webtoonMode) {
            int f = -1, s = -1, l = -1, r = -1;
            GetCurrentSpreadIndices(f, s, l, r);
            lastShown = std::max(currentPage, s);
        }
        if (lastShown >= n - 1) {
            if (cfg.continuousBrowsing != 0) OpenSiblingContainer(1, false, false, true);
            else FlashOsd(L"End of archive", 1.0);
            return;
        }
        target = std::min(n - 1, currentPage + signedCount);
    } else {
        if (currentPage <= 0) {
            if (cfg.continuousBrowsing != 0) OpenSiblingContainer(-1, true);
            else FlashOsd(L"Start of archive", 1.0);
            return;
        }
        target = std::max(0, currentPage + signedCount);
    }
    if (target == currentPage) return;
    if (!doc.pages[target].frame) {
        SnapshotHeldFrame();
    }
    if (!webtoonMode) SavePanLockPosition();
    currentPage = target;
    if (doc.pages[currentPage].frame) {
        ClearHeldFrame();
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

// 4. File Actions (Copy Name / Safe Recycle Loose Image)
void ViewerApp::CopyCurrentName(bool fullPath) {
    using namespace mm::app;
    std::wstring target;
    if (viewMode == AppViewMode::FolderThumbs) {
        int idx = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;
        if (idx >= 0 && idx < (int)thumb.items.size()) {
            target = fullPath ? thumb.items[idx].path : thumb.items[idx].name;
        } else {
            target = fullPath ? thumb.folderPath : GetLeafNameW(thumb.folderPath);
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
        int idx = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;
        if (idx < 0 || idx >= (int)thumb.items.size()) return;
        if (thumb.items[idx].kind != mm::ThumbItemKind::LooseImage) {
            FlashOsd(L"Delete disabled for archives/folders", 1.5);
            return;
        }
        target = thumb.items[idx].path;
        deleteThumbIdx = idx;
    } else if (viewMode == AppViewMode::ArchiveThumbs) {
        if (doc.isArchive) {
            FlashOsd(L"Delete disabled for archives", 1.5);
            return;
        }
        int idx = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;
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
    ClearHeldFrame();

    std::string err;
    if (!mm::MovePathsToRecycleBin(hwnd, { target }, err)) {
        FlashOsd(L"Recycle failed", 1.8);
        mm::LogFmt(mm::LogLevel::Error, "RecycleBin delete failed: %s", err.c_str());
        return;
    }
    mm::LogFmt(mm::LogLevel::Info, "Recycled loose image: '%s'", mm::WideToUtf8(target).c_str());
    search.sessionDeletedPaths.insert(mm::app::NormalizeFolderKey(target));

    if (deletePageIdx >= 0 && deletePageIdx < (int)doc.pages.size()) {
        doc.filePaths.erase(doc.filePaths.begin() + deletePageIdx);
        if (deletePageIdx < (int)doc.fileMetas.size()) doc.fileMetas.erase(doc.fileMetas.begin() + deletePageIdx);
        doc.pages.erase(doc.pages.begin() + deletePageIdx);
        for (size_t i = 0; i < doc.pages.size(); i++) doc.pages[i].pageIndex = (int)i;

        if (doc.pages.empty()) {
            EnterFolderThumbs(doc.parentDir, L"");
        } else {
            doc.gen = cachePool.BumpImageGen();
            doc.webtoonFullPrefetchQueued = false;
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
        if (thumb.favoritesView || !search.query.empty()) {
            int mapped = (deleteThumbIdx < (int)search.filteredMapToAll.size()) ? search.filteredMapToAll[deleteThumbIdx] : -1;
            if (mapped <= -2) {
                int ci = -(mapped + 2);
                if (ci >= 0 && ci < (int)search.crawledSubEntries.size() &&
                    search.crawledSubEntries[ci].index != -1) {
                    search.crawledSubEntries[ci].index = -1;
                    search.crawledTombstoneCount++;
                }
                search.crawledSubFrameCache.erase(ci);
                auto lit = std::find(search.crawledSubFrameLru.begin(), search.crawledSubFrameLru.end(), ci);
                if (lit != search.crawledSubFrameLru.end()) search.crawledSubFrameLru.erase(lit);
            } else if (mapped >= 0 && mapped < (int)search.allItems.size()) {
                search.allItems.erase(search.allItems.begin() + mapped);
                if (mapped < (int)search.allCells.size()) search.allCells.erase(search.allCells.begin() + mapped);
                for (size_t i = 0; i < search.allEntries.size();) {
                    if (search.allEntries[i].index == mapped) {
                        search.allEntries.erase(search.allEntries.begin() + i);
                    } else {
                        if (search.allEntries[i].index > mapped) search.allEntries[i].index--;
                        i++;
                    }
                }
            }
            if (deleteThumbIdx < (int)thumb.items.size()) thumb.items.erase(thumb.items.begin() + deleteThumbIdx);
            if (deleteThumbIdx < (int)thumb.cells.size()) thumb.cells.erase(thumb.cells.begin() + deleteThumbIdx);
            if (deleteThumbIdx < (int)search.filteredMapToAll.size()) search.filteredMapToAll.erase(search.filteredMapToAll.begin() + deleteThumbIdx);
            if (mapped >= 0) {
                for (int& mv : search.filteredMapToAll) {
                    if (mv > mapped) mv--;
                }
            }
            if (thumb.selected >= (int)thumb.items.size()) thumb.selected = (int)thumb.items.size() - 1;
            if (thumb.lastVisited == deleteThumbIdx) thumb.lastVisited = -1;
            else if (thumb.lastVisited > deleteThumbIdx) thumb.lastVisited--;
            if (thumb.favoritesView) {
                EnsureThumbStoreOpen();
                thumbStore.ApplyFavoritesIndexDelta({}, { target });
            }
            // Re-sync IME reading worker indices if a base item shifted allSearchEntries, preserving unresolved crawled reqs.
            if (mapped >= 0) {
                uint64_t newImeGen = search.imeGen.fetch_add(1, std::memory_order_acq_rel) + 1;
                QueueImeReadingsForBaseItems(newImeGen);
                std::vector<mm::ImeReadingReq> crawlReqs;
                for (size_t di = 0; di < search.crawledDirTable.dirs.size(); di++) {
                    const auto& d = search.crawledDirTable.dirs[di];
                    if (d.readingKana.empty() && mm::ContainsKanjiW(d.raw)) {
                        crawlReqs.push_back({ (int)di, {}, d.raw, true });
                    }
                }
                size_t subCount = std::min(search.crawledSubEntries.size(), search.crawledSubItems.size());
                for (size_t ci = 0; ci < subCount; ci++) {
                    if (search.crawledSubEntries[ci].index != -1 &&
                        search.crawledSubEntries[ci].nameReadKana.empty() &&
                        mm::ContainsKanjiW(search.crawledSubItems[ci].name)) {
                        crawlReqs.push_back({ -((int)ci + 2), search.crawledSubItems[ci].name, {}, false });
                    }
                }
                if (!crawlReqs.empty()) search.imeWorker.Enqueue(newImeGen, std::move(crawlReqs));
            }
            RecomputeThumbLayout();
            SyncThumbSelectionFlags();
            // Cancel in-flight thumb jobs & bump thumbViewGen so shifted indices never receive stale covers.
            // Windowed skip applies only while a search query is active (FrameTick drives lazy search loading).
            {
                std::lock_guard<std::mutex> lock(thumb.resMtx);
                thumb.completed.clear();
            }
            int vs = 0, ve = 0;
            GetVisibleThumbRange(vs, ve);
            std::vector<bool> skip;
            if (!search.query.empty()) {
                int winLo = std::max(0, vs - 5);
                int winHi = std::min((int)thumb.cells.size() - 1, ve + 15);
                skip.assign(thumb.cells.size(), true);
                for (int i = winLo; i <= winHi; i++) {
                    skip[i] = (thumb.cells[i].frame != nullptr);
                }
            } else {
                skip.resize(thumb.cells.size(), false);
                for (size_t i = 0; i < thumb.cells.size(); i++) {
                    skip[i] = (thumb.cells[i].frame != nullptr);
                }
            }
            search.lastThumbVisStart = -1;
            search.lastThumbVisEnd = -1;
            thumb.viewGen = thumbPool.ResetAndEnqueue(thumb.items, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
            for (size_t i = 0; i < thumb.cells.size(); i++) {
                if (!thumb.cells[i].frame || thumb.cells[i].thumbKey == 0) {
                    thumb.cells[i].thumbKey = (thumb.viewGen << 32) | (uint64_t)i;
                }
            }
            UpdateWindowTitle();
        } else {
            EnterFolderThumbs(thumb.folderPath, L"");
        }
    }
    FlashOsd(L"Recycled: " + leaf, 2.2);
    dirty = true;
}
