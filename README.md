# MangaMeeyaX64 (MangaMeeya 64-bit)

An unofficial, clean-room, **minimalist** **64-bit native C++20 + Direct3D 11** manga and webtoon reader for Windows 10/11 — inspired by classic **MangaMeeya**. Not affiliated with or endorsed by the original MangaMeeya author.

> **Minimalist Version Notice:** This is intentionally a **bare-bones, stripped-down** reimplementation focused purely on fast reading, smooth scrolling, webtoons, and the thumbnail grid. It does **not** include classic MangaMeeya's extra features — no sidebars (FolderTree / BookList / BookRack / FileView), bookmarks/playlists, table of contents, AviSynth scripting, Susie `.spi` plugins, print engine, HTTP downloader, or image editor/undo stack. If you rely on those, stick with original MangaMeeya.

> **AI-Assisted Development Disclaimer:** This project was built collaboratively with **Google Gemini** (architecture, C++20/D3D11/Win32 implementation, profiling, and testing) and directed/tested by a human user. Review the source before running or modifying if you prefer audited human-only code.

---

## Why This Exists (Key Features)

MangaMeeya remains one of the snappiest manga readers ever built, but the legacy 32-bit binary struggles with modern Windows, huge images, Unicode paths, and new image formats. **MangaMeeyaX64** focuses strictly on the fast reading & thumbnail workflow with modern fixes:

