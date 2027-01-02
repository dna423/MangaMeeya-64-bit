#include "cache_pool.h"
#include "config.h"
#include "decoder.h"
#include "gamepad.h"
#include "path_sort.h"
#include "renderer_d3d11.h"
#include "rotation_store.h"
#include "scroll_physics.h"
#include "shell_os.h"
#include "thumb_browser.h"
#include "thumb_search.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace {

int g_passed = 0;
int g_failed = 0;

void Check(bool cond, const char* name) {
    if (cond) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("[FAIL] %s\n", name);
    }
}

std::wstring GetUserProfileDirW() {
    const wchar_t* p = _wgetenv(L"USERPROFILE");
    return (p && p[0]) ? std::wstring(p) : std::wstring{};
}

bool FileExistsW(const std::wstring& path) {
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring MakeTempFilePathW(const wchar_t* leaf) {
    wchar_t tmp[MAX_PATH]{};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    std::wstring base = (n > 0 && n < MAX_PATH) ? std::wstring(tmp, n) : std::wstring(L".\\");
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    return base + L"mmx64_p2_" + std::to_wstring(GetCurrentProcessId()) + L"_" + leaf;
}

struct TempFileGuard {
    std::wstring path;
    ~TempFileGuard() {
        if (!path.empty()) DeleteFileW(path.c_str());
    }
};

struct TempDirGuard {
    std::filesystem::path dir;
    ~TempDirGuard() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

bool WriteDummyFile(const std::filesystem::path& p, const uint8_t* data, size_t len) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    FILE* fp = _wfopen(p.c_str(), L"wb");
    if (!fp) return false;
    bool ok = (std::fwrite(data, 1, len, fp) == len);
    std::fclose(fp);
    return ok;
}

void TestScrollPhysicsKinematics() {
    mm::ScrollPhysicsParams p;
    p.smoothScroll = true;
    p.initialSpeedPxPerSec = 0.0;
    p.accelPxPerSec2 = 30000.0;
    p.maxSpeedPxPerSec = 30000.0;
    p.maxFrameDtSec = 0.05;

    // 1. Exact analytic curve: at t=0.1s, s = 0.5 * 30000 * 0.01 = 150px
    mm::SmoothScroller sc;
    sc.SetParams(p);
    sc.AddDelta(0.0, 500.0, 0.0);
    double total = 0.0;
    for (int i = 1; i <= 10; i++) {
        auto r = sc.Tick(i * 0.01);
        total += r.dy;
    }
    Check(std::fabs(total - 150.0) < 1.0, "FUN_004959e0 analytic curve matches 150px at 100ms");

    // 2. Frame-rate independence (60Hz vs 144Hz vs 240Hz converge to exact target)
    auto simRate = [&](double hz) {
        mm::SmoothScroller s;
        s.SetParams(p);
        s.AddDelta(0.0, 400.0, 0.0);
        double sum = 0.0;
        double t = 0.0;
        double dt = 1.0 / hz;
        for (int i = 0; i < 400 && s.IsActive(); i++) {
            t += dt;
            sum += s.Tick(t).dy;
        }
        return sum;
    };
    Check(std::fabs(simRate(60.0) - 400.0) < 0.01, "scroll hits exact 400px at 60Hz");
    Check(std::fabs(simRate(144.0) - 400.0) < 0.01, "scroll hits exact 400px at 144Hz");
    Check(std::fabs(simRate(240.0) - 400.0) < 0.01, "scroll hits exact 400px at 240Hz");

    // 3. Same-direction tap accumulation keeps traveled_ > 0 so velocity ramps up!
    mm::SmoothScroller acc;
    acc.SetParams(p);
    acc.AddDelta(0.0, 300.0, 0.0);
    for (int i = 1; i <= 10; i++) acc.Tick(i * 0.01);
    double traveledBefore = acc.TraveledDist();
    acc.AddDelta(0.0, 300.0, 0.10);
    Check(std::fabs(acc.TraveledDist() - traveledBefore) < 0.01,
          "same-direction retarget preserves traveled distance for ramp-up");

    // 4. Direction reversal resets traveled_ == 0
    acc.AddDelta(0.0, -200.0, 0.11);
    Check(acc.TraveledDist() == 0.0, "direction reversal resets traveled distance");

    // 5. Window-drag pause cap (frameDt <= 0.05s at maxSpeed=30000 -> max 1500px per tick!)
    mm::SmoothScroller drag;
    drag.SetParams(p);
    drag.AddDelta(0.0, 10000.0, 0.0);
    auto bigTick = drag.Tick(5.0); // 5 second pause simulated
    Check(bigTick.dy <= 1500.01 && bigTick.dy > 1400.0,
          "maxFrameDt=0.05s caps window-drag pause teleport to 1500px");

    // 6. ScrollUnit resolver
    Check(std::fabs(mm::ResolveScrollStepPx(0, 1000.0, 3000.0, 40.0) - 400.0) < 0.01, "ScrollUnit=0 is % viewport");
    Check(std::fabs(mm::ResolveScrollStepPx(1, 1000.0, 3000.0, 10.0) - 300.0) < 0.01, "ScrollUnit=1 is % image");
    Check(std::fabs(mm::ResolveScrollStepPx(2, 1000.0, 3000.0, 123.0) - 123.0) < 0.01, "ScrollUnit=2 is literal px");
}

void TestHoldScrollTracker() {
    mm::HoldScrollTracker ht;
    Check(ht.OnKeyDown(mm::HoldDir::Down, 1.0, false), "first keydown accepted");
    Check(!ht.OnKeyDown(mm::HoldDir::Down, 1.05, true), "auto-repeat keydown ignored");
    auto d0 = ht.Tick(1.05, 0.016, 100.0, 2000.0);
    Check(!d0.holding && d0.dy == 0.0, "no hold velocity before holdDelayMs");
    auto d1 = ht.Tick(1.20, 0.016, 100.0, 2000.0);
    Check(d1.holding && d1.dy > 20.0, "hold velocity active after holdDelayMs");
    ht.ResetAll();
    Check(!ht.IsAnyHeld(), "ResetAll clears held keys (WM_KILLFOCUS safety)");
}

void TestConfigRoundTripAndImport() {
    mm::AppConfig def;
    Check(def.holdToScrollEnabled == 0, "holdToScrollEnabled disabled by default");
    Check(def.linearLightLanczos == 1, "linearLightLanczos enabled by default");
    Check(std::fabs(def.maxSpeedPxPerSec - 30000.0) < 0.1, "maxSpeedPxPerSec defaults to 30000");

    std::wstring tmp = MakeTempFilePathW(L"config.ini");
    TempFileGuard tmpGuard{ tmp };
    def.webtoonFitWidthPct = 75;
    def.holdDelayMs = 135;
    Check(def.viewingPosition == 3, "viewingPosition defaults to Center Horizontally (3)");
    Check(def.imageSidebarMode == 1, "imageSidebarMode defaults to Auto-Hide (1)");
    def.viewingPosition = 6;
    def.imageSidebarMode = 2;
    Check(mm::SaveConfigIni(tmp, def), "SaveConfigIni succeeds");

    mm::AppConfig loaded;
    Check(mm::LoadConfigIni(tmp, loaded), "LoadConfigIni succeeds");
    Check(loaded.webtoonFitWidthPct == 75 && loaded.holdDelayMs == 135 && loaded.holdToScrollEnabled == 0 &&
              loaded.viewingPosition == 6 && loaded.imageSidebarMode == 2,
          "config.ini round-trip preserves webtoon, hold, viewingPosition & imageSidebarMode settings");

    mm::AppConfig imp;
    std::string summary;
    std::wstring profile = GetUserProfileDirW();
    std::wstring legacy = profile.empty()
        ? std::wstring{}
        : (profile + L"\\Downloads\\MangaMeeya XP, Vista, 7\\For Windows Vista, 7\\MangaMeeya 7.4 Beta Rev2.01a NeoJam Version\\MangaMeeya.ini");
    if (FileExistsW(legacy) && mm::ImportLegacyMangaMeeyaIni(legacy, imp, summary)) {
        std::printf("  [INFO] %s (ScaleMode=%d Origin=%d Accel=%.0f BG=%06X ThumbCol=%d)\n",
                    summary.c_str(), imp.scaleMode, imp.origin, imp.smoothScrollAccel, imp.bgColorRgb, imp.thumbColumn);
        Check(imp.scaleMode == 1 && imp.origin == 1 && imp.smoothScrollAccel == 30000.0 && imp.thumbColumn == 5,
              "ImportLegacyMangaMeeyaIni matches user's active MangaMeeya.ini");
    } else {
        std::printf("  [SKIP] Legacy MangaMeeya.ini not found\n");
    }
}

void TestWebtoonInt64Layout() {
    std::vector<mm::PageInput> pages(300);
    for (int i = 0; i < 300; i++) {
        pages[i].srcW = 1000;
        pages[i].srcH = 50000;
    }
    std::vector<mm::WebtoonLayoutItem> layout;
    int64_t total = mm::ComputeWebtoonLayout(pages, 1000, 0, 1.4, layout);
    Check(total == 15000000LL, "int64_t webtoon layout computes 15,000,000px cleanly");
    Check(layout.back().yTop == 299LL * 50000LL, "last page yTop exact in int64_t");
}

void TestGpuLanczosAndTiling() {
    mm::RendererD3D11 r;
    std::string err;
    if (!r.InitializeHeadless(err)) {
        std::printf("[FAIL] InitializeHeadless failed: %s\n", err.c_str());
        g_failed++;
        return;
    }
    std::printf("  [INFO] Headless D3D11 ready (warp=%d)\n", r.IsUsingWarp() ? 1 : 0);

    // 1. Linear-light vs sRGB halftone checkerboard downscale (100x100 -> 50x50)
    mm::DecodedFrame chk;
    chk.width = 100; chk.height = 100; chk.stride = 400;
    chk.bgra.resize(100 * 100 * 4);
    for (int y = 0; y < 100; y++) {
        for (int x = 0; x < 100; x++) {
            uint8_t v = ((x + y) & 1) ? 255 : 0;
            uint8_t* p = &chk.bgra[(y * 100 + x) * 4];
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    }
    std::vector<uint8_t> outLin, outSrgb;
    mm::RenderSettings sLin; sLin.linearLightLanczos = true; sLin.antiRinging = 1.0f;
    mm::RenderSettings sSrgb; sSrgb.linearLightLanczos = false; sSrgb.antiRinging = 1.0f;
    Check(r.ResampleToBgraForTest(chk, nullptr, nullptr, 50, 50, sLin, outLin, err), "GPU Lanczos3 linear-light ran");
    Check(r.ResampleToBgraForTest(chk, nullptr, nullptr, 50, 50, sSrgb, outSrgb, err), "GPU Lanczos3 sRGB ran");
    int linVal = outLin[(25 * 50 + 25) * 4];
    int srgbVal = outSrgb[(25 * 50 + 25) * 4];
    std::printf("  [INFO] Checkerboard 2x downscale center: linear=%d sRGB=%d\n", linVal, srgbVal);
    Check(linVal > 165 && linVal < 210 && srgbVal > 100 && srgbVal < 155 && linVal > srgbVal + 30,
          "linear-light preserves 50% halftone luminance vs darker sRGB");

    // 2. Anti-ringing clamp suppresses ringing overshoot on hard black/white step edge
    mm::DecodedFrame edge;
    edge.width = 64; edge.height = 16; edge.stride = 256;
    edge.bgra.resize(64 * 16 * 4);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 64; x++) {
            uint8_t v = (x < 32) ? 40 : 210;
            uint8_t* p = &edge.bgra[(y * 64 + x) * 4];
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    }
    std::vector<uint8_t> outArOn, outArOff;
    mm::RenderSettings arOn; arOn.linearLightLanczos = false; arOn.antiRinging = 1.0f;
    mm::RenderSettings arOff; arOff.linearLightLanczos = false; arOff.antiRinging = 0.0f;
    Check(r.ResampleToBgraForTest(edge, nullptr, nullptr, 160, 16, arOn, outArOn, err), "anti-ringing ON upscale ran");
    Check(r.ResampleToBgraForTest(edge, nullptr, nullptr, 160, 16, arOff, outArOff, err), "anti-ringing OFF upscale ran");
    int minOn = 255, maxOn = 0, minOff = 255, maxOff = 0;
    for (int x = 0; x < 160; x++) {
        int vOn = outArOn[(8 * 160 + x) * 4];
        int vOff = outArOff[(8 * 160 + x) * 4];
        minOn = std::min(minOn, vOn); maxOn = std::max(maxOn, vOn);
        minOff = std::min(minOff, vOff); maxOff = std::max(maxOff, vOff);
    }
    std::printf("  [INFO] Edge upscale range: AR_ON=[%d,%d] AR_OFF=[%d,%d] (src=[40,210])\n",
                minOn, maxOn, minOff, maxOff);
    Check(minOn >= 39 && maxOn <= 211, "anti-ringing clamp eliminates white/black edge overshoot");
    Check(minOff < 35 || maxOff > 215, "unclamped Lanczos-3 exhibits expected ringing overshoot");

    // 3. >16384px Webtoon vertical tiling seamlessness (256x18000 -> 192x13500)
    mm::DecodedFrame tall;
    tall.width = 64; tall.height = 18000; tall.stride = 256;
    tall.bgra.resize((size_t)64 * 18000 * 4);
    for (int y = 0; y < 18000; y++) {
        // Periodic smooth wave so every tile seam is strictly non-constant
        double wave = 127.5 + 100.0 * std::sin((double)y * 0.013);
        uint8_t v = (uint8_t)std::clamp(std::lround(wave), 0L, 255L);
        for (int x = 0; x < 64; x++) {
            uint8_t* p = &tall.bgra[((size_t)y * 64 + x) * 4];
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    }
    std::vector<uint8_t> tallOut;
    Check(r.ResampleToBgraForTest(tall, nullptr, nullptr, 48, 13500, sLin, tallOut, err),
          ">16384px webtoon strip tiled resample succeeded");
    // Expected max slope per output row: 100 * 0.013 * (18000/13500) ≈ 1.73 -> allow <= 4 LSB (zero seam jump!)
    int maxRowDiff = 0;
    int maxRowAt = 0;
    for (int y = 1; y < 13500; y++) {
        int a = tallOut[((size_t)(y - 1) * 48 + 24) * 4];
        int b = tallOut[((size_t)y * 48 + 24) * 4];
        int d = std::abs(b - a);
        if (d > maxRowDiff) { maxRowDiff = d; maxRowAt = y; }
    }
    std::printf("  [INFO] 18000px strip max adjacent row diff = %d at y=%d\n", maxRowDiff, maxRowAt);
    Check(maxRowDiff <= 4, "zero visible seam across all >16384px tile boundaries");

    // 4. Cross-page webtoon halo matches unsplit ground truth!
    mm::DecodedFrame full, p0, p1;
    full.width = p0.width = p1.width = 32;
    full.height = 200; p0.height = 100; p1.height = 100;
    full.stride = p0.stride = p1.stride = 128;
    full.bgra.resize(32 * 200 * 4);
    for (int y = 0; y < 200; y++) {
        uint8_t v = (y < 100) ? 20 : 230;
        for (int x = 0; x < 32; x++) {
            uint8_t* p = &full.bgra[(y * 32 + x) * 4];
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    }
    p0.bgra.assign(full.bgra.begin(), full.bgra.begin() + 32 * 100 * 4);
    p1.bgra.assign(full.bgra.begin() + 32 * 100 * 4, full.bgra.end());
    std::vector<uint8_t> gtOut, splitOut;
    Check(r.ResampleToBgraForTest(full, nullptr, nullptr, 32, 300, sSrgb, gtOut, err), "cross-page GT ran");
    Check(r.ResampleToBgraForTest(p0, nullptr, &p1, 32, 150, sSrgb, splitOut, err), "cross-page halo p0 ran");
    int seamDiff = std::abs((int)gtOut[(149 * 32 + 16) * 4] - (int)splitOut[(149 * 32 + 16) * 4]);
    std::printf("  [INFO] Cross-page seam row GT=%d splitWithHalo=%d diff=%d\n",
                gtOut[(149 * 32 + 16) * 4], splitOut[(149 * 32 + 16) * 4], seamDiff);
    Check(seamDiff <= 1, "cross-page real halo matches unsplit image within 1 LSB");

    // 5. >4x box pre-reduction test (1024x1024 -> 100x100)
    mm::DecodedFrame big;
    big.width = 1024; big.height = 1024; big.stride = 4096;
    big.bgra.resize((size_t)1024 * 1024 * 4);
    for (int y = 0; y < 1024; y++) {
        for (int x = 0; x < 1024; x++) {
            uint8_t v = ((x + y) & 1) ? 255 : 0;
            uint8_t* p = &big.bgra[((size_t)y * 1024 + x) * 4];
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    }
    std::vector<uint8_t> thumbOut;
    Check(r.ResampleToBgraForTest(big, nullptr, nullptr, 100, 100, sLin, thumbOut, err), ">4x box pre-reduction ran");
    int tv = thumbOut[(50 * 100 + 50) * 4];
    std::printf("  [INFO] 1024->100 (10.24x) box+Lanczos3 center=%d\n", tv);
    Check(tv > 170 && tv < 205, ">4x box pre-reduction yields alias-free ~188 sRGB midpoint");

    // 6. Premultiplied alpha resampling prevents black/green fringe on transparent edges
    mm::DecodedFrame alphaEdge;
    alphaEdge.width = 64; alphaEdge.height = 16; alphaEdge.stride = 256;
    alphaEdge.bgra.resize(64 * 16 * 4);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 64; x++) {
            uint8_t* p = &alphaEdge.bgra[(y * 64 + x) * 4];
            if (x < 32) { p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255; } // opaque red
            else        { p[0] = 0; p[1] = 255; p[2] = 0; p[3] = 0; } // transparent green garbage RGB
        }
    }
    std::vector<uint8_t> alphaOut;
    Check(r.ResampleToBgraForTest(alphaEdge, nullptr, nullptr, 32, 8, sLin, alphaOut, err),
          "Premultiplied alpha downscale ran");
    int semiIdx = (4 * 32 + 15) * 4;
    bool noFringe = (alphaOut[semiIdx + 2] >= 245 && alphaOut[semiIdx + 1] <= 5 && alphaOut[semiIdx + 0] <= 5);
    if (!noFringe) {
        std::printf("  [INFO] alpha edge px BGRA=(%d,%d,%d,%d)\n",
                    alphaOut[semiIdx], alphaOut[semiIdx + 1], alphaOut[semiIdx + 2], alphaOut[semiIdx + 3]);
    }
    Check(noFringe, "Premultiplied alpha resampling eliminates dark/colored edge fringe");

    // 7. Extreme >=32x vertical downscale across tile boundaries (tests raised kMaxHaloPx=512 + min tile floor 1)
    mm::DecodedFrame extreme;
    extreme.width = 64;
    extreme.height = 8192;
    extreme.stride = 64 * 4;
    extreme.bgra.resize((size_t)extreme.stride * (size_t)extreme.height);
    for (int y = 0; y < extreme.height; y++) {
        uint8_t v = (y < extreme.height / 2) ? 220 : 60;
        for (int x = 0; x < extreme.width; x++) {
            uint8_t* p = &extreme.bgra[((size_t)y * (size_t)extreme.width + (size_t)x) * 4u];
            p[0] = p[1] = p[2] = v;
            p[3] = 255;
        }
    }
    std::vector<uint8_t> extremeOut;
    Check(r.ResampleToBgraForTest(extreme, nullptr, nullptr, 16, 200, sLin, extremeOut, err),
          ">=32x extreme vertical downscale across tile boundaries succeeds");
    int extTop = extremeOut[(20 * 16 + 8) * 4];
    int extBot = extremeOut[(180 * 16 + 8) * 4];
    Check(std::abs(extTop - 220) <= 4 && std::abs(extBot - 60) <= 4,
          ">=32x downscale preserves top/bottom tonal levels across tiles");

    // 8. Panorama wider than D3D11 16384 px limit (CPU alpha-weighted horizontal box-halve fallback)
    mm::DecodedFrame pano;
    pano.width = 17000;
    pano.height = 32;
    pano.stride = pano.width * 4;
    pano.bgra.resize((size_t)pano.stride * (size_t)pano.height);
    for (int y = 0; y < pano.height; y++) {
        for (int x = 0; x < pano.width; x++) {
            uint8_t* p = &pano.bgra[((size_t)y * (size_t)pano.width + (size_t)x) * 4u];
            if (x < 8500) { p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255; }   // opaque red left half
            else          { p[0] = 0; p[1] = 255; p[2] = 0; p[3] = 0; }     // transparent green garbage right half
        }
    }
    std::vector<uint8_t> panoOut;
    Check(r.ResampleToBgraForTest(pano, nullptr, nullptr, 850, 16, sLin, panoOut, err),
          "src.width > 16384 panorama (17000x32 -> 850x16) resamples without failing");
    int panoLeftIdx = (8 * 850 + 200) * 4;
    int panoEdgeIdx = (8 * 850 + 424) * 4;
    Check(panoOut[panoLeftIdx + 2] >= 245 && panoOut[panoLeftIdx + 1] <= 5 && panoOut[panoLeftIdx + 3] >= 250,
          "17000x32 panorama opaque half preserves red color");
    Check(panoOut[panoEdgeIdx + 2] >= 245 && panoOut[panoEdgeIdx + 1] <= 5 && panoOut[panoEdgeIdx + 0] <= 5,
          "17000x32 panorama CPU horizontal halve prevents transparent RGB fringe");

    // 9. Tight-budget VRAM eviction protects current-frame tiles while evicting stale frames
    size_t oldLeft = 999, curLeft = 0, curBytes = 0, budgetBytes = 0;
    Check(r.VerifyCurrentFrameVramEvictionForTest(oldLeft, curLeft, curBytes, budgetBytes, err),
          "VerifyCurrentFrameVramEvictionForTest executes cleanly");
    Check(oldLeft == 0 && curLeft == 1 && curBytes > budgetBytes,
          "EvictVramIfNeeded evicts prior-frame tile while protecting current-frame tile under tight budget");
}

void TestSmoothDampedPhysics() {
    mm::ScrollPhysicsParams p;
    p.smoothScroll = true;
    p.curveMode = mm::ScrollCurveMode::SmoothDamped;
    p.initialSpeedPxPerSec = 0.0;
    p.accelPxPerSec2 = 30000.0;
    p.maxSpeedPxPerSec = 30000.0;
    p.dampTauSec = 0.068;

    // 1. Held key-repeat at 144Hz VSync & ~23.8Hz (42ms) repeat interval: zero starvation!
    mm::SmoothScroller sc;
    sc.SetParams(p);
    double dtF = 1.0 / 144.0;
    double nextRep = 0.0;
    int zerosSteady = 0;
    double minSteady = 1e9, maxSteady = 0.0;
    double lastT = 0.0;
    for (double t = 0.0; t < 1.6; t += dtF) {
        if (t >= nextRep) {
            sc.AddDelta(0.0, 400.0, t, nextRep > 0.0);
            nextRep += (nextRep == 0.0 ? 0.45 : (1.0 / 23.8));
        }
        double dy = sc.Tick(t).dy;
        lastT = t;
        if (t >= 0.85 && t < 1.50) {
            if (dy < 1e-3) zerosSteady++;
            minSteady = std::min(minSteady, dy);
            maxSteady = std::max(maxSteady, dy);
        }
    }
    std::printf("  [INFO] SmoothDamped 144Hz hold steady: min=%.1f max=%.1f zeros=%d\n",
                minSteady, maxSteady, zerosSteady);
    Check(zerosSteady == 0 && minSteady > 55.0 && maxSteady < 75.0,
          "SmoothDamped key-repeat hold has zero starvation and uniform 144Hz steps");

    double remBeforeKeyUp = sc.RemainingY();
    sc.NotifyKeyUp();
    double coast = 0.0;
    double firstCoastFrame = -1.0;
    double prevCoastFrame = 1e9;
    bool monoDecel = true;
    for (int i = 1; i <= 250 && sc.IsActive(); i++) {
        double d = sc.Tick(lastT + i * dtF).dy;
        if (firstCoastFrame < 0.0) firstCoastFrame = d;
        else if (d > prevCoastFrame + 0.05) monoDecel = false;
        prevCoastFrame = d;
        coast += d;
    }
    std::printf("  [INFO] SmoothDamped hold release: rem=%.1f coast=%.1f first=%.1f maxHold=%.1f\n",
                remBeforeKeyUp, coast, firstCoastFrame, maxSteady);
    Check(coast >= remBeforeKeyUp && coast <= 1500.0 && monoDecel && !sc.IsActive(),
          "NotifyKeyUp coasts smoothly with zero jerk and bounded inertial settle");
    Check(firstCoastFrame <= maxSteady * 1.05 && firstCoastFrame >= minSteady * 0.90,
          "NotifyKeyUp matches release velocity smoothly (no abrupt brick-wall drop)");

    // Bound-clamped release coast never overshoots maxRemMag (mirrors IssueScrollStep exactly)
    mm::SmoothScroller bsc;
    bsc.SetParams(p);
    double bt = 0.0, bNext = 0.0, bPos = 0.0;
    constexpr double bMax = 2500.0;
    for (int i = 0; i < 60; i++) {
        bt = i * dtF;
        if (bt >= bNext) {
            double curTarget = bPos + bsc.RemainingY();
            double clamped = std::clamp(curTarget + 400.0, 0.0, bMax);
            double applyDY = std::max(0.0, clamped - curTarget);
            if (applyDY >= 1e-6) {
                bool clampedByBound = (applyDY < 400.0 - 1e-6);
                bsc.AddDelta(0.0, applyDY, bt, bNext > 0.0, !clampedByBound, std::max(0.0, bMax - bPos));
            }
            bNext += (bNext == 0.0 ? 0.05 : (1.0 / 23.8));
        }
        bPos += bsc.Tick(bt).dy;
    }
    bsc.NotifyKeyUp();
    for (int i = 1; i <= 250 && bsc.IsActive(); i++) {
        bPos += bsc.Tick(bt + i * dtF).dy;
    }
    Check(bPos <= bMax + 0.5, "NotifyKeyUp inertial coast respects maxRemMag bound without overshoot");

    // Reversing direction mid-coast cancels coast immediately
    mm::SmoothScroller rsc;
    rsc.SetParams(p);
    rsc.AddDelta(0.0, 400.0, 0.0, false);
    for (int i = 1; i <= 30; i++) {
        double rt = i * 0.04;
        rsc.AddDelta(0.0, 400.0, rt, true);
        rsc.Tick(rt + 0.007);
    }
    rsc.NotifyKeyUp();
    rsc.AddDelta(0.0, -400.0, 1.30, false);
    Check(rsc.RemainingY() < 0.0, "Opposite arrow key mid-coast reverses immediately");

    // 2. Two 7-notch wheel bursts separated by 0.25s finger reposition: no stop & no surge slam!
    mm::ScrollPhysicsParams tp = p;
    tp.accelPxPerSec2 = 15000.0;
    tp.maxSpeedPxPerSec = 15000.0;
    tp.dampTauSec = 0.088;
    mm::SmoothScroller ws;
    ws.SetParams(tp);
    std::vector<double> evs;
    for (int i = 0; i < 7; i++) evs.push_back(i * 0.015);
    double b2 = 6 * 0.015 + 0.25;
    for (int i = 0; i < 7; i++) evs.push_back(b2 + i * 0.015);
    size_t ei = 0;
    bool stoppedInGap = false;
    double peak1 = 0.0, peak2 = 0.0, totalW = 0.0;
    for (double t = 0.0; t < b2 + 1.2; t += dtF) {
        while (ei < evs.size() && evs[ei] <= t) {
            ws.AddDelta(0.0, 120.0, t, false);
            ei++;
        }
        double dy = ws.Tick(t).dy;
        totalW += dy;
        double v = dy / dtF;
        if (t < b2) peak1 = std::max(peak1, v);
        else peak2 = std::max(peak2, v);
        if (t > 0.12 && t < b2 && !ws.IsActive()) stoppedInGap = true;
    }
    std::printf("  [INFO] SmoothDamped wheel bursts: total=%.1f peak1=%.0f peak2=%.0f gapStop=%d\n",
                totalW, peak1, peak2, stoppedInGap ? 1 : 0);
    Check(!stoppedInGap && peak2 <= peak1 * 1.45 && std::fabs(totalW - 1680.0) < 2.0,
          "SmoothDamped wheel glides across finger reposition without stop or surge");

    // 3. Holding Down at bottom bound (or Up at top bound) never overshoots, oscillates, or stalls mid-glide
    auto simBoundHold = [](double startY, double maxY, double stepDY, double repDt = 0.033) {
        mm::SmoothScroller bs;
        mm::ScrollPhysicsParams bp;
        bp.smoothScroll = true;
        bp.curveMode = mm::ScrollCurveMode::SmoothDamped;
        bp.accelPxPerSec2 = 25000.0;
        bp.maxSpeedPxPerSec = 30000.0;
        bp.dampTauSec = 0.068;
        bs.SetParams(bp);

        double y = startY;
        double nextRep = 0.0;
        bool reversed = false;
        bool overshot = false;
        bool stalledMid = false;
        double maxSpeedSeen = 0.0;
        constexpr double kDt = 1.0 / 144.0;
        for (double t = 0.0; t < 1.5; t += kDt) {
            if (t >= nextRep && t < 1.0) {
                double curT = y + bs.RemainingY();
                double clampedT = std::clamp(curT + stepDY, 0.0, maxY);
                double applyDY = (stepDY > 0.0) ? std::max(0.0, clampedT - curT)
                               : (stepDY < 0.0) ? std::min(0.0, clampedT - curT) : 0.0;
                bool clamped = std::fabs(applyDY) < std::fabs(stepDY) - 1e-6;
                double maxRem = (stepDY > 0.0) ? std::max(0.0, maxY - y) : std::max(0.0, y);
                if (std::fabs(applyDY) >= 1e-6) {
                    bs.AddDelta(0.0, applyDY, t, true, !clamped, maxRem);
                }
                nextRep += repDt;
            }
            if (bs.IsActive()) {
                auto r = bs.Tick(t);
                if ((stepDY > 0.0 && r.dy < -1e-9) || (stepDY < 0.0 && r.dy > 1e-9)) reversed = true;
                double spd = std::fabs(r.dy) / kDt;
                maxSpeedSeen = std::max(maxSpeedSeen, spd);
                double distLeft = (stepDY > 0.0) ? (maxY - y) : y;
                if (maxSpeedSeen > 2500.0 && distLeft > 150.0 && spd < 500.0) stalledMid = true;
                y += r.dy;
                if (y < -1e-6 || y > maxY + 1e-6) overshot = true;
                y = std::clamp(y, 0.0, maxY);
            }
        }
        return std::tuple<double, bool, bool, bool>(y, reversed, overshot, stalledMid);
    };
    auto [endDown, revDown, ovDown, stDown] = simBoundHold(994.0, 1000.0, 400.0);
    Check(!revDown && !ovDown && !stDown && std::fabs(endDown - 1000.0) < 0.5,
          "SmoothDamped hold Down at bottom never reverses or overshoots");
    auto [endUp, revUp, ovUp, stUp] = simBoundHold(6.0, 1000.0, -400.0);
    Check(!revUp && !ovUp && !stUp && std::fabs(endUp) < 0.5,
          "SmoothDamped hold Up at top never reverses or overshoots");
    // Exact reproduction of live mmx64.log stall (maxY=1644, step=432, 43ms repeats)
    auto [midDown, midRevD, midOvD, midStD] = simBoundHold(431.5, 1644.0, 432.0, 0.043);
    Check(!midRevD && !midOvD && !midStD && std::fabs(midDown - 1644.0) < 0.5,
          "SmoothDamped mid-page hold Down glides cleanly to bottom without stall");
    auto [midUp, midRevU, midOvU, midStU] = simBoundHold(1212.3, 1644.0, -432.0, 0.043);
    Check(!midRevU && !midOvU && !midStU && std::fabs(midUp) < 0.5,
          "SmoothDamped mid-page hold Up glides cleanly to top without stall");
}

void TestRotationAndGamepad() {
    // 1. RotationStore roundtrip + invalid hash + reset deletes entry
    std::wstring tmpRot = MakeTempFilePathW(L"rotations.txt");
    TempFileGuard tmpRotGuard{ tmpRot };
    DeleteFileW(tmpRot.c_str());
    mm::RotationStore rs;
    Check(rs.Load(tmpRot), "RotationStore Load handles missing file cleanly");
    std::string h1(64, 'a');
    std::string h2(64, 'b');
    Check(!rs.Set("bad_hash", 1), "RotationStore rejects invalid hash");
    Check(rs.Set(h1, 1) && rs.Set(h2, 2), "RotationStore saves valid entries");
    mm::RotationStore rs2;
    Check(rs2.Load(tmpRot) && rs2.Get(h1) == 1 && rs2.Get(h2) == 2 && rs2.Count() == 2,
          "RotationStore persists across reload");
    Check(rs2.Set(h1, 0) && rs2.Get(h1) == 0 && rs2.Count() == 1, "RotationStore removes entry on reset=0");
    Check(rs2.Set(h2, 0) && rs2.Count() == 0, "RotationStore cleans file when empty");

    // 2. GPU VSQuad 0/90/180/270 rotation corner verification on 4x2 asymmetric BGRA image
    mm::RendererD3D11 r;
    std::string err;
    Check(r.InitializeHeadless(err), "Headless D3D11 init for rotation test");
    mm::DecodedFrame src;
    src.width = 4; src.height = 2; src.stride = 16;
    src.bgra.resize(4 * 2 * 4);
    auto setPx = [&](int x, int y, uint8_t b, uint8_t g, uint8_t red) {
        uint8_t* p = &src.bgra[(y * 4 + x) * 4];
        p[0] = b; p[1] = g; p[2] = red; p[3] = 255;
    };
    // Distinct corners: TL=Red, TR=Green, BL=Blue, BR=Yellow
    for (int y = 0; y < 2; y++) for (int x = 0; x < 4; x++) setPx(x, y, 80, 80, 80);
    setPx(0, 0, 0, 0, 255);     // TL = Red
    setPx(3, 0, 0, 255, 0);     // TR = Green
    setPx(0, 1, 255, 0, 0);     // BL = Blue
    setPx(3, 1, 0, 255, 255);   // BR = Yellow

    auto matchCorner = [&](const std::vector<uint8_t>& buf, int w, int x, int y, uint8_t eb, uint8_t eg, uint8_t er) {
        const uint8_t* p = &buf[((size_t)y * w + x) * 4];
        return std::abs((int)p[0] - eb) <= 2 && std::abs((int)p[1] - eg) <= 2 && std::abs((int)p[2] - er) <= 2;
    };

    std::vector<uint8_t> out;
    int ow = 0, oh = 0;
    Check(r.RotateQuadToBgraForTest(src, 0, out, ow, oh, err) && ow == 4 && oh == 2 &&
          matchCorner(out, ow, 0, 0, 0, 0, 255) && matchCorner(out, ow, 3, 0, 0, 255, 0) &&
          matchCorner(out, ow, 0, 1, 255, 0, 0) && matchCorner(out, ow, 3, 1, 0, 255, 255),
          "GPU Rotate 0 deg corners match");
    Check(r.RotateQuadToBgraForTest(src, 1, out, ow, oh, err) && ow == 2 && oh == 4 &&
          matchCorner(out, ow, 0, 0, 255, 0, 0) && matchCorner(out, ow, 1, 0, 0, 0, 255) &&
          matchCorner(out, ow, 0, 3, 0, 255, 255) && matchCorner(out, ow, 1, 3, 0, 255, 0),
          "GPU Rotate 90 CW corners match (BL->TL, TL->TR, BR->BL, TR->BR)");
    Check(r.RotateQuadToBgraForTest(src, 2, out, ow, oh, err) && ow == 4 && oh == 2 &&
          matchCorner(out, ow, 0, 0, 0, 255, 255) && matchCorner(out, ow, 3, 0, 255, 0, 0) &&
          matchCorner(out, ow, 0, 1, 0, 255, 0) && matchCorner(out, ow, 3, 1, 0, 0, 255),
          "GPU Rotate 180 deg corners match");
    Check(r.RotateQuadToBgraForTest(src, 3, out, ow, oh, err) && ow == 2 && oh == 4 &&
          matchCorner(out, ow, 0, 0, 0, 255, 0) && matchCorner(out, ow, 1, 0, 0, 255, 255) &&
          matchCorner(out, ow, 0, 3, 0, 0, 255) && matchCorner(out, ow, 1, 3, 255, 0, 0),
          "GPU Rotate 270 CW corners match (TR->TL, BR->TR, TL->BL, BL->BR)");

    // 3. Gamepad lazy poll is safe when unfocused/disabled
    mm::GamepadInput gp;
    auto evOff = gp.Poll(1.0, false, true);
    Check(!evOff.connected, "GamepadPoll disabled returns disconnected");
    auto evUnfoc = gp.Poll(1.0, true, false);
    Check(!evUnfoc.connected, "GamepadPoll unfocused returns disconnected");
    auto evIdle = gp.Poll(1.0, true, true);
    (void)evIdle;
    Check(true, "GamepadPoll active completed without crash");

    // 4. Gamepad cardinal lock (diagonals disabled by default)
    constexpr uint16_t kDU = 0x0001u, kDD = 0x0002u, kDL = 0x0004u, kDR = 0x0008u, kBA = 0x1000u;
    uint16_t locked = 0;
    Check(mm::GamepadInput::ApplyDpadLock((uint16_t)(kDD | kBA), locked, false) == (uint16_t)(kDD | kBA) && locked == kDD,
          "Dpad lock captures first direction (Down) and preserves face buttons");
    Check(mm::GamepadInput::ApplyDpadLock((uint16_t)(kDD | kDL | kBA), locked, false) == (uint16_t)(kDD | kBA),
          "Dpad lock discards overlapping Left while Down is held");
    Check(mm::GamepadInput::ApplyDpadLock(kDL, locked, false) == kDL && locked == kDL,
          "Dpad lock transitions cleanly to Left after Down is released");
    Check(mm::GamepadInput::ApplyDpadLock(0, locked, false) == 0 && locked == 0,
          "Dpad lock resets when all directions released");
    Check(mm::GamepadInput::ApplyDpadLock((uint16_t)(kDD | kDL), locked, false) == kDD,
          "Dpad lock breaks simultaneous Down+Left tie to Down");
    Check(mm::GamepadInput::ApplyDpadLock((uint16_t)(kDD | kDL), locked, true) == (uint16_t)(kDD | kDL) && locked == 0,
          "Dpad lock allows diagonals when enabled");
    (void)kDU; (void)kDR;

    int axis = 0;
    double sx = 0.0, sy = 0.0;
    bool digX = true;
    mm::GamepadInput::ApplyStickLock(0.30, 0.0, 0.22, true, false, axis, sx, sy, digX);
    Check(axis == 0, "Stick digital X ignores sub-threshold horizontal wobble");
    mm::GamepadInput::ApplyStickLock(0.30, 0.60, 0.22, true, false, axis, sx, sy, digX);
    Check(axis == 2 && sx == 0.0 && sy > 0.0 && !digX, "Stick locks to Y despite slight X wobble");
    mm::GamepadInput::ApplyStickLock(0.75, 0.60, 0.22, true, false, axis, sx, sy, digX);
    Check(axis == 2 && sx == 0.0 && sy > 0.0 && !digX, "Stick suppresses digital X flip while Y is held");
    mm::GamepadInput::ApplyStickLock(0.0, 0.0, 0.22, true, false, axis, sx, sy, digX);
    Check(axis == 0, "Stick lock resets at neutral");
    mm::GamepadInput::ApplyStickLock(0.75, 0.10, 0.22, true, false, axis, sx, sy, digX);
    Check(axis == 1 && sy == 0.0 && digX, "Stick locks to digital X when pushed right first");
    mm::GamepadInput::ApplyStickLock(0.75, 0.60, 0.22, true, false, axis, sx, sy, digX);
    Check(axis == 1 && sy == 0.0 && digX, "Stick suppresses Y scroll while digital X is held");
    axis = 0;
    mm::GamepadInput::ApplyStickLock(0.40, 0.0, 0.22, false, false, axis, sx, sy, digX);
    mm::GamepadInput::ApplyStickLock(0.40, 0.80, 0.22, false, false, axis, sx, sy, digX);
    Check(axis == 1 && sx > 0.0 && sy == 0.0, "Stick analog X locks out Y scroll in Pan Horizontal mode");
    mm::GamepadInput::ApplyStickLock(0.75, 0.75, 0.22, true, true, axis, sx, sy, digX);
    Check(axis == 0 && sx > 0.0 && sy > 0.0 && digX, "Stick allows diagonals when enabled");

    // 5. Gamepad analog stick inertial coast & crisp reversal
    double v = 0.0;
    for (int i = 0; i < 30; i++) v = mm::GamepadInput::StepAnalogVelocity(v, 3500.0, 25000.0, 1.0 / 144.0);
    Check(std::fabs(v - 3500.0) < 1.0, "Stick velocity ramps up cleanly to target");
    double coastDist = 0.0;
    double prevV = v;
    bool stickMono = true;
    for (int i = 0; i < 200 && std::fabs(v) > 0.0; i++) {
        v = mm::GamepadInput::StepAnalogVelocity(v, 0.0, 25000.0, 1.0 / 144.0);
        if (v > prevV + 1e-6) stickMono = false;
        prevV = v;
        coastDist += v * (1.0 / 144.0);
    }
    Check(stickMono && v == 0.0 && coastDist > 300.0 && coastDist < 450.0,
          "Stick release coasts exponentially (~385px @ 3500px/s, tau=0.11s) to zero");
    double vr = mm::GamepadInput::StepAnalogVelocity(3500.0, -3500.0, 25000.0, 0.05);
    Check(std::fabs(vr - 2250.0) < 1.0, "Stick reversal brakes crisply at full accel");
    double vp = mm::GamepadInput::StepAnalogVelocity(3500.0, 1000.0, 25000.0, 0.05);
    Check(vp > 2000.0 && vp < 3000.0, "Stick partial ease-back decays smoothly without brick-wall drop");
}

void TestFitWidthAndViewingPosition() {
    int dw = 0, dh = 0;
    // Wide cover (4806x2000) on 1920x1080: Fit Width (ScaleMode=1) fills height with no letterbox bars
    mm::ComputeScaledPageSize(4806, 2000, 1920, 1080, 1, 1.0, dw, dh);
    Check(dw == 2595 && dh == 1080, "Fit Width on 4806x2000 @ 1920x1080 yields 2595x1080 (MangaMeeya cover)");
    // Fit Window (ScaleMode=2) contains entire wide cover
    mm::ComputeScaledPageSize(4806, 2000, 1920, 1080, 2, 1.0, dw, dh);
    Check(dw == 1920 && dh == 799, "Fit Window on 4806x2000 @ 1920x1080 yields 1920x799");
    // Portrait manga page (1400x2000): Fit Width still fits width
    mm::ComputeScaledPageSize(1400, 2000, 1920, 1080, 1, 1.0, dw, dh);
    Check(dw == 1920 && dh == 2743, "Fit Width on portrait 1400x2000 @ 1920x1080 yields 1920x2743");
    // Equal aspect (3840x2160)
    mm::ComputeScaledPageSize(3840, 2160, 1920, 1080, 1, 1.0, dw, dh);
    Check(dw == 1920 && dh == 1080, "Fit Width on matching 16:9 yields exact viewport 1920x1080");
    // Two-page spread where combined aspect exceeds 16:9
    int lw = 0, lh = 0, rw = 0, rh = 0;
    mm::ComputeTwoPageScaledSizes(2400, 2000, 2400, 2000, 1920, 1080, 1, 0, 1.0, lw, lh, rw, rh);
    Check(lh == 1080 && rh == 1080 && (lw + rw) == 2592, "Two-page Fit Width covers height on ultra-wide spread");

    double sx = 0.0, sy = 0.0;
    // Wide-only (maxX=675, maxY=0) and portrait/both (maxX=675, maxY=800)
    mm::ComputeAnchoredScroll(0, 0, 675.0, 800.0, 0.25, 0.20, sx, sy);
    Check(sx == 0.0 && sy == 0.0, "ViewingPos 0 (ReadingDir) LTR anchors top-left");
    mm::ComputeAnchoredScroll(0, 1, 675.0, 800.0, 0.25, 0.20, sx, sy);
    Check(sx == 675.0 && sy == 0.0, "ViewingPos 0 (ReadingDir) RTL anchors top-right");
    mm::ComputeAnchoredScroll(1, 1, 675.0, 800.0, 0.25, 0.20, sx, sy);
    Check(sx == 0.0 && sy == 0.0, "ViewingPos 1 (Center Left) ignores RTL origin");
    mm::ComputeAnchoredScroll(2, 0, 675.0, 800.0, 0.25, 0.20, sx, sy);
    Check(sx == 675.0 && sy == 0.0, "ViewingPos 2 (Center Right) ignores LTR origin");
    mm::ComputeAnchoredScroll(3, 1, 675.0, 0.0, 0.25, 0.20, sx, sy);
    Check(std::fabs(sx - 337.5) < 0.01 && sy == 0.0, "ViewingPos 3 (Center Horizontally) centers wide cover X");
    mm::ComputeAnchoredScroll(3, 1, 0.0, 1663.0, 0.25, 0.20, sx, sy);
    Check(sx == 0.0 && sy == 0.0, "ViewingPos 3 (Center Horizontally) keeps portrait page at top");
    mm::ComputeAnchoredScroll(4, 1, 675.0, 800.0, 0.25, 0.20, sx, sy);
    Check(sx == 675.0 && std::fabs(sy - 400.0) < 0.01, "ViewingPos 4 (Center Vertically) centers Y");
    mm::ComputeAnchoredScroll(5, 1, 675.0, 800.0, 0.25, 0.20, sx, sy);
    Check(std::fabs(sx - 337.5) < 0.01 && std::fabs(sy - 400.0) < 0.01, "ViewingPos 5 (Center Middle) centers X & Y");
    mm::ComputeAnchoredScroll(6, 1, 675.0, 800.0, 0.25, 0.20, sx, sy);
    Check(std::fabs(sx - 168.75) < 0.01 && std::fabs(sy - 160.0) < 0.01, "ViewingPos 6 (Pan Lock) preserves X/Y fractions");
    mm::ComputeAnchoredScroll(6, 1, 675.0, 0.0, 1.5, -0.5, sx, sy);
    Check(sx == 675.0 && sy == 0.0, "ViewingPos 6 (Pan Lock) clamps out-of-range fractions");

    // Wide-only vertical->horizontal redirect rules
    Check(mm::ShouldRedirectVerticalToHorizontal(false, 675.0, 0.0), "Redirect active on wide-only non-webtoon image");
    Check(!mm::ShouldRedirectVerticalToHorizontal(false, 675.0, 100.0), "Redirect off when both H and V bars exist");
    Check(!mm::ShouldRedirectVerticalToHorizontal(false, 0.0, 1663.0), "Redirect off on portrait-only image");
    Check(!mm::ShouldRedirectVerticalToHorizontal(true, 675.0, 0.0), "Redirect off in Webtoon mode");
    Check(mm::HorizontalScrollDirForVerticalInput(3, 1) > 0.0, "H-dir +1 for Center Horizontally");
    Check(mm::HorizontalScrollDirForVerticalInput(1, 1) > 0.0, "H-dir +1 for Center Left");
    Check(mm::HorizontalScrollDirForVerticalInput(2, 0) < 0.0, "H-dir -1 for Center Right");
    Check(mm::HorizontalScrollDirForVerticalInput(0, 1) < 0.0, "H-dir -1 for ReadingDir RTL");
    Check(mm::HorizontalScrollDirForVerticalInput(0, 0) > 0.0, "H-dir +1 for ReadingDir LTR");

    // Thumbnail grid scrollbar geometry
    auto sbHidden = mm::ComputeThumbScrollbarRects(1920, 1080, 900.0f, 0.0);
    Check(!sbHidden.visible, "Thumb scrollbar hidden when content fits viewport");
    auto sbTop = mm::ComputeThumbScrollbarRects(1920, 1080, 4320.0f, 0.0);
    auto sbMid = mm::ComputeThumbScrollbarRects(1920, 1080, 4320.0f, 1620.0);
    auto sbBot = mm::ComputeThumbScrollbarRects(1920, 1080, 4320.0f, 3240.0);
    Check(sbTop.visible && sbTop.barX == 1904.0f && sbTop.barW == 16.0f &&
              std::fabs(sbTop.thumbY - sbTop.trackY) < 0.01f,
          "Thumb scrollbar visible at right edge with thumb at top when scrollY=0");
    Check(std::fabs((sbMid.thumbY - sbMid.trackY) - (sbMid.trackH - sbMid.thumbH) * 0.5f) < 0.5f,
          "Thumb scrollbar centers thumb at scrollY=max/2");
    Check(std::fabs((sbBot.thumbY + sbBot.thumbH) - (sbBot.trackY + sbBot.trackH)) < 0.5f,
          "Thumb scrollbar lands flush at bottom when scrollY=max");
    auto sbTiny = mm::ComputeThumbScrollbarRects(1920, 1080, 500000.0f, 0.0);
    Check(sbTiny.visible && sbTiny.thumbH >= 36.0f, "Thumb scrollbar enforces >=36px minimum thumb height");

    // Thumbnail search bar geometry + topOffset scrollbar
    auto sr = mm::ComputeThumbSearchBarRects(1280);
    Check(sr.barH == mm::kThumbSearchBarHeightPx && sr.inputW > 200.0f &&
          sr.inputX + sr.inputW < sr.clearX && sr.clearX + sr.clearW < sr.countX &&
          sr.countX + sr.countW < sr.subX && sr.subX + sr.subW <= 1280.0f,
          "Thumb search bar rects laid out cleanly with zero overlap");
    auto sbOffset = mm::ComputeThumbScrollbarRects(1280, 720, 3000.0f, 0.0, mm::kThumbSearchBarHeightPx);
    Check(sbOffset.visible && sbOffset.barY == mm::kThumbSearchBarHeightPx &&
          std::fabs(sbOffset.barH - (720.0f - mm::kThumbSearchBarHeightPx)) < 0.01f &&
          std::fabs(sbOffset.trackY - (mm::kThumbSearchBarHeightPx + 18.0f)) < 0.01f,
          "Thumb scrollbar shifts cleanly below search bar");

    // Everything-style search normalization, alnum fallback, subfolder & ranking
    std::vector<mm::SearchEntry> entries = {
        mm::MakeSearchEntry(0, L"[author291-san]how to be dominant in a opera set space!].zip", L""),
        mm::MakeSearchEntry(1, L"space\u266Aopera\u2665special.zip", L""),
        mm::MakeSearchEntry(2, L"space opera.zip", L"batch1\\sci-fi"),
        mm::MakeSearchEntry(3, L"unrelated_slice_of_life.zip", L"batch2"),
        mm::MakeSearchEntry(4, L"\u304C\u3093\u3070\u308B\u30B8\u30E3\u30F3\u30D7.zip", L""), // がんばるジャンプ
    };
    auto m1 = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"author space opera"), entries);
    Check(m1.size() == 1 && m1[0] == 0, "Search matches unspaced [author]title with out-of-order tokens");
    auto m2 = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"spaceopera"), entries);
    Check(m2.size() == 2, "Search symbol-agnostic fallback matches music note/heart/space");
    Check(!m2.empty() && (m2[0] == 1 || m2[0] == 2), "Search ranks filename prefix match first");
    auto m3 = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"\uFF21\uFF35\uFF34\uFF28\uFF2F\uFF32\u3000\uFF4F\uFF50\uFF45\uFF52\uFF41"), entries);
    Check(m3.size() == 1 && m3[0] == 0, "Search folds fullwidth ASCII & fullwidth space");
    auto m4 = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"\u304B\u3099\u3093\u3070\u308B \uFF7C\uFF9E\uFF6C\uFF9D\uFF8C\uFF9F"), entries);
    Check(m4.size() == 1 && m4[0] == 4, "Search folds NFD & halfwidth katakana dakuten");
    auto m5 = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"scifi space"), entries);
    Check(m5.size() == 1 && m5[0] == 2, "Search matches subfolder + filename tokens across boundary");
    auto m6 = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"   "), entries);
    Check(m6.size() == 5, "Empty/whitespace search returns all entries");

    // Config default & INI round-trip for thumbSearchSubfolders + Thumbnails scroll profile
    mm::AppConfig cfgDef;
    Check(cfgDef.thumbSearchSubfolders == 1, "thumbSearchSubfolders defaults ON");
    Check(cfgDef.thSmoothScroll == 1 && cfgDef.thSmoothScrollAccel == 15000.0 &&
          cfgDef.thMaxSpeedPxPerSec == 15000.0 && cfgDef.thScrollUnit == 0,
          "Thumbnails scroll profile defaults match independent halved feel");
    cfgDef.thumbSearchSubfolders = 0;
    cfgDef.startInFavorites = 1;
    cfgDef.thSmoothScroll = 0;
    cfgDef.thSmoothScrollAccel = 9500.0;
    cfgDef.thMaxSpeedPxPerSec = 4200.0;
    cfgDef.thScrollUnit = 2;
    cfgDef.thumbScrollSpeedPct = 180;
    cfgDef.kbToggleFavorite = mm::MakeKeybind('G', true);
    cfgDef.favoritePaths = {
        L"B:\\favorite1",
        L"C:\\favorite2",
        L"C:\\subfolder\\newfolder\\favorite3",
    };
    std::wstring tmpIni = MakeTempFilePathW(L"search_cfg.ini");
    TempFileGuard tmpIniGuard{ tmpIni };
    mm::SaveConfigIni(tmpIni, cfgDef);
    mm::AppConfig cfgLoaded;
    mm::LoadConfigIni(tmpIni, cfgLoaded);
    Check(cfgLoaded.thumbSearchSubfolders == 0 && cfgLoaded.startInFavorites == 1,
          "thumbSearchSubfolders and startInFavorites round-trip through config.ini");
    Check(cfgLoaded.thSmoothScroll == 0 && cfgLoaded.thSmoothScrollAccel == 9500.0 &&
          cfgLoaded.thMaxSpeedPxPerSec == 4200.0 && cfgLoaded.thScrollUnit == 2 &&
          cfgLoaded.thumbScrollSpeedPct == 180,
          "Thumbnails scroll profile round-trips and allows >100 literal px");
    Check(cfgLoaded.kbToggleFavorite == mm::MakeKeybind('G', true) &&
          cfgLoaded.favoritePaths.size() == 3 &&
          cfgLoaded.favoritePaths[0] == L"B:\\favorite1" &&
          cfgLoaded.favoritePaths[2] == L"C:\\subfolder\\newfolder\\favorite3",
          "Favorites paths and kbToggleFavorite round-trip through config.ini");

    // Self-contained temp fixture tree for MakeThumbItemForPath + recursive crawlers
    std::filesystem::path crawlBase = MakeTempFilePathW(L"crawl_tree");
    TempDirGuard crawlBaseGuard{ crawlBase };
    std::filesystem::path crawlRoot = crawlBase / L"_mm_crawl_fixture";
    std::filesystem::path dummyZip = crawlBase / L"dummy_book.zip";
    static const uint8_t kDummyZip[22] = { 'P','K',5,6, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0 };
    static const uint8_t kTinyPng[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
    std::error_code ec;
    std::filesystem::remove_all(crawlBase, ec);
    WriteDummyFile(dummyZip, kDummyZip, sizeof(kDummyZip));
    WriteDummyFile(crawlRoot / L"batch1" / L"sci-fi" / L"space_opera.zip", kDummyZip, sizeof(kDummyZip));
    WriteDummyFile(crawlRoot / L"__MACOSX" / L"junk.jpg", kTinyPng, sizeof(kTinyPng));

    // Multi-root Favorites crawler + MakeThumbItemForPath
    mm::ThumbItem favItem;
    Check(mm::MakeThumbItemForPath(dummyZip.wstring(), 380, favItem) &&
          favItem.kind == mm::ThumbItemKind::Archive && favItem.name == L"dummy_book.zip",
          "MakeThumbItemForPath builds Archive item");
    std::vector<mm::ThumbItem> multi;
    std::atomic<uint64_t> mgen{ 1 };
    mm::CrawlMultiRootThumbItemsRecursive(
        { crawlRoot.wstring() },
        380, &mgen, 1, 8, 1000,
        [&](std::vector<mm::ThumbItem>&& b) {
            for (auto& it : b) multi.push_back(std::move(it));
        });
    bool sawFavPrefix = false;
    for (const auto& it : multi) {
        if (it.name == L"space_opera.zip" && it.relDir == L"_mm_crawl_fixture\\batch1\\sci-fi") {
            sawFavPrefix = true;
        }
    }
    Check(sawFavPrefix, "CrawlMultiRootThumbItemsRecursive prefixes relDir with favorite root name");

    // Zero-copy dual filter: Japanese circle/bullet title + 1-char latency over 10k entries
    std::vector<mm::SearchEntry> base10k;
    std::vector<mm::ArchiveSortKey> baseKeys10k;
    std::vector<mm::SearchEntry> sub10k;
    std::vector<mm::ArchiveSortKey> subKeys10k;
    sub10k.reserve(10000);
    subKeys10k.reserve(10000);
    for (int i = 0; i < 10000; i++) {
        std::wstring nm = (i == 9500)
            ? L"[\u30CD\u30AE\u30AA\u30B9]\u5973\u5B50\u25EF\u751F\u5E7C\u306A\u3058\u307F\u50AC\u25CF \u60AA\u9B54\u5951\u7D04.zip"
            : (L"archive_title_" + std::to_wstring(i) + L".zip");
        sub10k.push_back(mm::MakeSearchEntry(-(i + 2), nm, L"scraped"));
        mm::ArchiveSortKey sk;
        sk.fileName = nm;
        sk.rawIndex = (uint32_t)i;
        subKeys10k.push_back(std::move(sk));
    }
    auto hitOsana = mm::FilterThumbSearchEntriesDual(
        mm::ParseThumbSearchQuery(L"\u5E7C\u306A\u3058\u307F"), base10k, baseKeys10k, &sub10k, &subKeys10k, 1500);
    Check(hitOsana.size() == 1 && hitOsana[0] == -(9500 + 2),
          "Dual search matches title with circle/bullet symbols in scraped");
    double t1c0 = mm::GetMonotonicTimeSec();
    auto hit1c = mm::FilterThumbSearchEntriesDual(
        mm::ParseThumbSearchQuery(L"a"), base10k, baseKeys10k, &sub10k, &subKeys10k, 1500);
    double t1cMs = (mm::GetMonotonicTimeSec() - t1c0) * 1000.0;
    std::printf("  [INFO] Dual 1-char filter over 10k entries: hits=%zu elapsed=%.2fms\n", hit1c.size(), t1cMs);
    Check(hit1c.size() == 10000 && t1cMs < 80.0,
          "Dual 1-char filter over 10k entries stays fast (<80ms)");

    // Recursive crawler test on self-contained temp fixture
    std::atomic<uint64_t> cgen{ 1 };
    std::vector<mm::ThumbItem> crawled;
    mm::CrawlFolderThumbItemsRecursive(
        crawlRoot.wstring(),
        380, &cgen, 1, 8, 1000,
        [&](std::vector<mm::ThumbItem>&& b) {
            for (auto& it : b) crawled.push_back(std::move(it));
        });
    bool sawNestedZip = false, sawJunk = false;
    for (const auto& it : crawled) {
        if (it.name == L"space_opera.zip" && it.relDir == L"batch1\\sci-fi") sawNestedZip = true;
        if (it.name.find(L"junk") != std::wstring::npos || it.relDir.find(L"__MACOSX") != std::wstring::npos) sawJunk = true;
    }
    Check(sawNestedZip && !sawJunk, "CrawlFolderThumbItemsRecursive finds subfolder zip & skips __MACOSX");

    // Romaji <-> Hiragana <-> Katakana (zero-IME Tier 1)
    Check(mm::RomajiToHiraganaW(L"himitsu") == L"\u3072\u307F\u3064", "RomajiToHiraganaW himitsu");
    Check(mm::RomajiToHiraganaW(L"majo") == L"\u307E\u3058\u3087", "RomajiToHiraganaW majo");
    Check(mm::RomajiToHiraganaW(L"kappa") == L"\u304B\u3063\u3071", "RomajiToHiraganaW sokuon kappa");
    Check(mm::HiraganaToRomajiW(L"\u3072\u307F\u3064") == L"himitsu", "HiraganaToRomajiW himitsu");
    Check(mm::HiraganaToRomajiW(L"\u3058\u3085\u3063\u3055\u3044") == L"jussai", "HiraganaToRomajiW sokuon jussai");
    Check(mm::HiraganaToRomajiW(L"\u30C6\u30B9\u30C8") == L"tesuto", "HiraganaToRomajiW katakana tesuto");

    std::vector<mm::SearchEntry> jpEntries = {
        mm::MakeSearchEntry(0, L"himitsu.zip", L""),
        mm::MakeSearchEntry(1, L"\u3072\u307F\u3064.zip", L""),       // ひみつ.zip
        mm::MakeSearchEntry(2, L"\u30D2\u30DF\u30C4.zip", L""),       // ヒミツ.zip
        mm::MakeSearchEntry(3, L"\u79D8\u5BC6.zip", L""),             // 秘密.zip
        mm::MakeSearchEntry(4, L"\u9B54\u5973\u3068JK.zip", L""),     // 魔女とJK.zip
    };
    auto rTier1 = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"himitsu"), jpEntries);
    Check(rTier1.size() == 3 && rTier1[0] == 0 && rTier1[1] == 1 && rTier1[2] == 2,
          "Tier-1 'himitsu' matches romaji, hiragana, and katakana");
    auto rPrefix = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"himi"), jpEntries);
    Check(rPrefix.size() == 3, "Tier-1 incremental prefix 'himi' matches romaji, hiragana, and katakana");
    auto rRev = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"\u3072\u307F\u3064"), jpEntries);
    Check(rRev.size() == 3, "Tier-1 hiragana query matches romaji, hiragana, and katakana");

    // Tier-2 Windows MS-IME IFELanguage (opportunistic: verified live when JP IME present)
    std::wstring rd3, rd4;
    bool imeOk = mm::ProbeJpImeAndConvertKanji(L"\u79D8\u5BC6.zip", rd3) &&
                 mm::ProbeJpImeAndConvertKanji(L"\u9B54\u5973\u3068JK.zip", rd4);
    if (imeOk) {
        std::printf("  [INFO] MS-IME IFELanguage active (reading len=%zu/%zu)\n", rd3.size(), rd4.size());
        mm::SetSearchEntryReadings(jpEntries[3], rd3, L"");
        mm::SetSearchEntryReadings(jpEntries[4], rd4, L"");
        auto rAll = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"himitsu"), jpEntries);
        Check(rAll.size() == 4, "Tier-2 'himitsu' matches romaji + hiragana + katakana + kanji (秘密)");
        auto rHira = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"\u3072\u307F\u3064"), jpEntries);
        Check(rHira.size() == 4, "Tier-2 hiragana matches romaji + hiragana + katakana + kanji (秘密)");
        auto rMajo = mm::FilterThumbSearchEntries(mm::ParseThumbSearchQuery(L"majo jk"), jpEntries);
        Check(rMajo.size() == 1 && rMajo[0] == 4, "Tier-2 'majo jk' matches 魔女とJK.zip");
    } else {
        std::printf("  [INFO] MS-IME IFELanguage not installed; skipping Tier-2 Kanji assertions\n");
    }

    // CompactSearchEntry + DirSearchTable 136k benchmark + loose-image & tombstone check
    mm::DirSearchTable cDirTable;
    std::vector<mm::CompactSearchEntry> cBase;
    std::vector<mm::CompactSearchEntry> cSub;
    cSub.reserve(136000);
    double tb0 = mm::GetMonotonicTimeSec();
    for (int i = 0; i < 136000; i++) {
        int di = cDirTable.Intern((i < 13000) ? L"d12\\wallpapers" : (L"manga\\batch_" + std::to_wstring(i / 40)));
        std::wstring nm;
        if (i == 12500) nm = L"skyline_sunset_wallpaper_4k.png";
        else if (i == 135000) nm = L"[\u30CD\u30AE\u30AA\u30B9]\u5973\u5B50\u25EF\u751F\u5E7C\u306A\u3058\u307F\u50AC\u25CF \u60AA\u9B54\u5951\u7D04.zip";
        else if (i == 135001) nm = L"deleted_placeholder.zip";
        else nm = L"wp_" + std::to_wstring(i) + L".jpg";
        cSub.push_back(mm::MakeCompactSearchEntry(-(i + 2), di, nm));
    }
    double buildMs = (mm::GetMonotonicTimeSec() - tb0) * 1000.0;
    cSub[135001].index = -1; // Simulate tombstoned reconcile deletion
    double tf0 = mm::GetMonotonicTimeSec();
    auto hitWp = mm::FilterCompactSearchEntriesDual(
        mm::ParseThumbSearchQuery(L"d12 skyline"), cBase, nullptr, &cSub, &cDirTable, 1500);
    double qWpMs = (mm::GetMonotonicTimeSec() - tf0) * 1000.0;
    double tf1 = mm::GetMonotonicTimeSec();
    auto hitJp136k = mm::FilterCompactSearchEntriesDual(
        mm::ParseThumbSearchQuery(L"\u5E7C\u306A\u3058\u307F"), cBase, nullptr, &cSub, &cDirTable, 1500);
    double qJpMs = (mm::GetMonotonicTimeSec() - tf1) * 1000.0;
    auto hitTomb = mm::FilterCompactSearchEntriesDual(
        mm::ParseThumbSearchQuery(L"deleted_placeholder"), cBase, nullptr, &cSub, &cDirTable, 1500);
    std::printf("  [INFO] Compact 136k: dirs=%zu build=%.1fms q('d12 skyline')=%.2fms q('幼なじみ')=%.2fms\n",
                cDirTable.dirs.size(), buildMs, qWpMs, qJpMs);
    Check(cDirTable.dirs.size() < 4000, "DirSearchTable deduplicates 136k entries to <4k dirs");
    Check(hitWp.size() == 1 && hitWp[0] == -(12500 + 2), "Compact dual search matches loose wallpaper in d12");
    Check(hitJp136k.size() == 1 && hitJp136k[0] == -(135000 + 2), "Compact dual search matches JP title in 136k set");
    Check(hitTomb.empty(), "Compact dual search skips tombstoned (-1) entries");
    Check(qWpMs < 150.0 && qJpMs < 150.0, "Compact 136k queries stay snappy (<150ms)");

    // Offline/missing root returns false so reconcile never deletes cached rows
    std::atomic<uint64_t> offlineGen{ 1 };
    bool offlineOk = mm::CrawlSingleRootThumbItemsRecursive(
        L"Z:\\__mmx64_nonexistent_drive_path__", L"offline", 380, &offlineGen, 1, 8, 1000, true, false,
        [](std::vector<mm::ThumbItem>&&) {});
    Check(!offlineOk, "CrawlSingleRootThumbItemsRecursive returns false for missing/offline root");

    // Verify loose images are included by default in CrawlSingleRootThumbItemsRecursive
    std::filesystem::path looseFixture = crawlRoot / L"batch1" / L"loose_sample.png";
    WriteDummyFile(looseFixture, kTinyPng, sizeof(kTinyPng));
    std::vector<mm::ThumbItem> crawlLoose;
    bool crawlOk = mm::CrawlSingleRootThumbItemsRecursive(
        crawlRoot.wstring(), L"_mm_crawl_fixture", 380,
        &offlineGen, 1, 8, 1000, true, false,
        [&](std::vector<mm::ThumbItem>&& b) {
            for (auto& it : b) crawlLoose.push_back(std::move(it));
        });
    _wremove(looseFixture.c_str());
    bool sawEmptyCacheKey = false;
    bool sawLooseImg = false;
    for (const auto& it : crawlLoose) {
        if (it.cacheKey.empty()) sawEmptyCacheKey = true;
        if (it.kind == mm::ThumbItemKind::LooseImage && it.name == L"loose_sample.png") sawLooseImg = true;
    }
    Check(crawlOk && sawEmptyCacheKey && sawLooseImg,
          "CrawlSingleRootThumbItemsRecursive includes loose images and skips upfront BCrypt cacheKey");
}

