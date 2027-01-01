#include "decoder.h"
#include "logger.h"
#include "webm_decoder.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>

#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <lcms2.h>
#include <avif/avif.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_JPEG
#define STBI_NO_PNG
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_STDIO
#include "stb_image.h"

#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace mm {

// 1. Format Name & Magic-Byte Sniffer
const char* ImageFormatName(ImageFormat fmt) {
    switch (fmt) {
        case ImageFormat::Jpeg: return "JPEG";
        case ImageFormat::Png:  return "PNG";
        case ImageFormat::Webp: return "WEBP";
        case ImageFormat::Gif:  return "GIF";
        case ImageFormat::Bmp:  return "BMP";
        case ImageFormat::Avif: return "AVIF";
        case ImageFormat::Tiff: return "TIFF";
        case ImageFormat::Webm: return "WEBM";
        case ImageFormat::Other:return "OTHER";
        default:                return "UNKNOWN";
    }
}

ImageFormat SniffImageFormat(const uint8_t* data, size_t size) {
    if (!data || size < 4) return ImageFormat::Unknown;
    if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
        return ImageFormat::Jpeg;
    }
    if (size >= 8 &&
        data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E && data[3] == 0x47 &&
        data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A && data[7] == 0x0A) {
        return ImageFormat::Png;
    }
    if (size >= 12 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WEBP", 4) == 0) {
        return ImageFormat::Webp;
    }
    if (size >= 6 && (std::memcmp(data, "GIF87a", 6) == 0 || std::memcmp(data, "GIF89a", 6) == 0)) {
        return ImageFormat::Gif;
    }
    if (data[0] == 'B' && data[1] == 'M' && size >= 14) {
        return ImageFormat::Bmp;
    }
    if (size >= 4 && ((data[0] == 'I' && data[1] == 'I' && data[2] == 0x2A && data[3] == 0x00) ||
                      (data[0] == 'M' && data[1] == 'M' && data[2] == 0x00 && data[3] == 0x2A))) {
        return ImageFormat::Tiff;
    }
    if (size >= 12 && std::memcmp(data + 4, "ftyp", 4) == 0) {
        const char* brand = (const char*)(data + 8);
        if (std::memcmp(brand, "avif", 4) == 0 || std::memcmp(brand, "avis", 4) == 0) {
            return ImageFormat::Avif;
        }
        // Handle mif1/msf1/miaf-major AVIF files by scanning ftyp compatible brands.
        if (size >= 20 && (std::memcmp(brand, "mif1", 4) == 0 || std::memcmp(brand, "msf1", 4) == 0 ||
                           std::memcmp(brand, "miaf", 4) == 0)) {
            uint32_t boxSize = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
                               (uint32_t(data[2]) << 8) | uint32_t(data[3]);
            size_t scanEnd = std::min<size_t>(size, (boxSize >= 16) ? (size_t)boxSize : 64u);
            for (size_t off = 16; off + 4 <= scanEnd; off += 4) {
                const char* cb = (const char*)(data + off);
                if (std::memcmp(cb, "avif", 4) == 0 || std::memcmp(cb, "avis", 4) == 0) {
                    return ImageFormat::Avif;
                }
            }
        }
    }
    // EBML container magic (0x1A 0x45 0xDF 0xA3) + DocType "webm" (rejects generic .mkv)
    if (size >= 16 && data[0] == 0x1A && data[1] == 0x45 && data[2] == 0xDF && data[3] == 0xA3) {
        size_t scanEnd = std::min<size_t>(size, 96u);
        for (size_t off = 4; off + 4 <= scanEnd; off++) {
            if ((data[off] == 'w' || data[off] == 'W') &&
                (data[off + 1] == 'e' || data[off + 1] == 'E') &&
                (data[off + 2] == 'b' || data[off + 2] == 'B') &&
                (data[off + 3] == 'm' || data[off + 3] == 'M')) {
                return ImageFormat::Webm;
            }
        }
    }
    return ImageFormat::Unknown;
}

// 2. Shared Helpers: Swizzle, ICC, EXIF Orientation
namespace {

void SwizzleRgbaToBgraInPlace(uint8_t* px, size_t pixelCount) {
    for (size_t i = 0; i < pixelCount; i++) {
        std::swap(px[i * 4 + 0], px[i * 4 + 2]);
    }
}

uint16_t ReadU16(const uint8_t* p, bool le) {
    return le ? (uint16_t)(p[0] | (uint16_t(p[1]) << 8))
              : (uint16_t)((uint16_t(p[0]) << 8) | p[1]);
}

uint32_t ReadU32(const uint8_t* p, bool le) {
    return le ? (uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24))
              : ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]));
}

int ParseExifOrientation(const uint8_t* tiff, size_t len) {
    if (!tiff || len < 8) return 1;
    bool le = false;
    if (tiff[0] == 'I' && tiff[1] == 'I') le = true;
    else if (tiff[0] == 'M' && tiff[1] == 'M') le = false;
    else return 1;
    if (ReadU16(tiff + 2, le) != 0x002A) return 1;
    uint32_t ifdOff = ReadU32(tiff + 4, le);
    if (ifdOff + 2 > len) return 1;
    uint16_t count = ReadU16(tiff + ifdOff, le);
    size_t pos = ifdOff + 2;
    for (uint16_t i = 0; i < count; i++, pos += 12) {
        if (pos + 12 > len) break;
        uint16_t tag = ReadU16(tiff + pos, le);
        if (tag == 0x0112) {
            uint16_t type = ReadU16(tiff + pos + 2, le);
            uint32_t cnt = ReadU32(tiff + pos + 4, le);
            if (type == 3 && cnt >= 1) {
                int ori = (int)ReadU16(tiff + pos + 8, le);
                return (ori >= 1 && ori <= 8) ? ori : 1;
            }
        }
    }
    return 1;
}

bool TransformRgbBgraWithIcc(DecodedFrame& frame, const uint8_t* iccData, size_t iccLen) {
    if (!iccData || iccLen == 0 || frame.width <= 0 || frame.height <= 0) return false;
    cmsHPROFILE src = cmsOpenProfileFromMem(iccData, (cmsUInt32Number)iccLen);
    if (!src) return false;
    if (cmsGetColorSpace(src) != cmsSigRgbData) {
        cmsCloseProfile(src);
        return false;
    }
    cmsHPROFILE dst = cmsCreate_sRGBProfile();
    if (!dst) {
        cmsCloseProfile(src);
        return false;
    }
    cmsHTRANSFORM xf = cmsCreateTransform(src, TYPE_BGRA_8, dst, TYPE_BGRA_8,
                                          INTENT_PERCEPTUAL, cmsFLAGS_COPY_ALPHA);
    cmsCloseProfile(src);
    cmsCloseProfile(dst);
    if (!xf) return false;

    for (int y = 0; y < frame.height; y++) {
        uint8_t* row = frame.bgra.data() + (size_t)y * (size_t)frame.stride;
        cmsDoTransform(xf, row, row, (cmsUInt32Number)frame.width);
    }
    cmsDeleteTransform(xf);
    return true;
}

