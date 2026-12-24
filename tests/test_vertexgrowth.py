"""Does a scene bigger than the first vertex buffer still get drawn whole?

Every sprite bakes its own four corners into the engine's vertex buffer, so a
frame of N sprites needs 4N vertices, and the buffer for a frame slot starts at
64 sprites (VKGraphics::createBuffers in src/VKGraphics.cpp).  A scene that
wants more than that has to make the buffer bigger while the run is going on,
which is a path a run of a dozen sprites never takes, and it has two ways to go
wrong:

  * the new buffer is made and the old one handed over while the old mapping is
    still held - vkFreeMemory does not accept memory somebody is still looking
    at (VUID-vkFreeMemory-mapCount-02432), and the validation layer says so;
  * the new buffer comes up one sprite short - the growth is measured in vertices
    but the buffer is sized in groups of four - and the copy loop at the end of
    uploadVertices() then refuses the last sprites of the frame, which vanish
    from the picture without a word being said about it.

The second kind of failure is the quiet one: nothing is logged, no validation
message appears, the run looks healthy, and only the picture is missing a row of
sprites.  So this test lays out more sprites than the first buffer holds and
then compares the whole grid against a picture of what it should look like, made
by the test itself rather than by the engine, so an omitted sprite shows up as
mismatched pixels instead of as an opinion.

130 sprites of tests/assets/flat.png - one uniform colour, 16x16 texels - sit in
a grid of 13 columns and 10 rows, 24 window pixels apart, and each gets a z a
little above the previous one's so that the drawing order is the counting order.
The grid box is 304 x 232 pixels, and the reference written next to the
screenshot says: black everywhere, one 16x16 block of that colour where each
sprite is.  A screenshot that shows all 130 sprites matches it texel for texel;
one that stopped at 64 differs in the 66 blocks that never arrived.

    ./build/Project1 --screenshot /tmp/vg.png tests/test_vertexgrowth.py
    python3 tools/pngstats.py /tmp/vg.png --texel-map /tmp/pgss_growth_reference.png \
        --box 40 40 344 272

Run for five frames, which is also enough for both frame slots to have to grow:
the buffer belongs to a frame slot, so slot 0 grows on the first frame and slot 1
on the second, and a fix that only worked for the slot that happened to grow
first would still leave half the run broken.

Environment knobs:
    PGSS_TEST_FRAMES   frames to run (default 5)
    PGSS_TEST_SPRITES  sprites to place (default 130)
"""

import os

from src.PGSSLinker import Display, Sprite2D
from tools.pngstats import read_png

FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "5"))
SPRITES = int(os.environ.get("PGSS_TEST_SPRITES", "130"))

FIRST_BUFFER = 64                # the sprite capacity of the buffer made in createBuffers()
COLS = 13
ROWS = 10
STEP = 24                        # window pixels between sprite origins
ORIGIN_X, ORIGIN_Y = 40, 40      # top left of the grid, kept clear of the window edges

BITMAP = "tests/assets/flat.png"          # 16x16 texels, one colour, fully opaque
REFERENCE = "/tmp/pgss_growth_reference.png"

_results = []
_state = {"frame": 0, "sprites": []}


def expect(label, got, want, at_least=False):
    """One line in the shape tools/checktests.py grades."""
    ok = (got >= want) if at_least else (got == want)
    print("%-52s got %-10s must be %s%s  [%s]"
          % (label, got, "at least " if at_least else "", want, "ok" if ok else "FAIL"))
    _results.append(ok)


def write_png(path, width, height, rows):
    """Write RGBA scanlines out as an 8 bit PNG using nothing but zlib and struct."""
    import struct
    import zlib

    def chunk(kind, payload):
        body = kind + payload
        return (struct.pack(">I", len(payload)) + body
                + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF))

    raw = b"".join(b"\x00" + bytes(r) for r in rows)
    with open(path, "wb") as handle:
        handle.write(b"\x89PNG\r\n\x1a\n")
        handle.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)))
        handle.write(chunk(b"IDAT", zlib.compress(raw, 6)))
        handle.write(chunk(b"IEND", b""))