- **True 64-bit Memory & High-Res Support:** Handles massive scans and tall vertical strips without 32-bit out-of-memory crashes.
- **Full Unicode, Long-Path & Japanese Path Support:** Opens `〜` (wave dash), CJK, emoji, and `>260`-character paths natively via both `<longPathAware>` manifest and automatic `\\?\` / `\\?\UNC\` Win32 path prefixing (`ToWin32LongPath`) — working even on default Windows 10/11 installs where `LongPathsEnabled` is `0` — across loose folders and `.zip`/`.7z`/`.rar`/`.cbz`/`.cbr`/`.epub` archives with no `Unicode.spi` or wrapper hacks.
- **Nested Archive Navigation (`kpidOffset` Zero-Copy):** Opens archives containing inner chapter archives (e.g. a cover image + `1.zip`–`11.zip`) without flattening startup times or spilling temp files to disk. `Store`-method inner ZIPs stream directly via `kpidOffset` (`RangeInStream`, zero inner RAM buffer); compressed/solid inner archives fall back automatically to an in-memory stream (`MemInStream`). Loose cover → `Right` enters `1.zip`, `Shift+Right` skips nested chapters straight to the next outer archive, `Left` from `1.zip` returns to the cover, and `Backspace` opens the outer archive's chapter/cover grid.
- **Cross-Drive Favorites (`View → Favorites`, `/`, `X`):** Combine favorited folders and archives from any drive into one unified thumbnail view (`[Favorites]` in `config.ini`). Press `X` (rebindable) or right-click any folder/archive in Thumbnail View to mark/unmark it, and press `/` (rebindable) to jump into Favorites from anywhere. Pressing `Backspace` inside Favorites steps out to the highlighted favorite's real parent folder on disk (breaking the loop into normal browsing), and pressing `/` or unchecking **View Favorites** exits unlocked to the parent folder of your last viewed image/archive (or back to the folder you came from). Automatically remembers Favorites across restarts (`startInFavorites` in `config.ini`) when closing on Favorites or inside any favorited path, clearing when exiting or opening something outside Favorites.
- **Persistent SQLite Favorites Index (`thumbs.db`):** Recursively indexes all favorited folders — **including loose image files** (e.g. large wallpaper directories) — inside the existing `SQLite WAL` `thumbs.db` with zero external daemons or background RAM when closed. Warm loads cached entries and normalized MS-IME Kanji readings off the UI thread when opening Favorites so keystroke 1 in `Ctrl+F` shows full match counts immediately, then silently reconciles disk additions/edits/deletions in the background (skipping offline/unmounted drives so cached rows are never wiped).
- **Everything-Style Thumbnail Search (`Ctrl+F`):** Slim inline dark search bar in Thumbnail View with native Win32 IME input, live match count, `[×]` clear button, and a `Subfolders: ON/OFF` recursive crawl toggle (ON by default, cached in memory until `F5` or leaving the folder).
  - **Tokenized, symbol-agnostic matching:** Order-independent AND matching (`author space opera` matches `[author291-san]how to be dominant in a opera set space!].zip`), fullwidth ASCII/space folding, Japanese NFD/halfwidth dakuten folding, and alphanumeric fallback ignoring `♪`, `♥`, brackets, underscores, and dashes (`spaceopera` matches `space♪opera`).
  - **Romaji / Hiragana / Katakana matching (no language pack required):** Built-in bidirectional transliteration lets typing `himitsu` (or incremental prefixes like `himi`) match `himitsu`, `ひみつ`, and `ヒミツ` out of the box on any Windows install.
  - **Kanji reading matching (requires Windows Japanese language pack):** Automatically detects the presence of **Microsoft Japanese IME (`IFELanguage` / `MSIME.Japan`)** in the background on launch — zero bundled dictionary bytes. When installed, `himitsu` and `ひみつ` also match Kanji titles like `秘密` (and `majo jk` matches `魔女とJK`). Resolved readings are cached persistently in `thumbs.db` (`ime_readings`). On systems without the Japanese IME, search degrades cleanly to Romaji/Hiragana/Katakana + exact Kanji text matching.
  - **Cache-safe filtering:** Keeps an immutable folder snapshot and freezes preload eviction while a query is active so typos or zero-match queries never wipe cached archives or re-upload VRAM textures.
- **Webtoon Continuous Vertical Strip Mode (`W`):** Automatically detects or toggles seamless vertical stitching for split webtoon images, with header-only dimension probing for exact scrubber length without wasted decoding and separate **Normal** and **Webtoon** scroll physics profiles.
- **Modern Image & Animation Formats Built In:**
  - **JPEG / Progressive / CMYK + ICC** (`libjpeg-turbo` SIMD + `lcms2` color management)
  - **PNG** (`libpng` + `zlib`, with straight-alpha compositing over the configured background color)
  - **WebP (static & animated)** (`libwebp` / `webpdemux`, with on-demand streaming playback for huge multi-hundred-frame animations so RAM stays flat instead of expanding to gigabytes)
  - **AVIF (8-bit & 10-bit native, incl. `mif1`/`msf1`/`miaf` brands)** (`libavif` + statically linked `dav1d`, zero Microsoft Store extension required)
  - **Animated GIF** (`stb_image` + Windows WIC fallback for truncated/quirky legacy GIFs missing a trailing `0x3B` terminator)
  - **BMP / TIFF** (WIC fallback for TIFF)
  - **Silent looping WebM** (Windows Media Foundation `IMFSourceReader`, **video-only — no audio or seek bar**, handles both 8-bit `yuv420p` and 10-bit VP9 Profile 2 `P010`/`NV12` via direct fixed-point BT.709/BT.601 conversion; intentionally excluded from `File → Associate Image Extensions...`)
  - Animations keep playing continuously across single-page view, two-page spreads, popup menus, Settings/Properties dialogs, and **visible-only Webtoon pages** (up to 8 active slots; off-screen decoders are released immediately on scroll).
- **GPU Linear-Light Lanczos-3 Scaling (`L`):** Precompiled DXBC shaders (zero runtime `d3dcompiler_47.dll` dependency), premultiplied-alpha resampling (clean transparent edges), linear-light resampling to keep manga screentones accurate, 4-tap anti-ringing, box pre-reduction above `4×`, and real neighbor halo tiling for seamless webtoons.
- **Two-Tier LRU Cache & Smart Eviction:** Tier-1 decoded `BGRA8` RAM cache + Tier-2 compressed bytes cache, single-pass batching for solid `.7z`/`.rar` archives, sibling edge preloading for seamless `Shift+Left` / `Shift+Right` archive hopping, folder-scoped eviction with a 15-container cap (keeping head/tail warm on older containers), flat off-screen thumbnail preload eviction (both Tier-1 and Tier-2), and `SQLite WAL` thumbnail store.
- **Smooth Damped Scrolling, Custom Scrollbars & Scrub Bar:** Velocity-continuous damped scrolling with bounded inertial release coast, rate-matched arrow-key repeat pacing (zero 144 Hz sawtooth), MangaMeeya-style **Fit Width** (no-margin cover) + **Viewing Position** presets + wide-only vertical-to-horizontal panning, independent thumbnail scroll speed, custom dark Direct2D scrollbar (always visible in Thumbnail View; `View → Sidebar`: `None` / `Auto-Hide` / `Show` in Image View), and an auto-hiding scrub/jump bar dockable to Bottom, Left, or Right (drag-to-scrub pages or `%` progress in Webtoon mode).
- **Non-Destructive Rotate (`R` / `Shift+R`) with Persistent Memory:** Zero-copy GPU UV rotation (`0° / 90° / 180° / 270° CW/CCW`, non-Webtoon) saved separately in `rotations.txt` by content **SHA-256** — survives clearing `thumbs.db`, renaming archives, or moving drives.
- **Full-Resolution Zoom Lens (`Middle Click`):** Toggle a circular magnifying loupe (royal-blue ring) that replaces the cursor while active inside Image View. Samples directly from the full-resolution decoded frame (including rotated pages, two-page spreads, Webtoon strips, and eager/streaming live animations) with `Ctrl + Mouse Wheel` live magnification (`1.2x–8.0x`). Instant double-click re-toggling is supported. Diameter (`80–600 px`), default zoom, and keybind (`MButton`, side buttons, or any key) are configurable in **Settings**.
- **Lazy XInput Gamepad Support & Cursor Control:** Dynamically loads `xinput1_4.dll` (`xinput9_1_0.dll` fallback, zero static import) for Xbox / Steam Deck / XInput controllers. Scans empty slots only every `1.5 s` and uses `0%` CPU when disconnected or unfocused. Features a radial blended-cubic **Right-Stick cursor** (active inside menus & dialogs with safe visible-window and popup clamping, caption-button routing, and preset speed dropdown: `Slow` / `Normal` / `Fast` / `Very Fast`), hold-to-drag `Left Click (Cursor)` on `A` (with D-Pad-vs-cursor latch in Thumbnail View), **Left-Stick** wheel scrolling inside menus/dialogs, extended **D-Pad** navigation on hovered controls and open dropdowns, `L3`/`R3` bindings, and 25 controller-mappable actions from the unified action registry. Diagonals are locked off by default (**Allow diagonal D-Pad / Stick**).
- **Tabbed Settings, Editable Keybinds, Gestures & Controller Tabs:** Native Windows 10/11 Common Controls v6 styling with lazy tab loading and idle background pre-warming (plus lazy action dropdowns for fast opening), organized into **General** (incl. Zoom Lens size/zoom), **Smooth Scroll** (with nested **Normal | Webtoon | Thumbnails** tabs, unit-aware Literal Pixels limits up to 10,000 px, and session-remembered tab/profile), **Webtoon**, **Memory**, **Keybinds** (28 shortcuts in a `2 × 14` grid incl. rebindable `/`, `Shift+R`, `Ctrl+F`, `Jump X p. fwd` / back, and `MButton`/`XButton` capture), **Gestures** (4-way right-drag gesture mapping + DPI-scaled threshold across 30 unified actions), and **Controller** tabs. Atomic PID-qualified writes protect `config.ini` and `rotations.txt` against truncation on abrupt exit.
- **Fast Cold Launch (~230–260 ms to First Image):** Parallel Page 0 preload + split `D3D11CreateDevice` / `AttachWindow` init, lazy SQLite open on `ImageView` launches, and one-shot `Present(0, 0)` on Frame 1. Includes a permanent `--profile-startup` flag for benchmarking.
- **Clean Windows Integration:**
  - Right-click Explorer context menu for **archives & folders** (`File → Register Explorer Context Menu`); opening, dragging, or pressing `Enter` on a folder always enters Thumbnail View directly.
  - Image-only file associations (`File → Associate Image Extensions...`) — archives stay strictly right-click only.
  - Safe Recycle Bin deletion via `IFileOperation` (loose images only, no archive deletion).
  - Single-instance handoff by default (configurable in Settings) and fullscreen state persistence across restarts.
  - Original multi-resolution icon (`resources/app_icon.ico`, Doorway Seal).
- **Standalone & Portable:** Zero VC++ Redistributable required — just `MangaMeeyaX64.exe`, `7z.dll`, and `config.ini`.

---

## Download & Quick Start

Grab the latest ready-to-run build from [**Releases (`MangaMeeyaX64 v1.66`)**](../../releases):

1. Extract `MangaMeeyaX64.zip` anywhere.
2. Run `MangaMeeyaX64.exe`.
3. Optional:
   - **File → Register Explorer Context Menu** to add right-click open on `.zip`/`.rar`/`.7z`/`.epub`/`.cbz`/`.cbr`/`.cb7` and folders.
   - **File → Associate Image Extensions...** to register `.jpg`/`.jpeg`/`.png`/`.webp`/`.avif`/`.gif`/etc. with Windows Default Apps.

---

## Controls

| Action | Input |
| --- | --- |
| Next / Previous Page | `Right Arrow` / `Left Arrow`, `Left Click` / `Right Click` |
| Prev / Next Archive (in viewer; skips nested zips from outer cover) | `Shift + Left` / `Shift + Right` |
| Prev / Next Sibling Folder (in folder thumbs) | `Shift + Left` / `Shift + Right` |
| Search Thumbnails (Romaji/Kana + optional JP IME Kanji; persistent Favorites index incl. loose images) | `Ctrl + F` (in Thumbnail View; `Esc` clears & closes) |
| Mark / Unmark Favorite | `X` (or right-click folder/archive in Thumbnail View) |
| Favorites View / Exit to Parent | `/` (or `View → Favorites`; `Backspace` inside Favorites exits to the highlighted favorite's parent folder) |
| Zoom Lens (toggle & live zoom) | `Middle Click` (rebindable; `Ctrl + Mouse Wheel` adjusts `1.2x–8.0x` while active, `Esc` dismisses) |
| Scroll Page / Strip (pans wide-only spreads horizontally) | `Up` / `Down`, `Mouse Wheel` |
| Zoom | `Ctrl + Mouse Wheel` (cursor-anchored; fast bilinear preview while zooming) |
| Folder / Outer Archive Thumbnails / Favorites (drill up) | `Backspace` (or right-drag Down from Archive/Folder Thumbs) |
| Archive / Folder Image Thumbnails | `F5` (or right-drag Down in Image View; toggles back in Archive Thumbs) |
| Fullscreen | `F` / `F11` (or right-drag Up; auto-hides cursor after 5 s) |
| Two-Page Spread (`RTL`/`LTR`) | `D` |
| Webtoon Strip Mode | `W` |
| Rotate 90° CW / CCW (saved per image hash; non-Webtoon) | `R` / `Shift + R` |
| Original / Fit Width / Fit Window | `1` / `2` / `3` |
| Toggle Linear-Light Lanczos-3 | `L` |
| Image Properties | `I` |
| Copy Archive/Folder Name | `Ctrl + C` |
| Recycle Loose Image | `Del` |
| Context Menu | `XButton1` / `XButton2` |

### Gamepad Controls (XInput / Xbox / Steam Deck)

All button mappings, Right-Stick cursor speed presets, and stick/D-Pad physics are customizable under **Options → Settings → Controller** (25 controller actions from the unified action registry). Diagonal inputs are disabled by default (**Allow diagonal D-Pad / Stick**). Right Stick moves the cursor across windows, menus, and dialogs (clamped to the visible window plus open dropdowns/menus); hold `A` to click/drag, or use `B` to close an active menu/dialog/dropdown. In Thumbnail View, the D-Pad selects items and `A` opens the selected item (or clicks under the cursor after moving the Right Stick or mouse).

| Action (Image View Default) | Input |
| --- | --- |
| Left Click (Cursor) / Confirm Dropdown / Open Selected Thumbnail | `A` |
| Right-Stick Cursor (radial cubic curve, menus & dialogs) | `Right Analog Stick` |
| Toggle Zoom Lens | `R3` (Right Stick click) |
| Next / Previous Page | `RB` / `D-Pad Right` / `Stick Right` — `LB` / `D-Pad Left` / `Stick Left` |
| Prev / Next Archive or Folder | `LT` / `RT` |
| Scroll Page / Strip | `D-Pad Up` / `D-Pad Down` or `Left Analog Stick` |
| Back / Parent Folder Thumbnails | `B` |
| Toggle Thumbnails | `Y` |
| Toggle Webtoon Mode | `X` |
| Fullscreen | `Start` |
| Rotate 90° CW (non-Webtoon) | `Back` |

---

## Building from Source

Built with **CMake 3.20+**, **Ninja**, **llvm-mingw (clang++ x86_64 UCRT)**, **NASM** (for `libjpeg-turbo` SIMD), and **Meson** (one-time `dav1d` static build). MSVC is not supported (`CMakeLists.txt` fails fast with a clear message). Project/manifest version is `1.66.0` (matching the `v1.66` release train). All third-party libraries are linked statically except `7z.dll`:

| Dependency | Directory | Pinned Version |
| --- | --- | --- |
| `zlib` | `third_party/zlib` | `1.3.1` |
| `libpng` | `third_party/libpng` | `1.6.59` |
| `libjpeg-turbo` | `third_party/libjpeg-turbo` | `3.2.2` |
| `libwebp` (+ `webpdemux`) | `third_party/libwebp` | `1.6.0` |
| `lcms2` | `third_party/lcms2` | `2.20` |
| `libavif` | `third_party/libavif` | `1.2.1` |
| `dav1d` | `third_party/dav1d` | `1.5.1` |
| `stb_image` | `third_party/stb` | `v2.34` (`21866938dc82`) |
| `SQLite` | `third_party/sqlite` | `3.55.0` |
| 7-Zip SDK (headers) | `third_party/7zip` | `26.06` |

Two-step build from a fresh clone:

```powershell
powershell -ExecutionPolicy Bypass -File scripts/setup_deps.ps1
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

