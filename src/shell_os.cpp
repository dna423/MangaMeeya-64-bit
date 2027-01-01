#include "shell_os.h"
#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cstdio>
#include <cstring>

namespace mm {

// 1. Explorer Context Menu Registration (HKCU\Software\Classes, never clobbers default opener!)
namespace {

const wchar_t* const kShellVerbName = L"MangaMeeyaX64";
const wchar_t* const kShellLabel = L"MangaMeeyaX64";
const wchar_t* const kShellAppliesTo = L".zip OR .rar OR .7z OR .epub OR .cbz OR .cbr OR .cb7";
const wchar_t* const kShellExts[] = {
    L".zip", L".cbz", L".7z", L".rar", L".cbr", L".epub"
};

bool WriteRegString(HKEY root, const std::wstring& subKey, const wchar_t* valueName, const std::wstring& data) {
    HKEY hk = nullptr;
    DWORD disp = 0;
    LSTATUS st = RegCreateKeyExW(root, subKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, &disp);
    if (st != ERROR_SUCCESS) return false;
    DWORD cb = (DWORD)((data.size() + 1) * sizeof(wchar_t));
    st = RegSetValueExW(hk, valueName, 0, REG_SZ, (const BYTE*)data.c_str(), cb);
    RegCloseKey(hk);
    return st == ERROR_SUCCESS;
}

bool RegisterOneShellKey(const std::wstring& baseKey, const std::wstring& exePath, const std::wstring& argToken, const wchar_t* appliesTo = nullptr) {
    // Explorer expects NO surrounding quotes around the Icon path (matches legacy MangaMeeya entry).
    std::wstring iconVal = exePath + L",0";
    std::wstring cmdVal = L"\"" + exePath + L"\" \"" + argToken + L"\"";
    bool ok = true;
    ok &= WriteRegString(HKEY_CURRENT_USER, baseKey, nullptr, kShellLabel);
    ok &= WriteRegString(HKEY_CURRENT_USER, baseKey, L"MUIVerb", kShellLabel);
    ok &= WriteRegString(HKEY_CURRENT_USER, baseKey, L"Icon", iconVal);
    if (appliesTo && appliesTo[0] != L'\0') {
        ok &= WriteRegString(HKEY_CURRENT_USER, baseKey, L"AppliesTo", appliesTo);
    }
    ok &= WriteRegString(HKEY_CURRENT_USER, baseKey + L"\\command", nullptr, cmdVal);
    return ok;
}

} // namespace

bool RegisterShellContextMenu(const std::wstring& exePath, std::string& errOut) {
    if (exePath.empty()) {
        errOut = "empty executable path";
        return false;
    }
    // Remove any older SystemFileAssociations keys so there are no duplicate entries.
    for (const wchar_t* ext : kShellExts) {
        std::wstring oldKey = L"Software\\Classes\\SystemFileAssociations\\";
        oldKey += ext;
        oldKey += L"\\shell\\";
        oldKey += kShellVerbName;
        RegDeleteTreeW(HKEY_CURRENT_USER, oldKey.c_str());
    }
    bool ok = true;
    // Match legacy MangaMeeya's exact placement: *\shell + AppliesTo filter.
    ok &= RegisterOneShellKey(std::wstring(L"Software\\Classes\\*\\shell\\") + kShellVerbName, exePath, L"%1", kShellAppliesTo);
    ok &= RegisterOneShellKey(std::wstring(L"Software\\Classes\\Directory\\shell\\") + kShellVerbName, exePath, L"%1");
    ok &= RegisterOneShellKey(std::wstring(L"Software\\Classes\\Directory\\Background\\shell\\") + kShellVerbName, exePath, L"%V");

    if (!ok) {
        errOut = "One or more HKCU registry keys failed to write";
        return false;
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    LogFmt(LogLevel::Info, "Registered Explorer context menu for MangaMeeyaX64");
    return true;
}

bool UnregisterShellContextMenu(std::string& errOut) {
    bool allOk = true;
    auto delKey = [&](const std::wstring& base) {
        LSTATUS st = RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
        if (st != ERROR_SUCCESS && st != ERROR_FILE_NOT_FOUND) allOk = false;
    };
    delKey(std::wstring(L"Software\\Classes\\*\\shell\\") + kShellVerbName);
    for (const wchar_t* ext : kShellExts) {
        std::wstring base = L"Software\\Classes\\SystemFileAssociations\\";
        base += ext;
        base += L"\\shell\\";
        base += kShellVerbName;
        delKey(base);
    }
    delKey(std::wstring(L"Software\\Classes\\Directory\\shell\\") + kShellVerbName);
    delKey(std::wstring(L"Software\\Classes\\Directory\\Background\\shell\\") + kShellVerbName);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    if (!allOk) {
        errOut = "One or more HKCU registry keys could not be removed";
        return false;
    }
    LogFmt(LogLevel::Info, "Unregistered Explorer context menu for MangaMeeyaX64");
    return true;
}

bool IsShellContextMenuRegistered() {
    HKEY hk = nullptr;
    LSTATUS st = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        L"Software\\Classes\\*\\shell\\MangaMeeyaX64\\command",
        0, KEY_READ, &hk);
    if (st == ERROR_SUCCESS) {
        RegCloseKey(hk);
        return true;
    }
    return false;
}

// 1b. Image-only File Associations (HKCU ProgID + Capabilities + OpenWithProgids)
const std::vector<ImageAssocEntry>& GetSupportedImageAssocExtensions() {
    static const std::vector<ImageAssocEntry> kExts = {
        { L".jpg",  L"JPEG Image (.jpg)" },
        { L".jpeg", L"JPEG Image (.jpeg)" },
        { L".jpe",  L"JPEG Image (.jpe)" },
        { L".jfif", L"JPEG File Interchange (.jfif)" },
        { L".png",  L"PNG Image (.png)" },
        { L".webp", L"WebP Image (.webp)" },
        { L".avif", L"AVIF Image (.avif)" },
        { L".gif",  L"GIF Image (.gif)" },
        { L".bmp",  L"Bitmap Image (.bmp)" },
        { L".tif",  L"TIFF Image (.tif)" },
        { L".tiff", L"TIFF Image (.tiff)" },
    };
    return kExts;
}

namespace {

const wchar_t* const kImageProgId = L"MangaMeeyaX64.Image";
const wchar_t* const kAppKey = L"Software\\Classes\\Applications\\MangaMeeyaX64.exe";
const wchar_t* const kAppSupportedTypesKey = L"Software\\Classes\\Applications\\MangaMeeyaX64.exe\\SupportedTypes";
const wchar_t* const kCapabilitiesKey = L"Software\\MangaMeeyaX64\\Capabilities";
const wchar_t* const kFileAssocKey = L"Software\\MangaMeeyaX64\\Capabilities\\FileAssociations";
const wchar_t* const kRegisteredAppsKey = L"Software\\RegisteredApplications";
const wchar_t* const kRegisteredAppName = L"MangaMeeyaX64";

bool WriteRegNone(HKEY root, const std::wstring& subKey, const wchar_t* valueName) {
    HKEY hk = nullptr;
    DWORD disp = 0;
    LSTATUS st = RegCreateKeyExW(root, subKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, &disp);
    if (st != ERROR_SUCCESS) return false;
    st = RegSetValueExW(hk, valueName, 0, REG_NONE, nullptr, 0);
    RegCloseKey(hk);
    return st == ERROR_SUCCESS;
}

void DeleteRegValueSafe(HKEY root, const std::wstring& subKey, const wchar_t* valueName) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
        RegDeleteValueW(hk, valueName);
        RegCloseKey(hk);
    }
}

