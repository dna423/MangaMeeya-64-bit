#pragma once

#include "config.h"
#include <cstdint>
#include <string>

namespace mm {

// 1. Image Properties Info (mirrors MangaMeeya Image Properties dialog)
struct ImagePropsInfo {
    std::wstring fileName;
    std::wstring fullPath;
    uint64_t fileSizeBytes = 0;
    uint64_t lastWriteUtc = 0;
    int srcW = 0;
    int srcH = 0;
    int afterFilterW = 0;
    int afterFilterH = 0;
    int currentDisplayW = 0;
    int currentDisplayH = 0;
    uint64_t cacheDecodedBytes = 0;
    uint64_t cacheCompressedBytes = 0;
    double decodeMs = 0.0;
    std::wstring formatLabel;   // e.g. L"JPEG (BGRA32)" or L"CMYK JPEG + ICC"
    std::wstring archiveLabel;  // e.g. L"Archive [3/26] solid=no"
    std::wstring copyName;      // Archive/folder leaf name for quick artist lookup
};

void ShowImagePropertiesDialog(void* hwndOwner, const ImagePropsInfo& info);

// 2. General Settings Dialog (edits AppConfig in-place; returns true on OK / Apply)
struct SettingsDialogCallbacks {
    bool importRequested = false;
    bool exportRequested = false;
};

// Returns true if user clicked OK (cfg updated). If user clicked Import/Export inside dialog,
// handles the file picker cleanly and updates the dialog controls immediately.
bool ShowSettingsDialog(void* hwndOwner, AppConfig& cfg, const std::wstring& activeConfigPath);
bool IsSettingsCapturingKeybind();

// 3. Image-Only File Association Dialog (never touches archive extensions!)
bool ShowFileAssociationsDialog(void* hwndOwner, const std::wstring& exePath);

} // namespace mm
