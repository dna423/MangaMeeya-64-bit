#include "renderer_d3d11.h"
#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "lanczos3_dxbc.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

namespace mm {

// 1. Constants & Shader CB Layouts
namespace {

constexpr int kMinHaloPx = 16;
constexpr int kMaxHaloPx = 512;
constexpr int kSrcCoreMaxPx = 3968;
constexpr int kDstTileMaxPx = 4096;

struct QuadCB {
    float ndcRect[4];    // x0, y0, x1, y1
    float uvRect[4];     // u0, v0, u1, v1
    float quadParams[4]; // x = quarter-turns CW (0..3)
};

struct ResampleCB {
    int32_t srcSize[2];
    int32_t dstSize[2];
    float srcOrigin[2];
    float srcStep[2];
    float radius[2];
    float invKernelScale[2];
    int32_t linearLightIn;
    int32_t linearLightOut;
    float antiRinging;
    int32_t premulIn;
};

static_assert(sizeof(QuadCB) % 16 == 0, "QuadCB must be 16-byte aligned");
static_assert(sizeof(ResampleCB) % 16 == 0, "ResampleCB must be 16-byte aligned");

int FloorDiv(int a, int b) {
    int q = a / b;
    int r = a % b;
    if (r != 0 && a < 0) q--;
    return q;
}

int CeilDiv(int a, int b) {
    return -FloorDiv(-a, b);
}

struct TileKey {
    uint64_t pageKey = 0;
    int dstW = 0;
    int dstH = 0;
    int tileIndex = 0;
    bool linearLight = true;
    int antiRingingMilli = 1000;

    bool operator==(const TileKey& o) const {
        return pageKey == o.pageKey && dstW == o.dstW && dstH == o.dstH &&
               tileIndex == o.tileIndex && linearLight == o.linearLight &&
               antiRingingMilli == o.antiRingingMilli;
    }
};

struct TileKeyHash {
    size_t operator()(const TileKey& k) const {
        size_t h = std::hash<uint64_t>{}(k.pageKey);
        auto mix = [&](size_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
        mix((size_t)k.dstW);
        mix((size_t)k.dstH);
        mix((size_t)k.tileIndex);
        mix((size_t)(k.linearLight ? 1 : 0));
        mix((size_t)k.antiRingingMilli);
        return h;
    }
};

struct CachedTile {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    int dstY0 = 0;
    int dstW = 0;
    int dstH = 0;
    size_t vramBytes = 0;
    uint64_t lastUsedFrame = 0;
    bool hadTopNeighbor = false;
    bool hadBotNeighbor = false;
};

struct TileSlicePlan {
    int tileIndex = 0;
    int dstY0 = 0;
    int dstH = 0;
};

std::vector<TileSlicePlan> PlanVerticalTiles(int srcW, int srcH, int dstW, int dstH) {
    std::vector<TileSlicePlan> out;
    if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return out;
    double srcStepY = (double)srcH / (double)dstH;
    int maxDstTileH = std::max(1, std::min(kDstTileMaxPx, (int)std::floor((double)kSrcCoreMaxPx / std::max(0.01, srcStepY))));
    int idx = 0;
    for (int y = 0; y < dstH; y += maxDstTileH, idx++) {
        int h = std::min(maxDstTileH, dstH - y);
        out.push_back({ idx, y, h });
    }
    return out;
}

void CopyPaddedTileRows(
    const DecodedFrame& src,
    const DecodedFrame* prevNeighbor,
    const DecodedFrame* nextNeighbor,
    int rawSrcY0,
    int rawSrcY1,
    std::vector<uint8_t>& outBuf)
{
    int w = src.width;
    int h = rawSrcY1 - rawSrcY0;
    size_t rowBytes = (size_t)w * 4u;
    outBuf.resize(rowBytes * (size_t)h);

    bool usePrev = (prevNeighbor && prevNeighbor->width == w && prevNeighbor->height > 0 && !prevNeighbor->bgra.empty());
    bool useNext = (nextNeighbor && nextNeighbor->width == w && nextNeighbor->height > 0 && !nextNeighbor->bgra.empty());

    for (int dy = 0; dy < h; dy++) {
        int gy = rawSrcY0 + dy;
        uint8_t* dstRow = outBuf.data() + (size_t)dy * rowBytes;
        const uint8_t* srcRow = nullptr;

        if (gy < 0) {
            if (usePrev) {
                int py = std::clamp(prevNeighbor->height + gy, 0, prevNeighbor->height - 1);
                srcRow = prevNeighbor->bgra.data() + (size_t)py * (size_t)prevNeighbor->stride;
            } else {
                srcRow = src.bgra.data(); // Fallback edge clamp only when no neighbor exists
            }
        } else if (gy >= src.height) {
            if (useNext) {
                int ny = std::clamp(gy - src.height, 0, nextNeighbor->height - 1);
                srcRow = nextNeighbor->bgra.data() + (size_t)ny * (size_t)nextNeighbor->stride;
            } else {
                srcRow = src.bgra.data() + (size_t)(src.height - 1) * (size_t)src.stride;
            }
        } else {
            srcRow = src.bgra.data() + (size_t)gy * (size_t)src.stride;
        }
        std::memcpy(dstRow, srcRow, rowBytes);
    }
}

bool IsDeviceLostHr(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

} // namespace

// 2. Renderer Implementation
struct RendererD3D11::Impl {
    HWND hwnd = nullptr;
    bool headless = false;
    bool usingWarp = false;
    int vpW = 0;
    int vpH = 0;
    uint64_t frameCounter = 0;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID3D11RenderTargetView> backBufferRtv;

    ComPtr<ID3D11VertexShader> vsFullscreen;
    ComPtr<ID3D11VertexShader> vsQuad;
    ComPtr<ID3D11PixelShader> psBlitPoint;
    ComPtr<ID3D11PixelShader> psBlitBilinear;
    ComPtr<ID3D11PixelShader> psBox2x;
    ComPtr<ID3D11PixelShader> psLanczosH;
    ComPtr<ID3D11PixelShader> psLanczosV;

    ComPtr<ID3D11SamplerState> sampPoint;
    ComPtr<ID3D11SamplerState> sampLinear;
    ComPtr<ID3D11Buffer> quadCb;
    ComPtr<ID3D11Buffer> resampleCb;
    ComPtr<ID3D11RasterizerState> rsNoCull;
    ComPtr<ID3D11BlendState> bsOpaque;
    ComPtr<ID3D11BlendState> bsAlpha;

    // Reusable GPU tile + staging/intermediate slots for looping GIF/WebP/AVIF/WebM playback (0 allocs/frame!)
    static constexpr int kMaxAnimSlots = 8;
    struct AnimTileSlot {
        ComPtr<ID3D11Texture2D> srcTex;
        ComPtr<ID3D11ShaderResourceView> srcSrv;
        int srcW = 0;
        int srcH = 0;
        ComPtr<ID3D11Texture2D> midTex;
        ComPtr<ID3D11ShaderResourceView> midSrv;
        ComPtr<ID3D11RenderTargetView> midRtv;
        int midW = 0;
        int midH = 0;
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11RenderTargetView> rtv;
        uint64_t pageKey = 0;
        int cachedIdx = -1;
        int cachedW = 0;
        int cachedH = 0;
        bool cachedLinear = true;
        int cachedArMilli = 1000;
        void Reset() {
            srcSrv.Reset();
            srcTex.Reset();
            srcW = srcH = 0;
            midRtv.Reset();
            midSrv.Reset();
            midTex.Reset();
            midW = midH = 0;
            rtv.Reset();
            srv.Reset();
            tex.Reset();
            pageKey = 0;
            cachedIdx = -1;
            cachedW = 0;
            cachedH = 0;
        }
    };
    AnimTileSlot animSlots[kMaxAnimSlots];

    // D2D1 / DirectWrite interop for OSD status text, ThumbNail4 labels & MinGW ABI smoke test
    ComPtr<ID2D1Factory> d2dFactory;
    ComPtr<IDWriteFactory> dwriteFactory;
    ComPtr<IDWriteTextFormat> osdFormat;
    int osdFormatFontPx = 0;
    ComPtr<IDWriteTextLayout> cachedOsdLayout;
    std::wstring cachedOsdText;
    int cachedOsdFontPx = 0;
    float cachedOsdMaxW = 0.0f;
    float cachedOsdBoxW = 0.0f;
    float cachedOsdBoxH = 0.0f;
    ComPtr<IDWriteTextFormat> thumbFormat;
    ComPtr<IDWriteTextFormat> badgeFormat;
    ComPtr<IDWriteInlineObject> thumbTrimSign;
    ComPtr<ID2D1RenderTarget> d2dRt;
    ComPtr<ID2D1SolidColorBrush> d2dBgBrush;
    ComPtr<ID2D1SolidColorBrush> d2dFgBrush;
    ComPtr<ID2D1SolidColorBrush> d2dCardBrush;
    ComPtr<ID2D1SolidColorBrush> d2dLabelBgBrush;
    ComPtr<ID2D1SolidColorBrush> d2dSelBrush;
    ComPtr<ID2D1SolidColorBrush> d2dLastVisitedBrush;
    ComPtr<ID2D1SolidColorBrush> d2dFolderTabBrush;
    ComPtr<ID2D1SolidColorBrush> d2dFolderBodyBrush;
    ComPtr<ID2D1SolidColorBrush> d2dFolderStrokeBrush;
    ComPtr<ID2D1SolidColorBrush> d2dBorderBrush;
    ComPtr<ID2D1SolidColorBrush> d2dBadgeZipBrush;
    ComPtr<ID2D1SolidColorBrush> d2dBadgeDirBrush;
    ComPtr<ID2D1SolidColorBrush> d2dMutedBrush;
    ComPtr<ID2D1SolidColorBrush> d2dScrubBgBrush;
    ComPtr<ID2D1SolidColorBrush> d2dScrubTrackBrush;
    ComPtr<ID2D1SolidColorBrush> d2dScrubFillBrush;
    ComPtr<ID2D1SolidColorBrush> d2dScrubHoverBrush;
    ComPtr<ID2D1SolidColorBrush> d2dScrubDividerBrush;
    ComPtr<ID2D1SolidColorBrush> d2dSearchBgBrush;
    ComPtr<ID2D1SolidColorBrush> d2dSearchInputBgBrush;
    ComPtr<ID2D1SolidColorBrush> d2dLensBgBrush;
    ComPtr<ID2D1SolidColorBrush> d2dLensBorderBrush;
    ComPtr<ID2D1Bitmap> lensBmp;
    ComPtr<ID2D1Layer> lensLayer;
    int lensBmpW = 0;
    int lensBmpH = 0;
    std::vector<uint8_t> lensCropBuf;
    ComPtr<IDWriteTextFormat> scrubFormat;
    float dpiScale = 1.0f;
    float formatsDpiScale = 0.0f;
    ScrubBarState scrubState;
    ZoomLensState lensState;
    bool thumbSbHover = false;
    bool thumbSbDrag = false;
    ThumbSearchBarState thumbSearchState;
    bool imgSbVisible = false;
    float imgSbTotalH = 0.0f;
    double imgSbScrollY = 0.0;
    bool imgSbHover = false;
    bool imgSbDrag = false;
    D2DAbiStatus d2dStatus;

    struct CachedThumbTex {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        int w = 0, h = 0;
        size_t vramBytes = 0;
        uint64_t lastUsedFrame = 0;
    };
    std::unordered_map<uint64_t, CachedThumbTex> thumbTexCache;
    size_t thumbVramUsedBytes = 0;
    static constexpr size_t kThumbVramBudget = 64ULL * 1024 * 1024;

    std::unordered_map<TileKey, CachedTile, TileKeyHash> tileCache;
    size_t vramUsedBytes = 0;
    uint32_t lastSampleCenterRgb = 0;
    uint32_t lastSampleCornerRgb = 0;
    bool captureBackBufferSample = false;
    UINT nextPresentSyncInterval = 1;
    bool firstPageUploadLogged = false;
    bool logFirstUploadProf = false;

    void ClearTileCache() {
        tileCache.clear();
        vramUsedBytes = 0;
    }

    void ClearThumbCache() {
        thumbTexCache.clear();
        thumbVramUsedBytes = 0;
    }

    void ReleaseBackBuffer() {
        d2dBgBrush.Reset();
        d2dFgBrush.Reset();
        d2dCardBrush.Reset();
        d2dLabelBgBrush.Reset();
        d2dSelBrush.Reset();
        d2dLastVisitedBrush.Reset();
        d2dFolderTabBrush.Reset();
        d2dFolderBodyBrush.Reset();
        d2dFolderStrokeBrush.Reset();
        d2dBorderBrush.Reset();
        d2dBadgeZipBrush.Reset();
        d2dBadgeDirBrush.Reset();
        d2dMutedBrush.Reset();
        d2dScrubBgBrush.Reset();
        d2dScrubTrackBrush.Reset();
        d2dScrubFillBrush.Reset();
        d2dScrubHoverBrush.Reset();
        d2dScrubDividerBrush.Reset();
        d2dSearchBgBrush.Reset();
        d2dSearchInputBgBrush.Reset();
        d2dLensBgBrush.Reset();
        d2dLensBorderBrush.Reset();
        lensBmp.Reset();
        lensLayer.Reset();
        lensBmpW = 0;
        lensBmpH = 0;
        d2dRt.Reset();
        backBufferRtv.Reset();
    }

    void ReleaseAll() {
        ClearTileCache();
        ClearThumbCache();
        ReleaseBackBuffer();
        swapChain.Reset();
        rsNoCull.Reset();
        bsOpaque.Reset();
        bsAlpha.Reset();
        for (int i = 0; i < kMaxAnimSlots; i++) animSlots[i].Reset();
        quadCb.Reset();
        resampleCb.Reset();
        sampPoint.Reset();
        sampLinear.Reset();
        vsFullscreen.Reset();
        vsQuad.Reset();
        psBlitPoint.Reset();
        psBlitBilinear.Reset();
        psBox2x.Reset();
        psLanczosH.Reset();
        psLanczosV.Reset();
        thumbTrimSign.Reset();
        scrubFormat.Reset();
        badgeFormat.Reset();
        thumbFormat.Reset();
        osdFormat.Reset();
        dwriteFactory.Reset();
        d2dFactory.Reset();
        ctx.Reset();
        device.Reset();
    }

    bool CreateBackBufferAndD2D(std::string& errOut) {
        if (headless || !swapChain) return true;
        LARGE_INTEGER pf{}, q0{}, q1{}, q2{}, q3{}, q4{}, q5{};
        QueryPerformanceFrequency(&pf);
        auto qms = [&](LARGE_INTEGER a, LARGE_INTEGER b) -> double {
            return pf.QuadPart ? (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)pf.QuadPart : 0.0;
        };
        QueryPerformanceCounter(&q0);
        ReleaseBackBuffer();

        ComPtr<ID3D11Texture2D> bb;
        HRESULT hr = swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
        if (FAILED(hr)) { errOut = "SwapChain GetBuffer failed"; return false; }

        hr = device->CreateRenderTargetView(bb.Get(), nullptr, &backBufferRtv);
        if (FAILED(hr)) { errOut = "CreateRenderTargetView failed"; return false; }
        QueryPerformanceCounter(&q1);

        // Direct2D interop on DXGI surface + explicit MinGW GetSize() ABI smoke test!
        if (!d2dFactory) {
            D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr, (void**)&d2dFactory);
        }
        QueryPerformanceCounter(&q2);
        if (!dwriteFactory) {
            DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&dwriteFactory);
        }
        EnsureDpiTextFormats();
        QueryPerformanceCounter(&q3);
        if (d2dFactory) {
            ComPtr<IDXGISurface> dxgiSurf;
            if (SUCCEEDED(bb.As(&dxgiSurf))) {
                D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                    D2D1_RENDER_TARGET_TYPE_DEFAULT,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                    96.0f, 96.0f);
                if (SUCCEEDED(d2dFactory->CreateDxgiSurfaceRenderTarget(dxgiSurf.Get(), &props, &d2dRt))) {
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.08f, 0.08f, 0.80f), &d2dBgBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f), &d2dFgBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.19f, 0.21f, 0.90f), &d2dCardBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.11f, 0.12f, 0.92f), &d2dLabelBgBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.25f, 0.66f, 1.00f, 1.0f), &d2dSelBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 1.0f), &d2dLastVisitedBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.72f, 0.16f, 1.0f), &d2dFolderTabBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(1.00f, 0.87f, 0.45f, 1.0f), &d2dFolderBodyBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.84f, 0.60f, 0.10f, 1.0f), &d2dFolderStrokeBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.35f, 0.37f, 0.40f, 0.85f), &d2dBorderBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.15f, 0.47f, 0.78f, 0.92f), &d2dBadgeZipBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.52f, 0.12f, 0.92f), &d2dBadgeDirBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.65f, 0.68f, 0.72f, 0.85f), &d2dMutedBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.07f, 0.09f, 0.86f), &d2dScrubBgBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.26f, 0.30f, 0.92f), &d2dScrubTrackBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.74f, 0.97f, 1.00f), &d2dScrubFillBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.55f, 0.85f, 0.99f, 0.65f), &d2dScrubHoverBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, 1.00f), &d2dSearchBgBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.16f, 0.20f, 1.00f), &d2dSearchInputBgBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.07f, 0.09f, 0.95f), &d2dScrubDividerBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.50f, 0.50f, 0.50f, 1.00f), &d2dLensBgBrush);
                    d2dRt->CreateSolidColorBrush(D2D1::ColorF(0.00f, 0.22f, 0.72f, 1.00f), &d2dLensBorderBrush);
                    QueryPerformanceCounter(&q4);

                    if (!d2dStatus.tested) {
                        D2D1_SIZE_F sz = d2dRt->GetSize();
                        d2dStatus.tested = true;
                        d2dStatus.reportedW = sz.width;
                        d2dStatus.reportedH = sz.height;
                        bool ok = (std::fabs(sz.width - (float)vpW) <= 1.5f &&
                                   std::fabs(sz.height - (float)vpH) <= 1.5f);
                        d2dStatus.getSizeOk = ok;
                        d2dStatus.note = ok ? "ID2D1RenderTarget::GetSize ABI OK" : "MISMATCH - fallback to IDWriteGlyphRunAnalysis recommended in Phase 3";
                        LogFmt(ok ? LogLevel::Info : LogLevel::Warn,
                               "D2D GetSize ABI test: expected=%dx%d got=%.1fx%.1f ok=%d",
                               vpW, vpH, sz.width, sz.height, ok ? 1 : 0);
                    }
                }
            }
        }
        QueryPerformanceCounter(&q5);
        LogFmt(LogLevel::Info,
               "PROF_D2D rtv=%.2fms d2dFactory=%.2fms dwrite=%.2fms d2dRt+brushes=%.2fms abi=%.2fms total=%.2fms",
               qms(q0, q1), qms(q1, q2), qms(q2, q3), qms(q3, q4), qms(q4, q5), qms(q0, q5));
        return true;
    }

    bool CreateDeviceOnly(std::string& errOut) {
        LARGE_INTEGER pf{}, p0{}, p1{}, p2{}, p3{};
        QueryPerformanceFrequency(&pf);
        auto pms = [&](LARGE_INTEGER a, LARGE_INTEGER b) -> double {
            return pf.QuadPart ? (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)pf.QuadPart : 0.0;
        };
        QueryPerformanceCounter(&p0);
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL reqLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
        D3D_FEATURE_LEVEL gotLevel{};

        usingWarp = false;
        HRESULT hr = E_FAIL;
#ifndef NDEBUG
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags | D3D11_CREATE_DEVICE_DEBUG,
                               reqLevels, 3, D3D11_SDK_VERSION, &device, &gotLevel, &ctx);
        if (FAILED(hr)) {
            LogFmt(LogLevel::Warn, "D3D11 debug layer unavailable (hr=0x%08lX); falling back without debug flag", (unsigned long)hr);
        }