void TestAuditFixRegressions() {
    // 1. ClampConfig clamps live user inputs (preventing 0/negative underflows in dialogs)
    mm::AppConfig bad;
    bad.cacheDecodedMB = -50;
    bad.cacheVramMB = -1;
    bad.thumbWidth = 0;
    bad.thumbHeight = -10;
    bad.thumbColumn = 0;
    bad.imageSidebarMode = 9;
    bad.viewingPosition = -3;
    mm::ClampConfig(bad);
    Check(bad.cacheDecodedMB == 64 && bad.cacheVramMB == 64 &&
              bad.thumbWidth == 48 && bad.thumbHeight == 48 &&
              bad.thumbColumn == 1 &&
              bad.imageSidebarMode == 2 &&
              bad.viewingPosition == 0,
          "ClampConfig clamps negative/zero budgets, thumb dims, columns & enums");

    // 1b. Unit-aware pixel scroll step limits (literal px allows up to 10000, % stays capped)
    mm::AppConfig pxCfg;
    pxCfg.wtScrollUnit = 2;
    pxCfg.webtoonScrollStepPct = 1200;
    pxCfg.webtoonWheelStepPct = 800;
    pxCfg.wtKeyBoardHScrollSpeed = 1500;
    pxCfg.thScrollUnit = 2;
    pxCfg.thumbScrollSpeedPct = 900;
    mm::ClampConfig(pxCfg);
    Check(pxCfg.webtoonScrollStepPct == 1200 && pxCfg.webtoonWheelStepPct == 800 &&
              pxCfg.wtKeyBoardHScrollSpeed == 1500 && pxCfg.thumbScrollSpeedPct == 900,
          "ClampConfig permits literal pixel steps > 500 (up to 10000)");
    pxCfg.wtScrollUnit = 0;
    pxCfg.thScrollUnit = 0;
    mm::ClampConfig(pxCfg);
    Check(pxCfg.webtoonScrollStepPct == 500 && pxCfg.webtoonWheelStepPct == 500 &&
              pxCfg.wtKeyBoardHScrollSpeed == 500 && pxCfg.thumbScrollSpeedPct == 100,
          "ClampConfig still clamps percentage scroll units (500% webtoon, 100% thumbs)");

    // 2. kbRotateCCW (Shift+R) and kbSearch (Ctrl+F) defaults & INI round-trip
    mm::AppConfig kbCfg;
    Check(kbCfg.kbRotateCCW == mm::MakeKeybind('R', false, true) &&
              kbCfg.kbSearch == mm::MakeKeybind('F', true),
          "kbRotateCCW defaults to Shift+R and kbSearch defaults to Ctrl+F");
    kbCfg.kbRotateCCW = mm::MakeKeybind('Q', true, true);
    kbCfg.kbSearch = mm::MakeKeybind('S', false, false, true);
    std::wstring kbIni = MakeTempFilePathW(L"audit_kb.ini");
    TempFileGuard kbIniGuard{ kbIni };
    Check(mm::SaveConfigIni(kbIni, kbCfg), "SaveConfigIni succeeds with dynamic buffer & new keybinds");
    mm::AppConfig kbLoaded;
    Check(mm::LoadConfigIni(kbIni, kbLoaded) &&
              kbLoaded.kbRotateCCW == mm::MakeKeybind('Q', true, true) &&
              kbLoaded.kbSearch == mm::MakeKeybind('S', false, false, true),
          "SaveConfigIni/LoadConfigIni round-trips kbRotateCCW and kbSearch");

    // 3. Exact 11-format parity for OS file associations (.webm supported in-app only, not registered for OS assoc)
    const auto& assoc = mm::GetSupportedImageAssocExtensions();
    bool allKnown = (assoc.size() == 11);
    bool hasWebmAssoc = false;
    for (const auto& entry : assoc) {
        if (!mm::IsKnownImageExtensionW(L"sample" + entry.ext)) allKnown = false;
        if (_wcsicmp(entry.ext.c_str(), L".webm") == 0) hasWebmAssoc = true;
    }
    Check(allKnown && !hasWebmAssoc &&
              mm::IsKnownImageExtensionW(L"loop.webm") &&
              !mm::IsKnownImageExtensionW(L"a.jxl") &&
              !mm::IsKnownImageExtensionW(L"a.tga") &&
              !mm::IsKnownImageExtensionW(L"a.jxr") &&
              !mm::IsKnownImageExtensionW(L"a.ico") &&
              !mm::IsKnownImageExtensionW(L"a.dib"),
          "OS associations cover 11 image formats while .webm remains in-app only");

    // 4. SniffImageFormat accepts mif1+avif compatible brand and rejects mif1+heic
    auto makeFtyp = [](const char major[4], const char compat[4]) {
        std::vector<uint8_t> b(24, 0);
        b[3] = 24;
        std::copy_n("ftyp", 4, b.begin() + 4);
        std::copy_n(major, 4, b.begin() + 8);
        std::copy_n(major, 4, b.begin() + 16);
        std::copy_n(compat, 4, b.begin() + 20);
        return b;
    };
    auto avifMif1 = makeFtyp("mif1", "avif");
    auto avisMif1 = makeFtyp("mif1", "avis");
    auto heicMif1 = makeFtyp("mif1", "heic");
    Check(mm::SniffImageFormat(avifMif1.data(), avifMif1.size()) == mm::ImageFormat::Avif &&
              mm::SniffImageFormat(avisMif1.data(), avisMif1.size()) == mm::ImageFormat::Avif &&
              mm::SniffImageFormat(heicMif1.data(), heicMif1.size()) != mm::ImageFormat::Avif,
          "SniffImageFormat handles mif1 compatible brands (accepts avif/avis, rejects heic)");

    // 5. FinalizeDecodedImageToFrame preserves multi-frame animation tail and totalBytes
    mm::DecodedImage animImg;
    animImg.frames.resize(3);
    for (int i = 0; i < 3; i++) {
        animImg.frames[i].width = 2;
        animImg.frames[i].height = 2;
        animImg.frames[i].stride = 8;
        animImg.frames[i].delayMs = (i + 1) * 50;
        animImg.frames[i].bgra.assign(16, (uint8_t)(i * 80));
    }
    auto f0 = mm::FinalizeDecodedImageToFrame(animImg);
    Check(f0 && f0->anim && f0->anim->frames.size() == 2 &&
              f0->anim->delaysMs.size() == 3 &&
              f0->anim->delaysMs[0] == 50 && f0->anim->delaysMs[1] == 100 && f0->anim->delaysMs[2] == 150 &&
              f0->anim->totalBytes == 32 &&
              f0->bgra[0] == 0 && f0->anim->frames[0].bgra[0] == 80 && f0->anim->frames[1].bgra[0] == 160,
          "FinalizeDecodedImageToFrame preserves frames 1..N-1, delays, and totalBytes");

    // 6. Synthetic 2-frame animated GIF89a decodes both frames & clamps <20ms delay to 100ms
    static const uint8_t kTinyAnimGif[] = {
        'G','I','F','8','9','a', 0x01,0x00, 0x01,0x00, 0x80,0x00,0x00,
        0xFF,0x00,0x00, 0x00,0x00,0xFF,
        0x21,0xFF,0x0B,'N','E','T','S','C','A','P','E','2','.','0',0x03,0x01,0x00,0x00,0x00,
        0x21,0xF9,0x04,0x04,0x00,0x00,0x00,0x00, // frame 0 delay=0ms -> clamps to 100ms
        0x2C,0x00,0x00,0x00,0x00,0x01,0x00,0x01,0x00,0x00, 0x02,0x02,0x44,0x01,0x00,
        0x21,0xF9,0x04,0x04,0x06,0x00,0x00,0x00, // frame 1 delay=60ms
        0x2C,0x00,0x00,0x00,0x00,0x01,0x00,0x01,0x00,0x00, 0x02,0x02,0x4C,0x01,0x00,
        0x3B
    };
    mm::DecodedImage gifOut;
    std::string gErr;
    mm::DecodeOptions gOpts;
    bool gOk = mm::DecodeImageFromMemory(kTinyAnimGif, sizeof(kTinyAnimGif), gOpts, gifOut, gErr);
    auto gFrame = gOk ? mm::FinalizeDecodedImageToFrame(gifOut) : nullptr;
    Check(gOk && gFrame && gFrame->anim && gFrame->anim->frames.size() == 1 &&
              gFrame->anim->delaysMs[0] == 100 && gFrame->anim->delaysMs[1] == 60,
          "2-frame animated GIF decodes both frames and clamps <20ms delay to 100ms");

    // 7. SniffImageFormat recognizes EBML+webm and rejects EBML+matroska (.mkv)
    std::vector<uint8_t> ebmlWebm = {
        0x1A,0x45,0xDF,0xA3, 0x01,0x00,0x00,0x00, 0x00,0x00,0x00,0x14,
        0x42,0x82,0x84,'w','e','b','m', 0x42,0x87,0x81,0x04
    };
    std::vector<uint8_t> ebmlMkv = {
        0x1A,0x45,0xDF,0xA3, 0x01,0x00,0x00,0x00, 0x00,0x00,0x00,0x18,
        0x42,0x82,0x88,'m','a','t','r','o','s','k','a', 0x42,0x87,0x81,0x04
    };
    Check(mm::SniffImageFormat(ebmlWebm.data(), ebmlWebm.size()) == mm::ImageFormat::Webm &&
              mm::SniffImageFormat(ebmlMkv.data(), ebmlMkv.size()) != mm::ImageFormat::Webm,
          "SniffImageFormat accepts EBML webm and rejects matroska mkv");

    // 8. Zoom lens config defaults, clamping, and MButton keybind roundtrip
    {
        wchar_t tmpDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring ini = std::wstring(tmpDir) + L"mmx64_p2_lens_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
        mm::AppConfig c;
        Check(c.lensSizePx == 240 && std::fabs(c.lensZoom - 2.0f) < 0.01f &&
                  mm::FormatKeybind(c.kbZoomLens) == "MButton",
              "Zoom lens defaults match 240px / 2.0x / MButton");
        c.lensSizePx = 9999;
        c.lensZoom = 0.5f;
        mm::ClampConfig(c);
        Check(c.lensSizePx == 600 && std::fabs(c.lensZoom - 1.2f) < 0.01f,
              "ClampConfig bounds lensSizePx (80..600) and lensZoom (1.2..8.0)");
        c.lensSizePx = 320;
        c.lensZoom = 3.5f;
        c.kbZoomLens = mm::ParseKeybind("Ctrl+MButton");
        Check(mm::MatchesKeybind(c.kbZoomLens, VK_MBUTTON, true, false, false),
              "ParseKeybind/MatchesKeybind supports Ctrl+MButton");
        Check(mm::SaveConfigIni(ini, c), "SaveConfigIni writes Zoom lens keys");
        mm::AppConfig loaded;
        Check(mm::LoadConfigIni(ini, loaded) &&
                  loaded.lensSizePx == 320 &&
                  std::fabs(loaded.lensZoom - 3.5f) < 0.01f &&
                  loaded.kbZoomLens == c.kbZoomLens,
              "LoadConfigIni roundtrips Zoom lens size, zoom, and keybind");
        DeleteFileW(ini.c_str());
    }

    // 9. Favorites view keybind default (/ = VK_OEM_2) & INI roundtrip
    {
        mm::AppConfig fc;
        Check(mm::FormatKeybind(fc.kbFavoritesView) == "/" &&
                  mm::MatchesKeybind(fc.kbFavoritesView, VK_OEM_2, false, false, false) &&
                  mm::ParseKeybind("/") == mm::MakeKeybind(VK_OEM_2),
              "kbFavoritesView defaults to '/' (VK_OEM_2) and parses cleanly");
        fc.kbFavoritesView = mm::MakeKeybind('G', false, true);
        std::wstring fini = MakeTempFilePathW(L"favview_kb.ini");
        TempFileGuard finiGuard{ fini };
        Check(mm::SaveConfigIni(fini, fc), "SaveConfigIni writes favoritesView keybind");
        mm::AppConfig floaded;
        Check(mm::LoadConfigIni(fini, floaded) &&
                  floaded.kbFavoritesView == mm::MakeKeybind('G', false, true),
              "LoadConfigIni roundtrips kbFavoritesView");
    }

    // 10. Controller parity actions clamp ceiling, defaults, and L3/R3 INI roundtrip
    {
        mm::AppConfig pc;
        Check(pc.padBtnA == (int)mm::PadAction::MouseLeftClick &&
                  pc.padBtnL3 == (int)mm::PadAction::None &&
                  pc.padBtnR3 == (int)mm::PadAction::ToggleZoomLens,
              "Controller defaults map A=MouseLeftClick, L3=None, R3=ToggleZoomLens");
        pc.padBtnX = (int)mm::PadAction::MarkFavorite;
        pc.padBtnY = (int)mm::PadAction::FavoritesView;
        pc.padBtnBack = (int)mm::PadAction::ToggleZoomLens;
        pc.padBtnStart = (int)mm::PadAction::CycleScaleMode;
        pc.padBtnL3 = (int)mm::PadAction::MarkFavorite;
        pc.padBtnR3 = (int)mm::PadAction::MouseLeftClick;
        pc.padBtnA = (int)mm::PadAction::SearchThumbs; // Disallowed on controller -> resets to None
        pc.padBtnB = 99;                                // Out of range -> resets to None
        mm::ClampConfig(pc);
        Check(pc.padBtnX == (int)mm::PadAction::MarkFavorite &&
                  pc.padBtnY == (int)mm::PadAction::FavoritesView &&
                  pc.padBtnBack == (int)mm::PadAction::ToggleZoomLens &&
                  pc.padBtnStart == (int)mm::PadAction::CycleScaleMode &&
                  pc.padBtnA == (int)mm::PadAction::None &&
                  pc.padBtnB == (int)mm::PadAction::None,
              "ClampConfig resets disallowed and out-of-range controller bindings to None");
        std::wstring pini = MakeTempFilePathW(L"pad_l3r3.ini");
        TempFileGuard piniGuard{ pini };
        Check(mm::SaveConfigIni(pini, pc), "SaveConfigIni writes btnL3/btnR3");
        mm::AppConfig ploaded;
        Check(mm::LoadConfigIni(pini, ploaded) &&
                  ploaded.padBtnL3 == (int)mm::PadAction::MarkFavorite &&
                  ploaded.padBtnR3 == (int)mm::PadAction::MouseLeftClick,
              "LoadConfigIni roundtrips btnL3 and btnR3");
    }

    // 11. Unified ActionMeta registry, unbound Page Jump + pageJumpCount, and 4-way [Gestures] config
    {
        const auto& meta = mm::GetActionMetaList();
        bool seen[31]{};
        bool metaOk = (meta.size() == 31);
        bool noneBothOk = false;
        bool clickNoGest = false;
        int padHiddenCount = 0;
        for (const auto& m : meta) {
            int id = (int)m.id;
            if (id < 0 || id > 30 || seen[id] || !m.label || !m.label[0]) {
                metaOk = false;
                break;
            }
            seen[id] = true;
            if (m.id == mm::PadAction::None) noneBothOk = (m.allowPad && m.allowGesture);
            if (m.id == mm::PadAction::MouseLeftClick) clickNoGest = (m.allowPad && !m.allowGesture);
            bool isFiltered = (m.id == mm::PadAction::SearchThumbs ||
                               m.id == mm::PadAction::CopyName ||
                               m.id == mm::PadAction::RecycleImage ||
                               m.id == mm::PadAction::ToggleLinear ||
                               m.id == mm::PadAction::ImageProps);
            if (isFiltered) {
                if (!m.allowPad && m.allowGesture) padHiddenCount++;
                else metaOk = false;
            } else if (!m.allowPad) {
                metaOk = false;
            }
        }
        Check(metaOk && noneBothOk && clickNoGest && padHiddenCount == 5 &&
                  mm::IsRepeatablePadAction((int)mm::PadAction::NextPage) &&
                  mm::IsRepeatablePadAction((int)mm::PadAction::PrevPage) &&
                  mm::IsRepeatablePadAction((int)mm::PadAction::ScrollDown) &&
                  mm::IsRepeatablePadAction((int)mm::PadAction::ScrollUp) &&
                  mm::IsRepeatablePadAction((int)mm::PadAction::PageJumpFwd) &&
                  mm::IsRepeatablePadAction((int)mm::PadAction::PageJumpBack) &&
                  !mm::IsRepeatablePadAction((int)mm::PadAction::ToggleFullscreen) &&
                  !mm::IsRepeatablePadAction((int)mm::PadAction::MouseLeftClick),
              "GetActionMetaList covers 0..30 uniquely, filters 5 non-pad actions, and flags repeat rules");

        mm::AppConfig gc;
        Check(gc.pageJumpCount == 10 &&
                  gc.kbPageJumpFwd == 0 &&
                  gc.kbPageJumpBack == 0 &&
                  gc.gestureUp == (int)mm::PadAction::ToggleFullscreen &&
                  gc.gestureDown == (int)mm::PadAction::SmartThumbsOrBack &&
                  gc.gestureLeft == (int)mm::PadAction::FavoritesView &&
                  gc.gestureRight == (int)mm::PadAction::ToggleWebtoon,
              "Defaults: pageJumpCount=10, kbPageJump unbound, 4-way gestures match spec");

        gc.pageJumpCount = 9999;
        gc.gestureUp = (int)mm::PadAction::MouseLeftClick;
        gc.gestureDown = 999;
        mm::ClampConfig(gc);
        Check(gc.pageJumpCount == 500 &&
                  gc.gestureUp == (int)mm::PadAction::None &&
                  gc.gestureDown == (int)mm::PadAction::None,
              "ClampConfig clamps pageJumpCount (1..500) and resets disallowed/invalid gestures to None");

        gc.pageJumpCount = 15;
        gc.gestureThresholdPx = 52;
        gc.gestureUp = (int)mm::PadAction::PageJumpBack;
        gc.gestureDown = (int)mm::PadAction::PageJumpFwd;
        gc.gestureLeft = (int)mm::PadAction::ContextMenu;
        gc.gestureRight = (int)mm::PadAction::OpenSettings;
        std::wstring gini = MakeTempFilePathW(L"gestures_cfg.ini");
        TempFileGuard giniGuard{ gini };
        Check(mm::SaveConfigIni(gini, gc), "SaveConfigIni writes [Gestures] and pageJumpCount");
        std::string rawIni;
        HANDLE hf = CreateFileW(gini.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD fsz = GetFileSize(hf, nullptr), rd = 0;
            rawIni.resize(fsz);
            ReadFile(hf, rawIni.data(), fsz, &rd, nullptr);
            CloseHandle(hf);
        }
        Check(rawIni.find("[Gestures]") != std::string::npos &&
                  rawIni.find("gestureThresholdPx=") == std::string::npos &&
                  rawIni.find("thresholdPx=52") != std::string::npos &&
                  rawIni.find("pageJumpCount=15") != std::string::npos,
              "SaveConfigIni stores thresholdPx only under [Gestures] (not duplicated in [Scroll])");

        mm::AppConfig gloaded;
        Check(mm::LoadConfigIni(gini, gloaded) &&
                  gloaded.pageJumpCount == 15 &&
                  gloaded.gestureThresholdPx == 52 &&
                  gloaded.gestureUp == (int)mm::PadAction::PageJumpBack &&
                  gloaded.gestureDown == (int)mm::PadAction::PageJumpFwd &&
                  gloaded.gestureLeft == (int)mm::PadAction::ContextMenu &&
                  gloaded.gestureRight == (int)mm::PadAction::OpenSettings,
              "LoadConfigIni roundtrips [Gestures] and pageJumpCount");

        // Legacy [Scroll] gestureThresholdPx fallback when [Gestures] is absent
        std::wstring legIni = MakeTempFilePathW(L"gestures_legacy.ini");
        TempFileGuard legGuard{ legIni };
        const char* legContent = "[Scroll]\r\ngestureThresholdPx=47\r\n";
        HANDLE lf = CreateFileW(legIni.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD lw = 0;
        if (lf != INVALID_HANDLE_VALUE) { WriteFile(lf, legContent, (DWORD)strlen(legContent), &lw, nullptr); CloseHandle(lf); }
        mm::AppConfig legLoaded;
        Check(mm::LoadConfigIni(legIni, legLoaded) && legLoaded.gestureThresholdPx == 47,
              "LoadConfigIni falls back to legacy [Scroll] gestureThresholdPx when [Gestures] absent");

        // Precedence: [Gestures] thresholdPx wins even when [Scroll] appears after [Gestures]
        std::wstring precIni = MakeTempFilePathW(L"gestures_prec.ini");
        TempFileGuard precGuard{ precIni };
        const char* precContent = "[Gestures]\r\nthresholdPx=61\r\n[Scroll]\r\ngestureThresholdPx=47\r\n";
        HANDLE pf = CreateFileW(precIni.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD pw2 = 0;
        if (pf != INVALID_HANDLE_VALUE) { WriteFile(pf, precContent, (DWORD)strlen(precContent), &pw2, nullptr); CloseHandle(pf); }
        mm::AppConfig precLoaded;
        Check(mm::LoadConfigIni(precIni, precLoaded) && precLoaded.gestureThresholdPx == 61,
              "LoadConfigIni prefers [Gestures] thresholdPx over legacy [Scroll] gestureThresholdPx");
    }

    // 12. Right-stick radial cubic cursor curve & padRightStickSpeed clamp/INI roundtrip
    {
        double ox = 9.0, oy = 9.0;
        mm::GamepadInput::ShapeRadialCursorStick(0.10, 0.10, 0.22, ox, oy);
        Check(ox == 0.0 && oy == 0.0,
              "ShapeRadialCursorStick zeroes input inside radial deadzone");

        // Diagonal full tilt (1, 1) has magnitude capped at 1.0 (no sqrt(2) boost)
        double dx = 0.0, dy = 0.0;
        mm::GamepadInput::ShapeRadialCursorStick(1.0, 1.0, 0.22, dx, dy);
        double dMag = std::hypot(dx, dy);
        Check(std::fabs(dMag - 1.0) < 1e-6 && std::fabs(dx - dy) < 1e-6,
              "ShapeRadialCursorStick caps diagonal full-tilt magnitude at 1.0");

        // Mid-tilt blended cubic response is strictly smaller than linear & monotonic
        double mx1 = 0.0, my1 = 0.0, mx2 = 0.0, my2 = 0.0;
        mm::GamepadInput::ShapeRadialCursorStick(0.45, 0.0, 0.22, mx1, my1);
        mm::GamepadInput::ShapeRadialCursorStick(0.75, 0.0, 0.22, mx2, my2);
        double linMid = (0.45 - 0.22) / (1.0 - 0.22);
        Check(mx1 > 0.0 && mx1 < linMid && mx2 > mx1 && std::fabs(my1) < 1e-9,
              "ShapeRadialCursorStick gives gentle monotonic cubic precision at mid-tilt");

        mm::AppConfig rc;
        Check(std::fabs(rc.padRightStickSpeed - 700.0) < 0.01,
              "padRightStickSpeed defaults to 700 px/s");
        rc.padRightStickSpeed = 50.0;
        mm::ClampConfig(rc);
        Check(std::fabs(rc.padRightStickSpeed - 200.0) < 0.01,
              "ClampConfig floors padRightStickSpeed at 200");
        rc.padRightStickSpeed = 9000.0;
        mm::ClampConfig(rc);
        Check(std::fabs(rc.padRightStickSpeed - 2500.0) < 0.01,
              "ClampConfig caps padRightStickSpeed at 2500");

        rc.padRightStickSpeed = 1000.0;
        std::wstring rini = MakeTempFilePathW(L"rstick_speed.ini");
        TempFileGuard riniGuard{ rini };
        Check(mm::SaveConfigIni(rini, rc), "SaveConfigIni writes rightStickSpeed");
        mm::AppConfig rloaded;
        Check(mm::LoadConfigIni(rini, rloaded) && std::fabs(rloaded.padRightStickSpeed - 1000.0) < 0.01,
              "LoadConfigIni roundtrips rightStickSpeed");
    }
}

std::vector<uint8_t> MakeTinyBmpBytes(int w, int h, uint8_t b, uint8_t g, uint8_t r) {
    int rowStride = ((w * 3) + 3) & ~3;
    uint32_t imgSize = (uint32_t)(rowStride * h);
    uint32_t fileSize = 54u + imgSize;
    std::vector<uint8_t> out(fileSize, 0);
    auto putU16 = [&](size_t off, uint16_t v) { out[off] = (uint8_t)(v & 0xFF); out[off + 1] = (uint8_t)(v >> 8); };
    auto putU32 = [&](size_t off, uint32_t v) {
        out[off] = (uint8_t)(v & 0xFF); out[off + 1] = (uint8_t)((v >> 8) & 0xFF);
        out[off + 2] = (uint8_t)((v >> 16) & 0xFF); out[off + 3] = (uint8_t)((v >> 24) & 0xFF);
    };
    out[0] = 'B'; out[1] = 'M';
    putU32(2, fileSize);
    putU32(10, 54);
    putU32(14, 40);
    putU32(18, (uint32_t)w);
    putU32(22, (uint32_t)h);
    putU16(26, 1);
    putU16(28, 24);
    putU32(34, imgSize);
    for (int y = 0; y < h; y++) {
        size_t row = 54u + (size_t)y * (size_t)rowStride;
        for (int x = 0; x < w; x++) {
            out[row + (size_t)x * 3 + 0] = b;
            out[row + (size_t)x * 3 + 1] = g;
            out[row + (size_t)x * 3 + 2] = r;
        }
    }
    return out;
}

void TestCachePoolAuditFixes() {
    auto bmp = MakeTinyBmpBytes(4, 4, 20, 120, 220);
    std::string expectedHash = mm::ComputeSha256Hex(bmp.data(), bmp.size());
    Check(expectedHash.size() == 64, "Expected BMP SHA-256 hash is 64 chars");

    mm::CachePoolConfig cfg;
    cfg.decodedBudgetBytes = 16u * 1024u * 1024u;
    cfg.compressedBudgetBytes = 8u * 1024u * 1024u;
    cfg.threadCount = 1;

    // (a) ThumbPreload Tier-1 frames keep 64-char SHA-256 contentHash for rotation persistence.
    {
        std::mutex cbMtx;
        std::condition_variable cbCv;
        int imgCallbacks = 0;
        mm::CachePool pool;
        pool.Start(nullptr, nullptr, cfg, [&](uint64_t, uint64_t, int, std::shared_ptr<const mm::DecodedFrame>, const std::string&) {
            std::lock_guard<std::mutex> lk(cbMtx);
            imgCallbacks++;
            cbCv.notify_all();
        });
        uint64_t pid = pool.GetOrAssignPageId(L"C:\\TestArc\\vol1.zip", 1000, 1, true, 0);
        pool.PutCompressed(pid, bmp);
        mm::CachedPageRequest req;
        req.pageId = pid;
        req.imageGen = pool.CurrentImageGen();
        req.pageIndex = 0;
        req.isArchive = true;
        req.containerPath = L"C:\\TestArc\\vol1.zip";
        req.priority = mm::kPrioThumbVisible;
        req.decodeToTier1 = true;
        req.category = mm::CacheJobCategory::ThumbPreload;
        pool.Enqueue(req);

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!pool.HasDecoded(pid) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        auto f = pool.GetDecoded(pid);
        Check(f != nullptr, "ThumbPreload decoded frame into Tier-1");
        Check(f && f->contentHash.size() == 64 && f->contentHash == expectedHash,
              "ThumbPreload Tier-1 frame carries matching 64-char SHA-256 contentHash");
        pool.Stop();
    }

    // (b) Corrupt same-gen ImagePage (with duplicate waiter) never infinite-loops;
    //     and colliding ImagePage behind ThumbPreload receives onPageReady wake-up.
    {
        std::mutex cbMtx;
        std::condition_variable cbCv;
        int badCallbacks = 0;
        std::vector<std::pair<int, bool>> goodCallbacks;
        mm::CachePool pool;
        uint64_t badPid = pool.GetOrAssignPageId(L"C:\\TestArc\\bad.zip", 10, 1, true, 0);
        uint64_t racePid = pool.GetOrAssignPageId(L"C:\\TestArc\\race.zip", 2000, 1, true, 0);
        pool.PutCompressed(badPid, std::vector<uint8_t>{ 'B', 'A', 'D', '!' });
        pool.PutCompressed(racePid, bmp);

        // Start 1 worker first (Start calls Stop which bumps imageGen!), then read current gen.
        uint64_t g = 0;
        pool.Start(nullptr, nullptr, cfg, [&](uint64_t gen, uint64_t pid, int pIdx, std::shared_ptr<const mm::DecodedFrame> fr, const std::string&) {
            std::lock_guard<std::mutex> lk(cbMtx);
            if (pid == badPid) badCallbacks++;
            else if (pid == racePid && gen == g) goodCallbacks.emplace_back(pIdx, fr != nullptr);
            cbCv.notify_all();
        });
        g = pool.CurrentImageGen();
        mm::CachedPageRequest br;
        br.pageId = badPid; br.imageGen = g; br.pageIndex = 0; br.isArchive = true;
        br.containerPath = L"C:\\TestArc\\bad.zip"; br.priority = mm::kPrioCurrentPage;
        br.decodeToTier1 = true; br.category = mm::CacheJobCategory::ImagePage;
        pool.Enqueue(br);
        pool.Enqueue(br);

        // Enqueue ThumbPreload then ImagePage for the same pageId; ImagePage must receive a valid frame.
        mm::CachedPageRequest tp;
        tp.pageId = racePid; tp.imageGen = g; tp.pageIndex = 0; tp.isArchive = true;
        tp.containerPath = L"C:\\TestArc\\race.zip"; tp.priority = mm::kPrioCurrentPage;
        tp.decodeToTier1 = true; tp.category = mm::CacheJobCategory::ThumbPreload;
        mm::CachedPageRequest ip = tp;
        ip.pageIndex = 3;
        ip.category = mm::CacheJobCategory::ImagePage;
        pool.Enqueue(tp);
        pool.Enqueue(ip);

        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        auto st = pool.GetStats();
        {
            std::lock_guard<std::mutex> lk(cbMtx);
            Check(badCallbacks == 1, "Corrupt same-gen ImagePage does not infinite-loop");
            Check(!goodCallbacks.empty() && goodCallbacks[0].first == 3 && goodCallbacks[0].second,
                  "ImagePage promoted/deferred behind ThumbPreload delivers onPageReady");
        }
        Check(st.pendingJobs == 0 && st.inFlightPages == 0,
              "CachePool drains cleanly with zero stuck jobs/in-flight pages");
        pool.Stop();
    }

    // (c) O(1) queuedPageIndex dedup, bulk-cancel rebuilds, and swap-pop priority order integrity.
    {
        mm::CachePool pool; // Not started yet -> deterministic queue state
        std::vector<uint64_t> pidsA, pidsB;
        for (int i = 0; i < 10; i++) {
            pidsA.push_back(pool.GetOrAssignPageId(L"C:\\FolderA\\vol1.zip", 1000, 1, true, (uint32_t)i));
            pidsB.push_back(pool.GetOrAssignPageId(L"C:\\FolderB\\vol2.zip", 1000, 1, true, (uint32_t)i));
        }
        uint64_t g = pool.CurrentImageGen();
        auto mkReq = [&](uint64_t pid, const wchar_t* path, int prio, int idx, mm::CacheJobCategory cat) {
            mm::CachedPageRequest r;
            r.pageId = pid; r.imageGen = g; r.pageIndex = idx; r.isArchive = true;
            r.containerPath = path; r.priority = prio; r.decodeToTier1 = true; r.category = cat;
            return r;
        };
        for (int i = 0; i < 10; i++) {
            pool.Enqueue(mkReq(pidsA[i], L"C:\\FolderA\\vol1.zip", 500 + i, i, mm::CacheJobCategory::ThumbPreload));
            pool.Enqueue(mkReq(pidsB[i], L"C:\\FolderB\\vol2.zip", 500 + i, i, mm::CacheJobCategory::ThumbPreload));
        }
        Check(pool.GetStats().pendingJobs == 20, "Initial enqueue adds 20 unique jobs");
        // Re-enqueue duplicates -> O(1) dedup keeps count at 20
        for (int i = 0; i < 10; i++) {
            pool.Enqueue(mkReq(pidsA[i], L"C:\\FolderA\\vol1.zip", 400 + i, i, mm::CacheJobCategory::ThumbPreload));
        }
        Check(pool.GetStats().pendingJobs == 20, "Duplicate enqueue deduplicates in O(1)");

        // Bulk cancel via EvictOutsideFolder & verify index rebuild keeps dedup intact
        pool.EvictOutsideFolder(L"C:\\FolderA");
        Check(pool.GetStats().pendingJobs == 10, "EvictOutsideFolder drops FolderB queued jobs");
        pool.Enqueue(mkReq(pidsA[0], L"C:\\FolderA\\vol1.zip", 50, 0, mm::CacheJobCategory::ThumbPreload));
        Check(pool.GetStats().pendingJobs == 10, "Dedup still works after EvictOutsideFolder rebuild");

        // Bulk cancel via TrimThumbPreloads & verify dedup after rebuild
        pool.TrimThumbPreloads({}, {});
        Check(pool.GetStats().pendingJobs == 0, "TrimThumbPreloads drops remaining ThumbPreload jobs");

        // Enqueue 10 ImagePage jobs before starting worker: verify dedup & promotion don't duplicate.
        for (int i = 0; i < 10; i++) {
            pool.PutCompressed(pidsA[i], bmp);
            pool.Enqueue(mkReq(pidsA[i], L"C:\\FolderA\\vol1.zip", 100 - i * 5, i, mm::CacheJobCategory::ImagePage));
        }
        // Promote index 0 (prio 100) to highest priority (1) without duplicating
        pool.Enqueue(mkReq(pidsA[0], L"C:\\FolderA\\vol1.zip", 1, 0, mm::CacheJobCategory::ImagePage));
        Check(pool.GetStats().pendingJobs == 10, "Priority promotion does not duplicate queued ImagePage");

        // Now start 1 worker and verify swap-pop drains all 10 promoted/re-enqueued jobs cleanly.
        std::vector<int> order;
        std::mutex oMtx;
        std::condition_variable oCv;
        pool.Start(nullptr, nullptr, cfg, [&](uint64_t, uint64_t, int pIdx, std::shared_ptr<const mm::DecodedFrame>, const std::string&) {
            std::lock_guard<std::mutex> lk(oMtx);
            order.push_back(pIdx);
            oCv.notify_all();
        });
        g = pool.CurrentImageGen();
        // Use a real priority burst on the active pool (start with valid bmp frames already in Tier-2).
        for (int i = 0; i < 10; i++) {
            pool.Enqueue(mkReq(pidsA[i], L"C:\\FolderA\\vol1.zip", 100 - i * 5, i, mm::CacheJobCategory::ImagePage));
        }
        {
            std::unique_lock<std::mutex> lk(oMtx);
            oCv.wait_for(lk, std::chrono::seconds(2), [&]() { return order.size() == 10; });
        }
        Check(order.size() == 10 && pool.GetStats().pendingJobs == 0 && pool.GetStats().inFlightPages == 0,
              "Swap-pop drains all 10 queued ImagePage jobs with zero stuck entries");
        pool.Stop();
    }
}

} // namespace

int main() {
    TestScrollPhysicsKinematics();
    TestSmoothDampedPhysics();
    TestHoldScrollTracker();
    TestConfigRoundTripAndImport();
    TestWebtoonInt64Layout();
    TestGpuLanczosAndTiling();
    TestRotationAndGamepad();
    TestFitWidthAndViewingPosition();
    TestAuditFixRegressions();
    TestCachePoolAuditFixes();
    std::printf("PHASE2 TESTS: passed=%d failed=%d\n", g_passed, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
