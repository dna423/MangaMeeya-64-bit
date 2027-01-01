#include "cache_pool.h"
#include "logger.h"
#include "path_sort.h"
#include "thumb_browser.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <condition_variable>
#include <list>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace mm {

// 1. Helpers
namespace {

std::wstring NormalizeKeyPath(std::wstring p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) p.erase(0, 4);
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    for (wchar_t& c : p) {
        if (c == L'/') c = L'\\';
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    }
    return p;
}

std::wstring ParentDirOfNormKey(const std::wstring& normPath) {
    std::wstring disk = GetOuterDiskFilePath(normPath);
    size_t sl = disk.find_last_of(L'\\');
    if (sl == std::wstring::npos) return {};
    if (sl == 2 && disk[1] == L':') return disk.substr(0, 3);
    return disk.substr(0, sl);
}

bool IsSameOrAncestorNormFolder(const std::wstring& candFolderNorm, const std::wstring& activeFolderNorm) {
    if (candFolderNorm.empty() || activeFolderNorm.empty()) return false;
    if (candFolderNorm == activeFolderNorm) return true;
    // Keep non-root ancestor folders (e.g. Folder A when entering Folder A\Folder 1), never pin drive root C:\.
    return candFolderNorm.size() > 3 &&
           activeFolderNorm.size() > candFolderNorm.size() &&
           activeFolderNorm.compare(0, candFolderNorm.size(), candFolderNorm) == 0 &&
           activeFolderNorm[candFolderNorm.size()] == L'\\';
}

