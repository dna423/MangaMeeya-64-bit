#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace mm {

// 1. Standalone Per-Image Rotation Persistence (keyed by content SHA-256 hex)
// Stored separately from thumbs.db so clearing the thumbnail cache never wipes rotation choices.
std::wstring GetDefaultRotationStorePath(const std::wstring& exeDir, bool portable);

class RotationStore {
public:
    bool Load(const std::wstring& filePath);
    uint8_t Get(const std::string& contentHash) const;       // 0..3 quarter-turns CW
    bool Set(const std::string& contentHash, uint8_t rotCw);   // Removes entry when rotCw == 0
    size_t Count() const;

private:
    bool SaveLocked() const;
    mutable std::mutex mtx_;
    std::wstring path_;
    std::unordered_map<std::string, uint8_t> map_;
};

} // namespace mm
