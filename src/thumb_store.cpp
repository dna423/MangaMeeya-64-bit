#include "thumb_store.h"
#include "logger.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <sqlite3.h>
#include <webp/decode.h>
#include <webp/encode.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace mm {

// 1. Path & Directory Helpers
namespace {

void EnsureDirectoryTree(const std::wstring& dirPath) {
    if (dirPath.empty()) return;
    std::wstring cur;
    cur.reserve(dirPath.size());
    for (size_t i = 0; i < dirPath.size(); i++) {
        wchar_t c = dirPath[i];
        cur.push_back(c);
        if ((c == L'\\' || c == L'/') && cur.size() > 3) {
            CreateDirectoryW(ToWin32LongPath(cur).c_str(), nullptr);
        }
    }
    CreateDirectoryW(ToWin32LongPath(dirPath).c_str(), nullptr);
}

std::wstring GetParentDir(const std::wstring& p) {
    size_t sl = p.find_last_of(L"\\/");
    return (sl == std::wstring::npos) ? L"" : p.substr(0, sl);
}

std::string LowerUtf8ForKey(std::wstring_view w) {
    while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.remove_suffix(1);
    std::wstring lower(w);
    for (wchar_t& c : lower) {
        if (c == L'/') c = L'\\';
        else if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    }
    return WideToUtf8(lower);
}

struct Sha256ProviderHolder {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    Sha256ProviderHolder() {
        BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    }
    ~Sha256ProviderHolder() {
        if (hAlg) {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            hAlg = nullptr;
        }
    }
};

BCRYPT_ALG_HANDLE GetSharedSha256Alg() {
    static Sha256ProviderHolder s_holder;
    return s_holder.hAlg;
}

std::string BytesToHex(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; i++) {
        out[i * 2 + 0] = kHex[(data[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHex[data[i] & 0xF];
    }
    return out;
}

int64_t NowUnixSec() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
    if (t < 116444736000000000ULL) return 0;
    return (int64_t)((t - 116444736000000000ULL) / 10000000ULL);
}

// Precomputed sRGB <-> Linear lookup tables for fast CPU thumbnail area downsampling
float SrgbByteToLinear(uint8_t v) {
    static const std::array<float, 256> s_lut = []() {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; i++) {
            float c = (float)i / 255.0f;
            t[(size_t)i] = (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return t;
    }();
    return s_lut[v];
}

uint8_t LinearToSrgbByte(float lin) {
    float c = std::clamp(lin, 0.0f, 1.0f);
    float s = (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
    return (uint8_t)std::clamp((int)std::lround(s * 255.0f), 0, 255);
}

bool ExecSql(sqlite3* db, const char* sql) {
    char* errmsg = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        LogFmt(LogLevel::Warn, "SQLite exec failed (%d): %s | sql=%s", rc, errmsg ? errmsg : "", sql);
        if (errmsg) sqlite3_free(errmsg);
        return false;
    }
    return true;
}

int QueryPragmaInt(sqlite3* db, const char* pragma) {
    sqlite3_stmt* st = nullptr;
    int val = -1;
    if (sqlite3_prepare_v2(db, pragma, -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) val = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    return val;
}

std::string QueryPragmaStr(sqlite3* db, const char* pragma) {
    sqlite3_stmt* st = nullptr;
    std::string val;
    if (sqlite3_prepare_v2(db, pragma, -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* t = sqlite3_column_text(st, 0);
            if (t) val = (const char*)t;
        }
        sqlite3_finalize(st);
    }
    return val;
}

} // namespace

std::wstring GetDefaultThumbDbPath(const std::wstring& exeDir, bool portable) {
    if (portable && !exeDir.empty()) {
        return exeDir + L"\\thumbs\\thumbs.db";
    }
    PWSTR localApp = nullptr;
    std::wstring base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
        base = localApp;
        CoTaskMemFree(localApp);
        return base + L"\\MangaMeeyaX64\\thumbs\\thumbs.db";
    }
    return (exeDir.empty() ? L"." : exeDir) + L"\\thumbs\\thumbs.db";
}

std::string ComputeSha256Hex(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    BCRYPT_ALG_HANDLE hAlg = GetSharedSha256Alg();
    if (!hAlg) return {};
    uint8_t digest[32]{};
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) >= 0) {
        if (BCryptHashData(hHash, (PUCHAR)data, (ULONG)std::min<size_t>(len, (size_t)ULONG_MAX), 0) >= 0 &&
            BCryptFinishHash(hHash, digest, sizeof(digest), 0) >= 0) {
            ok = true;
        }
        BCryptDestroyHash(hHash);
    }
    return ok ? BytesToHex(digest, sizeof(digest)) : std::string{};
}

