#include "archive_7z.h"
#include "logger.h"
#include "path_sort.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <oleauto.h>
#include <propidl.h>
#include <initguid.h>
#include "7zip/Archive/IArchive.h"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace mm {

// 1. Helpers: Archive Extensions & File Identity
bool IsSupportedArchiveExtW(std::wstring_view path) {
    std::wstring ext = GetExtensionLowerW(path);
    static const std::wstring_view kExts[] = {
        L".zip", L".cbz", L".7z", L".rar", L".cbr", L".epub", L".tar", L".lzh", L".lha"
    };
    for (auto e : kExts) {
        if (ext == e) return true;
    }
    return false;
}

namespace {

using PFN_CreateObject = HRESULT (WINAPI*)(const GUID* clsid, const GUID* iid, void** outObject);
using PFN_GetNumberOfFormats = HRESULT (WINAPI*)(UINT32* numFormats);
using PFN_GetHandlerProperty2 = HRESULT (WINAPI*)(UInt32 formatIndex, PROPID propID, PROPVARIANT* value);

struct FormatHandler {
    std::wstring name;
    std::vector<std::wstring> exts;
    GUID clsid{};
    std::vector<std::vector<uint8_t>> signatures;
    uint32_t sigOffset = 0;
};

struct PropVariantGuard {
    PROPVARIANT pv;
    PropVariantGuard() { PropVariantInit(&pv); }
    ~PropVariantGuard() { PropVariantClear(&pv); }
    PROPVARIANT* operator&() { PropVariantClear(&pv); return &pv; }
};

std::wstring ToLowerAsciiW(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& c : out) {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    }
    return out;
}

std::vector<std::wstring> SplitSpaceTokensW(std::wstring_view s) {
    std::vector<std::wstring> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && s[i] == L' ') i++;
        if (i >= n) break;
        size_t j = i;
        while (j < n && s[j] != L' ') j++;
        out.push_back(ToLowerAsciiW(s.substr(i, j - i)));
        i = j;
    }
    return out;
}

std::wstring MapComicAliasExt(std::wstring_view extNoDot) {
    if (extNoDot == L"cbz" || extNoDot == L"epub") return L"zip";
    if (extNoDot == L"cbr") return L"rar";
    return std::wstring(extNoDot);
}

bool GetFileKey(const std::wstring& path, ArchiveKey& outKey) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    BY_HANDLE_FILE_INFORMATION info{};
    bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    wchar_t canon[MAX_PATH * 4]{};
    DWORD fn = GetFinalPathNameByHandleW(h, canon, (DWORD)(sizeof(canon) / sizeof(wchar_t)), FILE_NAME_NORMALIZED);
    CloseHandle(h);
    if (!ok) return false;

    outKey.canonicalPath = (fn > 0 && fn < (DWORD)(sizeof(canon) / sizeof(wchar_t)))
        ? std::wstring(canon, fn)
        : path;
    outKey.fileSize = (uint64_t(info.nFileSizeHigh) << 32) | uint64_t(info.nFileSizeLow);
    outKey.lastWriteUtc = (uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32) | uint64_t(info.ftLastWriteTime.dwLowDateTime);
    return true;
}

bool ReadFileHead(const std::wstring& path, std::vector<uint8_t>& head, size_t maxBytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    head.resize(maxBytes);
    DWORD got = 0;
    bool ok = ReadFile(h, head.data(), (DWORD)maxBytes, &got, nullptr) != FALSE;
    CloseHandle(h);
    if (!ok) { head.clear(); return false; }
    head.resize(got);
    return true;
}

bool GetBoolProp(IInArchive* arc, UInt32 idx, PROPID pid, bool defVal = false) {
    PropVariantGuard pv;
    if (FAILED(arc->GetProperty(idx, pid, &pv))) return defVal;
    if (pv.pv.vt == VT_BOOL) return pv.pv.boolVal != VARIANT_FALSE;
    return defVal;
}

bool GetArcBoolProp(IInArchive* arc, PROPID pid, bool defVal = false) {
    PropVariantGuard pv;
    if (FAILED(arc->GetArchiveProperty(pid, &pv))) return defVal;
    if (pv.pv.vt == VT_BOOL) return pv.pv.boolVal != VARIANT_FALSE;
    return defVal;
}