bool IsDirectoryFastW(const std::wstring& path) {
    DWORD a = GetFileAttributesW(ToWin32LongPath(path).c_str());
    return (a != INVALID_FILE_ATTRIBUTES) && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

bool ReadFileBytesPool(const std::wstring& path, std::vector<uint8_t>& out, size_t maxBytes = 256u * 1024u * 1024u) {
    HANDLE h = CreateFileW(ToWin32LongPath(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || (uint64_t)sz.QuadPart > maxBytes) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD total = 0;
    while (total < out.size()) {
        DWORD chunk = 0;
        if (!ReadFile(h, out.data() + total, (DWORD)(out.size() - total), &chunk, nullptr) || chunk == 0) {
            CloseHandle(h);
            return false;
        }
        total += chunk;
    }
    CloseHandle(h);
    return true;
}

std::vector<std::wstring> ListFolderImagesSorted(const std::wstring& folder) {
    std::wstring base = folder;
    if (base.empty()) return {};
    while (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
    std::wstring pat = base + (base.back() == L'\\' ? L"" : L"\\") + L"*";

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(ToWin32LongPath(pat).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};

    std::vector<ArchiveSortKey> keys;
    std::vector<std::wstring> paths;
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t fsz = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
        if (!ShouldIncludeArchiveEntryW(name, fsz, isDir, false)) continue;
        keys.push_back({ {}, FoldJapaneseDakutenNFC(name), (uint32_t)paths.size() });
        paths.push_back(base + (base.back() == L'\\' ? L"" : L"\\") + name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(keys.begin(), keys.end(), LessArchiveSortKey);
    std::vector<std::wstring> sorted;
    sorted.reserve(keys.size());
    for (const auto& k : keys) sorted.push_back(std::move(paths[k.rawIndex]));
    return sorted;
}

size_t EstimateFrameBytes(const DecodedFrame& f) {
    return f.bgra.size() +
           (f.anim ? f.anim->totalBytes : 0u) +
           (f.animWebpBytes ? f.animWebpBytes->size() : 0u) +
           (f.animWebmBytes ? f.animWebmBytes->size() : 0u);
}

} // namespace

// 2. CachePool::Impl
struct CachePool::Impl {
    struct Tier1Entry {
        uint64_t pageId = 0;
        std::shared_ptr<const DecodedFrame> frame;
        size_t bytes = 0;
    };

    struct Tier2Entry {
        uint64_t pageId = 0;
        std::shared_ptr<const std::vector<uint8_t>> bytes;
        size_t size = 0;
    };

    struct CachedArchiveMeta {
        uint64_t fileSize = 0;
        uint64_t lastWriteUtc = 0;
        std::shared_ptr<const ArchiveOpenResult> result;
    };

    enum class InternalKind : uint8_t {
        Page = 0,
        ResolveHeadPages = 1,
        ResolveSiblingEdges = 2,
        ParentList = 3,
        ParentThumbItem = 4,
    };

    struct Job {
        InternalKind kind = InternalKind::Page;
        CacheJobCategory category = CacheJobCategory::ImagePage;
        uint64_t jobGen = 0;          // Compared against imageGen / thumbPreloadGen / parentWarmGen
        uint64_t seq = 0;
        int priority = kPrioCurrentPage;

        // Page fields
        CachedPageRequest req;

        // ResolveHeadPages / ResolveSiblingEdges fields
        std::wstring containerPath;
        bool isArchive = false;
        bool fromEnd = false;
        int count = 3;
        int tier1MaxPages = -1;
        bool decodeToTier1 = true;
        bool speculative = false;

        // ParentThumbWarm fields
        int thumbMaxDim = 380;
        ThumbItem thumbItem;
    };

    ArchiveEngine* archive = nullptr;
    ThumbStore* thumbStore = nullptr;
    CachePoolConfig cfg;
    PageReadyFn onPageReady;
    PageSizeFn onPageSize;

    std::atomic<uint64_t> imageGen{ 1 };
    std::atomic<uint64_t> thumbPreloadGen{ 1 };
    std::atomic<uint64_t> parentWarmGen{ 1 };
    std::atomic<bool> stopping{ false };

    mutable std::mutex mtx;
    std::condition_variable cv;
    std::vector<std::thread> workers;

    uint64_t nextPageId = 1;
    uint64_t nextSeq = 1;
    uint32_t nextFolderId = 1;
    std::unordered_map<std::wstring, uint32_t> folderIdMap;
    std::unordered_map<uint64_t, uint32_t> pageIdToFolderId;
    std::unordered_map<uint64_t, std::wstring> pageIdToNormPath;
    std::unordered_map<std::wstring, uint64_t> pageIdMap;
    std::unordered_map<std::wstring, CachedArchiveMeta> archiveMetaCache;
    std::wstring lastWarmedParentDir;

    struct RecentContainer {
        std::wstring normPath;
        std::vector<uint64_t> orderedPageIds;
        bool middleTrimmed = false;
    };
    std::list<RecentContainer> recentContainers; // front = MRU (active), pos 1 = prev, 2..cap-1 = head+tail only

    // Tier-1 Decoded BGRA8 LRU (front = MRU, back = LRU)
    std::list<Tier1Entry> tier1List;
    std::unordered_map<uint64_t, std::list<Tier1Entry>::iterator> tier1Map;
    size_t tier1UsedBytes = 0;

    // Tier-2 Compressed bytes LRU (front = MRU, back = LRU)
    std::list<Tier2Entry> tier2List;
    std::unordered_map<uint64_t, std::list<Tier2Entry>::iterator> tier2Map;
    size_t tier2UsedBytes = 0;

    // Queue & deduplication
    std::vector<Job> queue;
    std::unordered_map<uint64_t, size_t> queuedPageIndex;
    std::unordered_map<uint64_t, std::vector<CachedPageRequest>> deferredImageWaiters;
    std::unordered_set<uint64_t> inFlightPages;
    std::unordered_set<std::wstring> inFlightSolidArchives;
    bool thumbKeepFilterActive = false;
    std::unordered_set<std::wstring> activeThumbKeepT1;
    std::unordered_set<std::wstring> activeThumbKeepT2;

    void RebuildQueuedPageIndexLocked() {
        queuedPageIndex.clear();
        for (size_t i = 0; i < queue.size(); i++) {
            if (queue[i].kind == InternalKind::Page && queue[i].req.pageId != 0) {
                queuedPageIndex[queue[i].req.pageId] = i;
            }
        }
    }

    bool IsAllowedThumbPreloadLocked(const std::wstring& containerPath, bool isTier1) const {
        if (!thumbKeepFilterActive) return true;
        std::wstring norm = NormalizeKeyPath(containerPath);
        if (norm.empty()) return false;
        const auto& setRef = isTier1 ? activeThumbKeepT1 : activeThumbKeepT2;
        if (setRef.count(norm) != 0) return true;
        size_t pos = 0;
        for (const auto& rc : recentContainers) {
            if (pos >= 2) break;
            if (rc.normPath == norm) return true;
            pos++;
        }
        return false;
    }

    bool IsPageInKeepSetLocked(uint64_t pageId, const std::unordered_set<std::wstring>& keepNorms) const {
        auto npIt = pageIdToNormPath.find(pageId);
        if (npIt == pageIdToNormPath.end()) return false;
        if (keepNorms.count(npIt->second) != 0 ||
            keepNorms.count(ParentDirOfNormKey(npIt->second)) != 0) {
            return true;
        }
        return false;
    }

    // Stats
    uint64_t tier1Hits = 0;
    uint64_t tier1Misses = 0;
    uint64_t tier2Hits = 0;
    uint64_t tier2Misses = 0;
    uint64_t tier1Evictions = 0;
    uint64_t tier2Evictions = 0;
    uint64_t solidBatchesRun = 0;
    uint64_t jobsCompleted = 0;
    uint64_t jobsAborted = 0;
    uint64_t parentThumbsWarmed = 0;

    std::atomic<uint64_t>* GenPtrFor(CacheJobCategory cat) {
        if (cat == CacheJobCategory::ThumbPreload) return &thumbPreloadGen;
        if (cat == CacheJobCategory::ParentThumbWarm) return &parentWarmGen;
        return &imageGen;
    }

    uint64_t CurrentGenFor(CacheJobCategory cat) const {
        if (cat == CacheJobCategory::ThumbPreload) return thumbPreloadGen.load(std::memory_order_acquire);
        if (cat == CacheJobCategory::ParentThumbWarm) return parentWarmGen.load(std::memory_order_acquire);
        return imageGen.load(std::memory_order_acquire);
    }

    uint32_t GetOrAssignFolderIdLocked(const std::wstring& normFolder) {
        auto it = folderIdMap.find(normFolder);
        if (it != folderIdMap.end()) return it->second;
        uint32_t id = nextFolderId++;
        folderIdMap.emplace(normFolder, id);
        return id;
    }

    uint64_t GetOrAssignPageIdLocked(
        const std::wstring& containerPath,
        uint64_t fileSize,
        uint64_t mtimeUtc,
        bool isArchive,
        uint32_t rawOrPageIndex)
    {
        std::wstring normPath = NormalizeKeyPath(containerPath);
        std::wstring key = normPath;
        key.push_back(L'|');
        key += std::to_wstring(fileSize);
        key.push_back(L'|');
        key += std::to_wstring(mtimeUtc);
        key.push_back(L'|');
        key.push_back(isArchive ? L'A' : L'F');
        key.push_back(L'|');
        key += std::to_wstring(rawOrPageIndex);

        auto it = pageIdMap.find(key);
        if (it != pageIdMap.end()) return it->second;
        uint64_t id = nextPageId++;
        uint32_t fid = GetOrAssignFolderIdLocked(ParentDirOfNormKey(normPath));
        pageIdToFolderId[id] = fid;
        pageIdToNormPath[id] = normPath;
        pageIdMap.emplace(std::move(key), id);
        return id;
    }

    void PutTier1Locked(uint64_t pageId, std::shared_ptr<const DecodedFrame> frame) {
        if (!frame || frame->bgra.empty()) return;
        size_t bytes = EstimateFrameBytes(*frame);
        if (bytes > cfg.decodedBudgetBytes && cfg.decodedBudgetBytes > 0) {
            // Single frame exceeds total budget: don't cache it (still delivered to UI).
            return;
        }
        auto it = tier1Map.find(pageId);
        if (it != tier1Map.end()) {
            tier1UsedBytes -= it->second->bytes;
            tier1List.erase(it->second);
            tier1Map.erase(it);
        }
        tier1List.push_front({ pageId, std::move(frame), bytes });
        tier1Map[pageId] = tier1List.begin();
        tier1UsedBytes += bytes;

        while (tier1UsedBytes > cfg.decodedBudgetBytes && !tier1List.empty()) {
            auto& back = tier1List.back();
            tier1UsedBytes -= back.bytes;
            tier1Map.erase(back.pageId);
            tier1List.pop_back();
            tier1Evictions++;
        }
    }

    void PutTier2Locked(uint64_t pageId, std::shared_ptr<const std::vector<uint8_t>> data) {
        if (!data || data->empty()) return;
        size_t bytes = data->size();
        if (bytes > cfg.compressedBudgetBytes && cfg.compressedBudgetBytes > 0) return;

        auto it = tier2Map.find(pageId);
        if (it != tier2Map.end()) {
            tier2UsedBytes -= it->second->size;
            tier2List.erase(it->second);
            tier2Map.erase(it);
        }
        tier2List.push_front({ pageId, std::move(data), bytes });
        tier2Map[pageId] = tier2List.begin();
        tier2UsedBytes += bytes;

        while (tier2UsedBytes > cfg.compressedBudgetBytes && !tier2List.empty()) {
            auto& back = tier2List.back();
            tier2UsedBytes -= back.size;
            tier2Map.erase(back.pageId);
            tier2List.pop_back();
            tier2Evictions++;
        }
    }

    std::shared_ptr<const DecodedFrame> GetTier1Locked(uint64_t pageId, bool countStats = true) {
        auto it = tier1Map.find(pageId);
        if (it == tier1Map.end()) {
            if (countStats) tier1Misses++;
            return nullptr;
        }
        tier1List.splice(tier1List.begin(), tier1List, it->second);
        if (countStats) tier1Hits++;
        return it->second->frame;
    }

    std::shared_ptr<const std::vector<uint8_t>> GetTier2Locked(uint64_t pageId, bool countStats = true) {
        auto it = tier2Map.find(pageId);
        if (it == tier2Map.end()) {
            if (countStats) tier2Misses++;
            return nullptr;
        }
        tier2List.splice(tier2List.begin(), tier2List, it->second);
        if (countStats) tier2Hits++;
        return it->second->bytes;
    }

    void PushOrPromoteJobLocked(Job&& j) {
        if (j.kind == InternalKind::Page) {
            if (j.req.pageId == 0) return;
            // O(1) lookup if already queued -> promote priority / category / decodeToTier1!
            auto qit = queuedPageIndex.find(j.req.pageId);
            if (qit != queuedPageIndex.end() && qit->second < queue.size() &&
                queue[qit->second].kind == InternalKind::Page &&
                queue[qit->second].req.pageId == j.req.pageId) {
                Job& existing = queue[qit->second];
                bool upgradeToImage = (j.category == CacheJobCategory::ImagePage &&
                                       existing.category != CacheJobCategory::ImagePage);
                if (j.priority < existing.priority) {
                    existing.priority = j.priority;
                    existing.req.priority = j.priority;
                }
                if (upgradeToImage ||
                    (j.category == existing.category && j.priority <= existing.priority &&
                     j.category == CacheJobCategory::ImagePage)) {
                    existing.category = j.category;
                    existing.jobGen = j.jobGen;
                    existing.req.category = j.req.category;
                    existing.req.imageGen = j.req.imageGen;
                    existing.req.pageIndex = j.req.pageIndex;
                } else if (existing.category != CacheJobCategory::ImagePage && j.priority <= existing.priority) {
                    existing.category = j.category;
                    existing.jobGen = j.jobGen;
                    existing.req.category = j.req.category;
                    existing.req.imageGen = j.req.imageGen;
                    existing.req.pageIndex = j.req.pageIndex;
                }
                if (j.req.decodeToTier1) existing.req.decodeToTier1 = true;
                if (!j.req.speculative) existing.req.speculative = false;
                return;
            }
            if (inFlightPages.count(j.req.pageId) != 0) {
                if (j.category == CacheJobCategory::ImagePage) {
                    auto& waiters = deferredImageWaiters[j.req.pageId];
                    for (auto& w : waiters) {
                        if (w.imageGen == j.req.imageGen && w.pageIndex == j.req.pageIndex) {
                            if (j.priority < w.priority) {
                                w.priority = j.priority;
                            }
                            if (!j.req.speculative) w.speculative = false;
                            return;
                        }
                    }
                    waiters.push_back(j.req);
                }
                return;
            }
        }
        j.seq = nextSeq++;
        size_t newIdx = queue.size();
        bool isPage = (j.kind == InternalKind::Page);
        uint64_t pid = j.req.pageId;
        queue.push_back(std::move(j));
        if (isPage) {
            queuedPageIndex[pid] = newIdx;
        }
    }

    std::shared_ptr<const ArchiveOpenResult> GetArchiveIndexImpl(const std::wstring& archivePath) {
        if (!archive || !archive->IsInitialized()) return nullptr;
        std::wstring norm = NormalizeKeyPath(archivePath);
        uint64_t fsz = 0, mtime = 0;
        if (!QueryFileMeta(archivePath, fsz, mtime)) return nullptr;

        {
            std::lock_guard<std::mutex> lock(mtx);
            auto it = archiveMetaCache.find(norm);
            if (it != archiveMetaCache.end() &&
                it->second.fileSize == fsz && it->second.lastWriteUtc == mtime &&
                it->second.result && it->second.result->ok) {
                return it->second.result;
            }
        }

        auto res = std::make_shared<ArchiveOpenResult>(archive->OpenAndIndex(archivePath));
        if (res->ok) {
            std::lock_guard<std::mutex> lock(mtx);
            // Keep metadata cache bounded at ~1024 archives
            if (archiveMetaCache.size() > 1024) archiveMetaCache.clear();
            archiveMetaCache[norm] = { fsz, mtime, res };
        }
        return res;
    }

    bool DecodeAndPublish(
        const CachedPageRequest& req,
        uint64_t jobGen,
        const std::vector<uint8_t>& rawBytes,
        bool deliverCallback)
    {
        if (rawBytes.empty()) return false;
        if (jobGen != CurrentGenFor(req.category)) {
            std::lock_guard<std::mutex> lock(mtx);
            jobsAborted++;
            return false;
        }

        DecodeOptions dopts;
        dopts.maxDecodeEdge = cfg.maxDecodeEdge;
        DecodedImage img;
        std::string err;
        bool ok = DecodeImageFromMemory(rawBytes.data(), rawBytes.size(), dopts, img, err) && !img.Empty();
        if (!ok) {
            if (deliverCallback && onPageReady && req.category == CacheJobCategory::ImagePage) {
                onPageReady(req.imageGen, req.pageId, req.pageIndex, nullptr, err);
            }
            return false;
        }

        auto frame = FinalizeDecodedImageToFrame(img);
        if (!frame) return false;
        frame->contentHash = ComputeSha256Hex(rawBytes.data(), rawBytes.size());
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (req.category != CacheJobCategory::ThumbPreload ||
                IsAllowedThumbPreloadLocked(req.containerPath, true)) {
                PutTier1Locked(req.pageId, frame);
            }
            jobsCompleted++;
        }
        if (deliverCallback && onPageReady && req.category == CacheJobCategory::ImagePage) {
            onPageReady(req.imageGen, req.pageId, req.pageIndex, frame, "");
        }
        return true;
    }

    void EmitPageSizeIfValid(const CachedPageRequest& req, uint64_t pageId, int pageIndex, const std::vector<uint8_t>& bytes) {
        if (req.category != CacheJobCategory::ImagePage || !onPageSize || bytes.empty()) return;
        int w = 0, h = 0;
        if (ProbeImageSizeFromMemory(bytes.data(), bytes.size(), w, h)) {
            onPageSize(req.imageGen, pageId, pageIndex, w, h);
        }
    }

    void RunPageJob(const Job& job) {
        const auto& req = job.req;
        if (job.jobGen != CurrentGenFor(req.category)) {
            std::lock_guard<std::mutex> lock(mtx);
            jobsAborted++;
            return;
        }

        // 1. Check Tier-1 first (and enforce speculative Tier-1 / Tier-2 caps)
        std::shared_ptr<const DecodedFrame> t1Hit;
        std::shared_ptr<const std::vector<uint8_t>> t2Hit;
        bool skipTier1DueToSpec = false;
        bool skipTier2DueToSpec = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            t1Hit = GetTier1Locked(req.pageId, false);
            if (!t1Hit) {
                if (req.speculative && cfg.decodedBudgetBytes > 0 &&
                    tier1UsedBytes >= (cfg.decodedBudgetBytes * 3) / 4) {
                    skipTier1DueToSpec = true;
                }
                t2Hit = GetTier2Locked(req.pageId, false);
                if (!t2Hit && !req.decodeToTier1 && cfg.compressedBudgetBytes > 0 &&
                    tier2UsedBytes >= (cfg.compressedBudgetBytes * 4) / 5) {
                    skipTier2DueToSpec = true;
                }
            }
        }

        if (t1Hit) {
            if (req.category == CacheJobCategory::ImagePage && onPageReady) {
                onPageReady(req.imageGen, req.pageId, req.pageIndex, t1Hit, "");
            }
            return;
        }
        if (skipTier2DueToSpec) return;

        // 2. Tier-2 hit -> emit header dimensions + decode straight to Tier-1 if desired
        if (t2Hit) {
            EmitPageSizeIfValid(req, req.pageId, req.pageIndex, *t2Hit);
            if (req.decodeToTier1 && !skipTier1DueToSpec) {
                DecodeAndPublish(req, job.jobGen, *t2Hit, true);
            }
            return;
        }

        // 3. Extract raw bytes (loose file or archive)
        if (!req.isArchive) {
            std::vector<uint8_t> bytes;
            if (!ReadFileBytesPool(req.looseFilePath, bytes) || bytes.empty()) {
                if (req.category == CacheJobCategory::ImagePage && onPageReady) {
                    onPageReady(req.imageGen, req.pageId, req.pageIndex, nullptr, "ReadFileBytes failed");
                }
                return;
            }
            EmitPageSizeIfValid(req, req.pageId, req.pageIndex, bytes);
            auto sp = std::make_shared<std::vector<uint8_t>>(bytes);
            {
                std::lock_guard<std::mutex> lock(mtx);
                if (req.category != CacheJobCategory::ThumbPreload ||
                    IsAllowedThumbPreloadLocked(req.containerPath, false)) {
                    PutTier2Locked(req.pageId, sp);
                }
            }
            if (req.decodeToTier1 && !skipTier1DueToSpec) {
                DecodeAndPublish(req, job.jobGen, bytes, true);
            }
            return;
        }

        if (!archive || !archive->IsInitialized()) return;

        // Check if solid archive -> single-pass or large-window batch extraction into Tier-2!
        auto meta = GetArchiveIndexImpl(req.containerPath);
        if (meta && meta->ok && meta->isSolidArchive) {
            std::wstring normArc = NormalizeKeyPath(req.containerPath);
            bool runBatch = false;
            {
                std::lock_guard<std::mutex> lock(mtx);
                if (inFlightSolidArchives.count(normArc) == 0) {
                    inFlightSolidArchives.insert(normArc);
                    runBatch = true;
                }
            }
            if (runBatch) {
                // Determine single-pass (<= solidSinglePassMaxBytes) vs forward window (48 entries)
                uint64_t totalUncomp = 0;
                int targetPos = 0;
                for (size_t i = 0; i < meta->entries.size(); i++) {
                    totalUncomp += meta->entries[i].uncompressedSize;
                    if (meta->entries[i].rawIndex == req.rawIndex) targetPos = (int)i;
                }

                std::vector<uint32_t> batchIndices;
                std::unordered_map<uint32_t, uint64_t> rawToPageId;
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    size_t startPos = 0;
                    size_t endPos = meta->entries.size();
                    if (totalUncomp > cfg.solidSinglePassMaxBytes) {
                        startPos = (size_t)targetPos;
                        endPos = std::min(meta->entries.size(), startPos + 48);
                    }
                    uint64_t windowBytes = 0;
                    for (size_t i = startPos; i < endPos; i++) {
                        const auto& e = meta->entries[i];
                        uint64_t pid = GetOrAssignPageIdLocked(
                            req.containerPath, meta->key.fileSize, meta->key.lastWriteUtc, true, e.rawIndex);
                        rawToPageId[e.rawIndex] = pid;
                        if (tier2Map.count(pid) != 0 && e.rawIndex != req.rawIndex) continue;
                        if (totalUncomp > cfg.solidSinglePassMaxBytes &&
                            !batchIndices.empty() && windowBytes + e.uncompressedSize > cfg.solidSinglePassMaxBytes) {
                            break;
                        }
                        batchIndices.push_back(e.rawIndex);
                        windowBytes += e.uncompressedSize;
                    }
                    solidBatchesRun++;
                }

                bool targetDecoded = false;
                ExtractOptions eo;
                eo.cancelGen = GenPtrFor(req.category);
                eo.expectedGen = job.jobGen;
                eo.solidSinglePassMaxBytes = cfg.solidSinglePassMaxBytes;
                std::string err;

                bool ok = archive->ExtractBatch(
                    req.containerPath,
                    batchIndices,
                    [&](uint32_t extractedRawIdx, std::vector<uint8_t>&& bytes) {
                        bool isTarget = (extractedRawIdx == req.rawIndex && req.decodeToTier1 && !skipTier1DueToSpec);
                        auto sp = std::make_shared<std::vector<uint8_t>>(std::move(bytes));
                        uint64_t extractedPageId = 0;
                        {
                            std::lock_guard<std::mutex> lock(mtx);
                            auto it = rawToPageId.find(extractedRawIdx);
                            if (it != rawToPageId.end()) {
                                extractedPageId = it->second;
                                if (req.category != CacheJobCategory::ThumbPreload ||
                                    IsAllowedThumbPreloadLocked(req.containerPath, false)) {
                                    PutTier2Locked(it->second, sp);
                                }
                            }
                        }
                        if (extractedPageId != 0) {
                            EmitPageSizeIfValid(req, extractedPageId,
                                                (extractedRawIdx == req.rawIndex) ? req.pageIndex : -1, *sp);
                        }
                        // Immediate display wake-up the instant target entry finishes streaming!
                        if (isTarget) {
                            targetDecoded = true;
                            DecodeAndPublish(req, job.jobGen, *sp, true);
                        }
                    },
                    eo, err);

                {
                    std::lock_guard<std::mutex> lock(mtx);
                    inFlightSolidArchives.erase(normArc);
                }

                if (!ok && err == "aborted") {
                    std::lock_guard<std::mutex> lock(mtx);
                    jobsAborted++;
                    return;
                }
                if (!targetDecoded && req.decodeToTier1 && !skipTier1DueToSpec) {
                    std::shared_ptr<const std::vector<uint8_t>> maybeT2;
                    {
                        std::lock_guard<std::mutex> lock(mtx);
                        maybeT2 = GetTier2Locked(req.pageId, false);
                    }
                    if (maybeT2) DecodeAndPublish(req, job.jobGen, *maybeT2, true);
                    else if (req.category == CacheJobCategory::ImagePage && onPageReady) {
                        onPageReady(req.imageGen, req.pageId, req.pageIndex, nullptr, err.empty() ? "solid extract failed" : err);
                    }
                }
                return;
            }
            // Another worker is already extracting this solid archive; fall through to ExtractSingle
            // only if not in Tier-2 (ArchiveEngine's 1-handle lock serializes cleanly).
            std::shared_ptr<const std::vector<uint8_t>> retryT2;
            {
                std::lock_guard<std::mutex> lock(mtx);
                retryT2 = GetTier2Locked(req.pageId, false);
            }
            if (retryT2) {
                if (req.decodeToTier1 && !skipTier1DueToSpec) {
                    DecodeAndPublish(req, job.jobGen, *retryT2, true);
                }
                return;
            }
        }

        // Non-solid archive (or fallback single extract)
        std::vector<uint8_t> bytes;
        ExtractOptions eo;
        eo.cancelGen = GenPtrFor(req.category);
        eo.expectedGen = job.jobGen;
        eo.solidSinglePassMaxBytes = cfg.solidSinglePassMaxBytes;
        std::string err;
        bool ok = archive->ExtractSingle(req.containerPath, req.rawIndex, bytes, eo, err);
        if (!ok || bytes.empty()) {
            if (err == "aborted") {
                std::lock_guard<std::mutex> lock(mtx);
                jobsAborted++;
            } else if (req.category == CacheJobCategory::ImagePage && onPageReady) {
                onPageReady(req.imageGen, req.pageId, req.pageIndex, nullptr, err);
            }
            return;
        }
        EmitPageSizeIfValid(req, req.pageId, req.pageIndex, bytes);
        auto sp = std::make_shared<std::vector<uint8_t>>(bytes);
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (req.category != CacheJobCategory::ThumbPreload ||
                IsAllowedThumbPreloadLocked(req.containerPath, false)) {
                PutTier2Locked(req.pageId, std::move(sp));
            }
        }
        if (req.decodeToTier1 && !skipTier1DueToSpec) {
            DecodeAndPublish(req, job.jobGen, bytes, true);
        }
    }

    void RunResolveHeadPages(const Job& job) {
        if (job.jobGen != CurrentGenFor(job.category)) return;
        uint64_t fsz = 0, mtime = 0;
        if (job.isArchive) {
            std::wstring targetArc = job.containerPath;
            auto meta = GetArchiveIndexImpl(targetArc);
            if (!meta || !meta->ok) return;
            if (meta->entries.empty() && !meta->nestedArchives.empty()) {
                targetArc = MakeVirtualArchivePath(targetArc, meta->nestedArchives[0].rawFullPath);
                meta = GetArchiveIndexImpl(targetArc);
                if (!meta || !meta->ok) return;
            }
            if (meta->entries.empty()) return;
            int n = std::min(job.count, (int)meta->entries.size());
            std::lock_guard<std::mutex> lock(mtx);
            if (job.jobGen != CurrentGenFor(job.category)) return;
            for (int i = 0; i < n; i++) {
                const auto& e = meta->entries[i];
                uint64_t pid = GetOrAssignPageIdLocked(targetArc, meta->key.fileSize, meta->key.lastWriteUtc, true, e.rawIndex);
                bool wantT1 = job.decodeToTier1 && (job.tier1MaxPages < 0 || i < job.tier1MaxPages);
                if (wantT1 && tier1Map.count(pid) != 0) continue;
                if (!wantT1 && (tier1Map.count(pid) != 0 || tier2Map.count(pid) != 0)) continue;
                Job pj;
                pj.kind = InternalKind::Page;
                pj.category = job.category;
                pj.jobGen = job.jobGen;
                pj.priority = job.priority + i; // page 0 first, then 1, then 2
                pj.req.pageId = pid;
                pj.req.imageGen = job.jobGen;
                pj.req.pageIndex = i;
                pj.req.isArchive = true;
                pj.req.containerPath = targetArc;
                pj.req.containerSize = meta->key.fileSize;
                pj.req.containerMtime = meta->key.lastWriteUtc;
                pj.req.rawIndex = e.rawIndex;
                pj.req.priority = pj.priority;
                pj.req.decodeToTier1 = wantT1;
                pj.req.speculative = job.speculative;
                pj.req.category = job.category;
                PushOrPromoteJobLocked(std::move(pj));
            }
            cv.notify_all();
        } else {
            auto files = ListFolderImagesSorted(job.containerPath);
            if (files.empty()) return;
            int n = std::min(job.count, (int)files.size());
            std::vector<std::pair<uint64_t, uint64_t>> metas(n);
            for (int i = 0; i < n; i++) {
                QueryFileMeta(files[i], metas[i].first, metas[i].second);
            }
            (void)fsz; (void)mtime;
            std::lock_guard<std::mutex> lock(mtx);
            if (job.jobGen != CurrentGenFor(job.category)) return;
            for (int i = 0; i < n; i++) {
                uint64_t pid = GetOrAssignPageIdLocked(files[i], metas[i].first, metas[i].second, false, 0);
                bool wantT1 = job.decodeToTier1 && (job.tier1MaxPages < 0 || i < job.tier1MaxPages);
                if (wantT1 && tier1Map.count(pid) != 0) continue;
                if (!wantT1 && (tier1Map.count(pid) != 0 || tier2Map.count(pid) != 0)) continue;
                Job pj;
                pj.kind = InternalKind::Page;
                pj.category = job.category;
                pj.jobGen = job.jobGen;
                pj.priority = job.priority + i;
                pj.req.pageId = pid;
                pj.req.imageGen = job.jobGen;
                pj.req.pageIndex = i;
                pj.req.isArchive = false;
                pj.req.containerPath = job.containerPath;
                pj.req.looseFilePath = files[i];
                pj.req.priority = pj.priority;
                pj.req.decodeToTier1 = wantT1;
                pj.req.speculative = job.speculative;
                pj.req.category = job.category;
                PushOrPromoteJobLocked(std::move(pj));
            }
            cv.notify_all();
        }
    }

    void RunResolveSiblingEdges(const Job& job) {
        if (job.jobGen != imageGen.load(std::memory_order_acquire)) return;
        bool isDir = IsDirectoryFastW(job.containerPath);
        if (!isDir && !IsSupportedArchiveExtW(job.containerPath)) return;

        if (!isDir) {
            std::wstring targetArc = job.containerPath;
            auto meta = GetArchiveIndexImpl(targetArc);
            if (!meta || !meta->ok) return;
            if (meta->entries.empty() && !meta->nestedArchives.empty()) {
                size_t pick = job.fromEnd ? (meta->nestedArchives.size() - 1) : 0;
                targetArc = MakeVirtualArchivePath(targetArc, meta->nestedArchives[pick].rawFullPath);
                meta = GetArchiveIndexImpl(targetArc);
                if (!meta || !meta->ok) return;
            }
            if (meta->entries.empty()) return;
            int total = (int)meta->entries.size();
            std::lock_guard<std::mutex> lock(mtx);
            if (job.jobGen != imageGen.load(std::memory_order_acquire)) return;
            for (int k = 0; k < job.count && k < total; k++) {
                int idx = job.fromEnd ? (total - 1 - k) : k;
                const auto& e = meta->entries[idx];
                uint64_t pid = GetOrAssignPageIdLocked(targetArc, meta->key.fileSize, meta->key.lastWriteUtc, true, e.rawIndex);
                if (tier1Map.count(pid) != 0) continue;
                Job pj;
                pj.kind = InternalKind::Page;
                pj.category = CacheJobCategory::ThumbPreload; // Do NOT fire ImageView callback for sibling container!
                pj.jobGen = thumbPreloadGen.load(std::memory_order_acquire);
                pj.priority = job.priority + k;
                pj.req.pageId = pid;
                pj.req.imageGen = job.jobGen;
                pj.req.pageIndex = idx;
                pj.req.isArchive = true;
                pj.req.containerPath = targetArc;
                pj.req.containerSize = meta->key.fileSize;
                pj.req.containerMtime = meta->key.lastWriteUtc;
                pj.req.rawIndex = e.rawIndex;
                pj.req.priority = pj.priority;
                pj.req.decodeToTier1 = true;
                pj.req.speculative = false; // Always keep sibling edge page ready!
                pj.req.category = CacheJobCategory::ThumbPreload;
                PushOrPromoteJobLocked(std::move(pj));
            }
            cv.notify_all();
        } else {
            auto files = ListFolderImagesSorted(job.containerPath);
            if (files.empty()) return;
            int total = (int)files.size();
            int n = std::min(job.count, total);
            std::vector<std::tuple<int, uint64_t, uint64_t>> metas;
            metas.reserve(n);
            for (int k = 0; k < n; k++) {
                int idx = job.fromEnd ? (total - 1 - k) : k;
                uint64_t sz = 0, mt = 0;
                QueryFileMeta(files[idx], sz, mt);
                metas.emplace_back(idx, sz, mt);
            }
            std::lock_guard<std::mutex> lock(mtx);
            if (job.jobGen != imageGen.load(std::memory_order_acquire)) return;
            for (int k = 0; k < n; k++) {
                auto [idx, sz, mt] = metas[k];
                uint64_t pid = GetOrAssignPageIdLocked(files[idx], sz, mt, false, 0);
                if (tier1Map.count(pid) != 0) continue;
                Job pj;
                pj.kind = InternalKind::Page;
                pj.category = CacheJobCategory::ThumbPreload;
                pj.jobGen = thumbPreloadGen.load(std::memory_order_acquire);
                pj.priority = job.priority + k;
                pj.req.pageId = pid;
                pj.req.imageGen = job.jobGen;
                pj.req.pageIndex = idx;
                pj.req.isArchive = false;
                pj.req.containerPath = job.containerPath;
                pj.req.looseFilePath = files[idx];
                pj.req.priority = pj.priority;
                pj.req.decodeToTier1 = true;
                pj.req.speculative = false;
                pj.req.category = CacheJobCategory::ThumbPreload;
                PushOrPromoteJobLocked(std::move(pj));
            }
            cv.notify_all();
        }
    }

    void RunParentList(const Job& job) {
        if (!thumbStore || !thumbStore->IsOpen()) return;
        if (job.jobGen != parentWarmGen.load(std::memory_order_acquire)) return;
        auto items = ListFolderThumbItems(job.containerPath, job.thumbMaxDim);
        if (items.empty()) return;
        // Cap parent folder background warming to 250 items so gigantic Downloads dirs don't thrash CPU
        size_t lim = std::min<size_t>(items.size(), 250);
        std::lock_guard<std::mutex> lock(mtx);
        if (job.jobGen != parentWarmGen.load(std::memory_order_acquire)) return;
        for (size_t i = 0; i < lim; i++) {
            Job tj;
            tj.kind = InternalKind::ParentThumbItem;
            tj.category = CacheJobCategory::ParentThumbWarm;
            tj.jobGen = job.jobGen;
            tj.priority = kPrioParentWarm + (int)i;
            tj.thumbMaxDim = job.thumbMaxDim;
            tj.thumbItem = std::move(items[i]);
            PushOrPromoteJobLocked(std::move(tj));
        }
        cv.notify_all();
    }

    void RunParentThumbItem(const Job& job) {
        if (!archive || !thumbStore || !thumbStore->IsOpen()) return;
        if (job.jobGen != parentWarmGen.load(std::memory_order_acquire)) return;
        std::shared_ptr<DecodedFrame> unused;
        bool cacheHit = false;
        bool ok = LoadOrGenerateThumbForItem(
            job.thumbItem, *archive, *thumbStore,
            job.thumbMaxDim, job.thumbMaxDim,
            unused, cacheHit, &parentWarmGen, job.jobGen);
        if (ok && !cacheHit) {
            std::lock_guard<std::mutex> lock(mtx);
            parentThumbsWarmed++;
        }
    }

    void WorkerLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        while (true) {
            Job job;
            bool trackedPage = false;
            {
                std::unique_lock<std::mutex> lock(mtx);
                cv.wait(lock, [&]() { return stopping.load(std::memory_order_acquire) || !queue.empty(); });
                if (stopping.load(std::memory_order_acquire)) return;

                // Pick lowest (priority, seq)
                auto bestIt = queue.begin();
                for (auto it = queue.begin(); it != queue.end(); ++it) {
                    if (it->priority < bestIt->priority ||
                        (it->priority == bestIt->priority && it->seq < bestIt->seq)) {
                        bestIt = it;
                    }
                }
                size_t bestIdx = (size_t)(bestIt - queue.begin());
                job = std::move(*bestIt);
                if (job.kind == InternalKind::Page) {
                    queuedPageIndex.erase(job.req.pageId);
                }
                if (bestIdx + 1 < queue.size()) {
                    queue[bestIdx] = std::move(queue.back());
                    if (queue[bestIdx].kind == InternalKind::Page) {
                        queuedPageIndex[queue[bestIdx].req.pageId] = bestIdx;
                    }
                }
                queue.pop_back();

                if (job.jobGen != CurrentGenFor(job.category)) {
                    jobsAborted++;
                    continue;
                }
                if (job.kind == InternalKind::Page) {
                    inFlightPages.insert(job.req.pageId);
                    trackedPage = true;
                }
            }

            switch (job.kind) {
                case InternalKind::Page:
                    RunPageJob(job);
                    break;
                case InternalKind::ResolveHeadPages:
                    RunResolveHeadPages(job);
                    break;
                case InternalKind::ResolveSiblingEdges:
                    RunResolveSiblingEdges(job);
                    break;
                case InternalKind::ParentList:
                    RunParentList(job);
                    break;
                case InternalKind::ParentThumbItem:
                    RunParentThumbItem(job);
                    break;
            }

            if (trackedPage) {
                std::vector<CachedPageRequest> readyWaiters;
                std::shared_ptr<const DecodedFrame> t1;
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    inFlightPages.erase(job.req.pageId);
                    auto wit = deferredImageWaiters.find(job.req.pageId);
                    if (wit != deferredImageWaiters.end()) {
                        std::vector<CachedPageRequest> waiters = std::move(wit->second);
                        deferredImageWaiters.erase(wit);
                        uint64_t curImgGen = imageGen.load(std::memory_order_acquire);
                        t1 = GetTier1Locked(job.req.pageId, false);
                        if (t1) {
                            for (auto& w : waiters) {
                                if (w.imageGen != curImgGen) continue;
                                if (job.category == CacheJobCategory::ImagePage &&
                                    job.jobGen == w.imageGen &&
                                    job.req.pageIndex == w.pageIndex) {
                                    continue;
                                }
                                readyWaiters.push_back(std::move(w));
                            }
                        } else {
                            bool skippedByJobMode = (job.req.speculative || !job.req.decodeToTier1);
                            bool sameGenImage = (job.category == CacheJobCategory::ImagePage && job.jobGen == curImgGen);
                            if (skippedByJobMode || !sameGenImage) {
                                const CachedPageRequest* bestW = nullptr;
                                for (const auto& w : waiters) {
                                    if (w.imageGen != curImgGen) continue;
                                    if (sameGenImage && w.speculative) continue;
                                    if (!bestW || w.priority < bestW->priority) bestW = &w;
                                }
                                if (bestW) {
                                    Job rj;
                                    rj.kind = InternalKind::Page;
                                    rj.category = CacheJobCategory::ImagePage;
                                    rj.jobGen = bestW->imageGen;
                                    rj.priority = bestW->priority;
                                    rj.req = *bestW;
                                    rj.req.category = CacheJobCategory::ImagePage;
                                    rj.req.decodeToTier1 = true;
                                    if (sameGenImage) rj.req.speculative = false;
                                    PushOrPromoteJobLocked(std::move(rj));
                                    cv.notify_one();
                                }
                            }
                        }
                    }
                }
                if (t1 && onPageReady) {
                    for (const auto& w : readyWaiters) {
                        onPageReady(w.imageGen, w.pageId, w.pageIndex, t1, "");
                    }
                }
            }
        }
    }
};

