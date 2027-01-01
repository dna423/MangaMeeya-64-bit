#pragma once

#include <string>
#include <vector>

namespace mm {

// 1. Explorer Context Menu Registration (HKCU\Software\Classes, zero admin required)
bool RegisterShellContextMenu(const std::wstring& exePath, std::string& errOut);
bool UnregisterShellContextMenu(std::string& errOut);
bool IsShellContextMenuRegistered();

// 1b. Image-only File Associations (HKCU ProgID + Capabilities + OpenWithProgids; never archives!)
struct ImageAssocEntry {
    std::wstring ext;   // lowercase with leading dot, e.g. L".jpg"
    std::wstring label; // e.g. L"JPEG Image"
};
const std::vector<ImageAssocEntry>& GetSupportedImageAssocExtensions();
std::vector<std::wstring> GetCurrentlyAssociatedImageExtensions();
bool ApplyImageFileAssociations(
    const std::wstring& exePath,
    const std::vector<std::wstring>& selectedExts,
    std::string& errOut);
void OpenWindowsDefaultAppsSettings();

// 2. Safe Recycle Bin Deletion via IFileOperation (supports long Unicode paths > MAX_PATH)
bool MovePathsToRecycleBin(void* hwndOwner, const std::vector<std::wstring>& paths, std::string& errOut);

// 3. Unicode Clipboard Helper
bool CopyTextToClipboardW(void* hwndOwner, const std::wstring& text);

// 4. Native Open/Save INI & Folder Picker Dialogs
bool PickOpenIniFile(void* hwndOwner, std::wstring& outPath, const wchar_t* title = L"Import Configuration INI");
bool PickSaveIniFile(void* hwndOwner, std::wstring& outPath, const std::wstring& defaultName = L"config.ini");
bool PickFolderDialog(void* hwndOwner, std::wstring& outFolder, const wchar_t* title = L"Open Folder");

// 5. Formatting & DPI Helpers
std::wstring FormatBytesWithCommasW(uint64_t bytes);
std::wstring FormatFileTimeUtcLocalW(uint64_t filetimeUtc);
unsigned int GetWindowDpiSafe(void* hwnd);
int ScalePxForDpi(int px, unsigned int dpi);

} // namespace mm