uint64_t GetU64Prop(IInArchive* arc, UInt32 idx, PROPID pid, uint64_t defVal = 0) {
    PropVariantGuard pv;
    if (FAILED(arc->GetProperty(idx, pid, &pv))) return defVal;
    switch (pv.pv.vt) {
        case VT_UI8: return pv.pv.uhVal.QuadPart;
        case VT_UI4: return pv.pv.ulVal;
        case VT_UI2: return pv.pv.uiVal;
        case VT_UI1: return pv.pv.bVal;
        case VT_I8:  return (pv.pv.hVal.QuadPart >= 0) ? (uint64_t)pv.pv.hVal.QuadPart : defVal;
        case VT_I4:  return (pv.pv.lVal >= 0) ? (uint64_t)pv.pv.lVal : defVal;
        default:     return defVal;
    }
}

std::wstring GetStringProp(IInArchive* arc, UInt32 idx, PROPID pid) {
    PropVariantGuard pv;
    if (FAILED(arc->GetProperty(idx, pid, &pv))) return {};
    if (pv.pv.vt == VT_BSTR && pv.pv.bstrVal) {
        return std::wstring(pv.pv.bstrVal, SysStringLen(pv.pv.bstrVal));
    }
    return {};
}

// 2. COM Implementations (IInStream, ISequentialOutStream, IArchiveExtractCallback)
class Win32InStream final : public IInStream, public IStreamGetSize {
public:
    explicit Win32InStream(HANDLE h) : h_(h) {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(h_, &sz)) size_ = (uint64_t)sz.QuadPart;
    }
    ~Win32InStream() {
        if (h_ != INVALID_HANDLE_VALUE) {
            CloseHandle(h_);
            h_ = INVALID_HANDLE_VALUE;
        }
    }

    Z7_COM7F_IMF2(ULONG, AddRef()) override final { return (ULONG)InterlockedIncrement(&ref_); }
    Z7_COM7F_IMF2(ULONG, Release()) override final {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    Z7_COM7F_IMF(QueryInterface(REFIID iid, void** out)) override final {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_ISequentialInStream || iid == IID_IInStream) {
            *out = static_cast<IInStream*>(this);
            AddRef();
            return S_OK;
        }
        if (iid == IID_IStreamGetSize) {
            *out = static_cast<IStreamGetSize*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

    Z7_COM7F_IMF(Read(void* data, UInt32 size, UInt32* processedSize)) override final {
        if (processedSize) *processedSize = 0;
        if (size == 0) return S_OK;
        DWORD got = 0;
        if (!ReadFile(h_, data, size, &got, nullptr)) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        if (processedSize) *processedSize = got;
        return S_OK;
    }

    Z7_COM7F_IMF(Seek(Int64 offset, UInt32 seekOrigin, UInt64* newPosition)) override final {
        DWORD method = FILE_BEGIN;
        if (seekOrigin == 1) method = FILE_CURRENT;
        else if (seekOrigin == 2) method = FILE_END;
        else if (seekOrigin != 0) return STG_E_INVALIDFUNCTION;

        LARGE_INTEGER dist{};
        dist.QuadPart = offset;
        LARGE_INTEGER np{};
        if (!SetFilePointerEx(h_, dist, &np, method)) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        if (newPosition) *newPosition = (uint64_t)np.QuadPart;
        return S_OK;
    }

    Z7_COM7F_IMF(GetSize(UInt64* size)) override final {
        if (!size) return E_POINTER;
        *size = size_;
        return S_OK;
    }

private:
    LONG ref_ = 1;
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0;
};

class MemOutStream final : public ISequentialOutStream {
public:
    MemOutStream(std::vector<uint8_t>& buf, const ExtractOptions& opts)
        : buf_(buf), opts_(opts) {}

    Z7_COM7F_IMF2(ULONG, AddRef()) override final { return (ULONG)InterlockedIncrement(&ref_); }
    Z7_COM7F_IMF2(ULONG, Release()) override final {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    Z7_COM7F_IMF(QueryInterface(REFIID iid, void** out)) override final {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_ISequentialOutStream) {
            *out = static_cast<ISequentialOutStream*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

    Z7_COM7F_IMF(Write(const void* data, UInt32 size, UInt32* processedSize)) override final {
        if (processedSize) *processedSize = 0;
        if (opts_.cancelGen && opts_.cancelGen->load(std::memory_order_acquire) != opts_.expectedGen) {
            aborted_ = true;
            return E_ABORT;
        }
        if (size == 0) return S_OK;
        if (opts_.maxEntryBytes > 0 && (buf_.size() > opts_.maxEntryBytes || size > opts_.maxEntryBytes - buf_.size())) {
            bombed_ = true;
            return E_OUTOFMEMORY;
        }
        const auto* b = (const uint8_t*)data;
        buf_.insert(buf_.end(), b, b + size);
        if (processedSize) *processedSize = size;
        return S_OK;
    }

    bool WasAborted() const { return aborted_; }
    bool WasBombed() const { return bombed_; }

private:
    LONG ref_ = 1;
    std::vector<uint8_t>& buf_;
    const ExtractOptions& opts_;
    bool aborted_ = false;
    bool bombed_ = false;
};

class BatchExtractCallback final : public IArchiveExtractCallback {
public:
    BatchExtractCallback(
        const std::vector<uint32_t>& wantedSorted,
        const EntryExtractedFn& onEntry,
        const ExtractOptions& opts)
        : wanted_(wantedSorted), onEntry_(onEntry), opts_(opts) {}

    Z7_COM7F_IMF2(ULONG, AddRef()) override final { return (ULONG)InterlockedIncrement(&ref_); }
    Z7_COM7F_IMF2(ULONG, Release()) override final {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    Z7_COM7F_IMF(QueryInterface(REFIID iid, void** out)) override final {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IProgress || iid == IID_IArchiveExtractCallback) {
            *out = static_cast<IArchiveExtractCallback*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

    Z7_COM7F_IMF(SetTotal(UInt64)) override final { return S_OK; }
    Z7_COM7F_IMF(SetCompleted(const UInt64*)) override final {
        if (opts_.cancelGen && opts_.cancelGen->load(std::memory_order_acquire) != opts_.expectedGen) {
            aborted_ = true;
            return E_ABORT;
        }
        return S_OK;
    }

    Z7_COM7F_IMF(GetStream(UInt32 index, ISequentialOutStream** outStream, Int32 askExtractMode)) override final {
        if (!outStream) return E_POINTER;
        *outStream = nullptr;
        curActive_ = false;
        curIndex_ = index;
        curBuf_.clear();
        curStream_ = nullptr;

        if (opts_.cancelGen && opts_.cancelGen->load(std::memory_order_acquire) != opts_.expectedGen) {
            aborted_ = true;
            return E_ABORT;
        }
        if (askExtractMode != NArchive::NExtract::NAskMode::kExtract) {
            return S_OK;
        }
        if (!std::binary_search(wanted_.begin(), wanted_.end(), index)) {
            // Return S_OK with null outStream so 7z.dll advances solid stream without buffering.
            return S_OK;
        }

        curActive_ = true;
        curStream_ = new MemOutStream(curBuf_, opts_);
        *outStream = curStream_;
        curStream_->AddRef();
        return S_OK;
    }

    Z7_COM7F_IMF(PrepareOperation(Int32)) override final { return S_OK; }

    Z7_COM7F_IMF(SetOperationResult(Int32 opRes)) override final {
        bool wasAborted = (curStream_ && curStream_->WasAborted());
        bool wasBombed = (curStream_ && curStream_->WasBombed());
        if (curStream_) {
            curStream_->Release();
            curStream_ = nullptr;
        }
        if (wasAborted) {
            aborted_ = true;
            curBuf_.clear();
            curActive_ = false;
            return E_ABORT;
        }
        if (wasBombed) {
            errorCount_++;
            curBuf_.clear();
            curActive_ = false;
            return S_OK;
        }
        if (curActive_) {
            if (opRes == NArchive::NExtract::NOperationResult::kOK) {
                if (onEntry_) onEntry_(curIndex_, std::move(curBuf_));
                okCount_++;
            } else {
                lastOpRes_ = opRes;
                errorCount_++;
                curBuf_.clear();
            }
            curActive_ = false;
        }
        return S_OK;
    }

    bool WasAborted() const { return aborted_; }
    size_t OkCount() const { return okCount_; }
    size_t ErrorCount() const { return errorCount_; }
    int LastOpRes() const { return lastOpRes_; }

private:
    LONG ref_ = 1;
    const std::vector<uint32_t>& wanted_;
    const EntryExtractedFn& onEntry_;
    const ExtractOptions& opts_;
    uint32_t curIndex_ = 0;
    bool curActive_ = false;
    bool aborted_ = false;
    std::vector<uint8_t> curBuf_;
    MemOutStream* curStream_ = nullptr;
    size_t okCount_ = 0;
    size_t errorCount_ = 0;
    int lastOpRes_ = 0;
};

struct PooledHandle {
    IInArchive* arc = nullptr;
    bool inUse = false;
    bool isSolid = false;
    std::wstring formatName;
};

struct ArchiveSlot {
    ArchiveKey key;
    bool isSolid = false;
    bool evicting = false;
    std::string formatName;
    std::vector<PooledHandle> handles;
    size_t activeCheckouts = 0;
    uint64_t lastUsedSeq = 0;
};

constexpr size_t kMaxIdleArchiveSlots = 24;

std::wstring NormalizeArcPathForFolderMatch(std::wstring p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) p.erase(0, 4);
    for (wchar_t& c : p) {
        if (c == L'/') c = L'\\';
        else if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    }
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    return p;
}

std::wstring ParentDirNormArc(const std::wstring& normPath) {
    size_t sl = normPath.find_last_of(L'\\');
    if (sl == std::wstring::npos) return {};
    if (sl == 2 && normPath[1] == L':') return normPath.substr(0, 3);
    return normPath.substr(0, sl);
}

bool IsSameOrAncestorArcFolder(const std::wstring& candFolderNorm, const std::wstring& activeFolderNorm) {
    if (candFolderNorm.empty() || activeFolderNorm.empty()) return false;
    if (candFolderNorm == activeFolderNorm) return true;
    // Keep non-root ancestor folders (e.g. Folder A when entering Folder A\Folder 1), never pin drive root C:\.
    return candFolderNorm.size() > 3 &&
           activeFolderNorm.size() > candFolderNorm.size() &&
           activeFolderNorm.compare(0, candFolderNorm.size(), candFolderNorm) == 0 &&
           activeFolderNorm[candFolderNorm.size()] == L'\\';
}

} // namespace

// 3. ArchiveEngine Implementation & Handle Pool
struct ArchiveEngine::Impl {
    HMODULE dll = nullptr;
    PFN_CreateObject createObj = nullptr;
    PFN_GetNumberOfFormats getNumFormats = nullptr;
    PFN_GetHandlerProperty2 getHandlerProp = nullptr;
    std::vector<FormatHandler> formats;

    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<std::wstring, ArchiveSlot> pool;
    uint64_t nextUseSeq = 1;

    ~Impl() {
        EvictAll();
        if (dll) {
            FreeLibrary(dll);
            dll = nullptr;
        }
    }

    void LoadFormats() {
        formats.clear();
        if (!getNumFormats || !getHandlerProp) return;
        UINT32 count = 0;
        if (FAILED(getNumFormats(&count))) return;

        for (UINT32 i = 0; i < count; i++) {
            FormatHandler fh;
            {
                PropVariantGuard pv;
                if (SUCCEEDED(getHandlerProp(i, NArchive::NHandlerPropID::kName, &pv)) &&
                    pv.pv.vt == VT_BSTR && pv.pv.bstrVal) {
                    fh.name.assign(pv.pv.bstrVal, SysStringLen(pv.pv.bstrVal));
                }
            }
            {
                PropVariantGuard pv;
                if (SUCCEEDED(getHandlerProp(i, NArchive::NHandlerPropID::kClassID, &pv)) &&
                    pv.pv.vt == VT_BSTR && pv.pv.bstrVal && SysStringByteLen(pv.pv.bstrVal) == sizeof(GUID)) {
                    std::memcpy(&fh.clsid, pv.pv.bstrVal, sizeof(GUID));
                } else {
                    continue;
                }
            }
            {
                PropVariantGuard pv;
                if (SUCCEEDED(getHandlerProp(i, NArchive::NHandlerPropID::kExtension, &pv)) &&
                    pv.pv.vt == VT_BSTR && pv.pv.bstrVal) {
                    fh.exts = SplitSpaceTokensW(std::wstring_view(pv.pv.bstrVal, SysStringLen(pv.pv.bstrVal)));
                }
            }
            {
                PropVariantGuard pv;
                if (SUCCEEDED(getHandlerProp(i, NArchive::NHandlerPropID::kSignatureOffset, &pv)) &&
                    pv.pv.vt == VT_UI4) {
                    fh.sigOffset = pv.pv.ulVal;
                }
            }
            {
                PropVariantGuard pv;
                if (SUCCEEDED(getHandlerProp(i, NArchive::NHandlerPropID::kSignature, &pv)) &&
                    pv.pv.vt == VT_BSTR && pv.pv.bstrVal) {
                    UINT blen = SysStringByteLen(pv.pv.bstrVal);
                    if (blen > 0) {
                        const auto* p = (const uint8_t*)pv.pv.bstrVal;
                        fh.signatures.emplace_back(p, p + blen);
                    }
                }
            }
            {
                PropVariantGuard pv;
                if (SUCCEEDED(getHandlerProp(i, NArchive::NHandlerPropID::kMultiSignature, &pv)) &&
                    pv.pv.vt == VT_BSTR && pv.pv.bstrVal) {
                    UINT blen = SysStringByteLen(pv.pv.bstrVal);
                    const auto* p = (const uint8_t*)pv.pv.bstrVal;
                    size_t pos = 0;
                    while (pos < blen) {
                        uint8_t slen = p[pos++];
                        if (pos + slen > blen) break;
                        if (slen > 0) fh.signatures.emplace_back(p + pos, p + pos + slen);
                        pos += slen;
                    }
                }
            }
            formats.push_back(std::move(fh));
        }
    }

    std::vector<size_t> RankFormatCandidates(const std::wstring& path, const std::vector<uint8_t>& head) const {
        std::wstring ext = GetExtensionLowerW(path);
        if (!ext.empty() && ext[0] == L'.') ext.erase(ext.begin());
        ext = MapComicAliasExt(ext);

        std::vector<size_t> sigMatches;
        std::vector<size_t> extMatches;
        std::vector<bool> used(formats.size(), false);

        for (size_t i = 0; i < formats.size(); i++) {
            const auto& f = formats[i];
            for (const auto& sig : f.signatures) {
                if (f.sigOffset + sig.size() <= head.size() &&
                    std::memcmp(head.data() + f.sigOffset, sig.data(), sig.size()) == 0) {
                    sigMatches.push_back(i);
                    used[i] = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < formats.size(); i++) {
            if (used[i] || ext.empty()) continue;
            for (const auto& fe : formats[i].exts) {
                if (fe == ext) {
                    extMatches.push_back(i);
                    used[i] = true;
                    break;
                }
            }
        }
        sigMatches.insert(sigMatches.end(), extMatches.begin(), extMatches.end());
        return sigMatches;
    }

    IInArchive* OpenFreshArchive(const std::wstring& path, std::wstring& outFmtName, bool& outSolid, std::string& errOut) {
        std::vector<uint8_t> head;
        ReadFileHead(path, head, 512);
        auto cands = RankFormatCandidates(path, head);
        if (cands.empty()) {
            errOut = "No matching 7z.dll archive format handler";
            return nullptr;
        }

        for (size_t fi : cands) {
            const auto& fh = formats[fi];
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                errOut = "Failed to open archive file";
                return nullptr;
            }
            IInArchive* arc = nullptr;
            HRESULT hr = createObj(&fh.clsid, &IID_IInArchive, (void**)&arc);
            if (FAILED(hr) || !arc) {
                CloseHandle(h);
                continue;
            }
            auto* stream = new Win32InStream(h);
            const UInt64 maxCheck = 1024 * 1024;
            hr = arc->Open(stream, &maxCheck, nullptr);
            stream->Release();
            if (SUCCEEDED(hr)) {
                outFmtName = fh.name;
                outSolid = GetArcBoolProp(arc, kpidSolid, false);
                return arc;
            }
            arc->Close();
            arc->Release();
        }
        errOut = "7z.dll failed to open archive with all candidate handlers";
        return nullptr;
    }

    struct Lease {
        ArchiveKey key;
        IInArchive* arc = nullptr;
        bool isSolid = false;
        std::string formatName;
        size_t handleIdx = 0;
    };

    Lease AcquireHandle(const std::wstring& path, std::string& errOut) {
        Lease lease;
        if (!GetFileKey(path, lease.key)) {
            errOut = "Archive path not accessible";
            return lease;
        }

        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            auto& slot = pool[lease.key.canonicalPath];
            if (slot.evicting) {
                cv.wait(lock);
                continue;
            }
            if (!(slot.key == lease.key) && !slot.handles.empty()) {
                // File changed on disk: close idle handles once drained.
                if (slot.activeCheckouts > 0) {
                    cv.wait(lock);
                    continue;
                }
                for (auto& h : slot.handles) {
                    if (h.arc) { h.arc->Close(); h.arc->Release(); }
                }
                slot.handles.clear();
            }
            slot.key = lease.key;

            // Reuse idle handle if available.
            for (size_t i = 0; i < slot.handles.size(); i++) {
                if (!slot.handles[i].inUse) {
                    slot.handles[i].inUse = true;
                    slot.activeCheckouts++;
                    slot.lastUsedSeq = nextUseSeq++;
                    lease.arc = slot.handles[i].arc;
                    lease.isSolid = slot.isSolid;
                    lease.formatName = slot.formatName;
                    lease.handleIdx = i;
                    return lease;
                }
            }

            size_t maxHandles = slot.isSolid ? 1 : 4;
            if (!slot.handles.empty() && slot.handles.size() >= maxHandles) {
                cv.wait(lock);
                continue;
            }

            // Open a new handle outside the lock.
            lock.unlock();
            std::wstring fmtW;
            bool solid = false;
            IInArchive* fresh = OpenFreshArchive(path, fmtW, solid, errOut);
            lock.lock();
            if (!fresh) return lease;

            auto& slot2 = pool[lease.key.canonicalPath];
            if (slot2.evicting || (solid && !slot2.handles.empty())) {
                // Rare race: close extra solid handle and retry.
                lock.unlock();
                fresh->Close();
                fresh->Release();
                lock.lock();
                continue;
            }
            slot2.key = lease.key;
            slot2.isSolid = solid;
            slot2.formatName = WideToUtf8(fmtW);
            PooledHandle ph;
            ph.arc = fresh;
            ph.inUse = true;
            ph.isSolid = solid;
            ph.formatName = fmtW;
            size_t idx = slot2.handles.size();
            slot2.handles.push_back(std::move(ph));
            slot2.activeCheckouts++;
            slot2.lastUsedSeq = nextUseSeq++;

            lease.arc = fresh;
            lease.isSolid = solid;
            lease.formatName = slot2.formatName;
            lease.handleIdx = idx;
            return lease;
        }
    }

    void ReleaseHandle(const Lease& lease) {
        if (!lease.arc) return;
        std::vector<IInArchive*> toClose;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = pool.find(lease.key.canonicalPath);
            if (it == pool.end()) {
                toClose.push_back(lease.arc);
            } else {
                auto& slot = it->second;
                if (lease.handleIdx < slot.handles.size() && slot.handles[lease.handleIdx].arc == lease.arc) {
                    slot.handles[lease.handleIdx].inUse = false;
                }
                if (slot.activeCheckouts > 0) slot.activeCheckouts--;
                slot.lastUsedSeq = nextUseSeq++;

                // Enforce LRU cap on idle archive handles so rapid browsing never leaks hundreds of 7z handles/buffers.
                size_t idleCount = 0;
                for (const auto& [k, s] : pool) {
                    if (s.activeCheckouts == 0 && !s.evicting) idleCount++;
                }
                while (idleCount > kMaxIdleArchiveSlots) {
                    auto oldestIt = pool.end();
                    for (auto pit = pool.begin(); pit != pool.end(); ++pit) {
                        if (pit->second.activeCheckouts > 0 || pit->second.evicting) continue;
                        if (oldestIt == pool.end() || pit->second.lastUsedSeq < oldestIt->second.lastUsedSeq) {
                            oldestIt = pit;
                        }
                    }
                    if (oldestIt == pool.end()) break;
                    for (auto& h : oldestIt->second.handles) {
                        if (h.arc) toClose.push_back(h.arc);
                    }
                    pool.erase(oldestIt);
                    idleCount--;
                }
                cv.notify_all();
            }
        }
        for (auto* a : toClose) {
            a->Close();
            a->Release();
        }
    }

    void EvictOutsideFolder(const std::wstring& keepFolderPath) {
        std::wstring keepNorm = NormalizeArcPathForFolderMatch(keepFolderPath);
        std::vector<IInArchive*> toClose;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = pool.begin(); it != pool.end(); ) {
                if (it->second.activeCheckouts > 0 || it->second.evicting) {
                    ++it;
                    continue;
                }
                std::wstring parentNorm = ParentDirNormArc(NormalizeArcPathForFolderMatch(it->first));
                if (!IsSameOrAncestorArcFolder(parentNorm, keepNorm)) {
                    for (auto& h : it->second.handles) {
                        if (h.arc) toClose.push_back(h.arc);
                    }
                    it = pool.erase(it);
                } else {
                    ++it;
                }
            }
            cv.notify_all();
        }
        for (auto* a : toClose) {
            a->Close();
            a->Release();
        }
    }

    void EvictArchive(const std::wstring& path) {
        ArchiveKey key;
        std::wstring canon = GetFileKey(path, key) ? key.canonicalPath : path;
        std::vector<IInArchive*> toClose;
        {
            std::unique_lock<std::mutex> lock(mutex);
            auto it = pool.find(canon);
            if (it == pool.end()) return;
            it->second.evicting = true;
            while (it->second.activeCheckouts > 0) {
                cv.wait(lock);
                it = pool.find(canon);
                if (it == pool.end()) return;
            }
            for (auto& h : it->second.handles) {
                if (h.arc) toClose.push_back(h.arc);
            }
            pool.erase(it);
            cv.notify_all();
        }
        for (auto* a : toClose) {
            a->Close();
            a->Release();
        }
    }

    void EvictAll() {
        std::vector<IInArchive*> toClose;
        {
            std::unique_lock<std::mutex> lock(mutex);
            for (auto& [k, slot] : pool) {
                slot.evicting = true;
                for (auto& h : slot.handles) {
                    if (h.arc) toClose.push_back(h.arc);
                }
            }
            pool.clear();
            cv.notify_all();
        }
        for (auto* a : toClose) {
            a->Close();
            a->Release();
        }
    }
};