// 3. Public API
CachePool::CachePool() : impl_(std::make_unique<Impl>()) {}
CachePool::~CachePool() { Stop(); }

void CachePool::Start(ArchiveEngine* archive, ThumbStore* thumbStore, const CachePoolConfig& cfg, PageReadyFn onPageReady) {
    Stop();
    impl_->archive = archive;
    impl_->thumbStore = thumbStore;
    impl_->cfg = cfg;
    impl_->onPageReady = std::move(onPageReady);
    impl_->stopping.store(false, std::memory_order_release);

    int n = cfg.threadCount;
    if (n <= 0) {
        unsigned hc = std::thread::hardware_concurrency();
        n = std::clamp((int)(hc / 2), 2, 6);
    }
    for (int i = 0; i < n; i++) {
        impl_->workers.emplace_back([this]() { impl_->WorkerLoop(); });
    }
}

void CachePool::SetPageSizeCallback(PageSizeFn onPageSize) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->onPageSize = std::move(onPageSize);
}

void CachePool::Stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        impl_->stopping.store(true, std::memory_order_release);
        impl_->imageGen.fetch_add(1, std::memory_order_acq_rel);
        impl_->thumbPreloadGen.fetch_add(1, std::memory_order_acq_rel);
        impl_->parentWarmGen.fetch_add(1, std::memory_order_acq_rel);
        impl_->queue.clear();
        impl_->queuedPageIndex.clear();
        impl_->deferredImageWaiters.clear();
    }
    impl_->cv.notify_all();
    for (auto& t : impl_->workers) {
        if (t.joinable()) t.join();
    }
    impl_->workers.clear();
}

