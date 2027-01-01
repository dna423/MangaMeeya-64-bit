#include "rotation_store.h"
#include "logger.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>

#include <sstream>
#include <string>

namespace mm {

namespace {

void EnsureParentDirs(const std::wstring& filePath) {
    size_t sl = filePath.find_last_of(L"\\/");
    if (sl == std::wstring::npos) return;
    std::wstring dir = filePath.substr(0, sl);
    std::wstring cur;
    cur.reserve(dir.size());
    for (size_t i = 0; i < dir.size(); i++) {
        wchar_t c = dir[i];
        cur.push_back(c);
        if ((c == L'\\' || c == L'/') && cur.size() > 3) {
            CreateDirectoryW(ToWin32LongPath(cur).c_str(), nullptr);
        }
    }
    CreateDirectoryW(ToWin32LongPath(dir).c_str(), nullptr);
}

bool IsValidHexHash(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

} // namespace

std::wstring GetDefaultRotationStorePath(const std::wstring& exeDir, bool portable) {
    if (portable && !exeDir.empty()) {
        return exeDir + L"\\rotations.txt";
    }
    PWSTR localApp = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
        std::wstring base = localApp;
        CoTaskMemFree(localApp);
        return base + L"\\MangaMeeyaX64\\rotations.txt";
    }
    return (exeDir.empty() ? L"." : exeDir) + L"\\rotations.txt";
}

bool RotationStore::Load(const std::wstring& filePath) {
    std::lock_guard<std::mutex> lock(mtx_);
    path_ = filePath;
    map_.clear();
    if (path_.empty()) return false;

    // 0 ms cold-launch cost when no rotations have ever been saved.
    HANDLE h = CreateFileW(ToWin32LongPath(path_).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (16LL * 1024 * 1024)) {
        CloseHandle(h);
        return sz.QuadPart == 0;
    }
    std::string text((size_t)sz.QuadPart, '\0');
    DWORD read = 0;
    BOOL ok = ReadFile(h, text.data(), (DWORD)text.size(), &read, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    text.resize(read);

    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        std::istringstream ls(line);
        std::string hash;
        int rot = 0;
        if ((ls >> hash >> rot) && IsValidHexHash(hash) && rot >= 1 && rot <= 3) {
            for (char& ch : hash) {
                if (ch >= 'A' && ch <= 'F') ch = (char)(ch + 32);
            }
            map_[hash] = (uint8_t)rot;
        }
    }
    LogFmt(LogLevel::Info, "RotationStore loaded %zu entries", map_.size());
    return true;
}

uint8_t RotationStore::Get(const std::string& contentHash) const {
    if (contentHash.empty()) return 0;
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = map_.find(contentHash);
    return (it == map_.end()) ? 0 : (it->second & 3u);
}

bool RotationStore::Set(const std::string& contentHash, uint8_t rotCw) {
    if (!IsValidHexHash(contentHash)) return false;
    uint8_t r = rotCw & 3u;
    std::lock_guard<std::mutex> lock(mtx_);
    if (r == 0) {
        if (map_.erase(contentHash) == 0) return true;
    } else {
        auto it = map_.find(contentHash);
        if (it != map_.end() && it->second == r) return true;
        map_[contentHash] = r;
    }
    return SaveLocked();
}

size_t RotationStore::Count() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return map_.size();
}

bool RotationStore::SaveLocked() const {
    if (path_.empty()) return false;
    if (map_.empty()) {
        DeleteFileW(ToWin32LongPath(path_).c_str());
        return true;
    }
    EnsureParentDirs(path_);
    std::string out;
    out.reserve(map_.size() * 68 + 64);
    out += "# MangaMeeyaX64 per-image rotation overrides (SHA-256 quarter-turns CW)\r\n";
    for (const auto& [hash, rot] : map_) {
        if (rot >= 1 && rot <= 3) {
            out += hash;
            out.push_back(' ');
            out.push_back((char)('0' + rot));
            out += "\r\n";
        }
    }

    std::wstring tmpPath = path_ + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    std::wstring tmpLong = ToWin32LongPath(tmpPath);
    HANDLE h = CreateFileW(tmpLong.c_str(), GENERIC_WRITE, 0,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        Log(LogLevel::Warn, "RotationStore: failed to create temp file");
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    BOOL flushed = ok ? FlushFileBuffers(h) : FALSE;
    CloseHandle(h);
    if (!ok || !flushed || written != (DWORD)out.size()) {
        DeleteFileW(tmpLong.c_str());
        return false;
    }
    if (!MoveFileExW(tmpLong.c_str(), ToWin32LongPath(path_).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpLong.c_str());
        return false;
    }
    return true;
}

} // namespace mm