ArchiveEngine::ArchiveEngine() : impl_(std::make_unique<Impl>()) {}
ArchiveEngine::~ArchiveEngine() = default;

bool ArchiveEngine::Initialize(const std::wstring& exeDir, std::string& errOut) {
    if (impl_->dll) return true;
    const std::wstring candidates[] = {
        exeDir + L"\\7z.dll",
        L"C:\\Program Files\\7-Zip\\7z.dll"
    };
    for (const auto& c : candidates) {
        HMODULE m = LoadLibraryW(c.c_str());
        if (!m) continue;
        auto co = (PFN_CreateObject)GetProcAddress(m, "CreateObject");
        auto nf = (PFN_GetNumberOfFormats)GetProcAddress(m, "GetNumberOfFormats");
        auto hp = (PFN_GetHandlerProperty2)GetProcAddress(m, "GetHandlerProperty2");
        if (co && nf && hp) {
            impl_->dll = m;
            impl_->createObj = co;
            impl_->getNumFormats = nf;
            impl_->getHandlerProp = hp;
            impl_->LoadFormats();
            LogFmt(LogLevel::Info, "Loaded 7z.dll (%zu format handlers) from %s",
                   impl_->formats.size(), WideToUtf8(c).c_str());
            return true;
        }
        FreeLibrary(m);
    }
    errOut = "Could not load x64 7z.dll with required exports";
    return false;
}