- `scripts/setup_deps.ps1` downloads the pinned releases above into `third_party/`, verifies each archive against its pinned **SHA-256** hash before extraction, builds `build_deps/libjpeg-turbo/libjpeg.a` (static with NASM SIMD) and `build_deps/dav1d/src/libdav1d.a` (static via Meson + Ninja), and skips existing deps unless `-Force` is passed.
- Automated tests live under `tests/` (`phase1_tests`–`phase4_tests`, runnable via `ctest --test-dir build --output-on-failure`).
- Runtime note: `7z.dll` (x64) is loaded dynamically from the executable directory or `C:\Program Files\7-Zip\7z.dll`.
- Note: `shaders/lanczos3_dxbc.h` is precompiled from `shaders/lanczos3.hlsl` via `fxc.exe /O3 /Ges`.

*(Third-party source trees and prebuilt binaries are intentionally excluded from this repository to keep it lightweight.)*

---

## Credits & Licenses

- **Inspired by:** Classic **MangaMeeya** — all credit for the beloved reading workflow, smooth scroll feel, and thumbnail navigation concept goes to the original creator.
- **This source code:** [MIT License](LICENSE).
- **Bundled release binary `7z.dll`:** Distributed separately under the **GNU LGPL v2.1** (7-Zip by Igor Pavlov — [7-zip.org](https://www.7-zip.org/)).
- **Statically linked libraries (permissive licenses):** `libjpeg-turbo` (BSD/IJG/zlib), `libpng` (PNG Reference), `zlib` (zlib), `libwebp` (BSD-3), `lcms2` (MIT), `libavif` (BSD-2), `dav1d` (BSD-2), `stb` (Public Domain/MIT), `SQLite` (Public Domain).
- **AI Assistance:** Built with **Google Gemini**.
