#include "webm_decoder.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <objbase.h>
#include <propvarutil.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifndef _MSC_VER
extern "C" HRESULT STDAPICALLTYPE MFCreateMFByteStreamOnStream(IStream* pStream, IMFByteStream** ppByteStream);
#endif

using Microsoft::WRL::ComPtr;

namespace mm {

namespace {

// 1. One-time Media Foundation Runtime Initialization
std::mutex g_mfInitMtx;
bool g_mfStarted = false;

bool EnsureMfStarted() {
    std::lock_guard<std::mutex> lock(g_mfInitMtx);
    if (g_mfStarted) return true;
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (SUCCEEDED(hr)) {
        g_mfStarted = true;
        return true;
    }
    return false;
}

struct WorkerComScope {
    bool shouldUninit = false;
    WorkerComScope() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit = (hr == S_OK || hr == S_FALSE);
    }
    ~WorkerComScope() {
        if (shouldUninit) CoUninitialize();
    }
};

// On the main UI thread, wWinMain initializes STA COM once for process lifetime.
// Balance S_FALSE so repeated WebmAnimStream::Create calls do not leak COM init refcount.
void EnsureUiComInitialized() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (hr == S_FALSE) {
        CoUninitialize();
    }
}

std::string HrHex(HRESULT hr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%08lX", (unsigned long)hr);
    return buf;
}

struct WebmFormatInfo {
    int width = 0;      // Visible display width (after aperture crop)
    int height = 0;     // Visible display height (after aperture crop)
    int codedW = 0;     // Coded surface width (MF_MT_FRAME_SIZE)
    int codedH = 0;     // Coded surface height (plane offset for NV12/P010 UV plane)
    int cropX = 0;
    int cropY = 0;
    LONG defaultStride = 0;
    GUID subtype = MFVideoFormat_RGB32;
    bool bt709 = true;
    bool fullRange = false;
};

void ReadMediaTypeInfo(IMFMediaType* mt, WebmFormatInfo& fmt) {
    if (!mt) return;
    UINT32 w = 0, h = 0;
    if (SUCCEEDED(MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
        fmt.codedW = (int)w;
        fmt.codedH = (int)h;
        fmt.width = (int)w;
        fmt.height = (int)h;
        fmt.cropX = 0;
        fmt.cropY = 0;
    }
    MFVideoArea area{};
    bool hasArea = SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                         (UINT8*)&area, sizeof(area), nullptr)) ||
                   SUCCEEDED(mt->GetBlob(MF_MT_GEOMETRIC_APERTURE,
                                         (UINT8*)&area, sizeof(area), nullptr));
    if (hasArea && fmt.codedW > 0 && fmt.codedH > 0) {
        int ox = (int)area.OffsetX.value;
        int oy = (int)area.OffsetY.value;
        int aw = (int)area.Area.cx;
        int ah = (int)area.Area.cy;
        if (ox >= 0 && oy >= 0 && aw > 0 && ah > 0 &&
            ox + aw <= fmt.codedW && oy + ah <= fmt.codedH) {
            fmt.cropX = ox;
            fmt.cropY = oy;
            fmt.width = aw;
            fmt.height = ah;
        }
    }
    GUID sub{};
    if (SUCCEEDED(mt->GetGUID(MF_MT_SUBTYPE, &sub))) {
        fmt.subtype = sub;
    }
    UINT32 strideU = 0;
    if (SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideU))) {
        fmt.defaultStride = (LONG)strideU;
    } else {
        fmt.defaultStride = 0;
    }
    UINT32 mat = 0;
    if (SUCCEEDED(mt->GetUINT32(MF_MT_YUV_MATRIX, &mat)) && mat != 0) {
        fmt.bt709 = (mat != MFVideoTransferMatrix_BT601);
    } else {
        fmt.bt709 = (fmt.width >= 1280 || fmt.height >= 720);
    }
    UINT32 rng = 0;
    if (SUCCEEDED(mt->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &rng))) {
        fmt.fullRange = (rng == MFNominalRange_0_255);
    } else {
        fmt.fullRange = false;
    }
}

