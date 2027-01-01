#include "archive_7z.h"
#include "decoder.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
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

bool ReadFileAllW(const std::wstring& path, std::vector<uint8_t>& out) {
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

void TestDakutenFolding() {
    // 1. CP932 spacing dakuten U+309B (Hiiragi case: シ + ゛ -> ジ)
    std::wstring sp = L"\u521D\u3081\u3066\u751F\u30A4\u30AD\u30DE\u30C3\u30B5\u30FC\u30B7\u309B";
    std::wstring expected = L"\u521D\u3081\u3066\u751F\u30A4\u30AD\u30DE\u30C3\u30B5\u30FC\u30B8";
    Check(mm::FoldJapaneseDakutenNFC(sp) == expected, "fold CP932 spacing dakuten U+309B");

    // 2. Unicode combining dakuten U+3099 & handakuten U+309A
    std::wstring comb = L"\u304B\u3099\u306F\u309A\u30CF\u309A\u30A6\u3099"; // が ぱ パ ヴ
    std::wstring combExp = L"\u304C\u3071\u30D1\u30F4";
    Check(mm::FoldJapaneseDakutenNFC(comb) == combExp, "fold combining U+3099/U+309A");

    // 3. Halfwidth katakana + U+FF9E / U+FF9F
    std::wstring hw = L"\uFF8A\uFF9E\uFF8A\uFF9F\uFF7C\uFF9E\uFF73\uFF9E"; // ﾊﾞ ﾊﾟ ｼﾞ ｳﾞ -> バ パ ジ ヴ
    std::wstring hwExp = L"\u30D0\u30D1\u30B8\u30F4";
    Check(mm::FoldJapaneseDakutenNFC(hw) == hwExp, "fold halfwidth kana U+FF9E/U+FF9F");

    // 4. Katakana wa/wi/we/wo + dakuten -> ヷ/ヸ/ヹ/ヺ (combining U+3099 and spacing U+309B)
    std::wstring waComb = L"\u30EF\u3099\u30F0\u3099\u30F1\u3099\u30F2\u3099";
    std::wstring waSpace = L"\u30EF\u309B\u30F0\u309B\u30F1\u309B\u30F2\u309B";
    std::wstring waExp = L"\u30F7\u30F8\u30F9\u30FA";
    Check(mm::FoldJapaneseDakutenNFC(waComb) == waExp, "fold katakana wa/wi/we/wo + U+3099 -> U+30F7..U+30FA");
    Check(mm::FoldJapaneseDakutenNFC(waSpace) == waExp, "fold katakana wa/wi/we/wo + U+309B -> U+30F7..U+30FA");
    // Hiragana wa/wi/we/wo have no precomposed Unicode codepoints and must stay untouched.
    std::wstring hiraWa = L"\u308F\u3099\u3090\u3099\u3091\u3099\u3092\u3099";
    Check(mm::FoldJapaneseDakutenNFC(hiraWa) == hiraWa, "leave hiragana wa/wi/we/wo + U+3099 untouched");
}

void TestArchiveFiltering() {
    Check(mm::ShouldIncludeArchiveEntryW(L"vol1/001.jpg", 1234, false), "allow normal jpg");
    Check(mm::ShouldIncludeArchiveEntryW(L"002.WEBP", 1234, false), "allow uppercase WEBP");
    Check(!mm::ShouldIncludeArchiveEntryW(L"vol1/", 0, true), "reject dir");
    Check(!mm::ShouldIncludeArchiveEntryW(L"vol1/empty.jpg", 0, false), "reject 0-byte jpg");
    Check(!mm::ShouldIncludeArchiveEntryW(L"__MACOSX/._001.jpg", 4096, false), "reject __MACOSX/._001.jpg");
    Check(!mm::ShouldIncludeArchiveEntryW(L"__macosx/vol1/001.png", 4096, false), "reject lowercase __macosx");
    Check(!mm::ShouldIncludeArchiveEntryW(L"vol1/._cover.jpg", 4096, false), "reject AppleDouble ._ prefix");
    Check(!mm::ShouldIncludeArchiveEntryW(L"bin/helper.dll", 99999, false), "reject .dll");
    Check(!mm::ShouldIncludeArchiveEntryW(L"readme.txt", 120, false), "reject .txt");
    Check(!mm::ShouldIncludeArchiveEntryW(L"data.xml", 500, false), "reject .xml");
    Check(!mm::ShouldIncludeArchiveEntryW(L"book.pdf", 50000, false), "reject .pdf");
    Check(!mm::ShouldIncludeArchiveEntryW(L"clip.mp4", 500000, false), "reject .mp4");
}

void TestNaturalSort() {
    mm::ArchiveSortKey k0{ mm::SplitPathSegmentsW(mm::FoldJapaneseDakutenNFC(L"test\u30B7\u309B")), L"001.jpg", 1 };
    mm::ArchiveSortKey k1{ mm::SplitPathSegmentsW(mm::FoldJapaneseDakutenNFC(L"test\u30B8")), L"000.jpg", 22 };
    Check(mm::LessArchiveSortKey(k1, k0), "natural sort Hiiragi 000 before 001 after dakuten fold");

    mm::ArchiveSortKey n2{ {}, L"2.jpg", 0 };
    mm::ArchiveSortKey n10{ {}, L"10.jpg", 1 };
    Check(mm::LessArchiveSortKey(n2, n10), "natural sort 2.jpg before 10.jpg");
}

void TestMagicSniffAndCorrupt() {
    const uint8_t jpg[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0,0,0,0,0,0,0,0,0,0,0,0 };
    const uint8_t png[] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0,0,0,0 };
    const uint8_t webp[] = { 'R','I','F','F', 1,2,3,4, 'W','E','B','P', 'V','P','8',' ' };
    const uint8_t gif[] = { 'G','I','F','8','9','a', 1,0,1,0,0,0,0 };
    const uint8_t avif[] = { 0,0,0,0x18, 'f','t','y','p', 'a','v','i','f', 0,0,0,0 };
    const uint8_t dll[] = { 'M','Z', 0x90, 0, 3, 0, 0, 0, 4, 0, 0, 0 };

    Check(mm::SniffImageFormat(jpg, sizeof(jpg)) == mm::ImageFormat::Jpeg, "sniff JPEG");
    Check(mm::SniffImageFormat(png, sizeof(png)) == mm::ImageFormat::Png, "sniff PNG");
    Check(mm::SniffImageFormat(webp, sizeof(webp)) == mm::ImageFormat::Webp, "sniff WebP");
    Check(mm::SniffImageFormat(gif, sizeof(gif)) == mm::ImageFormat::Gif, "sniff GIF");
    Check(mm::SniffImageFormat(avif, sizeof(avif)) == mm::ImageFormat::Avif, "sniff AVIF");
    Check(mm::SniffImageFormat(dll, sizeof(dll)) == mm::ImageFormat::Unknown, "reject MZ DLL bytes");

    // Truncated / garbage JPEG must fail cleanly without exiting or crashing.
    mm::DecodeOptions opts;
    mm::DecodedImage img;
    std::string err;
    Check(!mm::DecodeImageFromMemory(jpg, sizeof(jpg), opts, img, err), "truncated JPEG fails cleanly");
    Check(!mm::DecodeImageFromMemory(png, sizeof(png), opts, img, err), "truncated PNG fails cleanly");
    Check(!mm::DecodeImageFromMemory(webp, sizeof(webp), opts, img, err), "truncated WebP fails cleanly");
    Check(!mm::DecodeImageFromMemory(dll, sizeof(dll), opts, img, err), "DLL bytes rejected cleanly");
}

