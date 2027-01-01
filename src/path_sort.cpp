#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlwapi.h>
#include <algorithm>
#include <cwctype>

namespace mm {

// 1. Japanese Kana Dakuten / Handakuten Folding
namespace {

wchar_t ComposeFullwidthKana(wchar_t base, wchar_t mark) {
    bool isDakuten = (mark == 0x3099 || mark == 0x309B);
    bool isHandakuten = (mark == 0x309A || mark == 0x309C);
    if (!isDakuten && !isHandakuten) return 0;

    // Katakana parallels hiragana at +0x60 for all standard composable kana.
    wchar_t offset = 0;
    wchar_t h = base;
    if (base >= 0x30A6 && base <= 0x30FE) {
        offset = 0x60;
        h = (wchar_t)(base - 0x60);
    }

    if (isHandakuten) {
        if (h == 0x306F || h == 0x3072 || h == 0x3075 || h == 0x3078 || h == 0x307B) {
            return (wchar_t)(h + 2 + offset);
        }
        return 0;
    }

    if ((h >= 0x304B && h <= 0x3061 && (h & 1) == 1) ||
        h == 0x3064 || h == 0x3066 || h == 0x3068 ||
        h == 0x306F || h == 0x3072 || h == 0x3075 || h == 0x3078 || h == 0x307B ||
        h == 0x309D) {
        return (wchar_t)(h + 1 + offset);
    }
    if (h == 0x3046) return (wchar_t)(0x3094 + offset);
    // Katakana wa/wi/we/wo + dakuten -> ヷ/ヸ/ヹ/ヺ (no precomposed hiragana equivalents exist)
    if (base == 0x30EF) return 0x30F7;
    if (base == 0x30F0) return 0x30F8;
    if (base == 0x30F1) return 0x30F9;
    if (base == 0x30F2) return 0x30FA;
    return 0;
}

wchar_t ComposeHalfwidthKana(wchar_t base, wchar_t mark) {
    if (mark == 0xFF9F) {
        // Halfwidth ha..ho (FF8A..FF8E) + handakuten -> pa..po (30D1, 30D4, 30D7, 30DA, 30DD)
        if (base >= 0xFF8A && base <= 0xFF8E) {
            return (wchar_t)(0x30D1 + (base - 0xFF8A) * 3);
        }
        return 0;
    }
    if (mark != 0xFF9E) return 0;

    // Halfwidth ka..ko (FF76..FF7A) -> ga..go (30AC..30B4 step 2)
    if (base >= 0xFF76 && base <= 0xFF7A) return (wchar_t)(0x30AC + (base - 0xFF76) * 2);
    // Halfwidth sa..so (FF7B..FF7F) -> za..zo (30B6..30BE step 2)
    if (base >= 0xFF7B && base <= 0xFF7F) return (wchar_t)(0x30B6 + (base - 0xFF7B) * 2);
    // Halfwidth ta..to (FF80..FF84) -> da..do (30C0, 30C2, 30C5, 30C7, 30C9)
    if (base == 0xFF80) return 0x30C0;
    if (base == 0xFF81) return 0x30C2;
    if (base == 0xFF82) return 0x30C5;
    if (base == 0xFF83) return 0x30C7;
    if (base == 0xFF84) return 0x30C9;
    // Halfwidth ha..ho (FF8A..FF8E) -> ba..bo (30D0, 30D3, 30D6, 30D9, 30DC)
    if (base >= 0xFF8A && base <= 0xFF8E) return (wchar_t)(0x30D0 + (base - 0xFF8A) * 3);
    // Halfwidth u (FF73) -> vu (30F4)
    if (base == 0xFF73) return 0x30F4;
    return 0;
}

bool TryConvertCodePage(UINT cp, DWORD flags, const char* raw, size_t len, std::wstring& out) {
    if (len == 0) { out.clear(); return true; }
    int wlen = MultiByteToWideChar(cp, flags, raw, (int)len, nullptr, 0);
    if (wlen <= 0) return false;
    out.resize((size_t)wlen);
    int done = MultiByteToWideChar(cp, flags, raw, (int)len, out.data(), wlen);
    if (done <= 0) { out.clear(); return false; }
    return true;
}

bool EqualsIgnoreCaseAsciiW(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = (wchar_t)(ca + 32);
        if (cb >= L'A' && cb <= L'Z') cb = (wchar_t)(cb + 32);
        if (ca != cb) return false;
    }
    return true;
}

} // namespace

