#pragma once

#include "decoder.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mm {

// 1. Virtual Layout Types (int64_t offsets support 500+ page webtoons with zero overflow)
struct PageInput {
    uint64_t pageKey = 0;                          // Unique key (generation << 32 | pageIndex)
    int pageIndex = 0;
    int srcW = 0;                                  // Known or decoded width
    int srcH = 0;                                  // Known or decoded height
    uint8_t rotation = 0;                          // 0..3 quarter-turns CW (GPU UV rotation, non-webtoon)
    int animFrameIdx = 0;                          // Active animation frame (or stream serial)
    int animSlotIdx = -1;                          // GPU anim slot (0..7); -1 uses default per-mode slot
    bool decodeFailed = false;                     // True after decode error (stops infinite prefetch retry)
    const DecodedFrame* animFrameOverride = nullptr; // Transient frame pointer for streaming WebP playback
    std::string contentHash;                       // SHA-256 hex of encoded bytes for persistent rotation
    std::shared_ptr<const DecodedFrame> frame;     // Null if not yet decoded (placeholder rendered)
};

struct WebtoonLayoutItem {
    int pageIndex = 0;
    int64_t yTop = 0;
    int64_t scaledH = 0;
    int scaledW = 0;
    bool hasRealSize = false;
};

struct RenderSettings {
    bool linearLightLanczos = true;
    float antiRinging = 1.0f;
    uint32_t bgColorRgb = 0x808080;
    bool interactiveZoom = false;                  // True -> fast bilinear blit until settled
    size_t vramBudgetBytes = 1024ULL * 1024 * 1024;
    int osdFontSize = 18;
};

struct ScrubBarState {
    bool visible = false;
    int edge = 1;                // 1 = Bottom, 2 = Left, 3 = Right
    bool webtoonMode = false;
    int currentPage = 0;
    int totalPages = 0;
    double webtoonPct = 0.0;     // 0.0 .. 1.0
    bool hovering = false;
    int hoverPage = -1;
    double hoverPct = 0.0;
    bool dragging = false;
    std::wstring tooltipText;
};

struct ZoomLensState {
    bool active = false;
    float cursorX = 0.0f;
    float cursorY = 0.0f;
    float diameterPx = 240.0f;   // 100% DPI diameter; renderer scales by dpiScale
    float zoom = 2.0f;           // 1.2 .. 8.0 magnification
};

struct ScrubBarRects {
    float barX = 0, barY = 0, barW = 0, barH = 0;
    float trackX = 0, trackY = 0, trackW = 0, trackH = 0;
    bool vertical = false;
};

ScrubBarRects ComputeScrubBarRects(int vpW, int vpH, int edge, float dpiScale = 1.0f);

struct D2DAbiStatus {
    bool tested = false;
    bool getSizeOk = false;
    float reportedW = 0.0f;
    float reportedH = 0.0f;
    std::string note;
};

// 1b. Thumbnail Grid Types (ThumbNail4: 5 cols, 380x380 max, DirectWrite JP/CJK labels)
struct ThumbCellInput {
    uint64_t thumbKey = 0;                         // Unique per (viewGen, itemIndex, version)
    std::wstring label;
    std::wstring subLabel;                         // Relative subfolder path shown during Ctrl+F search
    std::wstring badge;                            // e.g. L"ZIP", L"7Z", L"RAR", L"DIR"
    bool isFolder = false;
    bool isArchive = false;
    bool selected = false;                         // Hover / keyboard cursor (blue outline)
    bool lastVisited = false;                      // Backed-out item marker (white outline)
    std::shared_ptr<const DecodedFrame> frame;     // Pre-sized <= 380x380 BGRA8 (null while loading)
};

struct ThumbGridCellRect {
    int index = 0;
    float cellX = 0, cellY = 0, cellW = 0, cellH = 0;
    float imgBoxX = 0, imgBoxY = 0, imgBoxW = 0, imgBoxH = 0;
    float labelX = 0, labelY = 0, labelW = 0, labelH = 0;
};

struct ThumbGridLayout {
    int cols = 1;
    int rows = 0;
    float cellW = 0;
    float cellH = 0;
    float totalH = 0;
    std::vector<ThumbGridCellRect> cells;
};

constexpr float kThumbScrollbarWidthPx = 16.0f;
constexpr float kThumbSearchBarHeightPx = 38.0f;

