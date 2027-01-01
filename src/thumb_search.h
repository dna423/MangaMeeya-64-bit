#pragma once

#include "path_sort.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mm {

// 1. Everything-Style Thumbnail Search Types
struct SearchToken {
    std::wstring full;
    std::wstring alnum;
    std::wstring kana;        // Katakana folded to Hiragana
    std::wstring fromRomaji;  // Romaji -> Hiragana (empty if token has no ASCII letters)
};

struct SearchQuery {
    std::vector<SearchToken> tokens;
    bool Empty() const { return tokens.empty(); }
};

struct SearchEntry {
    int index = 0;
    std::wstring nameNorm;
    std::wstring nameAlnum;
    std::wstring nameKana;          // Katakana -> Hiragana (and Romaji -> Hiragana if ASCII)
    std::wstring nameRomaji;        // Hiragana/Katakana -> Romaji (for live prefix typing)
    std::wstring nameReadingKana;   // MS-IME IFELanguage Kanji -> Hiragana (optional, cached)
    std::wstring nameReadingRomaji; // MS-IME reading -> Romaji
    std::wstring relDirNorm;
    std::wstring relDirAlnum;
    std::wstring relDirKana;
    std::wstring relDirRomaji;
    std::wstring relDirReadingKana;
    std::wstring relDirReadingRomaji;
};

constexpr uint8_t kSearchFlagAlnumSameAsNorm = 1u;
constexpr uint8_t kSearchFlagKanaSameAsAlnum = 2u;

// Deduplicated directory entry (stored once per unique relDir instead of repeated per file!).
struct DirSearchEntry {
    std::wstring raw;
    std::wstring norm;
    std::wstring alnum;
    std::wstring kana;
    std::wstring romaji;
    std::wstring readingKana;
    std::wstring readingRomaji;
    std::vector<std::wstring> dirSegs;
    uint8_t flags = 0;
};

struct DirSearchTable {
    std::vector<DirSearchEntry> dirs;
    std::unordered_map<std::wstring, int> indexByRaw;

    int Intern(std::wstring_view rawRelDir);
    void SetReading(int dirIdx, std::wstring_view kanaReading);
    void Clear();
};

// Compact per-item entry for 100k+ Favorites / recursive search (~3x lower RAM than SearchEntry).
struct CompactSearchEntry {
    int index = 0;
    int dirIdx = -1;
    uint8_t flags = 0;
    std::wstring nameNorm;
    std::wstring nameAlnum;
    std::wstring nameKana;
    std::wstring nameRomaji;
    std::wstring nameReadKana;
    std::wstring nameReadRomaji;
};

// 2. Normalization, Romaji/Kana Transliteration & Matching
std::wstring NormalizeForSearchW(std::wstring_view in);
std::wstring StripNonAlnumForSearchW(std::wstring_view norm);
std::wstring KatakanaToHiraganaW(std::wstring_view in);
std::wstring HiraganaToRomajiW(std::wstring_view in);
std::wstring RomajiToHiraganaW(std::wstring_view in);
bool ContainsKanjiW(std::wstring_view s);

SearchEntry MakeSearchEntry(int index, std::wstring_view name, std::wstring_view relDir = {});
void SetSearchEntryReadings(SearchEntry& entry, std::wstring_view nameKanaReading, std::wstring_view relDirKanaReading);
CompactSearchEntry MakeCompactSearchEntry(int index, int dirIdx, std::wstring_view name);
void SetCompactSearchEntryReading(CompactSearchEntry& entry, std::wstring_view nameKanaReading);
SearchQuery ParseThumbSearchQuery(std::wstring_view query);

// Score: 0 = filename prefix match, 1 = all tokens in filename, 2 = filename + relDir / relDir match.
bool MatchThumbSearchEntry(const SearchQuery& q, const SearchEntry& entry, int& outScore);
bool MatchCompactSearchEntry(const SearchQuery& q, const CompactSearchEntry& entry, const DirSearchTable* dirTable, int& outScore);

// Returns matching indices sorted by (score asc, natural sort if sortKeys provided else index asc).
std::vector<int> FilterThumbSearchEntries(
    const SearchQuery& q,
    const std::vector<SearchEntry>& entries,
    const std::vector<ArchiveSortKey>* sortKeys = nullptr);

// Zero-copy dual-list filter (avoids cloning SearchEntry / ArchiveSortKey vectors on UI thread).
std::vector<int> FilterThumbSearchEntriesDual(
    const SearchQuery& q,
    const std::vector<SearchEntry>& baseEntries,
    const std::vector<ArchiveSortKey>& baseSortKeys,
    const std::vector<SearchEntry>* subEntries,
    const std::vector<ArchiveSortKey>* subSortKeys,
    size_t maxNaturalSort = 1500);

// Zero-copy compact dual-list filter backed by deduplicated DirSearchTables.
std::vector<int> FilterCompactSearchEntriesDual(
    const SearchQuery& q,
    const std::vector<CompactSearchEntry>& baseEntries,
    const DirSearchTable* baseDirTable,
    const std::vector<CompactSearchEntry>* subEntries,
    const DirSearchTable* subDirTable,
    size_t maxNaturalSort = 1500);

// 3. Opportunistic Windows MS-IME (IFELanguage) Kanji -> Hiragana Worker (0 bytes bundled!)
struct ImeReadingReq {
    int code = 0;            // Matches entry index (or dirIdx when isDir == true)
    std::wstring name;
    std::wstring relDir;
    bool isDir = false;
};

struct ImeReadingResult {
    int code = 0;
    std::wstring nameReading;
    std::wstring relDirReading;
    std::wstring nameOrig;
    std::wstring relDirOrig;
    bool isDir = false;
    bool nameIsNew = false;
    bool relDirIsNew = false;
};

using ImeReadingsReadyFn = std::function<void(uint64_t gen, std::vector<ImeReadingResult>&& results)>;

class JpImeReadingWorker {
public:
    JpImeReadingWorker();
    ~JpImeReadingWorker();
    JpImeReadingWorker(const JpImeReadingWorker&) = delete;
    JpImeReadingWorker& operator=(const JpImeReadingWorker&) = delete;

    // Starts background STA thread that probes MSIME.Japan once and logs availability.
    void Start(ImeReadingsReadyFn onReady);
    void Stop();
    bool IsAvailable() const;
    bool IsProbed() const;

    // Pre-populates in-memory reading cache from persistent SQLite ime_readings table.
    void SeedCache(const std::vector<std::pair<std::wstring, std::wstring>>& pairs);

    // Queues items containing Kanji for async cached conversion; cancels stale batches on gen change.
    void SetGeneration(uint64_t gen);
    void Enqueue(uint64_t gen, std::vector<ImeReadingReq>&& reqs);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Synchronous single-string helper (used by unit tests; returns false if JP IME unavailable).
bool ProbeJpImeAndConvertKanji(const std::wstring& input, std::wstring& outHiragana);

} // namespace mm