std::wstring FoldJapaneseDakutenNFC(std::wstring_view in) {
    std::wstring out;
    out.reserve(in.size());
    for (wchar_t c : in) {
        if (!out.empty()) {
            if (c == 0x3099 || c == 0x309A || c == 0x309B || c == 0x309C) {
                wchar_t comp = ComposeFullwidthKana(out.back(), c);
                if (comp != 0) {
                    out.back() = comp;
                    continue;
                }
            } else if (c == 0xFF9E || c == 0xFF9F) {
                wchar_t comp = ComposeHalfwidthKana(out.back(), c);
                if (comp != 0) {
                    out.back() = comp;
                    continue;
                }
                // Also allow fullwidth base followed by halfwidth mark (rare mixed NFD).
                wchar_t mappedMark = (c == 0xFF9E) ? (wchar_t)0x3099 : (wchar_t)0x309A;
                comp = ComposeFullwidthKana(out.back(), mappedMark);
                if (comp != 0) {
                    out.back() = comp;
                    continue;
                }
            }
        }
        out.push_back(c);
    }
    return out;
}

std::wstring NormalizeSeparatorsW(std::wstring_view in) {
    std::wstring out;
    out.reserve(in.size());
    bool prevSlash = false;
    for (size_t i = 0; i < in.size(); i++) {
        wchar_t c = in[i];
        if (c == L'/' || c == L'\\') {
            // Preserve leading UNC prefix "\\"
            if (i < 2 && out.size() < 2) {
                out.push_back(L'\\');
                prevSlash = true;
                continue;
            }
            if (!prevSlash) out.push_back(L'\\');
            prevSlash = true;
        } else {
            out.push_back(c);
            prevSlash = false;
        }
    }
    return out;
}