void CachePool::UpdateConfig(const CachePoolConfig& cfg) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->cfg.decodedBudgetBytes = cfg.decodedBudgetBytes;
    impl_->cfg.compressedBudgetBytes = cfg.compressedBudgetBytes;
    impl_->cfg.solidSinglePassMaxBytes = cfg.solidSinglePassMaxBytes;
    impl_->cfg.maxDecodeEdge = cfg.maxDecodeEdge;
    while (impl_->tier1UsedBytes > impl_->cfg.decodedBudgetBytes && !impl_->tier1List.empty()) {
        auto& back = impl_->tier1List.back();
        impl_->tier1UsedBytes -= back.bytes;
        impl_->tier1Map.erase(back.pageId);
        impl_->tier1List.pop_back();
        impl_->tier1Evictions++;
    }
    while (impl_->tier2UsedBytes > impl_->cfg.compressedBudgetBytes && !impl_->tier2List.empty()) {
        auto& back = impl_->tier2List.back();
        impl_->tier2UsedBytes -= back.size;
        impl_->tier2Map.erase(back.pageId);
        impl_->tier2List.pop_back();
        impl_->tier2Evictions++;
    }
}

uint64_t CachePool::GetOrAssignPageId(
    const std::wstring& containerPath,
    uint64_t fileSize,
    uint64_t mtimeUtc,
    bool isArchive,
    uint32_t rawOrPageIndex)
{
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->GetOrAssignPageIdLocked(containerPath, fileSize, mtimeUtc, isArchive, rawOrPageIndex);
}

