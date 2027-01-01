#include "app_navigation.h"
#include "logger.h"
#include "path_sort.h"
#include "shell_os.h"

#include <objbase.h>

#include <algorithm>
#include <chrono>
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
    if (mm::IsVirtualArchivePathW(path)) return false;
    DWORD a = GetFileAttributesW(path.c_str());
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
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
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

std::vector<std::wstring> ListFolderImages(const std::wstring& folder) {
    std::vector<std::wstring> paths;
    std::vector<std::pair<uint64_t, uint64_t>> metas;
    ListFolderImagesWithMeta(folder, paths, metas);
    return paths;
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

// 3. Archive / Folder Opening, Sibling Hopping & Page Stepping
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
        EnsureArchiveInitialized();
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
    thumbContainerView = false;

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
        if (profileStartup) {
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

    if (initialEncrypted) {
        FlashOsd(L"Password-protected archive (unsupported)", 3.0);
    } else if (cfg.showOsd != 0) {
        archiveOsdUntilSec = mm::GetMonotonicTimeSec() + 5.0;
        osdFlashUntilSec = 0.0;
        osdFlashText.clear();
    } else {
        archiveOsdUntilSec = 0.0;
        osdFlashUntilSec = 0.0;
        osdFlashText.clear();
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
    currentPage = initIdx;
    scrollX = scrollY = 0.0;
    userZoom = 1.0;
    webtoonMode = webtoonManualMode;
    webtoonAutoTriggered = false;
    webtoonPageLockedToStep = false;
    heldFrameValid = false;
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

bool ViewerApp::OpenSiblingContainer(int delta, bool startAtLastPage, bool allowFolderThumbs, bool enterNestedFromOuter) {
    using namespace mm::app;
    if (doc.sourcePath.empty() || delta == 0) return false;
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
                EnterFolderThumbs(cand, L"");
                if (!thumbItems.empty()) FlashOsd(GetLeafNameW(cand), 1.3);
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
    heldFrameValid = false;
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
    // Freeze TrimThumbPreloads & speculative preloads while Ctrl+F search is active so typos/0-match queries never wipe warm caches!
    if (searchBarOpen && (!searchQuery.empty() || thumbItems.empty())) return;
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
    float topOffset = searchBarOpen ? mm::kThumbSearchBarHeightPx : 0.0f;
    thumbLayout = mm::ComputeThumbGridLayout(
        vw, cfg.thumbColumn,
        cfg.thumbWidth, cfg.thumbHeight, 34, 10, (int)thumbItems.size());
    if (thumbLayout.totalH + topOffset > (float)renderer.ViewportH() + 1.0f && vw > 220) {
        thumbLayout = mm::ComputeThumbGridLayout(
            vw - (int)mm::kThumbScrollbarWidthPx, cfg.thumbColumn,
            cfg.thumbWidth, cfg.thumbHeight, 34, 10, (int)thumbItems.size());
    }
    if (topOffset > 0.0f) {
        for (auto& c : thumbLayout.cells) {
            c.cellY += topOffset;
            c.imgBoxY += topOffset;
            c.labelY += topOffset;
        }
        thumbLayout.totalH += topOffset;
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

    double baseY = (smooth && cfg.thSmoothScroll != 0) ? (thumbScrollY + thumbScroller.RemainingY()) : thumbScrollY;
    double topPad = searchBarOpen ? (double)mm::kThumbSearchBarHeightPx + 4.0 : 4.0;
    double targetY = baseY;
    if (c.cellY - topPad < baseY) {
        targetY = (double)c.cellY - topPad;
    } else if (c.cellY + c.cellH + 10.0 > baseY + vh) {
        targetY = (double)c.cellY + (double)c.cellH + 10.0 - vh;
    }
    targetY = std::clamp(targetY, 0.0, maxY);

    if (std::fabs(targetY - baseY) < 0.5) return;
    if (smooth && cfg.thSmoothScroll != 0) {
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
    if (viewMode == AppViewMode::FolderThumbs && !thumbFavoritesView && !thumbFolderPath.empty()) {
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
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumbContainerView = false;
    thumbFavoritesView = false;
    if (enteredFromFavorites && !IsSameOrAncestorKey(favoriteReturnRootNorm, NormalizeFolderKey(folderPath))) {
        enteredFromFavorites = false;
        favoriteReturnRootNorm.clear();
    }
    heldFrameValid = false;
    thumbScrollBarHover = false;
    thumbScrollBarDrag = false;
    CancelAllScrolls();
    thumbScroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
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
    for (size_t i = 0; i < thumbCells.size(); i++) {
        thumbCells[i].thumbKey = (thumbViewGen << 32) | (uint64_t)i;
    }
    // Store immutable unfiltered snapshot for instant, zero-eviction Ctrl+F search!
    allThumbItems = thumbItems;
    allThumbCells = thumbCells;
    allDirTable.Clear();
    allSearchEntries.clear();
    allSearchEntries.reserve(allThumbItems.size());
    filteredMapToAll.resize(allThumbItems.size());
    for (size_t i = 0; i < allThumbItems.size(); i++) {
        allSearchEntries.push_back(mm::MakeCompactSearchEntry((int)i, -1, allThumbItems[i].name));
        filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    ScheduleThumbArchivePreloads();
    QueueImeReadingsForBaseItems(imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    if (thumbItems.empty()) {
        FlashOsd(L"Empty folder: " + GetLeafNameW(thumbFolderPath), 2.5);
    }
    mm::LogFmt(mm::LogLevel::Info, "Entered FolderThumbs '%s' items=%zu sel=%d vis=[%d..%d]",
               mm::WideToUtf8(thumbFolderPath).c_str(), thumbItems.size(), thumbSelected, vs, ve);
    UpdateWindowTitle();
    dirty = true;
}

bool ViewerApp::IsFavoritePath(const std::wstring& path) const {
    if (path.empty()) return false;
    std::wstring key = mm::app::NormalizeFolderKey(path);
    for (const auto& f : cfg.favoritePaths) {
        if (mm::app::NormalizeFolderKey(f) == key) return true;
    }
    return false;
}

bool ViewerApp::IsPathInsideFavorites(const std::wstring& path) const {
    if (path.empty()) return false;
    std::wstring diskPath = mm::GetOuterDiskFilePath(path);
    std::wstring key = mm::app::NormalizeFolderKey(diskPath);
    for (const auto& f : cfg.favoritePaths) {
        std::wstring fKey = mm::app::NormalizeFolderKey(f);
        if (fKey.empty()) continue;
        if (mm::app::IsSameOrAncestorKey(fKey, key)) return true;
        if (fKey.size() == 3 && fKey[2] == L'\\' &&
            key.size() >= 3 && key.compare(0, 3, fKey) == 0) {
            return true;
        }
    }
    return false;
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
    if (!smokeTest) mm::SaveConfigIni(configPath, cfg);
    SyncMenuChecks();
    FlashOsd((removed ? L"Removed from Favorites: " : L"Added to Favorites: ") + mm::app::GetLeafNameW(path), 1.8);
    if (viewMode == AppViewMode::FolderThumbs && thumbFavoritesView) {
        EnterFavoritesThumbs();
    }
}

void ViewerApp::ToggleFavoriteCurrent() {
    std::wstring target;
    if (viewMode == AppViewMode::FolderThumbs) {
        if (thumbSelected >= 0 && thumbSelected < (int)thumbItems.size()) {
            if (thumbItems[thumbSelected].kind == mm::ThumbItemKind::LooseImage) {
                FlashOsd(L"Only folders and archives can be favorited", 1.5);
                return;
            }
            target = thumbItems[thumbSelected].path;
        } else if (!thumbFavoritesView && !thumbContainerView) {
            target = thumbFolderPath;
        } else if (thumbContainerView) {
            target = thumbFolderPath;
        }
    } else if (!doc.sourcePath.empty()) {
        target = doc.sourcePath;
    }
    if (!target.empty()) ToggleFavoritePath(target);
}

void ViewerApp::EnterFavoritesThumbs(const std::wstring& selectPath) {
    using namespace mm::app;
    EnsureThumbStoreOpen();
    EnsureArchiveInitialized();
    SaveCurrentThumbScroll();
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumbContainerView = false;
    thumbFavoritesView = true;
    enteredFromFavorites = false;
    favoriteReturnRootNorm.clear();
    heldFrameValid = false;
    thumbScrollBarHover = false;
    thumbScrollBarDrag = false;
    CancelAllScrolls();
    thumbScroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
    renderer.ClearThumbTextures();
    thumbPool.CancelAll();
    cachePool.BumpImageGen();
    cachePool.BumpThumbPreloadGen();
    cachePool.CancelParentWarm();
    thumbPreloadedT1.clear();
    thumbPreloadedT2.clear();
    lastThumbVisStart = lastThumbVisEnd = lastThumbFocusIdx = -1;
    {
        std::lock_guard<std::mutex> lock(thumbResMtx);
        thumbCompleted.clear();
    }

    thumbFolderPath.clear();
    viewMode = AppViewMode::FolderThumbs;
    thumbItems.clear();
    thumbCells.clear();
    thumbSelected = -1;
    thumbLastVisited = -1;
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
            thumbLastVisited = (int)thumbItems.size();
        }
        thumbItems.push_back(std::move(it));
        thumbCells.push_back(std::move(ci));
    }

    thumbHits = 0;
    thumbMisses = 0;
    thumbEnterTimeSec = mm::GetMonotonicTimeSec();
    smokeThumbsLogged = false;
    RecomputeThumbLayout();
    SyncThumbSelectionFlags();
    thumbScrollY = 0.0;
    EnsureThumbSelectedVisible(false);

    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve);
    for (size_t i = 0; i < thumbCells.size(); i++) {
        thumbCells[i].thumbKey = (thumbViewGen << 32) | (uint64_t)i;
    }
    allThumbItems = thumbItems;
    allThumbCells = thumbCells;
    allDirTable.Clear();
    allSearchEntries.clear();
    allSearchEntries.reserve(allThumbItems.size());
    filteredMapToAll.resize(allThumbItems.size());
    for (size_t i = 0; i < allThumbItems.size(); i++) {
        int di = allDirTable.Intern(allThumbItems[i].relDir);
        allSearchEntries.push_back(mm::MakeCompactSearchEntry((int)i, di, allThumbItems[i].name));
        filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    QueueImeReadingsForBaseItems(imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    StartFavoritesIndexLoadAndReconcile();
    if (thumbItems.empty()) {
        FlashOsd(L"No favorites yet \u2014 press X or right-click a folder/zip to add", 3.0);
    }
    SyncMenuChecks();
    UpdateWindowTitle();
    dirty = true;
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
    heldFrameValid = false;
    thumbScrollBarHover = false;
    thumbScrollBarDrag = false;
    CancelAllScrolls();
    thumbScroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
    renderer.ClearThumbTextures();
    thumbPool.CancelAll();
    cachePool.BumpImageGen();
    cachePool.BumpThumbPreloadGen();
    cachePool.CancelParentWarm();
    SwitchActiveCacheFolder(GetParentDirW(mm::GetOuterDiskFilePath(outerArchivePath)));
    thumbPreloadedT1.clear();
    thumbPreloadedT2.clear();
    lastThumbVisStart = lastThumbVisEnd = lastThumbFocusIdx = -1;
    {
        std::lock_guard<std::mutex> lock(thumbResMtx);
        thumbCompleted.clear();
    }

    thumbContainerView = true;
    thumbFolderPath = outerArchivePath;
    viewMode = AppViewMode::FolderThumbs;
    thumbItems = mm::ListNestedArchiveThumbItems(outerArchivePath, *res, std::max(cfg.thumbWidth, cfg.thumbHeight));
    thumbCells.clear();
    thumbCells.reserve(thumbItems.size());
    thumbSelected = -1;
    thumbLastVisited = -1;
    for (size_t i = 0; i < thumbItems.size(); i++) {
        mm::ThumbCellInput ci;
        ci.thumbKey = ((uint64_t)(i + 1) << 32) | 1ULL;
        ci.label = thumbItems[i].name;
        ci.badge = thumbItems[i].badge;
        ci.isArchive = (thumbItems[i].kind == mm::ThumbItemKind::Archive);
        if (!selectChildPath.empty() && _wcsicmp(thumbItems[i].path.c_str(), selectChildPath.c_str()) == 0) {
            thumbLastVisited = (int)i;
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
    thumbScrollY = (sit != savedThumbScrollY.end()) ? sit->second : 0.0;
    ClampThumbScroll();
    EnsureThumbSelectedVisible(false);

    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve);
    for (size_t i = 0; i < thumbCells.size(); i++) {
        thumbCells[i].thumbKey = (thumbViewGen << 32) | (uint64_t)i;
    }
    allThumbItems = thumbItems;
    allThumbCells = thumbCells;
    allDirTable.Clear();
    allSearchEntries.clear();
    allSearchEntries.reserve(allThumbItems.size());
    filteredMapToAll.resize(allThumbItems.size());
    for (size_t i = 0; i < allThumbItems.size(); i++) {
        allSearchEntries.push_back(mm::MakeCompactSearchEntry((int)i, -1, allThumbItems[i].name));
        filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    QueueImeReadingsForBaseItems(imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    UpdateWindowTitle();
    dirty = true;
}

void ViewerApp::EnterArchiveThumbs() {
    if (doc.pages.empty()) return;
    EnsureThumbStoreOpen();
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumbContainerView = false;
    thumbFavoritesView = false;
    heldFrameValid = false;
    thumbScrollBarHover = false;
    thumbScrollBarDrag = false;
    CancelAllScrolls();
    thumbScroller.Cancel();
    ResetAllAnimTracks();
    renderer.ClearAnimSlots();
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
    allThumbItems = thumbItems;
    allThumbCells = thumbCells;
    allDirTable.Clear();
    allSearchEntries.clear();
    allSearchEntries.reserve(allThumbItems.size());
    filteredMapToAll.resize(allThumbItems.size());
    for (size_t i = 0; i < allThumbItems.size(); i++) {
        allSearchEntries.push_back(mm::MakeCompactSearchEntry((int)i, -1, allThumbItems[i].name));
        filteredMapToAll[i] = (int)i;
    }
    SeedImeCacheFromStore();
    QueueImeReadingsForBaseItems(imeGen.fetch_add(1, std::memory_order_acq_rel) + 1);
    UpdateWindowTitle();
    dirty = true;
}

void ViewerApp::ReturnToImageView(int pageIdx) {
    CloseSearchBar(false);
    CancelRecursiveSearchCrawl();
    thumbContainerView = false;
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
    mm::ThumbItem it = thumbItems[thumbSelected];
    bool wasContainerView = thumbContainerView;
    bool wasFavoritesView = thumbFavoritesView;
    CloseSearchBar(false);
    if (wasFavoritesView) {
        enteredFromFavorites = true;
        // OpenPath opens a loose image's parent folder as doc.sourcePath, so anchor return root there.
        std::wstring retRoot = (it.kind == mm::ThumbItemKind::LooseImage)
            ? mm::app::GetParentDirW(it.path)
            : it.path;
        favoriteReturnRootNorm = mm::app::NormalizeFolderKey(retRoot);
    }
    if (viewMode == AppViewMode::ArchiveThumbs) {
        ReturnToImageView(it.pageIndex >= 0 ? it.pageIndex : thumbSelected);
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
        if (enteredFromFavorites && NormalizeFolderKey(doc.sourcePath) == favoriteReturnRootNorm) {
            EnterFavoritesThumbs(doc.sourcePath);
            return;
        }
        std::wstring cur = TrimTrailingSlashesW(doc.sourcePath);
        std::wstring parent = GetParentDirW(cur);
        EnterFolderThumbs(parent, cur);
    } else if (viewMode == AppViewMode::FolderThumbs) {
        if (thumbFavoritesView) {
            FlashOsd(L"Already in Favorites", 1.0);
            return;
        }
        if (thumbContainerView) {
            std::wstring cur = thumbFolderPath;
            if (mm::IsVirtualArchivePathW(cur)) {
                EnterContainerThumbs(mm::GetVirtualOuterPath(cur), cur);
            } else {
                EnterFolderThumbs(GetParentDirW(cur), cur);
            }
            return;
        }
        if (enteredFromFavorites && NormalizeFolderKey(thumbFolderPath) == favoriteReturnRootNorm) {
            EnterFavoritesThumbs(thumbFolderPath);
            return;
        }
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
    if (viewMode != AppViewMode::FolderThumbs || thumbContainerView || thumbFavoritesView || thumbFolderPath.empty() || delta == 0) return false;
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
        if (thumbFavoritesView) EnterFavoritesThumbs(keepPath);
        else if (thumbContainerView) EnterContainerThumbs(thumbFolderPath, keepPath);
        else EnterFolderThumbs(thumbFolderPath, keepPath);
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
        // Mirror decoded cover into the immutable search backing store so clearing Ctrl+F stays instant!
        if (m.index < (int)filteredMapToAll.size()) {
            int mapped = filteredMapToAll[m.index];
            if (mapped >= 0 && mapped < (int)allThumbCells.size()) {
                allThumbCells[mapped].frame = m.frame;
            } else if (mapped <= -2) {
                int ci = -(mapped + 2);
                if (ci >= 0 && ci < (int)crawledSubItems.size()) {
                    crawledSubFrameCache[ci] = m.frame;
                    auto lit = std::find(crawledSubFrameLru.begin(), crawledSubFrameLru.end(), ci);
                    if (lit != crawledSubFrameLru.end()) crawledSubFrameLru.erase(lit);
                    crawledSubFrameLru.push_back(ci);
                    while (crawledSubFrameLru.size() > 300) {
                        int oldCi = crawledSubFrameLru.front();
                        crawledSubFrameLru.pop_front();
                        crawledSubFrameCache.erase(oldCi);
                    }
                }
            }
        }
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

// 4b. Ctrl+F Everything-Style Thumbnail Search Bar & Non-Destructive Recursive Crawl
namespace {

LRESULT CALLBACK SearchEditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<ViewerApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!app || !app->origSearchEditProc) return DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_KEYDOWN) {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (wp == VK_ESCAPE) {
            app->CloseSearchBar(true);
            return 0;
        }
        if (wp == VK_RETURN || wp == VK_DOWN) {
            SetFocus(app->hwnd);
            if (!app->thumbItems.empty() && app->thumbSelected < 0) {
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
    return CallWindowProcW(app->origSearchEditProc, hwnd, msg, wp, lp);
}

} // namespace

bool ViewerApp::IsSearchActive() const {
    return searchBarOpen && !searchQuery.empty();
}

void ViewerApp::LayoutSearchEditControl() {
    if (!searchEditHwnd) return;
    if (!searchBarOpen || viewMode == AppViewMode::ImageView) {
        ShowWindow(searchEditHwnd, SW_HIDE);
        return;
    }
    auto r = mm::ComputeThumbSearchBarRects(renderer.ViewportW());
    MoveWindow(searchEditHwnd, (int)r.inputX, (int)r.inputY,
               std::max(40, (int)r.inputW), std::max(18, (int)r.inputH), TRUE);
    ShowWindow(searchEditHwnd, SW_SHOW);
}

void ViewerApp::OpenSearchBar() {
    if (viewMode == AppViewMode::ImageView) return;
    if (!searchEditHwnd) {
        searchEditBrush = CreateSolidBrush(RGB(36, 41, 51));
        searchEditFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        searchEditHwnd = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | ES_AUTOHSCROLL | ES_LEFT,
            16, 8, 300, 22,
            hwnd, (HMENU)(UINT_PTR)IDC_THUMB_SEARCH_EDIT,
            GetModuleHandleW(nullptr), nullptr);
        if (searchEditHwnd) {
            SendMessageW(searchEditHwnd, WM_SETFONT, (WPARAM)searchEditFont, TRUE);
            SendMessageW(searchEditHwnd, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(2, 2));
            SetWindowLongPtrW(searchEditHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            origSearchEditProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(searchEditHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(SearchEditSubclassProc)));
        }
    }
    bool wasOpen = searchBarOpen;
    searchBarOpen = true;
    searchSubfolders = (cfg.thumbSearchSubfolders != 0);
    if (!wasOpen) {
        SaveCurrentThumbScroll();
        RecomputeThumbLayout();
    }
    LayoutSearchEditControl();
    if (searchEditHwnd) {
        SetFocus(searchEditHwnd);
        SendMessageW(searchEditHwnd, EM_SETSEL, 0, -1);
    }
    if (thumbFavoritesView) {
        if (!crawlStarted) {
            StartFavoritesIndexLoadAndReconcile();
        }
        if (!favIndexReady.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(favSnapMtx);
            favSnapCv.wait_for(lock, std::chrono::milliseconds(1500), [&]() {
                return favIndexReady.load(std::memory_order_acquire) || !crawlStarted;
            });
        }
        DrainFavoritesIndexSnapshot();
    } else if (searchSubfolders && viewMode == AppViewMode::FolderThumbs && !thumbContainerView && !crawlStarted) {
        StartRecursiveSearchCrawl();
    }
    dirty = true;
}

void ViewerApp::CloseSearchBar(bool restoreFocus) {
    bool wasOpen = searchBarOpen;
    bool hadQuery = !searchQuery.empty();
    searchBarOpen = false;
    searchClearHover = false;
    searchSubHover = false;
    searchQuery.clear();
    if (searchEditHwnd) {
        SetWindowTextW(searchEditHwnd, L"");
        ShowWindow(searchEditHwnd, SW_HIDE);
        if (restoreFocus && hwnd) SetFocus(hwnd);
    }
    if (hadQuery && viewMode != AppViewMode::ImageView) {
        thumbItems = allThumbItems;
        thumbCells = allThumbCells;
        filteredMapToAll.resize(allThumbItems.size());
        for (size_t i = 0; i < allThumbItems.size(); i++) filteredMapToAll[i] = (int)i;
        thumbSelected = -1;
        SyncThumbSelectionFlags();
    }
    if (wasOpen) {
        RecomputeThumbLayout();
        if (viewMode == AppViewMode::FolderThumbs && !thumbFolderPath.empty()) {
            auto sit = savedThumbScrollY.find(mm::app::NormalizeFolderKey(thumbFolderPath));
            if (sit != savedThumbScrollY.end()) {
                thumbScrollY = sit->second;
                ClampThumbScroll();
            }
        }
        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        std::vector<bool> skip(thumbCells.size(), false);
        for (size_t i = 0; i < thumbCells.size(); i++) skip[i] = (thumbCells[i].frame != nullptr);
        thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
        if (hadQuery && viewMode == AppViewMode::FolderThumbs) ScheduleThumbArchivePreloads();
        dirty = true;
    }
}

void ViewerApp::ClearSearchQuery() {
    if (!searchEditHwnd) return;
    SetWindowTextW(searchEditHwnd, L"");
    SetFocus(searchEditHwnd);
}

void ViewerApp::ToggleSearchSubfolders() {
    searchSubfolders = !searchSubfolders;
    cfg.thumbSearchSubfolders = searchSubfolders ? 1 : 0;
    if (searchSubfolders && viewMode == AppViewMode::FolderThumbs && !thumbContainerView && !crawlStarted) {
        StartRecursiveSearchCrawl();
    }
    ApplySearchFilter(true);
    if (searchEditHwnd) SetFocus(searchEditHwnd);
}

void ViewerApp::SeedImeCacheFromStore() {
    if (imeCacheSeeded.load(std::memory_order_acquire)) return;
    if (!thumbStore.IsOpen()) return;
    auto pairs = thumbStore.LoadAllImeReadings();
    if (!pairs.empty()) imeWorker.SeedCache(pairs);
    imeCacheSeeded.store(true, std::memory_order_release);
}

void ViewerApp::CancelRecursiveSearchCrawl() {
    crawlGen.fetch_add(1, std::memory_order_acq_rel);
    favSnapCv.notify_all();
    if (crawlThread.joinable()) crawlThread.join();
    {
        std::lock_guard<std::mutex> lock(crawlMtx);
        crawlPendingBatch.clear();
        crawlPendingDeletePaths.clear();
    }
    {
        std::lock_guard<std::mutex> lock(favSnapMtx);
        pendingFavSnapshot.reset();
    }
    favIndexReady.store(false, std::memory_order_release);
    crawlRootFolder.clear();
    crawlStarted = false;
    crawlComplete = false;
    crawledSubItems.clear();
    crawledDirTable.Clear();
    crawledSubEntries.clear();
    crawledSubFrameCache.clear();
    crawledSubFrameLru.clear();
}

void ViewerApp::StartFavoritesIndexLoadAndReconcile() {
    if (viewMode != AppViewMode::FolderThumbs || !thumbFavoritesView) return;
    CancelRecursiveSearchCrawl();
    crawlRootFolder = L"::FAVORITES::";
    crawlStarted = true;
    crawlComplete = false;
    favIndexReady.store(false, std::memory_order_release);

    std::vector<std::wstring> roots;
    for (const auto& fp : cfg.favoritePaths) {
        if (mm::app::IsDirectoryW(fp)) roots.push_back(mm::app::TrimTrailingSlashesW(fp));
    }
    if (roots.empty()) {
        favIndexReady.store(true, std::memory_order_release);
        crawlComplete = true;
        favSnapCv.notify_all();
        return;
    }

    uint64_t gen = crawlGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    int maxDim = std::max(cfg.thumbWidth, cfg.thumbHeight);
    crawlThread = std::thread([this, roots, maxDim, gen]() {
        auto cancelled = [&]() {
            return crawlGen.load(std::memory_order_acquire) != gen;
        };
        double t0 = mm::GetMonotonicTimeSec();
        EnsureThumbStoreOpen();

        // Phase A: Load cached MS-IME readings + persisted favorites_index rows off the UI thread.
        auto imePairs = thumbStore.LoadAllImeReadings();
        std::unordered_map<std::wstring, std::wstring> imeMap;
        imeMap.reserve(imePairs.size() + 64);
        for (const auto& kv : imePairs) imeMap[kv.first] = kv.second;
        if (!imePairs.empty()) {
            imeWorker.SeedCache(imePairs);
            imeCacheSeeded.store(true, std::memory_order_release);
        }

        auto existingRows = thumbStore.LoadFavoritesIndex(roots);
        if (cancelled()) {
            favIndexReady.store(true, std::memory_order_release);
            favSnapCv.notify_all();
            return;
        }

        auto snap = std::make_unique<FavIndexSnapshot>();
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
                favIndexReady.store(true, std::memory_order_release);
                favSnapCv.notify_all();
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
            std::lock_guard<std::mutex> lock(favSnapMtx);
            if (!cancelled()) {
                pendingFavSnapshot = std::move(snap);
            }
            favIndexReady.store(true, std::memory_order_release);
        }
        favSnapCv.notify_all();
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
                    std::lock_guard<std::mutex> lock(crawlMtx);
                    for (auto& p : uiDels) crawlPendingDeletePaths.push_back(std::move(p));
                    for (auto& it : uiAdds) crawlPendingBatch.push_back(std::move(it));
                }
                uiDels.clear();
                uiAdds.clear();
                if (hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 0);
            };

            bool fullyOk = mm::CrawlSingleRootThumbItemsRecursive(
                roots[ri], prefixes[ri], maxDim, &crawlGen, gen, 12, 1000000, true, false,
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
                        thumbStore.ApplyFavoritesIndexDelta(upserts, {}, &crawlGen, gen);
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
                thumbStore.ApplyFavoritesIndexDelta(upserts, deletes, &crawlGen, gen);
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
    if (viewMode != AppViewMode::FolderThumbs || thumbContainerView) return;
    if (thumbFavoritesView) {
        StartFavoritesIndexLoadAndReconcile();
        return;
    }
    if (thumbFolderPath.empty()) return;
    CancelRecursiveSearchCrawl();
    crawlRootFolder = thumbFolderPath;
    crawlStarted = true;
    crawlComplete = false;
    favIndexReady.store(true, std::memory_order_release);
    uint64_t gen = crawlGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    int maxDim = std::max(cfg.thumbWidth, cfg.thumbHeight);
    std::wstring root = thumbFolderPath;
    crawlThread = std::thread([this, root, maxDim, gen]() {
        mm::CrawlFolderThumbItemsRecursive(
            root, maxDim, &crawlGen, gen, 12, 1000000,
            [this, gen](std::vector<mm::ThumbItem>&& batch) {
                if (crawlGen.load(std::memory_order_acquire) != gen) return;
                {
                    std::lock_guard<std::mutex> lock(crawlMtx);
                    for (auto& it : batch) crawlPendingBatch.push_back(std::move(it));
                }
                if (hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 0);
            },
            true, false);
        if (crawlGen.load(std::memory_order_acquire) == gen) {
            if (hwnd) PostMessageW(hwnd, WM_APP_SEARCH_BATCH, (WPARAM)gen, 1);
        }
    });
}

void ViewerApp::DrainFavoritesIndexSnapshot() {
    std::unique_ptr<FavIndexSnapshot> snap;
    {
        std::lock_guard<std::mutex> lock(favSnapMtx);
        snap = std::move(pendingFavSnapshot);
    }
    if (!snap) return;
    if (snap->gen != crawlGen.load(std::memory_order_acquire)) return;

    crawledSubItems = std::move(snap->items);
    crawledDirTable = std::move(snap->dirTable);
    crawledSubEntries = std::move(snap->entries);
    crawledSubFrameCache.clear();
    crawledSubFrameLru.clear();

    if (!snap->imeReqs.empty()) {
        uint64_t g = imeGen.load(std::memory_order_acquire);
        imeWorker.Enqueue(g, std::move(snap->imeReqs));
    }
    if (searchBarOpen && searchSubfolders && !searchQuery.empty()) {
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
        std::lock_guard<std::mutex> lock(crawlMtx);
        batch.swap(crawlPendingBatch);
        delPaths.swap(crawlPendingDeletePaths);
    }

    bool changed = false;
    if (!delPaths.empty()) {
        std::unordered_set<std::wstring> delSet;
        delSet.reserve(delPaths.size() + 8);
        for (const auto& p : delPaths) delSet.insert(mm::app::NormalizeFolderKey(p));
        for (size_t i = 0; i < crawledSubItems.size(); i++) {
            if (crawledSubEntries[i].index == -1) continue;
            if (delSet.count(mm::app::NormalizeFolderKey(crawledSubItems[i].path)) != 0) {
                crawledSubEntries[i].index = -1;
                changed = true;
            }
        }
    }

    if (!batch.empty()) {
        std::vector<mm::ImeReadingReq> imeReqs;
        for (auto& it : batch) {
            int subIdx = (int)crawledSubItems.size();
            size_t prevDirs = crawledDirTable.dirs.size();
            int dirIdx = crawledDirTable.Intern(it.relDir);
            if (dirIdx >= 0 && crawledDirTable.dirs.size() > prevDirs && mm::ContainsKanjiW(it.relDir)) {
                imeReqs.push_back({ dirIdx, {}, it.relDir, true });
            }
            if (mm::ContainsKanjiW(it.name)) {
                imeReqs.push_back({ -(subIdx + 2), it.name, {}, false });
            }
            crawledSubEntries.push_back(mm::MakeCompactSearchEntry(-(subIdx + 2), dirIdx, it.name));
            it.relDir.clear();
            crawledSubItems.push_back(std::move(it));
        }
        changed = true;
        if (!imeReqs.empty()) {
            uint64_t g = imeGen.load(std::memory_order_acquire);
            imeWorker.Enqueue(g, std::move(imeReqs));
        }
    }

    if (changed) {
        if (searchBarOpen && searchSubfolders && !searchQuery.empty()) {
            searchRefilterPending = true;
        } else {
            dirty = true;
        }
    }
}

void ViewerApp::QueueImeReadingsForBaseItems(uint64_t gen) {
    imeWorker.SetGeneration(gen);
    {
        std::lock_guard<std::mutex> lock(imeResMtx);
        imeCompletedBatches.clear();
    }
    std::vector<mm::ImeReadingReq> reqs;
    reqs.reserve(allThumbItems.size());
    for (size_t i = 0; i < allThumbItems.size(); i++) {
        if (mm::ContainsKanjiW(allThumbItems[i].name) || mm::ContainsKanjiW(allThumbItems[i].relDir)) {
            reqs.push_back({ (int)i, allThumbItems[i].name, allThumbItems[i].relDir, false });
        }
    }
    if (!reqs.empty()) imeWorker.Enqueue(gen, std::move(reqs));
}

void ViewerApp::DrainImeReadings() {
    std::vector<std::pair<uint64_t, std::vector<mm::ImeReadingResult>>> batches;
    {
        std::lock_guard<std::mutex> lock(imeResMtx);
        batches.swap(imeCompletedBatches);
    }
    uint64_t curGen = imeGen.load(std::memory_order_acquire);
    bool updated = false;
    std::vector<std::pair<std::wstring, std::wstring>> persistPairs;
    for (auto& [g, list] : batches) {
        if (g != curGen) continue;
        for (const auto& r : list) {
            if (r.isDir) {
                if (r.code >= 0 && r.code < (int)crawledDirTable.dirs.size() && !r.relDirReading.empty()) {
                    crawledDirTable.SetReading(r.code, r.relDirReading);
                    updated = true;
                }
                if (r.relDirIsNew && !r.relDirOrig.empty() && !r.relDirReading.empty()) {
                    persistPairs.emplace_back(r.relDirOrig, r.relDirReading);
                }
            } else if (r.code >= 0 && r.code < (int)allSearchEntries.size()) {
                if (!r.nameReading.empty()) {
                    mm::SetCompactSearchEntryReading(allSearchEntries[r.code], r.nameReading);
                    updated = true;
                }
                if (!r.relDirReading.empty() && allSearchEntries[r.code].dirIdx >= 0) {
                    allDirTable.SetReading(allSearchEntries[r.code].dirIdx, r.relDirReading);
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
                if (ci < crawledSubEntries.size() && !r.nameReading.empty()) {
                    mm::SetCompactSearchEntryReading(crawledSubEntries[ci], r.nameReading);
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
    if (updated && searchBarOpen && !searchQuery.empty()) {
        searchRefilterPending = true;
    }
}

void ViewerApp::OnSearchEditTextChanged() {
    if (!searchEditHwnd) return;
    int len = GetWindowTextLengthW(searchEditHwnd);
    std::wstring txt;
    if (len > 0) {
        txt.resize((size_t)len);
        GetWindowTextW(searchEditHwnd, txt.data(), len + 1);
    }
    if (txt == searchQuery) return;
    searchQuery = std::move(txt);
    ApplySearchFilter(true);
}

void ViewerApp::EnsureVisibleSearchThumbsLoaded() {
    if (viewMode == AppViewMode::ImageView || thumbItems.empty()) return;
    int vs = 0, ve = 0;
    GetVisibleThumbRange(vs, ve);
    int winLo = std::max(0, vs - 5);
    int winHi = std::min((int)thumbItems.size() - 1, ve + 15);
    if (vs == lastSearchThumbVisStart && ve == lastSearchThumbVisEnd) return;
    lastSearchThumbVisStart = vs;
    lastSearchThumbVisEnd = ve;

    bool anyMissing = false;
    for (int i = winLo; i <= winHi; i++) {
        if (!thumbCells[i].frame) { anyMissing = true; break; }
    }
    if (!anyMissing) return;

    std::vector<bool> skip(thumbCells.size(), true);
    for (int i = winLo; i <= winHi; i++) {
        skip[i] = (thumbCells[i].frame != nullptr);
    }
    thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
}

void ViewerApp::ApplySearchFilter(bool resetScroll) {
    if (viewMode == AppViewMode::ImageView) return;
    searchRefilterPending = false;
    double t0 = mm::GetMonotonicTimeSec();
    mm::SearchQuery q = mm::ParseThumbSearchQuery(searchQuery);
    size_t totalCount = allThumbItems.size();
    if (q.Empty()) {
        thumbItems = allThumbItems;
        thumbCells = allThumbCells;
        filteredMapToAll.resize(allThumbItems.size());
        for (size_t i = 0; i < allThumbItems.size(); i++) filteredMapToAll[i] = (int)i;
    } else {
        bool useSub = (searchSubfolders && !thumbContainerView && viewMode == AppViewMode::FolderThumbs);
        if (useSub) totalCount += crawledSubItems.size();
        auto matched = mm::FilterCompactSearchEntriesDual(
            q, allSearchEntries, &allDirTable,
            useSub ? &crawledSubEntries : nullptr,
            useSub ? &crawledDirTable : nullptr,
            1500);
        thumbItems.clear();
        thumbCells.clear();
        filteredMapToAll.clear();
        thumbItems.reserve(matched.size());
        thumbCells.reserve(matched.size());
        filteredMapToAll.reserve(matched.size());
        for (int code : matched) {
            if (code >= 0 && code < (int)allThumbItems.size()) {
                thumbItems.push_back(allThumbItems[code]);
                thumbCells.push_back(allThumbCells[code]);
                filteredMapToAll.push_back(code);
            } else if (code <= -2) {
                size_t ci = (size_t)(-(code + 2));
                if (ci < crawledSubItems.size()) {
                    mm::ThumbItem ti = crawledSubItems[ci];
                    int di = crawledSubEntries[ci].dirIdx;
                    if (di >= 0 && (size_t)di < crawledDirTable.dirs.size()) {
                        ti.relDir = crawledDirTable.dirs[di].raw;
                    }
                    mm::ThumbCellInput cell;
                    cell.thumbKey = (thumbViewGen << 32) | 0x80000000ULL | (uint64_t)ci;
                    cell.label = ti.name;
                    cell.subLabel = ti.relDir;
                    cell.badge = ti.badge;
                    cell.isFolder = (ti.kind == mm::ThumbItemKind::Folder);
                    cell.isArchive = (ti.kind == mm::ThumbItemKind::Archive);
                    auto fit = crawledSubFrameCache.find((int)ci);
                    if (fit != crawledSubFrameCache.end()) cell.frame = fit->second;
                    thumbItems.push_back(std::move(ti));
                    thumbCells.push_back(std::move(cell));
                    filteredMapToAll.push_back(code);
                }
            }
        }
    }
    thumbSelected = -1;
    thumbLastVisited = -1;
    if (resetScroll) thumbScrollY = 0.0;
    RecomputeThumbLayout();
    SyncThumbSelectionFlags();

    // Active queries enqueue only the visible window; cleared queries re-enqueue all unloaded cells so scrolling never stalls on "...".
    lastSearchThumbVisStart = -1;
    lastSearchThumbVisEnd = -1;
    if (q.Empty()) {
        int vs = 0, ve = 0;
        GetVisibleThumbRange(vs, ve);
        std::vector<bool> skip(thumbCells.size(), false);
        for (size_t i = 0; i < thumbCells.size(); i++) skip[i] = (thumbCells[i].frame != nullptr);
        thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
    } else {
        EnsureVisibleSearchThumbsLoaded();
    }
    double ms = (mm::GetMonotonicTimeSec() - t0) * 1000.0;
    if (!q.Empty()) {
        mm::LogFmt(mm::LogLevel::Info, "SEARCH_FILTER q='%s' hits=%zu total=%zu ms=%.2f",
                   mm::WideToUtf8(searchQuery).c_str(), thumbItems.size(), totalCount, ms);
    }
    UpdateWindowTitle();
    dirty = true;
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
        if (thumbFavoritesView || !searchQuery.empty()) {
            int mapped = (deleteThumbIdx < (int)filteredMapToAll.size()) ? filteredMapToAll[deleteThumbIdx] : -1;
            if (mapped <= -2) {
                int ci = -(mapped + 2);
                if (ci >= 0 && ci < (int)crawledSubEntries.size()) crawledSubEntries[ci].index = -1;
                crawledSubFrameCache.erase(ci);
                auto lit = std::find(crawledSubFrameLru.begin(), crawledSubFrameLru.end(), ci);
                if (lit != crawledSubFrameLru.end()) crawledSubFrameLru.erase(lit);
            } else if (mapped >= 0 && mapped < (int)allThumbItems.size()) {
                allThumbItems.erase(allThumbItems.begin() + mapped);
                if (mapped < (int)allThumbCells.size()) allThumbCells.erase(allThumbCells.begin() + mapped);
                for (size_t i = 0; i < allSearchEntries.size();) {
                    if (allSearchEntries[i].index == mapped) {
                        allSearchEntries.erase(allSearchEntries.begin() + i);
                    } else {
                        if (allSearchEntries[i].index > mapped) allSearchEntries[i].index--;
                        i++;
                    }
                }
            }
            if (deleteThumbIdx < (int)thumbItems.size()) thumbItems.erase(thumbItems.begin() + deleteThumbIdx);
            if (deleteThumbIdx < (int)thumbCells.size()) thumbCells.erase(thumbCells.begin() + deleteThumbIdx);
            if (deleteThumbIdx < (int)filteredMapToAll.size()) filteredMapToAll.erase(filteredMapToAll.begin() + deleteThumbIdx);
            if (mapped >= 0) {
                for (int& mv : filteredMapToAll) {
                    if (mv > mapped) mv--;
                }
            }
            if (thumbSelected >= (int)thumbItems.size()) thumbSelected = (int)thumbItems.size() - 1;
            if (thumbLastVisited == deleteThumbIdx) thumbLastVisited = -1;
            else if (thumbLastVisited > deleteThumbIdx) thumbLastVisited--;
            if (thumbFavoritesView) {
                EnsureThumbStoreOpen();
                thumbStore.ApplyFavoritesIndexDelta({}, { target });
            }
            // Re-sync IME reading worker indices if a base item shifted allSearchEntries, preserving unresolved crawled reqs.
            if (mapped >= 0) {
                uint64_t newImeGen = imeGen.fetch_add(1, std::memory_order_acq_rel) + 1;
                QueueImeReadingsForBaseItems(newImeGen);
                std::vector<mm::ImeReadingReq> crawlReqs;
                for (size_t di = 0; di < crawledDirTable.dirs.size(); di++) {
                    const auto& d = crawledDirTable.dirs[di];
                    if (d.readingKana.empty() && mm::ContainsKanjiW(d.raw)) {
                        crawlReqs.push_back({ (int)di, {}, d.raw, true });
                    }
                }
                size_t subCount = std::min(crawledSubEntries.size(), crawledSubItems.size());
                for (size_t ci = 0; ci < subCount; ci++) {
                    if (crawledSubEntries[ci].index != -1 &&
                        crawledSubEntries[ci].nameReadKana.empty() &&
                        mm::ContainsKanjiW(crawledSubItems[ci].name)) {
                        crawlReqs.push_back({ -((int)ci + 2), crawledSubItems[ci].name, {}, false });
                    }
                }
                if (!crawlReqs.empty()) imeWorker.Enqueue(newImeGen, std::move(crawlReqs));
            }
            RecomputeThumbLayout();
            SyncThumbSelectionFlags();
            // Cancel in-flight thumb jobs & bump thumbViewGen so shifted indices never receive stale covers.
            // Windowed skip applies only while a search query is active (FrameTick drives lazy search loading).
            {
                std::lock_guard<std::mutex> lock(thumbResMtx);
                thumbCompleted.clear();
            }
            int vs = 0, ve = 0;
            GetVisibleThumbRange(vs, ve);
            std::vector<bool> skip;
            if (!searchQuery.empty()) {
                int winLo = std::max(0, vs - 5);
                int winHi = std::min((int)thumbCells.size() - 1, ve + 15);
                skip.assign(thumbCells.size(), true);
                for (int i = winLo; i <= winHi; i++) {
                    skip[i] = (thumbCells[i].frame != nullptr);
                }
            } else {
                skip.resize(thumbCells.size(), false);
                for (size_t i = 0; i < thumbCells.size(); i++) {
                    skip[i] = (thumbCells[i].frame != nullptr);
                }
            }
            lastSearchThumbVisStart = -1;
            lastSearchThumbVisEnd = -1;
            thumbViewGen = thumbPool.ResetAndEnqueue(thumbItems, cfg.thumbWidth, cfg.thumbHeight, vs, ve, skip);
            for (size_t i = 0; i < thumbCells.size(); i++) {
                if (!thumbCells[i].frame || thumbCells[i].thumbKey == 0) {
                    thumbCells[i].thumbKey = (thumbViewGen << 32) | (uint64_t)i;
                }
            }
            UpdateWindowTitle();
        } else {
            EnterFolderThumbs(thumbFolderPath, L"");
        }
    }
    FlashOsd(L"Recycled: " + leaf, 2.2);
    dirty = true;
}