bool ContainsExtCaseInsensitive(const std::vector<std::wstring>& list, const std::wstring& ext) {
    for (const auto& s : list) {
        if (_wcsicmp(s.c_str(), ext.c_str()) == 0) return true;
    }
    return false;
}

} // namespace

std::vector<std::wstring> GetCurrentlyAssociatedImageExtensions() {
    std::vector<std::wstring> out;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kFileAssocKey, 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return out;
    }
    for (const auto& item : GetSupportedImageAssocExtensions()) {
        DWORD type = 0, cb = 0;
        if (RegQueryValueExW(hk, item.ext.c_str(), nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
            type == REG_SZ) {
            out.push_back(item.ext);
        }
    }
    RegCloseKey(hk);
    return out;
}

bool ApplyImageFileAssociations(
    const std::wstring& exePath,
    const std::vector<std::wstring>& selectedExts,
    std::string& errOut)
{
    if (exePath.empty()) {
        errOut = "empty executable path";
        return false;
    }
    const auto& supported = GetSupportedImageAssocExtensions();
    // Filter strictly to the image-only allowlist (never allow archives to sneak in!)
    std::vector<std::wstring> cleanSel;
    for (const auto& e : selectedExts) {
        for (const auto& item : supported) {
            if (_wcsicmp(e.c_str(), item.ext.c_str()) == 0 && !ContainsExtCaseInsensitive(cleanSel, item.ext)) {
                cleanSel.push_back(item.ext);
                break;
            }
        }
    }

    if (cleanSel.empty()) {
        for (const auto& item : supported) {
            std::wstring owp = L"Software\\Classes\\" + item.ext + L"\\OpenWithProgids";
            DeleteRegValueSafe(HKEY_CURRENT_USER, owp, kImageProgId);
        }
        DeleteRegValueSafe(HKEY_CURRENT_USER, kRegisteredAppsKey, kRegisteredAppName);
        RegDeleteTreeW(HKEY_CURRENT_USER, kCapabilitiesKey);
        RegDeleteTreeW(HKEY_CURRENT_USER, kAppKey);
        RegDeleteTreeW(HKEY_CURRENT_USER, (std::wstring(L"Software\\Classes\\") + kImageProgId).c_str());
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        LogFmt(LogLevel::Info, "Cleared all image file associations for MangaMeeyaX64");
        return true;
    }

    bool ok = true;
    std::wstring openCmd = L"\"" + exePath + L"\" \"%1\"";
    std::wstring progIdKey = std::wstring(L"Software\\Classes\\") + kImageProgId;
    ok &= WriteRegString(HKEY_CURRENT_USER, progIdKey, nullptr, L"MangaMeeyaX64 Image");
    ok &= WriteRegString(HKEY_CURRENT_USER, progIdKey, L"FriendlyTypeName", L"MangaMeeyaX64 Image");
    ok &= WriteRegString(HKEY_CURRENT_USER, progIdKey + L"\\DefaultIcon", nullptr, exePath + L",0");
    ok &= WriteRegString(HKEY_CURRENT_USER, progIdKey + L"\\shell\\open\\command", nullptr, openCmd);

    // Register Applications\MangaMeeyaX64.exe so Windows 11 'Open with' reliably displays 'Always'
    ok &= WriteRegString(HKEY_CURRENT_USER, kAppKey, L"FriendlyAppName", L"MangaMeeyaX64");
    ok &= WriteRegString(HKEY_CURRENT_USER, std::wstring(kAppKey) + L"\\shell\\open\\command", nullptr, openCmd);

    ok &= WriteRegString(HKEY_CURRENT_USER, kCapabilitiesKey, L"ApplicationName", L"MangaMeeyaX64");
    ok &= WriteRegString(HKEY_CURRENT_USER, kCapabilitiesKey, L"ApplicationDescription",
                         L"Fast 64-bit manga and image viewer");
    ok &= WriteRegString(HKEY_CURRENT_USER, kRegisteredAppsKey, kRegisteredAppName, kCapabilitiesKey);

    for (const auto& item : supported) {
        std::wstring owp = L"Software\\Classes\\" + item.ext + L"\\OpenWithProgids";
        if (ContainsExtCaseInsensitive(cleanSel, item.ext)) {
            ok &= WriteRegString(HKEY_CURRENT_USER, kFileAssocKey, item.ext.c_str(), kImageProgId);
            ok &= WriteRegNone(HKEY_CURRENT_USER, owp, kImageProgId);
            ok &= WriteRegString(HKEY_CURRENT_USER, kAppSupportedTypesKey, item.ext.c_str(), L"");
        } else {
            DeleteRegValueSafe(HKEY_CURRENT_USER, kFileAssocKey, item.ext.c_str());
            DeleteRegValueSafe(HKEY_CURRENT_USER, owp, kImageProgId);
            DeleteRegValueSafe(HKEY_CURRENT_USER, kAppSupportedTypesKey, item.ext.c_str());
        }
    }

    if (!ok) {
        errOut = "One or more HKCU image association keys failed to write";
        return false;
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    LogFmt(LogLevel::Info, "Applied %zu HKCU image file associations for MangaMeeyaX64", cleanSel.size());
    return true;
}

void OpenWindowsDefaultAppsSettings() {
    HINSTANCE res = ShellExecuteW(
        nullptr, L"open", L"ms-settings:defaultapps?registeredAppUser=MangaMeeyaX64",
        nullptr, nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)res <= 32) {
        ShellExecuteW(nullptr, L"open", L"ms-settings:defaultapps", nullptr, nullptr, SW_SHOWNORMAL);
    }
}