std::wstring ToWin32LongPath(std::wstring_view path) {
    if (path.empty()) return {};
    if (path.size() >= 4 && path[0] == L'\\' && path[1] == L'\\' &&
        (path[2] == L'?' || path[2] == L'.') && path[3] == L'\\') {
        return std::wstring(path);
    }
    if (path.size() < 248) return std::wstring(path);

    std::wstring norm(path);
    for (wchar_t& c : norm) {
        if (c == L'/') c = L'\\';
    }

    // Preserve a trailing wildcard segment (e.g. dir\*) without feeding '*' into normalization.
    std::wstring tailWild;
    size_t lastSep = norm.find_last_of(L'\\');
    std::wstring_view tailView = (lastSep == std::wstring::npos)
        ? std::wstring_view(norm)
        : std::wstring_view(norm).substr(lastSep + 1);
    if (tailView.find_first_of(L"*?") != std::wstring_view::npos) {
        tailWild.assign(tailView);
        norm = (lastSep == std::wstring::npos) ? L"." : norm.substr(0, lastSep);
    }

    auto resolveSegments = [](std::wstring_view root, std::wstring_view rest) -> std::wstring {
        std::vector<std::wstring_view> segs;
        size_t i = 0, n = rest.size();
        while (i < n) {
            while (i < n && rest[i] == L'\\') i++;
            if (i >= n) break;
            size_t j = i;
            while (j < n && rest[j] != L'\\') j++;
            std::wstring_view s = rest.substr(i, j - i);
            if (s == L".") {
                // skip
            } else if (s == L"..") {
                if (!segs.empty()) segs.pop_back();
            } else {
                segs.push_back(s);
            }
            i = j;
        }
        std::wstring res(root);
        if (!res.empty() && res.back() != L'\\' && !segs.empty()) res.push_back(L'\\');
        for (size_t k = 0; k < segs.size(); k++) {
            if (k > 0) res.push_back(L'\\');
            res.append(segs[k]);
        }
        return res;
    };

    std::wstring absPath;
    if (norm.size() >= 3 &&
        ((norm[0] >= L'A' && norm[0] <= L'Z') || (norm[0] >= L'a' && norm[0] <= L'z')) &&
        norm[1] == L':' && norm[2] == L'\\') {
        absPath = L"\\\\?\\" + resolveSegments(std::wstring_view(norm).substr(0, 3),
                                               std::wstring_view(norm).substr(3));
    } else if (norm.size() >= 2 && norm[0] == L'\\' && norm[1] == L'\\') {
        // UNC: \\server\share\rest -> \\?\UNC\server\share\rest
        size_t sEnd = norm.find(L'\\', 2);
        size_t shEnd = (sEnd == std::wstring::npos) ? std::wstring::npos : norm.find(L'\\', sEnd + 1);
        if (sEnd != std::wstring::npos && sEnd > 2) {
            std::wstring_view uncRoot = (shEnd == std::wstring::npos)
                ? std::wstring_view(norm).substr(2)
                : std::wstring_view(norm).substr(2, shEnd - 2);
            std::wstring_view uncRest = (shEnd == std::wstring::npos)
                ? std::wstring_view{}
                : std::wstring_view(norm).substr(shEnd + 1);
            absPath = L"\\\\?\\UNC\\" + resolveSegments(uncRoot, uncRest);
        } else {
            absPath = norm;
        }
    } else {
        DWORD need = GetFullPathNameW(norm.c_str(), 0, nullptr, nullptr);
        if (need > 0) {
            std::wstring full(need, L'\0');
            DWORD got = GetFullPathNameW(norm.c_str(), need, full.data(), nullptr);
            if (got > 0 && got < need) {
                full.resize(got);
                if (full.size() >= 2 && full[0] == L'\\' && full[1] == L'\\') {
                    absPath = L"\\\\?\\UNC\\" + full.substr(2);
                } else {
                    absPath = L"\\\\?\\" + full;
                }
            } else {
                absPath = norm;
            }
        } else {
            absPath = norm;
        }
    }

    if (!tailWild.empty()) {
        if (!absPath.empty() && absPath.back() != L'\\') absPath.push_back(L'\\');
        absPath += tailWild;
    }
    return absPath;
}

std::wstring DecodeArchiveNameBytes(const char* raw, size_t len, bool isUtf8Flag) {
    if (!raw || len == 0) return {};
    std::wstring out;
    if (isUtf8Flag && TryConvertCodePage(CP_UTF8, MB_ERR_INVALID_CHARS, raw, len, out)) {
        return out;
    }
    // Check if non-ASCII bytes form strict valid UTF-8 even without flag bit 0x800.
    bool hasHigh = false;
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)raw[i] >= 0x80) { hasHigh = true; break; }
    }
    if (hasHigh && TryConvertCodePage(CP_UTF8, MB_ERR_INVALID_CHARS, raw, len, out)) {
        return out;
    }
    if (TryConvertCodePage(932, MB_ERR_INVALID_CHARS, raw, len, out)) {
        return out;
    }
    if (TryConvertCodePage(932, 0, raw, len, out)) {
        return out;
    }
    TryConvertCodePage(437, 0, raw, len, out);
    return out;
}

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// 2. Path Splitting & Archive Entry Filtering
void SplitArchiveDirAndFile(std::wstring_view fullPath, std::wstring& outDir, std::wstring& outFile) {
    std::wstring norm = NormalizeSeparatorsW(fullPath);
    while (!norm.empty() && norm.front() == L'\\') norm.erase(norm.begin());
    size_t sl = norm.find_last_of(L'\\');
    if (sl == std::wstring::npos) {
        outDir.clear();
        outFile = std::move(norm);
    } else {
        outDir = norm.substr(0, sl);
        outFile = norm.substr(sl + 1);
    }
}

