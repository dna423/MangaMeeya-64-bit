#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mm {

// 1. Unicode & Japanese Kana Normalization
std::wstring FoldJapaneseDakutenNFC(std::wstring_view in);
std::wstring NormalizeSeparatorsW(std::wstring_view in);
// Prepends \\?\ (or \\?\UNC\) with normalized absolute separators when path.size() >= 248.
// Use strictly for raw Win32 file/directory APIs, never for Shell APIs or display strings.
std::wstring ToWin32LongPath(std::wstring_view path);
std::wstring DecodeArchiveNameBytes(const char* raw, size_t len, bool isUtf8Flag);
std::string WideToUtf8(std::wstring_view w);
std::wstring Utf8ToWide(std::string_view s);

// 2. Path Splitting & Archive Entry Filtering
void SplitArchiveDirAndFile(std::wstring_view fullPath, std::wstring& outDir, std::wstring& outFile);
std::wstring GetExtensionLowerW(std::wstring_view path);
bool IsKnownImageExtensionW(std::wstring_view path);
bool HasHiddenOrJunkSegmentW(std::wstring_view relPath);
bool ShouldIncludeArchiveEntryW(std::wstring_view relPath, uint64_t uncompressedSize, bool isDir, bool allowExtensionless = false);

// 3. Natural Sorting (Sort=12 / FolderSort=0)
std::vector<std::wstring> SplitPathSegmentsW(std::wstring_view path);
int ComparePathSegmentsNaturalW(const std::vector<std::wstring>& a, const std::vector<std::wstring>& b);
int CompareStringsNaturalW(std::wstring_view a, std::wstring_view b);

struct ArchiveSortKey {
    std::vector<std::wstring> dirSegs;
    std::wstring fileName;
    uint32_t rawIndex = 0;
};

bool LessArchiveSortKey(const ArchiveSortKey& a, const ArchiveSortKey& b);

} // namespace mm