struct ThumbSearchBarState {
    bool visible = false;
    bool subfolders = true;
    bool hoverClear = false;
    bool hoverSubfolders = false;
    std::wstring countText;
    std::wstring emptyMessage;
};

struct ThumbSearchBarRects {
    float barX = 0, barY = 0, barW = 0, barH = 0;
    float inputX = 0, inputY = 0, inputW = 0, inputH = 0;
    float clearX = 0, clearY = 0, clearW = 0, clearH = 0;
    float countX = 0, countY = 0, countW = 0, countH = 0;
    float subX = 0, subY = 0, subW = 0, subH = 0;
};

ThumbSearchBarRects ComputeThumbSearchBarRects(int viewW, float dpiScale = 1.0f);

struct ThumbScrollbarRects {
    bool visible = false;
    float barX = 0, barY = 0, barW = 0, barH = 0;
    float trackX = 0, trackY = 0, trackW = 0, trackH = 0;
    float thumbX = 0, thumbY = 0, thumbW = 0, thumbH = 0;
};

ThumbScrollbarRects ComputeThumbScrollbarRects(int viewW, int viewH, float totalH, double scrollY, float topOffset = 0.0f, float dpiScale = 1.0f);

// 2. D3D11 Renderer (DXGI FLIP_DISCARD + Tiled >=16px Real Halo + Cached Lanczos-3 + D2D OSD/Grid)
class RendererD3D11 {
public:
    RendererD3D11();
    ~RendererD3D11();
    RendererD3D11(const RendererD3D11&) = delete;
    RendererD3D11& operator=(const RendererD3D11&) = delete;

    // Windowed mode initialization (HWND required). Falls back to WARP if hardware unavailable.
    bool Initialize(void* hwnd, int width, int height, std::string& errOut);
    // Split init for parallel cold launch:
    //   1. InitializeDeviceOnly() needs no HWND and may run on a worker thread.
    //   2. AttachWindow() must run on the main thread after joining the device thread.
    bool InitializeDeviceOnly(std::string& errOut);
    bool AttachWindow(void* hwnd, int width, int height, std::string& errOut);
    // Headless device initialization for automated GPU shader/tiling tests.
    bool InitializeHeadless(std::string& errOut);
    // One-shot override for the next Present() call (e.g. 0 on Frame 1 startup, then reverts to 1).
    void SetNextPresentSyncInterval(unsigned int syncInterval);
    bool IsInitialized() const;
    bool IsUsingWarp() const;

    bool Resize(int width, int height, bool& outDeviceLost);
    void SetDpiScale(float scale);
    float DpiScale() const;
    int ViewportW() const;
    int ViewportH() const;

    // Tears down VRAM cache & D3D/D2D objects and rebuilds cleanly (DXGI_ERROR_DEVICE_REMOVED).
    bool RecreateDevice(std::string& errOut);
    // Diagnostic hook to simulate device loss and verify clean recovery.
    void InvalidateAllVramTiles();
    // Drops cached VRAM tiles belonging to the specified page keys (e.g. trimmed middle pages).
    void EvictPageKeys(const std::vector<uint64_t>& pageKeys);

    D2DAbiStatus GetD2DAbiStatus() const;

    // Draws a single page centered/anchored at (scrollX, scrollY) with target dimensions (dstW, dstH).
    bool RenderSinglePage(
        const PageInput& page,
        int dstW,
        int dstH,
        double scrollX,
        double scrollY,
        const RenderSettings& settings,
        const std::wstring& osdText,
        bool& outDeviceLost);

    // Draws a two-page spread side by side (leftPage + optional rightPage) with cached Lanczos-3 tiles.
    bool RenderTwoPageSpread(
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
        bool& outDeviceLost);

    // Draws a virtual continuous vertical strip across all pages (only uploads visible + preload tiles).
    bool RenderWebtoonStrip(
        const std::vector<PageInput>& pages,
        const std::vector<WebtoonLayoutItem>& layout,
        int targetW,
        double scrollY,
        const RenderSettings& settings,
        const std::wstring& osdText,
        bool& outDeviceLost,
        double scrollX = 0.0);

    // Draws ThumbNail4 grid with DirectWrite JP/CJK labels & folder/archive badges.
    bool RenderThumbnailGrid(
        const std::vector<ThumbCellInput>& items,
        const ThumbGridLayout& layout,
        double scrollY,
        const RenderSettings& settings,
        const std::wstring& osdText,
        bool& outDeviceLost);

    void ClearThumbTextures();
    void ClearAnimSlot(int slotIdx);
    void ClearAnimSlots();

