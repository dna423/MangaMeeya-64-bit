#include "archive_7z.h"
#include "renderer_d3d11.h"
#include "thumb_browser.h"
#include "thumb_store.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

void Check(bool cond, const char* name) {
    if (cond) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("[FAIL] %s\n", name);
    }
}

std::wstring GetUserProfileDirW() {
    const wchar_t* p = _wgetenv(L"USERPROFILE");
    return (p && p[0]) ? std::wstring(p) : std::wstring{};
}

bool FileExistsW(const std::wstring& path) {
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring MakeTempDbPathW(const wchar_t* leaf) {
    wchar_t tmp[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    std::wstring base = (n > 0 && n < MAX_PATH) ? std::wstring(tmp, n) : std::wstring(L".\\");
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    return base + L"mmx64_p3_" + std::to_wstring(GetCurrentProcessId()) + L"_" + leaf;
}

void DeleteDbSidecars(const std::wstring& dbPath) {
    if (dbPath.empty()) return;
    DeleteFileW(dbPath.c_str());
    DeleteFileW((dbPath + L"-wal").c_str());
    DeleteFileW((dbPath + L"-shm").c_str());
}

struct TempDbGuard {
    std::wstring path;
    explicit TempDbGuard(std::wstring p) : path(std::move(p)) { DeleteDbSidecars(path); }
    ~TempDbGuard() { DeleteDbSidecars(path); }
};

void TestThumbStorePragmasAndRoundTrip() {
    std::wstring dbPath = MakeTempDbPathW(L"test.db");
    TempDbGuard dbGuard(dbPath);

    mm::ThumbStore store;
    Check(store.Open(dbPath, 64ULL * 1024 * 1024), "ThumbStore::Open succeeds");
    auto st = store.GetStats();
    std::printf("  [INFO] SQLite pragmas: page_size=%d auto_vacuum=%d journal=%s sync=%d\n",
                st.pageSize, st.autoVacuum, st.journalMode.c_str(), st.synchronous);
    Check(st.pageSize == 16384, "PRAGMA page_size == 16384");
    Check(st.autoVacuum == 2, "PRAGMA auto_vacuum == INCREMENTAL (2)");
    Check(st.journalMode == "wal", "PRAGMA journal_mode == wal");
    Check(st.synchronous == 1, "PRAGMA synchronous == NORMAL (1)");

    // Build synthetic 1000x1000 checkerboard -> downsample <= 380x380 in linear light!
    mm::DecodedFrame big;
    big.width = 1000; big.height = 1000; big.stride = 4000;
    big.bgra.resize((size_t)1000 * 1000 * 4);
    for (int y = 0; y < 1000; y++) {
        for (int x = 0; x < 1000; x++) {
            uint8_t v = ((x + y) & 1) ? 255 : 0;
            uint8_t* p = &big.bgra[((size_t)y * 1000 + x) * 4];
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    }
    mm::DecodedFrame small = mm::DownsampleBgraForThumb(big, 380, 380);
    Check(small.width == 380 && small.height == 380, "DownsampleBgraForThumb caps to 380x380");
    int mid = small.bgra[(190 * 380 + 190) * 4];
    std::printf("  [INFO] Linear-light thumb checkerboard midpoint = %d\n", mid);
    Check(mid > 170 && mid < 205, "DownsampleBgraForThumb preserves halftone luminance (~188)");

    std::string k1 = mm::ComputeThumbCacheKey(L"C:\\Test\\Vol1.zip", 12345, 98765, 380, L"COVER");
    std::string k2 = mm::ComputeThumbCacheKey(L"c:/test/vol1.zip", 12345, 98765, 380, L"cover");
    Check(k1.size() == 64 && k1 == k2, "SHA-256 cache key normalized & deterministic");

    std::shared_ptr<mm::DecodedFrame> out;
    Check(!store.Lookup(k1, out), "cold Lookup misses cleanly");

    store.PutAsync(k1, small);
    // Burst 40 puts to verify batched writer commits << 40 transactions!
    for (int i = 0; i < 40; i++) {
        auto ki = mm::ComputeThumbCacheKey(L"C:\\Test\\Burst_" + std::to_wstring(i) + L".zip", i, 1, 380, L"COVER");
        store.PutAsync(ki, small);
    }
    store.Flush();

    Check(store.Lookup(k1, out) && out && out->width == 380 && out->height == 380,
          "warm Lookup hits and decodes WebP thumbnail");

    auto st2 = store.GetStats();
    std::printf("  [INFO] Batched commits for 41 puts = %llu (hits=%llu misses=%llu)\n",
                (unsigned long long)st2.commits, (unsigned long long)st2.hits, (unsigned long long)st2.misses);
    Check(st2.commits >= 1 && st2.commits <= 5, "batched writer commits far fewer than 41 transactions");
    store.Close();

    // Reopen and verify persistence across restarts!
    mm::ThumbStore store2;
    Check(store2.Open(dbPath, 64ULL * 1024 * 1024), "ThumbStore reopen succeeds");
    Check(store2.Lookup(k1, out) && out && out->width == 380, "persisted thumbnail survives reopen");
    store2.Close();
}

void TestThumbGridLayoutAndHitTest() {
    auto lay = mm::ComputeThumbGridLayout(1264, 5, 380, 380, 34, 10, 13);
    Check(lay.cols == 5 && lay.rows == 3 && lay.cells.size() == 13, "ThumbGridLayout 5 cols x 3 rows for 13 items");
    const auto& c6 = lay.cells[6]; // row 1, col 1
    int hit = mm::HitTestThumbGrid(lay, c6.cellX + 10.0f, c6.cellY + 10.0f, 0.0);
    Check(hit == 6, "HitTestThumbGrid resolves cell 6 at scrollY=0");
    int hitScrolled = mm::HitTestThumbGrid(lay, c6.cellX + 10.0f, c6.cellY + 10.0f - 100.0f, 100.0);
    Check(hitScrolled == 6, "HitTestThumbGrid respects scrollY offset");
    Check(mm::HitTestThumbGrid(lay, 1.0f, 1.0f, 0.0) == -1, "HitTestThumbGrid misses outside cells");
}

void TestRealScrapedCoversColdAndWarm() {
    std::wstring profile = GetUserProfileDirW();
    std::wstring scraped = profile.empty() ? std::wstring{} : (profile + L"\\Downloads\\scraped");
    if (!FileExistsW(scraped)) {
        std::printf("[SKIP] Downloads\\scraped fixture folder not found\n");
        return;
    }
    auto items = mm::ListFolderThumbItems(scraped, 380);
    if (items.empty()) {
        std::printf("[SKIP] scraped folder empty\n");
        return;
    }

    mm::ArchiveEngine engine;
    std::string err;
    if (!engine.Initialize(L".", err)) {
        std::printf("[SKIP] 7z.dll unavailable: %s\n", err.c_str());
        return;
    }

    std::wstring dbPath = MakeTempDbPathW(L"covers.db");
    TempDbGuard dbGuard(dbPath);

    mm::ThumbStore store;
    Check(store.Open(dbPath), "cover test ThumbStore open");
    int sampleCount = (int)std::min<size_t>(items.size(), 15);
    auto t0 = std::chrono::steady_clock::now();
    int okCold = 0;
    for (int i = 0; i < sampleCount; i++) {
        std::shared_ptr<mm::DecodedFrame> f;
        bool hit = false;
        if (mm::LoadOrGenerateThumbForItem(items[i], engine, store, 380, 380, f, hit) && f) {
            okCold++;
            Check(!hit, "cold cover load is cache miss");
        }
    }
    store.Flush();
    auto t1 = std::chrono::steady_clock::now();
    int okWarm = 0;
    for (int i = 0; i < sampleCount; i++) {
        std::shared_ptr<mm::DecodedFrame> f;
        bool hit = false;
        if (mm::LoadOrGenerateThumbForItem(items[i], engine, store, 380, 380, f, hit) && f) {
            okWarm++;
            Check(hit, "warm cover load is cache hit");
        }
    }
    auto t2 = std::chrono::steady_clock::now();
    auto coldMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    auto warmMs = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
    std::printf("  [INFO] Scraped sample=%d okCold=%d (%lldms) okWarm=%d (%lldms)\n",
                sampleCount, okCold, (long long)coldMs, okWarm, (long long)warmMs);
    Check(okCold > 0 && okWarm == okCold, "all sampled scraped covers hit warm SQLite cache");
    Check(warmMs < 200, "warm cover batch completes in <200ms");
    store.Close();
}

void TestFavoritesIndexAndImeCache() {
    std::wstring dbPath = MakeTempDbPathW(L"favidx.db");
    TempDbGuard dbGuard(dbPath);

    mm::ThumbStore store;
    Check(store.Open(dbPath, 64ULL * 1024 * 1024), "fav index ThumbStore::Open succeeds");

    std::vector<mm::FavIndexRow> upserts = {
        { L"C:\\FavA", L"C:\\FavA\\sub\\001.jpg", L"001.jpg", L"FavA\\sub", 2, 12345, 999 },
        { L"C:\\FavA", L"C:\\FavA\\\u79D8\u5BC6.zip", L"\u79D8\u5BC6.zip", L"FavA", 1, 55555, 888 },
        { L"B:\\FavB", L"B:\\FavB\\wp.png", L"wp.png", L"FavB", 2, 4242, 777 },
    };
    Check(store.ApplyFavoritesIndexDelta(upserts, {}), "ApplyFavoritesIndexDelta inserts 3 rows");
    store.PutImeReadingsAsync({ { L"\u79D8\u5BC6.zip", L"\u3072\u307F\u3064.zip" } });
    store.Flush();

    auto loaded = store.LoadFavoritesIndex({ L"c:/fava/", L"B:\\FavB" });
    Check(loaded.size() == 3, "LoadFavoritesIndex normalizes root keys and returns all 3 rows");
    auto ime = store.LoadAllImeReadings();
    Check(ime.size() == 1 && ime[0].first == L"\u79D8\u5BC6.zip" && ime[0].second == L"\u3072\u307F\u3064.zip",
          "ime_readings round-trips through SQLite WAL");

    // Incremental update + delete
    mm::FavIndexRow upd = upserts[0];
    upd.fileSize = 99999;
    Check(store.ApplyFavoritesIndexDelta({ upd }, { L"C:\\FavA\\\u79D8\u5BC6.zip" }),
          "ApplyFavoritesIndexDelta updates and deletes cleanly");
    auto loaded2 = store.LoadFavoritesIndex({ L"C:\\FavA", L"B:\\FavB" });
    Check(loaded2.size() == 2, "LoadFavoritesIndex reflects delete + upsert");
    bool sawUpdatedSz = false;
    for (const auto& r : loaded2) {
        if (r.name == L"001.jpg" && r.fileSize == 99999) sawUpdatedSz = true;
    }
    Check(sawUpdatedSz, "LoadFavoritesIndex keeps updated fileSize");

    // Delete root
    Check(store.DeleteFavoritesRoot(L"C:\\FavA\\"), "DeleteFavoritesRoot succeeds");
    store.Close();

    // Reopen and verify persistence
    mm::ThumbStore store2;
    Check(store2.Open(dbPath, 64ULL * 1024 * 1024), "fav index reopen succeeds");
    auto loaded3 = store2.LoadFavoritesIndex({ L"C:\\FavA", L"B:\\FavB" });
    Check(loaded3.size() == 1 && loaded3[0].name == L"wp.png", "Favorites index prune persists across reopen");
    auto ime2 = store2.LoadAllImeReadings();
    Check(ime2.size() == 1 && ime2[0].second == L"\u3072\u307F\u3064.zip", "ime_readings persists across reopen");
    store2.Close();
}

} // namespace

int main() {
    TestThumbStorePragmasAndRoundTrip();
    TestThumbGridLayoutAndHitTest();
    TestFavoritesIndexAndImeCache();
    TestRealScrapedCoversColdAndWarm();
    std::printf("PHASE3 TESTS: passed=%d failed=%d\n", g_passed, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
