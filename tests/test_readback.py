"""Are the pixels of a screenshot the pixels that were drawn?

The swapchain uses a pixel format the driver offers, and on X11 that is usually
B8G8R8A8: eight bits per channel, but red and blue the other way round from what
a PNG file - and the engine's own textures - use.  A screenshot is read out of a
buffer copy of that image, so a writer that assumes R8G8B8A8 would exchange red
and blue in every picture it saves, and a projection that flipped the y axis
would save the frame upside down.  Both are invisible when a test only asks
"did something appear", so this test pins the exact texels down.

The test draws one sprite at zoom 1.0, which puts exactly one texture texel in
exactly one window pixel: the 127x240 picture then has to reappear in the
screenshot as its own 127x240 colours, one for one.

    ./build/Project1 --screenshot /tmp/rb.png tests/test_readback.py
    python3 tools/pngstats.py /tmp/rb.png --texel-map resource/2.png --box 100 100 227 340

The compare command reports how many of the bitmap's opaque texels match exactly
and how many look like one of the mistakes it can recognise: red and blue
exchanged, the picture mirrored top to bottom, or mirrored left to right.  A
clean run reports every opaque texel matching and none of the others.  (Texels
that are not fully opaque are skipped and counted separately: what they blend to
depends on what was drawn behind them, not on the bitmap alone.  In
resource/2.png 11518 of the 30480 texels are fully opaque.)  The box the sprite
covers is printed by the run; the sprite is placed away from the window edges on
purpose so that a cropped or offset copy shows up as a mismatch instead of
falling off the image.

Environment knobs:
    PGSS_TEST_FRAMES   frames to run (default 3)
    PGSS_TEST_BOX      "x y" top left corner of the sprite (default 100 100)
"""

import os

import PGSS
from src.PGSSLinker import Display, Sprite2D

FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "3"))
_x_str, _y_str = os.environ.get("PGSS_TEST_BOX", "100 100").split()
BOX_X, BOX_Y = int(_x_str), int(_y_str)

BITMAP = "resource/2.png"          # 127x240, 53 colours, red/blue exchange would change it

_sprite = None                     # a sprite dies with its Python wrapper


def main():
    """One frame of the test: build the scene once, then run to the frame limit."""
    global _sprite
    if _sprite is None:
        Display.Brightness = 1.0
        _sprite = Sprite2D(bitmap=BITMAP, x=BOX_X, y=BOX_Y, z=0.0, zoom=1.0)
        _sprite.Opacity = 1.0
        _sprite.Hue = 0.0
        _sprite.Brightshift = 0.0
        w, h = _sprite.Width, _sprite.Height
        print("readback test: window %dx%d, sprite %dx%d texels drawn %dx%d at (%d, %d)"
              % (Display.Width, Display.Height, _sprite.TexWidth, _sprite.TexHeight,
                 w, h, BOX_X, BOX_Y))
        print("  the sprite covers the box %d %d %d %d;" % (BOX_X, BOX_Y, BOX_X + w, BOX_Y + h))
        if BOX_X + w > Display.Width or BOX_Y + h > Display.Height:
            print("  WARNING: that is outside the %dx%d window; run with a larger "
                  "window or PGSS_TEST_BOX" % (Display.Width, Display.Height))
        print("  the screenshot must hold the bitmap texel for texel:")
        print("    python3 tools/pngstats.py /tmp/rb.png --texel-map %s "
              "--box %d %d %d %d" % (BITMAP, BOX_X, BOX_Y, BOX_X + w, BOX_Y + h))
    if Display.Frame >= FRAMES:
        Display.Quit(0)      # the engine writes the screenshot of the last frame
    return 0