// 3. JPEG Decoder (libjpeg-turbo low-level API: BGRA8 fast path + CMYK/YCCK + ICC + EXIF)
struct JpegErrMgr {
    jpeg_error_mgr pub;
    jmp_buf jmp;
    char msg[JMSG_LENGTH_MAX]{};
};

void JpegErrorExit(j_common_ptr cinfo) {
    auto* e = (JpegErrMgr*)cinfo->err;
    (*cinfo->err->format_message)(cinfo, e->msg);
    std::longjmp(e->jmp, 1);
}

void JpegOutputMessageSilent(j_common_ptr) {}

bool DecodeJpeg(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    jpeg_decompress_struct cinfo{};
    JpegErrMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = JpegErrorExit;
    jerr.pub.output_message = JpegOutputMessageSilent;

    // Declare all C++ RAII locals and lcms2 handles before setjmp so longjmp never bypasses destructors or leaks.
    std::map<uint8_t, std::vector<uint8_t>> iccChunks;
    std::vector<uint8_t> iccBytes;
    DecodedFrame frame;
    std::vector<uint8_t> cmykRow;
    cmsHTRANSFORM xf = nullptr;

    if (setjmp(jerr.jmp)) {
        if (xf) {
            cmsDeleteTransform(xf);
            xf = nullptr;
        }
        errOut = jerr.msg[0] ? jerr.msg : "libjpeg decode error";
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)size);
    if (opts.applyExifOrientation) {
        jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xFFFF);
    }
    if (opts.applyIccToSrgb) {
        jpeg_save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);
    }

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        errOut = "invalid JPEG header";
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    if (opts.maxDecodeEdge > 0 &&
        ((int)cinfo.image_width > opts.maxDecodeEdge || (int)cinfo.image_height > opts.maxDecodeEdge)) {
        errOut = "JPEG exceeds maxDecodeEdge";
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    if (cinfo.image_width == 0 || cinfo.image_height == 0 ||
        uint64_t(cinfo.image_width) * uint64_t(cinfo.image_height) > (200ULL * 1024 * 1024)) {
        errOut = "JPEG dimensions out of safe bounds";
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    // Parse EXIF orientation + assemble multi-chunk APP2 ICC profile.
    int exifOri = 1;
    uint8_t iccTotalChunks = 0;
    for (jpeg_saved_marker_ptr m = cinfo.marker_list; m; m = m->next) {
        if (m->marker == JPEG_APP0 + 1 && m->data_length > 6 &&
            std::memcmp(m->data, "Exif\0\0", 6) == 0) {
            exifOri = ParseExifOrientation(m->data + 6, m->data_length - 6);
        } else if (m->marker == JPEG_APP0 + 2 && m->data_length > 14 &&
                   std::memcmp(m->data, "ICC_PROFILE\0", 12) == 0) {
            uint8_t seq = m->data[12];
            uint8_t cnt = m->data[13];
            if (seq >= 1 && cnt >= 1 && seq <= cnt) {
                iccTotalChunks = cnt;
                iccChunks[seq].assign(m->data + 14, m->data + m->data_length);
            }
        }
    }
    if (iccTotalChunks > 0 && iccChunks.size() == iccTotalChunks) {
        for (uint8_t i = 1; i <= iccTotalChunks; i++) {
            iccBytes.insert(iccBytes.end(), iccChunks[i].begin(), iccChunks[i].end());
        }
        out.hasIcc = true;
    }

    bool isCmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    out.isCmyk = isCmyk;
    cinfo.out_color_space = isCmyk ? JCS_CMYK : JCS_EXT_BGRA;
    cinfo.do_fancy_upsampling = TRUE;
    cinfo.dct_method = JDCT_ISLOW;

    jpeg_start_decompress(&cinfo);

    frame.width = (int)cinfo.output_width;
    frame.height = (int)cinfo.output_height;
    frame.stride = frame.width * 4;
    frame.bgra.resize((size_t)frame.stride * (size_t)frame.height);

    if (!isCmyk) {
        while (cinfo.output_scanline < cinfo.output_height) {
            JSAMPROW rowPtr = frame.bgra.data() + (size_t)cinfo.output_scanline * (size_t)frame.stride;
            jpeg_read_scanlines(&cinfo, &rowPtr, 1);
        }
    } else {
        // CMYK / YCCK path: decode raw CMYK scanlines and convert -> BGRA8 via lcms2 or Adobe formula.
        bool adobeInverted = (cinfo.saw_Adobe_marker != 0);
        if (opts.applyIccToSrgb && !iccBytes.empty()) {
            cmsHPROFILE src = cmsOpenProfileFromMem(iccBytes.data(), (cmsUInt32Number)iccBytes.size());
            if (src && cmsGetColorSpace(src) == cmsSigCmykData) {
                cmsHPROFILE dst = cmsCreate_sRGBProfile();
                if (dst) {
                    cmsUInt32Number srcFmt = adobeInverted ? TYPE_CMYK_8_REV : TYPE_CMYK_8;
                    xf = cmsCreateTransform(src, srcFmt, dst, TYPE_BGRA_8,
                                            INTENT_PERCEPTUAL, 0);
                    cmsCloseProfile(dst);
                }
            }
            if (src) cmsCloseProfile(src);
        }

        cmykRow.resize((size_t)frame.width * 4);
        while (cinfo.output_scanline < cinfo.output_height) {
            int y = (int)cinfo.output_scanline;
            JSAMPROW rowPtr = cmykRow.data();
            jpeg_read_scanlines(&cinfo, &rowPtr, 1);
            uint8_t* dst = frame.bgra.data() + (size_t)y * (size_t)frame.stride;
            if (xf) {
                cmsDoTransform(xf, cmykRow.data(), dst, (cmsUInt32Number)frame.width);
                for (int x = 0; x < frame.width; x++) dst[x * 4 + 3] = 255;
            } else if (adobeInverted) {
                for (int x = 0; x < frame.width; x++) {
                    unsigned c = cmykRow[x * 4 + 0];
                    unsigned m = cmykRow[x * 4 + 1];
                    unsigned yy = cmykRow[x * 4 + 2];
                    unsigned k = cmykRow[x * 4 + 3];
                    dst[x * 4 + 0] = (uint8_t)((yy * k) / 255u);
                    dst[x * 4 + 1] = (uint8_t)((m * k) / 255u);
                    dst[x * 4 + 2] = (uint8_t)((c * k) / 255u);
                    dst[x * 4 + 3] = 255;
                }
            } else {
                for (int x = 0; x < frame.width; x++) {
                    unsigned c = 255u - cmykRow[x * 4 + 0];
                    unsigned m = 255u - cmykRow[x * 4 + 1];
                    unsigned yy = 255u - cmykRow[x * 4 + 2];
                    unsigned k = 255u - cmykRow[x * 4 + 3];
                    dst[x * 4 + 0] = (uint8_t)((yy * k) / 255u);
                    dst[x * 4 + 1] = (uint8_t)((m * k) / 255u);
                    dst[x * 4 + 2] = (uint8_t)((c * k) / 255u);
                    dst[x * 4 + 3] = 255;
                }
            }
        }
        if (xf) {
            cmsDeleteTransform(xf);
            xf = nullptr;
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    if (!isCmyk && opts.applyIccToSrgb && !iccBytes.empty()) {
        TransformRgbBgraWithIcc(frame, iccBytes.data(), iccBytes.size());
    }
    if (opts.applyExifOrientation && exifOri > 1) {
        ApplyExifOrientationBGRA(frame, exifOri);
    }

    out.frames.push_back(std::move(frame));
    return true;
}

// 4. PNG Decoder (libpng -> full BGRA8 normalization + iCCP)
struct PngMemReader {
    const uint8_t* data;
    size_t size;
    size_t offset;
};

void PngReadCallback(png_structp pngPtr, png_bytep dst, png_size_t count) {
    auto* r = (PngMemReader*)png_get_io_ptr(pngPtr);
    if (!r || r->offset + count > r->size) {
        png_error(pngPtr, "PNG truncated");
        return;
    }
    std::memcpy(dst, r->data + r->offset, count);
    r->offset += count;
}

void PngErrorSilent(png_structp pngPtr, png_const_charp) {
    longjmp(png_jmpbuf(pngPtr), 1);
}

void PngWarningSilent(png_structp, png_const_charp) {}

bool DecodePng(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    png_structp pngPtr = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, PngErrorSilent, PngWarningSilent);
    if (!pngPtr) { errOut = "png_create_read_struct failed"; return false; }
    png_infop infoPtr = png_create_info_struct(pngPtr);
    if (!infoPtr) {
        png_destroy_read_struct(&pngPtr, nullptr, nullptr);
        errOut = "png_create_info_struct failed";
        return false;
    }

    std::vector<png_bytep> rowPtrs;
    std::vector<uint8_t> iccCopy;
    DecodedFrame frame;
    if (setjmp(png_jmpbuf(pngPtr))) {
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        errOut = "libpng decode error";
        return false;
    }

    PngMemReader reader{ data, size, 0 };
    png_set_read_fn(pngPtr, &reader, PngReadCallback);
    png_read_info(pngPtr, infoPtr);

    png_uint_32 w = 0, h = 0;
    int bitDepth = 0, colorType = 0;
    png_get_IHDR(pngPtr, infoPtr, &w, &h, &bitDepth, &colorType, nullptr, nullptr, nullptr);

    if (opts.maxDecodeEdge > 0 && ((int)w > opts.maxDecodeEdge || (int)h > opts.maxDecodeEdge)) {
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        errOut = "PNG exceeds maxDecodeEdge";
        return false;
    }
    if (w == 0 || h == 0 || uint64_t(w) * uint64_t(h) > (200ULL * 1024 * 1024)) {
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        errOut = "PNG dimensions out of safe bounds";
        return false;
    }

    // Full normalization to 4-byte BGRA8 regardless of source palette/gray/16-bit/tRNS.
    if (bitDepth == 16) png_set_strip_16(pngPtr);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(pngPtr);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(pngPtr);
    if (png_get_valid(pngPtr, infoPtr, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(pngPtr);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(pngPtr);
    if (!(colorType & PNG_COLOR_MASK_ALPHA) && !png_get_valid(pngPtr, infoPtr, PNG_INFO_tRNS)) {
        png_set_filler(pngPtr, 0xFF, PNG_FILLER_AFTER);
    }
    png_set_bgr(pngPtr);
    png_set_interlace_handling(pngPtr);
    png_read_update_info(pngPtr, infoPtr);

    // Optional ICC profile.
    png_charp iccName = nullptr;
    int compType = 0;
    png_bytep iccProf = nullptr;
    png_uint_32 iccLen = 0;
    if (opts.applyIccToSrgb && png_get_iCCP(pngPtr, infoPtr, &iccName, &compType, &iccProf, &iccLen) == PNG_INFO_iCCP &&
        iccProf && iccLen > 0) {
        iccCopy.assign(iccProf, iccProf + iccLen);
        out.hasIcc = true;
    }

    frame.width = (int)w;
    frame.height = (int)h;
    frame.stride = frame.width * 4;
    frame.bgra.resize((size_t)frame.stride * (size_t)frame.height);
    rowPtrs.resize(h);
    for (png_uint_32 y = 0; y < h; y++) {
        rowPtrs[y] = frame.bgra.data() + (size_t)y * (size_t)frame.stride;
    }
    png_read_image(pngPtr, rowPtrs.data());
    png_read_end(pngPtr, nullptr);
    png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);

    if (opts.applyIccToSrgb && !iccCopy.empty()) {
        TransformRgbBgraWithIcc(frame, iccCopy.data(), iccCopy.size());
    }

    out.frames.push_back(std::move(frame));
    return true;
}

// 5. WebP Decoder (libwebp + libwebpdemux for animations -> BGRA8, streaming fallback for huge animations)
bool DecodeWebp(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    WebPBitstreamFeatures feat{};
    if (WebPGetFeatures(data, size, &feat) != VP8_STATUS_OK) {
        errOut = "WebPGetFeatures failed";
        return false;
    }
    if (opts.maxDecodeEdge > 0 && (feat.width > opts.maxDecodeEdge || feat.height > opts.maxDecodeEdge)) {
        errOut = "WebP exceeds maxDecodeEdge";
        return false;
    }
    if (feat.width <= 0 || feat.height <= 0 || uint64_t(feat.width) * uint64_t(feat.height) > (200ULL * 1024 * 1024)) {
        errOut = "WebP dimensions out of safe bounds";
        return false;
    }

    if (!feat.has_animation) {
        DecodedFrame frame;
        frame.width = feat.width;
        frame.height = feat.height;
        frame.stride = feat.width * 4;
        frame.bgra.resize((size_t)frame.stride * (size_t)frame.height);
        if (!WebPDecodeBGRAInto(data, size, frame.bgra.data(), frame.bgra.size(), frame.stride)) {
            errOut = "WebPDecodeBGRAInto failed";
            return false;
        }
        out.frames.push_back(std::move(frame));
        return true;
    }

    WebPData wd{ data, size };
    WebPAnimDecoderOptions decOpts{};
    WebPAnimDecoderOptionsInit(&decOpts);
    decOpts.color_mode = MODE_BGRA;
    WebPAnimDecoder* dec = WebPAnimDecoderNew(&wd, &decOpts);
    if (!dec) {
        errOut = "WebPAnimDecoderNew failed";
        return false;
    }
    WebPAnimInfo info{};
    WebPAnimDecoderGetInfo(dec, &info);
    if (opts.maxDecodeEdge > 0 && ((int)info.canvas_width > opts.maxDecodeEdge || (int)info.canvas_height > opts.maxDecodeEdge)) {
        WebPAnimDecoderDelete(dec);
        errOut = "Animated WebP exceeds maxDecodeEdge";
        return false;
    }
    uint64_t frameBytes = uint64_t(info.canvas_width) * uint64_t(info.canvas_height) * 4ULL;
    uint32_t fcount = std::max<uint32_t>(1, info.frame_count);
    bool streamMode = (!opts.firstFrameOnly && opts.maxGifBytes > 0 && fcount > 1 &&
                       frameBytes > 0 && (fcount > opts.maxGifBytes / frameBytes));

    if (opts.firstFrameOnly || streamMode) {
        uint8_t* buf = nullptr;
        int ts = 0;
        if (!WebPAnimDecoderGetNext(dec, &buf, &ts) || !buf) {
            WebPAnimDecoderDelete(dec);
            errOut = "Animated WebP yielded 0 frames";
            return false;
        }
        DecodedFrame frame;
        frame.width = (int)info.canvas_width;
        frame.height = (int)info.canvas_height;
        frame.stride = frame.width * 4;
        size_t bytes = (size_t)frame.stride * (size_t)frame.height;
        frame.bgra.assign(buf, buf + bytes);
        frame.delayMs = (ts > 0) ? std::max(10, ts) : 100;
        if (streamMode) {
            frame.animWebpBytes = std::make_shared<std::vector<uint8_t>>(data, data + size);
            out.warning = "Animated WebP streaming mode enabled (" + std::to_string(fcount) + " frames)";
        }
        out.frames.push_back(std::move(frame));
        WebPAnimDecoderDelete(dec);
        return true;
    }

    int prevTs = 0;
    while (WebPAnimDecoderHasMoreFrames(dec)) {
        uint8_t* buf = nullptr;
        int ts = 0;
        if (!WebPAnimDecoderGetNext(dec, &buf, &ts) || !buf) break;
        DecodedFrame frame;
        frame.width = (int)info.canvas_width;
        frame.height = (int)info.canvas_height;
        frame.stride = frame.width * 4;
        size_t bytes = (size_t)frame.stride * (size_t)frame.height;
        frame.bgra.assign(buf, buf + bytes);
        frame.delayMs = (ts > prevTs) ? std::max(10, ts - prevTs) : 100;
        prevTs = ts;
        out.frames.push_back(std::move(frame));
    }
    WebPAnimDecoderDelete(dec);
    if (out.frames.empty()) {
        errOut = "Animated WebP yielded 0 frames";
        return false;
    }
    return true;
}

// 5b. WIC Animated GIF Fallback (recovers truncated/quirky legacy GIFs that stb_image rejects)
bool DecodeGifWicFallback(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool uninit = (hrInit == S_OK || hrInit == S_FALSE);

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICMetadataQueryReader* globalMeta = nullptr;
    UINT frameCount = 0;
    UINT canvasW = 0, canvasH = 0;
    bool ok = false;

    auto readMetaUint = [](IWICMetadataQueryReader* qr, const wchar_t* name, UINT defVal) -> UINT {
        if (!qr) return defVal;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        UINT val = defVal;
        if (SUCCEEDED(qr->GetMetadataByName(name, &pv))) {
            if (pv.vt == VT_UI1) val = pv.bVal;
            else if (pv.vt == VT_UI2) val = pv.uiVal;
            else if (pv.vt == VT_UI4) val = pv.ulVal;
            else if (pv.vt == VT_I2 && pv.iVal >= 0) val = (UINT)pv.iVal;
            else if (pv.vt == VT_I4 && pv.lVal >= 0) val = (UINT)pv.lVal;
        }
        PropVariantClear(&pv);
        return val;
    };

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IWICImagingFactory, (void**)&factory);
    if (FAILED(hr)) { errOut = "GIF WIC factory failed"; goto cleanup; }
    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) { errOut = "GIF WIC CreateStream failed"; goto cleanup; }
    hr = stream->InitializeFromMemory((BYTE*)const_cast<uint8_t*>(data), (DWORD)size);
    if (FAILED(hr)) { errOut = "GIF WIC InitializeFromMemory failed"; goto cleanup; }
    hr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) { errOut = "GIF WIC CreateDecoderFromStream failed"; goto cleanup; }
    hr = decoder->GetFrameCount(&frameCount);
    if (FAILED(hr) || frameCount == 0) { errOut = "GIF WIC returned 0 frames"; goto cleanup; }

    if (SUCCEEDED(decoder->GetMetadataQueryReader(&globalMeta)) && globalMeta) {
        canvasW = readMetaUint(globalMeta, L"/logscrdesc/Width", 0);
        canvasH = readMetaUint(globalMeta, L"/logscrdesc/Height", 0);
    }
    if (canvasW == 0 || canvasH == 0) {
        IWICBitmapFrameDecode* f0 = nullptr;
        if (SUCCEEDED(decoder->GetFrame(0, &f0)) && f0) {
            f0->GetSize(&canvasW, &canvasH);
            f0->Release();
        }
    }
    if (canvasW == 0 || canvasH == 0 ||
        (opts.maxDecodeEdge > 0 && ((int)canvasW > opts.maxDecodeEdge || (int)canvasH > opts.maxDecodeEdge))) {
        errOut = "GIF WIC dimensions invalid or exceed maxDecodeEdge";
        goto cleanup;
    }

    {
        UINT take = opts.firstFrameOnly ? 1u : frameCount;
        uint64_t perFrame = uint64_t(canvasW) * uint64_t(canvasH) * 4ULL;
        if (opts.maxGifBytes > 0 && take > 0 && perFrame > (opts.maxGifBytes / uint64_t(take))) {
            errOut = "GIF exceeds decoded memory bomb ceiling";
            goto cleanup;
        }
        size_t canvasBytes = (size_t)perFrame;
        std::vector<uint8_t> canvas(canvasBytes, 0);
        std::vector<uint8_t> prevCanvas;
        std::vector<uint8_t> frameBuf;
        out.frames.reserve(take);

        for (UINT i = 0; i < take; i++) {
            IWICBitmapFrameDecode* frameDec = nullptr;
            IWICFormatConverter* conv = nullptr;
            IWICMetadataQueryReader* fMeta = nullptr;
            if (FAILED(decoder->GetFrame(i, &frameDec)) || !frameDec) break;

            UINT fw = 0, fh = 0;
            frameDec->GetSize(&fw, &fh);
            UINT left = 0, top = 0, delayCs = 10, disposal = 0;
            if (SUCCEEDED(frameDec->GetMetadataQueryReader(&fMeta)) && fMeta) {
                left = readMetaUint(fMeta, L"/imgdesc/Left", 0);
                top = readMetaUint(fMeta, L"/imgdesc/Top", 0);
                delayCs = readMetaUint(fMeta, L"/grctlext/Delay", 10);
                disposal = readMetaUint(fMeta, L"/grctlext/Disposal", 0);
                fMeta->Release();
            }

            bool frameOk = false;
            if (fw > 0 && fh > 0 &&
                SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv &&
                SUCCEEDED(conv->Initialize(frameDec, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                           nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                size_t fStride = (size_t)fw * 4u;
                frameBuf.resize(fStride * (size_t)fh);
                if (SUCCEEDED(conv->CopyPixels(nullptr, (UINT)fStride, (UINT)frameBuf.size(), frameBuf.data()))) {
                    frameOk = true;
                }
            }
            if (conv) conv->Release();
            frameDec->Release();
            if (!frameOk) {
                // Truncated final frame -> keep all previously decoded valid frames!
                break;
            }

            if (disposal == 3) prevCanvas = canvas;
            UINT copyW = (left < canvasW) ? std::min(fw, canvasW - left) : 0;
            UINT copyH = (top < canvasH) ? std::min(fh, canvasH - top) : 0;
            for (UINT y = 0; y < copyH; y++) {
                const uint8_t* srcRow = frameBuf.data() + (size_t)y * (size_t)fw * 4u;
                uint8_t* dstRow = canvas.data() + ((size_t)(top + y) * (size_t)canvasW + (size_t)left) * 4u;
                for (UINT x = 0; x < copyW; x++) {
                    uint8_t sa = srcRow[x * 4 + 3];
                    if (sa == 255) {
                        std::memcpy(dstRow + x * 4, srcRow + x * 4, 4);
                    } else if (sa > 0) {
                        uint8_t da = dstRow[x * 4 + 3];
                        uint32_t outA = sa + (da * (255u - sa) + 127u) / 255u;
                        if (outA > 0) {
                            for (int c = 0; c < 3; c++) {
                                uint32_t num = srcRow[x * 4 + c] * sa * 255u + dstRow[x * 4 + c] * da * (255u - sa);
                                dstRow[x * 4 + c] = (uint8_t)((num + outA * 127u) / (outA * 255u));
                            }
                        }
                        dstRow[x * 4 + 3] = (uint8_t)outA;
                    }
                }
            }

            DecodedFrame df;
            df.width = (int)canvasW;
            df.height = (int)canvasH;
            df.stride = (int)canvasW * 4;
            df.delayMs = (delayCs >= 2u) ? (int)(delayCs * 10u) : 100;
            df.bgra = canvas;
            out.frames.push_back(std::move(df));

            if (disposal == 2) {
                for (UINT y = 0; y < copyH; y++) {
                    uint8_t* dstRow = canvas.data() + ((size_t)(top + y) * (size_t)canvasW + (size_t)left) * 4u;
                    std::memset(dstRow, 0, (size_t)copyW * 4u);
                }
            } else if (disposal == 3 && prevCanvas.size() == canvas.size()) {
                canvas = prevCanvas;
            }
        }
        if (!out.frames.empty()) {
            out.usedWicFallback = true;
            out.warning = "GIF decoded via WIC fallback";
            ok = true;
        } else {
            errOut = "GIF WIC fallback decoded 0 frames";
        }
    }

cleanup:
    if (globalMeta) globalMeta->Release();
    if (decoder) decoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (uninit) CoUninitialize();
    return ok;
}

// 6. GIF Decoder (Pre-Scan Bomb Guard -> stbi_load_gif_from_memory -> WIC fallback for truncated GIFs)
bool DecodeGif(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    GifHeaderInfo info = PrescanGifHeader(data, size);
    if (!info.valid || info.frameCount <= 0) {
        errOut = "Invalid GIF header";
        return false;
    }
    if (opts.maxDecodeEdge > 0 && (info.width > opts.maxDecodeEdge || info.height > opts.maxDecodeEdge)) {
        errOut = "GIF exceeds maxDecodeEdge";
        return false;
    }
    if (opts.maxGifBytes > 0 && info.estimatedBgraBytes > opts.maxGifBytes) {
        errOut = "GIF exceeds decoded memory bomb ceiling (" + std::to_string(info.estimatedBgraBytes) + " bytes)";
        return false;
    }

    int* delays = nullptr;
    int x = 0, y = 0, z = 0, comp = 0;
    stbi_uc* pixels = stbi_load_gif_from_memory(data, (int)size, &delays, &x, &y, &z, &comp, 4);
    if (!pixels || x <= 0 || y <= 0 || z <= 0) {
        if (pixels) stbi_image_free(pixels);
        if (delays) std::free(delays);
        if (opts.allowWicFallback && DecodeGifWicFallback(data, size, opts, out, errOut)) {
            return true;
        }
        if (errOut.empty()) errOut = "stbi_load_gif_from_memory failed";
        return false;
    }

    int take = opts.firstFrameOnly ? 1 : z;
    size_t frameBytes = (size_t)x * (size_t)y * 4u;
    out.frames.reserve((size_t)take);
    for (int i = 0; i < take; i++) {
        DecodedFrame f;
        f.width = x;
        f.height = y;
        f.stride = x * 4;
        f.delayMs = (delays && delays[i] >= 20) ? delays[i] : 100;
        const uint8_t* src = pixels + (size_t)i * frameBytes;
        f.bgra.assign(src, src + frameBytes);
        SwizzleRgbaToBgraInPlace(f.bgra.data(), (size_t)x * (size_t)y);
        out.frames.push_back(std::move(f));
    }
    stbi_image_free(pixels);
    if (delays) std::free(delays);
    return true;
}

// 7. BMP / TGA / PNM via stb_image
bool DecodeStbStatic(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(data, (int)size, &w, &h, &comp) || w <= 0 || h <= 0) {
        errOut = "stbi_info_from_memory failed";
        return false;
    }
    if (opts.maxDecodeEdge > 0 && (w > opts.maxDecodeEdge || h > opts.maxDecodeEdge)) {
        errOut = "Image exceeds maxDecodeEdge";
        return false;
    }
    if (uint64_t(w) * uint64_t(h) > (200ULL * 1024 * 1024)) {
        errOut = "Image dimensions out of safe bounds";
        return false;
    }
    stbi_uc* px = stbi_load_from_memory(data, (int)size, &w, &h, &comp, 4);
    if (!px) {
        errOut = "stbi_load_from_memory failed";
        return false;
    }
    DecodedFrame f;
    f.width = w;
    f.height = h;
    f.stride = w * 4;
    size_t bytes = (size_t)f.stride * (size_t)f.height;
    f.bgra.assign(px, px + bytes);
    SwizzleRgbaToBgraInPlace(f.bgra.data(), (size_t)w * (size_t)h);
    stbi_image_free(px);
    out.frames.push_back(std::move(f));
    return true;
}

// 7b. Native AVIF Decoder (libavif + prebuilt static dav1d, BGRA8 + ICC + animated sequences)
bool DecodeAvif(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    avifDecoder* dec = avifDecoderCreate();
    if (!dec) {
        errOut = "avifDecoderCreate failed";
        return false;
    }
    dec->codecChoice = AVIF_CODEC_CHOICE_DAV1D;
    dec->ignoreExif = opts.applyExifOrientation ? AVIF_FALSE : AVIF_TRUE;
    dec->strictFlags = AVIF_STRICT_DISABLED; // Tolerate slightly quirky real-world web/doujin AVIF headers
    dec->imageSizeLimit = (opts.maxDecodeEdge > 0) ? (uint32_t)std::min<int64_t>(opts.maxDecodeEdge, 65535) * 65535u : AVIF_DEFAULT_IMAGE_SIZE_LIMIT;

    avifResult res = avifDecoderSetIOMemory(dec, data, size);
    if (res == AVIF_RESULT_OK) res = avifDecoderParse(dec);
    if (res != AVIF_RESULT_OK) {
        errOut = std::string("avifDecoderParse failed: ") + avifResultToString(res);
        avifDecoderDestroy(dec);
        return false;
    }

    int maxFrames = opts.firstFrameOnly ? 1 : std::max(1, dec->imageCount);
    uint64_t totalBytes = 0;
    while ((int)out.frames.size() < maxFrames) {
        res = avifDecoderNextImage(dec);
        if (res == AVIF_RESULT_NO_IMAGES_REMAINING) break;
        if (res != AVIF_RESULT_OK || !dec->image) {
            if (out.frames.empty()) {
                errOut = std::string("avifDecoderNextImage failed: ") + avifResultToString(res);
                avifDecoderDestroy(dec);
                return false;
            }
            out.warning = std::string("AVIF sequence stopped early: ") + avifResultToString(res);
            break;
        }

        const avifImage* img = dec->image;
        if (img->width == 0 || img->height == 0 ||
            (opts.maxDecodeEdge > 0 && ((int)img->width > opts.maxDecodeEdge || (int)img->height > opts.maxDecodeEdge))) {
            errOut = "AVIF dimensions invalid or exceed maxDecodeEdge";
            avifDecoderDestroy(dec);
            return false;
        }

        uint64_t frameBytes = uint64_t(img->width) * uint64_t(img->height) * 4ULL;
        if (!out.frames.empty() && totalBytes + frameBytes > opts.maxGifBytes) {
            out.warning = "AVIF animation truncated at memory ceiling";
            break;
        }

        DecodedFrame f;
        f.width = (int)img->width;
        f.height = (int)img->height;
        f.stride = f.width * 4;
        f.bgra.resize((size_t)f.stride * (size_t)f.height);
        f.delayMs = (dec->imageCount > 1) ? std::max(1, (int)std::llround(dec->imageTiming.duration * 1000.0)) : 0;

        avifRGBImage rgb;
        avifRGBImageSetDefaults(&rgb, img);
        rgb.depth = 8;
        rgb.format = AVIF_RGB_FORMAT_BGRA;
        rgb.pixels = f.bgra.data();
        rgb.rowBytes = (uint32_t)f.stride;

        res = avifImageYUVToRGB(img, &rgb);
        if (res != AVIF_RESULT_OK) {
            errOut = std::string("avifImageYUVToRGB failed: ") + avifResultToString(res);
            avifDecoderDestroy(dec);
            return false;
        }

        if (img->icc.data && img->icc.size > 0) {
            out.hasIcc = true;
            if (opts.applyIccToSrgb) {
                TransformRgbBgraWithIcc(f, img->icc.data, img->icc.size);
            }
        }
        totalBytes += frameBytes;
        out.frames.push_back(std::move(f));
    }

    avifDecoderDestroy(dec);
    if (out.frames.empty()) {
        errOut = "AVIF contained no decodable images";
        return false;
    }
    return true;
}

// 8. Last-Resort WIC Fallback (TIFF / JXR only)
bool DecodeWicFallback(const uint8_t* data, size_t size, const DecodeOptions& opts, DecodedImage& out, std::string& errOut) {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool uninit = (hrInit == S_OK || hrInit == S_FALSE);

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frameDec = nullptr;
    IWICFormatConverter* conv = nullptr;
    UINT w = 0, h = 0;
    bool ok = false;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IWICImagingFactory, (void**)&factory);
    if (FAILED(hr)) { errOut = "WIC factory creation failed"; goto cleanup; }
    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) { errOut = "WIC CreateStream failed"; goto cleanup; }
    hr = stream->InitializeFromMemory((BYTE*)const_cast<uint8_t*>(data), (DWORD)size);
    if (FAILED(hr)) { errOut = "WIC InitializeFromMemory failed"; goto cleanup; }
    hr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr)) { errOut = "WIC CreateDecoderFromStream failed"; goto cleanup; }
    hr = decoder->GetFrame(0, &frameDec);
    if (FAILED(hr)) { errOut = "WIC GetFrame failed"; goto cleanup; }

    frameDec->GetSize(&w, &h);
    if (w == 0 || h == 0 || (opts.maxDecodeEdge > 0 && ((int)w > opts.maxDecodeEdge || (int)h > opts.maxDecodeEdge))) {
        errOut = "WIC dimensions invalid or exceed maxDecodeEdge";
        goto cleanup;
    }

    hr = factory->CreateFormatConverter(&conv);
    if (FAILED(hr)) { errOut = "WIC CreateFormatConverter failed"; goto cleanup; }
    hr = conv->Initialize(frameDec, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                          nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) { errOut = "WIC BGRA format conversion failed"; goto cleanup; }

    {
        DecodedFrame f;
        f.width = (int)w;
        f.height = (int)h;
        f.stride = (int)w * 4;
        f.bgra.resize((size_t)f.stride * (size_t)h);
        hr = conv->CopyPixels(nullptr, (UINT)f.stride, (UINT)f.bgra.size(), f.bgra.data());
        if (FAILED(hr)) { errOut = "WIC CopyPixels failed"; goto cleanup; }
        out.frames.push_back(std::move(f));
        out.usedWicFallback = true;
        out.warning = "decoded via WIC fallback";
        ok = true;
    }