std::string ComputeThumbCacheKey(
    std::wstring_view normalizedFullPath,
    uint64_t fileSize,
    uint64_t lastWriteUtc,
    int thumbMaxDim,
    std::wstring_view subEntryTag)
{
    std::string payload = LowerUtf8ForKey(normalizedFullPath);
    payload.push_back('|');
    payload += std::to_string(fileSize);
    payload.push_back('|');
    payload += std::to_string(lastWriteUtc);
    payload.push_back('|');
    payload += std::to_string(thumbMaxDim);
    if (!subEntryTag.empty()) {
        payload.push_back('|');
        payload += LowerUtf8ForKey(subEntryTag);
    }
    return ComputeSha256Hex((const uint8_t*)payload.data(), payload.size());
}

// 2. Crisp Linear-Light Box/Area Downsampler (zero halftone moire for <=380px covers)
DecodedFrame DownsampleBgraForThumb(const DecodedFrame& src, int maxW, int maxH) {
    DecodedFrame out;
    if (src.width <= 0 || src.height <= 0 || src.bgra.empty() || maxW <= 0 || maxH <= 0) return out;

    double sx = (double)maxW / (double)src.width;
    double sy = (double)maxH / (double)src.height;
    double s = std::min(1.0, std::min(sx, sy));
    int dw = std::max(1, (int)std::lround((double)src.width * s));
    int dh = std::max(1, (int)std::lround((double)src.height * s));

    if (dw == src.width && dh == src.height) {
        return src;
    }

    out.width = dw;
    out.height = dh;
    out.stride = dw * 4;
    out.bgra.resize((size_t)out.stride * (size_t)dh);

    double stepX = (double)src.width / (double)dw;
    double stepY = (double)src.height / (double)dh;

    for (int y = 0; y < dh; y++) {
        double fy0 = y * stepY;
        double fy1 = (y + 1) * stepY;
        int iy0 = std::clamp((int)std::floor(fy0), 0, src.height - 1);
        int iy1 = std::clamp((int)std::ceil(fy1), iy0 + 1, src.height);

        uint8_t* dstRow = out.bgra.data() + (size_t)y * (size_t)out.stride;
        for (int x = 0; x < dw; x++) {
            double fx0 = x * stepX;
            double fx1 = (x + 1) * stepX;
            int ix0 = std::clamp((int)std::floor(fx0), 0, src.width - 1);
            int ix1 = std::clamp((int)std::ceil(fx1), ix0 + 1, src.width);

            float sumB = 0.0f, sumG = 0.0f, sumR = 0.0f, sumA = 0.0f;
            float wSum = 0.0f;

            for (int syIdx = iy0; syIdx < iy1; syIdx++) {
                float wy = (float)(std::min(fy1, (double)(syIdx + 1)) - std::max(fy0, (double)syIdx));
                if (wy <= 0.0f) continue;
                const uint8_t* srcRow = src.bgra.data() + (size_t)syIdx * (size_t)src.stride;
                for (int sxIdx = ix0; sxIdx < ix1; sxIdx++) {
                    float wx = (float)(std::min(fx1, (double)(sxIdx + 1)) - std::max(fx0, (double)sxIdx));
                    float w = wx * wy;
                    if (w <= 0.0f) continue;
                    const uint8_t* px = srcRow + (size_t)sxIdx * 4u;
                    sumB += SrgbByteToLinear(px[0]) * w;
                    sumG += SrgbByteToLinear(px[1]) * w;
                    sumR += SrgbByteToLinear(px[2]) * w;
                    sumA += (float)px[3] * w;
                    wSum += w;
                }
            }

            if (wSum > 0.0f) {
                float inv = 1.0f / wSum;
                dstRow[x * 4 + 0] = LinearToSrgbByte(sumB * inv);
                dstRow[x * 4 + 1] = LinearToSrgbByte(sumG * inv);
                dstRow[x * 4 + 2] = LinearToSrgbByte(sumR * inv);
                dstRow[x * 4 + 3] = (uint8_t)std::clamp((int)std::lround(sumA * inv), 0, 255);
            }
        }
    }
    return out;
}

// 3. SQLite WAL Thumbnail Store Implementation
namespace {
struct PendingPut {
    std::string key;
    int width = 0;
    int height = 0;
    std::vector<uint8_t> webpBlob;
    int64_t ts = 0;
};
} // namespace

