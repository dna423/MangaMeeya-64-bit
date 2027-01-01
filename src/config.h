#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mm {

// Keybind encoding: bits 0..15 = Win32 VK_* (0 = unbound), bits 16..18 = modifiers
constexpr uint32_t kKeyModCtrl  = 0x00010000u;
constexpr uint32_t kKeyModShift = 0x00020000u;
constexpr uint32_t kKeyModAlt   = 0x00040000u;
constexpr uint32_t kKeyVkMask   = 0x0000FFFFu;

constexpr uint32_t MakeKeybind(uint32_t vk, bool ctrl = false, bool shift = false, bool alt = false) {
    return (vk & kKeyVkMask) |
           (ctrl ? kKeyModCtrl : 0u) |
           (shift ? kKeyModShift : 0u) |
           (alt ? kKeyModAlt : 0u);
}

// Unified action enum shared by Controller & 4-Way Mouse Gestures (preserve exact IDs 0..16!)
enum class PadAction : int {
    None = 0,
    NextPage = 1,
    PrevPage = 2,
    ScrollDown = 3,
    ScrollUp = 4,
    NextContainer = 5,
    PrevContainer = 6,
    DrillUp = 7,
    ToggleThumbs = 8,
    ToggleWebtoon = 9,
    ToggleFullscreen = 10,
    RotateCW = 11,
    MarkFavorite = 12,
    FavoritesView = 13,
    ToggleZoomLens = 14,
    CycleScaleMode = 15,
    MouseLeftClick = 16,
    SmartThumbsOrBack = 17,
    RotateCCW = 18,
    ToggleTwoPage = 19,
    ToggleLinear = 20,
    PageJumpFwd = 21,
    PageJumpBack = 22,
    FirstPage = 23,
    LastPage = 24,
    ImageProps = 25,
    OpenSettings = 26,
    ContextMenu = 27,
    CopyName = 28,
    RecycleImage = 29,
    SearchThumbs = 30,
};

struct ActionMeta {
    PadAction id;
    const wchar_t* label;
    bool allowPad;
    bool allowGesture;
    bool repeatable;
};

const std::vector<ActionMeta>& GetActionMetaList();
bool IsRepeatablePadAction(int action);

// 1. Application Configuration (defaults mirror MangaMeeya.ini + v2.1 Webtoon/Scroll profile)
struct AppConfig {
    // Viewport & Display
    int scaleMode = 1;                    // 0 = Original (100%), 1 = Fit Width (MangaMeeya no-margin cover), 2 = Fit Window
    int origin = 1;                       // 0 = Top-Left (LTR), 1 = Top-Right (RTL)
    int viewingPosition = 3;              // 0=ReadingDir, 1=Left, 2=Right, 3=CenterH (default), 4=CenterV, 5=CenterMiddle, 6=PanLock
    int centering = 0;                    // 0 = Off, 1 = On
    int autoRead = 1;                     // 1 = Background pre-read/pre-cache (MangaMeeya7 DAT_00505c30)
    int continuousBrowsing = 1;           // 1 = Right on last page / Left on cover hops sibling archive/folder
    int linearLightLanczos = 1;           // 1 = sRGB->Linear->Lanczos3->sRGB, 0 = sRGB space
    float antiRinging = 1.0f;             // 0.0..1.0 local 4-tap neighborhood clamp strength
    uint32_t bgColorRgb = 0x808080;       // MangaMeeya.ini Color=8421504 (medium gray)
    int startFullscreen = 0;              // 0 = Windowed on launch, 1 = Fullscreen
    int showOsd = 1;                      // 1 = Show readable top-left info banner in ImageView
    int osdFontSize = 18;                 // Bold DirectWrite OSD banner font size (px)
    int scrubBarEdge = 1;                 // 0 = Off, 1 = Bottom, 2 = Left, 3 = Right
    int imageSidebarMode = 1;             // ImageView scrollbar: 0 = None, 1 = Auto-Hide, 2 = Show (Thumbnail view always shows)
    int twoPageMode = 0;                  // 0 = Single page, 1 = Two-page spread
    int twoPageRtl = 1;                   // 1 = Manga RTL (right=first, left=second), 0 = LTR
    int twoPageCoverSingle = 1;           // 1 = Display page 0 (cover) alone before pairing 1-2, 3-4
    int twoPageGapPx = 4;                 // Horizontal gap between spread pages
    int lensSizePx = 240;                 // Zoom lens diameter at 100% DPI (80..600)
    float lensZoom = 2.0f;                // Zoom lens magnification (1.2..8.0, Ctrl+Scroll adjusts live)
    int pageJumpCount = 10;               // Configurable N-page skip for Page Jump Fwd/Back (1..500)

    // Window Placement Persistence
    int winX = -32000;                    // -32000 = CW_USEDEFAULT
    int winY = -32000;
    int winW = 1280;
    int winH = 820;
    int winMaximized = 0;
    int allowMultiInstance = 0;           // 0 = single instance (forwards new opens via WM_COPYDATA)