// 2. Safe Recycle Bin via IFileOperation (never SHFileOperationW!)
bool MovePathsToRecycleBin(void* hwndOwner, const std::vector<std::wstring>& paths, std::string& errOut) {
    if (paths.empty()) return false;
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uninit = (hrInit == S_OK || hrInit == S_FALSE);

    IFileOperation* op = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
    if (FAILED(hr) || !op) {
        if (uninit) CoUninitialize();
        errOut = "CoCreateInstance(CLSID_FileOperation) failed";
        return false;
    }

    op->SetOwnerWindow((HWND)hwndOwner);
    // FOF_ALLOWUNDO sends to Recycle Bin; FOFX_RECYCLEONDELETE ensures modern Win10/11 recycle semantics.
    DWORD flags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOFX_RECYCLEONDELETE;
    op->SetOperationFlags(flags);

    int queued = 0;
    for (const auto& p : paths) {
        IShellItem* item = nullptr;
        hr = SHCreateItemFromParsingName(p.c_str(), nullptr, IID_PPV_ARGS(&item));
        if (SUCCEEDED(hr) && item) {
            if (SUCCEEDED(op->DeleteItem(item, nullptr))) queued++;
            item->Release();
        }
    }

    bool ok = false;
    if (queued > 0) {
        hr = op->PerformOperations();
        BOOL aborted = FALSE;
        op->GetAnyOperationsAborted(&aborted);
        ok = SUCCEEDED(hr) && !aborted;
        if (!ok) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "IFileOperation failed (hr=0x%08lX aborted=%d)",
                          (unsigned long)hr, (int)aborted);
            errOut = buf;
        }
    } else {
        errOut = "No valid shell items found for deletion";
    }

    op->Release();
    if (uninit) CoUninitialize();
    return ok;
}