struct ThumbStore::Impl {
    std::wstring dbPath;
    uint64_t maxStoreBytes = 2ULL * 1024 * 1024 * 1024;
    sqlite3* writeDb = nullptr;
    sqlite3* readDb = nullptr;
    sqlite3_stmt* readStmt = nullptr;
    std::mutex readMtx;
    std::mutex writeDbMtx;

    // Async writer thread state
    std::mutex wMtx;
    std::condition_variable wCv;
    std::condition_variable flushDoneCv;
    std::deque<PendingPut> putQueue;
    std::deque<std::pair<std::string, std::string>> imePutQueue;
    std::unordered_set<std::string> pendingTouches;
    uint64_t flushSeqRequested = 0;
    uint64_t flushSeqCompleted = 0;
    std::atomic<bool> stopWriter{ false };
    std::atomic<bool> ready{ false };
    std::thread writerThread;

    // Telemetry
    std::atomic<uint64_t> hits{ 0 };
    std::atomic<uint64_t> misses{ 0 };
    std::atomic<uint64_t> putsQueued{ 0 };
    std::atomic<uint64_t> commits{ 0 };
    int pageSize = 0;
    int autoVacuum = 0;
    int synchronous = -1;
    std::string journalMode;

    void MaybeEvictLruLocked(sqlite3* db) {
        sqlite3_stmt* st = nullptr;
        int64_t totalBytes = 0;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(byte_size), 0) FROM thumbs;", -1, &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) totalBytes = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        if ((uint64_t)totalBytes <= maxStoreBytes) return;