def sprite_origin(index):
    """The top left corner of sprite `index`, in window pixels."""
    return (ORIGIN_X + (index % COLS) * STEP, ORIGIN_Y + (index // COLS) * STEP)


def grid_box():
    """The rectangle the grid covers, in window pixels.

    It is measured from the last sprite that is actually placed, so a smaller
    PGSS_TEST_SPRITES gives a smaller box and the reference stays the same size
    as the picture it is compared against.
    """
    last_x, last_y = sprite_origin(SPRITES - 1)
    return (ORIGIN_X, ORIGIN_Y, last_x + 16, last_y + 16)


def build_reference(colour):
    """A picture of the grid as it has to look: black field, one block per sprite."""
    x0, y0, x1, y1 = grid_box()
    blank = bytearray(b"\x00\x00\x00\xff")
    rows = []
    for _ in range(y1 - y0):
        rows.append(bytearray(blank * (x1 - x0)))
    for index in range(SPRITES):
        sx, sy = sprite_origin(index)
        for j in range(16):
            row = rows[sy - y0 + j]
            for i in range(16):
                off = (sx - x0 + i) * 4
                row[off:off + 4] = colour
    write_png(REFERENCE, x1 - x0, y1 - y0, rows)
    return len(rows[0]) // 4, len(rows)


def build_scene():
    Display.Brightness = 1.0
    sprites = []
    for index in range(SPRITES):
        x, y = sprite_origin(index)
        sprite = Sprite2D(bitmap=BITMAP, x=float(x), y=float(y),
                          z=0.001 * index, zoom=1.0)
        sprite.Opacity = 1.0
        sprite.Brightshift = 0.0
        sprite.Hue = 0.0
        sprites.append(sprite)
    return sprites


def main():
    """Build the grid on the first frame, hold it up, then report and leave.

    The engine calls main() once per frame; the sprites are left in place for
    every frame on purpose, because it is the *second* frame that makes the other
    frame slot grow, and the picture that gets screenshotted is the last one.
    """
    if not _state["sprites"]:
        Display.Brightness = 1.0
        width, height, rows = read_png(BITMAP)
        colour = bytes(rows[height // 2][(width // 2) * 4:(width // 2) * 4 + 4])
        _state["colour"] = colour
        _state["sprites"] = build_scene()
        ref_w, ref_h = build_reference(bytearray(colour))
        x0, y0, x1, y1 = grid_box()
        print("vertex growth test: %d sprites of %s, %d x %d texels each"
              % (SPRITES, BITMAP, width, height))
        print("  the first vertex buffer holds %d sprites, so %d more than that have"
              " to be added while the run is going on"
              % (FIRST_BUFFER, max(0, SPRITES - FIRST_BUFFER)))
        print("  grid box in window pixels: %d %d %d %d on an %dx%d window"
              % (x0, y0, x1, y1, Display.Width, Display.Height))
        if x1 > Display.Width or y1 > Display.Height:
            print("  WARNING: the grid is wider or taller than the window; the "
                  "reference has to be clipped too")
        print("  reference picture written for you: %s (%dx%d pixels)" % (REFERENCE, ref_w, ref_h))
        print("  the whole grid has to be there, texel for texel:")
        print("    python3 tools/pngstats.py /tmp/vg.png --texel-map %s --box %d %d %d %d"
              % (REFERENCE, x0, y0, x1, y1))
        print("  a background pixel between sprites must be #000000")
        gap_x, gap_y = sprite_origin(COLS)
        print("  pixel %d:%d must be #000000" % (gap_x + 20, gap_y + 8))

    _state["frame"] += 1
    if _state["frame"] < FRAMES:
        return 0

    sprites = _state["sprites"]
    x0, y0, x1, y1 = grid_box()
    print("growth finished: %d script frames, %d drawn by the engine"
          % (_state["frame"], int(Display.Frame)))
    expect("sprites placed in the grid", len(sprites), SPRITES)
    expect("the grid is bigger than the first vertex buffer", len(sprites),
           FIRST_BUFFER + 1, at_least=True)
    expect("frames drawn, so both frame slots grew", int(Display.Frame), 2, at_least=True)
    expect("the last sprite of the grid is 16 texels wide", sprites[-1].TexWidth, 16)
    expect("the last sprite is 16 window pixels wide", sprites[-1].Width, 16.0)
    expect("the first sprite is still 16 window pixels wide", sprites[0].Width, 16.0)
    last_x, last_y = sprite_origin(SPRITES - 1)
    print("  pixel %d:%d must be %s"
          % (last_x + 8, last_y + 8,
             "#%02x%02x%02x" % (_state["colour"][0], _state["colour"][1], _state["colour"][2])))
    middle = sprite_origin(SPRITES // 2)
    print("  pixel %d:%d must be %s"
          % (middle[0] + 8, middle[1] + 8,
             "#%02x%02x%02x" % (_state["colour"][0], _state["colour"][1], _state["colour"][2])))
    print("  the grid covers %d %d %d %d" % (x0, y0, x1, y1))

    failed = sum(1 for r in _results if not r)
    print("growth: %d checks, %d failed" % (len(_results), failed))
    Display.Quit(1 if failed else 0)
    return 0
