"""Can a sprite show only part of its picture, and does it remember what it was told?

OX / OY / OW / OH are the source rectangle inside the texture, in texels, and they
are what makes a sprite sheet usable: one 64x64 picture can hold twelve
animations, and each frame of each one is a different rectangle in the same
texture.  The ids come down from PGSS 1.1, so they have to answer the way a script
expects, and four parts of that question are worth pinning down because each one
breaks in a different way:

  * nobody should have to name every side.  `sprite.OX = 32` on a 64 wide picture
    means "the rest of that row", not "one column of texels", and `sprite.OH = 8`
    means "eight rows from the top", not "the whole picture, moved".  So a side a
    script never wrote is not a zero the engine has to remember: it is "the texture
    decides", and the engine fills it in from the texture that is loaded *now*;
  * what a script reads back has to be what is being drawn.  A sprite told
    `SetSourceRect(12, 12, 999, 999)` on a 16x16 picture draws a 4x4 corner of it
    and answers `OW` with 4, the clamped truth, rather than with the 999 that was
    written and means nothing once it left the sprite;
  * writing 0 gives a side back to the texture, which is how a script that put a
    rectangle on a sprite takes it off again without having to know the size of the
    picture it was put on;
  * a request is remembered, not the clamped version of it.  A sprite told "100
    texels from the left" of a 16 texel wide picture shows its last column, and the
    *next* picture it is given - if it is wider - gets 100 measured against the new
    width, instead of being stuck with the 15 the narrow one could spare.

tests/assets/quads.png is 16x16 texels in four 8x8 quadrants of four different
colours - flat.png's colour top left, tint.png's top right, green bottom left,
yellow bottom right - so the colour that reaches the window says exactly which part
of the texture was used.  A uniform picture cannot answer that question at all:
every part of it is the same colour, so a source rectangle that was ignored looks
exactly like one that was obeyed.  Everything here is drawn at zoom 1, 4 or 8 on
whole window pixels, so a texel is 1, 4 or 8 whole window pixels wide and every
sample lands in the middle of a texel, never on a boundary.

    ./build/Project1 --max-frames 6 --screenshot /tmp/sr.png tests/test_sourcerect.py
    python3 tools/pngstats.py /tmp/sr.png --pixel 32:32,64:32,32:64,64:64

The whole picture, 16x16 texels at zoom 4, covers window pixels 16..80 and each of
its quadrants is 32 window pixels wide, so those four samples - one in the middle
of each quadrant - have to come back as the four quadrant colours.  The got/must
lines the run prints are its own read back answers, which tools/checktests.py
grades; the pixel lines are checked against the screenshot by the same script.
"""

from src.PGSSLinker import Display, Sprite2D

QUADS = "tests/assets/quads.png"     # 16x16 texels, four 8x8 quadrants
FLAT = "tests/assets/flat.png"       # the colour of its top left quadrant
TINT = "tests/assets/tint.png"       # the colour of its top right quadrant
GREEN = "#14c83c"                    # its bottom left quadrant
YELLOW = "#f0f028"                   # its bottom right quadrant
BIG = "resource/2.png"               # 127x240: a picture wider than the first one

GRID_X, GRID_Y = 16, 16              # top left of the first row of sprites
ROW2_Y = 112                         # top of the second row, below the 64 tall first

_results = []
_state = {"frame": 0, "scene": None}


def expect(label, got, want, at_least=False):
    """One line in the shape tools/checktests.py grades.

    One value per line: a tuple prints as "(4, 4)", and the space in it is
    something the expectation pattern in tools/checktests.py cannot hold.
    """
    ok = (got >= want) if at_least else (got == want)
    print("%-52s got %-10s must be %s%s  [%s]"
          % (label, got, "at least " if at_least else "", want, "ok" if ok else "FAIL"))
    _results.append(ok)