cleanup:
    if (conv) conv->Release();
    if (frameDec) frameDec->Release();
    if (decoder) decoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (uninit) CoUninitialize();
    return ok;
}

} // namespace

// 9. Public GIF Pre-Scan Parser (walks blocks properly, skips sub-blocks)
GifHeaderInfo PrescanGifHeader(const uint8_t* data, size_t size) {
    GifHeaderInfo info;
    if (!data || size < 14) return info;
    if (std::memcmp(data, "GIF87a", 6) != 0 && std::memcmp(data, "GIF89a", 6) != 0) return info;

    info.width = (int)ReadU16(data + 6, true);
    info.height = (int)ReadU16(data + 8, true);
    if (info.width <= 0 || info.height <= 0) return info;

    size_t pos = 13;
    uint8_t packed = data[10];
    if (packed & 0x80) {
        size_t gctBytes = size_t(3) * (size_t(1) << ((packed & 0x07) + 1));
        if (pos + gctBytes > size) return info;
        pos += gctBytes;
    }

    int frames = 0;
    while (pos < size) {
        uint8_t sep = data[pos++];
        if (sep == 0x3B) { // Trailer
            break;
        } else if (sep == 0x21) { // Extension block
            if (pos >= size) break;
            pos++; // label
            while (pos < size) {
                uint8_t subLen = data[pos++];
                if (subLen == 0) break;
                if (pos + subLen > size) { pos = size; break; }
                pos += subLen;
            }
        } else if (sep == 0x2C) { // Image descriptor
            if (pos + 9 > size) break;
            uint8_t ipacked = data[pos + 8];
            pos += 9;
            if (ipacked & 0x80) {
                size_t lctBytes = size_t(3) * (size_t(1) << ((ipacked & 0x07) + 1));
                if (pos + lctBytes > size) break;
                pos += lctBytes;
            }
            if (pos >= size) break;
            pos++; // LZW minimum code size
            while (pos < size) {
                uint8_t subLen = data[pos++];
                if (subLen == 0) break;
                if (pos + subLen > size) { pos = size; break; }
                pos += subLen;
            }
            frames++;
            if (frames >= 10000) break;
        } else {
            // Corrupt byte stream; bail safely.
            break;
        }
    }

    info.frameCount = frames;
    // Guard uint64 overflow when computing width * height * 4 * frameCount.
    uint64_t perFrame = uint64_t(info.width) * uint64_t(info.height) * 4ULL;
    if (frames > 0 && perFrame > (UINT64_MAX / uint64_t(frames))) {
        info.estimatedBgraBytes = UINT64_MAX;
    } else {
        info.estimatedBgraBytes = perFrame * uint64_t(std::max(1, frames));
    }
    info.valid = (frames > 0);
    return info;
}

