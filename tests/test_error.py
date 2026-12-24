"""What the window does when the script's main() dies.

A Python error used to go to the terminal and take the program with it: the
window closed on whatever the game was drawing and the player never saw the
error.  The contract is the other way round - the screen goes black, the
traceback is shown in the window, and the window stays frozen on it until it
is closed.  A harness run has nobody to close the window, so the frame cap is
what ends it, and the engine's exit code is how the run says it ended on an
error.

What this test pins down, and why each part can break on its own:

  * the game really was drawing when the error happens, so a black screenshot
    cannot be the trivial "nothing was ever on the screen" kind of black: the
    sprite covers window pixels 100..228 in both directions, and the sample in
    the middle of its bottom right quadrant - which was yellow on the first
    frames - has to be black on the frozen frame, because the picture that was
    there is gone;
  * the frames the game drew before the error are graded by the run itself, so
    a change that makes the error happen before anything is drawn fails here
    instead of passing quietly on a black screenshot;
  * the engine's own account of the error screen - that it showed the
    exception in the window, and that the run ended on the error exit code -
    is carried by the log and graded by the error_screen hook in
    tools/checktests.py, which also reads the screenshot back: a black screen
    with no white text in it is a screen the message never reached.

    ./build/Project1 --max-frames 12 --screenshot /tmp/error.png tests/test_error.py
    python3 tools/pngstats.py /tmp/error.png --pixel 196:196
"""

from src.PGSSLinker import Sprite2D

QUADS = "tests/assets/quads.png"     # 16x16 texels, four 8x8 quadrants

_state = {"frames": 0, "sprite": None}


def expect(label, got, want):
    """One line in the shape tools/checktests.py grades."""
    print("%-52s got %-10s must be %-10s  [%s]"
          % (label, got, want, "ok" if got == want else "FAIL"))


def main():
    _state["frames"] += 1
    if _state["sprite"] is None:
        # 16x16 texels at zoom 8 is 128x128 window pixels: 100..228 in each
        # direction, so each quadrant is 64 pixels wide and 196:196 is the
        # middle of the bottom right one.
        _state["sprite"] = Sprite2D(bitmap=QUADS, x=100.0, y=100.0, zoom=8.0)
    if _state["frames"] >= 3:
        expect("frames the game drew before the error", _state["frames"], 3)
        print("  pixel 196:196 must be #000000")
        raise RuntimeError("boom on frame %d" % _state["frames"])
    return 0