bool ValidateWebmDims(const WebmFormatInfo& fmt, int maxDecodeEdge, std::string& errOut) {
    if (fmt.width <= 0 || fmt.height <= 0 || fmt.codedW <= 0 || fmt.codedH <= 0) {
        errOut = "Invalid WebM frame size";
        return false;
    }
    if (fmt.cropX < 0 || fmt.cropY < 0 ||
        fmt.cropX + fmt.width > fmt.codedW ||
        fmt.cropY + fmt.height > fmt.codedH) {
        errOut = "Invalid WebM display aperture";
        return false;
    }
    if (maxDecodeEdge > 0 && (fmt.width > maxDecodeEdge || fmt.height > maxDecodeEdge)) {
        errOut = "WebM exceeds maxDecodeEdge";
        return false;
    }
    if (uint64_t(fmt.codedW) * uint64_t(fmt.codedH) > (64ULL * 1024 * 1024) ||
        uint64_t(fmt.width) * uint64_t(fmt.height) > (64ULL * 1024 * 1024)) {
        errOut = "WebM dimensions out of safe bounds";
        return false;
    }
    return true;
}

inline uint8_t ClampByte(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

struct YuvCoeffs {
    int yScale, cRV, cGU, cGV, cBU;
};

YuvCoeffs GetYuvCoeffs(bool bt709, bool fullRange) {
    if (!fullRange) {
        if (bt709) return { 1192, 1836, 218, 546, 2163 };
        return { 1192, 1634, 401, 832, 2066 };
    }
    if (bt709) return { 1024, 1613, 192, 479, 1900 };
    return { 1024, 1436, 352, 731, 1815 };
}

void ConvertP010ToBgra(const uint8_t* scan0, LONG pitch, const WebmFormatInfo& fmt, uint8_t* dstBgra) {
    const int w = fmt.width;
    const int h = fmt.height;
    const int cx = fmt.cropX;
    const int cy = fmt.cropY;
    const ptrdiff_t rowPitch = (ptrdiff_t)pitch;
    const uint8_t* uvBase = scan0 + rowPitch * (ptrdiff_t)fmt.codedH;
    const YuvCoeffs c = GetYuvCoeffs(fmt.bt709, fmt.fullRange);
    const int yOff = fmt.fullRange ? 0 : 64;
    for (int y = 0; y < h; y++) {
        const int sy = y + cy;
        const uint16_t* yRow = (const uint16_t*)(scan0 + (ptrdiff_t)sy * rowPitch);
        const uint16_t* uvRow = (const uint16_t*)(uvBase + (ptrdiff_t)(sy >> 1) * rowPitch);
        uint8_t* out = dstBgra + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
            const int sx = x + cx;
            const int uvIdx = (sx & ~1);
            const int yy = ((int)(yRow[sx] >> 6) - yOff) * c.yScale;
            const int cb = (int)(uvRow[uvIdx] >> 6) - 512;
            const int cr = (int)(uvRow[uvIdx + 1] >> 6) - 512;
            out[x * 4 + 0] = ClampByte((yy + c.cBU * cb + 2048) >> 12);
            out[x * 4 + 1] = ClampByte((yy - c.cGU * cb - c.cGV * cr + 2048) >> 12);
            out[x * 4 + 2] = ClampByte((yy + c.cRV * cr + 2048) >> 12);
            out[x * 4 + 3] = 255;
        }
    }
}

