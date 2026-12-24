/*
 * FTCache.hpp
 *
 *  Created on: 2017/2/10
 *      Author: AClarkson
 *
 *  Rasterizes UTF-8 text into a Bitmap with FreeType, so that the Vulkan
 *  layer can upload it as an ordinary texture (Sprite2D with IsText = 1).
 *
 *  Rewritten for the Linux build:
 *    - FT_Library / FT_Face are already pointer typedefs; the old code wrapped
 *      them in unique_ptr<FT_Library> and allocated a pointer-to-a-pointer,
 *      which is now replaced by plain handles with explicit cleanup.
 *    - the current font name is stored as std::string (the old const char*
 *      aliased a caller-owned buffer).
 *    - glyph advance now uses the font's horizontal advance instead of
 *      "driftX + bitmap.width", which gave proportional fonts the wrong
 *      spacing.
 *    - glyphs are pasted as RGBA (RGB = font color, A = coverage); the old
 *      code filled the R/G/B channels of the whole glyph box, which bled the
 *      color of a later glyph over the anti-aliased edge of an earlier one,
 *      and wrote fontColor[0] into the blue channel.
 */

#ifndef SRC_FTCACHE_H_
#define SRC_FTCACHE_H_

#include <ft2build.h>
#include FT_FREETYPE_H
#include <string>
#include "Bitmap.hpp"
#include "PGSSEnums.h"

namespace PGSS {

// Pen position while laying out a string (text space, top-left origin).
struct Pen {
	size_t penX = 0;
	size_t penY = 0;
	size_t maxWidth = 0;
};

class FTCache {
public:
	FTCache(FTCache const&) = delete;
	void operator=(FTCache const&) = delete;

	static FTCache &GetInstance();

	// Loads a TrueType/OpenType font and makes it the active one.
	int LoadFont(const char *path, int fontsize);
	void SetFontSize(int fontsize);
	void SetFontColor(unsigned char r, unsigned char g, unsigned char b);
	// Soft limit for one text line; a line longer than this is wrapped.
	void SetMaxWidth(int maxWidth);

	/* What the active font is ("" until one has been loaded) and how large it
	 * is: the scripts read them through PG_GRAPHICS_FONT / PG_GRAPHICS_FONT_SIZE. */
	const std::string &GetCurrentFontName() const { return currFontName; }
	int GetFontSize() const { return static_cast<int>(fontSize); }

	/*
	 * Renders a UTF-8 string (LF starts a new line) into data.
	 * Returns PG_ERR_OK, or an error id if the string or the font is unusable.
	 */
	int LoadTextBitmap(const char *utf8_string, Bitmap &data);

private:
	FTCache();
	~FTCache();

	// Advances the pen by one blank glyph and wraps the line if needed.
	void PenNewLine(Pen &pen, size_t lineHeight, Bitmap &data);

	FT_Library fontLibrary = nullptr;
	FT_Face currentFont = nullptr;
	std::string currFontName;
	size_t fontSize = 16;
	unsigned char fontColor[3];
	size_t maxBitmapWidth = PG_WINDOW_WIDTH;
};

} /* namespace PGSS */

#endif /* SRC_FTCACHE_H_ */