class Scene:
    """Sprites that ask one question each, spaced far enough apart to never touch.

    Nothing in the second row is sampled by colour, because those sprites are the
    ones whose *pictures* get swapped on the second frame; what they have to prove
    is what they answer about themselves afterwards.
    """

    def __init__(self):
        Display.Brightness = 1.0

        # Whole picture: 16x16 texels at zoom 4 = 64x64 window pixels, 32 of them
        # to a quadrant, so a sample in each quadrant names its colour.
        self.whole = Sprite2D(bitmap=QUADS, x=float(GRID_X), y=float(GRID_Y), zoom=4.0)

        # OX on its own: from column 8 to the right edge, so 8x16 texels drawn
        # 32x64 window pixels - the right half of every row, tint above and yellow
        # below because those are the colours on the right hand side.
        self.right = Sprite2D(bitmap=QUADS, x=96.0, y=float(GRID_Y), zoom=4.0)
        self.right.OX = 8

        # OH on its own: eight rows from the top, so 16x8 texels drawn 64x32 - the
        # top half of every row, flat on the left and tint on the right.
        self.top = Sprite2D(bitmap=QUADS, x=144.0, y=float(GRID_Y), zoom=4.0)
        self.top.OH = 8

        # A rectangle named exactly: 4x4 texels from (8, 8) is the yellow quadrant,
        # blown up 8x to 32 window pixels.
        self.corner = Sprite2D(bitmap=QUADS, x=224.0, y=float(GRID_Y), zoom=8.0)
        self.corner.SetSourceRect(8, 8, 4, 4)

        # A rectangle far bigger than the picture, starting at (12, 12): 4 texels
        # left in each direction, so 4x4 texels drawn 16x16 window pixels, and the
        # 999s have to come back clamped to 4s when they are read.
        self.tooBig = Sprite2D(bitmap=QUADS, x=272.0, y=float(GRID_Y), zoom=4.0)
        self.tooBig.SetSourceRect(12, 12, 999, 999)

        # Asked for 8 texels from the left on the first frame, told "never mind" on
        # the second by writing 0.  While its rectangle was on it was 32 window
        # pixels wide, so the sample at its top right quadrant - 48 pixels in,
        # where the right half of the picture would not have reached - is what says
        # the whole width came back.
        self.reset = Sprite2D(bitmap=QUADS, x=304.0, y=float(GRID_Y), zoom=4.0)
        self.reset.OX = 8

        # 100 texels from the left of a 16 texel wide picture is past its right
        # edge; on the second frame this sprite gets a 127 texel wide picture, and
        # 100 measured against 127 is not the same answer as 100 measured against
        # 16 would have been if the engine had kept the clamp instead of the ask.
        # It is drawn 108 x 960 window pixels from the swap frame on, and nothing
        # samples its colours: resource/2.png is not a fixture.
        self.grown = Sprite2D(bitmap=QUADS, x=16.0, y=float(ROW2_Y), zoom=4.0)
        self.grown.OX = 100

        # A 4x4 frame asked for *before* the picture under it was changed: a new
        # picture is a new texture, not a new instruction, so the frame asked for
        # has to survive it.  4x4 texels at zoom 1 is 4x4 window pixels.
        self.kept = Sprite2D(bitmap=QUADS, x=40.0, y=float(ROW2_Y), zoom=1.0)
        self.kept.SetSourceRect(8, 8, 4, 4)

        self.sprites = [self.whole, self.right, self.top, self.corner, self.tooBig,
                        self.reset, self.grown, self.kept]

    def swap(self):
        """Change two sprites' pictures and undo one rectangle, once, on frame 2."""
        self.grown.Bitmap = BIG      # 127x240: wider and taller than the first
        self.reset.OX = 0            # "I did not mean that": the texture decides
        self.kept.Bitmap = BIG