void ConvertNv12ToBgra(const uint8_t* scan0, LONG pitch, const WebmFormatInfo& fmt, uint8_t* dstBgra) {
    const int w = fmt.width;
    const int h = fmt.height;
    const int cx = fmt.cropX;
    const int cy = fmt.cropY;
    const ptrdiff_t rowPitch = (ptrdiff_t)pitch;
    const uint8_t* uvBase = scan0 + rowPitch * (ptrdiff_t)fmt.codedH;
    const YuvCoeffs c = GetYuvCoeffs(fmt.bt709, fmt.fullRange);
    const int yOff = fmt.fullRange ? 0 : 16;
    for (int y = 0; y < h; y++) {
        const int sy = y + cy;
        const uint8_t* yRow = scan0 + (ptrdiff_t)sy * rowPitch;
        const uint8_t* uvRow = uvBase + (ptrdiff_t)(sy >> 1) * rowPitch;
        uint8_t* out = dstBgra + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
            const int sx = x + cx;
            const int uvIdx = (sx & ~1);
            const int yy = ((int)yRow[sx] - yOff) * c.yScale;
            const int cb = (int)uvRow[uvIdx] - 128;
            const int cr = (int)uvRow[uvIdx + 1] - 128;
            out[x * 4 + 0] = ClampByte((yy + c.cBU * cb + 512) >> 10);
            out[x * 4 + 1] = ClampByte((yy - c.cGU * cb - c.cGV * cr + 512) >> 10);
            out[x * 4 + 2] = ClampByte((yy + c.cRV * cr + 512) >> 10);
            out[x * 4 + 3] = 255;
        }
    }
}

