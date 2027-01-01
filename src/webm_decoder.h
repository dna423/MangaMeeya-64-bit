#pragma once

#include "decoder.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mm {

// 1. Silent Looping WebM Decoder (Windows Media Foundation IMFSourceReader, zero external DLLs)
//    - Decodes video stream only (audio streams explicitly deselected)
//    - Outputs straight BGRA8 with alpha stamped to 255 (RGB32 leaves byte 3 undefined)
bool DecodeWebmFirstFrame(
    const uint8_t* data,
    size_t size,
    const DecodeOptions& opts,
    DecodedImage& out,
    std::string& errOut);

class WebmAnimStream {
public:
    ~WebmAnimStream();
    WebmAnimStream(const WebmAnimStream&) = delete;
    WebmAnimStream& operator=(const WebmAnimStream&) = delete;

    static std::unique_ptr<WebmAnimStream> Create(
        std::shared_ptr<const std::vector<uint8_t>> rawBytes,
        int& outW,
        int& outH,
        std::string& errOut);

    // Decodes next video frame into reusableFrame (loops seamlessly on EOF).
    bool NextFrame(DecodedFrame& reusableFrame, int& outDelayMs);
    void Reset();

private:
    WebmAnimStream() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mm