void TestGifBombPrescan() {
    // Craft minimal GIF89a claiming 10000x10000 with 10 empty image descriptor headers = ~4 GB BGRA!
    std::vector<uint8_t> g;
    const uint8_t hdr[] = {
        'G','I','F','8','9','a',
        0x10, 0x27, // w = 10000
        0x10, 0x27, // h = 10000
        0x00, 0x00, 0x00 // no GCT
    };
    g.insert(g.end(), hdr, hdr + sizeof(hdr));
    for (int i = 0; i < 10; i++) {
        // Image descriptor (0x2C) with minimal LZW stream (minCodeSize=2, 0 terminator)
        const uint8_t frame[] = { 0x2C, 0,0, 0,0, 1,0, 1,0, 0x00, 0x02, 0x00 };
        g.insert(g.end(), frame, frame + sizeof(frame));
    }
    g.push_back(0x3B);

    auto info = mm::PrescanGifHeader(g.data(), g.size());
    Check(info.valid && info.width == 10000 && info.height == 10000 && info.frameCount == 10,
          "GIF header prescan counts 10 frames accurately");
    Check(info.estimatedBgraBytes == 4000000000ULL, "GIF prescan computes exact 4GB BGRA estimate");

    mm::DecodeOptions opts;
    opts.maxGifBytes = 256u * 1024u * 1024u;
    mm::DecodedImage img;
    std::string err;
    Check(!mm::DecodeImageFromMemory(g.data(), g.size(), opts, img, err),
          "GIF bomb rejected BEFORE stbi_load_gif_from_memory allocation");
}

