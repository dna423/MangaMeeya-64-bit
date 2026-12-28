#include "thumb_browser.h"
#include "logger.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace mm {

// 1. Filesystem & Badge Helpers
namespace {

std::wstring TrimSlash(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

std::wstring MakeBadgeForExt(std::wstring_view ext) {
    if (ext == L".zip" || ext == L".cbz") return L"ZIP";
    if (ext == L".7z" || ext == L".cb7") return L"7Z";
    if (ext == L".rar" || ext == L".cbr") return L"RAR";
    return L"ARC";
}

bool ReadFileBytesSmall(const std::wstring& path, std::vector<uint8_t>& out, size_t maxBytes = 128u * 1024u * 1024u) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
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

bool DecodeAndDownsample(
    const std::vector<uint8_t>& bytes,
    int maxW,
    int maxH,
    std::shared_ptr<DecodedFrame>& outThumb)
{
    if (bytes.empty()) return false;
    DecodeOptions dopts;
    dopts.firstFrameOnly = true;
    DecodedImage img;
    std::string err;
    if (!DecodeImageFromMemory(bytes.data(), bytes.size(), dopts, img, err) || img.Empty()) {
        return false;
    }
    DecodedFrame small = DownsampleBgraForThumb(img.frames[0], maxW, maxH);
    if (small.width <= 0 || small.height <= 0 || small.bgra.empty()) return false;
    outThumb = std::make_shared<DecodedFrame>(std::move(small));
    return true;
}

bool ResolveFolderCoverBytes(
    const std::wstring& folderPath,
    ArchiveEngine& archive,
    int depth,
    std::vector<uint8_t>& outBytes,
    std::atomic<uint64_t>* cancelGen,
    uint64_t expectedGen)
{
    if (depth > 2) return false;
    if (cancelGen && cancelGen->load() != expectedGen) return false;

    std::wstring base = TrimSlash(folderPath);
    std::wstring pat = base;
    if (!pat.empty() && pat.back() != L'\\') pat.push_back(L'\\');
    pat.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;

    std::vector<ArchiveSortKey> imgKeys, arcKeys, dirKeys;
    std::vector<std::wstring> imgs, arcs, dirs;

    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t fsz = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
        std::wstring fp = base + (base.back() == L'\\' ? L"" : L"\\") + name;

        if (isDir) {
            if (_wcsicmp(name.c_str(), L"__MACOSX") == 0 ||
                _wcsicmp(name.c_str(), L"backups") == 0 ||
                name[0] == L'.') continue;
            dirKeys.push_back({ {}, FoldJapaneseDakutenNFC(name), (uint32_t)dirs.size() });
            dirs.push_back(std::move(fp));
        } else if (ShouldIncludeArchiveEntryW(name, fsz, false, false)) {
            imgKeys.push_back({ {}, FoldJapaneseDakutenNFC(name), (uint32_t)imgs.size() });
            imgs.push_back(std::move(fp));
        } else if (IsSupportedArchiveExtW(name) && fsz > 0) {
            arcKeys.push_back({ {}, FoldJapaneseDakutenNFC(name), (uint32_t)arcs.size() });
            arcs.push_back(std::move(fp));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    // 1. Prefer first direct image
    if (!imgKeys.empty()) {
        std::sort(imgKeys.begin(), imgKeys.end(), LessArchiveSortKey);
        for (size_t i = 0; i < std::min<size_t>(imgKeys.size(), 3); i++) {
            if (cancelGen && cancelGen->load() != expectedGen) return false;
            if (ReadFileBytesSmall(imgs[imgKeys[i].rawIndex], outBytes)) return true;
        }
    }
    // 2. Otherwise first archive cover
    if (!arcKeys.empty()) {
        std::sort(arcKeys.begin(), arcKeys.end(), LessArchiveSortKey);
        for (size_t i = 0; i < std::min<size_t>(arcKeys.size(), 2); i++) {
            if (cancelGen && cancelGen->load() != expectedGen) return false;
            auto res = archive.OpenAndIndex(arcs[arcKeys[i].rawIndex]);
            if (res.ok && !res.entries.empty()) {
                ExtractOptions eo;
                eo.cancelGen = cancelGen;
                eo.expectedGen = expectedGen;
                std::string err;
                if (archive.ExtractSingle(arcs[arcKeys[i].rawIndex], res.entries[0].rawIndex, outBytes, eo, err) &&
                    !outBytes.empty()) {
                    return true;
                }
            }
        }
    }
    // 3. Otherwise recurse into first subfolder (up to depth 2)
    if (!dirKeys.empty() && depth < 2) {
        std::sort(dirKeys.begin(), dirKeys.end(), LessArchiveSortKey);
        for (size_t i = 0; i < std::min<size_t>(dirKeys.size(), 3); i++) {
            if (cancelGen && cancelGen->load() != expectedGen) return false;
            if (ResolveFolderCoverBytes(dirs[dirKeys[i].rawIndex], archive, depth + 1, outBytes, cancelGen, expectedGen)) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

bool QueryFileMeta(const std::wstring& path, uint64_t& outSize, uint64_t& outMtimeUtc) {
    outSize = 0;
    outMtimeUtc = 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    outSize = (uint64_t(fad.nFileSizeHigh) << 32) | uint64_t(fad.nFileSizeLow);
    outMtimeUtc = (uint64_t(fad.ftLastWriteTime.dwHighDateTime) << 32) | uint64_t(fad.ftLastWriteTime.dwLowDateTime);
    return true;
}

bool FolderHasDirectImages(const std::wstring& folderPath) {
    std::wstring base = TrimSlash(folderPath);
    std::wstring pat = base + (base.back() == L'\\' ? L"" : L"\\") + L"*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t fsz = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
        if (!isDir && ShouldIncludeArchiveEntryW(name, fsz, false, false)) {
            found = true;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

std::vector<ThumbItem> ListFolderThumbItems(const std::wstring& folderPath, int thumbMaxDim) {
    std::wstring base = TrimSlash(folderPath);
    std::wstring pat = base + (base.back() == L'\\' ? L"" : L"\\") + L"*";

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};

    std::vector<ThumbItem> rawFolders;
    std::vector<ThumbItem> rawFiles;
    std::vector<ArchiveSortKey> folderKeys;
    std::vector<ArchiveSortKey> fileKeys;

    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t fsz = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
        uint64_t mtime = (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | uint64_t(fd.ftLastWriteTime.dwLowDateTime);
        std::wstring fp = base + (base.back() == L'\\' ? L"" : L"\\") + name;

        if (isDir) {
            if (_wcsicmp(name.c_str(), L"__MACOSX") == 0 ||
                _wcsicmp(name.c_str(), L"backups") == 0 ||
                name[0] == L'.') continue;
            ThumbItem it;
            it.kind = ThumbItemKind::Folder;
            it.path = fp;
            it.name = name;
            it.badge = L"DIR";
            it.fileSize = 0;
            it.lastWriteUtc = mtime;
            it.cacheKey = ComputeThumbCacheKey(fp, 0, mtime, thumbMaxDim, L"DIR");
            folderKeys.push_back({ {}, FoldJapaneseDakutenNFC(name), (uint32_t)rawFolders.size() });
            rawFolders.push_back(std::move(it));
        } else if (IsSupportedArchiveExtW(name) && fsz > 0) {
            std::wstring ext = GetExtensionLowerW(name);
            ThumbItem it;
            it.kind = ThumbItemKind::Archive;
            it.path = fp;
            it.name = name;
            it.badge = MakeBadgeForExt(ext);
            it.fileSize = fsz;
            it.lastWriteUtc = mtime;
            it.cacheKey = ComputeThumbCacheKey(fp, fsz, mtime, thumbMaxDim, L"COVER");
            fileKeys.push_back({ {}, FoldJapaneseDakutenNFC(name), (uint32_t)rawFiles.size() });
            rawFiles.push_back(std::move(it));
        } else if (ShouldIncludeArchiveEntryW(name, fsz, false, false)) {
            ThumbItem it;
            it.kind = ThumbItemKind::LooseImage;
            it.path = fp;
            it.name = name;
            it.fileSize = fsz;
            it.lastWriteUtc = mtime;
            it.cacheKey = ComputeThumbCacheKey(fp, fsz, mtime, thumbMaxDim, L"");
            fileKeys.push_back({ {}, FoldJapaneseDakutenNFC(name), (uint32_t)rawFiles.size() });
            rawFiles.push_back(std::move(it));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(folderKeys.begin(), folderKeys.end(), LessArchiveSortKey);
    std::sort(fileKeys.begin(), fileKeys.end(), LessArchiveSortKey);

    std::vector<ThumbItem> sorted;
    sorted.reserve(rawFolders.size() + rawFiles.size());
    for (const auto& k : folderKeys) sorted.push_back(std::move(rawFolders[k.rawIndex]));
    for (const auto& k : fileKeys) sorted.push_back(std::move(rawFiles[k.rawIndex]));
    return sorted;
}

std::vector<ThumbItem> ListArchivePageThumbItems(
    const std::wstring& sourcePath,
    bool isArchive,
    const std::vector<ArchiveEntry>& arcEntries,
    const std::vector<std::wstring>& looseFiles,
    int thumbMaxDim)
{
    std::vector<ThumbItem> out;
    if (isArchive) {
        uint64_t fsz = 0, mtime = 0;
        QueryFileMeta(sourcePath, fsz, mtime);
        out.reserve(arcEntries.size());
        for (size_t i = 0; i < arcEntries.size(); i++) {
            const auto& e = arcEntries[i];
            ThumbItem it;
            it.kind = ThumbItemKind::ArchivePage;
            it.path = sourcePath;
            it.name = e.foldedFile;
            it.rawIndex = e.rawIndex;
            it.pageIndex = (int)i;
            it.fileSize = fsz;
            it.lastWriteUtc = mtime;
            it.cacheKey = ComputeThumbCacheKey(sourcePath, fsz, mtime, thumbMaxDim, std::to_wstring(e.rawIndex));
            out.push_back(std::move(it));
        }
    } else {
        out.reserve(looseFiles.size());
        for (size_t i = 0; i < looseFiles.size(); i++) {
            const auto& fp = looseFiles[i];
            uint64_t fsz = 0, mtime = 0;
            QueryFileMeta(fp, fsz, mtime);
            size_t sl = fp.find_last_of(L"\\/");
            ThumbItem it;
            it.kind = ThumbItemKind::LooseImage;
            it.path = fp;
            it.name = (sl == std::wstring::npos) ? fp : fp.substr(sl + 1);
            it.pageIndex = (int)i;
            it.fileSize = fsz;
            it.lastWriteUtc = mtime;
            it.cacheKey = ComputeThumbCacheKey(fp, fsz, mtime, thumbMaxDim, L"");
            out.push_back(std::move(it));
        }
    }
    return out;
}

bool LoadOrGenerateThumbForItem(
    const ThumbItem& item,
    ArchiveEngine& archive,
    ThumbStore& store,
    int maxW,
    int maxH,
    std::shared_ptr<DecodedFrame>& outFrame,
    bool& outCacheHit,
    std::atomic<uint64_t>* cancelGen,
    uint64_t expectedGen)
{
    outFrame.reset();
    outCacheHit = false;
    if (cancelGen && cancelGen->load() != expectedGen) return false;

    // 1. SQLite cache check FIRST (zero archive open or disk decode on warm hit!)
    if (store.IsOpen() && !item.cacheKey.empty()) {
        if (store.Lookup(item.cacheKey, outFrame) && outFrame) {
            outCacheHit = true;
            return true;
        }
    }
    if (cancelGen && cancelGen->load() != expectedGen) return false;

    std::vector<uint8_t> bytes;
    bool got = false;
    if (item.kind == ThumbItemKind::LooseImage) {
        got = ReadFileBytesSmall(item.path, bytes);
    } else if (item.kind == ThumbItemKind::Archive) {
        auto res = archive.OpenAndIndex(item.path);
        if (res.ok && !res.entries.empty()) {
            ExtractOptions eo;
            eo.cancelGen = cancelGen;
            eo.expectedGen = expectedGen;
            std::string err;
            got = archive.ExtractSingle(item.path, res.entries[0].rawIndex, bytes, eo, err);
        }
    } else if (item.kind == ThumbItemKind::ArchivePage) {
        ExtractOptions eo;
        eo.cancelGen = cancelGen;
        eo.expectedGen = expectedGen;
        std::string err;
        got = archive.ExtractSingle(item.path, item.rawIndex, bytes, eo, err);
    } else if (item.kind == ThumbItemKind::Folder) {
        got = ResolveFolderCoverBytes(item.path, archive, 0, bytes, cancelGen, expectedGen);
    }

    if (!got || bytes.empty() || (cancelGen && cancelGen->load() != expectedGen)) return false;
    if (!DecodeAndDownsample(bytes, maxW, maxH, outFrame)) return false;

    if (store.IsOpen() && !item.cacheKey.empty() && outFrame) {
        store.PutAsync(item.cacheKey, *outFrame);
    }
    return true;
}

// 2. Priority Background Thumbnail Worker Pool
struct ThumbLoaderPool::Impl {
    struct Job {
        uint64_t gen = 0;
        int index = 0;
        int priority = 10000;
        ThumbItem item;
        int maxW = 380;
        int maxH = 380;
    };

    ArchiveEngine* archive = nullptr;
    ThumbStore* store = nullptr;
    ThumbDecodedFn onDecoded;

    std::atomic<uint64_t> activeGen{ 0 };
    std::atomic<bool> stopping{ false };
    mutable std::mutex mtx;
    std::condition_variable cv;
    std::vector<Job> queue;
    std::vector<std::thread> workers;

    static int ComputePriority(int idx, int visStart, int visEnd) {
        if (idx >= visStart && idx <= visEnd) return 0; // Visible row first!
        int dist = (idx < visStart) ? (visStart - idx) : (idx - visEnd);
        return dist;
    }

    void WorkerLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        while (true) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mtx);
                cv.wait(lock, [&]() { return stopping.load() || !queue.empty(); });
                if (stopping.load()) return;

                // Pick lowest priority job (closest to current visible viewport)
                auto bestIt = queue.begin();
                for (auto it = queue.begin(); it != queue.end(); ++it) {
                    if (it->priority < bestIt->priority) bestIt = it;
                }
                job = std::move(*bestIt);
                queue.erase(bestIt);
            }

            if (job.gen != activeGen.load()) continue;
            if (!archive || !store) continue;

            std::shared_ptr<DecodedFrame> frame;
            bool hit = false;
            bool ok = LoadOrGenerateThumbForItem(job.item, *archive, *store, job.maxW, job.maxH,
                                                 frame, hit, &activeGen, job.gen);
            if (job.gen != activeGen.load()) continue;
            if (ok && frame && onDecoded) {
                onDecoded(job.gen, job.index, std::move(frame), hit);
            }
        }
    }
};

ThumbLoaderPool::ThumbLoaderPool() : impl_(std::make_unique<Impl>()) {}
ThumbLoaderPool::~ThumbLoaderPool() { Stop(); }

void ThumbLoaderPool::Start(ArchiveEngine* archive, ThumbStore* store, ThumbDecodedFn onDecoded, int threadCount) {
    Stop();
    impl_->archive = archive;
    impl_->store = store;
    impl_->onDecoded = std::move(onDecoded);
    impl_->stopping = false;

    int n = threadCount;
    if (n <= 0) {
        unsigned hc = std::thread::hardware_concurrency();
        n = std::clamp((int)(hc / 2), 2, 6);
    }
    for (int i = 0; i < n; i++) {
        impl_->workers.emplace_back([this]() { impl_->WorkerLoop(); });
    }
}

void ThumbLoaderPool::Stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        impl_->stopping = true;
        impl_->activeGen.fetch_add(1);
        impl_->queue.clear();
    }
    impl_->cv.notify_all();
    for (auto& t : impl_->workers) {
        if (t.joinable()) t.join();
    }
    impl_->workers.clear();
}

uint64_t ThumbLoaderPool::ResetAndEnqueue(
    const std::vector<ThumbItem>& items,
    int maxW,
    int maxH,
    int visStart,
    int visEnd,
    const std::vector<bool>& skipIndices)
{
    uint64_t gen = impl_->activeGen.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        impl_->queue.clear();
        impl_->queue.reserve(items.size());
        for (size_t i = 0; i < items.size(); i++) {
            if (i < skipIndices.size() && skipIndices[i]) continue;
            Impl::Job j;
            j.gen = gen;
            j.index = (int)i;
            j.priority = Impl::ComputePriority((int)i, visStart, visEnd);
            j.item = items[i];
            j.maxW = maxW;
            j.maxH = maxH;
            impl_->queue.push_back(std::move(j));
        }
    }
    impl_->cv.notify_all();
    return gen;
}

void ThumbLoaderPool::Reprioritize(uint64_t gen, int visStart, int visEnd) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (gen != impl_->activeGen.load()) return;
    for (auto& j : impl_->queue) {
        j.priority = Impl::ComputePriority(j.index, visStart, visEnd);
    }
}

void ThumbLoaderPool::CancelAll() {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->activeGen.fetch_add(1);
    impl_->queue.clear();
}

size_t ThumbLoaderPool::PendingCount() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->queue.size();
}

} // namespace mm