        int64_t target = (int64_t)(maxStoreBytes * 9 / 10);
        int64_t needDrop = totalBytes - target;
        // Delete oldest rows in batches until enough bytes reclaimed.
        sqlite3_stmt* delSel = nullptr;
        sqlite3_stmt* delRow = nullptr;
        std::vector<std::string> dropKeys;
        int64_t acc = 0;
        if (sqlite3_prepare_v2(db, "SELECT cache_key, byte_size FROM thumbs ORDER BY last_accessed ASC LIMIT 2000;", -1, &delSel, nullptr) == SQLITE_OK) {
            while (sqlite3_step(delSel) == SQLITE_ROW && acc < needDrop) {
                const unsigned char* k = sqlite3_column_text(delSel, 0);
                int64_t bs = sqlite3_column_int64(delSel, 1);
                if (k) { dropKeys.emplace_back((const char*)k); acc += bs; }
            }
            sqlite3_finalize(delSel);
        }
        if (!dropKeys.empty()) {
            ExecSql(db, "BEGIN IMMEDIATE;");
            if (sqlite3_prepare_v2(db, "DELETE FROM thumbs WHERE cache_key = ?1;", -1, &delRow, nullptr) == SQLITE_OK) {
                for (const auto& k : dropKeys) {
                    sqlite3_reset(delRow);
                    sqlite3_bind_text(delRow, 1, k.c_str(), (int)k.size(), SQLITE_TRANSIENT);
                    sqlite3_step(delRow);
                }
                sqlite3_finalize(delRow);
            }
            ExecSql(db, "COMMIT;");
            ExecSql(db, "PRAGMA incremental_vacuum(256);");
            LogFmt(LogLevel::Info, "ThumbStore LRU evicted %zu rows (%lld bytes)", dropKeys.size(), (long long)acc);
        }
    }

    void WriterLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        sqlite3_stmt* upsertStmt = nullptr;
        sqlite3_stmt* touchStmt = nullptr;
        sqlite3_stmt* imeUpsertStmt = nullptr;
        {
            std::lock_guard<std::mutex> dbLock(writeDbMtx);
            sqlite3_prepare_v2(
                writeDb,
                "INSERT OR REPLACE INTO thumbs(cache_key, width, height, format, blob, byte_size, last_accessed) "
                "VALUES(?1, ?2, ?3, 'webp', ?4, ?5, ?6);",
                -1, &upsertStmt, nullptr);
            sqlite3_prepare_v2(
                writeDb,
                "UPDATE thumbs SET last_accessed = ?2 WHERE cache_key = ?1;",
                -1, &touchStmt, nullptr);
            sqlite3_prepare_v2(
                writeDb,
                "INSERT OR REPLACE INTO ime_readings(text, reading) VALUES(?1, ?2);",
                -1, &imeUpsertStmt, nullptr);
        }

        uint64_t writesSinceEvict = 0;
        while (true) {
            std::deque<PendingPut> batchPuts;
            std::deque<std::pair<std::string, std::string>> batchIme;
            std::unordered_set<std::string> batchTouches;
            uint64_t targetFlushSeq = 0;
            bool shouldStop = false;

            {
                std::unique_lock<std::mutex> lock(wMtx);
                if (putQueue.empty() && imePutQueue.empty() && pendingTouches.empty() && !stopWriter.load() &&
                    flushSeqRequested == flushSeqCompleted) {
                    wCv.wait(lock, [&]() {
                        return stopWriter.load() || !putQueue.empty() || !imePutQueue.empty() ||
                               !pendingTouches.empty() || flushSeqRequested > flushSeqCompleted;
                    });
                }
                if (!stopWriter.load() && putQueue.size() < 32 && imePutQueue.size() < 64 &&
                    flushSeqRequested == flushSeqCompleted) {
                    // Brief coalesce window (~80ms) so bursts commit in one WAL transaction!
                    wCv.wait_for(lock, std::chrono::milliseconds(80), [&]() {
                        return stopWriter.load() || putQueue.size() >= 32 || imePutQueue.size() >= 64 ||
                               flushSeqRequested > flushSeqCompleted;
                    });
                }
                batchPuts.swap(putQueue);
                batchIme.swap(imePutQueue);
                batchTouches.swap(pendingTouches);
                targetFlushSeq = flushSeqRequested;
                shouldStop = stopWriter.load();
            }

            if (!batchPuts.empty() || !batchIme.empty() || !batchTouches.empty()) {
                int64_t nowTs = NowUnixSec();
                std::lock_guard<std::mutex> dbLock(writeDbMtx);
                if (ExecSql(writeDb, "BEGIN IMMEDIATE;")) {
                    if (upsertStmt) {
                        for (const auto& p : batchPuts) {
                            sqlite3_reset(upsertStmt);
                            sqlite3_bind_text(upsertStmt, 1, p.key.c_str(), (int)p.key.size(), SQLITE_TRANSIENT);
                            sqlite3_bind_int(upsertStmt, 2, p.width);
                            sqlite3_bind_int(upsertStmt, 3, p.height);
                            sqlite3_bind_blob(upsertStmt, 4, p.webpBlob.data(), (int)p.webpBlob.size(), SQLITE_TRANSIENT);
                            sqlite3_bind_int64(upsertStmt, 5, (sqlite3_int64)p.webpBlob.size());
                            sqlite3_bind_int64(upsertStmt, 6, (sqlite3_int64)(p.ts > 0 ? p.ts : nowTs));
                            sqlite3_step(upsertStmt);
                        }
                    }
                    if (imeUpsertStmt) {
                        for (const auto& kv : batchIme) {
                            sqlite3_reset(imeUpsertStmt);
                            sqlite3_bind_text(imeUpsertStmt, 1, kv.first.c_str(), (int)kv.first.size(), SQLITE_TRANSIENT);
                            sqlite3_bind_text(imeUpsertStmt, 2, kv.second.c_str(), (int)kv.second.size(), SQLITE_TRANSIENT);
                            sqlite3_step(imeUpsertStmt);
                        }
                    }
                    if (touchStmt) {
                        for (const auto& k : batchTouches) {
                            sqlite3_reset(touchStmt);
                            sqlite3_bind_text(touchStmt, 1, k.c_str(), (int)k.size(), SQLITE_TRANSIENT);
                            sqlite3_bind_int64(touchStmt, 2, (sqlite3_int64)nowTs);
                            sqlite3_step(touchStmt);
                        }
                    }
                    if (ExecSql(writeDb, "COMMIT;")) {
                        commits.fetch_add(1);
                    } else {
                        ExecSql(writeDb, "ROLLBACK;");
                    }
                }
                writesSinceEvict += batchPuts.size();
                if (writesSinceEvict >= 512) {
                    writesSinceEvict = 0;
                    MaybeEvictLruLocked(writeDb);
                }
            }

            if (targetFlushSeq > flushSeqCompleted) {
                std::lock_guard<std::mutex> lock(wMtx);
                flushSeqCompleted = targetFlushSeq;
                flushDoneCv.notify_all();
            }

            if (shouldStop) {
                // Drain check
                std::lock_guard<std::mutex> lock(wMtx);
                if (putQueue.empty() && imePutQueue.empty() && pendingTouches.empty()) break;
            }
        }

        std::lock_guard<std::mutex> dbLock(writeDbMtx);
        if (upsertStmt) sqlite3_finalize(upsertStmt);
        if (touchStmt) sqlite3_finalize(touchStmt);
        if (imeUpsertStmt) sqlite3_finalize(imeUpsertStmt);
    }
};

