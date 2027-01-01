#pragma once

#include "decoder.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mm {

// 1. Default Store Path Helper (%LOCALAPPDATA%\MangaMeeyaX64\thumbs\thumbs.db or portable)
std::wstring GetDefaultThumbDbPath(const std::wstring& exeDir, bool portable);

// 2. Deterministic SHA-256 Helpers (Windows native BCrypt, zero OpenSSL)
std::string ComputeSha256Hex(const uint8_t* data, size_t len);
std::string ComputeThumbCacheKey(
    std::wstring_view normalizedFullPath,
    uint64_t fileSize,
    uint64_t lastWriteUtc,
    int thumbMaxDim,
    std::wstring_view subEntryTag = L"");

// 3. Linear-Light Area/Box Downsampler for crisp moire-free thumbnails (<= maxDim)
DecodedFrame DownsampleBgraForThumb(const DecodedFrame& src, int maxW, int maxH);

// 4. Persistent SQLite WAL Thumbnail Store
//    - PRAGMA page_size=16384 + auto_vacuum=INCREMENTAL set before CREATE TABLE
//    - Separate read/write WAL connections so reads never block behind commits
//    - Zero synchronous UPDATE on cache hit; batched writer thread flushes puts & LRU touches
struct ThumbStoreStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t putsQueued = 0;
    uint64_t commits = 0;
    int pageSize = 0;
    int autoVacuum = 0;
    int synchronous = -1;
    std::string journalMode;
};

struct FavIndexRow {
    std::wstring rootKey;       // Normalized favorite root path (matching key)
    std::wstring path;          // Original full path
    std::wstring name;          // Leaf name
    std::wstring relDir;        // Display relative dir (with favorite root prefix)
    int kind = 0;               // 0=Folder, 1=Archive, 2=LooseImage
    uint64_t fileSize = 0;
    uint64_t lastWriteUtc = 0;
};

class ThumbStore {
public:
    ThumbStore();
    ~ThumbStore();
    ThumbStore(const ThumbStore&) = delete;
    ThumbStore& operator=(const ThumbStore&) = delete;

    bool Open(const std::wstring& dbPath, uint64_t maxStoreBytes = 2ULL * 1024 * 1024 * 1024);
    void Close(); // Flushes all queued writes & pending LRU touches cleanly
    bool IsOpen() const;

    // Thread-safe read-only lookup. Buffers last_accessed touch in memory (never writes synchronously!).
    bool Lookup(const std::string& cacheKey, std::shared_ptr<DecodedFrame>& outFrame);

    // Encodes frame to WebP and queues an asynchronous batched write (returns immediately).
    void PutAsync(const std::string& cacheKey, const DecodedFrame& thumbFrame, float webpQuality = 82.0f);

    // Persistent Favorites search index (shared thumbs.db WAL store, zero external daemon).
    std::vector<FavIndexRow> LoadFavoritesIndex(const std::vector<std::wstring>& rootPaths);
    bool ApplyFavoritesIndexDelta(
        const std::vector<FavIndexRow>& upserts,
        const std::vector<std::wstring>& deletePaths,
        std::atomic<uint64_t>* cancelGen = nullptr,
        uint64_t expectedGen = 0);
    bool DeleteFavoritesRoot(const std::wstring& rootPath);

    // Persistent MS-IME IFELanguage Kanji -> Hiragana readings cache.
    std::vector<std::pair<std::wstring, std::wstring>> LoadAllImeReadings();
    void PutImeReadingsAsync(std::vector<std::pair<std::wstring, std::wstring>>&& pairs);

    // Flushes pending writes/touches synchronously (useful for tests & shutdown).
    void Flush();

    ThumbStoreStats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mm