def describe(s):
    """The plan, printed on the first frame: where everything goes and what to look
    at.  The lines that carry a colour expectation are printed by report(), on the
    frame the screenshot is taken, so that what is graded names the picture that
    was actually written out."""
    print("source rectangle test: %s is 16x16 texels in four colours" % QUADS)
    print("  the whole picture covers %d..%d x %d..%d, one quadrant is 32 pixels wide"
          % (GRID_X, GRID_X + 64, GRID_Y, GRID_Y + 64))
    print("    python3 tools/pngstats.py /tmp/sr.png --pixel %d:%d,%d:%d,%d:%d,%d:%d"
          % (GRID_X + 16, GRID_Y + 16, GRID_X + 48, GRID_Y + 16,
             GRID_X + 16, GRID_Y + 48, GRID_X + 48, GRID_Y + 48))

    def box(sprite):
        return "%d..%d x %d..%d" % (int(sprite.X), int(sprite.X + sprite.Width),
                                    int(sprite.Y), int(sprite.Y + sprite.Height))

    print("  OX alone (right half of every row) covers %s" % box(s.right))
    print("  OH alone (top eight rows) covers %s" % box(s.top))
    print("  a named 4x4 corner of the yellow quadrant covers %s" % box(s.corner))
    print("  a 999x999 request from (12, 12) covers %s" % box(s.tooBig))
    print("  the sprite whose rectangle is taken off on frame 2 covers %s while it is"
          % box(s.reset))
    print("  100 texels from the left of a 16 wide picture covers %s" % box(s.grown))
    print("  a 4x4 frame asked for before a picture change covers %s" % box(s.kept))


