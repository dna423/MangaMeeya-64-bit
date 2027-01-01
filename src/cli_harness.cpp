#include "archive_7z.h"
#include "decoder.h"
#include "logger.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <fstream>
#include <vector>

namespace {

std::wstring GetExeDirW() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(wchar_t)));
    if (n == 0) return L".";
    std::wstring s(buf, n);
    size_t sl = s.find_last_of(L"\\/");
    return (sl == std::wstring::npos) ? L"." : s.substr(0, sl);
}

bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(mm::ToWin32LongPath(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (512LL * 1024 * 1024)) {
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

} // namespace

int wmain(int argc, wchar_t** argv) {
    mm::InitLogger(L"", true);
    if (argc < 2) {
        std::printf("Usage:\n");
        std::printf("  mmx64_cli inspect <archive_path>\n");
        std::printf("  mmx64_cli decode  <image_path>\n");
        std::printf("  mmx64_cli decode-archive <archive_path> [max_pages]\n");
        return 1;
    }

    std::wstring cmd = argv[1];
    if (cmd == L"decode" && argc >= 3) {
        std::vector<uint8_t> bytes;
        if (!ReadFileBytes(argv[2], bytes)) {
            std::printf("ERR: failed to read file\n");
            return 2;
        }
        mm::DecodeOptions opts;
        mm::DecodedImage img;
        std::string err;
        if (!mm::DecodeImageFromMemory(bytes.data(), bytes.size(), opts, img, err)) {
            std::printf("ERR: decode failed: %s\n", err.c_str());
            return 3;
        }
        std::printf("OK format=%s frames=%zu %dx%d cmyk=%d icc=%d wic=%d%s%s\n",
                    mm::ImageFormatName(img.format),
                    img.frames.size(),
                    img.frames[0].width,
                    img.frames[0].height,
                    img.isCmyk ? 1 : 0,
                    img.hasIcc ? 1 : 0,
                    img.usedWicFallback ? 1 : 0,
                    img.warning.empty() ? "" : " warn=",
                    img.warning.c_str());
        return 0;
    }

    if ((cmd == L"inspect" || cmd == L"decode-archive") && argc >= 3) {
        mm::ArchiveEngine engine;
        std::string err;
        if (!engine.Initialize(GetExeDirW(), err)) {
            std::printf("ERR: ArchiveEngine::Initialize failed: %s\n", err.c_str());
            return 2;
        }
        auto res = engine.OpenAndIndex(argv[2]);
        if (!res.ok) {
            std::printf("ERR: OpenAndIndex failed: %s\n", res.error.c_str());
            return 3;
        }
        std::printf("ARCHIVE format=%s solid=%d entries=%zu\n",
                    res.formatName.c_str(), res.isSolidArchive ? 1 : 0, res.entries.size());
        size_t show = res.entries.size() < 5 ? res.entries.size() : 5;
        for (size_t i = 0; i < show; i++) {
            const auto& e = res.entries[i];
            std::string dirU = mm::WideToUtf8(e.foldedDir);
            std::string fileU = mm::WideToUtf8(e.foldedFile);
            std::printf("  [%zu] raw=%u size=%llu dir='%s' file='%s'\n",
                        i, e.rawIndex, (unsigned long long)e.uncompressedSize,
                        dirU.c_str(), fileU.c_str());
        }

        if (cmd == L"decode-archive") {
            size_t maxPages = (argc >= 4) ? (size_t)_wtoi(argv[3]) : res.entries.size();
            if (maxPages > res.entries.size()) maxPages = res.entries.size();
            std::vector<uint32_t> batch;
            for (size_t i = 0; i < maxPages; i++) batch.push_back(res.entries[i].rawIndex);

            size_t okCount = 0, failCount = 0;
            mm::ExtractOptions eopts;
            bool ok = engine.ExtractBatch(argv[2], batch, [&](uint32_t rawIdx, std::vector<uint8_t>&& bytes) {
                mm::DecodeOptions dopts;
                mm::DecodedImage img;
                std::string derr;
                if (mm::DecodeImageFromMemory(bytes.data(), bytes.size(), dopts, img, derr)) {
                    okCount++;
                } else {
                    failCount++;
                    std::printf("  DECODE_FAIL raw=%u bytes=%zu err=%s\n", rawIdx, bytes.size(), derr.c_str());
                }
            }, eopts, err);
            std::printf("EXTRACT_OK=%d decoded=%zu failed=%zu err='%s'\n",
                        ok ? 1 : 0, okCount, failCount, err.c_str());
            return (ok && failCount == 0) ? 0 : 4;
        }
        return 0;
    }

    std::printf("Unknown command.\n");
    return 1;
}