ThumbStore::ThumbStore() : impl_(std::make_unique<Impl>()) {}
ThumbStore::~ThumbStore() { Close(); }

bool ThumbStore::Open(const std::wstring& dbPath, uint64_t maxStoreBytes) {
    Close();
    impl_->dbPath = dbPath;
    impl_->maxStoreBytes = maxStoreBytes;
    EnsureDirectoryTree(GetParentDir(dbPath));

    std::string utf8Path = WideToUtf8(dbPath);
    if (sqlite3_open_v2(utf8Path.c_str(), &impl_->writeDb,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        LogFmt(LogLevel::Error, "ThumbStore sqlite3_open_v2 (write) failed: %s",
               impl_->writeDb ? sqlite3_errmsg(impl_->writeDb) : "oom");
        if (impl_->writeDb) { sqlite3_close(impl_->writeDb); impl_->writeDb = nullptr; }
        return false;
    }

    // Mandatory PRAGMAs set BEFORE creating tables!
    ExecSql(impl_->writeDb, "PRAGMA busy_timeout = 3000;");
    ExecSql(impl_->writeDb, "PRAGMA page_size = 16384;");
    ExecSql(impl_->writeDb, "PRAGMA auto_vacuum = INCREMENTAL;");
    ExecSql(impl_->writeDb, "PRAGMA journal_mode = WAL;");
    ExecSql(impl_->writeDb, "PRAGMA synchronous = NORMAL;");

    const char* kSchema =
        "CREATE TABLE IF NOT EXISTS thumbs ("
        "  cache_key     TEXT PRIMARY KEY,"
        "  width         INTEGER NOT NULL,"
        "  height        INTEGER NOT NULL,"
        "  format        TEXT NOT NULL,"
        "  blob          BLOB NOT NULL,"
        "  byte_size     INTEGER NOT NULL,"
        "  last_accessed INTEGER NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_thumbs_lru ON thumbs(last_accessed);"
        "CREATE TABLE IF NOT EXISTS favorites_index ("
        "  root_key  TEXT NOT NULL,"
        "  path      TEXT PRIMARY KEY,"
        "  name      TEXT NOT NULL,"
        "  rel_dir   TEXT NOT NULL,"
        "  kind      INTEGER NOT NULL,"
        "  file_size INTEGER NOT NULL,"
        "  mtime_utc INTEGER NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_fav_root ON favorites_index(root_key);"
        "CREATE TABLE IF NOT EXISTS ime_readings ("
        "  text    TEXT PRIMARY KEY,"
        "  reading TEXT NOT NULL"
        ");";
    if (!ExecSql(impl_->writeDb, kSchema)) {
        sqlite3_close(impl_->writeDb);
        impl_->writeDb = nullptr;
        return false;
    }

    impl_->pageSize = QueryPragmaInt(impl_->writeDb, "PRAGMA page_size;");
    impl_->autoVacuum = QueryPragmaInt(impl_->writeDb, "PRAGMA auto_vacuum;");
    impl_->synchronous = QueryPragmaInt(impl_->writeDb, "PRAGMA synchronous;");
    impl_->journalMode = QueryPragmaStr(impl_->writeDb, "PRAGMA journal_mode;");

    // Separate read-only connection so reads never block on batched commits!
    if (sqlite3_open_v2(utf8Path.c_str(), &impl_->readDb,
                        SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr) == SQLITE_OK) {
        ExecSql(impl_->readDb, "PRAGMA busy_timeout = 3000;");
        sqlite3_prepare_v2(impl_->readDb,
                           "SELECT width, height, blob FROM thumbs WHERE cache_key = ?1;",
                           -1, &impl_->readStmt, nullptr);
    }

    impl_->stopWriter = false;
    impl_->writerThread = std::thread([this]() { impl_->WriterLoop(); });
    impl_->ready.store(true, std::memory_order_release);
    LogFmt(LogLevel::Info, "ThumbStore opened: page_size=%d auto_vacuum=%d journal=%s sync=%d",
           impl_->pageSize, impl_->autoVacuum, impl_->journalMode.c_str(), impl_->synchronous);
    return true;
}

void ThumbStore::Close() {
    impl_->ready.store(false, std::memory_order_release);
    if (!impl_->writeDb) return;
    {
        std::lock_guard<std::mutex> lock(impl_->wMtx);
        impl_->stopWriter = true;
    }
    impl_->wCv.notify_all();
    if (impl_->writerThread.joinable()) impl_->writerThread.join();

    {
        std::lock_guard<std::mutex> rlock(impl_->readMtx);
        if (impl_->readStmt) { sqlite3_finalize(impl_->readStmt); impl_->readStmt = nullptr; }
        if (impl_->readDb) { sqlite3_close(impl_->readDb); impl_->readDb = nullptr; }
    }
    sqlite3_close(impl_->writeDb);
    impl_->writeDb = nullptr;
}

bool ThumbStore::IsOpen() const {
    return impl_ && impl_->ready.load(std::memory_order_acquire);
}

bool ThumbStore::Lookup(const std::string& cacheKey, std::shared_ptr<DecodedFrame>& outFrame) {
    outFrame.reset();
    if (!IsOpen() || !impl_->readStmt) return false;

    std::vector<uint8_t> blob;
    int w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->readMtx);
        if (!impl_->readStmt) return false;
        sqlite3_reset(impl_->readStmt);
        sqlite3_bind_text(impl_->readStmt, 1, cacheKey.c_str(), (int)cacheKey.size(), SQLITE_TRANSIENT);
        int rc = sqlite3_step(impl_->readStmt);
        if (rc == SQLITE_ROW) {
            w = sqlite3_column_int(impl_->readStmt, 0);
            h = sqlite3_column_int(impl_->readStmt, 1);
            const void* ptr = sqlite3_column_blob(impl_->readStmt, 2);
            int sz = sqlite3_column_bytes(impl_->readStmt, 2);
            if (ptr && sz > 0) {
                blob.assign((const uint8_t*)ptr, (const uint8_t*)ptr + sz);
            }
        }
    }

    if (blob.empty()) {
        impl_->misses.fetch_add(1);
        return false;
    }

    int decW = 0, decH = 0;
    if (!WebPGetInfo(blob.data(), blob.size(), &decW, &decH) || decW <= 0 || decH <= 0) {
        impl_->misses.fetch_add(1);
        return false;
    }
    auto f = std::make_shared<DecodedFrame>();
    f->width = decW;
    f->height = decH;
    f->stride = decW * 4;
    f->bgra.resize((size_t)f->stride * (size_t)decH);
    if (!WebPDecodeBGRAInto(blob.data(), blob.size(), f->bgra.data(), f->bgra.size(), f->stride)) {
        impl_->misses.fetch_add(1);
        return false;
    }

    // Deferred touch only — ZERO synchronous write on cache hits!
    {
        std::lock_guard<std::mutex> lock(impl_->wMtx);
        impl_->pendingTouches.insert(cacheKey);
    }
    impl_->hits.fetch_add(1);
    outFrame = std::move(f);
    (void)w; (void)h;
    return true;
}

