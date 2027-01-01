#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mm {

// 1. Archive Entry Metadata (normalized & naturally sorted)
struct ArchiveEntry {
    uint32_t rawIndex = 0;                 // 7z.dll item index
    std::wstring rawFullPath;              // Original entry path from archive
    std::wstring foldedDir;                // Normalized + dakuten-folded directory
    std::wstring foldedFile;               // Normalized + dakuten-folded filename
    uint64_t uncompressedSize = 0;
    uint64_t packedSize = 0;
    uint64_t localHeaderOffset = 0;        // kpidOffset from ZipHandler (for zero-copy RangeInStream)
    std::wstring method;                   // e.g. L"Store", L"Deflate"
    bool encrypted = false;
    bool isNestedArchive = false;
    bool isSolid = false;
};

struct ArchiveKey {
    std::wstring canonicalPath;
    uint64_t fileSize = 0;
    uint64_t lastWriteUtc = 0;

    bool operator==(const ArchiveKey& o) const {
        return fileSize == o.fileSize && lastWriteUtc == o.lastWriteUtc && canonicalPath == o.canonicalPath;
    }
};

struct ArchiveOpenResult {
    bool ok = false;
    bool isSolidArchive = false;
    std::string formatName;
    std::vector<ArchiveEntry> entries;        // Filtered & naturally sorted images; [0] = cover
    std::vector<ArchiveEntry> nestedArchives; // Inner archives (zip/cbz/7z/rar/...) sorted naturally
    std::string error;
    ArchiveKey key;
};

// 2. Callback invoked as each requested entry finishes extracting (for streaming/Tier-2 cache)
using EntryExtractedFn = std::function<void(uint32_t rawIndex, std::vector<uint8_t>&& bytes)>;

struct ExtractOptions {
    std::atomic<uint64_t>* cancelGen = nullptr; // If non-null and *cancelGen != expectedGen -> E_ABORT
    uint64_t expectedGen = 0;
    size_t maxEntryBytes = 256u * 1024u * 1024u; // Per-entry zip-bomb guard
    uint64_t solidSinglePassMaxBytes = 256u * 1024u * 1024u;
};

// 3. x64 7z.dll Wrapper & Thread-Safe Handle Pool
class ArchiveEngine {
public:
    ArchiveEngine();
    ~ArchiveEngine();
    ArchiveEngine(const ArchiveEngine&) = delete;
    ArchiveEngine& operator=(const ArchiveEngine&) = delete;

    // Loads 7z.dll from exe directory first, then C:\Program Files\7-Zip\7z.dll
    bool Initialize(const std::wstring& exeDir, std::string& errOut);
    bool IsInitialized() const;

    // Opens (or queries cached metadata) and returns filtered + naturally sorted image entries.
    ArchiveOpenResult OpenAndIndex(const std::wstring& archivePath, bool allowExtensionless = false);

    // Extracts one specific entry by rawIndex (thread-safe via pooled handles; 1 handle for solid).
    bool ExtractSingle(
        const std::wstring& archivePath,
        uint32_t rawIndex,
        std::vector<uint8_t>& outBytes,
        const ExtractOptions& opts,
        std::string& errOut);

    // Extracts multiple entries in one forward pass (optimal for solid .7z/.rar blocks).
    // Stops immediately with E_ABORT if cancelGen changes in SetCompleted or Write().
    bool ExtractBatch(
        const std::wstring& archivePath,
        const std::vector<uint32_t>& rawIndicesSorted,
        const EntryExtractedFn& onEntry,
        const ExtractOptions& opts,
        std::string& errOut);

    // Explicitly closes and evicts all pooled 7z.dll handles for an archive (call before Del/IFileOperation!).
    void EvictArchive(const std::wstring& archivePath);
    // Closes idle pooled 7z.dll handles whose canonical path is outside keepFolderPath.
    void EvictOutsideFolder(const std::wstring& keepFolderPath);
    void EvictAll();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 4. Helper for detecting archive files by extension & virtual nested archive paths (outer.zip|inner.zip)
constexpr int kMaxNestedArchiveDepth = 3;
bool IsSupportedArchiveExtW(std::wstring_view path);
bool IsVirtualArchivePathW(std::wstring_view path);
std::wstring MakeVirtualArchivePath(std::wstring_view outerPath, std::wstring_view innerEntryPath);
std::vector<std::wstring> SplitVirtualArchiveChain(std::wstring_view path);
std::wstring GetVirtualOuterPath(std::wstring_view path);
std::wstring GetVirtualInnerName(std::wstring_view path);
std::wstring GetOuterDiskFilePath(std::wstring_view path);

} // namespace mm
