"""What happens to a picture the device cannot hold as a texture.

VKGraphics asks the device how large a texture it can make - maxImageDimension2D,
32768 texels on a side for the GeForce here and 16384 for the llvmpipe that is also
installed - and refuses a picture bigger than that.  It refuses rather than trying,
because the answer to asking a driver for an image it cannot make is a vkCreateImage
that fails, and a failing create is an exception thrown from inside whatever
happened to want the texture: a game cannot answer that, and until this path existed
the run did not even get that far - an engine exception that reached the script layer
ended the process with "terminate called after throwing an instance of ..." instead.
Refusing is the engine's own decision, in its own words, and the sprite is left with
the texture it already had.

The number a real device reports is too big to test against - nobody is going to
allocate a 32768x32768 picture to find out what the engine does about it - so the
engine also accepts PGSS_MAX_TEXTURE, which can only *lower* the cap (the engine
never claims more room than the device reported) and the same path is walked with
two small pictures instead:

    PGSS_MAX_TEXTURE=24 ./build/Project1 --no-audio --screenshot /tmp/bt.png \
        tests/test_bigtexture.py

With the cap at 24 texels, tests/assets/flat.png (16x16) is an ordinary picture and
resource/2.png (127x240) is one that has to be refused.  Three sprites are drawn: a
16x16 tint quad zoomed to cover the window, the flat-coloured 16x16 sprite that has
to keep its texture, and the 127x240 one that cannot.  A sprite with no texture of its
own emits no vertices - Sprite2D::Update and Sprite3D::Update both clear them and
stop, and the 1x1 white placeholder exists only so that the sprite still has
something to bind to - so where the refused picture was asked for the background
sprite shows through:

    python3 tools/pngstats.py /tmp/bt.png --pixel 24:24 --pixel 72:32

What is expected, in order: the picture that fits keeps its own 16x16 texture and is
still drawn at its zoom; the one that does not gets no texture (TexWidth 0) and so is
drawn as nothing (Width 0), and the pixel it would have covered is the background's
colour rather than a hole in the scene; and the run reaches the frame it reports from,
which is all "the game goes on" can mean in a test.  The log lines naming the refused
picture and the cap are checked by tools/checktests.py - this script cannot read the
engine's log, and a refusal nobody wrote down looks exactly like a sprite drawn in
the wrong colour.

Environment knobs:
    PGSS_MAX_TEXTURE     read by the engine: cap textures at N texels on a side
    PGSS_TEST_FRAMES     frames to run before reporting (default 5)
"""

import os

import PGSS
from src.PGSSLinker import Display, Sprite2D

FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "5"))
TINT = "tests/assets/tint.png"       # 16x16, one colour: the background
SMALL = "tests/assets/flat.png"      # 16x16, another colour: the control
LARGE = "resource/2.png"             # 127x240, 53 colours: the one to be refused

SMALL_X, SMALL_Y, SMALL_ZOOM = 16, 16, 2.0      # covers 16..48 in both directions
LARGE_X, LARGE_Y, LARGE_ZOOM = 56, 16, 32.0     # the sample is at its middle

_background = None
_control = None
_victim = None
_results = []


def expect(label, got, want, at_least=False):
    """One line in the shape tools/checktests.py grades."""
    ok = (got >= want) if at_least else (got == want)
    print("%-52s got %-10s must be %s%s  [%s]"
          % (label, got, "at least " if at_least else "", want, "ok" if ok else "FAIL"))
    _results.append(ok)


def main():
    """Build the scene once, then report the frame the run stopped on."""
    global _background, _control, _victim
    if _background is None:
        Display.Title = "texture size test"
        Display.Brightness = 1.0        # so that a colour means that colour
        _background = Sprite2D(bitmap=TINT, x=0, y=0, z=0.0, zoom=50.0)
        _control = Sprite2D(bitmap=SMALL, x=SMALL_X, y=SMALL_Y, z=1.0, zoom=SMALL_ZOOM)
        _victim = Sprite2D(bitmap=LARGE, x=LARGE_X, y=LARGE_Y, z=2.0, zoom=LARGE_ZOOM)
        print("texture size test: window %dx%d, cap %s texels on a side"
              % (Display.Width, Display.Height, os.environ.get("PGSS_MAX_TEXTURE", "(none)")))
        print("  %s is %dx%d and is drawn as %dx%d px at (%d, %d)"
              % (SMALL, _control.TexWidth, _control.TexHeight,
                 _control.Width, _control.Height, SMALL_X, SMALL_Y))
        print("  %s is %dx%d and is drawn as %dx%d px at (%d, %d)"
              % (LARGE, _victim.TexWidth, _victim.TexHeight,
                 _victim.Width, _victim.Height, LARGE_X, LARGE_Y))
        print("  pixel %d:%d must be %s" % (SMALL_X + 8, SMALL_Y + 8, SMALL))
        print("  pixel %d:%d must be %s" % (LARGE_X + 16, LARGE_Y + 16, TINT))
        return 0

    if Display.Frame < FRAMES:
        return 0

    # The picture that fits: the fixture's own 16x16 texels, drawn at zoom 2.
    expect("the 16x16 picture kept its texture",
           "%dx%d" % (_control.TexWidth, _control.TexHeight), "16x16")
    expect("and is still drawn 32x32 px",
           "%dx%d" % (_control.Width, _control.Height), "32x32")

    # The picture that does not fit: no texture, and a sprite with no texture has
    # no vertices, so it is not drawn at all.
    expect("the 127x240 picture got no texture",
           "%dx%d" % (_victim.TexWidth, _victim.TexHeight), "0x0")
    expect("and is drawn as nothing at all",
           "%dx%d" % (_victim.Width, _victim.Height), "0x0")

    # And the run itself, which is the part that used to stop here.
    expect("frames the run reported before it stopped", Display.Frame, FRAMES, at_least=True)

    failed = sum(1 for r in _results if not r)
    print("texture size: %d checks, %d failed" % (len(_results), failed))
    Display.Quit(1 if failed else 0)
    return 0