void TestExifOrientation() {
    mm::DecodedFrame f;
    f.width = 2;
    f.height = 3;
    f.stride = 8;
    // Pixel (x,y) = (x*10 + y)
    f.bgra.resize(2 * 3 * 4);
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < 2; x++) {
            uint8_t* p = &f.bgra[(y * 2 + x) * 4];
            p[0] = (uint8_t)(x * 10 + y); p[1] = 0; p[2] = 0; p[3] = 255;
        }
    }
    mm::ApplyExifOrientationBGRA(f, 6); // 90 deg CW -> width=3, height=2
    Check(f.width == 3 && f.height == 2, "EXIF 6 swaps dimensions");
    // Original bottom-left (0,2)=2 becomes new top-left (0,0)
    Check(f.bgra[0] == 2, "EXIF 6 rotates pixels 90 CW correctly");
}

void TestCmykRedPixels() {
    std::wstring profile = GetUserProfileDirW();
    std::wstring cmykPath = profile.empty()
        ? std::wstring{}
        : (profile + L"\\.gemini\\antigravity\\scratch\\Temporary Files\\mmx64_phase1_fixtures\\cmyk_red.jpg");
    std::vector<uint8_t> bytes;
    if (!FileExistsW(cmykPath) || !ReadFileAllW(cmykPath, bytes)) {
        std::printf("[SKIP] cmyk_red.jpg fixture not found\n");
        return;
    }

    mm::DecodeOptions opts;
    mm::DecodedImage img;
    std::string err;
    Check(mm::DecodeImageFromMemory(bytes.data(), bytes.size(), opts, img, err), "cmyk_red.jpg decodes");
    if (!img.Empty()) {
        const auto& px = img.frames[0].bgra;
        int b = px[0], g = px[1], r = px[2], a = px[3];
        std::printf("  [INFO] cmyk_red.jpg center BGRA=(%d,%d,%d,%d) isCmyk=%d\n", b, g, r, a, img.isCmyk ? 1 : 0);
        // Pure CMYK red (0, 255, 255, 0) must decode near RGB=(255, 0, 0), not cyan-inverted!
        Check(img.isCmyk && r > 220 && g < 35 && b < 35 && a == 255, "cmyk_red.jpg produces red BGRA (not inverted)");
    }
}