void ThumbStore::PutAsync(const std::string& cacheKey, const DecodedFrame& thumbFrame, float webpQuality) {
    if (!IsOpen() || !impl_->writeDb || thumbFrame.width <= 0 || thumbFrame.height <= 0 || thumbFrame.bgra.empty()) return;

    uint8_t* encoded = nullptr;
    size_t encSize = WebPEncodeBGRA(thumbFrame.bgra.data(), thumbFrame.width, thumbFrame.height,
                                    thumbFrame.stride, std::clamp(webpQuality, 30.0f, 95.0f), &encoded);
    if (encSize == 0 || !encoded) return;

    PendingPut put;
    put.key = cacheKey;
    put.width = thumbFrame.width;
    put.height = thumbFrame.height;
    put.webpBlob.assign(encoded, encoded + encSize);
    put.ts = NowUnixSec();
    WebPFree(encoded);

    {
        std::lock_guard<std::mutex> lock(impl_->wMtx);
        impl_->putQueue.push_back(std::move(put));
        impl_->putsQueued.fetch_add(1);
    }
    impl_->wCv.notify_one();
}

std::vector<FavIndexRow> ThumbStore::LoadFavoritesIndex(const std::vector<std::wstring>& rootPaths) {
    std::vector<FavIndexRow> out;
    if (!IsOpen() || !impl_->readDb || rootPaths.empty()) return out;

    std::lock_guard<std::mutex> lock(impl_->readMtx);
    if (!impl_->readDb) return out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(
            impl_->readDb,
            "SELECT root_key, path, name, rel_dir, kind, file_size, mtime_utc "
            "FROM favorites_index WHERE root_key = ?1;",
            -1, &st, nullptr) != SQLITE_OK) {
        return out;
    }

    std::unordered_set<std::string> seenRoots;
    std::unordered_set<std::string> seenPaths;
    out.reserve(4096);
    for (const auto& rp : rootPaths) {
        std::string rk = LowerUtf8ForKey(rp);
        if (rk.empty() || !seenRoots.insert(rk).second) continue;
        sqlite3_reset(st);
        sqlite3_bind_text(st, 1, rk.c_str(), (int)rk.size(), SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char* rkt = (const char*)sqlite3_column_text(st, 0);
            int rkl = sqlite3_column_bytes(st, 0);
            const char* pt = (const char*)sqlite3_column_text(st, 1);
            int pl = sqlite3_column_bytes(st, 1);
            const char* nt = (const char*)sqlite3_column_text(st, 2);
            int nl = sqlite3_column_bytes(st, 2);
            const char* dt = (const char*)sqlite3_column_text(st, 3);
            int dl = sqlite3_column_bytes(st, 3);
            if (!pt || pl <= 0 || !nt || nl <= 0) continue;

            std::wstring wp = Utf8ToWide(std::string_view(pt, (size_t)pl));
            std::string pathKey = LowerUtf8ForKey(wp);
            if (!seenPaths.insert(std::move(pathKey)).second) continue;

            FavIndexRow row;
            row.rootKey = rkt ? Utf8ToWide(std::string_view(rkt, (size_t)rkl)) : std::wstring{};
            row.path = std::move(wp);
            row.name = Utf8ToWide(std::string_view(nt, (size_t)nl));
            row.relDir = (dt && dl > 0) ? Utf8ToWide(std::string_view(dt, (size_t)dl)) : std::wstring{};
            row.kind = sqlite3_column_int(st, 4);
            row.fileSize = (uint64_t)std::max<int64_t>(0, sqlite3_column_int64(st, 5));
            row.lastWriteUtc = (uint64_t)std::max<int64_t>(0, sqlite3_column_int64(st, 6));
            out.push_back(std::move(row));
        }
    }
    sqlite3_finalize(st);
    return out;
}

