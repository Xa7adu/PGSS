/*
 * Bitmap.cpp
 *
 *  Implementation of the CPU side RGBA8 image.  The original file copied
 *  every byte of every pixel one by one and used the wrong comparisons when
 *  clamping the destination (x + w >= cWidth cut away the last column, and
 *  std::max(cWidth, x) - x grew the range instead of shrinking it when x was
 *  already outside the image).  Copying is done per row now.
 *
 *  Created on: 2016-10-30
 *      Author: AClarkson
 */

#include "Bitmap.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace PGSS {

Bitmap::Bitmap(bool auto_expand)
    : cData(""), cWidth(0), cHeight(0), autoExpand(auto_expand) {}

int Bitmap::Resize(size_t width, size_t height) {
    if (width == 0 || height == 0) {
        /* drop the current content */
        cData.clear();
        cData.shrink_to_fit();
        cWidth = cHeight = 0;
        return PG_ERR_OK;
    }
    if (width == cWidth && height == cHeight) {
        return PG_ERR_OK;  /* nothing to do */
    }

    /* four bytes per pixel, no padding between rows */
    const size_t bytesPerPixel = 4;
    size_t bmp_size = width * height * bytesPerPixel;
    if (cData.empty()) {
        try {
            cData.resize(bmp_size, '\0');
        } catch (const std::bad_alloc &) {
            cWidth = cHeight = 0;
            return PG_ERR_OUT_OF_MEMORY;
        }
    } else {
        /* keep the top left corner of the previous content */
        std::string old_data;
        cData.swap(old_data);
        try {
            cData.assign(bmp_size, '\0');
        } catch (const std::bad_alloc &) {
            cData.clear();
            cWidth = cHeight = 0;
            return PG_ERR_OUT_OF_MEMORY;
        }
        size_t copyRows = std::min(height, cHeight);
        size_t copyBytes = std::min(width, cWidth) * bytesPerPixel;
        for (size_t row = 0; row < copyRows; row++) {
            std::memcpy(&cData[row * width * bytesPerPixel],
                        &old_data[row * cWidth * bytesPerPixel], copyBytes);
        }
    }

    cWidth = width;
    cHeight = height;
    return PG_ERR_OK;
}

/* Fill the whole image with one colour, channel by channel (the channels are
 * stored interleaved, so a plain memset would get the order wrong). */
int Bitmap::Fill(int red, int green, int blue, int alpha) {
    if (cWidth == 0 || cHeight == 0) {
        return PG_ERR_OK;
    }
    int rc = FillRange(0, 0, cWidth, cHeight, PG_CHANNEL_RED, static_cast<char>(red));
    if (rc == PG_ERR_OK) {
        rc = FillRange(0, 0, cWidth, cHeight, PG_CHANNEL_GREEN, static_cast<char>(green));
    }
    if (rc == PG_ERR_OK) {
        rc = FillRange(0, 0, cWidth, cHeight, PG_CHANNEL_BLUE, static_cast<char>(blue));
    }
    if (rc == PG_ERR_OK) {
        rc = FillRange(0, 0, cWidth, cHeight, PG_CHANNEL_ALPHA, static_cast<char>(alpha));
    }
    return rc;
}

/* Clip `*pw` / `*ph` to the image, or grow the image when autoExpand is set.
 * Returns false when the rectangle is empty and nothing has to be done. */
bool Bitmap::prepareRange(size_t x, size_t y, size_t &w, size_t &h) {
    if (autoExpand && (x + w > cWidth || y + h > cHeight)) {
        Resize(std::max(x + w, cWidth), std::max(y + h, cHeight));
    }
    if (x >= cWidth || y >= cHeight || w == 0 || h == 0) {
        return false;
    }
    w = std::min(w, cWidth - x);
    h = std::min(h, cHeight - y);
    return w != 0 && h != 0;
}

int Bitmap::FillRange(size_t x, size_t y, size_t w, size_t h, int channel, const char value) {
    if (w == 0 || h == 0) {
        return PG_ERR_INVALID_ARG;
    }
    /* channel 0..3 = R, G, B, A */
    if (channel < PG_CHANNEL_RED || channel > PG_CHANNEL_ALPHA) {
        return PG_ERR_INVALID_ARG;
    }
    const size_t bytesPerPixel = 4;
    if (!prepareRange(x, y, w, h)) {
        return PG_ERR_OK;  /* nothing visible to fill */
    }

    for (size_t row_index = 0; row_index < h; row_index++) {
        size_t offset = (y + row_index) * cWidth * bytesPerPixel + x * bytesPerPixel;
        for (size_t col = 0; col < w; col++) {
            cData[offset + col * bytesPerPixel + channel] = value;
        }
    }
    return PG_ERR_OK;
}

int Bitmap::Paste(size_t x, size_t y, size_t w, size_t h, const char *data, size_t stride) {
    if (data == nullptr) {
        return PG_ERR_BAD_FILE;
    }
    const size_t bytesPerPixel = 4;
    if (stride == 0) {
        stride = w * bytesPerPixel;  /* tightly packed source rows */
    }
    if (!prepareRange(x, y, w, h)) {
        return PG_ERR_OK;
    }

    for (size_t row = 0; row < h; row++) {
        size_t dst = (y + row) * cWidth * bytesPerPixel + x * bytesPerPixel;
        std::memcpy(&cData[dst], data + row * stride, w * bytesPerPixel);
    }
    return PG_ERR_OK;
}

int Bitmap::PasteChannel(size_t x, size_t y, size_t w, size_t h, int channel, const char *data,
                         size_t stride) {
    if (data == nullptr) {
        return PG_ERR_BAD_FILE;
    }
    if (channel < PG_CHANNEL_RED || channel > PG_CHANNEL_ALPHA) {
        return PG_ERR_INVALID_ARG;
    }
    const size_t bytesPerPixel = 4;
    if (stride == 0) {
        stride = w;  /* one byte per pixel in the source */
    }
    if (!prepareRange(x, y, w, h)) {
        return PG_ERR_OK;
    }

    for (size_t row = 0; row < h; row++) {
        size_t dst = (y + row) * cWidth * bytesPerPixel + x * bytesPerPixel + channel;
        const char *src = data + row * stride;
        for (size_t col = 0; col < w; col++) {
            cData[dst + col * bytesPerPixel] = src[col];
        }
    }
    return PG_ERR_OK;
}

} // namespace PGSS
