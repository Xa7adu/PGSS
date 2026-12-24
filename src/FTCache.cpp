/*
 * FTCache.cpp
 *
 *  Created on: 2017/2/10
 *      Author: AClarkson
 *
 *  UTF-8 text rasterization on top of FreeType (see FTCache.hpp for the list
 *  of behaviour fixes applied to the original code).
 */

#include "FTCache.hpp"

#include <algorithm>
#include <vector>

#include "PGSSEnums.h"
#include "Util.hpp"

namespace PGSS {

namespace {

// Decodes one UTF-8 code point, returning 0 on a truncated/invalid sequence.
unsigned int DecodeUtf8(const unsigned char *&p) {
    unsigned char first = p[0];
    if (first < 0x80) {
        p += 1;
        return first;
    }

    int extra;
    unsigned int value;
    if ((first >> 5) == 0x6) {          // 110xxxxx: two-byte sequence
        extra = 1;
        value = first & 0x1f;
    } else if ((first >> 4) == 0xe) {   // 1110xxxx: three-byte sequence
        extra = 2;
        value = first & 0x0f;
    } else if ((first >> 3) == 0x1e) {  // 11110xxx: four-byte sequence
        extra = 3;
        value = first & 0x07;
    } else {
        return 0;
    }

    for (int i = 1; i <= extra; ++i) {
        if (p[i] == 0 || (p[i] >> 6) != 0x2) {  // missing continuation byte
            return 0;
        }
        value = (value << 6) | (p[i] & 0x3f);
    }
    p += extra + 1;
    return value;
}

} // namespace

FTCache &FTCache::GetInstance() {
    static FTCache instance;  // destroyed at process exit
    return instance;
}

FTCache::FTCache() : fontColor{ 255, 255, 255 } {
    if (FT_Init_FreeType(&fontLibrary) != 0) {
        fontLibrary = nullptr;
        Util::Log(1, "FreeType: could not initialize the font library");
    }
}

FTCache::~FTCache() {
    if (currentFont != nullptr) {
        FT_Done_Face(currentFont);
        currentFont = nullptr;
    }
    if (fontLibrary != nullptr) {
        FT_Done_FreeType(fontLibrary);
        fontLibrary = nullptr;
    }
}

int FTCache::LoadFont(const char *path, int fontsize) {
    if (fontLibrary == nullptr) {
        return PG_ERR_CANNOT_INIT_FT;
    }
    // Path resolution is case-insensitive so that scripts can keep using the
    // name they know ("resource/rzysong.ttf" for a file stored as "rzysong.TTF").
    std::string resolved = Util::ResolvePath(path);
    if (resolved.empty()) {
        resolved = path;
    }

    FT_Face face = nullptr;
    if (FT_New_Face(fontLibrary, resolved.c_str(), 0, &face) != 0 || face == nullptr) {
        Util::Log(1, "FreeType: cannot load font '%s'", path);
        return PG_ERR_BAD_FILE;
    }
    if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(fontsize ? fontsize : 16)) != 0) {
        FT_Done_Face(face);
        Util::Log(1, "FreeType: cannot set a %d px size on '%s'", fontsize, path);
        return PG_ERR_UNKNOWN_FORMAT;
    }

    // FreeType keeps the face alive through the library, so the old one can go.
    if (currentFont != nullptr) {
        FT_Done_Face(currentFont);
    }
    currentFont = face;
    currFontName = resolved;
    fontSize = fontsize > 0 ? static_cast<size_t>(fontsize) : 16;
    return PG_ERR_OK;
}

void FTCache::SetFontSize(int fontsize) {
    if (currentFont == nullptr || fontsize <= 0) {
        return;
    }
    if (FT_Set_Pixel_Sizes(currentFont, 0, static_cast<FT_UInt>(fontsize)) == 0) {
        fontSize = static_cast<size_t>(fontsize);
    }
}

void FTCache::SetFontColor(unsigned char r, unsigned char g, unsigned char b) {
    fontColor[0] = r;
    fontColor[1] = g;
    fontColor[2] = b;
}

void FTCache::SetMaxWidth(int maxWidth) {
    maxBitmapWidth = static_cast<size_t>(std::max(maxWidth, 0));
}

void FTCache::PenNewLine(Pen &pen, size_t lineHeight, Bitmap &data) {
    pen.maxWidth = std::max(pen.maxWidth, pen.penX);
    pen.penY += lineHeight;
    pen.penX = 0;
    data.Resize(std::max(data.GetWidth(), static_cast<size_t>(FT_IMG_INIT_WIDTH)),
                pen.penY + lineHeight);
}