std::wstring GetExtensionLowerW(std::wstring_view path) {
    size_t sl = path.find_last_of(L"\\/");
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return {};
    if (sl != std::wstring_view::npos && dot < sl) return {};
    std::wstring ext(path.substr(dot));
    for (wchar_t& c : ext) {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    }
    return ext;
}

bool IsKnownImageExtensionW(std::wstring_view path) {
    std::wstring ext = GetExtensionLowerW(path);
    if (ext.empty()) return false;
    static const std::wstring_view kAllow[] = {
        L".jpg", L".jpeg", L".jpe", L".jfif",
        L".png", L".webp", L".gif", L".bmp",
        L".tif", L".tiff", L".avif", L".webm"
    };
    for (auto a : kAllow) {
        if (ext == a) return true;
    }
    return false;
}

bool HasHiddenOrJunkSegmentW(std::wstring_view relPath) {
    auto segs = SplitPathSegmentsW(relPath);
    for (size_t i = 0; i < segs.size(); i++) {
        if (EqualsIgnoreCaseAsciiW(segs[i], L"__MACOSX")) return true;
        if (EqualsIgnoreCaseAsciiW(segs[i], L".DS_Store")) return true;
        if (EqualsIgnoreCaseAsciiW(segs[i], L"Thumbs.db")) return true;
    }
    if (!segs.empty()) {
        const auto& leaf = segs.back();
        // macOS AppleDouble resource forks (e.g. ._001.jpg pass image extension allowlist!)
        if (leaf.size() >= 2 && leaf[0] == L'.' && leaf[1] == L'_') return true;
    }
    return false;
}

bool ShouldIncludeArchiveEntryW(std::wstring_view relPath, uint64_t uncompressedSize, bool isDir, bool allowExtensionless) {
    if (isDir || relPath.empty() || uncompressedSize == 0) return false;
    if (relPath.back() == L'/' || relPath.back() == L'\\') return false;
    if (HasHiddenOrJunkSegmentW(relPath)) return false;
    if (IsKnownImageExtensionW(relPath)) return true;
    if (allowExtensionless && GetExtensionLowerW(relPath).empty()) return true;
    return false;
}

// 3. Natural Sorting
std::vector<std::wstring> SplitPathSegmentsW(std::wstring_view path) {
    std::vector<std::wstring> segs;
    size_t i = 0, n = path.size();
    while (i < n) {
        while (i < n && (path[i] == L'\\' || path[i] == L'/')) i++;
        if (i >= n) break;
        size_t j = i;
        while (j < n && path[j] != L'\\' && path[j] != L'/') j++;
        segs.emplace_back(path.substr(i, j - i));
        i = j;
    }
    return segs;
}

int CompareStringsNaturalW(std::wstring_view a, std::wstring_view b) {
    std::wstring sa(a);
    std::wstring sb(b);
    return StrCmpLogicalW(sa.c_str(), sb.c_str());
}

int ComparePathSegmentsNaturalW(const std::vector<std::wstring>& a, const std::vector<std::wstring>& b) {
    size_t common = (a.size() < b.size()) ? a.size() : b.size();
    for (size_t i = 0; i < common; i++) {
        int c = StrCmpLogicalW(a[i].c_str(), b[i].c_str());
        if (c != 0) return c;
    }
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}

bool LessArchiveSortKey(const ArchiveSortKey& a, const ArchiveSortKey& b) {
    int cp = ComparePathSegmentsNaturalW(a.dirSegs, b.dirSegs);
    if (cp != 0) return cp < 0;
    int cf = StrCmpLogicalW(a.fileName.c_str(), b.fileName.c_str());
    if (cf != 0) return cf < 0;
    return a.rawIndex < b.rawIndex;
}

} // namespace mm
