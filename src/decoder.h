#pragma once

#include <cstdint>
#include <memory>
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
    Webm,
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

struct DecodedFrame;
struct DecodedImage;

// Animation tail stored on frame 0 (no shared_ptr cycle; null for static images).
struct AnimSequence {
    std::vector<DecodedFrame> frames; // Frames 1..N-1 (frame 0 lives on the outer DecodedFrame)
    std::vector<int> delaysMs;        // Delays for all frames 0..N-1 (size == 1 + frames.size())
    size_t totalBytes = 0;            // Sum of frames[i].bgra.size() for i = 0..frames.size()-1
};

struct DecodedFrame {
    std::vector<uint8_t> bgra;             // Tightly packed or stride-aligned BGRA8
    int width = 0;
    int height = 0;
    int stride = 0;                        // width * 4
    int delayMs = 0;                       // Animation frame delay (0 = static)
    std::shared_ptr<const AnimSequence> anim; // Non-null only for multi-frame GIF/WebP/AVIF (eager mode)
    std::shared_ptr<const std::vector<uint8_t>> animWebpBytes; // Compressed bytes for streaming huge animated WebP
    std::shared_ptr<const std::vector<uint8_t>> animWebmBytes; // Compressed bytes for silent looping WebM
    // Optional telemetry metadata populated by DecodeImageFromMemory (for Image Properties dialog)
    std::string formatName;
    size_t encodedBytes = 0;
    double decodeMs = 0.0;
    bool isCmyk = false;
    bool hasIcc = false;
    std::string contentHash;               // Optional 64-char SHA-256 hex of raw encoded bytes (rotation memory)
};

// Moves img.frames[0] into a shared_ptr<DecodedFrame> and preserves frames[1..N-1] in frame->anim.
std::shared_ptr<DecodedFrame> FinalizeDecodedImageToFrame(DecodedImage& img);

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

// 3b. On-Demand Streaming Decoder for Huge Animated WebP (keeps ~1 frame in RAM instead of GBs)
class WebpAnimStream {
public:
    ~WebpAnimStream();
    WebpAnimStream(const WebpAnimStream&) = delete;
    WebpAnimStream& operator=(const WebpAnimStream&) = delete;

    static std::unique_ptr<WebpAnimStream> Create(
        std::shared_ptr<const std::vector<uint8_t>> rawBytes,
        int& outW,
        int& outH,
        int& outFrameCount,
        std::string& errOut);

    // Decodes next frame into reusableFrame (loops seamlessly on EOF). Returns false on unrecoverable error.
    bool NextFrame(DecodedFrame& reusableFrame, int& outDelayMs);
    void Reset();

private:
    WebpAnimStream() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 4. Helper for testing / Phase 2 synthetic strips: BGRA8 EXIF orientation transform
void ApplyExifOrientationBGRA(DecodedFrame& frame, int orientation);

} // namespace mm
