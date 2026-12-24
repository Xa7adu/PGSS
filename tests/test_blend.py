"""Do the three blend modes blend the way the engine says they do?

PG_SPRITE_BLEND picks one of PG_BLEND_REGULAR, PG_BLEND_ADD and
PG_BLEND_SUBTRACT, and the engine builds one pipeline per mode per pipeline
family - six pipelines in total, because a shader cannot read the pixel that is
already in the frame buffer, so subtract in particular only exists as fixed
function blend state.  A test cannot tell those three apart by looking for
"something appeared": it has to compare numbers, and for that both the backdrop
and the sprite drawn over it have to be known exactly.  Hence the uniform
fixtures from tools/make_fixture.py (a uniform texture is also immune to however
the engine samples it - every texel is the same one).

Three sprites of the same picture and the same opacity are drawn side by side on
top of one backdrop, one per blend mode.  The frame buffer is sRGB, so the blend
happens in linear light and the expected colour is computed here the same way:
decode both colours, apply the mode, clamp, encode back.

    ./build/Project1 --screenshot /tmp/b.png tests/test_blend.py
    python3 tools/pngstats.py /tmp/b.png --pixel 116:180,148:180,180:180

The run prints the colour each of those three pixels must have; comparing them is
the whole test.  Expect them to agree to within one unit in a channel: the
expected colour is a linear value rounded into bytes by this script and by the
hardware in turn, and a value sitting right between two bytes lets the two
roundings land on opposite sides.  The alpha of those pixels is the opacity times
255 (the pipeline writes the alpha of the sprite over the frame buffer unchanged,
so what is behind it does not add to it), and the pixel of the bare backdrop next
to the three sprites has to be the backdrop colour itself - the frame buffer and
the textures are both sRGB, so a sprite drawn unchanged has to reappear as
exactly the bytes it was loaded from.  The three sprites are 32x32 window pixels
of one colour over a backdrop of another, so it does not matter where exactly
they landed as long as the printed pixel is inside the printed box.

Environment knobs:
    PGSS_TEST_FRAMES   frames to run (default 3)
    PGSS_TEST_OPACITY  opacity of the three sprites (default 0.5)
"""

import os

import PGSS
from src.PGSSLinker import BLEND_ADD, BLEND_REGULAR, BLEND_SUBTRACT, Display, Sprite2D

FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "3"))
OPACITY = float(os.environ.get("PGSS_TEST_OPACITY", "0.5"))

BACKDROP_FILE = "tests/assets/flat.png"     # every texel #285a8c, opaque
SPRITE_FILE = "tests/assets/tint.png"       # every texel #c83c1e, opaque
BACKDROP_RGB = (40, 90, 140)
SPRITE_RGB = (200, 60, 30)

BACKDROP_X, BACKDROP_Y = 100, 100
CELL = 32                                   # 16 texels at zoom 2
BACKDROP_ZOOM = 6.0                         # 96x96 window pixels of the backdrop

_backdrop = None                            # sprites die with their Python wrapper
_sprites = []


def _linear(byte):
    """One channel of an sRGB byte, as the frame buffer keeps it (0.0 .. 1.0)."""
    c = byte / 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def _srgb(value):
    """The byte an 8 bit sRGB frame buffer stores a linear channel as."""
    v = min(1.0, max(0.0, value))
    s = 12.92 * v if v <= 0.0031308 else 1.055 * v ** (1.0 / 2.4) - 0.055
    return int(round(s * 255.0))


def _expected(backdrop, sprite, opacity, mode):
    """The colour one pixel of a sprite has over the backdrop in one blend mode.

    The engine writes the texel colour unchanged and lets the pipeline combine it
    with what is already there: regular is src*a + dst*(1-a), add is src*a + dst
    and subtract is dst - src*a, all clamped to the frame buffer's range and all
    done on linear values because the colour attachment is sRGB.
    """
    src = [_linear(c) * opacity for c in sprite]
    dst = [_linear(c) for c in backdrop]
    if mode == "regular":
        mixed = [s + d * (1.0 - opacity) for s, d in zip(src, dst)]
    elif mode == "add":
        mixed = [s + d for s, d in zip(src, dst)]
    else:
        mixed = [d - s for s, d in zip(src, dst)]
    return tuple(_srgb(v) for v in mixed)


def _cell(index):
    """Window position of the index-th blend sprite, left to right."""
    return BACKDROP_X + index * CELL, BACKDROP_Y + int(BACKDROP_ZOOM * 16) - CELL


def main():
    """One frame of the test: build the scene once, then run to the frame limit."""
    global _backdrop, _sprites
    if _backdrop is None:
        Display.Brightness = 1.0
        _backdrop = Sprite2D(bitmap=BACKDROP_FILE, x=BACKDROP_X, y=BACKDROP_Y,
                             z=0.0, zoom=BACKDROP_ZOOM)
        _backdrop.Opacity = 1.0
        modes = (("regular", BLEND_REGULAR), ("add", BLEND_ADD), ("subtract", BLEND_SUBTRACT))
        for index, (name, blend) in enumerate(modes):
            x, y = _cell(index)
            sprite = Sprite2D(bitmap=SPRITE_FILE, x=x, y=y, z=1.0 + index, zoom=2.0)
            sprite.Opacity = OPACITY
            sprite.Blend = blend
            _sprites.append((name, sprite))

        print("blend test: backdrop %s at (%d, %d) drawn %dx%d, three %s sprites "
              "at opacity %.2f" % (BACKDROP_FILE, BACKDROP_X, BACKDROP_Y,
                                   int(16 * BACKDROP_ZOOM), int(16 * BACKDROP_ZOOM),
                                   SPRITE_FILE, OPACITY))
        print("  backdrop colour #%02x%02x%02x, sprite colour #%02x%02x%02x"
              % (BACKDROP_RGB + SPRITE_RGB))
        sample = []
        for index, (name, sprite) in enumerate(_sprites):
            x, y = _cell(index)
            centre = (x + CELL // 2, y + CELL // 2)
            want = _expected(BACKDROP_RGB, SPRITE_RGB, OPACITY, name)
            print("  %-9s sprite covers %d %d %d %d, pixel %d:%d must be "
                  "#%02x%02x%02x alpha %d"
                  % (name, x, y, x + CELL, y + CELL, centre[0], centre[1],
                     want[0], want[1], want[2], int(round(OPACITY * 255))))
            sample.append("%d:%d" % centre)
        print("  read them with:")
        print("    python3 tools/pngstats.py /tmp/b.png --pixel %s" % ",".join(sample))
    if Display.Frame >= FRAMES:
        Display.Quit(0)      # the engine writes the screenshot of the last frame
    return 0
