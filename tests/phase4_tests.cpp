#include "archive_7z.h"
#include "cache_pool.h"
#include "config.h"
#include "decoder.h"
#include "logger.h"
#include "renderer_d3d11.h"
#include "thumb_store.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const char* name, const std::string& detail = "") {
    if (cond) {
        g_pass++;
        std::printf("[PASS] %s\n", name);
    } else {
        g_fail++;
        std::printf("[FAIL] %s%s%s\n", name, detail.empty() ? "" : " -- ", detail.c_str());
    }
}

bool ReadAll(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr);
    CloseHandle(h);
    return ok && got == out.size();
}

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(wchar_t)));
    std::wstring s(buf, n);
    size_t sl = s.find_last_of(L"\\/");
    return (sl == std::wstring::npos) ? L"." : s.substr(0, sl);
}

bool WaitUntil(const std::function<bool()>& pred, int timeoutMs = 4000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return pred();
}

std::wstring GetUserProfileDirW() {
    const wchar_t* p = _wgetenv(L"USERPROFILE");
    return (p && p[0]) ? std::wstring(p) : std::wstring{};
}

bool FileExistsW(const std::wstring& path) {
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring MakeTempPathW(const wchar_t* leaf) {
    wchar_t tmp[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    std::wstring base = (n > 0 && n < MAX_PATH) ? std::wstring(tmp, n) : std::wstring(L".\\");
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    return base + L"mmx64_p4_" + std::to_wstring(GetCurrentProcessId()) + L"_" + leaf;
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

struct TempFileGuard {
    std::wstring path;
    ~TempFileGuard() {
        if (!path.empty()) DeleteFileW(path.c_str());
    }
};

std::shared_ptr<mm::DecodedFrame> MakeTinyFrame(uint8_t tag) {
    auto f = std::make_shared<mm::DecodedFrame>();
    f->width = 2; f->height = 2; f->stride = 8;
    f->bgra.assign(16, tag);
    return f;
}

void TestCachePoolEviction() {
    // 3b. EvictOutsideFolder (pure in-memory)
    {
        mm::CachePool pool;
        mm::CachePoolConfig cc;
        cc.decodedBudgetBytes = 64ULL * 1024 * 1024;
        cc.compressedBudgetBytes = 16ULL * 1024 * 1024;
        pool.UpdateConfig(cc);

        const uint64_t pVol1 = pool.GetOrAssignPageId(L"C:\\Books\\A\\vol1.zip", 10, 100, true, 0);
        const uint64_t pVol2 = pool.GetOrAssignPageId(L"C:\\Books\\A\\Sub\\vol2.zip", 10, 100, true, 0);
        const uint64_t pVol3 = pool.GetOrAssignPageId(L"C:\\Books\\B\\vol3.zip", 10, 100, true, 0);
        const uint64_t pRoot = pool.GetOrAssignPageId(L"C:\\root.zip", 10, 100, true, 0);
        for (uint64_t pid : { pVol1, pVol2, pVol3, pRoot }) {
            pool.PutDecodedForTest(pid, MakeTinyFrame((uint8_t)pid));
            pool.PutCompressed(pid, std::vector<uint8_t>(16, (uint8_t)pid));
        }

        pool.EvictOutsideFolder(L"C:\\Books\\A\\Sub");
        Check(pool.HasDecoded(pVol2) && pool.HasCompressed(pVol2), "EvictOutsideFolder keeps target folder vol2.zip in T1/T2");
        Check(pool.HasDecoded(pVol1) && pool.HasCompressed(pVol1), "EvictOutsideFolder keeps non-root ancestor A\\vol1.zip in T1/T2");
        Check(!pool.HasDecoded(pVol3) && !pool.HasCompressed(pVol3), "EvictOutsideFolder evicts sibling B\\vol3.zip from T1/T2");
        Check(!pool.HasDecoded(pRoot) && !pool.HasCompressed(pRoot), "EvictOutsideFolder evicts drive-root C:\\root.zip from T1/T2");
    }

    // 3c. OnContainerActivated (16 containers x 5 pages, cap=15, pure in-memory)
    {
        mm::CachePool pool;
        mm::CachePoolConfig cc;
        cc.decodedBudgetBytes = 64ULL * 1024 * 1024;
        cc.compressedBudgetBytes = 16ULL * 1024 * 1024;
        pool.UpdateConfig(cc);

        std::vector<std::wstring> paths(16);
        std::vector<std::vector<uint64_t>> pageIds(16);
        for (int c = 0; c < 16; c++) {
            wchar_t name[64]{};
            std::swprintf(name, 64, L"C:\\Books\\c%02d.zip", c + 1);
            paths[c] = name;
            pageIds[c].reserve(5);
            for (uint32_t p = 0; p < 5; p++) {
                uint64_t pid = pool.GetOrAssignPageId(paths[c], 100, 200, true, p);
                pageIds[c].push_back(pid);
                pool.PutDecodedForTest(pid, MakeTinyFrame((uint8_t)(c * 5 + p)));
                pool.PutCompressed(pid, std::vector<uint8_t>(16, (uint8_t)(c * 5 + p)));
            }
        }

        std::unordered_set<uint64_t> allEvicted;
        for (int c = 0; c < 16; c++) {
            auto ev = pool.OnContainerActivated(paths[c], pageIds[c], 15);
            for (uint64_t pid : ev) allEvicted.insert(pid);
        }

        bool recentOk = true;
        for (int c : { 15, 14 }) { // c16, c15
            for (int p = 0; p < 5; p++) {
                if (!pool.HasDecoded(pageIds[c][p]) || !pool.HasCompressed(pageIds[c][p])) recentOk = false;
            }
        }
        Check(recentOk, "OnContainerActivated retains all 5 pages for c16 and c15 in T1/T2");

        bool middleTrimOk = true;
        bool evictedListOk = true;
        for (int c = 1; c <= 13; c++) { // c02..c14 (positions 14..2)
            for (int p : { 0, 1, 4 }) {
                if (!pool.HasDecoded(pageIds[c][p]) || !pool.HasCompressed(pageIds[c][p])) middleTrimOk = false;
            }
            for (int p : { 2, 3 }) {
                if (pool.HasDecoded(pageIds[c][p]) || pool.HasCompressed(pageIds[c][p])) middleTrimOk = false;
                if (allEvicted.count(pageIds[c][p]) == 0) evictedListOk = false;
            }
        }
        Check(middleTrimOk, "OnContainerActivated trims middle pages (2,3) and keeps head (0,1) + tail (4) for c14..c02");

        bool c01Evicted = true;
        for (int p = 0; p < 5; p++) {
            if (pool.HasDecoded(pageIds[0][p]) || pool.HasCompressed(pageIds[0][p])) c01Evicted = false;
            if (allEvicted.count(pageIds[0][p]) == 0) evictedListOk = false;
        }
        Check(c01Evicted, "OnContainerActivated evicts all 5 pages of c01 past 15-container cap");
        Check(evictedListOk, "OnContainerActivated returns all dropped page IDs in evictedPageIds");
    }

    // 3d. TrimThumbPreloads (pure in-memory)
    {
        mm::CachePool pool;
        mm::CachePoolConfig cc;
        cc.decodedBudgetBytes = 64ULL * 1024 * 1024;
        cc.compressedBudgetBytes = 16ULL * 1024 * 1024;
        pool.UpdateConfig(cc);

        const uint64_t pA1 = pool.GetOrAssignPageId(L"C:\\Grid\\a1.zip", 10, 100, true, 0);
        const uint64_t pA2 = pool.GetOrAssignPageId(L"C:\\Grid\\a2.zip", 10, 100, true, 0);
        const uint64_t pA3 = pool.GetOrAssignPageId(L"C:\\Grid\\a3.zip", 10, 100, true, 0);
        const uint64_t pRec = pool.GetOrAssignPageId(L"C:\\Grid\\recent.zip", 10, 100, true, 0);
        for (uint64_t pid : { pA1, pA2, pA3, pRec }) {
            pool.PutDecodedForTest(pid, MakeTinyFrame((uint8_t)pid));
            pool.PutCompressed(pid, std::vector<uint8_t>(16, (uint8_t)pid));
        }

        pool.OnContainerActivated(L"C:\\Grid\\recent.zip", { pRec }, 15);
        pool.TrimThumbPreloads({ L"C:\\Grid\\a1.zip" }, { L"C:\\Grid\\a1.zip", L"C:\\Grid\\a2.zip" });

        Check(pool.HasDecoded(pA1) && pool.HasCompressed(pA1), "TrimThumbPreloads keeps a1.zip in T1/T2");
        Check(!pool.HasDecoded(pA2) && pool.HasCompressed(pA2), "TrimThumbPreloads drops a2.zip from T1 and keeps T2");
        Check(!pool.HasDecoded(pA3) && !pool.HasCompressed(pA3), "TrimThumbPreloads drops a3.zip from T1/T2");
        Check(pool.HasDecoded(pRec) && pool.HasCompressed(pRec), "TrimThumbPreloads protects MRU recent.zip in T1/T2");
    }
}

} // namespace

int main() {
    const std::wstring profile = GetUserProfileDirW();
    const std::wstring fixDir = profile.empty()
        ? std::wstring{}
        : (profile + L"\\.gemini\\antigravity\\scratch\\Temporary Files\\mmx64_phase1_fixtures");
    const std::wstring tmpDb = MakeTempPathW(L"test.db");
    const std::wstring tmpIni = MakeTempPathW(L"config.ini");

    // 1. Native AVIF (libavif + dav1d) — 8-bit and 10-bit, ZERO WIC fallback!
    {
        std::vector<uint8_t> b8, b10;
        std::wstring p8 = fixDir.empty() ? std::wstring{} : (fixDir + L"\\sample_8bit.avif");
        if (!FileExistsW(p8)) {
            std::printf("[SKIP] sample_8bit.avif fixture not found\n");
        } else {
            bool r8 = ReadAll(p8, b8);
            Check(r8 && !b8.empty(), "AVIF 8-bit fixture loaded");
            if (r8) {
                mm::DecodeOptions dopts;
                dopts.allowWicFallback = false;
                mm::DecodedImage img;
                std::string err;
                bool ok = mm::DecodeImageFromMemory(b8.data(), b8.size(), dopts, img, err);
                Check(ok && !img.Empty(), "AVIF 8-bit decodes natively via dav1d", err);
                if (ok && !img.Empty()) {
                    Check(img.format == mm::ImageFormat::Avif && !img.usedWicFallback, "AVIF 8-bit bypassed WIC");
                    const auto& f = img.frames[0];
                    Check(f.width == 128 && f.height == 96, "AVIF 8-bit dimensions 128x96");
                    size_t mid = ((size_t)(f.height / 2) * f.width + (f.width / 2)) * 4u;
                    int B = f.bgra[mid + 0], G = f.bgra[mid + 1], R = f.bgra[mid + 2], A = f.bgra[mid + 3];
                    char buf[128];
                    std::snprintf(buf, sizeof(buf), "got BGRA=(%d,%d,%d,%d) expect ~(200,110,30,255)", B, G, R, A);
                    Check(std::abs(R - 0x1E) <= 22 && std::abs(G - 0x6E) <= 22 && std::abs(B - 0xC8) <= 22 && A == 255,
                          "AVIF 8-bit color accuracy (BGRA)", buf);
                }
            }
        }

        std::wstring p10 = fixDir.empty() ? std::wstring{} : (fixDir + L"\\sample_10bit.avif");
        if (!FileExistsW(p10)) {
            std::printf("[SKIP] sample_10bit.avif fixture not found\n");
        } else {
            bool r10 = ReadAll(p10, b10);
            Check(r10 && !b10.empty(), "AVIF 10-bit fixture loaded");
            if (r10) {
                mm::DecodeOptions dopts;
                dopts.allowWicFallback = false;
                mm::DecodedImage img;
                std::string err;
                bool ok = mm::DecodeImageFromMemory(b10.data(), b10.size(), dopts, img, err);
                Check(ok && !img.Empty(), "AVIF 10-bit decodes natively via dav1d", err);
                if (ok && !img.Empty()) {
                    Check(!img.usedWicFallback, "AVIF 10-bit bypassed WIC");
                    const auto& f = img.frames[0];
                    size_t mid = ((size_t)(f.height / 2) * f.width + (f.width / 2)) * 4u;
                    int B = f.bgra[mid + 0], G = f.bgra[mid + 1], R = f.bgra[mid + 2], A = f.bgra[mid + 3];
                    char buf[128];
                    std::snprintf(buf, sizeof(buf), "got BGRA=(%d,%d,%d,%d) expect ~(30,50,200,255)", B, G, R, A);
                    Check(std::abs(R - 0xC8) <= 25 && std::abs(G - 0x32) <= 25 && std::abs(B - 0x1E) <= 25 && A == 255,
                          "AVIF 10-bit color accuracy (BGRA)", buf);
                }
            }
        }
    }

    // 2. Real CMYK JPEG with embedded ICC profile (if fixture exists)
    {
        std::wstring cmykIccPath = fixDir.empty() ? std::wstring{} : (fixDir + L"\\cmyk_with_icc.jpg");
        std::vector<uint8_t> bytes;
        if (FileExistsW(cmykIccPath) && ReadAll(cmykIccPath, bytes)) {
            mm::DecodeOptions dopts;
            dopts.applyIccToSrgb = true;
            mm::DecodedImage img;
            std::string err;
            bool ok = mm::DecodeImageFromMemory(bytes.data(), bytes.size(), dopts, img, err);
            Check(ok && !img.Empty() && img.isCmyk && img.hasIcc, "CMYK JPEG w/ ICC decodes via lcms2", err);
            if (ok && !img.Empty()) {
                const auto& f = img.frames[0];
                size_t mid = ((size_t)(f.height / 2) * f.width + (f.width / 2)) * 4u;
                int B = f.bgra[mid + 0], G = f.bgra[mid + 1], R = f.bgra[mid + 2];
                char buf[96];
                std::snprintf(buf, sizeof(buf), "BGRA=(%d,%d,%d)", B, G, R);
                Check(R > 160 && G < 100 && B < 100, "CMYK+ICC red pixel stays red", buf);
            }
        } else {
            std::printf("[SKIP] cmyk_with_icc.jpg not present\n");
        }
    }

    // 3. CachePool LRU Byte Budgets & Collision-Free Stable Page IDs
    {
        mm::CachePool pool;
        mm::CachePoolConfig cc;
        cc.decodedBudgetBytes = 400000;
        cc.compressedBudgetBytes = 200000;
        pool.UpdateConfig(cc);

        uint64_t idA1 = pool.GetOrAssignPageId(L"C:\\Manga\\Vol1.zip", 1000, 2000, true, 0);
        uint64_t idA2 = pool.GetOrAssignPageId(L"c:/manga/vol1.zip", 1000, 2000, true, 0);
        uint64_t idB  = pool.GetOrAssignPageId(L"C:\\Manga\\Vol1.zip", 1000, 2001, true, 0);
        uint64_t idC  = pool.GetOrAssignPageId(L"C:\\Manga\\Vol1.zip", 1000, 2000, true, 1);
        Check(idA1 == idA2 && idA1 != idB && idA1 != idC, "PageId stable across case/slash & unique on mtime/index");

        for (uint64_t i = 1; i <= 20; i++) {
            auto f = std::make_shared<mm::DecodedFrame>();
            f->width = 100; f->height = 250; f->stride = 400;
            f->bgra.assign(100000, (uint8_t)i);
            pool.PutDecodedForTest(i, f);
            pool.PutCompressed(i, std::vector<uint8_t>(50000, (uint8_t)i));
        }
        auto st = pool.GetStats();
        Check(st.tier1UsedBytes <= cc.decodedBudgetBytes && st.tier1Evictions >= 16,
              "Tier-1 LRU enforces byte budget",
              "used=" + std::to_string(st.tier1UsedBytes) + " evict=" + std::to_string(st.tier1Evictions));
        Check(st.tier2UsedBytes <= cc.compressedBudgetBytes && st.tier2Evictions >= 16,
              "Tier-2 LRU enforces byte budget",
              "used=" + std::to_string(st.tier2UsedBytes) + " evict=" + std::to_string(st.tier2Evictions));
        Check(!pool.HasDecoded(1) && pool.HasDecoded(20), "Tier-1 evicts LRU(1) and keeps MRU(20)");
        Check(!pool.HasCompressed(1) && pool.HasCompressed(20), "Tier-2 evicts LRU(1) and keeps MRU(20)");
    }

    // 3b-3d. Pure in-memory CachePool eviction unit tests
    TestCachePoolEviction();

    // 4. ArchiveEngine + CachePool: Real Solid RAR5 Single-Pass Batch + Head-Page Pre-Warm + Parent Thumb Warm
    {
        mm::ArchiveEngine arc;
        std::string aerr;
        bool initOk = arc.Initialize(GetExeDir(), aerr);
        Check(initOk, "ArchiveEngine initialized", aerr);

        TempDbGuard dbGuard(tmpDb);
        mm::ThumbStore store;
        Check(store.Open(tmpDb), "Temp ThumbStore opened");

        mm::CachePool pool;
        mm::CachePoolConfig cc;
        cc.decodedBudgetBytes = 128ULL * 1024 * 1024;
        cc.compressedBudgetBytes = 64ULL * 1024 * 1024;
        cc.solidSinglePassMaxBytes = 256ULL * 1024 * 1024;
        cc.threadCount = 2;

        std::mutex cbMtx;
        int cbCount = 0;
        uint64_t cbFirstPageId = 0;
        pool.Start(&arc, &store, cc, [&](uint64_t, uint64_t pid, int idx, std::shared_ptr<const mm::DecodedFrame> f, const std::string&) {
            if (f) {
                std::lock_guard<std::mutex> lock(cbMtx);
                if (cbCount == 0 && idx == 0) cbFirstPageId = pid;
                cbCount++;
            }
        });

        // 4a. Solid RAR single-pass extraction (if local fixture exists)
        std::wstring rarPath = fixDir.empty() ? std::wstring{} : (fixDir + L"\\solid_test.rar");
        if (!FileExistsW(rarPath)) {
            std::printf("[SKIP] solid_test.rar fixture not found\n");
        } else {
            auto rarIdx = arc.OpenAndIndex(rarPath);
            Check(rarIdx.ok && !rarIdx.entries.empty(), "Real solid RAR5 opens & indexes", rarIdx.error);
            Check(rarIdx.isSolidArchive, "Real solid RAR5 detected as solid", "fmt=" + rarIdx.formatName);

            auto meta = pool.GetArchiveIndex(rarPath);
            Check(meta && meta->ok && meta->entries.size() >= 2, "CachePool caches RAR5 index");
            if (meta && meta->ok && meta->entries.size() >= 2) {
                uint64_t imgGen = pool.BumpImageGen();
                uint64_t p0 = pool.GetOrAssignPageId(rarPath, meta->key.fileSize, meta->key.lastWriteUtc, true, meta->entries[0].rawIndex);
                uint64_t p1 = pool.GetOrAssignPageId(rarPath, meta->key.fileSize, meta->key.lastWriteUtc, true, meta->entries[1].rawIndex);

                mm::CachedPageRequest req;
                req.pageId = p0;
                req.imageGen = imgGen;
                req.pageIndex = 0;
                req.isArchive = true;
                req.containerPath = rarPath;
                req.rawIndex = meta->entries[0].rawIndex;
                req.priority = mm::kPrioCurrentPage;
                pool.Enqueue(req);

                bool gotP0 = WaitUntil([&]() { return pool.HasDecoded(p0) && pool.HasCompressed(p1); }, 4000);
                auto st1 = pool.GetStats();
                Check(gotP0, "Solid RAR single-pass decoded p0 AND populated Tier-2 for p1");
                Check(st1.solidBatchesRun == 1, "Solid RAR ran exactly 1 batch",
                      "batches=" + std::to_string(st1.solidBatchesRun));
                Check(cbFirstPageId == p0, "Solid RAR woke UI callback for target page 0");

                // Requesting p1 now hits Tier-2 with ZERO additional solid batches!
                mm::CachedPageRequest req1 = req;
                req1.pageId = p1;
                req1.pageIndex = 1;
                req1.rawIndex = meta->entries[1].rawIndex;
                pool.Enqueue(req1);
                bool gotP1 = WaitUntil([&]() { return pool.HasDecoded(p1); }, 2000);
                auto st2 = pool.GetStats();
                Check(gotP1 && st2.solidBatchesRun == 1, "Solid RAR p1 served from Tier-2 (0 extra batches)");
            }
        }

        // 4b. Thumbnail-view first-3-page pre-decode on macos_and_dll.zip (if local fixture exists)
        std::wstring zipPath = fixDir.empty() ? std::wstring{} : (fixDir + L"\\macos_and_dll.zip");
        if (!FileExistsW(zipPath)) {
            std::printf("[SKIP] macos_and_dll.zip fixture not found\n");
        } else {
            auto zmeta = pool.GetArchiveIndex(zipPath);
            if (zmeta && zmeta->ok && !zmeta->entries.empty()) {
                pool.EnqueueContainerHeadPages(zipPath, true, 3, mm::kPrioThumbHovered, true, false);
                int wantN = std::min(3, (int)zmeta->entries.size());
                bool allWarm = WaitUntil([&]() {
                    for (int i = 0; i < wantN; i++) {
                        uint64_t pid = pool.GetOrAssignPageId(zipPath, zmeta->key.fileSize, zmeta->key.lastWriteUtc, true, zmeta->entries[i].rawIndex);
                        if (!pool.HasDecoded(pid)) return false;
                    }
                    return true;
                }, 4000);
                Check(allWarm, "Thumb-view pre-decode warmed head pages in Tier-1",
                      "wantN=" + std::to_string(wantN));
            } else {
                Check(false, "macos_and_dll.zip indexed for head preload");
            }
        }

        // 4c. Rapid BumpImageGen cancellation stress (20x instant flips)
        for (int i = 0; i < 20; i++) {
            uint64_t g = pool.BumpImageGen();
            mm::CachedPageRequest r;
            r.pageId = 900000ULL + i;
            r.imageGen = g;
            r.pageIndex = 0;
            r.isArchive = false;
            r.looseFilePath = L"Z:\\__mmx64_nonexistent__\\p_" + std::to_wstring(i) + L".jpg";
            pool.Enqueue(r);
        }
        Check(pool.CurrentImageGen() >= 20, "Rapid BumpImageGen stress handled cleanly");

        // 4d. Parent folder background SQLite thumbnail warming (if local fixture dir exists)
        if (!FileExistsW(fixDir)) {
            std::printf("[SKIP] mmx64_phase1_fixtures dir not found\n");
        } else {
            pool.ScheduleParentFolderThumbWarm(fixDir, 380);
            bool warmed = WaitUntil([&]() { return pool.GetStats().parentThumbsWarmed >= 1; }, 5000);
            store.Flush();
            auto pSt = pool.GetStats();
            Check(warmed, "Parent folder SQLite thumbnail warming populated store",
                  "warmed=" + std::to_string(pSt.parentThumbsWarmed));
        }

        pool.Stop();
        store.Close();
    }

    // 5. Phase 4 Config Keys Roundtrip & Clamping
    {
        TempFileGuard iniGuard{ tmpIni };
        mm::AppConfig c;
        c.thumbPreloadPages = 4;
        c.warmParentThumbs = 0;
        c.solidSinglePassMaxMB = 384;
        Check(mm::SaveConfigIni(tmpIni, c), "SaveConfigIni Phase 4 keys");

        mm::AppConfig c2;
        Check(mm::LoadConfigIni(tmpIni, c2), "LoadConfigIni Phase 4 keys");
        Check(c2.thumbPreloadPages == 4 && c2.warmParentThumbs == 0 && c2.solidSinglePassMaxMB == 384,
              "Phase 4 config values roundtrip cleanly");
    }

    // 6. VRAM Byte Clamping & Single-Pass LRU Eviction Helpers (pure in-memory)
    {
        Check(mm::SubtractBytesClamped(100, 40) == 60, "SubtractBytesClamped normal subtraction");
        Check(mm::SubtractBytesClamped(100, 100) == 0, "SubtractBytesClamped exact zero");
        Check(mm::SubtractBytesClamped(40, 100) == 0, "SubtractBytesClamped prevents underflow");

        std::vector<std::pair<uint64_t, size_t>> entries = {
            { 50, 30 }, // idx 0 (newest)
            { 10, 40 }, // idx 1 (oldest)
            { 30, 35 }, // idx 2 (middle)
            { 20, 25 }, // idx 3 (second oldest)
        };
        // Total = 130, budget = 70 -> need to drop at least 60 bytes -> drops idx 1 (40) then idx 3 (25) => rem 65 <= 70
        auto drop = mm::SelectLruEvictionIndices(entries, 130, 70);
        Check(drop.size() == 2 && drop[0] == 1 && drop[1] == 3,
              "SelectLruEvictionIndices evicts oldest first in single pass",
              "size=" + std::to_string(drop.size()));
        Check(mm::SelectLruEvictionIndices(entries, 50, 70).empty(),
              "SelectLruEvictionIndices returns empty when already under budget");
        // Underflow guard: inflated sizes still stop cleanly at 0 remaining
        auto dropAll = mm::SelectLruEvictionIndices({ { 1, 500 }, { 2, 500 } }, 100, 10);
        Check(dropAll.size() == 1 && dropAll[0] == 0,
              "SelectLruEvictionIndices clamps remaining bytes safely");
    }

    std::printf("\nPHASE4_TESTS passed=%d failed=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