// 3. Unicode Clipboard Helper
bool CopyTextToClipboardW(void* hwndOwner, const std::wstring& text) {
    if (text.empty()) return false;
    if (!OpenClipboard((HWND)hwndOwner)) return false;
    EmptyClipboard();
    size_t cb = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, cb);
    if (!hMem) {
        CloseClipboard();
        return false;
    }
    void* ptr = GlobalLock(hMem);
    if (ptr) {
        std::memcpy(ptr, text.c_str(), cb);
        GlobalUnlock(hMem);
        SetClipboardData(CF_UNICODETEXT, hMem);
        CloseClipboard();
        return true;
    }
    GlobalFree(hMem);
    CloseClipboard();
    return false;
}

// 4. Native Open/Save INI & Folder Picker Dialogs
bool PickOpenIniFile(void* hwndOwner, std::wstring& outPath, const wchar_t* title) {
    wchar_t buf[MAX_PATH * 4]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (HWND)hwndOwner;
    ofn.lpstrFilter = L"INI Files (*.ini)\0*.ini\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = (DWORD)(sizeof(buf) / sizeof(wchar_t));
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        outPath = buf;
        return true;
    }
    return false;
}

bool PickSaveIniFile(void* hwndOwner, std::wstring& outPath, const std::wstring& defaultName) {
    wchar_t buf[MAX_PATH * 4]{};
    std::wcsncpy(buf, defaultName.c_str(), (sizeof(buf) / sizeof(wchar_t)) - 1);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (HWND)hwndOwner;
    ofn.lpstrFilter = L"INI Files (*.ini)\0*.ini\0All Files (*.*)\0*.*\0";
    ofn.lpstrDefExt = L"ini";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = (DWORD)(sizeof(buf) / sizeof(wchar_t));
    ofn.lpstrTitle = L"Export Configuration INI";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&ofn)) {
        outPath = buf;
        return true;
    }
    return false;
}