std::shared_ptr<const ArchiveOpenResult> CachePool::GetArchiveIndex(const std::wstring& archivePath) {
    return impl_->GetArchiveIndexImpl(archivePath);
}

void CachePool::InvalidateContainer(const std::wstring& path) {
    std::wstring norm = NormalizeKeyPath(path);
    std::wstring childPrefix = norm + L"|";
    std::lock_guard<std::mutex> lock(impl_->mtx);
    for (auto it = impl_->archiveMetaCache.begin(); it != impl_->archiveMetaCache.end(); ) {
        if (it->first == norm || it->first.rfind(childPrefix, 0) == 0) {
            it = impl_->archiveMetaCache.erase(it);
        } else {
            ++it;
        }
    }
}

std::shared_ptr<const DecodedFrame> CachePool::GetDecoded(uint64_t pageId) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->GetTier1Locked(pageId, true);
}

bool CachePool::HasDecoded(uint64_t pageId) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->tier1Map.count(pageId) != 0;
}

bool CachePool::HasCompressed(uint64_t pageId) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->tier2Map.count(pageId) != 0;
}

void CachePool::PutDecodedForTest(uint64_t pageId, std::shared_ptr<const DecodedFrame> frame) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->PutTier1Locked(pageId, std::move(frame));
}

void CachePool::PutCompressed(uint64_t pageId, std::vector<uint8_t> bytes) {
    auto sp = std::make_shared<std::vector<uint8_t>>(std::move(bytes));
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->PutTier2Locked(pageId, std::move(sp));
}