void TestHeaderDimensionProbe() {
    int w = 0, h = 0;

    // 1. PNG IHDR (1234 x 5678)
    uint8_t png[24] = {
        0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A,
        0,0,0,13,'I','H','D','R',
        0,0,0x04,0xD2, 0,0,0x16,0x2E
    };
    Check(mm::ProbeImageSizeFromMemory(png, sizeof(png), w, h) && w == 1234 && h == 5678, "Probe PNG IHDR 1234x5678");

    // 2. GIF89a (640 x 480)
    uint8_t gif[10] = { 'G','I','F','8','9','a', 0x80,0x02, 0xE0,0x01 };
    Check(mm::ProbeImageSizeFromMemory(gif, sizeof(gif), w, h) && w == 640 && h == 480, "Probe GIF89a 640x480");

    // 3. BMP top-down (800 x -600 -> 800 x 600)
    uint8_t bmp[26]{};
    bmp[0] = 'B'; bmp[1] = 'M';
    int32_t bw = 800, bh = -600;
    std::memcpy(bmp + 18, &bw, 4);
    std::memcpy(bmp + 22, &bh, 4);
    Check(mm::ProbeImageSizeFromMemory(bmp, sizeof(bmp), w, h) && w == 800 && h == 600, "Probe BMP top-down 800x600");

    // 4. WebP VP8X (1080 x 23377)
    uint8_t vp8x[30]{};
    std::memcpy(vp8x, "RIFF", 4);
    std::memcpy(vp8x + 8, "WEBPVP8X", 8);
    uint32_t wm1 = 1080 - 1, hm1 = 23377 - 1;
    vp8x[24] = wm1 & 0xFF; vp8x[25] = (wm1 >> 8) & 0xFF; vp8x[26] = (wm1 >> 16) & 0xFF;
    vp8x[27] = hm1 & 0xFF; vp8x[28] = (hm1 >> 8) & 0xFF; vp8x[29] = (hm1 >> 16) & 0xFF;
    Check(mm::ProbeImageSizeFromMemory(vp8x, sizeof(vp8x), w, h) && w == 1080 && h == 23377, "Probe WebP VP8X 1080x23377");

    // 5. WebP VP8L (720 x 1280)
    uint8_t vp8l[30]{};
    std::memcpy(vp8l, "RIFF", 4);
    std::memcpy(vp8l + 8, "WEBPVP8L", 8);
    vp8l[20] = 0x2F;
    uint32_t bits = (720u - 1u) | ((1280u - 1u) << 14);
    std::memcpy(vp8l + 21, &bits, 4);
    Check(mm::ProbeImageSizeFromMemory(vp8l, sizeof(vp8l), w, h) && w == 720 && h == 1280, "Probe WebP VP8L 720x1280");

    // 6. WebP VP8 (690 x 4810)
    uint8_t vp8[30]{};
    std::memcpy(vp8, "RIFF", 4);
    std::memcpy(vp8 + 8, "WEBPVP8 ", 8);
    vp8[23] = 0x9D; vp8[24] = 0x01; vp8[25] = 0x2A;
    uint16_t vw = 690, vh = 4810;
    std::memcpy(vp8 + 26, &vw, 2);
    std::memcpy(vp8 + 28, &vh, 2);
    Check(mm::ProbeImageSizeFromMemory(vp8, sizeof(vp8), w, h) && w == 690 && h == 4810, "Probe WebP VP8 690x4810");

    // 7. JPEG SOF0 (1080 x 1920, 1 component: len=11 -> 2 len + 1 prec + 2 h + 2 w + 1 nf + 3 comp)
    uint8_t jpg[15] = {
        0xFF,0xD8,
        0xFF,0xC0, 0x00,0x0B, 0x08, 0x07,0x80, 0x04,0x38, 0x01, 0x01,0x11,0x00
    };
    Check(mm::ProbeImageSizeFromMemory(jpg, sizeof(jpg), w, h) && w == 1080 && h == 1920, "Probe JPEG SOF0 1080x1920");

    // 8. JPEG SOF2 + EXIF Orientation=6 (1080 x 1920 -> swapped 1920 x 1080)
    uint8_t jpgExif[] = {
        0xFF,0xD8,
        0xFF,0xE1, 0x00,0x20, 'E','x','i','f',0,0,
        'I','I', 0x2A,0x00, 0x08,0x00,0x00,0x00,
        0x01,0x00, 0x12,0x01, 0x03,0x00, 0x01,0x00,0x00,0x00, 0x06,0x00,0x00,0x00,
        0x00,0x00,
        0xFF,0xC2, 0x00,0x0B, 0x08, 0x07,0x80, 0x04,0x38, 0x01, 0x01,0x11,0x00
    };
    Check(mm::ProbeImageSizeFromMemory(jpgExif, sizeof(jpgExif), w, h) && w == 1920 && h == 1080,
          "Probe JPEG SOF2+EXIF ori=6 swaps dims");

    // 9. Corrupt / truncated / non-image
    uint8_t mz[16] = { 'M','Z',0x90,0x00,0x03,0,0,0,4,0,0,0,0xFF,0xFF,0,0 };
    Check(!mm::ProbeImageSizeFromMemory(mz, sizeof(mz), w, h), "Probe rejects MZ DLL");
    Check(!mm::ProbeImageSizeFromMemory(png, 12, w, h), "Probe rejects truncated PNG");
    Check(!mm::ProbeImageSizeFromMemory(jpg, 6, w, h), "Probe rejects truncated JPEG");
    Check(!mm::ProbeImageSizeFromMemory(nullptr, 0, w, h), "Probe rejects null");
}

} // namespace