bool ThumbStore::ApplyFavoritesIndexDelta(
    const std::vector<FavIndexRow>& upserts,
    const std::vector<std::wstring>& deletePaths,
    std::atomic<uint64_t>* cancelGen,
    uint64_t expectedGen)
{
    if (!IsOpen() || !impl_->writeDb) return false;
    if (upserts.empty() && deletePaths.empty()) return true;

    constexpr size_t kChunk = 4096;
    sqlite3_stmt* upStmt = nullptr;
    sqlite3_stmt* delStmt = nullptr;

    auto cancelled = [&]() {
        return cancelGen && cancelGen->load(std::memory_order_acquire) != expectedGen;
    };

    bool ok = true;
    for (size_t i = 0; i < deletePaths.size() && ok; i += kChunk) {
        if (cancelled()) { ok = false; break; }
        size_t end = std::min(deletePaths.size(), i + kChunk);
        std::lock_guard<std::mutex> dbLock(impl_->writeDbMtx);
        if (!impl_->writeDb) { ok = false; break; }
        if (!delStmt) {
            if (sqlite3_prepare_v2(impl_->writeDb, "DELETE FROM favorites_index WHERE path = ?1;",
                                   -1, &delStmt, nullptr) != SQLITE_OK) {
                ok = false;
                break;
            }
        }
        if (!ExecSql(impl_->writeDb, "BEGIN IMMEDIATE;")) { ok = false; break; }
        for (size_t j = i; j < end; j++) {
            std::string u = WideToUtf8(deletePaths[j]);
            sqlite3_reset(delStmt);
            sqlite3_bind_text(delStmt, 1, u.c_str(), (int)u.size(), SQLITE_TRANSIENT);
            sqlite3_step(delStmt);
        }
        if (!ExecSql(impl_->writeDb, "COMMIT;")) {
            ExecSql(impl_->writeDb, "ROLLBACK;");
            ok = false;
        }
    }

    for (size_t i = 0; i < upserts.size() && ok; i += kChunk) {
        if (cancelled()) { ok = false; break; }
        size_t end = std::min(upserts.size(), i + kChunk);
        std::lock_guard<std::mutex> dbLock(impl_->writeDbMtx);
        if (!impl_->writeDb) { ok = false; break; }
        if (!upStmt) {
            if (sqlite3_prepare_v2(
                    impl_->writeDb,
                    "INSERT OR REPLACE INTO favorites_index(root_key, path, name, rel_dir, kind, file_size, mtime_utc) "
                    "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
                    -1, &upStmt, nullptr) != SQLITE_OK) {
                ok = false;
                break;
            }
        }
        if (!ExecSql(impl_->writeDb, "BEGIN IMMEDIATE;")) { ok = false; break; }
        for (size_t j = i; j < end; j++) {
            const auto& r = upserts[j];
            std::string rk = LowerUtf8ForKey(r.rootKey);
            std::string p = WideToUtf8(r.path);
            std::string nm = WideToUtf8(r.name);
            std::string rd = WideToUtf8(r.relDir);
            sqlite3_reset(upStmt);
            sqlite3_bind_text(upStmt, 1, rk.c_str(), (int)rk.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(upStmt, 2, p.c_str(), (int)p.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(upStmt, 3, nm.c_str(), (int)nm.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(upStmt, 4, rd.c_str(), (int)rd.size(), SQLITE_TRANSIENT);
            sqlite3_bind_int(upStmt, 5, r.kind);
            sqlite3_bind_int64(upStmt, 6, (sqlite3_int64)r.fileSize);
            sqlite3_bind_int64(upStmt, 7, (sqlite3_int64)r.lastWriteUtc);
            sqlite3_step(upStmt);
        }
        if (!ExecSql(impl_->writeDb, "COMMIT;")) {
            ExecSql(impl_->writeDb, "ROLLBACK;");
            ok = false;
        }
    }

    if (upStmt || delStmt) {
        std::lock_guard<std::mutex> dbLock(impl_->writeDbMtx);
        if (upStmt) sqlite3_finalize(upStmt);
        if (delStmt) sqlite3_finalize(delStmt);
    }
    return ok;
}

bool ThumbStore::DeleteFavoritesRoot(const std::wstring& rootPath) {
    if (!IsOpen() || !impl_->writeDb || rootPath.empty()) return false;
    std::string rk = LowerUtf8ForKey(rootPath);
    std::lock_guard<std::mutex> dbLock(impl_->writeDbMtx);
    if (!impl_->writeDb) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(impl_->writeDb, "DELETE FROM favorites_index WHERE root_key = ?1;",
                           -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(st, 1, rk.c_str(), (int)rk.size(), SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

std::vector<std::pair<std::wstring, std::wstring>> ThumbStore::LoadAllImeReadings() {
    std::vector<std::pair<std::wstring, std::wstring>> out;
    if (!IsOpen() || !impl_->readDb) return out;
    std::lock_guard<std::mutex> lock(impl_->readMtx);
    if (!impl_->readDb) return out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(impl_->readDb, "SELECT text, reading FROM ime_readings;",
                           -1, &st, nullptr) != SQLITE_OK) {
        return out;
    }
    out.reserve(1024);
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* kt = (const char*)sqlite3_column_text(st, 0);
        int kl = sqlite3_column_bytes(st, 0);
        const char* vt = (const char*)sqlite3_column_text(st, 1);
        int vl = sqlite3_column_bytes(st, 1);
        if (!kt || kl <= 0 || !vt || vl <= 0) continue;
        out.emplace_back(
            Utf8ToWide(std::string_view(kt, (size_t)kl)),
            Utf8ToWide(std::string_view(vt, (size_t)vl)));
    }
    sqlite3_finalize(st);
    return out;
}

void ThumbStore::PutImeReadingsAsync(std::vector<std::pair<std::wstring, std::wstring>>&& pairs) {
    if (!IsOpen() || !impl_->writeDb || pairs.empty()) return;
    {
        std::lock_guard<std::mutex> lock(impl_->wMtx);
        for (auto& kv : pairs) {
            if (kv.first.empty() || kv.second.empty()) continue;
            impl_->imePutQueue.emplace_back(WideToUtf8(kv.first), WideToUtf8(kv.second));
        }
    }
    impl_->wCv.notify_one();
}

void ThumbStore::Flush() {
    if (!IsOpen() || !impl_->writeDb) return;
    std::unique_lock<std::mutex> lock(impl_->wMtx);
    uint64_t target = ++impl_->flushSeqRequested;
    impl_->wCv.notify_all();
    impl_->flushDoneCv.wait(lock, [&]() { return impl_->flushSeqCompleted >= target; });
}

ThumbStoreStats ThumbStore::GetStats() const {
    ThumbStoreStats s;
    s.hits = impl_->hits.load();
    s.misses = impl_->misses.load();
    s.putsQueued = impl_->putsQueued.load();
    s.commits = impl_->commits.load();
    s.pageSize = impl_->pageSize;
    s.autoVacuum = impl_->autoVacuum;
    s.synchronous = impl_->synchronous;
    s.journalMode = impl_->journalMode;
    return s;
}

} // namespace mm