uint64_t CachePool::BumpImageGen() {
    uint64_t g = impl_->imageGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->queue.erase(
        std::remove_if(impl_->queue.begin(), impl_->queue.end(), [](const Impl::Job& j) {
            return j.category == CacheJobCategory::ImagePage || j.kind == Impl::InternalKind::ResolveSiblingEdges;
        }),
        impl_->queue.end());
    impl_->RebuildQueuedPageIndexLocked();
    for (auto it = impl_->deferredImageWaiters.begin(); it != impl_->deferredImageWaiters.end(); ) {
        auto& vec = it->second;
        vec.erase(
            std::remove_if(vec.begin(), vec.end(), [g](const CachedPageRequest& w) {
                return w.imageGen != g;
            }),
            vec.end());
        if (vec.empty()) it = impl_->deferredImageWaiters.erase(it);
        else ++it;
    }
    return g;
}

uint64_t CachePool::CurrentImageGen() const {
    return impl_->imageGen.load(std::memory_order_acquire);
}

uint64_t CachePool::BumpThumbPreloadGen(const std::wstring& keepContainerPath) {
    std::wstring keepNorm = keepContainerPath.empty() ? L"" : NormalizeKeyPath(keepContainerPath);
    uint64_t g = impl_->thumbPreloadGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->thumbKeepFilterActive = false;
    impl_->activeThumbKeepT1.clear();
    impl_->activeThumbKeepT2.clear();
    impl_->queue.erase(
        std::remove_if(impl_->queue.begin(), impl_->queue.end(), [&](Impl::Job& j) {
            if (j.category != CacheJobCategory::ThumbPreload) return false;
            if (!keepNorm.empty()) {
                std::wstring jpath = (j.kind == Impl::InternalKind::Page) ? j.req.containerPath : j.containerPath;
                if (NormalizeKeyPath(jpath) == keepNorm) {
                    j.jobGen = g;
                    return false;
                }
            }
            return true;
        }),
        impl_->queue.end());
    impl_->RebuildQueuedPageIndexLocked();
    return g;
}

uint64_t CachePool::CurrentThumbPreloadGen() const {
    return impl_->thumbPreloadGen.load(std::memory_order_acquire);
}

void CachePool::CancelParentWarm() {
    impl_->parentWarmGen.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->lastWarmedParentDir.clear();
    impl_->queue.erase(
        std::remove_if(impl_->queue.begin(), impl_->queue.end(), [](const Impl::Job& j) {
            return j.category == CacheJobCategory::ParentThumbWarm;
        }),
        impl_->queue.end());
    impl_->RebuildQueuedPageIndexLocked();
}

void CachePool::Enqueue(const CachedPageRequest& req) {
    if (req.pageId == 0) return;
    std::shared_ptr<const DecodedFrame> immediateHit;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        immediateHit = impl_->GetTier1Locked(req.pageId, false);
        if (!immediateHit) {
            Impl::Job j;
            j.kind = Impl::InternalKind::Page;
            j.category = req.category;
            j.jobGen = (req.category == CacheJobCategory::ImagePage) ? req.imageGen : impl_->CurrentGenFor(req.category);
            j.priority = req.priority;
            j.req = req;
            impl_->PushOrPromoteJobLocked(std::move(j));
            impl_->cv.notify_one();
            return;
        }
    }
    if (immediateHit && req.category == CacheJobCategory::ImagePage && impl_->onPageReady) {
        impl_->onPageReady(req.imageGen, req.pageId, req.pageIndex, immediateHit, "");
    }
}

void CachePool::EnqueueContainerHeadPages(
    const std::wstring& containerPath,
    bool isArchive,
    int maxPages,
    int basePriority,
    bool decodeToTier1,
    bool speculative,
    int tier1MaxPages)
{
    if (maxPages <= 0 || containerPath.empty()) return;
    std::lock_guard<std::mutex> lock(impl_->mtx);
    Impl::Job j;
    j.kind = Impl::InternalKind::ResolveHeadPages;
    j.category = CacheJobCategory::ThumbPreload;
    j.jobGen = impl_->thumbPreloadGen.load(std::memory_order_acquire);
    j.priority = basePriority;
    j.containerPath = containerPath;
    j.isArchive = isArchive;
    j.count = maxPages;
    j.tier1MaxPages = tier1MaxPages;
    j.decodeToTier1 = decodeToTier1;
    j.speculative = speculative;
    j.seq = impl_->nextSeq++;
    impl_->queue.push_back(std::move(j));
    impl_->cv.notify_one();
}

