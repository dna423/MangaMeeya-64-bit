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

struct ComScope {
    bool shouldUninit = false;
    ComScope() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ComScope() {
        if (shouldUninit) CoUninitialize();
    }
};

std::string HrHex(HRESULT hr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%08lX", (unsigned long)hr);
    return buf;
}

bool CreateWebmReader(
    const uint8_t* data,
    size_t size,
    ComPtr<IStream>& outMemStream,
    ComPtr<IMFByteStream>& outByteStream,
    ComPtr<IMFSourceReader>& outReader,
    int& outW,
    int& outH,
    LONG& outDefaultStride,
    int& outDefaultDelayMs,
    std::string& errOut)
{
    outMemStream.Reset();
    outByteStream.Reset();
    outReader.Reset();
    outW = outH = 0;
    outDefaultStride = 0;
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

    ComPtr<IMFMediaType> reqType;
    MFCreateMediaType(reqType.GetAddressOf());
    if (!reqType) {
        errOut = "MFCreateMediaType failed";
        return false;
    }
    reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    reqType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = outReader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, reqType.Get());
    if (FAILED(hr)) {
        errOut = "WebM codec unavailable (install VP9 / Web Media Extensions) (" + HrHex(hr) + ")";
        return false;
    }

    ComPtr<IMFMediaType> curType;
    hr = outReader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, curType.GetAddressOf());
    if (FAILED(hr) || !curType) {
        errOut = "GetCurrentMediaType failed (" + HrHex(hr) + ")";
        return false;
    }

    UINT32 w = 0, h = 0;
    if (FAILED(MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) {
        errOut = "Invalid WebM frame size";
        return false;
    }
    outW = (int)w;
    outH = (int)h;

    UINT32 strideU = 0;
    if (SUCCEEDED(curType->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideU))) {
        outDefaultStride = (LONG)strideU;
    } else {
        outDefaultStride = (LONG)w * 4;
    }

    UINT32 fpsNum = 0, fpsDen = 0;
    if (SUCCEEDED(MFGetAttributeRatio(curType.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
        fpsNum > 0 && fpsDen > 0) {
        double ms = 1000.0 * (double)fpsDen / (double)fpsNum;
        outDefaultDelayMs = std::clamp((int)std::llround(ms), 10, 5000);
    }
    return true;
}

bool CopySampleToBgra(IMFSample* sample, int w, int h, LONG defaultStride, DecodedFrame& dst) {
    if (!sample || w <= 0 || h <= 0) return false;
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
        pitch = (defaultStride != 0) ? defaultStride : ((LONG)w * 4);
        DWORD absPitch = (DWORD)(pitch < 0 ? -pitch : pitch);
        if ((size_t)absPitch * (size_t)h > (size_t)curLen && (size_t)curLen >= rowBytes * (size_t)h) {
            pitch = (LONG)rowBytes;
        }
        if ((size_t)(pitch < 0 ? -pitch : pitch) * (size_t)h > (size_t)curLen) {
            buf->Unlock();
            return false;
        }
        scan0 = (pitch < 0) ? (raw + (size_t)(h - 1) * (size_t)(-pitch)) : raw;
    }

    for (int y = 0; y < h; y++) {
        const uint8_t* srcRow = scan0 + (ptrdiff_t)y * (ptrdiff_t)pitch;
        uint8_t* dstRow = dst.bgra.data() + (size_t)y * rowBytes;
        std::memcpy(dstRow, srcRow, rowBytes);
        // RGB32 leaves byte 3 undefined (often 0x00), which would vanish under straight-alpha blending!
        for (int x = 0; x < w; x++) dstRow[x * 4 + 3] = 255;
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
    ComScope com;
    ComPtr<IStream> memStream;
    ComPtr<IMFByteStream> byteStream;
    ComPtr<IMFSourceReader> reader;
    int w = 0, h = 0, defaultDelayMs = 33;
    LONG defaultStride = 0;

    if (!CreateWebmReader(data, size, memStream, byteStream, reader, w, h, defaultStride, defaultDelayMs, errOut)) {
        return false;
    }
    if (opts.maxDecodeEdge > 0 && (w > opts.maxDecodeEdge || h > opts.maxDecodeEdge)) {
        errOut = "WebM exceeds maxDecodeEdge";
        return false;
    }
    if (uint64_t(w) * uint64_t(h) > (64ULL * 1024 * 1024)) {
        errOut = "WebM dimensions out of safe bounds";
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
                UINT32 nw = 0, nh = 0, ns = 0;
                if (SUCCEEDED(MFGetAttributeSize(ct.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) && nw > 0 && nh > 0) {
                    w = (int)nw;
                    h = (int)nh;
                }
                if (SUCCEEDED(ct->GetUINT32(MF_MT_DEFAULT_STRIDE, &ns))) defaultStride = (LONG)ns;
            }
        }
        if (sample && CopySampleToBgra(sample.Get(), w, h, defaultStride, frame)) {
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
    int width = 0;
    int height = 0;
    LONG defaultStride = 0;
    int defaultDelayMs = 33;
    LONGLONG lastTs100ns = -1;

    bool RebuildReader(std::string& errOut) {
        lastTs100ns = -1;
        return CreateWebmReader(rawBytes->data(), rawBytes->size(),
                                memStream, byteStream, reader,
                                width, height, defaultStride, defaultDelayMs, errOut);
    }
};

WebmAnimStream::~WebmAnimStream() = default;

std::unique_ptr<WebmAnimStream> WebmAnimStream::Create(
    std::shared_ptr<const std::vector<uint8_t>> rawBytes,
    int& outW,
    int& outH,
    std::string& errOut)
{
    ComScope com;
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
    outW = st->impl_->width;
    outH = st->impl_->height;
    return st;
}

void WebmAnimStream::Reset() {
    ComScope com;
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
    ComScope com;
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
                UINT32 nw = 0, nh = 0, ns = 0;
                if (SUCCEEDED(MFGetAttributeSize(ct.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) && nw > 0 && nh > 0) {
                    impl_->width = (int)nw;
                    impl_->height = (int)nh;
                }
                if (SUCCEEDED(ct->GetUINT32(MF_MT_DEFAULT_STRIDE, &ns))) impl_->defaultStride = (LONG)ns;
            }
        }
        if (sample && CopySampleToBgra(sample.Get(), impl_->width, impl_->height, impl_->defaultStride, reusableFrame)) {
            int delayMs = impl_->defaultDelayMs;
            if (impl_->lastTs100ns >= 0 && ts > impl_->lastTs100ns) {
                delayMs = (int)std::clamp<LONGLONG>((ts - impl_->lastTs100ns) / 10000LL, 10LL, 2000LL);
            } else {
                LONGLONG dur = 0;
                if (SUCCEEDED(sample->GetSampleDuration(&dur)) && dur > 0) {
                    delayMs = (int)std::clamp<LONGLONG>(dur / 10000LL, 10LL, 2000LL);
                }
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
