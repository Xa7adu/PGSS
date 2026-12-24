/*
 * Bitmap.hpp
 *
 *  A tiny CPU side RGBA8 image (4 bytes per pixel, row major, row 0 on top).
 *  It is the interchange format between the decoders (FFmpeg pictures,
 *  FreeType text) and the GPU textures created by VKGraphics.
 *
 *  Created on: 2016-10-30
 *      Author: AClarkson
 */
#ifndef BITMAP_HPP_
#define BITMAP_HPP_

#include <string>
#include <vector>

#include "PGSSEnums.h"

namespace PGSS {

class Bitmap {
private:
    std::string cData;
    size_t cWidth, cHeight;
    bool autoExpand;

    /* Clip the rectangle (x, y, w, h) to the image, growing the image first
     * when autoExpand is on.  false means "nothing to copy". */
    bool prepareRange(size_t x, size_t y, size_t &w, size_t &h);

public:
    /* `auto_expand` makes FillRange/Paste grow the image instead of clipping
     * the requested rectangle (handy when pasting a row of glyphs). */
    Bitmap(bool auto_expand = false);

    /* Resize keeping the top left corner of the old content.  Width or height
     * of 0 clears the image. */
    int Resize(size_t width, size_t height);

    /* Write `value` into one channel of the rectangle (x, y, w, h). */
    int FillRange(size_t x, size_t y, size_t w, size_t h, int channel, const char value);

    /* Copy an RGBA rectangle from `data`.  `stride` is the byte distance
     * between two source rows (swscale aligns it to 32 bytes); 0 selects the
     * tightly packed distance w * 4.  With `autoExpand` the destination grows
     * so that the whole rectangle fits, otherwise it is clipped. */
    int Paste(size_t x, size_t y, size_t w, size_t h, const char *data, size_t stride = 0);

    /* Same as Paste but for a single channel; `stride` = 0 means w bytes. */
    int PasteChannel(size_t x, size_t y, size_t w, size_t h, int channel, const char *data,
                     size_t stride = 0);

    /* Fill the whole image with one colour; an alpha of 0 leaves the picture
     * transparent, which is how a text bitmap gets its background. */
    int Fill(int red, int green, int blue, int alpha);

    /* data getters */
    bool IsEmpty() const { return cWidth == 0 || cHeight == 0; }
    bool IsValid() const { return cData.size() == cWidth * cHeight * 4; }
    bool IsAutoExpand() const { return autoExpand; }
    const char *GetData() const { return cData.data(); }
    char *GetDataMutable() { return cData.empty() ? nullptr : cData.data(); }
    size_t GetCharSize() const { return cData.size(); }
    size_t GetWidth() const { return cWidth; }
    size_t GetHeight() const { return cHeight; }
};

} // namespace PGSS
#endif /* BITMAP_HPP_ */