    // Scroll Physics (MangaMeeya7 FUN_00495bd0 / FUN_004959e0)
    int smoothScroll = 1;
    double smoothScrollSpeed = 0.0;       // v0 (px/s)
    double smoothScrollAccel = 30000.0;   // a (px/s^2)
    double maxSpeedPxPerSec = 30000.0;    // 0 = uncapped (120px / 4ms w/ timeBeginPeriod(1))
    int scrollUnit = 0;                   // 0 = % viewport, 1 = % image, 2 = literal px
    int keyBoardHScrollSpeed = 40;
    int keyBoardVScrollSpeed = 40;
    int mouseWheelHScrollSpeed = 10;
    int mouseWheelVScrollSpeed = 10;

    // Optional Hold-to-Scroll (DISABLED by default per user preference)
    int holdToScrollEnabled = 0;
    int holdDelayMs = 100;
    double mangaHoldSpeedPxPerSec = 1800.0;

    // Webtoon / Virtual Continuous Strip Mode (physics defaults mirror Normal scroll profile)
    float autoWebtoonRatio = 2.5f;        // height/width >= 2.5 triggers auto-detect (0 = off)
    int webtoonFitWidthPct = 100;         // 30..100% centered column width
    int webtoonScrollStepPct = 40;        // Down/Up tap step (% viewport / unit)
    int webtoonWheelStepPct = 10;         // Wheel notch step (% viewport / unit)
    double webtoonHoldSpeedPxPerSec = 1800.0;
    int webtoonGapPx = 0;                 // Vertical gap between stitched pages
    int wtSmoothScroll = 1;
    double wtSmoothScrollAccel = 30000.0;
    double wtMaxSpeedPxPerSec = 30000.0;
    int wtScrollUnit = 0;
    int wtKeyBoardHScrollSpeed = 40;
    int wtHoldToScrollEnabled = 0;
    int wtHoldDelayMs = 100;

    // Mouse Gestures & Gamepad (4-way right-drag gestures + lazy dynamic xinput1_4.dll)
    int gestureThresholdPx = 30;
    int gestureUp = (int)PadAction::ToggleFullscreen;
    int gestureDown = (int)PadAction::SmartThumbsOrBack;
    int gestureLeft = (int)PadAction::FavoritesView;
    int gestureRight = (int)PadAction::ToggleWebtoon;
    int gamepadEnabled = 1;               // Lazy dynamic xinput1_4.dll (0% CPU when disconnected/unfocused)

    // Controller Physics & Remappable Buttons ([Controller])
    double padStickMaxSpeed = 1600.0;     // px/s at full stick deflection
    double padStickAccel = 12000.0;       // px/s^2 velocity ramp for stick scrolling
    double padRightStickSpeed = 700.0;    // px/s max right-stick cursor speed (200..2500)
    double padStickDeadzone = 0.22;       // 0.05..0.50
    int padStickXMode = 0;                // 0 = Prev/Next Page (edge+repeat), 1 = Pan Horizontal
    int padAllowDiagonals = 0;            // 0 = first-direction/axis lock (no diagonals), 1 = allow diagonals
    int padDpadScrollPct = 40;            // % viewport per D-Pad Up/Down step
    double padDpadAccel = 30000.0;        // px/s^2 for D-Pad SmoothScroller
    double padDpadMaxSpeed = 30000.0;     // px/s cap for D-Pad SmoothScroller
    int padBtnA = (int)PadAction::MouseLeftClick;
    int padBtnB = (int)PadAction::DrillUp;
    int padBtnX = (int)PadAction::ToggleWebtoon;
    int padBtnY = (int)PadAction::ToggleThumbs;
    int padBtnLB = (int)PadAction::PrevPage;
    int padBtnRB = (int)PadAction::NextPage;
    int padBtnLT = (int)PadAction::PrevContainer;
    int padBtnRT = (int)PadAction::NextContainer;
    int padBtnStart = (int)PadAction::ToggleFullscreen;
    int padBtnBack = (int)PadAction::RotateCW;
    int padBtnL3 = (int)PadAction::None;
    int padBtnR3 = (int)PadAction::ToggleZoomLens;
    int padDpadUp = (int)PadAction::ScrollUp;
    int padDpadDown = (int)PadAction::ScrollDown;
    int padDpadLeft = (int)PadAction::PrevPage;
    int padDpadRight = (int)PadAction::NextPage;