int FTCache::LoadTextBitmap(const char *utf8_string, Bitmap &data) {
    if (utf8_string == nullptr) {
        data.Resize(0, 0);
        return PG_ERR_OK;
    }
    if (currentFont == nullptr) {
        Util::Log(1, "FreeType: no font has been loaded");
        data.Resize(0, 0);
        return PG_ERR_UNKNOWN_FORMAT;
    }

    // ascent/descent are reported in 26.6 fixed point; the line box is
    // upperMargin + ascent + descent + lowerMargin tall so that nothing that
    // the font says belongs on this line gets clipped.
    const long ascent = std::max(1L, currentFont->size->metrics.ascender >> 6);
    const long descent = std::max(1L, -(currentFont->size->metrics.descender >> 6));
    const size_t lineHeight = FT_IMG_UPPER_MARGIN + static_cast<size_t>(ascent + descent)
                            + FT_IMG_LOWER_MARGIN;
    Pen pen;
    pen.penY = FT_IMG_UPPER_MARGIN;

    // Rasterizing a glyph writes into this scratch RGBA buffer first, which is
    // then pasted onto the canvas (see the header for why).
    std::vector<unsigned char> glyphRgba;

    data.Resize(FT_IMG_INIT_WIDTH, lineHeight);
    const unsigned char *p = reinterpret_cast<const unsigned char *>(utf8_string);
    while (*p != 0) {
        unsigned int ch = DecodeUtf8(p);
        if (ch == 0) {
            Util::Log(1, "FreeType: invalid UTF-8 in a text sprite");
            data.Resize(0, 0);
            return PG_ERR_UNKNOWN_FORMAT;
        }

        if (ch == '\n') {
            PenNewLine(pen, lineHeight, data);
            continue;
        }

        FT_UInt glyphIndex = FT_Get_Char_Index(currentFont, ch);
        if (FT_Load_Glyph(currentFont, glyphIndex, FT_LOAD_DEFAULT) != 0) {
            Util::Log(1, "FreeType: cannot load glyph U+%04X of '%s'", ch, currFontName.c_str());
            data.Resize(0, 0);
            return PG_ERR_UNKNOWN_FORMAT;
        }
        if (FT_Render_Glyph(currentFont->glyph, FT_RENDER_MODE_NORMAL) != 0) {
            Util::Log(1, "FreeType: cannot render glyph U+%04X", ch);
            data.Resize(0, 0);
            return PG_ERR_UNKNOWN_FORMAT;
        }

        FT_GlyphSlot slot = currentFont->glyph;
        const FT_Bitmap &bitmap = slot->bitmap;
        // The glyph's left bearing, and the row of the line's baseline.
        const long bearingX = slot->metrics.horiBearingX >> 6;
        const long bearingY = slot->metrics.horiBearingY >> 6;
        const long baseline = static_cast<long>(pen.penY) + ascent;
        long offsetX = static_cast<long>(pen.penX) + bearingX;
        long offsetY = baseline - bearingY;   // top row of the glyph box
        if (offsetX < 0) {
            offsetX = 0;
        }
        if (offsetY < 0) {
            offsetY = 0;  // keep the glyph inside the padded box
        }

        if (bitmap.width > 0 && bitmap.rows > 0) {
            // Auto-grow the canvas so a long string does not get clipped.
            size_t needed = static_cast<size_t>(offsetX) + bitmap.width;
            if (data.GetWidth() < needed) {
                data.Resize(std::max(data.GetWidth() * 2, needed), data.GetHeight());
            }

            glyphRgba.assign(static_cast<size_t>(bitmap.width) * bitmap.rows * 4, 0);
            for (unsigned row = 0; row < bitmap.rows; ++row) {
                const unsigned char *src = bitmap.buffer + static_cast<size_t>(row) * bitmap.pitch;
                unsigned char *dst = glyphRgba.data()
                                   + static_cast<size_t>(row) * bitmap.width * 4;
                for (unsigned col = 0; col < bitmap.width; ++col) {
                    dst[4 * col + 0] = fontColor[0];
                    dst[4 * col + 1] = fontColor[1];
                    dst[4 * col + 2] = fontColor[2];
                    dst[4 * col + 3] = src[col];
                }
            }
            data.Paste(static_cast<size_t>(offsetX), static_cast<size_t>(offsetY), bitmap.width,
                       bitmap.rows, reinterpret_cast<const char *>(glyphRgba.data()),
                       bitmap.width * 4);
        }

        // Advance by the font's own horizontal advance (26.6 fixed point).
        pen.penX += static_cast<size_t>(std::max<long>(slot->advance.x >> 6, 0));
        if (pen.penX >= maxBitmapWidth) {
            PenNewLine(pen, lineHeight, data);
        }
    }

    // Trim the canvas to the used extent.
    pen.maxWidth = std::max(pen.maxWidth, pen.penX);
    data.Resize(std::max<size_t>(pen.maxWidth, 1),
                pen.penY + static_cast<size_t>(ascent + descent) + FT_IMG_LOWER_MARGIN);
    return PG_ERR_OK;
}

} /* namespace PGSS */