// 10. EXIF Orientation Transform (BGRA8)
void ApplyExifOrientationBGRA(DecodedFrame& frame, int orientation) {
    if (orientation <= 1 || orientation > 8 || frame.width <= 0 || frame.height <= 0) return;
    int sw = frame.width;
    int sh = frame.height;
    bool swapWH = (orientation >= 5 && orientation <= 8);
    int dw = swapWH ? sh : sw;
    int dh = swapWH ? sw : sh;
    std::vector<uint8_t> dst((size_t)dw * (size_t)dh * 4u);

    auto pxAt = [&](int x, int y) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, frame.bgra.data() + ((size_t)y * sw + x) * 4u, 4);
        return v;
    };

    for (int y = 0; y < sh; y++) {
        for (int x = 0; x < sw; x++) {
            int nx = x, ny = y;
            switch (orientation) {
                case 2: nx = sw - 1 - x; ny = y; break;              // Flip H
                case 3: nx = sw - 1 - x; ny = sh - 1 - y; break;     // Rot 180
                case 4: nx = x; ny = sh - 1 - y; break;              // Flip V
                case 5: nx = y; ny = x; break;                       // Transpose
                case 6: nx = sh - 1 - y; ny = x; break;              // Rot 90 CW
                case 7: nx = sh - 1 - y; ny = sw - 1 - x; break;     // Transverse
                case 8: nx = y; ny = sw - 1 - x; break;              // Rot 90 CCW
                default: break;
            }
            uint32_t v = pxAt(x, y);
            std::memcpy(dst.data() + ((size_t)ny * dw + nx) * 4u, &v, 4);
        }
    }
    frame.width = dw;
    frame.height = dh;
    frame.stride = dw * 4;
    frame.bgra = std::move(dst);
}