void CachePool::EnqueueSiblingEdges(
    uint64_t imageGen,
    const std::wstring& siblingPath,
    bool fromEnd,
    int count,
    int priority)
{
    if (count <= 0 || siblingPath.empty()) return;
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (imageGen != impl_->imageGen.load(std::memory_order_acquire)) return;
    Impl::Job j;
    j.kind = Impl::InternalKind::ResolveSiblingEdges;
    j.category = CacheJobCategory::ImagePage;
    j.jobGen = imageGen;
    j.priority = priority;
    j.containerPath = siblingPath;
    j.fromEnd = fromEnd;
    j.count = count;
    j.seq = impl_->nextSeq++;
    impl_->queue.push_back(std::move(j));
    impl_->cv.notify_one();
}

void CachePool::ScheduleParentFolderThumbWarm(const std::wstring& parentFolderPath, int thumbMaxDim) {
    if (parentFolderPath.empty() || !impl_->thumbStore || !impl_->thumbStore->IsOpen()) return;
    std::wstring norm = NormalizeKeyPath(parentFolderPath);
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (norm == impl_->lastWarmedParentDir) return;
    impl_->lastWarmedParentDir = norm;
    uint64_t g = impl_->parentWarmGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    impl_->queue.erase(
        std::remove_if(impl_->queue.begin(), impl_->queue.end(), [](const Impl::Job& j) {
            return j.category == CacheJobCategory::ParentThumbWarm;
        }),
        impl_->queue.end());
    impl_->RebuildQueuedPageIndexLocked();
    Impl::Job j;
    j.kind = Impl::InternalKind::ParentList;
    j.category = CacheJobCategory::ParentThumbWarm;
    j.jobGen = g;
    j.priority = kPrioParentWarm;
    j.containerPath = parentFolderPath;
    j.thumbMaxDim = thumbMaxDim;
    j.seq = impl_->nextSeq++;
    impl_->queue.push_back(std::move(j));
    impl_->cv.notify_one();
}

void CachePool::ClearAllCaches() {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->tier1List.clear();
    impl_->tier1Map.clear();
    impl_->tier1UsedBytes = 0;
    impl_->tier2List.clear();
    impl_->tier2Map.clear();
    impl_->tier2UsedBytes = 0;
    impl_->archiveMetaCache.clear();
    impl_->lastWarmedParentDir.clear();
    impl_->pageIdMap.clear();
    impl_->pageIdToFolderId.clear();
    impl_->pageIdToNormPath.clear();
    impl_->folderIdMap.clear();
    impl_->recentContainers.clear();
    impl_->thumbKeepFilterActive = false;
    impl_->activeThumbKeepT1.clear();
    impl_->activeThumbKeepT2.clear();
    impl_->deferredImageWaiters.clear();
    impl_->RebuildQueuedPageIndexLocked();
}

void CachePool::EvictOutsideFolder(const std::wstring& keepFolderPath) {
    std::wstring keepNorm = NormalizeKeyPath(keepFolderPath);
    if (keepNorm.empty()) return;
    uint64_t t1Dropped = 0, t2Dropped = 0;
    size_t t1BytesDropped = 0, t2BytesDropped = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        std::unordered_set<uint32_t> keepFids;
        for (const auto& [fnorm, fid] : impl_->folderIdMap) {
            if (IsSameOrAncestorNormFolder(fnorm, keepNorm)) keepFids.insert(fid);
        }

        auto belongsToKeep = [&](uint64_t pageId) -> bool {
            if (keepFids.empty()) return false;
            auto pf = impl_->pageIdToFolderId.find(pageId);
            return pf != impl_->pageIdToFolderId.end() && keepFids.count(pf->second) != 0;
        };

        for (auto it = impl_->tier1List.begin(); it != impl_->tier1List.end(); ) {
            if (!belongsToKeep(it->pageId)) {
                t1BytesDropped += it->bytes;
                impl_->tier1UsedBytes -= it->bytes;
                impl_->tier1Map.erase(it->pageId);
                it = impl_->tier1List.erase(it);
                impl_->tier1Evictions++;
                t1Dropped++;
            } else {
                ++it;
            }
        }
        for (auto it = impl_->tier2List.begin(); it != impl_->tier2List.end(); ) {
            if (!belongsToKeep(it->pageId)) {
                t2BytesDropped += it->size;
                impl_->tier2UsedBytes -= it->size;
                impl_->tier2Map.erase(it->pageId);
                it = impl_->tier2List.erase(it);
                impl_->tier2Evictions++;
                t2Dropped++;
            } else {
                ++it;
            }
        }
        for (auto it = impl_->archiveMetaCache.begin(); it != impl_->archiveMetaCache.end(); ) {
            if (!IsSameOrAncestorNormFolder(ParentDirOfNormKey(it->first), keepNorm)) {
                it = impl_->archiveMetaCache.erase(it);
            } else {
                ++it;
            }
        }
        // Drop evicted containers from recentContainers so stale entries don't consume slots of the 15-zip cap
        for (auto it = impl_->recentContainers.begin(); it != impl_->recentContainers.end(); ) {
            if (!IsSameOrAncestorNormFolder(ParentDirOfNormKey(it->normPath), keepNorm)) {
                it = impl_->recentContainers.erase(it);
            } else {
                ++it;
            }
        }
        // Cancel stale off-folder speculative preloads and parent thumbnail warming
        impl_->queue.erase(
            std::remove_if(impl_->queue.begin(), impl_->queue.end(), [&](const Impl::Job& j) {
                if (j.category == CacheJobCategory::ParentThumbWarm) {
                    std::wstring p = (j.kind == Impl::InternalKind::ParentList)
                        ? NormalizeKeyPath(j.containerPath)
                        : ParentDirOfNormKey(NormalizeKeyPath(j.thumbItem.path));
                    return !IsSameOrAncestorNormFolder(p, keepNorm);
                }
                if (j.category == CacheJobCategory::ThumbPreload) {
                    std::wstring jpath = (j.kind == Impl::InternalKind::Page) ? j.req.containerPath : j.containerPath;
                    return !IsSameOrAncestorNormFolder(ParentDirOfNormKey(NormalizeKeyPath(jpath)), keepNorm);
                }
                return false;
            }),
            impl_->queue.end());
        impl_->RebuildQueuedPageIndexLocked();
        if (!impl_->lastWarmedParentDir.empty() && !IsSameOrAncestorNormFolder(impl_->lastWarmedParentDir, keepNorm)) {
            impl_->lastWarmedParentDir.clear();
        }
        // Prune evicted IDs out of pageIdMap / pageIdToFolderId when not cached or in-flight
        for (auto it = impl_->pageIdMap.begin(); it != impl_->pageIdMap.end(); ) {
            uint64_t pid = it->second;
            if (!belongsToKeep(pid) &&
                impl_->tier1Map.count(pid) == 0 &&
                impl_->tier2Map.count(pid) == 0 &&
                impl_->inFlightPages.count(pid) == 0) {
                impl_->pageIdToFolderId.erase(pid);
                impl_->pageIdToNormPath.erase(pid);
                it = impl_->pageIdMap.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = impl_->folderIdMap.begin(); it != impl_->folderIdMap.end(); ) {
            if (!IsSameOrAncestorNormFolder(it->first, keepNorm)) {
                bool anyRef = false;
                for (const auto& [pid, fid] : impl_->pageIdToFolderId) {
                    if (fid == it->second) { anyRef = true; break; }
                }
                if (!anyRef) { it = impl_->folderIdMap.erase(it); continue; }
            }
            ++it;
        }
    }
    if (t1Dropped > 0 || t2Dropped > 0) {
        LogFmt(LogLevel::Info,
               "EvictOutsideFolder('%s'): dropped t1=%llu (%.1fMB) t2=%llu (%.1fMB)",
               WideToUtf8(keepNorm).c_str(),
               (unsigned long long)t1Dropped, t1BytesDropped / (1024.0 * 1024.0),
               (unsigned long long)t2Dropped, t2BytesDropped / (1024.0 * 1024.0));
    }
}