bool PickFolderDialog(void* hwndOwner, std::wstring& outFolder, const wchar_t* title) {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uninit = (hrInit == S_OK || hrInit == S_FALSE);

    IFileDialog* fd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&fd));
    bool ok = false;
    if (SUCCEEDED(hr) && fd) {
        DWORD opts = 0;
        fd->GetOptions(&opts);
        fd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        if (title) fd->SetTitle(title);
        if (SUCCEEDED(fd->Show((HWND)hwndOwner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(fd->GetResult(&item)) && item) {
                PWSTR p = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    outFolder = p;
                    CoTaskMemFree(p);
                    ok = true;
                }
                item->Release();
            }
        }
        fd->Release();
    }
    if (uninit) CoUninitialize();
    return ok;
}

// 5. Formatting Helpers
std::wstring FormatBytesWithCommasW(uint64_t bytes) {
    std::wstring raw = std::to_wstring(bytes);
    std::wstring out;
    out.reserve(raw.size() + raw.size() / 3);
    size_t len = raw.size();
    for (size_t i = 0; i < len; i++) {
        if (i > 0 && ((len - i) % 3) == 0) out.push_back(L',');
        out.push_back(raw[i]);
    }
    return out;
}

std::wstring FormatFileTimeUtcLocalW(uint64_t filetimeUtc) {
    if (filetimeUtc == 0) return L"-";
    FILETIME ft{};
    ft.dwLowDateTime = (DWORD)(filetimeUtc & 0xFFFFFFFFULL);
    ft.dwHighDateTime = (DWORD)(filetimeUtc >> 32);
    FILETIME localFt{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &localFt) || !FileTimeToSystemTime(&localFt, &st)) return L"-";
    wchar_t buf[64]{};
    std::swprintf(buf, 64, L"%04uy %um %ud  %u:%02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

unsigned int GetWindowDpiSafe(void* hwnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn s_fn = []() -> GetDpiForWindowFn {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        return u32 ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(u32, "GetDpiForWindow")) : nullptr;
    }();
    if (s_fn && hwnd) {
        UINT d = s_fn((HWND)hwnd);
        if (d > 0) return d;
    }
    HDC hdc = GetDC(nullptr);
    if (hdc) {
        int d = GetDeviceCaps(hdc, LOGPIXELSY);
        ReleaseDC(nullptr, hdc);
        if (d > 0) return (unsigned int)d;
    }
    return 96u;
}

int ScalePxForDpi(int px, unsigned int dpi) {
    if (dpi == 0 || dpi == 96u) return px;
    return MulDiv(px, (int)dpi, 96);
}

} // namespace mm