int main() {
    TestDakutenFolding();
    TestArchiveFiltering();
    TestNaturalSort();
    TestMagicSniffAndCorrupt();
    TestGifBombPrescan();
    TestExifOrientation();
    TestCmykRedPixels();
    TestHeaderDimensionProbe();
    // Nested archive virtual paths + kpidOffset RangeInStream + Deflate MemInStream fallback
    {
        std::wstring vp = mm::MakeVirtualArchivePath(L"C:\\manga\\test.zip", L"sub/1.zip");
        Check(mm::IsVirtualArchivePathW(vp), "IsVirtualArchivePathW detects nested separator");
        Check(mm::GetVirtualOuterPath(vp) == L"C:\\manga\\test.zip", "GetVirtualOuterPath strips inner");
        Check(mm::GetVirtualInnerName(vp) == L"1.zip", "GetVirtualInnerName extracts leaf");
        Check(mm::GetOuterDiskFilePath(vp) == L"C:\\manga\\test.zip", "GetOuterDiskFilePath returns disk path");
        auto chain = mm::SplitVirtualArchiveChain(mm::MakeVirtualArchivePath(vp, L"ch.zip"));
        Check(chain.size() == 3 && chain[0] == L"C:\\manga\\test.zip" && chain[2] == L"ch.zip",
              "SplitVirtualArchiveChain handles multi-level virtual path");

        mm::ArchiveEngine eng;
        std::string err;
        bool initOk = eng.Initialize(L".", err);
        Check(initOk, "ArchiveEngine initializes for nested archive test");
        if (initOk) {
            std::wstring profile = GetUserProfileDirW();
            std::wstring test1Path = profile.empty()
                ? std::wstring{}
                : (profile + L"\\Downloads\\temp\\test\\test1.zip");
            if (FileExistsW(test1Path)) {
                auto outer = eng.OpenAndIndex(test1Path);
                Check(outer.ok, "test1.zip opens and indexes");
                Check(outer.entries.size() == 1 && outer.entries[0].foldedFile == L"001.webp",
                      "test1.zip lists cover 001.webp in entries");
                Check(outer.nestedArchives.size() == 11, "test1.zip lists 11 nested zips");
                if (!outer.nestedArchives.empty()) {
                    Check(outer.nestedArchives[0].foldedFile == L"1.zip" &&
                          outer.nestedArchives[10].foldedFile == L"11.zip",
                          "test1.zip nestedArchives naturally sorted 1.zip..11.zip");
                    Check(_wcsicmp(outer.nestedArchives[0].method.c_str(), L"Store") == 0,
                          "test1.zip 1.zip reports Store method");
                    std::wstring v1 = mm::MakeVirtualArchivePath(test1Path,
                                                                 outer.nestedArchives[0].rawFullPath);
                    auto in1 = eng.OpenAndIndex(v1);
                    Check(in1.ok && in1.entries.size() == 25,
                          "test1.zip|1.zip opens via kpidOffset RangeInStream with 25 pages");
                    std::vector<uint8_t> coverBytes, inner0Bytes;
                    mm::ExtractOptions eo;
                    bool g0 = eng.ExtractSingle(test1Path,
                                                outer.entries[0].rawIndex, coverBytes, eo, err);
                    bool g1 = !in1.entries.empty() && eng.ExtractSingle(v1, in1.entries[0].rawIndex, inner0Bytes, eo, err);
                    Check(g0 && g1 && coverBytes == inner0Bytes && !inner0Bytes.empty(),
                          "test1.zip|1.zip page 0 matches cover byte-for-byte");

                    std::wstring v11 = mm::MakeVirtualArchivePath(test1Path,
                                                                  outer.nestedArchives[10].rawFullPath);
                    auto in11 = eng.OpenAndIndex(v11);
                    Check(in11.ok && in11.entries.size() == 23,
                          "test1.zip|11.zip opens via kpidOffset RangeInStream with 23 pages");
                }
            } else {
                std::printf("[SKIP] test1.zip fixture not found\n");
            }

            // Deflate-compressed nested archive forces MemInStream fallback
            std::wstring defPath = profile.empty()
                ? std::wstring{}
                : (profile + L"\\Downloads\\temp\\test\\_mm_deflate_nested.zip");
            if (FileExistsW(defPath)) {
                auto dOuter = eng.OpenAndIndex(defPath);
                if (dOuter.ok && dOuter.nestedArchives.size() == 1) {
                    Check(_wcsicmp(dOuter.nestedArchives[0].method.c_str(), L"Deflate") == 0,
                          "deflate nested zip reports Deflate method");
                    std::wstring dv = mm::MakeVirtualArchivePath(defPath, dOuter.nestedArchives[0].rawFullPath);
                    auto dIn = eng.OpenAndIndex(dv);
                    std::vector<uint8_t> dBytes;
                    mm::ExtractOptions eo;
                    bool dg = dIn.ok && !dIn.entries.empty() &&
                              eng.ExtractSingle(dv, dIn.entries[0].rawIndex, dBytes, eo, err);
                    if (!(dIn.ok && dIn.entries.size() == 1 && dg && dBytes.size() > 16)) {
                        std::printf("  [DIAG] dIn.ok=%d err='%s' entries=%zu dg=%d bytes=%zu extErr='%s'\n",
                                    dIn.ok ? 1 : 0, dIn.error.c_str(), dIn.entries.size(),
                                    dg ? 1 : 0, dBytes.size(), err.c_str());
                    }
                    Check(dIn.ok && dIn.entries.size() == 1 && dg && dBytes.size() > 16,
                          "deflate nested zip opens & extracts via MemInStream fallback");
                } else {
                    Check(false, "deflate nested fixture present and opens");
                }
            } else {
                std::printf("[SKIP] _mm_deflate_nested.zip fixture not found\n");
            }
            eng.EvictAll();
        }
    }
    // ToWin32LongPath unit + >275-char Win32 round-trip (\\?\ bypasses MAX_PATH even when LongPathsEnabled=0)
    {
        Check(mm::ToWin32LongPath(L"C:\\manga\\book.zip") == L"C:\\manga\\book.zip",
              "ToWin32LongPath leaves short path unchanged");
        std::wstring already = L"\\\\?\\C:\\" + std::wstring(280, L'a');
        Check(mm::ToWin32LongPath(already) == already,
              "ToWin32LongPath leaves \\\\?\\ prefix unchanged");
        std::wstring seg(60, L'x');
        std::wstring rawLong = L"C:/manga/./" + seg + L"/" + seg + L"/drop/../" + seg + L"/" + seg + L"/" + seg + L"/test.bin";
        std::wstring gotLong = mm::ToWin32LongPath(rawLong);
        std::wstring expLong = L"\\\\?\\C:\\manga\\" + seg + L"\\" + seg + L"\\" + seg + L"\\" + seg + L"\\" + seg + L"\\test.bin";
        Check(gotLong == expLong, "ToWin32LongPath normalizes slashes/dots/.. on long local path");

        std::wstring rawUnc = L"\\\\srv/share/a/../" + seg + L"/" + seg + L"/" + seg + L"/" + seg + L"/" + seg + L"/p.zip";
        std::wstring gotUnc = mm::ToWin32LongPath(rawUnc);
        std::wstring expUnc = L"\\\\?\\UNC\\srv\\share\\" + seg + L"\\" + seg + L"\\" + seg + L"\\" + seg + L"\\" + seg + L"\\p.zip";
        Check(gotUnc == expUnc, "ToWin32LongPath converts long UNC path to \\\\?\\UNC\\");

        std::wstring rawWild = L"C:/manga/" + seg + L"/" + seg + L"/" + seg + L"/" + seg + L"/" + seg + L"/*";
        std::wstring gotWild = mm::ToWin32LongPath(rawWild);
        Check(gotWild.rfind(L"\\\\?\\", 0) == 0 && gotWild.size() > 2 && gotWild.substr(gotWild.size() - 2) == L"\\*",
              "ToWin32LongPath preserves trailing \\* wildcard");

        // Real Win32 round-trip >275 chars (forces \\?\ path even on LongPathsEnabled=0 systems)
        wchar_t tmpBase[MAX_PATH]{};
        DWORD tlen = GetTempPathW(MAX_PATH, tmpBase);
        if (tlen > 0) {
            std::wstring cur = tmpBase;
            while (!cur.empty() && cur.back() == L'\\') cur.pop_back();
            std::vector<std::wstring> createdDirs;
            std::wstring dname(55, L'd');
            for (int i = 0; i < 5; i++) {
                cur += L"\\" + dname + std::to_wstring(i);
                std::wstring lp = mm::ToWin32LongPath(cur);
                if (CreateDirectoryW(lp.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
                    createdDirs.push_back(lp);
                }
            }
            std::wstring longFile = cur + L"\\probe.txt";
            std::wstring longFilePref = mm::ToWin32LongPath(longFile);
            Check(longFile.size() > 275 && longFilePref.rfind(L"\\\\?\\", 0) == 0,
                  "Long test fixture exceeds MAX_PATH and gets \\\\?\\ prefix");
            HANDLE hf = CreateFileW(longFilePref.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD wr = 0;
            bool wrote = (hf != INVALID_HANDLE_VALUE) && WriteFile(hf, "OK", 2, &wr, nullptr) && wr == 2;
            if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            bool attrOk = GetFileAttributesExW(longFilePref.c_str(), GetFileExInfoStandard, &fad) != FALSE && fad.nFileSizeLow == 2;
            WIN32_FIND_DATAW fd{};
            HANDLE hFind = FindFirstFileW(mm::ToWin32LongPath(cur + L"\\*").c_str(), &fd);
            bool foundFile = false;
            if (hFind != INVALID_HANDLE_VALUE) {
                do {
                    if (std::wstring(fd.cFileName) == L"probe.txt") foundFile = true;
                } while (FindNextFileW(hFind, &fd));
                FindClose(hFind);
            }
            Check(wrote && attrOk && foundFile, "Win32 CreateFileW/GetFileAttributesExW/FindFirstFileW succeed >275 chars");
            DeleteFileW(longFilePref.c_str());
            for (auto it = createdDirs.rbegin(); it != createdDirs.rend(); ++it) RemoveDirectoryW(it->c_str());
        }
    }
    std::printf("UNIT TESTS: passed=%d failed=%d\n", g_passed, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
