#!/usr/bin/env python3
"""Write the small PNG fixtures the engine's tests need.

The renderer is checked by comparing what a test drew with what the same numbers
say it should have drawn, and for that the colours going in have to be known
exactly.  The game's own resource/2.png is a good picture to look at - 14
colours, half of it transparent - but it is not a colour a test can predict with,
so these fixtures exist instead:

    tests/assets/flat.png   16x16, every texel the same opaque blue-grey
    tests/assets/tint.png   16x16, every texel the same opaque orange-red
    tests/assets/solid.png  16x16, every texel the same opaque white
    tests/assets/quads.png  16x16, four 8x8 quadrants, one colour per quadrant

A uniform texture is also the tidiest thing to sample: however the engine filters
it, the answer is the same texel, so a mismatch can only be the maths.  A texture
of four colours in four places is the tidiest way to ask *which part* of a texture
was drawn, which is a question a uniform picture cannot see the answer to.

Run it from the repository root to (re)create every file:

    python3 tools/make_fixture.py
"""

import os
import struct
import sys
import zlib

# (name, (red, green, blue)): the alpha of a fixture texel is always 255.
FIXTURES = {
    "tests/assets/flat.png": (40, 90, 140),
    "tests/assets/tint.png": (200, 60, 30),
    # White is the colour no fixture of mine has, which is what makes it the one
    # to paint an occluder with: in a scene built out of the others, a pixel that
    # came out white can only have come from the occluder.
    "tests/assets/solid.png": (255, 255, 255),
}

SIZE = 16

# A uniform texture says nothing about *which part* of a texture was drawn: the
# same colour comes back whichever quarter of it was used.  quads.png is the same
# 16x16 size split into four 8x8 quadrants, one colour per quadrant, so a source
# rectangle can be graded by the colour that lands on the window.  Two of the
# four are the colours of the uniform fixtures above, which means a test that
# samples one of those corners can name flat.png or tint.png instead of writing a
# hex number that might drift from the file it is meant to be matching.
QUADS = "tests/assets/quads.png"
QUADRANTS = [
    ("top left", (40, 90, 140)),      # flat.png's colour
    ("top right", (200, 60, 30)),     # tint.png's colour
    ("bottom left", (20, 200, 60)),
    ("bottom right", (240, 240, 40)),
]


def write_png(path, width, height, pixels):
    """Write RGBA `pixels` (row major, one bytearray per row) as an 8 bit PNG."""
    raw = b"".join(b"\0" + bytes(row) for row in pixels)      # filter type 0 per row
    chunks = [
        (b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)),
        (b"IDAT", zlib.compress(raw, 9)),
        (b"IEND", b""),
    ]
    out = bytearray(b"\x89PNG\r\n\x1a\n")
    for kind, payload in chunks:
        out += struct.pack(">I", len(payload)) + kind + payload
        out += struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)
    with open(path, "wb") as handle:
        handle.write(out)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(here)
    for name, (r, g, b) in sorted(FIXTURES.items()):
        path = os.path.join(root, name)
        row = bytes([r, g, b, 255]) * SIZE
        write_png(path, SIZE, SIZE, [row] * SIZE)
        print("wrote %s (%dx%d, every texel #%02x%02x%02x ff)" % (path, SIZE, SIZE, r, g, b))

    # Four quadrants, each its own colour: which half was sampled is then visible.
    half = SIZE // 2
    rows = []
    for y in range(SIZE):
        row = bytearray()
        for x in range(SIZE):
            colour = QUADRANTS[(0 if y < half else 2) + (0 if x < half else 1)][1]
            row += bytes(colour) + b"\xff"
        rows.append(row)
    path = os.path.join(root, QUADS)
    write_png(path, SIZE, SIZE, rows)
    print("wrote %s (%dx%d, four %dx%d quadrants: %s)"
          % (path, SIZE, SIZE, half, half,
             ", ".join("%s #%02x%02x%02x" % (name, colour[0], colour[1], colour[2])
                       for name, colour in QUADRANTS)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
