/*
 * Copyright (C) 2017 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "TextureUtils.h"
#include "JpegUtils.h"

#include <cstdint>
#include <string>
#include <string_view>
#include "aemu/base/Log.h"
#include "aemu/base/files/PathUtils.h"
#include "aemu/base/files/ScopedStdioFile.h"
#include "android/utils/file_io.h"

#ifdef _MSC_VER
#include "msvc-posix.h"
#endif

#include <png.h>
extern "C" {
#include <jpeglib.h>
}

#define E(...) derror(__VA_ARGS__)
#define W(...) dwarning(__VA_ARGS__)
#define D(...) dprint(__VA_ARGS__)

using android::base::PathUtils;
using android::base::ScopedStdioFile;

namespace android {
namespace ver {

static constexpr uint32_t kPlaceholderWidth = 1;
static constexpr uint32_t kPlaceholderHeight = 1;

template <typename T>
static inline T alignRowBytes(T value) {
    return (value + 3) / 4 * 4;
}

static void pngWarningCallback(png_structp readPtr,
                               png_const_charp warningMessage) {
    D("%s: %s\n", __FUNCTION__, warningMessage);
}

TextureUtils::Result TextureUtils::createEmpty(uint32_t width,
                                               uint32_t height) {
    Result result;
    result.mWidth = width;
    result.mHeight = height;
    result.mFormat = Format::RGBA32;
    return result;
}

TextureUtils::Result TextureUtils::createPlaceholder() {
    Result result;
    result.mBuffer.resize(alignRowBytes(kPlaceholderWidth * 4) *
                          kPlaceholderHeight);
    result.mWidth = kPlaceholderWidth;
    result.mHeight = kPlaceholderHeight;
    result.mFormat = Format::RGBA32;
    return result;
}

std::optional<TextureUtils::Result> TextureUtils::load(
        const char* filename,
        Orientation orientation) {
    const std::string filename_str{filename};
    const std::string_view extension{PathUtils::extension(filename_str)};

    if (strncasecmp(extension.data(), ".png", extension.size()) == 0) {
        return loadPNG(filename, orientation);
    } else if (strncasecmp(extension.data(), ".jpg", extension.size()) == 0 ||
               strncasecmp(extension.data(), ".jpeg", extension.size()) == 0) {
        return loadJPEG(filename, orientation);
    } else {
        E("%s: Unsupported file format %s", __FUNCTION__,
          std::string(extension).c_str());
        return {};
    }
}

std::optional<TextureUtils::Result> TextureUtils::loadPNG(
        const char* filename,
        Orientation orientation) {
    ScopedStdioFile fp(android_fopen(filename, "rb"));
    if (!fp) {
        E("%s: Failed to open file %s", __FUNCTION__, filename);
        return {};
    }

    uint8_t header[8];
    if (fread(header, sizeof(header), 1, fp.get()) != 1) {
        E("%s: Failed to read header", __FUNCTION__);
        return {};
    }

    if (png_sig_cmp(header, 0, sizeof(header))) {
        E("%s: header is not a PNG header", __FUNCTION__);
        return {};
    }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, 0, 0, 0);
    if (!png) {
        E("%s: Failed to allocate png read struct", __FUNCTION__);
        return {};
    }

    png_infop pngInfo = png_create_info_struct(png);
    if (!pngInfo) {
        E("%s: Failed to allocate png info struct", __FUNCTION__);
        return {};
    }

    png_set_error_fn(png, nullptr, nullptr, pngWarningCallback);

    std::vector<uint8_t> data;
    std::vector<uint8_t*> rowPtrs;

    if (setjmp(png_jmpbuf(png))) {
        E("%s: PNG library error", __FUNCTION__);
        png_destroy_read_struct(&png, &pngInfo, 0);
        return {};
    }

    png_init_io(png, fp.get());
    png_set_sig_bytes(png, 8);

    png_read_info(png, pngInfo);

    png_uint_32 width = 0;
    png_uint_32 height = 0;
    int bitDepth = 0;
    int colorType = 0;
    png_get_IHDR(png, pngInfo, &width, &height, &bitDepth, &colorType, nullptr,
                 nullptr, nullptr);
    D("%s: Loaded PNG %s, %dx%d (d=%d, c=%d)", __FUNCTION__, filename, width,
      height, bitDepth, colorType);

    // Convert to RGB if required.
    if (colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    } else if (colorType == PNG_COLOR_TYPE_GRAY ||
               colorType == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }

    if (png_get_valid(png, pngInfo, PNG_INFO_tRNS)) {
        // Convert palette and grayscale transparency to full alpha channel.
        png_set_tRNS_to_alpha(png);
    }

    // At this point, the bit depth is either 8 or 16, ensure 8 bpp.
    if (bitDepth == 16) {
        png_set_strip_16(png);
    }

    // Update the pngInfo struct and validate that we have a format that we can
    // handle.
    png_read_update_info(png, pngInfo);

    const int newBitDepth = png_get_bit_depth(png, pngInfo);
    const int newColorType = png_get_color_type(png, pngInfo);
    if (newBitDepth != bitDepth || newColorType != colorType) {
        D("%s: Converting PNG to (d=%d, c=%d)", __FUNCTION__, newBitDepth,
          newColorType);
    }

    if (newColorType != PNG_COLOR_TYPE_RGB &&
        newColorType != PNG_COLOR_TYPE_RGB_ALPHA) {
        E("%s: Unsupported color type: %d", __FUNCTION__, newColorType);
        png_destroy_read_struct(&png, &pngInfo, 0);
        return {};
    }

    const size_t rowBytes = png_get_rowbytes(png, pngInfo);
    const size_t stride = alignRowBytes(rowBytes);
    data.resize(stride * height);
    rowPtrs.resize(height);

    for (size_t i = 0; i < height; i++) {
        if (orientation == Orientation::BottomUp)
            rowPtrs[i] = data.data() + stride * (height - i - 1);
        else
            rowPtrs[i] = data.data() + stride * i;
    }

    png_read_image(png, rowPtrs.data());
    png_destroy_read_struct(&png, &pngInfo, 0);

    Result result;
    result.mBuffer = std::move(data);
    result.mWidth = width;
    result.mHeight = height;
    result.mFormat =
            newColorType == PNG_COLOR_TYPE_RGB ? Format::RGB24 : Format::RGBA32;
    return result;
}

std::optional<TextureUtils::Result> TextureUtils::loadJPEG(
        const char* filename,
        Orientation orientation) {
    if (!filename) {
        return {};
    }

    std::vector<uint8_t> data;
    JpegImageInfo info;
    JpegDecompressOptions options;
    options.color_space = JCS_RGB;
    options.align_row_stride = true;
    options.orientation = (orientation == Orientation::BottomUp)
                                  ? JpegOrientation::BottomUp
                                  : JpegOrientation::TopDown;

    if (!JpegUtils::DecompressFromFile(filename, data, &info, options)) {
        return {};
    }

    if (info.num_components != 3) {
        E("%s: Unsupported num_components %d, should be 3.", __FUNCTION__,
          info.num_components);
        return {};
    }

    Result result;
    result.mBuffer = std::move(data);
    result.mWidth = info.width;
    result.mHeight = info.height;
    result.mFormat = Format::RGB24;
    return result;
}

std::optional<TextureUtils::Result> TextureUtils::loadJPEGFromMemory(
        const uint8_t* buffer,
        size_t size,
        Orientation orientation) {
    if (!buffer || size == 0) {
        return {};
    }

    std::vector<uint8_t> data;
    JpegImageInfo info;
    JpegDecompressOptions options;
    options.color_space = JCS_RGB;
    options.align_row_stride = true;
    options.orientation = (orientation == Orientation::BottomUp)
                                  ? JpegOrientation::BottomUp
                                  : JpegOrientation::TopDown;

    if (!JpegUtils::DecompressFromMemory(buffer, size, data, &info, options)) {
        return {};
    }

    if (info.num_components != 3) {
        E("%s: Unsupported num_components %d, should be 3.", __FUNCTION__,
          info.num_components);
        return {};
    }

    Result result;
    result.mBuffer = std::move(data);
    result.mWidth = info.width;
    result.mHeight = info.height;
    result.mFormat = Format::RGB24;
    return result;
}

bool TextureUtils::writePNG(const char* filename,
                            uint32_t width,
                            uint32_t height,
                            const uint8_t* rgba) {
    if (!filename || !rgba || width == 0 || height == 0)
        return false;
    ScopedStdioFile fp(android_fopen(filename, "wb"));
    if (!fp)
        return false;

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr,
                                              nullptr, nullptr);
    if (!png)
        return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return false;
    }

    png_init_io(png, fp.get());
    png_set_IHDR(png, info, width, height, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    std::vector<png_bytep> rowPointers(height);
    for (uint32_t y = 0; y < height; ++y) {
        rowPointers[y] = const_cast<png_bytep>(rgba + y * width * 4);
    }
    png_write_image(png, rowPointers.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return true;
}

}  // namespace ver
}  // namespace android