    // Thumbnail Browser (ThumbNail4)
    int thumbColumn = 5;
    int thumbWidth = 380;
    int thumbHeight = 380;
    int thumbNameMode = 2;
    int thumbScrollSpeedPct = 12;         // Thumbnail wheel step (% viewport / unit)
    int thSmoothScroll = 1;               // Independent Thumbnails smooth scroll profile
    double thSmoothScrollAccel = 15000.0;
    double thMaxSpeedPxPerSec = 15000.0;
    int thScrollUnit = 0;                 // 0 = % viewport, 1 = % grid height, 2 = literal px
    int thumbSearchSubfolders = 1;        // 1 = Ctrl+F search crawls subfolders recursively by default
    int startInFavorites = 0;             // 1 = Re-open into Favorites view when launched with no CLI target
    std::vector<std::wstring> favoritePaths; // Cross-drive favorited folders and archives

    // Pre-Cache & Memory Budgets
    int prepageForward = 3;
    int prepageBackward = 3;
    int prepageDebounceMs = 100;
    int cacheDecodedMB = 1536;
    int cacheVramMB = 1024;
    int cacheCompressedMB = 512;
    int maxDecodeEdge = 0;                // 0 = unlimited in 64-bit
    int thumbPreloadPages = 3;            // First N pages pre-decoded for visible/hovered archives in thumbs
    int warmParentThumbs = 1;             // 1 = pre-warm parent folder SQLite thumbnails while reading
    int solidSinglePassMaxMB = 256;       // Single-pass Tier-2 extraction cap for solid .7z/.rar blocks

    // Storage & Diagnostics
    int portableCache = 0;
    int debugLog = 0;

    // Configurable Keybinds (defaults match current hardcoded layout)
    uint32_t kbNextPage      = MakeKeybind(0x27);             // Right
    uint32_t kbPrevPage      = MakeKeybind(0x25);             // Left
    uint32_t kbScrollDown    = MakeKeybind(0x28);             // Down
    uint32_t kbScrollUp      = MakeKeybind(0x26);             // Up
    uint32_t kbNextContainer = MakeKeybind(0x27, false, true);// Shift+Right
    uint32_t kbPrevContainer = MakeKeybind(0x25, false, true);// Shift+Left
    uint32_t kbPageJumpFwd   = 0;                             // Unbound by default (rebindable; skips pageJumpCount)
    uint32_t kbPageJumpBack  = 0;                             // Unbound by default (rebindable; skips pageJumpCount)
    uint32_t kbFirstPage     = MakeKeybind(0x24);             // Home
    uint32_t kbLastPage      = MakeKeybind(0x23);             // End
    uint32_t kbDrillUp       = MakeKeybind(0x08);             // Back
    uint32_t kbToggleThumbs  = MakeKeybind(0x74);             // F5
    uint32_t kbFullscreen    = MakeKeybind('F');              // F
    uint32_t kbToggleWebtoon = MakeKeybind('W');              // W
    uint32_t kbToggleTwoPage = MakeKeybind('D');              // D
    uint32_t kbToggleLinear  = MakeKeybind('L');              // L
    uint32_t kbScaleOrig     = MakeKeybind('1');              // 1
    uint32_t kbScaleFitW     = MakeKeybind('2');              // 2
    uint32_t kbScaleFitWin   = MakeKeybind('3');              // 3
    uint32_t kbImageProps    = MakeKeybind('I');              // I
    uint32_t kbCopyName      = MakeKeybind('C', true);        // Ctrl+C
    uint32_t kbDeleteFile     = MakeKeybind(0x2E);            // Delete
    uint32_t kbRotateCW       = MakeKeybind('R');             // R (non-webtoon only)
    uint32_t kbRotateCCW      = MakeKeybind('R', false, true);// Shift+R (non-webtoon only)
    uint32_t kbToggleFavorite = MakeKeybind('X');             // X (add/remove favorite folder or archive)
    uint32_t kbFavoritesView  = MakeKeybind(0xBF);            // / (VK_OEM_2; swap to/from Favorites view)
    uint32_t kbSearch         = MakeKeybind('F', true);       // Ctrl+F (thumbnail search)
    uint32_t kbZoomLens       = MakeKeybind(0x04);            // Middle click (VK_MBUTTON; rebindable)
};

// 2. Keybind Helpers
std::string FormatKeybind(uint32_t kb);
std::wstring FormatKeybindW(uint32_t kb);
uint32_t ParseKeybind(const std::string& text);
bool MatchesKeybind(uint32_t kb, uint32_t vk, bool ctrl, bool shift, bool alt);
void ResetDefaultKeybinds(AppConfig& cfg);
void ResetDefaultGestures(AppConfig& cfg);
void ResetDefaultControllerBindings(AppConfig& cfg);

// 3. Load / Save & Legacy MangaMeeya.ini Import
std::wstring GetDefaultConfigPath(const std::wstring& exeDir);
void ClampConfig(AppConfig& cfg);
bool LoadConfigIni(const std::wstring& path, AppConfig& cfg);
bool SaveConfigIni(const std::wstring& path, const AppConfig& cfg);
bool ImportLegacyMangaMeeyaIni(const std::wstring& legacyPath, AppConfig& cfg, std::string& summaryOut);

} // namespace mm
