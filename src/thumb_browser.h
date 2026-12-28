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
    uint32_t rawIndex = 0;
    int pageIndex = -1;
    uint64_t fileSize = 0;
    uint64_t lastWriteUtc = 0;
    std::string cacheKey;
};

// 2. Folder & Archive Listing (single FindFirstFileW pass, folders first, dakuten+natural sort)
std::vector<ThumbItem> ListFolderThumbItems(const std::wstring& folderPath, int thumbMaxDim);

std::vector<ThumbItem> ListArchivePageThumbItems(
    const std::wstring& sourcePath,
    bool isArchive,
    const std::vector<ArchiveEntry>& arcEntries,
    const std::vector<std::wstring>& looseFiles,
    int thumbMaxDim);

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