#endif
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   reqLevels, 3, D3D11_SDK_VERSION, &device, &gotLevel, &ctx);
        }
        if (FAILED(hr)) {
            usingWarp = true;
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                                   reqLevels, 3, D3D11_SDK_VERSION, &device, &gotLevel, &ctx);
        }
        if (FAILED(hr)) {
            errOut = "D3D11CreateDevice failed (HW and WARP): hr=" + std::to_string((unsigned long)hr);
            return false;
        }
        QueryPerformanceCounter(&p1);
        LogFmt(LogLevel::Info, "D3D11 initialized: warp=%d fl=0x%X", usingWarp ? 1 : 0, (unsigned)gotLevel);

        // Load precompiled DXBC shaders directly (zero runtime D3DCompile latency, no d3dcompiler_47.dll!)
        LARGE_INTEGER s0{}, s1{}, s2{}, s3{}, s4{}, s5{}, s6{}, s7{};
        QueryPerformanceCounter(&s0);
        if (FAILED(device->CreateVertexShader(g_dxbc_VSFullscreen, sizeof(g_dxbc_VSFullscreen), nullptr, &vsFullscreen))) { errOut = "CreateVS VSFullscreen failed"; return false; }
        QueryPerformanceCounter(&s1);
        if (FAILED(device->CreateVertexShader(g_dxbc_VSQuad, sizeof(g_dxbc_VSQuad), nullptr, &vsQuad))) { errOut = "CreateVS VSQuad failed"; return false; }
        QueryPerformanceCounter(&s2);
        if (FAILED(device->CreatePixelShader(g_dxbc_PSBlitPoint, sizeof(g_dxbc_PSBlitPoint), nullptr, &psBlitPoint))) { errOut = "CreatePS PSBlitPoint failed"; return false; }
        QueryPerformanceCounter(&s3);
        if (FAILED(device->CreatePixelShader(g_dxbc_PSBlitBilinear, sizeof(g_dxbc_PSBlitBilinear), nullptr, &psBlitBilinear))) { errOut = "CreatePS PSBlitBilinear failed"; return false; }
        QueryPerformanceCounter(&s4);
        if (FAILED(device->CreatePixelShader(g_dxbc_PSBoxDownsample2x, sizeof(g_dxbc_PSBoxDownsample2x), nullptr, &psBox2x))) { errOut = "CreatePS PSBoxDownsample2x failed"; return false; }
        QueryPerformanceCounter(&s5);
        if (FAILED(device->CreatePixelShader(g_dxbc_PSLanczosH, sizeof(g_dxbc_PSLanczosH), nullptr, &psLanczosH))) { errOut = "CreatePS PSLanczosH failed"; return false; }
        QueryPerformanceCounter(&s6);
        if (FAILED(device->CreatePixelShader(g_dxbc_PSLanczosV, sizeof(g_dxbc_PSLanczosV), nullptr, &psLanczosV))) { errOut = "CreatePS PSLanczosV failed"; return false; }
        QueryPerformanceCounter(&s7);
        p2 = s7;
        LogFmt(LogLevel::Info,
               "PROF_SHADERS vsFS=%.2f vsQ=%.2f psPt=%.2f psBil=%.2f psBox=%.2f psLanH=%.2f psLanV=%.2f total=%.2fms",
               pms(s0, s1), pms(s1, s2), pms(s2, s3), pms(s3, s4), pms(s4, s5), pms(s5, s6), pms(s6, s7), pms(s0, s7));

        // Samplers
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(hr = device->CreateSamplerState(&sd, &sampPoint))) {
            errOut = "CreateSamplerState (point) failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        if (FAILED(hr = device->CreateSamplerState(&sd, &sampLinear))) {
            errOut = "CreateSamplerState (linear) failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }

        // Constant buffers
        D3D11_BUFFER_DESC cbd{};
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        cbd.ByteWidth = sizeof(QuadCB);
        if (FAILED(hr = device->CreateBuffer(&cbd, nullptr, &quadCb))) {
            errOut = "CreateBuffer (quadCb) failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }
        cbd.ByteWidth = sizeof(ResampleCB);
        if (FAILED(hr = device->CreateBuffer(&cbd, nullptr, &resampleCb))) {
            errOut = "CreateBuffer (resampleCb) failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }

        // Rasterizer & blend states
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(hr = device->CreateRasterizerState(&rd, &rsNoCull))) {
            errOut = "CreateRasterizerState failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(hr = device->CreateBlendState(&bd, &bsOpaque))) {
            errOut = "CreateBlendState (opaque) failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }

        D3D11_BLEND_DESC abd{};
        abd.RenderTarget[0].BlendEnable = TRUE;
        abd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        abd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        abd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        abd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        abd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        abd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        abd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(hr = device->CreateBlendState(&abd, &bsAlpha))) {
            errOut = "CreateBlendState (alpha) failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }
        QueryPerformanceCounter(&p3);
        LogFmt(LogLevel::Info,
               "PROF_D3D11_DEV device=%.2fms shaders=%.2fms states=%.2fms total=%.2fms",
               pms(p0, p1), pms(p1, p2), pms(p2, p3), pms(p0, p3));
        return true;
    }

    bool AttachWindowSwapChain(std::string& errOut) {
        if (headless) return true;
        if (!device || !hwnd) { errOut = "AttachWindow called before device/hwnd ready"; return false; }
        LARGE_INTEGER pf{}, p0{}, p1{}, p2{};
        QueryPerformanceFrequency(&pf);
        auto pms = [&](LARGE_INTEGER a, LARGE_INTEGER b) -> double {
            return pf.QuadPart ? (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)pf.QuadPart : 0.0;
        };
        QueryPerformanceCounter(&p0);
        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(device.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory))) {
            errOut = "DXGI factory query failed";
            return false;
        }
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = (UINT)std::max(1, vpW);
        scd.Height = (UINT)std::max(1, vpH);
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.Scaling = DXGI_SCALING_STRETCH;
        HRESULT hr = factory->CreateSwapChainForHwnd(device.Get(), hwnd, &scd, nullptr, nullptr, &swapChain);
        if (FAILED(hr)) {
            errOut = "CreateSwapChainForHwnd failed: hr=" + std::to_string((unsigned long)hr);
            return false;
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        QueryPerformanceCounter(&p1);
        if (!CreateBackBufferAndD2D(errOut)) return false;
        QueryPerformanceCounter(&p2);
        LogFmt(LogLevel::Info,
               "PROF_D3D11_ATTACH swapchain=%.2fms backbuf+d2d=%.2fms total=%.2fms",
               pms(p0, p1), pms(p1, p2), pms(p0, p2));
        return true;
    }

    bool CreatePipeline(std::string& errOut) {
        if (!CreateDeviceOnly(errOut)) return false;
        return AttachWindowSwapChain(errOut);
    }

    bool UpdateCb(ID3D11Buffer* buf, const void* data, size_t bytes) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
        std::memcpy(m.pData, data, bytes);
        ctx->Unmap(buf, 0);
        return true;
    }

    bool CreateTex2D(int w, int h, DXGI_FORMAT fmt, UINT bindFlags, const void* initData, int initStride,
                     ComPtr<ID3D11Texture2D>& outTex, ComPtr<ID3D11ShaderResourceView>& outSrv,
                     ComPtr<ID3D11RenderTargetView>* outRtv = nullptr) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bindFlags;

        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = initData;
        sd.SysMemPitch = (UINT)initStride;
        HRESULT hr = device->CreateTexture2D(&td, initData ? &sd : nullptr, &outTex);
        if (FAILED(hr)) return false;
        if (bindFlags & D3D11_BIND_SHADER_RESOURCE) {
            if (FAILED(device->CreateShaderResourceView(outTex.Get(), nullptr, &outSrv))) return false;
        }
        if (outRtv && (bindFlags & D3D11_BIND_RENDER_TARGET)) {
            if (FAILED(device->CreateRenderTargetView(outTex.Get(), nullptr, outRtv->GetAddressOf()))) return false;
        }
        return true;
    }

    void RunFullscreenPass(ID3D11RenderTargetView* dstRtv, int dstW, int dstH,
                           ID3D11ShaderResourceView* srcSrv, ID3D11PixelShader* ps,
                           const ResampleCB& cb) {
        UpdateCb(resampleCb.Get(), &cb, sizeof(cb));

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)dstW, (float)dstH, 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(rsNoCull.Get());
        ctx->OMSetBlendState(bsOpaque.Get(), nullptr, 0xFFFFFFFF);
        ctx->OMSetRenderTargets(1, &dstRtv, nullptr);

        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vsFullscreen.Get(), nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, resampleCb.GetAddressOf());
        ctx->PSSetShaderResources(0, 1, &srcSrv);
        ctx->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->PSSetShaderResources(0, 1, &nullSrv);
    }

    void EvictVramIfNeeded(size_t budgetBytes) {
        if (vramUsedBytes <= budgetBytes || tileCache.empty()) return;
        using Iter = std::unordered_map<TileKey, CachedTile, TileKeyHash>::iterator;
        std::vector<Iter> iters;
        std::vector<std::pair<uint64_t, size_t>> meta;
        iters.reserve(tileCache.size());
        meta.reserve(tileCache.size());
        for (auto it = tileCache.begin(); it != tileCache.end(); ++it) {
            if (it->second.lastUsedFrame == frameCounter) continue;
            iters.push_back(it);
            meta.emplace_back(it->second.lastUsedFrame, it->second.vramBytes);
        }
        auto dropIdx = SelectLruEvictionIndices(meta, vramUsedBytes, budgetBytes);
        for (size_t idx : dropIdx) {
            auto it = iters[idx];
            vramUsedBytes = SubtractBytesClamped(vramUsedBytes, it->second.vramBytes);
            tileCache.erase(it);
        }
    }

    bool BuildResampledTileGpu(
        const DecodedFrame& src,
        const DecodedFrame* prevNeighbor,
        const DecodedFrame* nextNeighbor,
        int fullDstW,
        int fullDstH,
        const TileSlicePlan& slice,
        const RenderSettings& settings,
        ComPtr<ID3D11Texture2D>& outTex,
        ComPtr<ID3D11ShaderResourceView>& outSrv)
    {
        if (src.width <= 0 || src.height <= 0 || src.bgra.empty()) return false;
        int cpuHalveX = 0;
        int effSrcW = src.width;
        while (effSrcW > 16384) {
            effSrcW = std::max(1, (effSrcW + 1) / 2);
            cpuHalveX++;
        }
        double srcStepX = ((double)src.width / (double)fullDstW) / (double)(1 << cpuHalveX);
        double srcStepY = (double)src.height / (double)fullDstH;

        // 1. Box pre-reduction factor when downscaling > 4x (prevents kernel radius clamping aliasing).
        int boxHalvings = 0;
        double remStepX = srcStepX;
        double remStepY = srcStepY;
        if (srcStepX > 4.0 || srcStepY > 4.0) {
            while ((remStepX > 2.0 || remStepY > 2.0) &&
                   (effSrcW >> (boxHalvings + 1)) >= 1 &&
                   (src.height >> (boxHalvings + 1)) >= 1 &&
                   boxHalvings < 8) {
                boxHalvings++;
                remStepX *= 0.5;
                remStepY *= 0.5;
            }
        }
        int boxFactor = 1 << boxHalvings;

        // 2. Dynamic halo in pre-box source space (>= 16 px of real neighbor pixels).
        double maxRemStep = std::max(1.0, std::max(remStepX, remStepY));
        int haloPreBox = std::clamp((int)std::ceil(3.0 * maxRemStep * (double)boxFactor) + 2, kMinHaloPx, kMaxHaloPx);

        double globalSrcTopEdge = (double)slice.dstY0 * srcStepY;
        double globalSrcBotEdge = (double)(slice.dstY0 + slice.dstH) * srcStepY;
        int rawSrcY0 = FloorDiv((int)std::floor(globalSrcTopEdge) - haloPreBox, boxFactor) * boxFactor;
        int rawSrcY1 = CeilDiv((int)std::ceil(globalSrcBotEdge) + haloPreBox, boxFactor) * boxFactor;

        bool hasPrev = (prevNeighbor && prevNeighbor->width == src.width && prevNeighbor->height > 0 && !prevNeighbor->bgra.empty());
        bool hasNext = (nextNeighbor && nextNeighbor->width == src.width && nextNeighbor->height > 0 && !nextNeighbor->bgra.empty());

        int minAllowedY = hasPrev ? -std::min(prevNeighbor->height, haloPreBox * 2) : 0;
        int maxAllowedY = hasNext ? (src.height + std::min(nextNeighbor->height, haloPreBox * 2)) : src.height;
        rawSrcY0 = std::max(minAllowedY, rawSrcY0);
        rawSrcY1 = std::min(maxAllowedY, rawSrcY1);
        if (rawSrcY1 <= rawSrcY0) rawSrcY1 = std::min(src.height, rawSrcY0 + boxFactor);

        // Guard against D3D11 16384 max texture dimension (2^14, divisible by every boxFactor up to 256)
        if (rawSrcY1 - rawSrcY0 > 16384) rawSrcY1 = rawSrcY0 + 16384;

        // 3. Copy real overlapping neighbor pixels into upload buffer.
        std::vector<uint8_t> uploadBuf;
        CopyPaddedTileRows(src, hasPrev ? prevNeighbor : nullptr, hasNext ? nextNeighbor : nullptr,
                           rawSrcY0, rawSrcY1, uploadBuf);
        int curW = src.width;
        int curH = rawSrcY1 - rawSrcY0;
        for (int hx = 0; hx < cpuHalveX; hx++) {
            int nextW = std::max(1, (curW + 1) / 2);
            std::vector<uint8_t> halved((size_t)nextW * (size_t)curH * 4u);
            for (int y = 0; y < curH; y++) {
                const uint8_t* srcRow = uploadBuf.data() + (size_t)y * (size_t)curW * 4u;
                uint8_t* dstRow = halved.data() + (size_t)y * (size_t)nextW * 4u;
                for (int x = 0; x < nextW; x++) {
                    int x0 = x * 2;
                    int x1 = std::min(curW - 1, x0 + 1);
                    const uint8_t* p0 = srcRow + (size_t)x0 * 4u;
                    const uint8_t* p1 = srcRow + (size_t)x1 * 4u;
                    uint32_t a0 = p0[3];
                    uint32_t a1 = p1[3];
                    uint32_t aSum = a0 + a1;
                    uint8_t* outP = dstRow + (size_t)x * 4u;
                    if (aSum > 0) {
                        outP[0] = (uint8_t)((p0[0] * a0 + p1[0] * a1 + (aSum >> 1)) / aSum);
                        outP[1] = (uint8_t)((p0[1] * a0 + p1[1] * a1 + (aSum >> 1)) / aSum);
                        outP[2] = (uint8_t)((p0[2] * a0 + p1[2] * a1 + (aSum >> 1)) / aSum);
                    } else {
                        outP[0] = 0;
                        outP[1] = 0;
                        outP[2] = 0;
                    }
                    outP[3] = (uint8_t)((aSum + 1) >> 1);
                }
            }
            uploadBuf.swap(halved);
            curW = nextW;
        }

        ComPtr<ID3D11Texture2D> curTex;
        ComPtr<ID3D11ShaderResourceView> curSrv;
        if (!CreateTex2D(curW, curH, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                         uploadBuf.data(), curW * 4, curTex, curSrv)) {
            return false;
        }

        bool lin = settings.linearLightLanczos;
        bool dataIsLinear = false;
        bool dataIsPremul = false;

        // 4. Iterative 2x2 box pre-reduction passes (stays linear + premultiplied in R16G16B16A16_FLOAT!)
        for (int b = 0; b < boxHalvings; b++) {
            int nextW = std::max(1, (curW + 1) / 2);
            int nextH = std::max(1, (curH + 1) / 2);
            ComPtr<ID3D11Texture2D> nextTex;
            ComPtr<ID3D11ShaderResourceView> nextSrv;
            ComPtr<ID3D11RenderTargetView> nextRtv;
            if (!CreateTex2D(nextW, nextH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                             D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                             nullptr, 0, nextTex, nextSrv, &nextRtv)) {
                return false;
            }
            ResampleCB cb{};
            cb.srcSize[0] = curW; cb.srcSize[1] = curH;
            cb.dstSize[0] = nextW; cb.dstSize[1] = nextH;
            cb.linearLightIn = (lin && !dataIsLinear) ? 1 : 0;
            cb.linearLightOut = 0;
            cb.premulIn = (!dataIsPremul) ? 1 : 0;
            RunFullscreenPass(nextRtv.Get(), nextW, nextH, curSrv.Get(), psBox2x.Get(), cb);
            if (lin) dataIsLinear = true;
            dataIsPremul = true;
            curTex = nextTex;
            curSrv = nextSrv;
            curW = nextW;
            curH = nextH;
        }

        // 5. Horizontal Lanczos-3 pass -> R16G16B16A16_FLOAT (preserves curH rows)
        ComPtr<ID3D11Texture2D> midTex;
        ComPtr<ID3D11ShaderResourceView> midSrv;
        ComPtr<ID3D11RenderTargetView> midRtv;
        if (!CreateTex2D(fullDstW, curH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                         nullptr, 0, midTex, midSrv, &midRtv)) {
            return false;
        }
        {
            ResampleCB cb{};
            cb.srcSize[0] = curW; cb.srcSize[1] = curH;
            cb.dstSize[0] = fullDstW; cb.dstSize[1] = curH;
            cb.srcOrigin[0] = 0.0f;
            cb.srcOrigin[1] = 0.0f;
            cb.srcStep[0] = (float)remStepX;
            cb.srcStep[1] = 1.0f;
            double kScaleX = std::max(1.0, remStepX);
            cb.radius[0] = (float)std::min(12.0, 3.0 * kScaleX);
            cb.radius[1] = 3.0f;
            cb.invKernelScale[0] = (float)(1.0 / kScaleX);
            cb.invKernelScale[1] = 1.0f;
            cb.linearLightIn = (lin && !dataIsLinear) ? 1 : 0;
            cb.linearLightOut = 0;
            cb.antiRinging = std::clamp(settings.antiRinging, 0.0f, 1.0f);
            cb.premulIn = (!dataIsPremul) ? 1 : 0;
            RunFullscreenPass(midRtv.Get(), fullDstW, curH, curSrv.Get(), psLanczosH.Get(), cb);
            if (lin) dataIsLinear = true;
            dataIsPremul = true;
        }

        // 6. Vertical Lanczos-3 pass -> cached BGRA8 output tile
        ComPtr<ID3D11RenderTargetView> outRtv;
        if (!CreateTex2D(fullDstW, slice.dstH, DXGI_FORMAT_B8G8R8A8_UNORM,
                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                         nullptr, 0, outTex, outSrv, &outRtv)) {
            return false;
        }
        {
            ResampleCB cb{};
            cb.srcSize[0] = fullDstW; cb.srcSize[1] = curH;
            cb.dstSize[0] = fullDstW; cb.dstSize[1] = slice.dstH;
            cb.srcOrigin[0] = 0.0f;
            cb.srcOrigin[1] = (float)((globalSrcTopEdge - (double)rawSrcY0) / (double)boxFactor);
            cb.srcStep[0] = 1.0f;
            cb.srcStep[1] = (float)remStepY;
            double kScaleY = std::max(1.0, remStepY);
            cb.radius[0] = 3.0f;
            cb.radius[1] = (float)std::min(12.0, 3.0 * kScaleY);
            cb.invKernelScale[0] = 1.0f;
            cb.invKernelScale[1] = (float)(1.0 / kScaleY);
            cb.linearLightIn = 0;
            cb.linearLightOut = lin ? 1 : 0;
            cb.antiRinging = std::clamp(settings.antiRinging, 0.0f, 1.0f);
            cb.premulIn = 0;
            RunFullscreenPass(outRtv.Get(), fullDstW, slice.dstH, midSrv.Get(), psLanczosV.Get(), cb);
        }

        return true;
    }

    CachedTile* GetOrBuildTile(
        const PageInput& page,
        const DecodedFrame* prevNeighbor,
        const DecodedFrame* nextNeighbor,
        int fullDstW,
        int fullDstH,
        const TileSlicePlan& slice,
        int totalTiles,
        const RenderSettings& settings)
    {
        if (!page.frame || page.frame->bgra.empty()) return nullptr;
        TileKey key;
        key.pageKey = page.pageKey;
        key.dstW = fullDstW;
        key.dstH = fullDstH;
        key.tileIndex = slice.tileIndex;
        key.linearLight = settings.linearLightLanczos;
        key.antiRingingMilli = (int)std::lround(std::clamp(settings.antiRinging, 0.0f, 1.0f) * 1000.0f);

        bool wantsTopN = (slice.tileIndex == 0 && prevNeighbor && prevNeighbor->width == page.frame->width);
        bool wantsBotN = (slice.tileIndex == totalTiles - 1 && nextNeighbor && nextNeighbor->width == page.frame->width);

        auto it = tileCache.find(key);
        if (it != tileCache.end()) {
            // Invalidate boundary tile if a neighbor finished decoding after this tile was cached!
            if ((wantsTopN && !it->second.hadTopNeighbor) || (wantsBotN && !it->second.hadBotNeighbor)) {
                vramUsedBytes = SubtractBytesClamped(vramUsedBytes, it->second.vramBytes);
                tileCache.erase(it);
            } else {
                it->second.lastUsedFrame = frameCounter;
                return &it->second;
            }
        }

        CachedTile tile;
        if (!BuildResampledTileGpu(*page.frame,
                                   wantsTopN ? prevNeighbor : nullptr,
                                   wantsBotN ? nextNeighbor : nullptr,
                                   fullDstW, fullDstH, slice, settings,
                                   tile.tex, tile.srv)) {
            return nullptr;
        }
        tile.dstY0 = slice.dstY0;
        tile.dstW = fullDstW;
        tile.dstH = slice.dstH;
        tile.vramBytes = (size_t)fullDstW * (size_t)slice.dstH * 4u;
        tile.lastUsedFrame = frameCounter;
        tile.hadTopNeighbor = wantsTopN;
        tile.hadBotNeighbor = wantsBotN;

        vramUsedBytes += tile.vramBytes;
        tileCache.emplace(key, std::move(tile));
        EvictVramIfNeeded(settings.vramBudgetBytes);
        auto fit = tileCache.find(key);
        return (fit != tileCache.end()) ? &fit->second : nullptr;
    }

    // Finds cached tiles at the closest existing resolution matching current shader settings
    // AND covering the requested visible slice range (never returns half-covered tall pages).
    bool FindBestZoomFallbackTiles(
        uint64_t pageKey,
        int targetPreW,
        int targetPreH,
        int visY0,
        int visY1,
        const RenderSettings& settings,
        int& outBestW,
        int& outBestH,
        std::vector<const CachedTile*>& outTiles) const
    {
        outTiles.clear();
        outBestW = 0;
        outBestH = 0;
        int arMilli = (int)std::lround(std::clamp(settings.antiRinging, 0.0f, 1.0f) * 1000.0f);
        int bestDiff = INT_MAX;
        for (const auto& kv : tileCache) {
            if (kv.first.pageKey != pageKey) continue;
            if (kv.first.linearLight != settings.linearLightLanczos ||
                kv.first.antiRingingMilli != arMilli) {
                continue;
            }
            int diff = std::abs(kv.first.dstW - targetPreW);
            if (diff < bestDiff) {
                bestDiff = diff;
                outBestW = kv.first.dstW;
                outBestH = kv.first.dstH;
            }
        }
        if (outBestW <= 0 || outBestH <= 0) return false;
        for (const auto& kv : tileCache) {
            if (kv.first.pageKey == pageKey &&
                kv.first.dstW == outBestW &&
                kv.first.dstH == outBestH &&
                kv.first.linearLight == settings.linearLightLanczos &&
                kv.first.antiRingingMilli == arMilli) {
                outTiles.push_back(&kv.second);
            }
        }
        if (outTiles.empty()) return false;
        // Verify cached tiles cover [visY0, visY1] in target space before accepting fallback.
        std::vector<std::pair<int, int>> spans;
        spans.reserve(outTiles.size());
        double sy = (double)targetPreH / (double)outBestH;
        for (const CachedTile* ct : outTiles) {
            int y0 = (int)std::floor((double)ct->dstY0 * sy);
            int y1 = (int)std::ceil((double)(ct->dstY0 + ct->dstH) * sy);
            spans.emplace_back(y0, y1);
        }
        std::sort(spans.begin(), spans.end());
        int reqLo = std::max(0, visY0);
        int reqHi = std::min(targetPreH, visY1);
        int coveredTo = reqLo;
        for (const auto& sp : spans) {
            if (sp.second <= reqLo) continue;
            if (sp.first > coveredTo + 4) return false;
            coveredTo = std::max(coveredTo, sp.second);
            if (coveredTo >= reqHi - 4) return true;
        }
        return (coveredTo >= reqHi - 4);
    }

    ID3D11ShaderResourceView* GetOrBuildAnimFrameSrv(
        const PageInput& page,
        int preW,
        int preH,
        const RenderSettings& settings,
        int slotIdx = 0)
    {
        AnimTileSlot& slot = animSlots[std::clamp(slotIdx, 0, kMaxAnimSlots - 1)];
        auto staleOrNull = [&]() -> ID3D11ShaderResourceView* {
            return (slot.pageKey == page.pageKey) ? slot.srv.Get() : nullptr;
        };
        const DecodedFrame* overrideSrc = page.animFrameOverride;
        if (!overrideSrc && (!page.frame || !page.frame->anim)) return nullptr;
        int idx = 0;
        if (overrideSrc) {
            idx = page.animFrameIdx;
        } else {
            int total = 1 + (int)page.frame->anim->frames.size();
            idx = ((page.animFrameIdx % total) + total) % total;
        }
        int arMilli = (int)std::lround(std::clamp(settings.antiRinging, 0.0f, 1.0f) * 1000.0f);
        // Cap animated slot dimensions proportionally at 4096 so zooming never distorts aspect or eats 400+ MB VRAM per slot.
        static constexpr int kMaxAnimTexEdge = 4096;
        int tw = std::max(1, preW);
        int th = std::max(1, preH);
        int maxDim = std::max(tw, th);
        if (maxDim > kMaxAnimTexEdge) {
            double s = (double)kMaxAnimTexEdge / (double)maxDim;
            tw = std::max(1, (int)std::lround((double)tw * s));
            th = std::max(1, (int)std::lround((double)th * s));
        }

        if (slot.srv && slot.pageKey == page.pageKey &&
            (settings.interactiveZoom ||
             (slot.cachedIdx == idx && slot.cachedW == tw && slot.cachedH == th &&
              slot.cachedLinear == settings.linearLightLanczos && slot.cachedArMilli == arMilli))) {
            return slot.srv.Get();
        }
        const DecodedFrame& src = overrideSrc
            ? *overrideSrc
            : ((idx == 0) ? *page.frame : page.frame->anim->frames[(size_t)(idx - 1)]);
        if (src.width <= 0 || src.height <= 0 || src.bgra.empty()) {
            return staleOrNull();
        }
        if (src.width > 16384 || src.height > 16384) {
            LogFmt(LogLevel::Warn, "GetOrBuildAnimFrameSrv skipped oversized frame: %dx%d (pageKey=%llu)",
                   src.width, src.height, (unsigned long long)page.pageKey);
            return staleOrNull();
        }

        double srcStepX = (double)src.width / (double)tw;
        double srcStepY = (double)src.height / (double)th;
        // Fast zero-allocation steady-state path for <= 4x scaling (reuses persistent slot textures!).
        if (srcStepX <= 4.0 && srcStepY <= 4.0) {
            if (!slot.srcTex || slot.srcW != src.width || slot.srcH != src.height) {
                slot.srcSrv.Reset();
                slot.srcTex.Reset();
                if (!CreateTex2D(src.width, src.height, DXGI_FORMAT_B8G8R8A8_UNORM,
                                 D3D11_BIND_SHADER_RESOURCE, nullptr, 0, slot.srcTex, slot.srcSrv)) {
                    return staleOrNull();
                }
                slot.srcW = src.width;
                slot.srcH = src.height;
            }
            if (!slot.midTex || slot.midW != tw || slot.midH != src.height) {
                slot.midRtv.Reset();
                slot.midSrv.Reset();
                slot.midTex.Reset();
                if (!CreateTex2D(tw, src.height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                 nullptr, 0, slot.midTex, slot.midSrv, &slot.midRtv)) {
                    return staleOrNull();
                }
                slot.midW = tw;
                slot.midH = src.height;
            }
            if (!slot.tex || slot.cachedW != tw || slot.cachedH != th || !slot.rtv) {
                slot.rtv.Reset();
                slot.srv.Reset();
                slot.tex.Reset();
                if (!CreateTex2D(tw, th, DXGI_FORMAT_B8G8R8A8_UNORM,
                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                 nullptr, 0, slot.tex, slot.srv, &slot.rtv)) {
                    return staleOrNull();
                }
            }
            ctx->UpdateSubresource(slot.srcTex.Get(), 0, nullptr, src.bgra.data(), (UINT)src.stride, 0);
            bool lin = settings.linearLightLanczos;
            {
                ResampleCB cb{};
                cb.srcSize[0] = src.width; cb.srcSize[1] = src.height;
                cb.dstSize[0] = tw; cb.dstSize[1] = src.height;
                cb.srcStep[0] = (float)srcStepX; cb.srcStep[1] = 1.0f;
                double kScaleX = std::max(1.0, srcStepX);
                cb.radius[0] = (float)std::min(12.0, 3.0 * kScaleX);
                cb.radius[1] = 3.0f;
                cb.invKernelScale[0] = (float)(1.0 / kScaleX);
                cb.invKernelScale[1] = 1.0f;
                cb.linearLightIn = lin ? 1 : 0;
                cb.linearLightOut = 0;
                cb.antiRinging = std::clamp(settings.antiRinging, 0.0f, 1.0f);
                cb.premulIn = 1;
                RunFullscreenPass(slot.midRtv.Get(), tw, src.height, slot.srcSrv.Get(), psLanczosH.Get(), cb);
            }
            {
                ResampleCB cb{};
                cb.srcSize[0] = tw; cb.srcSize[1] = src.height;
                cb.dstSize[0] = tw; cb.dstSize[1] = th;
                cb.srcStep[0] = 1.0f; cb.srcStep[1] = (float)srcStepY;
                double kScaleY = std::max(1.0, srcStepY);
                cb.radius[0] = 3.0f;
                cb.radius[1] = (float)std::min(12.0, 3.0 * kScaleY);
                cb.invKernelScale[0] = 1.0f;
                cb.invKernelScale[1] = (float)(1.0 / kScaleY);
                cb.linearLightIn = 0;
                cb.linearLightOut = lin ? 1 : 0;
                cb.antiRinging = std::clamp(settings.antiRinging, 0.0f, 1.0f);
                cb.premulIn = 0;
                RunFullscreenPass(slot.rtv.Get(), tw, th, slot.midSrv.Get(), psLanczosV.Get(), cb);
            }
        } else {
            // >4x downscale fallback (box pre-reduction path).
            TileSlicePlan fullSlice{};
            fullSlice.tileIndex = 0;
            fullSlice.dstY0 = 0;
            fullSlice.dstH = th;
            ComPtr<ID3D11Texture2D> newTex;
            ComPtr<ID3D11ShaderResourceView> newSrv;
            if (!BuildResampledTileGpu(src, nullptr, nullptr, tw, th, fullSlice, settings, newTex, newSrv)) {
                return staleOrNull();
            }
            // Drop unused <=4x staging/intermediate textures when switching down to >4x path.
            slot.srcSrv.Reset();
            slot.srcTex.Reset();
            slot.srcW = slot.srcH = 0;
            slot.midRtv.Reset();
            slot.midSrv.Reset();
            slot.midTex.Reset();
            slot.midW = slot.midH = 0;
            slot.rtv.Reset();
            slot.tex = std::move(newTex);
            slot.srv = std::move(newSrv);
        }
        slot.pageKey = page.pageKey;
        slot.cachedIdx = idx;
        slot.cachedW = tw;
        slot.cachedH = th;
        slot.cachedLinear = settings.linearLightLanczos;
        slot.cachedArMilli = arMilli;
        return slot.srv.Get();
    }

    void DrawQuad(ID3D11ShaderResourceView* srv, float x0, float y0, float x1, float y1, bool bilinear, int rotQuarters = 0) {
        if (vpW <= 0 || vpH <= 0) return;
        QuadCB cb{};
        // Pixel coords -> NDC (-1..1, Y flipped)
        cb.ndcRect[0] = (x0 / (float)vpW) * 2.0f - 1.0f;
        cb.ndcRect[1] = 1.0f - (y0 / (float)vpH) * 2.0f;
        cb.ndcRect[2] = (x1 / (float)vpW) * 2.0f - 1.0f;
        cb.ndcRect[3] = 1.0f - (y1 / (float)vpH) * 2.0f;
        cb.uvRect[0] = 0.0f; cb.uvRect[1] = 0.0f;
        cb.uvRect[2] = 1.0f; cb.uvRect[3] = 1.0f;
        cb.quadParams[0] = (float)(rotQuarters & 3);
        UpdateCb(quadCb.Get(), &cb, sizeof(cb));

        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(vsQuad.Get(), nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, quadCb.GetAddressOf());
        ctx->PSSetShader(bilinear ? psBlitBilinear.Get() : psBlitPoint.Get(), nullptr, 0);
        ID3D11SamplerState* s = bilinear ? sampLinear.Get() : sampPoint.Get();
        ctx->PSSetSamplers(bilinear ? 1u : 0u, 1, &s);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->Draw(4, 0);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->PSSetShaderResources(0, 1, &nullSrv);
    }

    void ClearThumbTextures() {
        ClearThumbCache();
    }

    CachedThumbTex* GetOrUploadThumb(uint64_t thumbKey, const DecodedFrame& frame) {
        if (frame.width <= 0 || frame.height <= 0 || frame.bgra.empty()) return nullptr;
        auto it = thumbTexCache.find(thumbKey);
        if (it != thumbTexCache.end()) {
            it->second.lastUsedFrame = frameCounter;
            return &it->second;
        }
        CachedThumbTex ct;
        if (!CreateTex2D(frame.width, frame.height, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                         frame.bgra.data(), frame.stride, ct.tex, ct.srv)) {
            return nullptr;
        }
        ct.w = frame.width;
        ct.h = frame.height;
        ct.vramBytes = (size_t)frame.width * (size_t)frame.height * 4u;
        ct.lastUsedFrame = frameCounter;
        thumbVramUsedBytes += ct.vramBytes;
        thumbTexCache.emplace(thumbKey, std::move(ct));
        if (thumbVramUsedBytes > kThumbVramBudget && !thumbTexCache.empty()) {
            using TIter = std::unordered_map<uint64_t, CachedThumbTex>::iterator;
            std::vector<TIter> iters;
            std::vector<std::pair<uint64_t, size_t>> meta;
            iters.reserve(thumbTexCache.size());
            meta.reserve(thumbTexCache.size());
            for (auto i = thumbTexCache.begin(); i != thumbTexCache.end(); ++i) {
                iters.push_back(i);
                meta.emplace_back(i->second.lastUsedFrame, i->second.vramBytes);
            }
            auto dropIdx = SelectLruEvictionIndices(meta, thumbVramUsedBytes, kThumbVramBudget);
            for (size_t idx : dropIdx) {
                auto i = iters[idx];
                thumbVramUsedBytes = SubtractBytesClamped(thumbVramUsedBytes, i->second.vramBytes);
                thumbTexCache.erase(i);
            }
        }
        auto fit = thumbTexCache.find(thumbKey);
        return (fit != thumbTexCache.end()) ? &fit->second : nullptr;
    }

    void EnsureDpiTextFormats() {
        if (!dwriteFactory) return;
        if (thumbFormat && badgeFormat && scrubFormat && std::fabs(formatsDpiScale - dpiScale) < 0.001f) return;
        formatsDpiScale = dpiScale;
        thumbFormat.Reset();
        thumbTrimSign.Reset();
        badgeFormat.Reset();
        scrubFormat.Reset();
        if (SUCCEEDED(dwriteFactory->CreateTextFormat(
            L"Yu Gothic UI", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.5f * dpiScale, L"ja-jp", &thumbFormat)) && thumbFormat) {
            thumbFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            thumbFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            thumbFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            thumbFormat->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 16.5f * dpiScale, 13.0f * dpiScale);
            if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(thumbFormat.Get(), &thumbTrimSign))) {
                DWRITE_TRIMMING tr{};
                tr.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                thumbFormat->SetTrimming(&tr, thumbTrimSign.Get());
            }
        }
        if (SUCCEEDED(dwriteFactory->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            10.5f * dpiScale, L"en-us", &badgeFormat)) && badgeFormat) {
            badgeFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            badgeFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        if (SUCCEEDED(dwriteFactory->CreateTextFormat(
            L"Yu Gothic UI", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f * dpiScale, L"ja-jp", &scrubFormat)) && scrubFormat) {
            scrubFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            scrubFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            scrubFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        cachedOsdLayout.Reset();
        osdFormat.Reset();
        osdFormatFontPx = 0;
    }

    void EnsureOsdFontSize(int px) {
        int clamped = std::clamp((int)std::lround((float)px * dpiScale), 11, 72);
        if (!dwriteFactory || (osdFormat && osdFormatFontPx == clamped)) return;
        osdFormat.Reset();
        cachedOsdLayout.Reset();
        if (SUCCEEDED(dwriteFactory->CreateTextFormat(
                L"Yu Gothic UI", nullptr,
                DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                (float)clamped, L"ja-jp", &osdFormat))) {
            osdFormatFontPx = clamped;
        }
    }

    void DrawOsdInline(const std::wstring& text, int fontPx = 18) {
        if (text.empty() || !dwriteFactory || !d2dBgBrush || !d2dFgBrush) return;
        EnsureOsdFontSize(fontPx);
        if (!osdFormat) return;
        float padX = 12.0f * dpiScale, padY = 6.0f * dpiScale;
        float margin = 10.0f * dpiScale;
        float maxLayoutW = std::max(160.0f * dpiScale, (float)vpW - 44.0f * dpiScale);
        if (!cachedOsdLayout || cachedOsdText != text || cachedOsdFontPx != osdFormatFontPx ||
            std::fabs(cachedOsdMaxW - maxLayoutW) > 1.0f) {
            cachedOsdLayout.Reset();
            cachedOsdText = text;
            cachedOsdFontPx = osdFormatFontPx;
            cachedOsdMaxW = maxLayoutW;
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(dwriteFactory->CreateTextLayout(
                    text.c_str(), (UINT32)text.size(), osdFormat.Get(), maxLayoutW, 120.0f * dpiScale, &layout)) && layout) {
                layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                cachedOsdBoxW = std::min(maxLayoutW + padX * 2.0f, std::max(60.0f * dpiScale, tm.widthIncludingTrailingWhitespace + padX * 2.0f));
                cachedOsdBoxH = std::max(28.0f * dpiScale, tm.height + padY * 2.0f);
                cachedOsdLayout = layout;
            }
        }
        if (cachedOsdLayout) {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(margin, margin, margin + cachedOsdBoxW, margin + cachedOsdBoxH), 6.0f * dpiScale, 6.0f * dpiScale);
            d2dRt->FillRoundedRectangle(rr, d2dBgBrush.Get());
            d2dRt->DrawTextLayout(D2D1::Point2F(margin + padX, margin + padY), cachedOsdLayout.Get(), d2dFgBrush.Get(),
                                  D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            float estW = std::min(maxLayoutW, (float)text.size() * 11.0f * dpiScale + padX * 2.0f);
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(margin, margin, margin + estW, margin + 32.0f * dpiScale), 6.0f * dpiScale, 6.0f * dpiScale);
            d2dRt->FillRoundedRectangle(rr, d2dBgBrush.Get());
            D2D1_RECT_F tr = D2D1::RectF(margin + padX, margin + padY - 1.0f, margin + estW - padX, margin + 32.0f * dpiScale);
            d2dRt->DrawText(text.c_str(), (UINT32)text.size(), osdFormat.Get(), tr, d2dFgBrush.Get(),
                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    void DrawScrubBarInline() {
        if (!scrubState.visible || scrubState.edge == 0 || scrubState.totalPages <= 0) return;
        if (!d2dRt || !d2dScrubBgBrush || !d2dScrubTrackBrush || !d2dScrubFillBrush || !d2dFgBrush || !scrubFormat) return;

        auto r = ComputeScrubBarRects(vpW, vpH, scrubState.edge, dpiScale);
        if (r.barW < 24.0f || r.barH < 24.0f) return;

        // Outer full-edge bar container (flush to the window edge, zero corner gaps)
        D2D1_RECT_F barRect = D2D1::RectF(r.barX, r.barY, r.barX + r.barW, r.barY + r.barH);
        d2dRt->FillRectangle(barRect, d2dScrubBgBrush.Get());
        // Subtle inner edge divider line separating the docked bar from the page
        if (!r.vertical) {
            d2dRt->DrawLine(D2D1::Point2F(r.barX, r.barY), D2D1::Point2F(r.barX + r.barW, r.barY),
                            d2dScrubTrackBrush.Get(), 1.0f);
        } else if (scrubState.edge == 2) {
            d2dRt->DrawLine(D2D1::Point2F(r.barX + r.barW, r.barY), D2D1::Point2F(r.barX + r.barW, r.barY + r.barH),
                            d2dScrubTrackBrush.Get(), 1.0f);
        } else {
            d2dRt->DrawLine(D2D1::Point2F(r.barX, r.barY), D2D1::Point2F(r.barX, r.barY + r.barH),
                            d2dScrubTrackBrush.Get(), 1.0f);
        }

        // Track background pill
        float tRad = std::min(8.0f, r.vertical ? (r.trackW * 0.5f) : (r.trackH * 0.5f));
        D2D1_RECT_F trRect = D2D1::RectF(r.trackX, r.trackY, r.trackX + r.trackW, r.trackY + r.trackH);
        d2dRt->FillRoundedRectangle(D2D1::RoundedRect(trRect, tRad, tRad), d2dScrubTrackBrush.Get());

        float anchorX = r.trackX + r.trackW * 0.5f;
        float anchorY = r.trackY + r.trackH * 0.5f;

        if (scrubState.webtoonMode) {
            // Continuous % slider (MangaDex vertical-read parity: no page boundaries!)
            float pct = (float)std::clamp(scrubState.webtoonPct, 0.0, 1.0);
            if (!r.vertical) {
                float fillX = r.trackX + r.trackW * pct;
                if (fillX > r.trackX + 2.0f) {
                    D2D1_RECT_F fr = D2D1::RectF(r.trackX, r.trackY, fillX, r.trackY + r.trackH);
                    d2dRt->FillRoundedRectangle(D2D1::RoundedRect(fr, tRad, tRad), d2dScrubFillBrush.Get());
                }
                float knobX = std::clamp(fillX, r.trackX + tRad, r.trackX + r.trackW - tRad);
                d2dRt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, r.trackY + r.trackH * 0.5f), tRad + 3.0f, tRad + 3.0f),
                                   d2dScrubFillBrush.Get());
                int pInt = (int)std::lround(pct * 100.0f);
                std::wstring pctTxt = std::to_wstring(pInt) + L"%";
                D2D1_RECT_F lr = D2D1::RectF(r.barX + 4.0f, r.barY, r.trackX - 4.0f, r.barY + r.barH);
                d2dRt->DrawText(pctTxt.c_str(), (UINT32)pctTxt.size(), scrubFormat.Get(), lr, d2dFgBrush.Get(),
                                D2D1_DRAW_TEXT_OPTIONS_CLIP);
                float tipFrac = (scrubState.hovering || scrubState.dragging) ? (float)std::clamp(scrubState.hoverPct, 0.0, 1.0) : pct;
                anchorX = r.trackX + r.trackW * tipFrac;
                anchorY = r.barY;
            } else {
                float fillY = r.trackY + r.trackH * pct;
                if (fillY > r.trackY + 2.0f) {
                    D2D1_RECT_F fr = D2D1::RectF(r.trackX, r.trackY, r.trackX + r.trackW, fillY);
                    d2dRt->FillRoundedRectangle(D2D1::RoundedRect(fr, tRad, tRad), d2dScrubFillBrush.Get());
                }
                float knobY = std::clamp(fillY, r.trackY + tRad, r.trackY + r.trackH - tRad);
                d2dRt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.trackX + r.trackW * 0.5f, knobY), tRad + 3.0f, tRad + 3.0f),
                                   d2dScrubFillBrush.Get());
                int pInt = (int)std::lround(pct * 100.0f);
                std::wstring pctTxt = std::to_wstring(pInt) + L"%";
                D2D1_RECT_F lr = D2D1::RectF(r.barX, r.barY + 4.0f, r.barX + r.barW, r.trackY - 4.0f);
                d2dRt->DrawText(pctTxt.c_str(), (UINT32)pctTxt.size(), scrubFormat.Get(), lr, d2dFgBrush.Get(),
                                D2D1_DRAW_TEXT_OPTIONS_CLIP);
                float tipFrac = (scrubState.hovering || scrubState.dragging) ? (float)std::clamp(scrubState.hoverPct, 0.0, 1.0) : pct;
                anchorY = r.trackY + r.trackH * tipFrac;
                anchorX = (scrubState.edge == 2) ? (r.barX + r.barW) : r.barX;
            }
        } else {
            // Discrete segmented page bar (MangaDex parity: rounded segments + cyan active pill + end numbers!)
            int n = std::max(1, scrubState.totalPages);
            int cur = std::clamp(scrubState.currentPage, 0, n - 1);
            float trackLen = r.vertical ? r.trackH : r.trackW;
            float segLen = trackLen / (float)n;

            auto segRect = [&](int idx) -> D2D1_RECT_F {
                if (!r.vertical) {
                    float sx0 = r.trackX + idx * segLen;
                    return D2D1::RectF(sx0, r.trackY, sx0 + segLen, r.trackY + r.trackH);
                }
                float sy0 = r.trackY + idx * segLen;
                return D2D1::RectF(r.trackX, sy0, r.trackX + r.trackW, sy0 + segLen);
            };

            // Optional hover segment preview highlight
            if (scrubState.hovering && scrubState.hoverPage >= 0 && scrubState.hoverPage < n && scrubState.hoverPage != cur) {
                D2D1_RECT_F hr = segRect(scrubState.hoverPage);
                d2dRt->FillRoundedRectangle(D2D1::RoundedRect(hr, tRad * 0.7f, tRad * 0.7f), d2dScrubHoverBrush.Get());
            }

            // Active page pill
            D2D1_RECT_F ar = segRect(cur);
            float minPill = 10.0f;
            if (!r.vertical && (ar.right - ar.left) < minPill) {
                float mid = (ar.left + ar.right) * 0.5f;
                ar.left = std::clamp(mid - minPill * 0.5f, r.trackX, r.trackX + r.trackW - minPill);
                ar.right = ar.left + minPill;
            } else if (r.vertical && (ar.bottom - ar.top) < minPill) {
                float mid = (ar.top + ar.bottom) * 0.5f;
                ar.top = std::clamp(mid - minPill * 0.5f, r.trackY, r.trackY + r.trackH - minPill);
                ar.bottom = ar.top + minPill;
            }
            d2dRt->FillRoundedRectangle(D2D1::RoundedRect(ar, tRad, tRad), d2dScrubFillBrush.Get());

            // Crisp thin dividers between segments (skip when segments < 6 px so track stays clean)
            if (segLen >= 6.0f && d2dScrubDividerBrush) {
                for (int i = 1; i < n; i++) {
                    if (!r.vertical) {
                        float dx = r.trackX + i * segLen;
                        d2dRt->DrawLine(D2D1::Point2F(dx, r.trackY), D2D1::Point2F(dx, r.trackY + r.trackH),
                                        d2dScrubDividerBrush.Get(), 1.5f);
                    } else {
                        float dy = r.trackY + i * segLen;
                        d2dRt->DrawLine(D2D1::Point2F(r.trackX, dy), D2D1::Point2F(r.trackX + r.trackW, dy),
                                        d2dScrubDividerBrush.Get(), 1.5f);
                    }
                }
            }

            // Start/end page labels ("1" ... "47")
            std::wstring sFirst = std::to_wstring(cur + 1);
            std::wstring sLast = std::to_wstring(n);
            if (!r.vertical) {
                D2D1_RECT_F l1 = D2D1::RectF(r.barX + 4.0f, r.barY, r.trackX - 4.0f, r.barY + r.barH);
                D2D1_RECT_F l2 = D2D1::RectF(r.trackX + r.trackW + 4.0f, r.barY, r.barX + r.barW - 4.0f, r.barY + r.barH);
                d2dRt->DrawText(sFirst.c_str(), (UINT32)sFirst.size(), scrubFormat.Get(), l1, d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                d2dRt->DrawText(sLast.c_str(), (UINT32)sLast.size(), scrubFormat.Get(), l2, d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                int tipIdx = (scrubState.hovering && scrubState.hoverPage >= 0) ? scrubState.hoverPage : cur;
                anchorX = r.trackX + ((float)tipIdx + 0.5f) * segLen;
                anchorY = r.barY;
            } else {
                D2D1_RECT_F l1 = D2D1::RectF(r.barX, r.barY + 4.0f, r.barX + r.barW, r.trackY - 4.0f);
                D2D1_RECT_F l2 = D2D1::RectF(r.barX, r.trackY + r.trackH + 4.0f, r.barX + r.barW, r.barY + r.barH - 4.0f);
                d2dRt->DrawText(sFirst.c_str(), (UINT32)sFirst.size(), scrubFormat.Get(), l1, d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                d2dRt->DrawText(sLast.c_str(), (UINT32)sLast.size(), scrubFormat.Get(), l2, d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                int tipIdx = (scrubState.hovering && scrubState.hoverPage >= 0) ? scrubState.hoverPage : cur;
                anchorY = r.trackY + ((float)tipIdx + 0.5f) * segLen;
                anchorX = (scrubState.edge == 2) ? (r.barX + r.barW) : r.barX;
            }
        }

        // Floating tooltip preview ("22/36 : 22.jpg" or "14%") while hovering or dragging
        if ((scrubState.hovering || scrubState.dragging) && !scrubState.tooltipText.empty() && dwriteFactory) {
            float maxTipW = std::min(480.0f, (float)vpW - 40.0f);
            ComPtr<IDWriteTextLayout> tl;
            float tipW = 92.0f, tipH = 34.0f;
            if (SUCCEEDED(dwriteFactory->CreateTextLayout(
                    scrubState.tooltipText.c_str(), (UINT32)scrubState.tooltipText.size(),
                    scrubFormat.Get(), maxTipW, 40.0f, &tl)) && tl) {
                tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DWRITE_TEXT_METRICS tm{};
                tl->GetMetrics(&tm);
                tipW = std::clamp(tm.widthIncludingTrailingWhitespace + 26.0f, 64.0f, maxTipW + 26.0f);
                tipH = std::max(34.0f, tm.height + 14.0f);
                // Match layout box exactly to the drawn pill rect so horizontal & vertical centering are pixel-perfect!
                tl->SetMaxWidth(tipW);
                tl->SetMaxHeight(tipH);
            }
            float tx = 0.0f, ty = 0.0f;
            if (!r.vertical) {
                tx = std::clamp(anchorX - tipW * 0.5f, 10.0f, (float)vpW - tipW - 10.0f);
                ty = std::max(10.0f, anchorY - tipH - 10.0f);
            } else if (scrubState.edge == 2) {
                tx = anchorX + 10.0f;
                ty = std::clamp(anchorY - tipH * 0.5f, 10.0f, (float)vpH - tipH - 10.0f);
            } else {
                tx = anchorX - tipW - 10.0f;
                ty = std::clamp(anchorY - tipH * 0.5f, 10.0f, (float)vpH - tipH - 10.0f);
            }
            D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + tipW, ty + tipH), 7.0f, 7.0f);
            d2dRt->FillRoundedRectangle(tr, d2dScrubBgBrush.Get());
            d2dRt->DrawRoundedRectangle(tr, d2dScrubFillBrush.Get(), 1.4f);
            if (tl) {
                d2dRt->DrawTextLayout(D2D1::Point2F(tx, ty), tl.Get(), d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else {
                d2dRt->DrawText(scrubState.tooltipText.c_str(), (UINT32)scrubState.tooltipText.size(),
                                scrubFormat.Get(), D2D1::RectF(tx, ty, tx + tipW, ty + tipH),
                                d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
    }

    void DrawThumbScrollbarInline(float totalH, double scrollY, bool hover, bool drag, float topOffset = 0.0f) {
        if (!d2dRt || !d2dScrubBgBrush || !d2dScrubTrackBrush || !d2dMutedBrush || !d2dFgBrush) return;
        auto sb = ComputeThumbScrollbarRects(vpW, vpH, totalH, scrollY, topOffset, dpiScale);
        if (!sb.visible) return;

        // Track background + subtle 1px left divider (dark theme matching #000000 grid)
        D2D1_RECT_F barRc = D2D1::RectF(sb.barX, sb.barY, sb.barX + sb.barW, sb.barY + sb.barH);
        d2dRt->FillRectangle(barRc, d2dScrubBgBrush.Get());
        d2dRt->DrawLine(D2D1::Point2F(sb.barX + 0.5f, sb.barY),
                        D2D1::Point2F(sb.barX + 0.5f, sb.barY + sb.barH),
                        d2dScrubTrackBrush.Get(), 1.0f);

        // Top & bottom chevron indicators
        float cx = sb.barX + sb.barW * 0.5f;
        float topCy = sb.barY + 9.0f;
        float botCy = sb.barY + sb.barH - 9.0f;
        auto* capBrush = (hover || drag) ? d2dFgBrush.Get() : d2dMutedBrush.Get();
        d2dRt->DrawLine(D2D1::Point2F(cx - 3.5f, topCy + 2.0f), D2D1::Point2F(cx, topCy - 2.0f), capBrush, 1.6f);
        d2dRt->DrawLine(D2D1::Point2F(cx, topCy - 2.0f), D2D1::Point2F(cx + 3.5f, topCy + 2.0f), capBrush, 1.6f);
        d2dRt->DrawLine(D2D1::Point2F(cx - 3.5f, botCy - 2.0f), D2D1::Point2F(cx, botCy + 2.0f), capBrush, 1.6f);
        d2dRt->DrawLine(D2D1::Point2F(cx, botCy + 2.0f), D2D1::Point2F(cx + 3.5f, botCy - 2.0f), capBrush, 1.6f);

        // Rounded draggable capsule thumb
        float rad = sb.thumbW * 0.5f;
        D2D1_ROUNDED_RECT thRc = D2D1::RoundedRect(
            D2D1::RectF(sb.thumbX, sb.thumbY, sb.thumbX + sb.thumbW, sb.thumbY + sb.thumbH), rad, rad);
        auto* thumbBrush = (hover || drag) ? d2dFgBrush.Get() : d2dMutedBrush.Get();
        d2dRt->FillRoundedRectangle(thRc, thumbBrush);
    }

    void DrawThumbSearchBarInline() {
        if (!thumbSearchState.visible || !d2dRt || !d2dScrubTrackBrush || !d2dFgBrush) return;
        auto* barBg = d2dSearchBgBrush ? d2dSearchBgBrush.Get() : d2dScrubBgBrush.Get();
        auto* inpBg = d2dSearchInputBgBrush ? d2dSearchInputBgBrush.Get() : d2dCardBrush.Get();
        if (!barBg) return;
        auto r = ComputeThumbSearchBarRects(vpW, dpiScale);
        // 100% opaque dark bar covering any scrolled thumbnail content behind top 38px.
        D2D1_RECT_F barRc = D2D1::RectF(r.barX, r.barY, r.barX + r.barW, r.barY + r.barH);
        d2dRt->FillRectangle(barRc, barBg);
        d2dRt->DrawLine(D2D1::Point2F(0.0f, r.barH - 0.5f),
                        D2D1::Point2F(r.barW, r.barH - 0.5f),
                        d2dScrubTrackBrush.Get(), 1.0f);

        // Input box outline wrapping the dark Win32 child EDIT + [x] button (matches RGB(36,41,51))
        D2D1_ROUNDED_RECT inpRc = D2D1::RoundedRect(
            D2D1::RectF(r.inputX - 6.0f, r.inputY - 2.0f, r.clearX + r.clearW + 2.0f, r.inputY + r.inputH + 2.0f),
            4.0f, 4.0f);
        if (inpBg) d2dRt->FillRoundedRectangle(inpRc, inpBg);
        d2dRt->DrawRoundedRectangle(inpRc, d2dScrubTrackBrush.Get(), 1.0f);

        // [x] Clear button
        if (r.clearW > 0.0f) {
            D2D1_RECT_F clrRc = D2D1::RectF(r.clearX, r.clearY, r.clearX + r.clearW, r.clearY + r.clearH);
            if (thumbSearchState.hoverClear && d2dScrubTrackBrush) {
                d2dRt->FillRoundedRectangle(D2D1::RoundedRect(clrRc, 3.0f, 3.0f), d2dScrubTrackBrush.Get());
            }
            if (scrubFormat) {
                const wchar_t* xStr = L"\u00D7";
                d2dRt->DrawText(xStr, 1, scrubFormat.Get(), clrRc,
                                thumbSearchState.hoverClear ? d2dFgBrush.Get() : d2dMutedBrush.Get(),
                                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // Match count text
        if (scrubFormat && d2dMutedBrush && !thumbSearchState.countText.empty()) {
            D2D1_RECT_F cntRc = D2D1::RectF(r.countX, r.countY, r.countX + r.countW, r.countY + r.countH);
            d2dRt->DrawText(thumbSearchState.countText.c_str(), (UINT32)thumbSearchState.countText.size(),
                            scrubFormat.Get(), cntRc, d2dMutedBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Subfolders toggle pill
        if (r.subW > 0.0f) {
            D2D1_ROUNDED_RECT subRc = D2D1::RoundedRect(
                D2D1::RectF(r.subX, r.subY, r.subX + r.subW, r.subY + r.subH), 4.0f, 4.0f);
            auto* bg = thumbSearchState.subfolders
                ? (d2dSelBrush ? d2dSelBrush.Get() : d2dScrubFillBrush.Get())
                : (thumbSearchState.hoverSubfolders ? d2dScrubTrackBrush.Get() : d2dCardBrush.Get());
            if (bg) d2dRt->FillRoundedRectangle(subRc, bg);
            d2dRt->DrawRoundedRectangle(subRc, thumbSearchState.subfolders ? d2dFgBrush.Get() : d2dScrubTrackBrush.Get(), 1.0f);
            if (scrubFormat) {
                const wchar_t* lbl = thumbSearchState.subfolders ? L"Subfolders: ON" : L"Subfolders: OFF";
                d2dRt->DrawText(lbl, (UINT32)wcslen(lbl), scrubFormat.Get(),
                                D2D1::RectF(r.subX, r.subY, r.subX + r.subW, r.subY + r.subH),
                                d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
    }

    struct LensPageSource {
        const DecodedFrame* src = nullptr;
        float drawX0 = 0.0f;
        float drawY0 = 0.0f;
        float drawW = 0.0f;
        float drawH = 0.0f;
        int rotQuarters = 0;
    };

    void DrawLensInline(const std::vector<LensPageSource>& lensPages, uint32_t bgRgb) {
        if (!lensState.active || lensPages.empty() || !d2dFactory || !d2dRt || !d2dLensBorderBrush || !d2dLensBgBrush) return;
        float cx = lensState.cursorX;
        float cy = lensState.cursorY;
        float R = std::clamp(lensState.diameterPx * 0.5f, 40.0f, 300.0f) * dpiScale;
        float Z = std::clamp(lensState.zoom, 1.2f, 8.0f);
        if (cx + R < 0.0f || cx - R > (float)vpW || cy + R < 0.0f || cy - R > (float)vpH) return;

        if (!lensLayer) {
            if (FAILED(d2dRt->CreateLayer(nullptr, &lensLayer))) return;
        }
        ComPtr<ID2D1EllipseGeometry> ellipseGeo;
        D2D1_ELLIPSE ell = D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R);
        if (FAILED(d2dFactory->CreateEllipseGeometry(ell, &ellipseGeo)) || !ellipseGeo) return;

        D2D1_RECT_F clipRc = D2D1::RectF(cx - R - 2.0f, cy - R - 2.0f, cx + R + 2.0f, cy + R + 2.0f);
        d2dRt->PushLayer(D2D1::LayerParameters(clipRc, ellipseGeo.Get()), lensLayer.Get());

        float br = ((bgRgb >> 16) & 0xFFu) / 255.0f;
        float bg = ((bgRgb >> 8) & 0xFFu) / 255.0f;
        float bb = (bgRgb & 0xFFu) / 255.0f;
        d2dLensBgBrush->SetColor(D2D1::ColorF(br, bg, bb, 1.0f));
        d2dRt->FillRectangle(clipRc, d2dLensBgBrush.Get());

        float viewX0 = cx - R / Z;
        float viewY0 = cy - R / Z;
        float viewX1 = cx + R / Z;
        float viewY1 = cy + R / Z;

        for (const auto& p : lensPages) {
            if (!p.src || p.src->width <= 0 || p.src->height <= 0 || p.src->bgra.empty() ||
                p.drawW <= 0.0f || p.drawH <= 0.0f) {
                continue;
            }
            float ix0 = std::max(viewX0, p.drawX0);
            float iy0 = std::max(viewY0, p.drawY0);
            float ix1 = std::min(viewX1, p.drawX0 + p.drawW);
            float iy1 = std::min(viewY1, p.drawY0 + p.drawH);
            if (ix1 <= ix0 || iy1 <= iy0) continue;

            float nu0 = (ix0 - p.drawX0) / p.drawW;
            float nv0 = (iy0 - p.drawY0) / p.drawH;
            float nu1 = (ix1 - p.drawX0) / p.drawW;
            float nv1 = (iy1 - p.drawY0) / p.drawH;
            int rot = p.rotQuarters & 3;
            float suA = 0.0f, svA = 0.0f, suB = 0.0f, svB = 0.0f;
            if (rot == 0) {
                suA = nu0; svA = nv0; suB = nu1; svB = nv1;
            } else if (rot == 1) {
                suA = nv0; svA = 1.0f - nu1; suB = nv1; svB = 1.0f - nu0;
            } else if (rot == 2) {
                suA = 1.0f - nu1; svA = 1.0f - nv1; suB = 1.0f - nu0; svB = 1.0f - nv0;
            } else {
                suA = 1.0f - nv1; svA = nu0; suB = 1.0f - nv0; svB = nu1;
            }
            int sw = p.src->width;
            int sh = p.src->height;
            int sx0 = std::clamp((int)std::floor(suA * (float)sw) - 1, 0, sw - 1);
            int sy0 = std::clamp((int)std::floor(svA * (float)sh) - 1, 0, sh - 1);
            int sx1 = std::clamp((int)std::ceil(suB * (float)sw) + 1, sx0 + 1, sw);
            int sy1 = std::clamp((int)std::ceil(svB * (float)sh) + 1, sy0 + 1, sh);
            int cropW = sx1 - sx0;
            int cropH = sy1 - sy0;
            if (cropW <= 0 || cropH <= 0) continue;

            if (!lensBmp || cropW > lensBmpW || cropH > lensBmpH) {
                int newW = std::max({ 512, lensBmpW, cropW });
                int newH = std::max({ 512, lensBmpH, cropH });
                lensBmp.Reset();
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f, 96.0f);
                if (FAILED(d2dRt->CreateBitmap(D2D1::SizeU((UINT32)newW, (UINT32)newH), bp, &lensBmp)) || !lensBmp) {
                    continue;
                }
                lensBmpW = newW;
                lensBmpH = newH;
            }

            // Copy crop with 1px duplicate edge guard (when smaller than backing bitmap) + premultiply alpha for clean PNG edges.
            int copyW = (cropW < lensBmpW) ? (cropW + 1) : cropW;
            int copyH = (cropH < lensBmpH) ? (cropH + 1) : cropH;
            lensCropBuf.resize((size_t)copyW * (size_t)copyH * 4u);
            for (int y = 0; y < copyH; y++) {
                int sy = std::min(sy0 + y, sy1 - 1);
                const uint8_t* sRow = p.src->bgra.data() + (size_t)sy * (size_t)p.src->stride;
                uint8_t* dRow = lensCropBuf.data() + (size_t)y * (size_t)copyW * 4u;
                for (int x = 0; x < copyW; x++) {
                    int sx = std::min(sx0 + x, sx1 - 1);
                    const uint8_t* sp = sRow + (size_t)sx * 4u;
                    uint8_t* dp = dRow + (size_t)x * 4u;
                    uint8_t a = sp[3];
                    if (a == 255) {
                        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                    } else if (a == 0) {
                        dp[0] = dp[1] = dp[2] = dp[3] = 0;
                    } else {
                        dp[0] = (uint8_t)((sp[0] * a + 127u) / 255u);
                        dp[1] = (uint8_t)((sp[1] * a + 127u) / 255u);
                        dp[2] = (uint8_t)((sp[2] * a + 127u) / 255u);
                        dp[3] = a;
                    }
                }
            }
            D2D1_RECT_U dstU = D2D1::RectU(0, 0, (UINT32)copyW, (UINT32)copyH);
            if (FAILED(lensBmp->CopyFromMemory(&dstU, lensCropBuf.data(), (UINT32)(copyW * 4)))) continue;

            float su0 = (float)sx0 / (float)sw;
            float sv0 = (float)sy0 / (float)sh;
            float su1 = (float)sx1 / (float)sw;
            float sv1 = (float)sy1 / (float)sh;
            float scu = (su0 + su1) * 0.5f;
            float scv = (sv0 + sv1) * 0.5f;
            float dcu = scu, dcv = scv, angle = 0.0f, unrotW = 0.0f, unrotH = 0.0f;
            if (rot == 0) {
                dcu = scu; dcv = scv; angle = 0.0f;
                unrotW = (su1 - su0) * p.drawW * Z;
                unrotH = (sv1 - sv0) * p.drawH * Z;
            } else if (rot == 1) {
                dcu = 1.0f - scv; dcv = scu; angle = 90.0f;
                unrotW = (su1 - su0) * p.drawH * Z;
                unrotH = (sv1 - sv0) * p.drawW * Z;
            } else if (rot == 2) {
                dcu = 1.0f - scu; dcv = 1.0f - scv; angle = 180.0f;
                unrotW = (su1 - su0) * p.drawW * Z;
                unrotH = (sv1 - sv0) * p.drawH * Z;
            } else {
                dcu = scv; dcv = 1.0f - scu; angle = 270.0f;
                unrotW = (su1 - su0) * p.drawH * Z;
                unrotH = (sv1 - sv0) * p.drawW * Z;
            }
            float lxC = cx + ((p.drawX0 + dcu * p.drawW) - cx) * Z;
            float lyC = cy + ((p.drawY0 + dcv * p.drawH) - cy) * Z;
            D2D1_RECT_F dstRf = D2D1::RectF(lxC - unrotW * 0.5f, lyC - unrotH * 0.5f,
                                            lxC + unrotW * 0.5f, lyC + unrotH * 0.5f);
            D2D1_RECT_F srcRf = D2D1::RectF(0.0f, 0.0f, (float)cropW, (float)cropH);
            if (angle != 0.0f) {
                d2dRt->SetTransform(D2D1::Matrix3x2F::Rotation(angle, D2D1::Point2F(lxC, lyC)));
            }
            d2dRt->DrawBitmap(lensBmp.Get(), dstRf, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, srcRf);
            if (angle != 0.0f) {
                d2dRt->SetTransform(D2D1::Matrix3x2F::Identity());
            }
        }

        d2dRt->PopLayer();
        d2dRt->DrawEllipse(ell, d2dLensBorderBrush.Get(), 2.5f * dpiScale);
    }

    void DrawOsd(const std::wstring& text, int fontPx = 18,
                 const std::vector<LensPageSource>* lensPages = nullptr, uint32_t bgRgb = 0x808080) {
        bool hasLens = (lensState.active && lensPages && !lensPages->empty());
        bool hasOsd = (!text.empty() && d2dBgBrush && d2dFgBrush);
        bool hasScrub = (scrubState.visible && scrubState.edge != 0 && scrubState.totalPages > 0);
        bool hasImgSb = (imgSbVisible && imgSbTotalH > (float)vpH + 1.0f);
        if ((!hasLens && !hasOsd && !hasScrub && !hasImgSb) || !d2dRt) return;
        // Mandatory review rule: unbind D3D11 RTVs before Direct2D BeginDraw()/EndDraw()!
        ID3D11RenderTargetView* nullRtv = nullptr;
        ctx->OMSetRenderTargets(1, &nullRtv, nullptr);

        d2dRt->BeginDraw();
        if (hasLens) DrawLensInline(*lensPages, bgRgb);
        if (hasImgSb) DrawThumbScrollbarInline(imgSbTotalH, imgSbScrollY, imgSbHover, imgSbDrag);
        if (hasOsd) DrawOsdInline(text, fontPx);
        if (hasScrub) DrawScrubBarInline();
        HRESULT hrEnd = d2dRt->EndDraw();
        if (FAILED(hrEnd)) {
            LogFmt(LogLevel::Warn, "d2dRt->EndDraw failed: hr=0x%08lX", (unsigned long)hrEnd);
        }
    }

    void BeginBackBuffer(uint32_t bgRgb) {
        float r = ((bgRgb >> 16) & 0xFFu) / 255.0f;
        float g = ((bgRgb >> 8) & 0xFFu) / 255.0f;
        float b = (bgRgb & 0xFFu) / 255.0f;
        float clear[4] = { r, g, b, 1.0f };
        ctx->ClearRenderTargetView(backBufferRtv.Get(), clear);

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)vpW, (float)vpH, 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(rsNoCull.Get());
        ctx->OMSetBlendState(bsAlpha ? bsAlpha.Get() : bsOpaque.Get(), nullptr, 0xFFFFFFFF);
        ID3D11RenderTargetView* rtv = backBufferRtv.Get();
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
    }

    struct PreparedDraw {
        ComPtr<ID3D11ShaderResourceView> srv;
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        int rotQuarters = 0;
        bool forceBilinear = false;
    };

    void SampleBackBufferForDiag() {
        if (headless || !swapChain || vpW < 4 || vpH < 4) return;
        ComPtr<ID3D11Texture2D> bb;
        if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return;
        D3D11_TEXTURE2D_DESC td{};
        bb->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &staging))) return;
        ctx->CopyResource(staging.Get(), bb.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
        auto readRgb = [&](int x, int y) -> uint32_t {
            const uint8_t* p = (const uint8_t*)m.pData + (size_t)y * (size_t)m.RowPitch + (size_t)x * 4u;
            return (uint32_t(p[2]) << 16) | (uint32_t(p[1]) << 8) | uint32_t(p[0]);
        };
        lastSampleCenterRgb = readRgb(vpW / 2, vpH / 2);
        lastSampleCornerRgb = readRgb(vpW - 10, vpH - 10);
        ctx->Unmap(staging.Get(), 0);
    }

    bool PresentFrame(bool& outDeviceLost) {
        if (captureBackBufferSample) {
            SampleBackBufferForDiag();
        }
        outDeviceLost = false;
        UINT syncInt = nextPresentSyncInterval;
        nextPresentSyncInterval = 1; // One-shot override reverts to VSync=1 immediately
        HRESULT hr = swapChain->Present(syncInt, 0);
        if (IsDeviceLostHr(hr)) {
            outDeviceLost = true;
            LogFmt(LogLevel::Warn, "DXGI Present reported device lost: hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        return SUCCEEDED(hr);
    }
};

// 3. Public Renderer Methods
RendererD3D11::RendererD3D11() : impl_(std::make_unique<Impl>()) {}
RendererD3D11::~RendererD3D11() { if (impl_) impl_->ReleaseAll(); }

bool RendererD3D11::Initialize(void* hwnd, int width, int height, std::string& errOut) {
    impl_->hwnd = (HWND)hwnd;
    impl_->headless = false;
    impl_->vpW = std::max(1, width);
    impl_->vpH = std::max(1, height);
    return impl_->CreatePipeline(errOut);
}

bool RendererD3D11::InitializeDeviceOnly(std::string& errOut) {
    impl_->headless = false;
    return impl_->CreateDeviceOnly(errOut);
}

bool RendererD3D11::AttachWindow(void* hwnd, int width, int height, std::string& errOut) {
    impl_->hwnd = (HWND)hwnd;
    impl_->headless = false;
    impl_->vpW = std::max(1, width);
    impl_->vpH = std::max(1, height);
    return impl_->AttachWindowSwapChain(errOut);
}

void RendererD3D11::SetNextPresentSyncInterval(unsigned int syncInterval) {
    if (impl_) impl_->nextPresentSyncInterval = (syncInterval == 0) ? 0u : 1u;
}

bool RendererD3D11::InitializeHeadless(std::string& errOut) {
    impl_->hwnd = nullptr;
    impl_->headless = true;
    impl_->vpW = 1;
    impl_->vpH = 1;
    return impl_->CreatePipeline(errOut);
}

bool RendererD3D11::IsInitialized() const { return impl_ && impl_->device != nullptr; }
bool RendererD3D11::IsUsingWarp() const { return impl_ && impl_->usingWarp; }
int RendererD3D11::ViewportW() const { return impl_->vpW; }
int RendererD3D11::ViewportH() const { return impl_->vpH; }
D2DAbiStatus RendererD3D11::GetD2DAbiStatus() const { return impl_->d2dStatus; }
size_t RendererD3D11::VramCacheUsedBytes() const { return impl_->vramUsedBytes; }
size_t RendererD3D11::VramCachedTileCount() const { return impl_->tileCache.size(); }

void RendererD3D11::SetDiagCaptureEnabled(bool enabled) {
    if (impl_) impl_->captureBackBufferSample = enabled;
}

bool RendererD3D11::GetLastDiagBackBufferRgb(uint32_t& outCenterRgb, uint32_t& outCornerRgb) const {
    if (!impl_ || !impl_->device || impl_->headless) return false;
    outCenterRgb = impl_->lastSampleCenterRgb;
    outCornerRgb = impl_->lastSampleCornerRgb;
    return true;
}

void RendererD3D11::SetScrubBarState(const ScrubBarState& state) {
    if (impl_) impl_->scrubState = state;
}

void RendererD3D11::SetZoomLensState(const ZoomLensState& state) {
    if (impl_) impl_->lensState = state;
}

void RendererD3D11::SetThumbScrollbarState(bool hovering, bool dragging) {
    if (impl_) {
        impl_->thumbSbHover = hovering;
        impl_->thumbSbDrag = dragging;
    }
}

void RendererD3D11::SetThumbSearchBarState(const ThumbSearchBarState& state) {
    if (impl_) impl_->thumbSearchState = state;
}

void RendererD3D11::SetImageScrollbarState(bool visible, float totalH, double scrollY, bool hovering, bool dragging) {
    if (impl_) {
        impl_->imgSbVisible = visible;
        impl_->imgSbTotalH = totalH;
        impl_->imgSbScrollY = scrollY;
        impl_->imgSbHover = hovering;
        impl_->imgSbDrag = dragging;
    }
}

ThumbSearchBarRects ComputeThumbSearchBarRects(int viewW, float dpiScale) {
    float s = std::clamp(dpiScale, 1.0f, 3.0f);
    ThumbSearchBarRects r{};
    r.barX = 0.0f;
    r.barY = 0.0f;
    r.barW = (float)std::max(1, viewW);
    r.barH = kThumbSearchBarHeightPx * s;

    float pad = 10.0f * s;
    r.subW = 116.0f * s;
    r.subH = 26.0f * s;
    r.subY = (r.barH - r.subH) * 0.5f;
    r.subX = std::max(pad, r.barW - pad - r.subW);

    r.countW = 92.0f * s;
    r.countH = 26.0f * s;
    r.countY = r.subY;
    r.countX = std::max(pad, r.subX - 8.0f * s - r.countW);

    r.clearW = 24.0f * s;
    r.clearH = 22.0f * s;
    r.clearY = (r.barH - r.clearH) * 0.5f;
    r.clearX = std::max(pad + 60.0f * s, r.countX - 12.0f * s - r.clearW);

    r.inputX = pad + 6.0f * s;
    r.inputH = 22.0f * s;
    r.inputY = (r.barH - r.inputH) * 0.5f;
    r.inputW = std::max(40.0f * s, r.clearX - r.inputX - 4.0f * s);
    return r;
}

ThumbScrollbarRects ComputeThumbScrollbarRects(int viewW, int viewH, float totalH, double scrollY, float topOffset, float dpiScale) {
    float s = std::clamp(dpiScale, 1.0f, 3.0f);
    ThumbScrollbarRects out{};
    float clampedTop = std::clamp(topOffset, 0.0f, (float)std::max(0, viewH));
    float visH = (float)viewH - clampedTop;
    if (viewW < 64 || visH < 64.0f || totalH <= (float)viewH + 1.0f) return out;
    out.visible = true;
    out.barW = kThumbScrollbarWidthPx * s;
    out.barX = (float)viewW - out.barW;
    out.barY = clampedTop;
    out.barH = visH;

    float capH = 18.0f * s;
    out.trackX = out.barX;
    out.trackY = out.barY + capH;
    out.trackW = out.barW;
    out.trackH = std::max(20.0f * s, out.barH - capH * 2.0f);

    double maxScroll = std::max(1.0, (double)totalH - (double)viewH);
    double visFrac = std::clamp((double)visH / std::max(1.0, (double)totalH - (double)clampedTop), 0.0, 1.0);
    out.thumbW = 8.0f * s;
    out.thumbX = out.barX + (out.barW - out.thumbW) * 0.5f;
    out.thumbH = std::clamp((float)((double)out.trackH * visFrac), 36.0f * s, out.trackH);
    double frac = std::clamp(scrollY / maxScroll, 0.0, 1.0);
    out.thumbY = out.trackY + (float)(frac * (double)(out.trackH - out.thumbH));
    return out;
}

ScrubBarRects ComputeScrubBarRects(int vpW, int vpH, int edge, float dpiScale) {
    float s = std::clamp(dpiScale, 1.0f, 3.0f);
    ScrubBarRects out{};
    if (edge == 1) {
        // Full-width docked bottom bar (double track height: 24 px inside 54 px bar at 100% DPI)
        out.barX = 0.0f;
        out.barW = std::max(120.0f * s, (float)vpW);
        out.barH = 54.0f * s;
        out.barY = (float)vpH - out.barH;
        float labelPad = 56.0f * s;
        out.trackX = out.barX + labelPad;
        out.trackW = std::max(40.0f * s, out.barW - labelPad * 2.0f);
        out.trackH = 24.0f * s;
        out.trackY = out.barY + (out.barH - out.trackH) * 0.5f;
        out.vertical = false;
    } else if (edge == 2 || edge == 3) {
        // Full-height docked left or right vertical bar (double track width: 24 px inside 54 px bar at 100% DPI)
        out.barW = 54.0f * s;
        out.barH = std::max(120.0f * s, (float)vpH);
        out.barX = (edge == 2) ? 0.0f : ((float)vpW - out.barW);
        out.barY = 0.0f;
        float labelPad = 36.0f * s;
        out.trackW = 24.0f * s;
        out.trackX = out.barX + (out.barW - out.trackW) * 0.5f;
        out.trackY = out.barY + labelPad;
        out.trackH = std::max(40.0f, out.barH - labelPad * 2.0f);
        out.vertical = true;
    }
    return out;
}

void RendererD3D11::InvalidateAllVramTiles() {
    impl_->ClearTileCache();
}

void RendererD3D11::EvictPageKeys(const std::vector<uint64_t>& pageKeys) {
    if (!impl_ || pageKeys.empty() || impl_->tileCache.empty()) return;
    std::unordered_set<uint64_t> dropSet(pageKeys.begin(), pageKeys.end());
    for (auto it = impl_->tileCache.begin(); it != impl_->tileCache.end(); ) {
        if (dropSet.count(it->first.pageKey) != 0) {
            impl_->vramUsedBytes = SubtractBytesClamped(impl_->vramUsedBytes, it->second.vramBytes);
            it = impl_->tileCache.erase(it);
        } else {
            ++it;
        }
    }
}

void RendererD3D11::SetDpiScale(float scale) {
    if (!impl_) return;
    float clamped = std::clamp(scale, 1.0f, 3.0f);
    if (std::fabs(clamped - impl_->dpiScale) < 0.001f) return;
    impl_->dpiScale = clamped;
    impl_->EnsureDpiTextFormats();
}

float RendererD3D11::DpiScale() const {
    return impl_ ? impl_->dpiScale : 1.0f;
}

bool RendererD3D11::Resize(int width, int height, bool& outDeviceLost) {
    outDeviceLost = false;
    if (!impl_->device || impl_->headless) return true;
    if (!impl_->swapChain) {
        outDeviceLost = true;
        return false;
    }
    int nw = std::max(1, width);
    int nh = std::max(1, height);
    if (nw == impl_->vpW && nh == impl_->vpH && impl_->backBufferRtv) return true;
    int oldW = impl_->vpW;
    int oldH = impl_->vpH;
    impl_->ReleaseBackBuffer();
    HRESULT hr = impl_->swapChain->ResizeBuffers(0, (UINT)nw, (UINT)nh, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        impl_->vpW = oldW;
        impl_->vpH = oldH;
        outDeviceLost = IsDeviceLostHr(hr);
        LogFmt(LogLevel::Warn, "SwapChain ResizeBuffers(%dx%d) failed: hr=0x%08lX deviceLost=%d",
               nw, nh, (unsigned long)hr, outDeviceLost ? 1 : 0);
        return false;
    }
    std::string err;
    if (!impl_->CreateBackBufferAndD2D(err)) {
        impl_->vpW = oldW;
        impl_->vpH = oldH;
        outDeviceLost = true;
        LogFmt(LogLevel::Warn, "CreateBackBufferAndD2D after resize(%dx%d) failed: %s",
               nw, nh, err.c_str());
        return false;
    }
    impl_->vpW = nw;
    impl_->vpH = nh;
    return true;
}

bool RendererD3D11::RecreateDevice(std::string& errOut) {
    Log(LogLevel::Warn, "RecreateDevice(): rebuilding D3D11/D2D pipeline and clearing VRAM tile cache");
    impl_->ReleaseAll();
    if (!impl_->headless && impl_->hwnd) {
        RECT rc{};
        if (GetClientRect(impl_->hwnd, &rc)) {
            impl_->vpW = std::max(1, (int)(rc.right - rc.left));
            impl_->vpH = std::max(1, (int)(rc.bottom - rc.top));
        }
    }
    return impl_->CreatePipeline(errOut);
}

namespace {

const DecodedFrame* ResolveActivePageFrame(const PageInput& pg) {
    if (pg.animFrameOverride) return pg.animFrameOverride;
    if (pg.frame && pg.frame->anim && !pg.frame->anim->frames.empty()) {
        int total = 1 + (int)pg.frame->anim->frames.size();
        int idx = ((pg.animFrameIdx % total) + total) % total;
        return (idx == 0) ? pg.frame.get() : &pg.frame->anim->frames[(size_t)(idx - 1)];
    }
    return pg.frame.get();
}

} // namespace

bool RendererD3D11::RenderSinglePage(
    const PageInput& page,
    int dstW,
    int dstH,
    double scrollX,
    double scrollY,
    const RenderSettings& settings,
    const std::wstring& osdText,
    bool& outDeviceLost)
{
    outDeviceLost = false;
    if (!impl_->device || impl_->headless || !impl_->swapChain || !impl_->backBufferRtv) {
        if (!impl_->headless) outDeviceLost = true;
        return false;
    }
    impl_->frameCounter++;

    // Phase A: Build/fetch all visible resampled tiles FIRST (RunFullscreenPass binds offscreen RTVs & viewports!).
    std::vector<Impl::PreparedDraw> draws;
    std::vector<Impl::LensPageSource> lensPages;
    if (page.frame && !page.frame->bgra.empty() && dstW > 0 && dstH > 0) {
        int rot = (int)(page.rotation & 3u);
        bool odd = (rot == 1 || rot == 3);
        int preW = odd ? dstH : dstW;
        int preH = odd ? dstW : dstH;
        double drawX0 = (dstW < impl_->vpW) ? std::floor((impl_->vpW - dstW) * 0.5) : -std::floor(scrollX);
        double drawY0 = (dstH < impl_->vpH) ? std::floor((impl_->vpH - dstH) * 0.5) : -std::floor(scrollY);
        const DecodedFrame* lensSrc = ResolveActivePageFrame(page);
        if (lensSrc && !lensSrc->bgra.empty()) {
            lensPages.push_back({ lensSrc, (float)drawX0, (float)drawY0, (float)dstW, (float)dstH, rot });
        }

        auto pushRotatedRect = [&](ID3D11ShaderResourceView* srv, double yStart, double yLen, bool forceBilinear = false) {
            float tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;
            if (rot == 0) {
                tx0 = (float)drawX0; tx1 = (float)(drawX0 + dstW);
                ty0 = (float)(drawY0 + yStart); ty1 = (float)(ty0 + yLen);
            } else if (rot == 1) {
                tx0 = (float)(drawX0 + dstW - (yStart + yLen));
                tx1 = (float)(drawX0 + dstW - yStart);
                ty0 = (float)drawY0; ty1 = (float)(drawY0 + dstH);
            } else if (rot == 2) {
                tx0 = (float)drawX0; tx1 = (float)(drawX0 + dstW);
                ty0 = (float)(drawY0 + dstH - (yStart + yLen));
                ty1 = (float)(drawY0 + dstH - yStart);
            } else {
                tx0 = (float)(drawX0 + yStart);
                tx1 = (float)(drawX0 + yStart + yLen);
                ty0 = (float)drawY0; ty1 = (float)(drawY0 + dstH);
            }
            if (ty1 < 0.0f || ty0 > (float)impl_->vpH || tx1 < 0.0f || tx0 > (float)impl_->vpW) return;
            draws.push_back({ srv, tx0, ty0, tx1, ty1, rot, forceBilinear });
        };

        if (page.animFrameOverride || (page.frame->anim && !page.frame->anim->frames.empty())) {
            if (auto* asrv = impl_->GetOrBuildAnimFrameSrv(page, preW, preH, settings, 0)) {
                pushRotatedRect(asrv, 0.0, (double)preH, (preW > 4096 || preH > 4096));
            }
        } else {
            bool usedZoomFallback = false;
            if (settings.interactiveZoom) {
                int bw = 0, bh = 0;
                std::vector<const CachedTile*> cached;
                int visPreY0 = (rot == 0) ? std::max(0, (int)std::floor(-drawY0)) : 0;
                int visPreY1 = (rot == 0) ? std::min(preH, (int)std::ceil((double)impl_->vpH - drawY0)) : preH;
                if (impl_->FindBestZoomFallbackTiles(page.pageKey, preW, preH, visPreY0, visPreY1, settings, bw, bh, cached)) {
                    double sy = (double)preH / (double)bh;
                    for (const CachedTile* ct : cached) {
                        if (!ct || !ct->srv) continue;
                        pushRotatedRect(ct->srv.Get(), (double)ct->dstY0 * sy, (double)ct->dstH * sy);
                    }
                    usedZoomFallback = !draws.empty();
                }
            }
            if (!usedZoomFallback) {
                int buildW = preW;
                int buildH = preH;
                bool cappedBuild = (preW > 16384);
                if (cappedBuild) {
                    buildW = 16384;
                    buildH = std::max(1, (int)std::lround((double)preH * (16384.0 / (double)preW)));
                }
                double sy = cappedBuild ? ((double)preH / (double)buildH) : 1.0;
                auto slices = PlanVerticalTiles(page.frame->width, page.frame->height, buildW, buildH);
                for (const auto& s : slices) {
                    CachedTile* ct = impl_->GetOrBuildTile(page, nullptr, nullptr, buildW, buildH, s, (int)slices.size(), settings);
                    if (!ct || !ct->srv) continue;
                    pushRotatedRect(ct->srv.Get(), (double)s.dstY0 * sy, (double)s.dstH * sy, cappedBuild);
                }
            }
        }
    }

    // Phase B: Bind backBufferRtv + full viewport + clear, THEN draw cached quads.
    impl_->BeginBackBuffer(settings.bgColorRgb);
    for (const auto& d : draws) {
        impl_->DrawQuad(d.srv.Get(), d.x0, d.y0, d.x1, d.y1, settings.interactiveZoom || d.forceBilinear, d.rotQuarters);
    }

    impl_->DrawOsd(osdText, settings.osdFontSize, &lensPages, settings.bgColorRgb);
    return impl_->PresentFrame(outDeviceLost);
}

bool RendererD3D11::RenderTwoPageSpread(
    const PageInput& leftPage,
    const PageInput& rightPage,
    int leftDstW,
    int leftDstH,
    int rightDstW,
    int rightDstH,
    int gapPx,
    double scrollX,
    double scrollY,
    const RenderSettings& settings,
    const std::wstring& osdText,
    bool& outDeviceLost)
{
    outDeviceLost = false;
    if (!impl_->device || impl_->headless || !impl_->swapChain || !impl_->backBufferRtv) {
        if (!impl_->headless) outDeviceLost = true;
        return false;
    }
    impl_->frameCounter++;

    bool hasL = (leftPage.frame && leftDstW > 0 && leftDstH > 0);
    bool hasR = (rightPage.frame && rightDstW > 0 && rightDstH > 0);
    int gap = (hasL && hasR) ? std::max(0, gapPx) : 0;
    int totalW = (hasL ? leftDstW : 0) + gap + (hasR ? rightDstW : 0);
    int totalH = std::max(hasL ? leftDstH : 0, hasR ? rightDstH : 0);

    double baseX = (totalW < impl_->vpW) ? std::floor((impl_->vpW - totalW) * 0.5) : -std::floor(scrollX);
    double baseY = (totalH < impl_->vpH) ? std::floor((impl_->vpH - totalH) * 0.5) : -std::floor(scrollY);

    std::vector<Impl::PreparedDraw> draws;
    std::vector<Impl::LensPageSource> lensPages;
    auto collectOne = [&](const PageInput& pg, int dw, int dh, double px0, double py0, int animSlotIdx) {
        if (!pg.frame || dw <= 0 || dh <= 0) return;
        int rot = (int)(pg.rotation & 3u);
        const DecodedFrame* lensSrc = ResolveActivePageFrame(pg);
        if (lensSrc && !lensSrc->bgra.empty()) {
            lensPages.push_back({ lensSrc, (float)px0, (float)py0, (float)dw, (float)dh, rot });
        }
        bool odd = (rot == 1 || rot == 3);
        int preW = odd ? dh : dw;
        int preH = odd ? dw : dh;
        auto pushRot = [&](ID3D11ShaderResourceView* srv, double yStart, double yLen, bool forceBilinear = false) {
            float tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;
            if (rot == 0) {
                tx0 = (float)px0; tx1 = (float)(px0 + dw);
                ty0 = (float)(py0 + yStart); ty1 = (float)(ty0 + yLen);
            } else if (rot == 1) {
                tx0 = (float)(px0 + dw - (yStart + yLen));
                tx1 = (float)(px0 + dw - yStart);
                ty0 = (float)py0; ty1 = (float)(py0 + dh);
            } else if (rot == 2) {
                tx0 = (float)px0; tx1 = (float)(px0 + dw);
                ty0 = (float)(py0 + dh - (yStart + yLen));
                ty1 = (float)(py0 + dh - yStart);
            } else {
                tx0 = (float)(px0 + yStart);
                tx1 = (float)(px0 + yStart + yLen);
                ty0 = (float)py0; ty1 = (float)(py0 + dh);
            }
            if (ty1 < 0.0f || ty0 > (float)impl_->vpH || tx1 < 0.0f || tx0 > (float)impl_->vpW) return;
            draws.push_back({ srv, tx0, ty0, tx1, ty1, rot, forceBilinear });
        };
        if (pg.animFrameOverride || (pg.frame->anim && !pg.frame->anim->frames.empty())) {
            if (auto* asrv = impl_->GetOrBuildAnimFrameSrv(pg, preW, preH, settings, animSlotIdx)) {
                pushRot(asrv, 0.0, (double)preH, (preW > 4096 || preH > 4096));
            }
            return;
        }
        if (settings.interactiveZoom) {
            int bw = 0, bh = 0;
            std::vector<const CachedTile*> cached;
            int visPreY0 = (rot == 0) ? std::max(0, (int)std::floor(-py0)) : 0;
            int visPreY1 = (rot == 0) ? std::min(preH, (int)std::ceil((double)impl_->vpH - py0)) : preH;
            if (impl_->FindBestZoomFallbackTiles(pg.pageKey, preW, preH, visPreY0, visPreY1, settings, bw, bh, cached)) {
                double sy = (double)preH / (double)bh;
                size_t before = draws.size();
                for (const CachedTile* ct : cached) {
                    if (!ct || !ct->srv) continue;
                    pushRot(ct->srv.Get(), (double)ct->dstY0 * sy, (double)ct->dstH * sy);
                }
                if (draws.size() > before) return;
            }
        }
        int buildW = preW;
        int buildH = preH;
        bool cappedBuild = (preW > 16384);
        if (cappedBuild) {
            buildW = 16384;
            buildH = std::max(1, (int)std::lround((double)preH * (16384.0 / (double)preW)));
        }
        double sy = cappedBuild ? ((double)preH / (double)buildH) : 1.0;
        auto slices = PlanVerticalTiles(pg.frame->width, pg.frame->height, buildW, buildH);
        for (const auto& s : slices) {
            CachedTile* ct = impl_->GetOrBuildTile(pg, nullptr, nullptr, buildW, buildH, s, (int)slices.size(), settings);
            if (!ct || !ct->srv) continue;
            pushRot(ct->srv.Get(), (double)s.dstY0 * sy, (double)s.dstH * sy, cappedBuild);
        }
    };

    if (hasL) {
        double ly = baseY + std::floor((totalH - leftDstH) * 0.5);
        collectOne(leftPage, leftDstW, leftDstH, baseX, ly, 0);
    }
    if (hasR) {
        double rx = baseX + (hasL ? (double)(leftDstW + gap) : 0.0);
        double ry = baseY + std::floor((totalH - rightDstH) * 0.5);
        collectOne(rightPage, rightDstW, rightDstH, rx, ry, 1);
    }

    impl_->BeginBackBuffer(settings.bgColorRgb);
    for (const auto& d : draws) {
        impl_->DrawQuad(d.srv.Get(), d.x0, d.y0, d.x1, d.y1, settings.interactiveZoom || d.forceBilinear, d.rotQuarters);
    }
    impl_->DrawOsd(osdText, settings.osdFontSize, &lensPages, settings.bgColorRgb);
    return impl_->PresentFrame(outDeviceLost);
}

bool RendererD3D11::RenderWebtoonStrip(
    const std::vector<PageInput>& pages,
    const std::vector<WebtoonLayoutItem>& layout,
    int targetW,
    double scrollY,
    const RenderSettings& settings,
    const std::wstring& osdText,
    bool& outDeviceLost,
    double scrollX)
{
    outDeviceLost = false;
    if (!impl_->device || impl_->headless || !impl_->swapChain || !impl_->backBufferRtv) {
        if (!impl_->headless) outDeviceLost = true;
        return false;
    }
    impl_->frameCounter++;

    // Phase A: Build/fetch all visible resampled tiles FIRST (RunFullscreenPass binds offscreen RTVs & viewports!).
    std::vector<Impl::PreparedDraw> draws;
    std::vector<Impl::LensPageSource> lensPages;
    double drawX0 = (targetW < impl_->vpW) ? std::floor((impl_->vpW - targetW) * 0.5) : -std::floor(scrollX);
    double viewTop = std::floor(scrollY);

    for (size_t i = 0; i < layout.size(); i++) {
        const auto& item = layout[i];
        if (item.pageIndex < 0 || item.pageIndex >= (int)pages.size()) continue;
        double py0 = (double)item.yTop - viewTop;
        double py1 = (double)(item.yTop + item.scaledH) - viewTop;
        if (py1 < -32.0 || py0 > (double)impl_->vpH + 32.0) continue;

        const auto& pg = pages[item.pageIndex];
        if (!pg.frame || pg.frame->bgra.empty()) continue;

        const DecodedFrame* prevF = (item.pageIndex > 0) ? pages[item.pageIndex - 1].frame.get() : nullptr;
        const DecodedFrame* nextF = (item.pageIndex + 1 < (int)pages.size()) ? pages[item.pageIndex + 1].frame.get() : nullptr;

        int dstW = item.scaledW;
        int dstH = (int)std::min<int64_t>(item.scaledH, 200000); // Per-page safety ceiling
        const DecodedFrame* lensSrc = ResolveActivePageFrame(pg);
        if (lensSrc && !lensSrc->bgra.empty()) {
            lensPages.push_back({ lensSrc, (float)drawX0, (float)py0, (float)dstW, (float)dstH, 0 });
        }
        if (pg.animSlotIdx >= 0 &&
            (pg.animFrameOverride || (pg.frame->anim && !pg.frame->anim->frames.empty()))) {
            if (auto* asrv = impl_->GetOrBuildAnimFrameSrv(pg, dstW, dstH, settings, pg.animSlotIdx)) {
                draws.push_back({ asrv, (float)drawX0, (float)py0, (float)(drawX0 + dstW), (float)(py0 + dstH), 0, (dstW > 4096 || dstH > 4096) });
            }
            continue;
        }
        if (settings.interactiveZoom) {
            int bw = 0, bh = 0;
            std::vector<const CachedTile*> cached;
            int visY0 = std::max(0, (int)std::floor(-py0));
            int visY1 = std::min(dstH, (int)std::ceil((double)impl_->vpH - py0));
            if (impl_->FindBestZoomFallbackTiles(pg.pageKey, dstW, dstH, visY0, visY1, settings, bw, bh, cached)) {
                double sy = (double)dstH / (double)bh;
                size_t before = draws.size();
                for (const CachedTile* ct : cached) {
                    if (!ct || !ct->srv) continue;
                    float ty0 = (float)(py0 + (double)ct->dstY0 * sy);
                    float ty1 = (float)(ty0 + (double)ct->dstH * sy);
                    if (ty1 < -16.0f || ty0 > (float)impl_->vpH + 16.0f) continue;
                    draws.push_back({ ct->srv, (float)drawX0, ty0, (float)(drawX0 + dstW), ty1 });
                }
                if (draws.size() > before) continue;
            }
        }
        int buildW = dstW;
        int buildH = dstH;
        bool cappedBuild = (dstW > 16384);
        if (cappedBuild) {
            buildW = 16384;
            buildH = std::max(1, (int)std::lround((double)dstH * (16384.0 / (double)dstW)));
        }
        double sy = cappedBuild ? ((double)dstH / (double)buildH) : 1.0;
        auto slices = PlanVerticalTiles(pg.frame->width, pg.frame->height, buildW, buildH);
        for (const auto& s : slices) {
            float ty0 = (float)(py0 + (double)s.dstY0 * sy);
            float ty1 = (float)(ty0 + (double)s.dstH * sy);
            if (ty1 < -16.0f || ty0 > (float)impl_->vpH + 16.0f) continue;

            CachedTile* ct = impl_->GetOrBuildTile(pg, prevF, nextF, buildW, buildH, s, (int)slices.size(), settings);
            if (!ct || !ct->srv) continue;
            draws.push_back({ ct->srv, (float)drawX0, ty0, (float)(drawX0 + dstW), ty1, 0, cappedBuild });
        }
    }

    // Phase B: Bind backBufferRtv + full viewport + clear, THEN draw cached quads.
    impl_->BeginBackBuffer(settings.bgColorRgb);
    for (const auto& d : draws) {
        impl_->DrawQuad(d.srv.Get(), d.x0, d.y0, d.x1, d.y1, settings.interactiveZoom || d.forceBilinear);
    }

    impl_->DrawOsd(osdText, settings.osdFontSize, &lensPages, settings.bgColorRgb);
    return impl_->PresentFrame(outDeviceLost);
}

void RendererD3D11::ClearThumbTextures() {
    if (impl_) impl_->ClearThumbCache();
}

void RendererD3D11::ClearAnimSlot(int slotIdx) {
    if (!impl_) return;
    if (slotIdx < 0 || slotIdx >= Impl::kMaxAnimSlots) return;
    impl_->animSlots[slotIdx].Reset();
}

void RendererD3D11::ClearAnimSlots() {
    if (!impl_) return;
    for (int i = 0; i < Impl::kMaxAnimSlots; i++) impl_->animSlots[i].Reset();
}

bool RendererD3D11::RenderThumbnailGrid(
    const std::vector<ThumbCellInput>& items,
    const ThumbGridLayout& layout,
    double scrollY,
    const RenderSettings& settings,
    const std::wstring& osdText,
    bool& outDeviceLost)
{
    outDeviceLost = false;
    if (!impl_->device || impl_->headless || !impl_->swapChain || !impl_->backBufferRtv) {
        if (!impl_->headless) outDeviceLost = true;
        return false;
    }
    impl_->frameCounter++;

    float sy = (float)std::floor(scrollY);
    float vh = (float)impl_->vpH;

    // 1. Collect visible image quads & upload newly decoded thumbnail textures
    struct VisQuad {
        ComPtr<ID3D11ShaderResourceView> srv;
        float x0, y0, x1, y1;
    };
    std::vector<VisQuad> quads;
    std::vector<int> visIndices;
    quads.reserve(40);
    visIndices.reserve(40);

    size_t count = std::min(items.size(), layout.cells.size());
    for (size_t i = 0; i < count; i++) {
        const auto& c = layout.cells[i];
        float cy0 = c.cellY - sy;
        float cy1 = cy0 + c.cellH;
        if (cy1 < -8.0f || cy0 > vh + 8.0f) continue;
        visIndices.push_back((int)i);

        const auto& it = items[i];
        if (!it.frame || it.frame->bgra.empty() || it.frame->width <= 0 || it.frame->height <= 0) continue;
        auto* tex = impl_->GetOrUploadThumb(it.thumbKey, *it.frame);
        if (!tex || !tex->srv) continue;

        double fitScale = std::min((double)c.imgBoxW / (double)tex->w, (double)c.imgBoxH / (double)tex->h);
        fitScale = std::max(0.01, fitScale);
        float dw = (float)(tex->w * fitScale);
        float dh = (float)(tex->h * fitScale);
        float ix0 = c.imgBoxX + (c.imgBoxW - dw) * 0.5f;
        float iy0 = c.imgBoxY - sy + (c.imgBoxH - dh) * 0.5f;
        quads.push_back({ tex->srv, ix0, iy0, ix0 + dw, iy0 + dh });
    }

    // 2. Pure black background (MangaMeeya parity: thumbnails + white text directly on #000000)
    impl_->BeginBackBuffer(0x000000u);

    // 3. Draw thumbnail image quads first
    for (const auto& q : quads) {
        impl_->DrawQuad(q.srv.Get(), q.x0, q.y0, q.x1, q.y1, true);
    }

    // 4. Single Direct2D pass: vector folder icon, bold readable JP/CJK labels, hover(blue)/lastVisited(white) outlines, optional flash OSD
    if (impl_->d2dRt) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        impl_->ctx->OMSetRenderTargets(1, &nullRtv, nullptr);

        impl_->d2dRt->BeginDraw();
        for (int idx : visIndices) {
            const auto& c = layout.cells[idx];
            const auto& it = items[idx];
            float y0 = c.cellY - sy;
            D2D1_RECT_F cardRect = D2D1::RectF(c.cellX, y0, c.cellX + c.cellW, y0 + c.cellH);
            D2D1_RECT_F imgRect = D2D1::RectF(c.imgBoxX, c.imgBoxY - sy, c.imgBoxX + c.imgBoxW, c.imgBoxY - sy + c.imgBoxH);
            D2D1_RECT_F lblRect = D2D1::RectF(c.labelX, c.labelY - sy, c.labelX + c.labelW, c.labelY - sy + c.labelH);

            // Empty folder -> crisp Windows-style yellow folder vector icon (instead of "[Folder]" text)
            if (!it.frame || it.frame->bgra.empty()) {
                if (it.isFolder && impl_->d2dFolderBodyBrush && impl_->d2dFolderTabBrush && impl_->d2dFolderStrokeBrush) {
                    float fw = std::min(c.imgBoxW * 0.62f, 130.0f);
                    float fh = fw * 0.74f;
                    float fx = imgRect.left + (c.imgBoxW - fw) * 0.5f;
                    float fy = imgRect.top + (c.imgBoxH - fh) * 0.5f;
                    float tabH = fh * 0.16f;
                    D2D1_ROUNDED_RECT tabRect = D2D1::RoundedRect(
                        D2D1::RectF(fx, fy, fx + fw * 0.40f, fy + tabH + 4.0f), 3.0f, 3.0f);
                    D2D1_ROUNDED_RECT bodyRect = D2D1::RoundedRect(
                        D2D1::RectF(fx, fy + tabH, fx + fw, fy + fh), 4.0f, 4.0f);
                    impl_->d2dRt->FillRoundedRectangle(tabRect, impl_->d2dFolderTabBrush.Get());
                    impl_->d2dRt->DrawRoundedRectangle(tabRect, impl_->d2dFolderStrokeBrush.Get(), 1.5f);
                    impl_->d2dRt->FillRoundedRectangle(bodyRect, impl_->d2dFolderBodyBrush.Get());
                    impl_->d2dRt->DrawRoundedRectangle(bodyRect, impl_->d2dFolderStrokeBrush.Get(), 1.5f);
                } else if (impl_->thumbFormat && impl_->d2dMutedBrush) {
                    const wchar_t* ph = L"...";
                    impl_->d2dRt->DrawText(ph, 3, impl_->thumbFormat.Get(), imgRect,
                                           impl_->d2dMutedBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }

            // Crisp readable white caption directly on pure black (no gray label box)
            if (impl_->thumbFormat && impl_->d2dFgBrush && !it.label.empty()) {
                D2D1_RECT_F padLbl = D2D1::RectF(lblRect.left + 3.0f, lblRect.top, lblRect.right - 3.0f, lblRect.bottom);
                impl_->d2dRt->DrawText(it.label.c_str(), (UINT32)it.label.size(), impl_->thumbFormat.Get(), padLbl,
                                       impl_->d2dFgBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            // Relative subfolder pill on recursive Ctrl+F search matches
            if (!it.subLabel.empty() && impl_->badgeFormat && impl_->d2dBgBrush && impl_->d2dMutedBrush) {
                float tagH = 18.0f * impl_->dpiScale;
                D2D1_RECT_F tagRc = D2D1::RectF(imgRect.left + 4.0f, imgRect.top + 4.0f,
                                                imgRect.right - 4.0f, std::min(imgRect.bottom, imgRect.top + 4.0f + tagH));
                impl_->d2dRt->FillRoundedRectangle(D2D1::RoundedRect(tagRc, 3.0f, 3.0f), impl_->d2dBgBrush.Get());
                D2D1_RECT_F txtRc = D2D1::RectF(tagRc.left + 4.0f, tagRc.top, tagRc.right - 4.0f, tagRc.bottom);
                impl_->d2dRt->DrawText(it.subLabel.c_str(), (UINT32)it.subLabel.size(), impl_->badgeFormat.Get(),
                                       txtRc, impl_->d2dMutedBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            // Outline ONLY on hovered/selected (blue) or backed-out lastVisited (white) item!
            if (it.selected && impl_->d2dSelBrush) {
                impl_->d2dRt->DrawRectangle(cardRect, impl_->d2dSelBrush.Get(), 3.0f);
            } else if (it.lastVisited && impl_->d2dLastVisitedBrush) {
                impl_->d2dRt->DrawRectangle(cardRect, impl_->d2dLastVisitedBrush.Get(), 3.0f);
            }
        }

        if (impl_->thumbSearchState.visible && items.empty() && !impl_->thumbSearchState.emptyMessage.empty() &&
            impl_->thumbFormat && impl_->d2dMutedBrush) {
            float barH = kThumbSearchBarHeightPx * impl_->dpiScale;
            D2D1_RECT_F empRc = D2D1::RectF(24.0f, barH + 40.0f * impl_->dpiScale,
                                            (float)impl_->vpW - 24.0f, (float)impl_->vpH - 24.0f);
            impl_->d2dRt->DrawText(impl_->thumbSearchState.emptyMessage.c_str(),
                                   (UINT32)impl_->thumbSearchState.emptyMessage.size(),
                                   impl_->thumbFormat.Get(), empRc,
                                   impl_->d2dMutedBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        float sbTop = impl_->thumbSearchState.visible ? (kThumbSearchBarHeightPx * impl_->dpiScale) : 0.0f;
        impl_->DrawThumbScrollbarInline(layout.totalH, scrollY, impl_->thumbSbHover, impl_->thumbSbDrag, sbTop);
        impl_->DrawThumbSearchBarInline();
        if (!osdText.empty()) {
            impl_->DrawOsdInline(osdText, settings.osdFontSize);
        }
        HRESULT hrEnd = impl_->d2dRt->EndDraw();
        if (FAILED(hrEnd)) {
            LogFmt(LogLevel::Warn, "RenderThumbnailGrid d2dRt->EndDraw failed: hr=0x%08lX", (unsigned long)hrEnd);
        }
    }

    (void)settings;
    return impl_->PresentFrame(outDeviceLost);
}

bool RendererD3D11::ResampleToBgraForTest(
    const DecodedFrame& src,
    const DecodedFrame* prevNeighbor,
    const DecodedFrame* nextNeighbor,
    int dstW,
    int dstH,
    const RenderSettings& settings,
    std::vector<uint8_t>& outBgra,
    std::string& errOut)
{
    if (!impl_->device) { errOut = "renderer not initialized"; return false; }
    if (src.width <= 0 || src.height <= 0 || dstW <= 0 || dstH <= 0) { errOut = "invalid dimensions"; return false; }

    outBgra.assign((size_t)dstW * (size_t)dstH * 4u, 0);
    auto slices = PlanVerticalTiles(src.width, src.height, dstW, dstH);
    for (const auto& s : slices) {
        ComPtr<ID3D11Texture2D> tileTex;
        ComPtr<ID3D11ShaderResourceView> tileSrv;
        if (!impl_->BuildResampledTileGpu(src, prevNeighbor, nextNeighbor, dstW, dstH, s, settings, tileTex, tileSrv)) {
            errOut = "BuildResampledTileGpu failed on slice " + std::to_string(s.tileIndex);
            return false;
        }
        D3D11_TEXTURE2D_DESC td{};
        tileTex->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(impl_->device->CreateTexture2D(&td, nullptr, &staging))) {
            errOut = "Create staging texture failed";
            return false;
        }
        impl_->ctx->CopyResource(staging.Get(), tileTex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(impl_->ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            errOut = "Map staging texture failed";
            return false;
        }
        size_t rowBytes = (size_t)dstW * 4u;
        for (int y = 0; y < s.dstH; y++) {
            std::memcpy(outBgra.data() + (size_t)(s.dstY0 + y) * rowBytes,
                        (const uint8_t*)m.pData + (size_t)y * (size_t)m.RowPitch,
                        rowBytes);
        }
        impl_->ctx->Unmap(staging.Get(), 0);
    }
    return true;
}

bool RendererD3D11::VerifyCurrentFrameVramEvictionForTest(
    size_t& outOldTilesRemaining,
    size_t& outCurrentTilesRemaining,
    size_t& outCurrentTileBytes,
    size_t& outBudgetBytes,
    std::string& errOut)
{
    outOldTilesRemaining = 0;
    outCurrentTilesRemaining = 0;
    outCurrentTileBytes = 0;
    outBudgetBytes = 1024u; // Strictly smaller than a single 64x64 BGRA8 tile (16384 B).
    if (!impl_->device) { errOut = "renderer not initialized"; return false; }

    impl_->tileCache.clear();
    impl_->vramUsedBytes = 0;

    auto makeSolid = []() {
        auto f = std::make_shared<DecodedFrame>();
        f->width = 64;
        f->height = 64;
        f->stride = 256;
        f->bgra.assign(64u * 64u * 4u, 200);
        return f;
    };

    RenderSettings rs;
    rs.linearLightLanczos = true;
    rs.antiRinging = 1.0f;
    rs.vramBudgetBytes = 1024u * 1024u;

    PageInput oldPg;
    oldPg.pageKey = 101;
    oldPg.frame = makeSolid();
    TileSlicePlan slice{ 0, 0, 64 };

    impl_->frameCounter = 1;
    if (!impl_->GetOrBuildTile(oldPg, nullptr, nullptr, 64, 64, slice, 1, rs)) {
        errOut = "failed to build frame-1 tile";
        return false;
    }

    // Frame 2 builds a new tile with budget strictly smaller than one tile.
    rs.vramBudgetBytes = outBudgetBytes;
    PageInput curPg;
    curPg.pageKey = 202;
    curPg.frame = makeSolid();

    impl_->frameCounter = 2;
    if (!impl_->GetOrBuildTile(curPg, nullptr, nullptr, 64, 64, slice, 1, rs)) {
        errOut = "failed to build frame-2 tile";
        return false;
    }

    for (const auto& kv : impl_->tileCache) {
        if (kv.first.pageKey == oldPg.pageKey) outOldTilesRemaining++;
        else if (kv.first.pageKey == curPg.pageKey) {
            outCurrentTilesRemaining++;
            outCurrentTileBytes = kv.second.vramBytes;
        }
    }

    impl_->tileCache.clear();
    impl_->vramUsedBytes = 0;
    return true;
}

bool RendererD3D11::RotateQuadToBgraForTest(
    const DecodedFrame& src,
    int rotQuarters,
    std::vector<uint8_t>& outBgra,
    int& outW,
    int& outH,
    std::string& errOut)
{
    if (!impl_->device) { errOut = "renderer not initialized"; return false; }
    if (src.width <= 0 || src.height <= 0 || src.bgra.empty()) { errOut = "invalid src"; return false; }
    int rot = rotQuarters & 3;
    bool odd = (rot == 1 || rot == 3);
    outW = odd ? src.height : src.width;
    outH = odd ? src.width : src.height;

    ComPtr<ID3D11Texture2D> srcTex, dstTex, staging;
    ComPtr<ID3D11ShaderResourceView> srcSrv, dstSrv;
    ComPtr<ID3D11RenderTargetView> dstRtv;
    if (!impl_->CreateTex2D(src.width, src.height, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                            src.bgra.data(), src.stride, srcTex, srcSrv)) {
        errOut = "src tex failed";
        return false;
    }
    if (!impl_->CreateTex2D(outW, outH, DXGI_FORMAT_B8G8R8A8_UNORM,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                            nullptr, 0, dstTex, dstSrv, &dstRtv)) {
        errOut = "dst tex failed";
        return false;
    }

    int oldW = impl_->vpW, oldH = impl_->vpH;
    impl_->vpW = outW;
    impl_->vpH = outH;
    D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)outW, (float)outH, 0.0f, 1.0f };
    impl_->ctx->RSSetViewports(1, &vp);
    impl_->ctx->RSSetState(impl_->rsNoCull.Get());
    impl_->ctx->OMSetBlendState(impl_->bsOpaque.Get(), nullptr, 0xFFFFFFFF);
    impl_->ctx->OMSetRenderTargets(1, dstRtv.GetAddressOf(), nullptr);
    impl_->DrawQuad(srcSrv.Get(), 0.0f, 0.0f, (float)outW, (float)outH, false, rot);
    impl_->vpW = oldW;
    impl_->vpH = oldH;

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = (UINT)outW;
    sd.Height = (UINT)outH;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(impl_->device->CreateTexture2D(&sd, nullptr, &staging))) {
        errOut = "staging tex failed";
        return false;
    }
    impl_->ctx->CopyResource(staging.Get(), dstTex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(impl_->ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        errOut = "Map failed";
        return false;
    }
    size_t rowBytes = (size_t)outW * 4u;
    outBgra.resize(rowBytes * (size_t)outH);
    for (int y = 0; y < outH; y++) {
        std::memcpy(outBgra.data() + (size_t)y * rowBytes,
                    (const uint8_t*)m.pData + (size_t)y * (size_t)m.RowPitch,
                    rowBytes);
    }
    impl_->ctx->Unmap(staging.Get(), 0);
    return true;
}

// 4. Pure Layout & Scaling Helpers
int64_t ComputeWebtoonLayout(
    const std::vector<PageInput>& pages,
    int targetW,
    int gapPx,
    double defaultAspect,
    std::vector<WebtoonLayoutItem>& outLayout)
{
    outLayout.clear();
    outLayout.reserve(pages.size());
    int tw = std::max(64, targetW);
    int64_t cursor = 0;
    double estAspect = (defaultAspect > 0.1) ? defaultAspect : 1.4;

    for (size_t i = 0; i < pages.size(); i++) {
        const auto& p = pages[i];
        WebtoonLayoutItem item;
        item.pageIndex = (int)i;
        item.scaledW = tw;
        item.yTop = cursor;
        if (p.srcW > 0 && p.srcH > 0) {
            item.scaledH = std::max<int64_t>(1, (int64_t)std::llround((double)p.srcH * (double)tw / (double)p.srcW));
            item.hasRealSize = true;
            estAspect = (double)p.srcH / (double)p.srcW;
        } else {
            item.scaledH = std::max<int64_t>(1, (int64_t)std::llround((double)tw * estAspect));
            item.hasRealSize = false;
        }
        cursor += item.scaledH;
        if (i + 1 < pages.size()) cursor += std::max(0, gapPx);
        outLayout.push_back(item);
    }
    return cursor;
}

void ComputeScaledPageSize(
    int srcW, int srcH,
    int viewW, int viewH,
    int scaleMode,
    double userZoom,
    int& outDstW, int& outDstH)
{
    if (srcW <= 0 || srcH <= 0 || viewW <= 0 || viewH <= 0) {
        outDstW = outDstH = 0;
        return;
    }
    double z = std::clamp(userZoom, 0.05, 8.0);
    double s = 1.0;
    if (scaleMode == 1) { // Fit Width (MangaMeeya7 ScaleMode=1 FUN_00475d40: no-margin cover)
        s = std::max((double)viewW / (double)srcW, (double)viewH / (double)srcH);
    } else if (scaleMode == 2) { // Fit Window
        s = std::min((double)viewW / (double)srcW, (double)viewH / (double)srcH);
    } else { // Original (100%)
        s = 1.0;
    }
    s *= z;
    outDstW = std::max(1, (int)std::llround((double)srcW * s));
    outDstH = std::max(1, (int)std::llround((double)srcH * s));
}

void ComputeTwoPageScaledSizes(
    int leftSrcW, int leftSrcH,
    int rightSrcW, int rightSrcH,
    int viewW, int viewH,
    int scaleMode,
    int gapPx,
    double userZoom,
    int& outLW, int& outLH,
    int& outRW, int& outRH)
{
    outLW = outLH = outRW = outRH = 0;
    bool hasL = (leftSrcW > 0 && leftSrcH > 0);
    bool hasR = (rightSrcW > 0 && rightSrcH > 0);
    if (!hasL && !hasR) return;
    if (!hasL) {
        ComputeScaledPageSize(rightSrcW, rightSrcH, viewW, viewH, scaleMode, userZoom, outRW, outRH);
        return;
    }
    if (!hasR) {
        ComputeScaledPageSize(leftSrcW, leftSrcH, viewW, viewH, scaleMode, userZoom, outLW, outLH);
        return;
    }
    int gap = std::max(0, gapPx);
    double normH = (double)std::max(leftSrcH, rightSrcH);
    double lNormW = (double)leftSrcW * (normH / (double)leftSrcH);
    double rNormW = (double)rightSrcW * (normH / (double)rightSrcH);
    double totalNormW = lNormW + rNormW;
    double availW = std::max(1.0, (double)(viewW - gap));

    double s = 1.0;
    if (scaleMode == 1) { // Fit Width (MangaMeeya7 ScaleMode=1: no-margin cover)
        s = std::max(availW / totalNormW, (double)viewH / normH);
    } else if (scaleMode == 2) { // Fit Window
        s = std::min(availW / totalNormW, (double)viewH / normH);
    } else { // Original (100%)
        s = 1.0;
    }
    s *= std::clamp(userZoom, 0.05, 8.0);
    outLH = std::max(1, (int)std::llround(normH * s));
    outRH = outLH;
    outLW = std::max(1, (int)std::llround(lNormW * s));
    outRW = std::max(1, (int)std::llround(rNormW * s));
}

void ComputeAnchoredScroll(
    int viewingPosition,
    int origin,
    double maxX, double maxY,
    double panLockFracX, double panLockFracY,
    double& outX, double& outY)
{
    double mx = std::max(0.0, maxX);
    double my = std::max(0.0, maxY);
    switch (viewingPosition) {
        case 0: // Reading-Direction Dependent
            outX = (origin == 1) ? mx : 0.0;
            outY = 0.0;
            break;
        case 1: // Center Left
            outX = 0.0;
            outY = 0.0;
            break;
        case 2: // Center Right
            outX = mx;
            outY = 0.0;
            break;
        case 4: // Center Vertically
            outX = (origin == 1) ? mx : 0.0;
            outY = my * 0.5;
            break;
        case 5: // Center Middle
            outX = mx * 0.5;
            outY = my * 0.5;
            break;
        case 6: // Pan Lock (hold last fractional position)
            outX = std::clamp(panLockFracX, 0.0, 1.0) * mx;
            outY = std::clamp(panLockFracY, 0.0, 1.0) * my;
            break;
        case 3: // Center Horizontally (default)
        default:
            outX = mx * 0.5;
            outY = 0.0;
            break;
    }
    outX = std::clamp(outX, 0.0, mx);
    outY = std::clamp(outY, 0.0, my);
}

bool ShouldRedirectVerticalToHorizontal(bool webtoonMode, double maxX, double maxY) {
    return (!webtoonMode && maxX > 1.0 && maxY <= 1.0);
}

double HorizontalScrollDirForVerticalInput(int viewingPosition, int origin) {
    // When anchored to the right edge, Down/WheelDown pans left (-1) so reading starts immediately.
    if (viewingPosition == 2 || (viewingPosition == 0 && origin == 1)) return -1.0;
    return 1.0;
}

// 5. Pure Thumbnail Grid Layout & Hit Testing
ThumbGridLayout ComputeThumbGridLayout(
    int viewW,
    int requestedCols,
    int maxCellW,
    int maxCellH,
    int labelH,
    int gap,
    int itemCount)
{
    ThumbGridLayout out;
    int vw = std::max(200, viewW);
    int cols = std::max(1, requestedCols);
    int g = std::max(2, gap);
    int lh = std::max(0, labelH);

    // Responsive sizing: honor requestedCols (ThumbNail4=5), fitting within viewport width cleanly
    float availW = (float)(vw - g * (cols + 1));
    float cellW = std::floor(availW / (float)cols);
    cellW = std::clamp(cellW, 64.0f, (float)std::max(64, maxCellW));

    // Aspect-preserve cell box height vs ThumbNail4 maxCellH (380x380)
    float imgH = std::min((float)std::max(64, maxCellH), std::round(cellW * 1.15f));
    float cellH = imgH + (float)lh;

    float gridTotalW = cols * cellW + (cols - 1) * (float)g;
    float startX = std::max((float)g, std::floor(((float)vw - gridTotalW) * 0.5f));
    float topPad = 4.0f; // Push thumbnails straight to the top edge (MangaMeeya parity)

    out.cols = cols;
    out.cellW = cellW;
    out.cellH = cellH;
    out.rows = (itemCount > 0) ? ((itemCount + cols - 1) / cols) : 0;
    out.totalH = topPad + (float)out.rows * (cellH + (float)g) + (float)g;

    out.cells.reserve((size_t)std::max(0, itemCount));
    for (int i = 0; i < itemCount; i++) {
        int r = i / cols;
        int c = i % cols;
        ThumbGridCellRect cr;
        cr.index = i;
        cr.cellW = cellW;
        cr.cellH = cellH;
        cr.cellX = startX + (float)c * (cellW + (float)g);
        cr.cellY = topPad + (float)r * (cellH + (float)g);
        cr.imgBoxX = cr.cellX + 4.0f;
        cr.imgBoxY = cr.cellY + 4.0f;
        cr.imgBoxW = std::max(1.0f, cellW - 8.0f);
        cr.imgBoxH = std::max(1.0f, imgH - 8.0f);
        cr.labelX = cr.cellX;
        cr.labelY = cr.cellY + imgH;
        cr.labelW = cellW;
        cr.labelH = (float)lh;
        out.cells.push_back(cr);
    }
    return out;
}

int HitTestThumbGrid(const ThumbGridLayout& layout, float clientX, float clientY, double scrollY) {
    float docY = clientY + (float)scrollY;
    for (const auto& c : layout.cells) {
        if (clientX >= c.cellX && clientX <= c.cellX + c.cellW &&
            docY >= c.cellY && docY <= c.cellY + c.cellH) {
            return c.index;
        }
    }
    return -1;
}

// 6. VRAM Accounting & Single-Pass LRU Eviction Helpers
size_t SubtractBytesClamped(size_t current, size_t delta) {
    return current - std::min(current, delta);
}

std::vector<size_t> SelectLruEvictionIndices(
    const std::vector<std::pair<uint64_t, size_t>>& frameAndBytes,
    size_t currentBytes,
    size_t budgetBytes)
{
    std::vector<size_t> drop;
    if (currentBytes <= budgetBytes || frameAndBytes.empty()) return drop;
    std::vector<size_t> order(frameAndBytes.size());
    for (size_t i = 0; i < frameAndBytes.size(); i++) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (frameAndBytes[a].first != frameAndBytes[b].first) {
            return frameAndBytes[a].first < frameAndBytes[b].first;
        }
        return a < b;
    });
    size_t remaining = currentBytes;
    for (size_t idx : order) {
        if (remaining <= budgetBytes) break;
        drop.push_back(idx);
        remaining = SubtractBytesClamped(remaining, frameAndBytes[idx].second);
    }
    return drop;
}

} // namespace mm