def report(s):
    """The read back answers, checked on the frame the screenshot is taken on."""
    print("source rectangle report: %d frames drawn" % int(Display.Frame))
    print("  the whole picture, one sample in the middle of each quadrant:")
    print("  pixel %d:%d must be %s" % (GRID_X + 16, GRID_Y + 16, FLAT))
    print("  pixel %d:%d must be %s" % (GRID_X + 48, GRID_Y + 16, TINT))
    print("  pixel %d:%d must be %s" % (GRID_X + 16, GRID_Y + 48, GREEN))
    print("  pixel %d:%d must be %s" % (GRID_X + 48, GRID_Y + 48, YELLOW))
    expect("the whole picture answers 16 texels wide", s.whole.OW, 16)
    expect("the whole picture answers 16 texels tall", s.whole.OH, 16)
    expect("the whole picture starts at texel 0", s.whole.OX, 0)
    expect("the whole picture is 64 window pixels wide", s.whole.Width, 64.0)

    print("  OX alone (right half of every row) covers %d..%d x %d..%d"
          % (int(s.right.X), int(s.right.X + s.right.Width), int(s.right.Y),
             int(s.right.Y + s.right.Height)))
    print("  pixel %d:%d must be %s" % (int(s.right.X) + 16, GRID_Y + 16, TINT))
    print("  pixel %d:%d must be %s" % (int(s.right.X) + 16, GRID_Y + 48, YELLOW))
    expect("OX = 8 answers 8", s.right.OX, 8)
    expect("the right half runs to the right edge, 8 texels", s.right.OW, 8)
    expect("the right half runs to the bottom, 16 texels", s.right.OH, 16)
    expect("the right half is 32 window pixels wide", s.right.Width, 32.0)
    expect("the right half is 64 window pixels tall", s.right.Height, 64.0)

    print("  OH alone (top eight rows) covers %d..%d x %d..%d"
          % (int(s.top.X), int(s.top.X + s.top.Width), int(s.top.Y),
             int(s.top.Y + s.top.Height)))
    print("  pixel %d:%d must be %s" % (int(s.top.X) + 16, GRID_Y + 16, FLAT))
    print("  pixel %d:%d must be %s" % (int(s.top.X) + 48, GRID_Y + 16, TINT))
    expect("OH = 8 answers 8", s.top.OH, 8)
    expect("the top half runs to the right edge, 16 texels", s.top.OW, 16)
    expect("the top half is 64 window pixels wide", s.top.Width, 64.0)
    expect("the top half is 32 window pixels tall", s.top.Height, 32.0)

    print("  the named 4x4 corner covers %d..%d x %d..%d"
          % (int(s.corner.X), int(s.corner.X + s.corner.Width), int(s.corner.Y),
             int(s.corner.Y + s.corner.Height)))
    print("  pixel %d:%d must be %s" % (int(s.corner.X) + 16, GRID_Y + 16, YELLOW))
    expect("a 4x4 rectangle stays 4 texels wide", s.corner.OW, 4)
    expect("a 4x4 rectangle stays 4 texels tall", s.corner.OH, 4)
    expect("a 4x4 rectangle starts at texel 8", s.corner.OX, 8)
    expect("a 4x4 rectangle is 32 window pixels wide at zoom 8", s.corner.Width, 32.0)

    print("  a 999x999 request from (12, 12) covers %d..%d x %d..%d"
          % (int(s.tooBig.X), int(s.tooBig.X + s.tooBig.Width), int(s.tooBig.Y),
             int(s.tooBig.Y + s.tooBig.Height)))
    print("  pixel %d:%d must be %s" % (int(s.tooBig.X) + 8, GRID_Y + 8, YELLOW))
    expect("999 texels from 12 clamps to the 4 columns left", s.tooBig.OW, 4)
    expect("999 texels tall from 12 clamps to the 4 rows left", s.tooBig.OH, 4)
    expect("a request too big to fit still starts where it asked", s.tooBig.OX, 12)

    print("  the sprite that was told 100 texels, now on a 127 wide picture, covers"
          " %d..%d x %d..%d" % (int(s.grown.X), int(s.grown.X + s.grown.Width),
                                int(s.grown.Y), int(s.grown.Y + s.grown.Height)))
    expect("its picture is 127 texels wide now", s.grown.TexWidth, 127)
    expect("100 measured against 127 stays 100, not the 15 the clamp kept",
           s.grown.OX, 100)
    expect("27 texels are left from column 100 to the right edge", s.grown.OW, 27)
    expect("the ask followed the new picture, not the old clamp", s.grown.Width, 108.0)
    expect("its height followed the new picture too", s.grown.Height, 960.0)

    print("  the sprite whose rectangle was taken off covers %d..%d x %d..%d"
          % (int(s.reset.X), int(s.reset.X + s.reset.Width), int(s.reset.Y),
             int(s.reset.Y + s.reset.Height)))
    print("  pixel %d:%d must be %s" % (int(s.reset.X) + 48, GRID_Y + 16, TINT))
    expect("writing 0 to OX answers 0", s.reset.OX, 0)
    expect("writing 0 to OX gives the whole 16 texel width back", s.reset.OW, 16)
    expect("the sprite is 64 window pixels wide again", s.reset.Width, 64.0)

    expect("a 4x4 frame asked for keeps it through a new picture", s.kept.OW, 4)
    expect("and keeps it vertically", s.kept.OH, 4)
    expect("and keeps the corner it was pointed at", s.kept.OX, 8)
    expect("the new picture under it is 127 texels wide", s.kept.TexWidth, 127)
    expect("the 4x4 frame is 4 window pixels wide at zoom 1", s.kept.Width, 4.0)

    # A sprite with no picture at all has no rectangle to talk about, and the four
    # ids have to answer 0 rather than the size of the picture it used to have.
    blank = Sprite2D(bitmap=QUADS, x=700.0, y=560.0, zoom=1.0)
    blank.Bitmap = ""
    expect("a sprite with no picture has no width to show", blank.OW, 0)
    expect("and no height", blank.OH, 0)
    expect("and its texture is 0 texels wide", blank.TexWidth, 0)

    failed = sum(1 for r in _results if not r)
    print("sourcerect: %d checks, %d failed" % (len(_results), failed))
    Display.Quit(1 if failed else 0)
    return failed


def main():
    """Frame 1 builds, frame 2 swaps the pictures, frame 4 reports and leaves.

    The engine calls main() once per frame.  The swaps have to happen before the
    reporting frame so that the screenshot - the last frame drawn - shows the
    pictures as they were after them, and there is a frame between the two so that
    the swapped textures have really been swapped and not queued.
    """
    if _state["scene"] is None:
        _state["scene"] = Scene()
        describe(_state["scene"])
        return 0

    _state["frame"] += 1
    scene = _state["scene"]
    if _state["frame"] == 2:
        scene.swap()
        return 0
    if _state["frame"] < 4:
        return 0
    return 1 if report(scene) else 0
