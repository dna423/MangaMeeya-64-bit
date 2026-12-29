# MangaMeeyaX64 (MangaMeeya 64-bit)

An unofficial, clean-room, **minimalist** **64-bit native C++20 + Direct3D 11** manga and webtoon reader for Windows 10/11 — inspired by classic **MangaMeeya**. Not affiliated with or endorsed by the original MangaMeeya author.

> **Minimalist Version Notice:** This is intentionally a **bare-bones, stripped-down** reimplementation focused purely on fast reading, smooth scrolling, webtoons, and the thumbnail grid. It does **not** include classic MangaMeeya's extra features — no sidebars (FolderTree / BookList / BookRack / FileView), bookmarks/playlists, table of contents, AviSynth scripting, Susie `.spi` plugins, print engine, HTTP downloader, image editor/undo stack, or gamepad support. If you rely on those, stick with original MangaMeeya.

> **AI-Assisted Development Disclaimer:** This project was built collaboratively with **Google Gemini** (architecture, C++20/D3D11/Win32 implementation, profiling, and testing) and directed/tested by a human user. Review the source before running or modifying if you prefer audited human-only code.

---

## Why This Exists (Key Features)

MangaMeeya remains one of the snappiest manga readers ever built, but the legacy 32-bit binary struggles with modern Windows, huge images, Unicode paths, and new image formats. **MangaMeeyaX64** focuses strictly on the fast reading & thumbnail workflow with modern fixes:

- **True 64-bit Memory & High-Res Support:** Handles massive scans and tall vertical strips without 32-bit out-of-memory crashes.
- **Full Unicode & Japanese Path Support:** Opens `〜` (wave dash), CJK, emoji, and long Unicode paths natively — both loose folders and `.zip`/`.7z`/`.rar`/`.cbz`/`.cbr`/`.epub` archives — with no `Unicode.spi` or wrapper hacks.
- **Webtoon Continuous Vertical Strip Mode (`W`):** Automatically detects or toggles seamless vertical stitching for split webtoon images, with separate **Normal** and **Webtoon** scroll physics profiles.
- **Modern Image Formats Built In:**
  - **JPEG / Progressive / CMYK + ICC** (`libjpeg-turbo` SIMD + `lcms2` color management)
  - **PNG** (`libpng` + `zlib`)
  - **WebP (static & animated)** (`libwebp` / `webpdemux`)
  - **AVIF (8-bit & 10-bit native)** (`libavif` + statically linked `dav1d`, zero Microsoft Store extension required)
  - **Animated GIF** (`stb_image`)
  - **BMP / TIFF / JXR** (WIC fallback)
- **GPU Linear-Light Lanczos-3 Scaling (`L`):** Precompiled DXBC shaders (zero runtime `d3dcompiler_47.dll` dependency), linear-light resampling to keep manga screentones accurate, 4-tap anti-ringing, box pre-reduction above `4×`, and real neighbor halo tiling for seamless webtoons.
- **Two-Tier LRU Cache & Smart Eviction:** Tier-1 decoded `BGRA8` RAM cache + Tier-2 compressed bytes cache, single-pass batching for solid `.7z`/`.rar` archives, sibling edge preloading for seamless `Shift+Left` / `Shift+Right` archive hopping, folder-scoped eviction with a 15-container cap (keeping head/tail warm on older containers), flat off-screen thumbnail preload eviction (both Tier-1 and Tier-2), and `SQLite WAL` thumbnail store.
- **Smooth Damped Scrolling & Jump/Scrub Bar:** Velocity-continuous damped scrolling with rate-matched arrow-key repeat pacing (zero 144 Hz sawtooth), independent thumbnail scroll speed, and an auto-hiding scrub/jump bar dockable to Bottom, Left, or Right (drag-to-scrub pages or `%` progress in Webtoon mode).
- **Tabbed Settings & Editable Keybinds:** Organized into **General**, **Smooth Scroll**, **Webtoon**, **Memory**, and **Keybinds** tabs (all 22 shortcuts editable with live press-a-key capture and saved under `[Keybinds]` in `config.ini`).
- **Fast Cold Launch (~230–260 ms to First Image):** Parallel Page 0 preload + split `D3D11CreateDevice` / `AttachWindow` init, lazy SQLite open on `ImageView` launches, and one-shot `Present(0, 0)` on Frame 1. Includes a permanent `--profile-startup` flag for benchmarking.
- **Clean Windows Integration:**
  - Right-click Explorer context menu for **archives & folders** (`File → Register Explorer Context Menu`).
  - Image-only file associations (`File → Associate Image Extensions...`) — archives stay strictly right-click only.
  - Safe Recycle Bin deletion via `IFileOperation` (loose images only, no archive deletion).
  - Single-instance handoff by default (configurable in Settings).
  - Original multi-resolution icon (`resources/app_icon.ico`, Doorway Seal).