// 11. Main Dispatch
bool DecodeImageFromMemory(
    const uint8_t* data,
    size_t size,
    const DecodeOptions& opts,
    DecodedImage& out,
    std::string& errOut)
{
    out = DecodedImage{};
    errOut.clear();
    if (!data || size < 4) {
        errOut = "empty or too-small image buffer";
        return false;
    }
    if (size > (size_t)DWORD(-1)) {
        errOut = "image buffer exceeds 4GB limit";
        return false;
    }

    out.format = SniffImageFormat(data, size);
    LARGE_INTEGER qpcFreq{}, qpcStart{}, qpcEnd{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    bool ok = false;
    switch (out.format) {
        case ImageFormat::Jpeg:
            ok = DecodeJpeg(data, size, opts, out, errOut);
            break;
        case ImageFormat::Png:
            ok = DecodePng(data, size, opts, out, errOut);
            break;
        case ImageFormat::Webp:
            ok = DecodeWebp(data, size, opts, out, errOut);
            break;
        case ImageFormat::Gif:
            ok = DecodeGif(data, size, opts, out, errOut);
            break;
        case ImageFormat::Bmp:
            ok = DecodeStbStatic(data, size, opts, out, errOut);
            break;
        case ImageFormat::Avif:
            ok = DecodeAvif(data, size, opts, out, errOut);
            break;
        case ImageFormat::Tiff:
            if (opts.allowWicFallback) ok = DecodeWicFallback(data, size, opts, out, errOut);
            else errOut = "TIFF WIC fallback disabled";
            break;
        case ImageFormat::Webm:
            ok = DecodeWebmFirstFrame(data, size, opts, out, errOut);
            break;
        default:
            // Strictly reject non-image magic bytes (e.g. MZ DLLs, ELF, ZIP, scripts) before touching WIC!
            errOut = "unrecognized image magic bytes";
            return false;
    }

    if (ok && !out.frames.empty()) {
        QueryPerformanceCounter(&qpcEnd);
        double ms = (qpcFreq.QuadPart > 0)
            ? (double)(qpcEnd.QuadPart - qpcStart.QuadPart) * 1000.0 / (double)qpcFreq.QuadPart
            : 0.0;
        const char* fn = ImageFormatName(out.format);
        for (auto& f : out.frames) {
            f.formatName = fn;
            f.encodedBytes = size;
            f.decodeMs = ms;
            f.isCmyk = out.isCmyk;
            f.hasIcc = out.hasIcc;
        }
    }
    return ok;
}

bool ProbeImageSizeFromMemory(const uint8_t* data, size_t size, int& outW, int& outH) {
    outW = 0;
    outH = 0;
    if (!data || size < 10) return false;
    auto validDims = [](int w, int h) -> bool {
        return w > 0 && h > 0 && w <= 1000000 && h <= 1000000;
    };

    ImageFormat fmt = SniffImageFormat(data, size);
    if (fmt == ImageFormat::Png) {
        if (size < 24 || std::memcmp(data + 12, "IHDR", 4) != 0) return false;
        uint32_t w = ReadU32(data + 16, false);
        uint32_t h = ReadU32(data + 20, false);
        if (!validDims((int)w, (int)h)) return false;
        outW = (int)w;
        outH = (int)h;
        return true;
    }
    if (fmt == ImageFormat::Gif) {
        int w = (int)ReadU16(data + 6, true);
        int h = (int)ReadU16(data + 8, true);
        if (!validDims(w, h)) return false;
        outW = w;
        outH = h;
        return true;
    }
    if (fmt == ImageFormat::Bmp) {
        if (size < 26) return false;
        int32_t w = (int32_t)ReadU32(data + 18, true);
        int32_t h = (int32_t)ReadU32(data + 22, true);
        int64_t ah = (h < 0) ? -(int64_t)h : (int64_t)h;
        if (w <= 0 || ah <= 0 || w > 1000000 || ah > 1000000) return false;
        outW = (int)w;
        outH = (int)ah;
        return true;
    }
    if (fmt == ImageFormat::Webp) {
        if (size < 30) return false;
        if (std::memcmp(data + 12, "VP8X", 4) == 0) {
            int w = 1 + (int)(uint32_t(data[24]) | (uint32_t(data[25]) << 8) | (uint32_t(data[26]) << 16));
            int h = 1 + (int)(uint32_t(data[27]) | (uint32_t(data[28]) << 8) | (uint32_t(data[29]) << 16));
            if (!validDims(w, h)) return false;
            outW = w;
            outH = h;
            return true;
        }
        if (std::memcmp(data + 12, "VP8L", 4) == 0) {
            if (data[20] != 0x2F) return false;
            uint32_t bits = ReadU32(data + 21, true);
            int w = 1 + (int)(bits & 0x3FFFu);
            int h = 1 + (int)((bits >> 14) & 0x3FFFu);
            if (!validDims(w, h)) return false;
            outW = w;
            outH = h;
            return true;
        }
        if (std::memcmp(data + 12, "VP8 ", 4) == 0) {
            if (data[23] != 0x9D || data[24] != 0x01 || data[25] != 0x2A) return false;
            int w = (int)(ReadU16(data + 26, true) & 0x3FFFu);
            int h = (int)(ReadU16(data + 28, true) & 0x3FFFu);
            if (!validDims(w, h)) return false;
            outW = w;
            outH = h;
            return true;
        }
        return false;
    }
    if (fmt == ImageFormat::Jpeg) {
        size_t i = 2;
        int exifOri = 1;
        while (i + 1 < size) {
            while (i < size && data[i] != 0xFF) i++;
            while (i < size && data[i] == 0xFF) i++;
            if (i >= size) break;
            uint8_t marker = data[i++];
            if (marker == 0xD9 || marker == 0xDA) break; // EOI / SOS
            if (marker == 0x00 || marker == 0x01 || marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7)) {
                continue;
            }
            if (i + 2 > size) break;
            uint16_t segLen = ReadU16(data + i, false);
            if (segLen < 2 || i + segLen > size) break;
            if (marker == 0xE1 && segLen >= 8 && std::memcmp(data + i + 2, "Exif\0\0", 6) == 0) {
                exifOri = ParseExifOrientation(data + i + 8, segLen - 8);
            } else if ((marker >= 0xC0 && marker <= 0xC3) ||
                       (marker >= 0xC5 && marker <= 0xC7) ||
                       (marker >= 0xC9 && marker <= 0xCB) ||
                       (marker >= 0xCD && marker <= 0xCF)) {
                if (segLen < 7) return false;
                int h = (int)ReadU16(data + i + 3, false);
                int w = (int)ReadU16(data + i + 5, false);
                if (exifOri >= 5 && exifOri <= 8) std::swap(w, h);
                if (!validDims(w, h)) return false;
                outW = w;
                outH = h;
                return true;
            }
            i += segLen;
        }
        return false;
    }
    return false;
}

