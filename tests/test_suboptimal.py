"""What does the engine do when a present is refused as merely "suboptimal"?

`vkQueuePresentKHR` answers in more than two ways.  Besides success and "the
swapchain is out of date, build a new one" it can say *suboptimal*: the frame you
just presented will be shown, but the image no longer matches the surface the way
it used to, and a new swapchain would be better.  A driver says that when the
window it is presenting to has changed shape since the swapchain was made - on
this machine it has never once said it, which is how the engine managed to have an
unexamined answer for it for as long as it has existed.

The answer has to be bounded.  Rebuilding a swapchain here means throwing away the
swapchain, its images, its depth buffer, the six pipelines that name its pixel
format and the semaphores of every frame slot, and re-creating the lot - the most
expensive thing between two frames.  `eSuboptimal` is not a size the engine can
fail to match: `recreateSwapChain()` measures the window every time it runs, so a
presentation engine that wants something else than what this engine is able to ask
for will say so again about the brand new swapchain, and the frame after that, and
about every frame until the run ends, at one full rebuild per frame.  So the
engine spends its allowance on the answer - twice - and then presents anyway,
which is what the driver itself said was acceptable.

`PGSS_FORCE_SUBOPTIMAL=N` makes the next N presents come back that way whatever
the driver thinks, so both halves of the policy run in one go: the two rebuilds,
and the frames that go without one.  Six is enough to cover the second half twice
over.  The rebuilds are what the log says happened (tools/checktests.py's
`suboptimal` hook reads it); what this file checks is the thing a rebuild storm
hurts and a log line cannot show: that the run kept going, kept its frames coming,
and still drew the picture.

    ./build/Project1 --max-frames 30 --screenshot /tmp/sub.png tests/test_suboptimal.py
    python3 tools/pngstats.py /tmp/sub.png --pixel 108:108      # flat.png's colour

with the knob:

    PGSS_FORCE_SUBOPTIMAL=6 ./build/Project1 --max-frames 30 \
        --screenshot /tmp/sub.png tests/test_suboptimal.py

Environment knobs:
    PGSS_TEST_FRAMES     frames to run for (default 12)
    PGSS_FORCE_SUBOPTIMAL forwarded to the engine by tools/checktests.py
"""

import os

from src.PGSSLinker import Display, Sprite2D

FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "12"))

BITMAP = "tests/assets/flat.png"   # 16x16, one colour, fully opaque
BOX_X, BOX_Y = 100, 100

_results = []
_state = {"sprite": None}


def expect(label, got, want, at_least=False):
    """One line in the shape tools/checktests.py grades."""
    ok = (got >= want) if at_least else (got == want)
    print("%-52s got %-10s must be %s%s  [%s]"
          % (label, got, "at least " if at_least else "", want, "ok" if ok else "FAIL"))
    _results.append(ok)


def main():
    """Hold up one sprite while the presents are being refused, then report.

    The sprite is one that never changes so that a rebuild - which rebuilds the
    pipelines, re-records everything and re-measures the window - cannot quietly
    move it by a pixel and have the picture still look plausible.
    """
    if _state["sprite"] is None:
        Display.Brightness = 1.0
        sprite = Sprite2D(bitmap=BITMAP, x=float(BOX_X), y=float(BOX_Y), z=0.0, zoom=1.0)
        sprite.Opacity = 1.0
        sprite.Hue = 0.0
        sprite.Brightshift = 0.0
        _state["sprite"] = sprite
        print("suboptimal present test: one sprite of %s at (%d, %d), %d frames wanted"
              % (BITMAP, BOX_X, BOX_Y, FRAMES))
        print("  a pixel inside the sprite must be %s" % BITMAP)
        print("  pixel %d:%d must be %s" % (BOX_X + 8, BOX_Y + 8, BITMAP))
        return 0

    if int(Display.Frame) < FRAMES:
        return 0

    sprite = _state["sprite"]
    print("suboptimal presents finished: %d frames drawn" % int(Display.Frame))
    expect("frames drawn after the refuses started", int(Display.Frame), FRAMES, at_least=True)
    expect("the sprite is 16 texels wide", sprite.TexWidth, 16)
    expect("the sprite is 16 window pixels wide", sprite.Width, 16.0)
    # One value per side: tools/checktests.py reads these lines, and a tuple
    # prints as "(100, 100)", whose space the expectation pattern cannot hold.
    expect("the sprite is still 100 window pixels from the left", int(sprite.X), BOX_X)
    expect("the sprite is still 100 window pixels from the top", int(sprite.Y), BOX_Y)

    failed = sum(1 for r in _results if not r)
    print("suboptimal: %d checks, %d failed" % (len(_results), failed))
    Display.Quit(1 if failed else 0)
    return 0