bool ArchiveEngine::IsInitialized() const {
    return impl_->dll != nullptr;
}

ArchiveOpenResult ArchiveEngine::OpenAndIndex(const std::wstring& archivePath, bool allowExtensionless) {
    ArchiveOpenResult res;
    if (!IsInitialized()) {
        res.error = "ArchiveEngine not initialized";
        return res;
    }

    auto lease = impl_->AcquireHandle(archivePath, res.error);
    if (!lease.arc) return res;

    res.key = lease.key;
    res.formatName = lease.formatName;
    res.isSolidArchive = lease.isSolid;

    UInt32 numItems = 0;
    HRESULT hr = lease.arc->GetNumberOfItems(&numItems);
    if (FAILED(hr)) {
        res.error = "GetNumberOfItems failed";
        impl_->ReleaseHandle(lease);
        return res;
    }

    struct SortItem {
        ArchiveEntry entry;
        ArchiveSortKey sortKey;
    };
    std::vector<SortItem> items;
    items.reserve(numItems);

    for (UInt32 i = 0; i < numItems; i++) {
        bool isDir = GetBoolProp(lease.arc, i, kpidIsDir, false);
        uint64_t uSize = GetU64Prop(lease.arc, i, kpidSize, 0);
        std::wstring rawPath = GetStringProp(lease.arc, i, kpidPath);
        if (!ShouldIncludeArchiveEntryW(rawPath, uSize, isDir, allowExtensionless)) {
            continue;
        }

        std::wstring dir, file;
        SplitArchiveDirAndFile(rawPath, dir, file);
        std::wstring fDir = FoldJapaneseDakutenNFC(dir);
        std::wstring fFile = FoldJapaneseDakutenNFC(file);

        ArchiveEntry ae;
        ae.rawIndex = i;
        ae.rawFullPath = std::move(rawPath);
        ae.foldedDir = fDir;
        ae.foldedFile = fFile;
        ae.uncompressedSize = uSize;
        ae.packedSize = GetU64Prop(lease.arc, i, kpidPackSize, 0);
        ae.isSolid = GetBoolProp(lease.arc, i, kpidSolid, lease.isSolid);
        if (ae.isSolid) res.isSolidArchive = true;

        ArchiveSortKey sk;
        sk.dirSegs = SplitPathSegmentsW(fDir);
        sk.fileName = std::move(fFile);
        sk.rawIndex = i;
        items.push_back({ std::move(ae), std::move(sk) });
    }

    impl_->ReleaseHandle(lease);

    std::sort(items.begin(), items.end(), [](const SortItem& a, const SortItem& b) {
        return LessArchiveSortKey(a.sortKey, b.sortKey);
    });

    res.entries.reserve(items.size());
    for (auto& it : items) {
        res.entries.push_back(std::move(it.entry));
    }
    res.ok = true;
    return res;
}