std::vector<uint64_t> CachePool::OnContainerActivated(
    const std::wstring& containerPath,
    const std::vector<uint64_t>& orderedPageIds,
    size_t maxRetainedContainers)
{
    std::vector<uint64_t> evictedPageIds;
    std::wstring normC = NormalizeKeyPath(containerPath);
    if (normC.empty()) return evictedPageIds;

    uint64_t t1Dropped = 0, t2Dropped = 0;
    size_t t1BytesDropped = 0, t2BytesDropped = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        impl_->thumbKeepFilterActive = false;
        impl_->activeThumbKeepT1.clear();
        impl_->activeThumbKeepT2.clear();
        // Move active container to MRU front and refresh its sorted page list (never trimmed!).
        auto found = impl_->recentContainers.end();
        for (auto it = impl_->recentContainers.begin(); it != impl_->recentContainers.end(); ++it) {
            if (it->normPath == normC) { found = it; break; }
        }
        if (found != impl_->recentContainers.end()) {
            found->orderedPageIds = orderedPageIds;
            found->middleTrimmed = false;
            impl_->recentContainers.splice(impl_->recentContainers.begin(), impl_->recentContainers, found);
        } else {
            impl_->recentContainers.push_front({ normC, orderedPageIds, false });
        }

        auto dropPage = [&](uint64_t pid) {
            bool dropped = false;
            auto t1It = impl_->tier1Map.find(pid);
            if (t1It != impl_->tier1Map.end()) {
                t1BytesDropped += t1It->second->bytes;
                impl_->tier1UsedBytes -= t1It->second->bytes;
                impl_->tier1List.erase(t1It->second);
                impl_->tier1Map.erase(t1It);
                impl_->tier1Evictions++;
                t1Dropped++;
                dropped = true;
            }
            auto t2It = impl_->tier2Map.find(pid);
            if (t2It != impl_->tier2Map.end()) {
                t2BytesDropped += t2It->second->size;
                impl_->tier2UsedBytes -= t2It->second->size;
                impl_->tier2List.erase(t2It->second);
                impl_->tier2Map.erase(t2It);
                impl_->tier2Evictions++;
                t2Dropped++;
                dropped = true;
            }
            if (dropped) evictedPageIds.push_back(pid);
        };

        // Keep pos 0 (current) & pos 1 (previous) full.
        // For pos 2 .. maxRetainedContainers-1: trim middle pages, keeping head(0, 1) + tail(last).
        // For pos >= maxRetainedContainers: evict all pages and drop container entry.
        size_t pos = 0;
        for (auto it = impl_->recentContainers.begin(); it != impl_->recentContainers.end(); ++pos) {
            if (pos >= 2 && pos < maxRetainedContainers) {
                if (!it->middleTrimmed && it->orderedPageIds.size() > 3) {
                    size_t n = it->orderedPageIds.size();
                    for (size_t i = 2; i + 1 < n; i++) {
                        dropPage(it->orderedPageIds[i]);
                    }
                    it->middleTrimmed = true;
                }
                ++it;
            } else if (pos >= maxRetainedContainers) {
                for (uint64_t pid : it->orderedPageIds) {
                    dropPage(pid);
                }
                it = impl_->recentContainers.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (t1Dropped > 0 || t2Dropped > 0) {
        LogFmt(LogLevel::Info,
               "TrimContainers('%s', cap=%zu): dropped t1=%llu (%.1fMB) t2=%llu (%.1fMB)",
               WideToUtf8(normC).c_str(), maxRetainedContainers,
               (unsigned long long)t1Dropped, t1BytesDropped / (1024.0 * 1024.0),
               (unsigned long long)t2Dropped, t2BytesDropped / (1024.0 * 1024.0));
    }
    return evictedPageIds;
}

void CachePool::TrimThumbPreloads(
    const std::vector<std::wstring>& keepT1Paths,
    const std::vector<std::wstring>& keepT2Paths)
{
    std::unordered_set<std::wstring> keepT1;
    std::unordered_set<std::wstring> keepT2;
    keepT1.reserve(keepT1Paths.size() + 4);
    keepT2.reserve(keepT2Paths.size() + keepT1Paths.size() + 4);
    for (const auto& p : keepT1Paths) {
        if (!p.empty()) {
            std::wstring n = NormalizeKeyPath(p);
            keepT1.insert(n);
            keepT2.insert(std::move(n));
        }
    }
    for (const auto& p : keepT2Paths) {
        if (!p.empty()) keepT2.insert(NormalizeKeyPath(p));
    }

    uint64_t t1Dropped = 0, t2Dropped = 0, jobsDropped = 0;
    size_t t1BytesDropped = 0, t2BytesDropped = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        impl_->thumbKeepFilterActive = true;
        impl_->activeThumbKeepT1 = keepT1;
        impl_->activeThumbKeepT2 = keepT2;

        // Never evict the currently active or most recently left ImageView container (pos 0..1)
        size_t pos = 0;
        for (const auto& rc : impl_->recentContainers) {
            if (pos >= 2) break;
            keepT1.insert(rc.normPath);
            keepT2.insert(rc.normPath);
            pos++;
        }

        for (auto it = impl_->tier1List.begin(); it != impl_->tier1List.end(); ) {
            if (!impl_->IsPageInKeepSetLocked(it->pageId, keepT1)) {
                t1BytesDropped += it->bytes;
                impl_->tier1UsedBytes -= it->bytes;
                impl_->tier1Map.erase(it->pageId);
                it = impl_->tier1List.erase(it);
                impl_->tier1Evictions++;
                t1Dropped++;
            } else {
                ++it;
            }
        }
        for (auto it = impl_->tier2List.begin(); it != impl_->tier2List.end(); ) {
            if (!impl_->IsPageInKeepSetLocked(it->pageId, keepT2)) {
                t2BytesDropped += it->size;
                impl_->tier2UsedBytes -= it->size;
                impl_->tier2Map.erase(it->pageId);
                it = impl_->tier2List.erase(it);
                impl_->tier2Evictions++;
                t2Dropped++;
            } else {
                ++it;
            }
        }
        // Drop queued off-screen ThumbPreload jobs; downgrade keepT2-only jobs from T1 decode to T2 bytes.
        impl_->queue.erase(
            std::remove_if(impl_->queue.begin(), impl_->queue.end(), [&](Impl::Job& j) {
                if (j.category != CacheJobCategory::ThumbPreload) return false;
                std::wstring jpath = (j.kind == Impl::InternalKind::Page) ? j.req.containerPath : j.containerPath;
                std::wstring norm = NormalizeKeyPath(jpath);
                if (keepT2.count(norm) == 0) {
                    jobsDropped++;
                    return true;
                }
                if (keepT1.count(norm) == 0) {
                    if (j.kind == Impl::InternalKind::Page) j.req.decodeToTier1 = false;
                    else j.decodeToTier1 = false;
                }
                return false;
            }),
            impl_->queue.end());
        impl_->RebuildQueuedPageIndexLocked();
    }
    if (t1Dropped > 0 || t2Dropped > 0 || jobsDropped > 0) {
        LogFmt(LogLevel::Info,
               "TrimThumbPreloads(k1=%zu,k2=%zu): t1=%llu (%.1fMB) t2=%llu (%.1fMB) qdrop=%llu",
               keepT1.size(), keepT2.size(),
               (unsigned long long)t1Dropped, t1BytesDropped / (1024.0 * 1024.0),
               (unsigned long long)t2Dropped, t2BytesDropped / (1024.0 * 1024.0),
               (unsigned long long)jobsDropped);
    }
}

void CachePool::TrimThumbPreloadTier1(const std::vector<std::wstring>& keepContainerPaths) {
    // Legacy wrapper: preserves Tier-2 untouched when only Tier-1 trimming is requested.
    std::vector<std::wstring> keepT2 = keepContainerPaths;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        for (const auto& [pid, np] : impl_->pageIdToNormPath) {
            if (impl_->tier2Map.count(pid) != 0) keepT2.push_back(np);
        }
    }
    TrimThumbPreloads(keepContainerPaths, keepT2);
}

CachePoolStats CachePool::GetStats() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    CachePoolStats s;
    s.tier1UsedBytes = impl_->tier1UsedBytes;
    s.tier1Entries = impl_->tier1List.size();
    s.tier2UsedBytes = impl_->tier2UsedBytes;
    s.tier2Entries = impl_->tier2List.size();
    s.archiveMetaEntries = impl_->archiveMetaCache.size();
    s.pendingJobs = impl_->queue.size();
    s.inFlightPages = impl_->inFlightPages.size();
    s.tier1Hits = impl_->tier1Hits;
    s.tier1Misses = impl_->tier1Misses;
    s.tier2Hits = impl_->tier2Hits;
    s.tier2Misses = impl_->tier2Misses;
    s.tier1Evictions = impl_->tier1Evictions;
    s.tier2Evictions = impl_->tier2Evictions;
    s.solidBatchesRun = impl_->solidBatchesRun;
    s.jobsCompleted = impl_->jobsCompleted;
    s.jobsAborted = impl_->jobsAborted;
    s.parentThumbsWarmed = impl_->parentThumbsWarmed;
    return s;
}

} // namespace mm
