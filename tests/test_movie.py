"""Video: FFmpeg decodes the frames, the engine puts each one into a sprite.

tests/assets/anim.avi is a ten frame clip (64x48 mpeg4, 25 fps, no sound track).
`Movie.Play(name, sprite)` opens it, and every frame the engine decodes the next
picture and replaces the sprite's texture with it - which is visible here as the
sprite's texture being 64x48 while the movie is loaded.

The picture has to be reproducible, so from frame PGSS_TEST_PIN_FROM on the test
seeks to PGSS_TEST_TIME every frame before the engine draws.  Seeking sets the
movie clock to exactly that position, so the decoded frame is the first frame at
or after it, and two runs that only differ in PGSS_TEST_TIME must show two
different pictures:

    PGSS_TEST_TIME=0.00 ./build/Project1 --screenshot /tmp/m0.png --screenshot-frame 4 tests/test_movie.py
    PGSS_TEST_TIME=0.04 ./build/Project1 --screenshot /tmp/m04.png --screenshot-frame 4 tests/test_movie.py
    PGSS_TEST_TIME=0.24 ./build/Project1 --screenshot /tmp/m1.png  --screenshot-frame 4 tests/test_movie.py
    python3 tools/pngstats.py /tmp/m0.png --compare /tmp/m04.png --box 304 228 496 372
    python3 tools/pngstats.py /tmp/m0.png --compare /tmp/m1.png  --box 304 228 496 372

The clip is 25 fps, so those three positions hold frames 0, 1 and 6, and the clip
itself decides what agreement means: encoding frames 1 and 2 changed nothing that
can be seen, so 0.00 and 0.04 have to give the *same* picture, while frame 6 is
where the picture finally moves, so 0.00 and 0.24 have to differ.  Anything else -
a seek that always lands on frame 0, or one that ignores the position it was given
- gets one of the two wrong.  The run prints the box the movie really covers and
repeats both commands over it.  `python3 tools/checktests.py movie` starts the
three runs, judges those comparisons, checks what the script reads back through
the Movie class, and then runs the clip with the pin turned off and requires the
movie clock to walk the clip once per frame time, wrapping at the end instead of
stalling on one picture or leaping over several.

The first frames of the test do *not* seek, so they also show that the playback
position advances on its own while the movie runs.

Environment knobs:
    PGSS_TEST_TIME       position to hold at (seconds, default 0.0)
    PGSS_TEST_PIN_FROM   frame from which to hold (default 3)
    PGSS_TEST_FRAMES     frames to run           (default 6)
"""

import os

import PGSS
from src.PGSSLinker import (PLAYSTAT_PLAYING, PLAYSTAT_STOPPED, Display, Movie,
                            Sprite2D)

TARGET = float(os.environ.get("PGSS_TEST_TIME", "0.0"))
PIN_FROM = int(os.environ.get("PGSS_TEST_PIN_FROM", "3"))
FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "6"))

MOVIE = "tests/assets/anim.avi"
ZOOM = 3.0

_SCREEN = None
_REPORTED = False


def main():
    global _SCREEN, _REPORTED
    if _SCREEN is None:
        Display.Title = "movie test at %.2f s" % TARGET
        # The sprite that receives the decoded frames, centred in the window.
        _SCREEN = Sprite2D(bitmap="resource/2.png", x=0.0, y=0.0, z=1.0, zoom=ZOOM)
        # The sprite will carry the clip's own 64x48 frames at ZOOM, i.e. 192x144
        # window pixels; centre on *that*, not on whatever size the placeholder
        # picture happens to have, so the whole clip stays in the window.
        _SCREEN.X = 0.5 * (Display.Width - 64 * ZOOM)
        _SCREEN.Y = 0.5 * (Display.Height - 48 * ZOOM)
        Movie.Volume = 0.5
        Movie.Play(MOVIE, _SCREEN)

    if not _REPORTED:
        _REPORTED = True
        print("movie file  : %s" % Movie.Name)
        print("duration    : %.3f s, status %d (PLAYING=%d, STOPPED=%d)"
              % (Movie.Duration, Movie.Stat, PLAYSTAT_PLAYING, PLAYSTAT_STOPPED))
        print("movie sprite: handle %d (the engine reports %d)" % (_SCREEN.handle, Movie.Sprite))
        print("movie volume: %.2f" % Movie.Volume)

    print("frame %2d: movie clock %.3f s, sprite texture now %dx%d texels drawn at %dx%d px"
          % (Display.Frame, Movie.Time, _SCREEN.TexWidth, _SCREEN.TexHeight,
             _SCREEN.Width, _SCREEN.Height))

    if Display.Frame >= PIN_FROM:
        # Rewind to the position under test.  The engine decodes "the first frame
        # at or after the clock", so this pins exactly which frame is on screen.
        Movie.Time = TARGET

    if Display.Frame >= FRAMES:
        x0, y0 = int(_SCREEN.X), int(_SCREEN.Y)
        x1, y1 = x0 + int(_SCREEN.Width), y0 + int(_SCREEN.Height)
        print("  the movie picture covers the box %d %d %d %d; frames 1 and 2 of this "
              "clip are the first two positions and changed nothing visible, frame 6 is "
              "the third and does change it" % (x0, y0, x1, y1))
        print("    python3 tools/pngstats.py /tmp/m0.png --compare /tmp/m04.png --box %d "
              "%d %d %d   # the pictures have to be identical" % (x0, y0, x1, y1))
        print("    python3 tools/pngstats.py /tmp/m0.png --compare /tmp/m1.png --box %d "
              "%d %d %d   # the pictures have to differ" % (x0, y0, x1, y1))
        Display.Quit(0)
    return 0
