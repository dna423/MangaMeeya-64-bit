#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mm {

// 1. Format Detection & Decoded Image Types (BGRA8 end-to-end)
enum class ImageFormat {
    Unknown,
    Jpeg,
    Png,
    Webp,
    Gif,
    Bmp,
    Avif,
    Tiff,
    Other
};

const char* ImageFormatName(ImageFormat fmt);
ImageFormat SniffImageFormat(const uint8_t* data, size_t size);

struct DecodeOptions {
    int maxDecodeEdge = 0;                 // 0 = unlimited (64-bit)
    size_t maxGifBytes = 256u * 1024u * 1024u; // Pre-scan GIF bomb ceiling
    bool allowWicFallback = true;          // Last-resort fallback for TIFF/JXR/AVIF stub
    bool applyExifOrientation = true;
    bool applyIccToSrgb = true;
    bool firstFrameOnly = false;           // True for thumbnails / cover previews
};

struct DecodedFrame {
    std::vector<uint8_t> bgra;             // Tightly packed or stride-aligned BGRA8
    int width = 0;
    int height = 0;
    int stride = 0;                        // width * 4
    int delayMs = 0;                       // Animation frame delay (0 = static)
    // Optional telemetry metadata populated by DecodeImageFromMemory (for Image Properties dialog)
    std::string formatName;
    size_t encodedBytes = 0;
    double decodeMs = 0.0;
    bool isCmyk = false;
    bool hasIcc = false;
    std::string contentHash;               // Optional 64-char SHA-256 hex of raw encoded bytes (rotation memory)
};

struct DecodedImage {
    std::vector<DecodedFrame> frames;
    ImageFormat format = ImageFormat::Unknown;
    bool isCmyk = false;
    bool hasIcc = false;
    bool usedWicFallback = false;
    std::string warning;

    bool Empty() const { return frames.empty() || frames[0].width <= 0 || frames[0].height <= 0; }
};

// 2. GIF Header Pre-Scan (Bomb Guard before stbi_load_gif_from_memory)
struct GifHeaderInfo {
    bool valid = false;
    int width = 0;
    int height = 0;
    int frameCount = 0;
    uint64_t estimatedBgraBytes = 0;
};

GifHeaderInfo PrescanGifHeader(const uint8_t* data, size_t size);

// Header-only dimension probe (JPEG SOF + EXIF, PNG IHDR, WebP VP8/VP8L/VP8X, GIF, BMP).
// Zero pixel decoding or allocations. Returns false for unsupported/corrupt headers.
bool ProbeImageSizeFromMemory(const uint8_t* data, size_t size, int& outW, int& outH);

// 3. Main Decoder Entry Point (never throws or exits process on corrupt bytes)
bool DecodeImageFromMemory(
    const uint8_t* data,
    size_t size,
    const DecodeOptions& opts,
    DecodedImage& out,
    std::string& errOut);

// 4. Helper for testing / Phase 2 synthetic strips: BGRA8 EXIF orientation transform
void ApplyExifOrientationBGRA(DecodedFrame& frame, int orientation);

} // namespace mm