bool CreateWebmReader(
    const uint8_t* data,
    size_t size,
    ComPtr<IStream>& outMemStream,
    ComPtr<IMFByteStream>& outByteStream,
    ComPtr<IMFSourceReader>& outReader,
    WebmFormatInfo& outFmt,
    int& outDefaultDelayMs,
    std::string& errOut)
{
    outMemStream.Reset();
    outByteStream.Reset();
    outReader.Reset();
    outFmt = WebmFormatInfo{};
    outDefaultDelayMs = 33;

    if (!data || size == 0 || size > (size_t)UINT_MAX) {
        errOut = "Invalid WebM buffer size";
        return false;
    }
    if (!EnsureMfStarted()) {
        errOut = "MFStartup failed";
        return false;
    }

    IStream* rawStream = SHCreateMemStream(data, (UINT)size);
    if (!rawStream) {
        errOut = "SHCreateMemStream failed";
        return false;
    }
    outMemStream.Attach(rawStream);

    HRESULT hr = MFCreateMFByteStreamOnStream(outMemStream.Get(), outByteStream.GetAddressOf());
    if (FAILED(hr) || !outByteStream) {
        errOut = "MFCreateMFByteStreamOnStream failed (" + HrHex(hr) + ")";
        return false;
    }

    // Hint container MIME type if attributes are available so MF picks the WebM source cleanly.
    ComPtr<IMFAttributes> bsAttrs;
    if (SUCCEEDED(outByteStream.As(&bsAttrs)) && bsAttrs) {
        bsAttrs->SetString(MF_BYTESTREAM_CONTENT_TYPE, L"video/webm");
    }

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(attrs.GetAddressOf(), 2);
    if (attrs) {
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }

    hr = MFCreateSourceReaderFromByteStream(outByteStream.Get(), attrs.Get(), outReader.GetAddressOf());
    if (FAILED(hr) || !outReader) {
        errOut = "WebM unsupported or missing VP8/VP9/AV1 codec (" + HrHex(hr) + ")";
        return false;
    }

    // Explicitly deselect audio and all non-video streams (silent GIF-like playback).
    outReader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = outReader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) {
        errOut = "WebM contains no selectable video stream (" + HrHex(hr) + ")";
        return false;
    }

    // Prefer RGB32 for 8-bit streams, but fall back to NV12 / P010 if the decoder rejects RGB32 upfront (e.g. 10-bit VP9/AV1).
    const GUID reqSubtypes[3] = { MFVideoFormat_RGB32, MFVideoFormat_NV12, MFVideoFormat_P010 };
    HRESULT lastHr = E_FAIL;
    bool setOk = false;
    for (const GUID& sub : reqSubtypes) {
        ComPtr<IMFMediaType> reqType;
        MFCreateMediaType(reqType.GetAddressOf());
        if (!reqType) {
            errOut = "MFCreateMediaType failed";
            return false;
        }
        reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        reqType->SetGUID(MF_MT_SUBTYPE, sub);
        lastHr = outReader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, reqType.Get());
        if (SUCCEEDED(lastHr)) {
            setOk = true;
            break;
        }
    }
    if (!setOk) {
        errOut = "WebM codec unavailable (install VP9 / Web Media Extensions) (" + HrHex(lastHr) + ")";
        return false;
    }

    ComPtr<IMFMediaType> curType;
    hr = outReader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, curType.GetAddressOf());
    if (FAILED(hr) || !curType) {
        errOut = "GetCurrentMediaType failed (" + HrHex(hr) + ")";
        return false;
    }

    ReadMediaTypeInfo(curType.Get(), outFmt);
    if (outFmt.width <= 0 || outFmt.height <= 0) {
        errOut = "Invalid WebM frame size";
        return false;
    }

    UINT32 fpsNum = 0, fpsDen = 0;
    if (SUCCEEDED(MFGetAttributeRatio(curType.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
        fpsNum > 0 && fpsDen > 0) {
        double ms = 1000.0 * (double)fpsDen / (double)fpsNum;
        outDefaultDelayMs = std::clamp((int)std::llround(ms), 10, 5000);
    }
    return true;
}

bool CopySampleToBgra(IMFSample* sample, const WebmFormatInfo& fmt, DecodedFrame& dst) {
    const int w = fmt.width;
    const int h = fmt.height;
    if (!sample || w <= 0 || h <= 0 || fmt.codedW <= 0 || fmt.codedH <= 0) return false;
    if (fmt.cropX < 0 || fmt.cropY < 0 || fmt.cropX + w > fmt.codedW || fmt.cropY + h > fmt.codedH) return false;
    const bool isRgb32 = IsEqualGUID(fmt.subtype, MFVideoFormat_RGB32) ||
                         IsEqualGUID(fmt.subtype, MFVideoFormat_ARGB32);
    const bool isP010 = IsEqualGUID(fmt.subtype, MFVideoFormat_P010);
    const bool isNv12 = IsEqualGUID(fmt.subtype, MFVideoFormat_NV12);
    if (!isRgb32 && !isP010 && !isNv12) return false;

    const size_t minRow = isRgb32
        ? (size_t)(fmt.cropX + w) * 4
        : (size_t)(((fmt.cropX + w) + 1) & ~1) * (isP010 ? 2u : 1u);
    const size_t totalRows = isRgb32
        ? (size_t)(fmt.cropY + h)
        : ((size_t)fmt.codedH + (size_t)((fmt.cropY + h + 1) / 2));

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(buf.GetAddressOf())) || !buf) return false;

    dst.width = w;
    dst.height = h;
    dst.stride = w * 4;
    size_t rowBytes = (size_t)dst.stride;
    dst.bgra.resize(rowBytes * (size_t)h);

    ComPtr<IMF2DBuffer> buf2d;
    BYTE* scan0 = nullptr;
    LONG pitch = 0;
    bool locked2d = false;
    bool locked1d = false;
    if (SUCCEEDED(buf.As(&buf2d)) && buf2d && SUCCEEDED(buf2d->Lock2D(&scan0, &pitch)) && scan0) {
        locked2d = true;
    } else {
        BYTE* raw = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (FAILED(buf->Lock(&raw, &maxLen, &curLen)) || !raw) return false;
        locked1d = true;
        const size_t defaultRow = isRgb32
            ? (size_t)fmt.codedW * 4
            : (size_t)((fmt.codedW + 1) & ~1) * (isP010 ? 2u : 1u);
        pitch = (fmt.defaultStride != 0) ? fmt.defaultStride : (LONG)defaultRow;
        const bool bottomUp = (isRgb32 && pitch < 0);
        const size_t reqRows = bottomUp ? (size_t)fmt.codedH : totalRows;
        const int64_t pitch64 = (int64_t)pitch;
        size_t absPitch = (size_t)(pitch64 < 0 ? -pitch64 : pitch64);
        if (absPitch < minRow || absPitch * reqRows > (size_t)curLen) {
            if (defaultRow >= minRow && defaultRow * reqRows <= (size_t)curLen) {
                pitch = bottomUp ? -(LONG)defaultRow : (LONG)defaultRow;
            } else if (minRow * reqRows <= (size_t)curLen) {
                pitch = bottomUp ? -(LONG)minRow : (LONG)minRow;
            } else {
                buf->Unlock();
                return false;
            }
        }
        const int64_t finalPitch64 = (int64_t)pitch;
        const size_t finalAbsPitch = (size_t)(finalPitch64 < 0 ? -finalPitch64 : finalPitch64);
        scan0 = bottomUp ? (raw + (size_t)(fmt.codedH - 1) * finalAbsPitch) : raw;
    }

    if (isRgb32) {
        const int64_t p64 = (int64_t)pitch;
        const size_t absPitch = (size_t)(p64 < 0 ? -p64 : p64);
        if (absPitch < minRow) {
            if (locked2d) buf2d->Unlock2D();
            else if (locked1d) buf->Unlock();
            return false;
        }
        const size_t xOffBytes = (size_t)fmt.cropX * 4;
        for (int y = 0; y < h; y++) {
            const uint8_t* srcRow = scan0 + (ptrdiff_t)(y + fmt.cropY) * (ptrdiff_t)pitch + xOffBytes;
            uint8_t* dstRow = dst.bgra.data() + (size_t)y * rowBytes;
            std::memcpy(dstRow, srcRow, rowBytes);
            // RGB32 leaves byte 3 undefined (often 0x00), which would vanish under straight-alpha blending!
            for (int x = 0; x < w; x++) dstRow[x * 4 + 3] = 255;
        }
    } else if (isP010) {
        if (pitch < (LONG)minRow) {
            if (locked2d) buf2d->Unlock2D();
            else if (locked1d) buf->Unlock();
            return false;
        }
        ConvertP010ToBgra(scan0, pitch, fmt, dst.bgra.data());
    } else {
        if (pitch < (LONG)minRow) {
            if (locked2d) buf2d->Unlock2D();
            else if (locked1d) buf->Unlock();
            return false;
        }
        ConvertNv12ToBgra(scan0, pitch, fmt, dst.bgra.data());
    }

    if (locked2d) buf2d->Unlock2D();
    else if (locked1d) buf->Unlock();
    return true;
}

} // namespace