    // Offscreen test helper: resamples src (with optional prev/next neighbor frames for cross-page halo)
    // using the exact production tiled Lanczos-3 + box pre-reduction pipeline and reads back BGRA8 pixels.
    bool ResampleToBgraForTest(
        const DecodedFrame& src,
        const DecodedFrame* prevNeighbor,
        const DecodedFrame* nextNeighbor,
        int dstW,
        int dstH,
        const RenderSettings& settings,
        std::vector<uint8_t>& outBgra,
        std::string& errOut);

    // Offscreen test helper: draws src through VSQuad with quarter-turns CW (0..3) and reads back BGRA8.
    bool RotateQuadToBgraForTest(
        const DecodedFrame& src,
        int rotQuarters,
        std::vector<uint8_t>& outBgra,
        int& outW,
        int& outH,
        std::string& errOut);

    // Offscreen test helper: exercises GetOrBuildTile() + EvictVramIfNeeded() across two frames
    // under a tight budget smaller than a single tile to verify current-frame tiles are never self-evicted.
    bool VerifyCurrentFrameVramEvictionForTest(
        size_t& outOldTilesRemaining,
        size_t& outCurrentTilesRemaining,
        size_t& outCurrentTileBytes,
        size_t& outBudgetBytes,
        std::string& errOut);

    size_t VramCacheUsedBytes() const;
    size_t VramCachedTileCount() const;
    // Diagnostic hook: captures backbuffer center + bottom-right RGB right before Present().
    void SetDiagCaptureEnabled(bool enabled);
    bool GetLastDiagBackBufferRgb(uint32_t& outCenterRgb, uint32_t& outCornerRgb) const;
    void SetScrubBarState(const ScrubBarState& state);
    void SetZoomLensState(const ZoomLensState& state);
    void SetThumbScrollbarState(bool hovering, bool dragging);
    void SetThumbSearchBarState(const ThumbSearchBarState& state);
    void SetImageScrollbarState(bool visible, float totalH, double scrollY, bool hovering, bool dragging);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 3. Pure Layout Helper (computes int64_t Y-offsets for Webtoon Mode)
int64_t ComputeWebtoonLayout(
    const std::vector<PageInput>& pages,
    int targetW,
    int gapPx,
    double defaultAspect,
    std::vector<WebtoonLayoutItem>& outLayout);

// 4. Compute Fit dimensions matching ScaleMode (0=Original, 1=FitWidth, 2=FitWindow)
void ComputeScaledPageSize(
    int srcW, int srcH,
    int viewW, int viewH,
    int scaleMode,
    double userZoom,
    int& outDstW, int& outDstH);

// 4b. Compute height-matched side-by-side dimensions for two-page spread mode
void ComputeTwoPageScaledSizes(
    int leftSrcW, int leftSrcH,
    int rightSrcW, int rightSrcH,
    int viewW, int viewH,
    int scaleMode,
    int gapPx,
    double userZoom,
    int& outLW, int& outLH,
    int& outRW, int& outRH);

// 4c. Viewing Position anchor math (0=ReadingDir, 1=Left, 2=Right, 3=CenterH, 4=CenterV, 5=CenterMiddle, 6=PanLock)
void ComputeAnchoredScroll(
    int viewingPosition,
    int origin,
    double maxX, double maxY,
    double panLockFracX, double panLockFracY,
    double& outX, double& outY);

// 4d. Wide-only vertical->horizontal scroll redirect (non-webtoon, horizontal overflow only)
bool ShouldRedirectVerticalToHorizontal(bool webtoonMode, double maxX, double maxY);
double HorizontalScrollDirForVerticalInput(int viewingPosition, int origin);

// 5. Pure Thumbnail Grid Layout & Hit Testing
ThumbGridLayout ComputeThumbGridLayout(
    int viewW,
    int requestedCols,
    int maxCellW,
    int maxCellH,
    int labelH,
    int gap,
    int itemCount);

int HitTestThumbGrid(const ThumbGridLayout& layout, float clientX, float clientY, double scrollY);

// 6. VRAM Accounting & Single-Pass LRU Eviction Helpers (shared by renderer and unit tests)
size_t SubtractBytesClamped(size_t current, size_t delta);
std::vector<size_t> SelectLruEvictionIndices(
    const std::vector<std::pair<uint64_t, size_t>>& frameAndBytes,
    size_t currentBytes,
    size_t budgetBytes);

} // namespace mm