std::shared_ptr<DecodedFrame> FinalizeDecodedImageToFrame(DecodedImage& img) {
    if (img.Empty()) return nullptr;
    auto frame = std::make_shared<DecodedFrame>(std::move(img.frames[0]));
    if (img.frames.size() > 1) {
        auto seq = std::make_shared<AnimSequence>();
        seq->delaysMs.reserve(img.frames.size());
        seq->delaysMs.push_back((frame->delayMs >= 10) ? frame->delayMs : 100);
        seq->frames.reserve(img.frames.size() - 1);
        for (size_t i = 1; i < img.frames.size(); i++) {
            DecodedFrame nf = std::move(img.frames[i]);
            int d = (nf.delayMs >= 10) ? nf.delayMs : 100;
            nf.delayMs = d;
            seq->totalBytes += nf.bgra.size();
            seq->delaysMs.push_back(d);
            seq->frames.push_back(std::move(nf));
        }
        frame->anim = std::move(seq);
    }
    img.frames.clear();
    return frame;
}

// 12. Streaming Animated WebP Decoder (on-demand frame stepping, ~1 frame in RAM)
struct WebpAnimStream::Impl {
    std::shared_ptr<const std::vector<uint8_t>> rawBytes;
    WebPAnimDecoder* dec = nullptr;
    WebPAnimInfo info{};
    int prevTs = 0;
    ~Impl() {
        if (dec) {
            WebPAnimDecoderDelete(dec);
            dec = nullptr;
        }
    }
};