// 2. First-Frame Decode (Thumbnail + ImageView Initial Frame + Compressed Bytes Attachment)
bool DecodeWebmFirstFrame(
    const uint8_t* data,
    size_t size,
    const DecodeOptions& opts,
    DecodedImage& out,
    std::string& errOut)
{
    WorkerComScope com;
    ComPtr<IStream> memStream;
    ComPtr<IMFByteStream> byteStream;
    ComPtr<IMFSourceReader> reader;
    WebmFormatInfo fmt;
    int defaultDelayMs = 33;

    if (!CreateWebmReader(data, size, memStream, byteStream, reader, fmt, defaultDelayMs, errOut)) {
        return false;
    }
    if (!ValidateWebmDims(fmt, opts.maxDecodeEdge, errOut)) {
        return false;
    }

    DecodedFrame frame;
    bool gotFrame = false;
    for (int tries = 0; tries < 16; tries++) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                        &streamIdx, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) {
            errOut = "WebM ReadSample failed (" + HrHex(hr) + ")";
            return false;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            ComPtr<IMFMediaType> ct;
            if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, ct.GetAddressOf())) && ct) {
                ReadMediaTypeInfo(ct.Get(), fmt);
                if (!ValidateWebmDims(fmt, opts.maxDecodeEdge, errOut)) {
                    return false;
                }
            }
        }
        if (sample && CopySampleToBgra(sample.Get(), fmt, frame)) {
            frame.delayMs = defaultDelayMs;
            gotFrame = true;
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }

    if (!gotFrame) {
        if (errOut.empty()) errOut = "WebM yielded 0 decodable video frames";
        return false;
    }

    if (!opts.firstFrameOnly) {
        frame.animWebmBytes = std::make_shared<std::vector<uint8_t>>(data, data + size);
    }
    out.frames.push_back(std::move(frame));
    return true;
}

