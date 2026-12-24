"""Text drawn with FreeType: the font device and text sprites.

`Display.SetFont(name, size)` loads a TrueType font through FreeType (the engine
resolves the name case insensitively, so "resource/FreeSans.ttf" finds
resource/freesans.ttf).  A sprite whose `Text` is set is rasterised with that font
into a texture, which is why the reported texture size *is* the measured font
output: it has to grow with the requested point size, and the picture written by
the engine has to show ink where the text is.

Run it once per size and compare the reported texture and the picture:

    PGSS_TEST_FONT_SIZE=16 ./build/Project1 --screenshot /tmp/f16.png --screenshot-frame 2 tests/test_font.py
    PGSS_TEST_FONT_SIZE=48 ./build/Project1 --screenshot /tmp/f48.png --screenshot-frame 2 tests/test_font.py
    python3 tools/pngstats.py /tmp/f48.png

The run prints the box its own text covers and the exact --cell-box command that
reads it, so the picture can be compared with the reported texture size.
`python3 tools/checktests.py font` runs both of those sizes: the engine has to
report the size it was given, the text sprite's texture has to grow with it, and
the cells over the printed box have to hold ink rather than stay pure black.

The default text contains "É" (in "CAFÉ") on purpose: the font is a Latin one with
no ideographs in it, and rendering a non-ASCII character proves that the UTF-8
text survives from the script through the engine into FreeType.

Environment knobs:
    PGSS_TEST_TEXT       what to draw        (default "HELLO CAFÉ 888! DÉJÀ VU TYPOGRAPHY")
    PGSS_TEST_FONT_SIZE  point size          (default 32)
    PGSS_TEST_FRAMES     frames to run       (default 4)
"""

import os

import PGSS
from src.PGSSLinker import Display, Sprite2D

TEXT = os.environ.get("PGSS_TEST_TEXT", "HELLO CAFÉ 888! DÉJÀ VU TYPOGRAPHY")
SIZE = int(os.environ.get("PGSS_TEST_FONT_SIZE", "32"))
FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "4"))

_LABEL = None
_BACKDROP = None      # kept alive: a sprite dies with its Python wrapper


def main():
    """Draw the same string twice: once with the font at this size, once as a
    plain picture, so the screenshot separates text from the rest of the scene."""
    global _LABEL, _BACKDROP
    if _LABEL is None:
        Display.Title = "font test, %d points" % SIZE
        if not Display.Font:
            Display.SetFont("resource/freesans.ttf", SIZE)
        else:
            Display.FontSize = SIZE

        _LABEL = Sprite2D(text=TEXT, x=8, y=8, zoom=1.0)
        # A picture sprite underneath, to show that a text sprite is not just a
        # bitmap that happens to be lying around.  It has to be kept in a global:
        # a sprite is deleted when its Python wrapper is collected, so a local
        # here would take the sprite out of the scene when main() returned.
        global _BACKDROP
        _BACKDROP = Sprite2D(bitmap="resource/2.png", x=8, y=SIZE + 24, zoom=4.0)
        backdrop = _BACKDROP

        print("font file   : %s" % Display.Font)
        print("font size   : %d (reported by the engine: %d)" % (SIZE, Display.FontSize))
        print("text        : %r" % (TEXT,))
        print("text sprite : handle %d, IsText=%s, rasterised to %dx%d texels"
              % (_LABEL.handle, _LABEL.IsText, _LABEL.TexWidth, _LABEL.TexHeight))
        print("picture     : handle %d, %dx%d texels drawn at %dx%d px"
              % (backdrop.handle, backdrop.TexWidth, backdrop.TexHeight,
                 backdrop.Width, backdrop.Height))
        print("window      : %dx%d, frame %d" % (Display.Width, Display.Height, Display.Frame))

    if Display.Frame >= FRAMES:
        x0, y0 = int(_LABEL.X), int(_LABEL.Y)
        x1, y1 = x0 + int(_LABEL.Width), y0 + int(_LABEL.Height)
        print("  the text covers the box %d %d %d %d; the cells inside it have to hold "
              "ink, and a cell whose dominant colour is \"-\" is a cell that is pure "
              "black" % (x0, y0, x1, y1))
        print("    python3 tools/pngstats.py /tmp/f%d.png --grid 8x6 --cell-box %d %d %d %d"
              % (SIZE, x0, y0, x1, y1))
        Display.Quit(0)
    return 0