WebpAnimStream::~WebpAnimStream() = default;

std::unique_ptr<WebpAnimStream> WebpAnimStream::Create(
    std::shared_ptr<const std::vector<uint8_t>> rawBytes,
    int& outW,
    int& outH,
    int& outFrameCount,
    std::string& errOut)
{
    outW = outH = outFrameCount = 0;
    if (!rawBytes || rawBytes->empty()) {
        errOut = "empty animated WebP buffer";
        return nullptr;
    }
    WebPData wd{ rawBytes->data(), rawBytes->size() };
    WebPAnimDecoderOptions decOpts{};
    WebPAnimDecoderOptionsInit(&decOpts);
    decOpts.color_mode = MODE_BGRA;
    WebPAnimDecoder* dec = WebPAnimDecoderNew(&wd, &decOpts);
    if (!dec) {
        errOut = "WebPAnimDecoderNew failed";
        return nullptr;
    }
    WebPAnimInfo info{};
    if (!WebPAnimDecoderGetInfo(dec, &info) || info.canvas_width == 0 || info.canvas_height == 0) {
        WebPAnimDecoderDelete(dec);
        errOut = "WebPAnimDecoderGetInfo failed";
        return nullptr;
    }
    auto st = std::unique_ptr<WebpAnimStream>(new WebpAnimStream());
    st->impl_ = std::make_unique<Impl>();
    st->impl_->rawBytes = std::move(rawBytes);
    st->impl_->dec = dec;
    st->impl_->info = info;
    st->impl_->prevTs = 0;
    outW = (int)info.canvas_width;
    outH = (int)info.canvas_height;
    outFrameCount = (int)info.frame_count;
    return st;
}

