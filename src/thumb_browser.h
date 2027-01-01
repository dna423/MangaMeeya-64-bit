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

// 1. Thumbnail Entry Metadata
enum class ThumbItemKind { Folder, Archive, LooseImage, ArchivePage };

struct ThumbItem {
    ThumbItemKind kind = ThumbItemKind::LooseImage;
    std::wstring path;
    std::wstring name;
    std::wstring badge;
    std::wstring relDir;           // Relative subfolder path during recursive Ctrl+F search
    uint32_t rawIndex = 0;
    int pageIndex = -1;
    uint64_t fileSize = 0;
    uint64_t lastWriteUtc = 0;
    std::string cacheKey;
    std::shared_ptr<const DecodedFrame> preDecodedFrame;
    uint8_t rotation = 0;
};

// 2. Folder & Archive Listing (single FindFirstFileW pass, folders first, dakuten+natural sort)
std::vector<ThumbItem> ListFolderThumbItems(const std::wstring& folderPath, int thumbMaxDim);

std::vector<ThumbItem> ListArchivePageThumbItems(
    const std::wstring& sourcePath,
    bool isArchive,
    const std::vector<ArchiveEntry>& arcEntries,
    const std::vector<std::wstring>& looseFiles,
    int thumbMaxDim);

// Lists loose images + nested archives inside an outer archive (for Backspace chapter grid).
std::vector<ThumbItem> ListNestedArchiveThumbItems(
    const std::wstring& outerArchivePath,
    const ArchiveOpenResult& openRes,
    int thumbMaxDim);

// Builds a single ThumbItem for a favorited folder, archive, or loose image path.
bool MakeThumbItemForPath(const std::wstring& path, int thumbMaxDim, ThumbItem& outItem);

// Non-blocking recursive metadata crawler (skips junk dirs & reparse points; zero archive opens).
// Returns true if rootFolder was accessible and fully crawled without cancellation.
bool CrawlSingleRootThumbItemsRecursive(
    const std::wstring& rootFolder,
    const std::wstring& relPrefix,
    int thumbMaxDim,
    std::atomic<uint64_t>* cancelGen,
    uint64_t expectedGen,
    int maxDepth,
    size_t maxEntries,
    bool includeLooseImages,
    bool computeCacheKeys,
    const std::function<void(std::vector<ThumbItem>&&)>& onBatch);

void CrawlFolderThumbItemsRecursive(
    const std::wstring& rootFolder,
    int thumbMaxDim,
    std::atomic<uint64_t>* cancelGen,
    uint64_t expectedGen,
    int maxDepth,
    size_t maxEntries,
    const std::function<void(std::vector<ThumbItem>&&)>& onBatch,
    bool includeLooseImages = true,
    bool computeCacheKeys = false);

// Multi-root recursive crawler for cross-drive Favorites Ctrl+F search (includes depth-0 contents inside each root).
void CrawlMultiRootThumbItemsRecursive(
    const std::vector<std::wstring>& rootFolders,
    int thumbMaxDim,
    std::atomic<uint64_t>* cancelGen,
    uint64_t expectedGen,
    int maxDepth,
    size_t maxEntries,
    const std::function<void(std::vector<ThumbItem>&&)>& onBatch,
    bool includeLooseImages = true,
    bool computeCacheKeys = false);

// Computes disambiguated display prefixes for a list of favorite root folders.
std::vector<std::wstring> MakeFavoriteRootPrefixes(const std::vector<std::wstring>& rootFolders);

// Helper: checks if a directory contains at least one direct loose image file.
bool FolderHasDirectImages(const std::wstring& folderPath);

// Helper: queries (fileSize, lastWriteUtc) for a file/dir safely.
bool QueryFileMeta(const std::wstring& path, uint64_t& outSize, uint64_t& outMtimeUtc);

// 3. Cover Resolver (checks SQLite cache first, avoids opening archives on warm hits!)
bool LoadOrGenerateThumbForItem(
    const ThumbItem& item,
    ArchiveEngine& archive,
    ThumbStore& store,
    int maxW,
    int maxH,
    std::shared_ptr<DecodedFrame>& outFrame,
    bool& outCacheHit,
    std::atomic<uint64_t>* cancelGen = nullptr,
    uint64_t expectedGen = 0);

// 4. Priority Background Thumbnail Worker Pool (dynamic scroll reprioritization + viewGen cancel)
using ThumbDecodedFn = std::function<void(uint64_t gen, int index, std::shared_ptr<DecodedFrame> frame, bool cacheHit)>;

class ThumbLoaderPool {
public:
    ThumbLoaderPool();
    ~ThumbLoaderPool();
    ThumbLoaderPool(const ThumbLoaderPool&) = delete;
    ThumbLoaderPool& operator=(const ThumbLoaderPool&) = delete;

    void Start(ArchiveEngine* archive, ThumbStore* store, ThumbDecodedFn onDecoded, int threadCount = 0);
    void Stop();

    uint64_t ResetAndEnqueue(
        const std::vector<ThumbItem>& items,
        int maxW,
        int maxH,
        int visStart,
        int visEnd,
        const std::vector<bool>& skipIndices = {});

    void Reprioritize(uint64_t gen, int visStart, int visEnd);
    void CancelAll();
    size_t PendingCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mm