bool ArchiveEngine::ExtractSingle(
    const std::wstring& archivePath,
    uint32_t rawIndex,
    std::vector<uint8_t>& outBytes,
    const ExtractOptions& opts,
    std::string& errOut)
{
    outBytes.clear();
    std::vector<uint32_t> one = { rawIndex };
    bool got = false;
    bool ok = ExtractBatch(archivePath, one, [&](uint32_t, std::vector<uint8_t>&& b) {
        outBytes = std::move(b);
        got = true;
    }, opts, errOut);
    return ok && got;
}

bool ArchiveEngine::ExtractBatch(
    const std::wstring& archivePath,
    const std::vector<uint32_t>& rawIndicesSorted,
    const EntryExtractedFn& onEntry,
    const ExtractOptions& opts,
    std::string& errOut)
{
    if (rawIndicesSorted.empty()) return true;
    if (!IsInitialized()) {
        errOut = "ArchiveEngine not initialized";
        return false;
    }

    std::vector<uint32_t> sorted = rawIndicesSorted;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

    auto lease = impl_->AcquireHandle(archivePath, errOut);
    if (!lease.arc) return false;

    auto* cb = new BatchExtractCallback(sorted, onEntry, opts);
    HRESULT hr = lease.arc->Extract(sorted.data(), (UInt32)sorted.size(), 0, cb);

    bool aborted = cb->WasAborted() || hr == E_ABORT;
    size_t okCount = cb->OkCount();
    size_t errCount = cb->ErrorCount();
    int lastOpRes = cb->LastOpRes();
    cb->Release();
    impl_->ReleaseHandle(lease);

    if (aborted) {
        errOut = "aborted";
        return false;
    }
    if (FAILED(hr)) {
        errOut = "7z.dll Extract failed (HRESULT)";
        return false;
    }
    if (okCount == 0 && errCount > 0) {
        errOut = "Extract operation failed (opRes=" + std::to_string(lastOpRes) + ")";
        return false;
    }
    return true;
}

void ArchiveEngine::EvictArchive(const std::wstring& archivePath) {
    impl_->EvictArchive(archivePath);
}

void ArchiveEngine::EvictOutsideFolder(const std::wstring& keepFolderPath) {
    impl_->EvictOutsideFolder(keepFolderPath);
}

void ArchiveEngine::EvictAll() {
    impl_->EvictAll();
}

} // namespace mm
