#pragma once

#include "archive_7z.h"
#include "decoder.h"
#include "thumb_store.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mm {

// 1. Priorities & Job Categories
enum class CacheJobCategory : uint8_t {
    ImagePage = 0,          // Current doc page, +/-3 prefetch, sibling edge preload
    ThumbPreload = 1,       // First N pages of visible/hovered archives in FolderThumbs
    ParentThumbWarm = 2,    // Background SQLite thumbnail warming for parent folder
};

enum CachePriority : int {
    kPrioCurrentPage = 0,
    kPrioCurrentPrefetch = 10,
    kPrioBoundaryEdge = 20,      // next[0..1] when near end, prev[last]/prev[0] when near start
    kPrioSiblingEdge = 30,       // eager next[0]/prev[0]/prev[last] for instant Shift+L/R
    kPrioThumbHovered = 40,      // hovered / selected / lastVisited archive pages 0..N-1
    kPrioThumbVisible = 50,      // other visible archives on screen (+ distance)
    kPrioThumbNearbyT2 = 200,    // offscreen nearby archives Tier-2 bytes only (+ distance)
    kPrioParentWarm = 500,       // lowest priority parent folder SQLite thumb warming
};

struct CachePoolConfig {
    size_t decodedBudgetBytes = 1536ULL * 1024 * 1024;
    size_t compressedBudgetBytes = 512ULL * 1024 * 1024;
    size_t solidSinglePassMaxBytes = 256ULL * 1024 * 1024;
    int maxDecodeEdge = 0;
    int threadCount = 0;         // 0 = clamp(hw_concurrency / 2, 2, 6)
};

struct CachePoolStats {
    size_t tier1UsedBytes = 0;
    size_t tier1Entries = 0;
    size_t tier2UsedBytes = 0;
    size_t tier2Entries = 0;
    size_t archiveMetaEntries = 0;
    size_t pendingJobs = 0;
    size_t inFlightPages = 0;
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
};

struct CachedPageRequest {
    uint64_t pageId = 0;
    uint64_t imageGen = 0;       // Caller's doc.gen (used to drop stale UI callbacks)
    int pageIndex = 0;           // Logical page index inside caller's document
    bool isArchive = false;
    std::wstring containerPath;
    uint64_t containerSize = 0;
    uint64_t containerMtime = 0;
    uint32_t rawIndex = 0;       // For archive entries
    std::wstring looseFilePath;  // For loose image files
    int priority = kPrioCurrentPage;
    bool decodeToTier1 = true;
    bool speculative = false;    // If true, skips Tier-1 decode when Tier-1 >= 75% budget
    CacheJobCategory category = CacheJobCategory::ImagePage;
};

using PageReadyFn = std::function<void(
    uint64_t imageGen,
    uint64_t pageId,
    int pageIndex,
    std::shared_ptr<const DecodedFrame> frame,
    const std::string& err)>;

using PageSizeFn = std::function<void(
    uint64_t imageGen,
    uint64_t pageId,
    int pageIndex,
    int width,
    int height)>;

// 2. Unified Two-Tier LRU Cache + Priority Prefetch Worker Pool
class CachePool {
public:
    CachePool();
    ~CachePool();
    CachePool(const CachePool&) = delete;
    CachePool& operator=(const CachePool&) = delete;

    void Start(ArchiveEngine* archive, ThumbStore* thumbStore, const CachePoolConfig& cfg, PageReadyFn onPageReady);
    void SetPageSizeCallback(PageSizeFn onPageSize);
    void Stop();
    void UpdateConfig(const CachePoolConfig& cfg);

    // Collision-free monotonic ID mapped from canonical (path, size, mtime, isArchive, rawOrPageIndex).
    // Stable across archive hops so RendererD3D11 Lanczos-3 VRAM tiles survive switching A -> B -> A!
    uint64_t GetOrAssignPageId(
        const std::wstring& containerPath,
        uint64_t fileSize,
        uint64_t mtimeUtc,
        bool isArchive,
        uint32_t rawOrPageIndex);

    // Cached archive indexing (validated against fileSize + mtimeUtc).
    std::shared_ptr<const ArchiveOpenResult> GetArchiveIndex(const std::wstring& archivePath);
    void InvalidateContainer(const std::wstring& path);

    // Non-blocking synchronous cache reads (for 0 ms instant frame-1 display on OpenPath!).
    std::shared_ptr<const DecodedFrame> GetDecoded(uint64_t pageId);
    bool HasDecoded(uint64_t pageId) const;
    bool HasCompressed(uint64_t pageId) const;

    // Direct cache insertion (useful for tests or reusing Thumbnail cover extractions).
    void PutDecodedForTest(uint64_t pageId, std::shared_ptr<const DecodedFrame> frame);
    void PutCompressed(uint64_t pageId, std::vector<uint8_t> bytes);

    // Generation management & instant cancellation (wired into 7z.dll Write() E_ABORT).
    uint64_t BumpImageGen();
    uint64_t CurrentImageGen() const;
    uint64_t BumpThumbPreloadGen(const std::wstring& keepContainerPath = L"");
    uint64_t CurrentThumbPreloadGen() const;
    void CancelParentWarm();

    // Enqueue a page fetch/decode job (deduplicated; promotes priority if already queued!).
    void Enqueue(const CachedPageRequest& req);

    // Convenience: enqueue first N pages of an archive or folder (for FolderThumbs pre-warming).
    // tier1MaxPages: -1 = all maxPages decode to Tier-1; >=0 = only first tier1MaxPages decode to Tier-1, rest stay Tier-2.
    void EnqueueContainerHeadPages(
        const std::wstring& containerPath,
        bool isArchive,
        int maxPages,
        int basePriority,
        bool decodeToTier1,
        bool speculative,
        int tier1MaxPages = -1);

    // Convenience: enqueue edge page(s) of a sibling container (next[0..count-1] or prev[last]).
    void EnqueueSiblingEdges(
        uint64_t imageGen,
        const std::wstring& siblingPath,
        bool fromEnd,
        int count,
        int priority);

    // Convenience: low-priority SQLite thumbnail warming for parent folder while in ImageView.
    void ScheduleParentFolderThumbWarm(const std::wstring& parentFolderPath, int thumbMaxDim);

    void ClearAllCaches();
    // Drops Tier-1, Tier-2, archive metadata, and speculative preload jobs outside keepFolderPath
    // (preserves non-root ancestor folders so entering Folder A\Folder 1 keeps Folder A warm).
    void EvictOutsideFolder(const std::wstring& keepFolderPath);
    // Records an opened container's ordered page IDs (MRU). Keeps current + previous container full,
    // trims containers #3..maxRetained to head(2) + tail(1), and evicts containers past maxRetained.
    // Returns evicted page IDs so RendererD3D11 can drop matching VRAM tiles.
    std::vector<uint64_t> OnContainerActivated(
        const std::wstring& containerPath,
        const std::vector<uint64_t>& orderedPageIds,
        size_t maxRetainedContainers = 15);
    // Evicts Tier-1 decoded pages outside keepT1Paths AND Tier-2 compressed pages outside
    // keepT2Paths (plus recent containers pos 0..1), cancels queued off-screen ThumbPreload jobs,
    // and blocks in-flight workers from re-inserting scrolled-past pages while in FolderThumbs.
    void TrimThumbPreloads(
        const std::vector<std::wstring>& keepT1Paths,
        const std::vector<std::wstring>& keepT2Paths);
    void TrimThumbPreloadTier1(const std::vector<std::wstring>& keepContainerPaths);
    CachePoolStats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mm