- **Standalone & Portable:** Zero VC++ Redistributable required — just `MangaMeeyaX64.exe`, `7z.dll`, and `config.ini`.

---

## Download & Quick Start

Grab the latest ready-to-run build from [**Releases (`MangaMeeyaX64 v1.0.0`)**](../../releases):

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
| Prev / Next Archive (in viewer) | `Shift + Left` / `Shift + Right` |
| Prev / Next Sibling Folder (in folder thumbs) | `Shift + Left` / `Shift + Right` |
| Scroll Page / Strip | `Up` / `Down`, `Mouse Wheel` |
| Zoom | `Ctrl + Mouse Wheel` |
| Folder Thumbnails (drill up) | `Backspace` (or right-drag Down on archives) |
| Archive Thumbnails | `F5` (or right-drag Down on loose folders) |
| Fullscreen | `F` / `F11` (or right-drag Up) |
| Two-Page Spread (`RTL`/`LTR`) | `D` |
| Webtoon Strip Mode | `W` |
| Original / Fit Width / Fit Window | `1` / `2` / `3` |
| Toggle Linear-Light Lanczos-3 | `L` |
| Image Properties | `I` |
| Copy Archive/Folder Name | `Ctrl + C` |
| Recycle Loose Image | `Del` |
| Context Menu | `XButton1` / `XButton2` |

---

## Building from Source

Built with **CMake 3.20+**, **Ninja**, **llvm-mingw (clang++ x86_64 UCRT)**, **NASM** (for `libjpeg-turbo` SIMD), and **Meson** (one-time `dav1d` static build). All third-party libraries are linked statically except `7z.dll`:

- `third_party/zlib`, `third_party/libpng`, `third_party/libjpeg-turbo`, `third_party/libwebp`, `third_party/lcms2`, `third_party/libavif`, `third_party/dav1d`, `third_party/stb`, `third_party/sqlite`, and `third_party/7zip` (headers).
- Prebuild `libjpeg-turbo` into `build_deps/libjpeg-turbo/libjpeg.a` and `dav1d` into `build_deps/dav1d/src/libdav1d.a`.
- Run `cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build --parallel`.
- Note: `shaders/lanczos3_dxbc.h` is precompiled from `shaders/lanczos3.hlsl` via `fxc.exe /O3 /Ges`.

*(Third-party source trees and prebuilt binaries are intentionally excluded from this repository to keep it lightweight.)*

---

## Credits & Licenses

- **Inspired by:** Classic **MangaMeeya** — all credit for the beloved reading workflow, smooth scroll feel, and thumbnail navigation concept goes to the original creator.
- **This source code:** [MIT License](LICENSE).
- **Bundled release binary `7z.dll`:** Distributed separately under the **GNU LGPL v2.1** (7-Zip by Igor Pavlov — [7-zip.org](https://www.7-zip.org/)).
- **Statically linked libraries (permissive licenses):** `libjpeg-turbo` (BSD/IJG/zlib), `libpng` (PNG Reference), `zlib` (zlib), `libwebp` (BSD-3), `lcms2` (MIT), `libavif` (BSD-2), `dav1d` (BSD-2), `stb` (Public Domain/MIT), `SQLite` (Public Domain).
- **AI Assistance:** Built with **Google Gemini**.