void WebpAnimStream::Reset() {
    if (!impl_ || !impl_->dec) return;
    WebPAnimDecoderReset(impl_->dec);
    impl_->prevTs = 0;
}

bool WebpAnimStream::NextFrame(DecodedFrame& reusableFrame, int& outDelayMs) {
    outDelayMs = 100;
    if (!impl_ || !impl_->dec) return false;
    if (!WebPAnimDecoderHasMoreFrames(impl_->dec)) {
        WebPAnimDecoderReset(impl_->dec);
        impl_->prevTs = 0;
    }
    uint8_t* buf = nullptr;
    int ts = 0;
    if (!WebPAnimDecoderGetNext(impl_->dec, &buf, &ts) || !buf) {
        WebPAnimDecoderReset(impl_->dec);
        impl_->prevTs = 0;
        if (!WebPAnimDecoderGetNext(impl_->dec, &buf, &ts) || !buf) return false;
    }
    int w = (int)impl_->info.canvas_width;
    int h = (int)impl_->info.canvas_height;
    size_t bytes = (size_t)w * (size_t)h * 4u;
    reusableFrame.width = w;
    reusableFrame.height = h;
    reusableFrame.stride = w * 4;
    reusableFrame.bgra.assign(buf, buf + bytes);
    int d = (ts > impl_->prevTs) ? (ts - impl_->prevTs) : 100;
    impl_->prevTs = ts;
    outDelayMs = std::max(10, d);
    reusableFrame.delayMs = outDelayMs;
    return true;
}

} // namespace mm