// 3. Streaming Silent WebM Playback (on-demand frame stepping, ~1 frame in RAM)
struct WebmAnimStream::Impl {
    std::shared_ptr<const std::vector<uint8_t>> rawBytes;
    ComPtr<IStream> memStream;
    ComPtr<IMFByteStream> byteStream;
    ComPtr<IMFSourceReader> reader;
    WebmFormatInfo fmt;
    int defaultDelayMs = 33;
    LONGLONG lastTs100ns = -1;

    bool RebuildReader(std::string& errOut) {
        lastTs100ns = -1;
        if (!CreateWebmReader(rawBytes->data(), rawBytes->size(),
                              memStream, byteStream, reader,
                              fmt, defaultDelayMs, errOut)) {
            return false;
        }
        return ValidateWebmDims(fmt, 16384, errOut);
    }
};

WebmAnimStream::~WebmAnimStream() = default;

std::unique_ptr<WebmAnimStream> WebmAnimStream::Create(
    std::shared_ptr<const std::vector<uint8_t>> rawBytes,
    int& outW,
    int& outH,
    std::string& errOut)
{
    EnsureUiComInitialized();
    outW = outH = 0;
    if (!rawBytes || rawBytes->empty()) {
        errOut = "empty WebM buffer";
        return nullptr;
    }
    auto st = std::unique_ptr<WebmAnimStream>(new WebmAnimStream());
    st->impl_ = std::make_unique<Impl>();
    st->impl_->rawBytes = std::move(rawBytes);
    if (!st->impl_->RebuildReader(errOut)) {
        return nullptr;
    }
    outW = st->impl_->fmt.width;
    outH = st->impl_->fmt.height;
    return st;
}

void WebmAnimStream::Reset() {
    if (!impl_ || !impl_->reader) return;
    PROPVARIANT pos{};
    PropVariantInit(&pos);
    pos.vt = VT_I8;
    pos.hVal.QuadPart = 0;
    HRESULT hr = impl_->reader->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);
    impl_->lastTs100ns = -1;
    if (FAILED(hr)) {
        std::string ignored;
        impl_->RebuildReader(ignored);
    }
}

bool WebmAnimStream::NextFrame(DecodedFrame& reusableFrame, int& outDelayMs) {
    if (!impl_ || !impl_->reader) return false;
    outDelayMs = impl_->defaultDelayMs;

    bool rewoundOnce = false;
    for (int tries = 0; tries < 24; tries++) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = impl_->reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                               &streamIdx, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) {
            if (rewoundOnce) return false;
            rewoundOnce = true;
            std::string ignored;
            if (!impl_->RebuildReader(ignored)) return false;
            continue;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            ComPtr<IMFMediaType> ct;
            if (SUCCEEDED(impl_->reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, ct.GetAddressOf())) && ct) {
                ReadMediaTypeInfo(ct.Get(), impl_->fmt);
                std::string dimErr;
                if (!ValidateWebmDims(impl_->fmt, 16384, dimErr)) {
                    return false;
                }
            }
        }
        if (sample && CopySampleToBgra(sample.Get(), impl_->fmt, reusableFrame)) {
            int delayMs = impl_->defaultDelayMs;
            LONGLONG dur = 0;
            if (SUCCEEDED(sample->GetSampleDuration(&dur)) && dur > 0) {
                delayMs = (int)std::clamp<LONGLONG>(dur / 10000LL, 10LL, 2000LL);
            } else if (impl_->lastTs100ns >= 0 && ts > impl_->lastTs100ns) {
                delayMs = (int)std::clamp<LONGLONG>((ts - impl_->lastTs100ns) / 10000LL, 10LL, 2000LL);
            }
            impl_->lastTs100ns = ts;
            outDelayMs = delayMs;
            reusableFrame.delayMs = delayMs;
            return true;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (rewoundOnce) return false;
            rewoundOnce = true;
            Reset();
        }
    }
    return false;
}

} // namespace mm
