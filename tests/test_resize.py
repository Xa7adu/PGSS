"""Does the renderer survive the player resizing the window?

The size a game starts at is not the size it keeps: the player drags a border,
the window manager sends a configure event, and the frame buffer underneath the
window changes size.  In Vulkan that means throwing the swapchain away and
building a new one, together with everything sized by it - the depth buffer, the
viewport and the scissor rectangle, and the matrix that maps window pixels onto
the frame buffer.  A 2D sprite must land on the same pixels afterwards, and a 3D
one must still fill the new window rather than the old one.  (The staging buffer
of a screenshot is the one thing a resize does *not* rebuild under it: a grab
keeps the buffer - and the size - it was recorded for, which
tests/test_grabresize.py checks; the next grab is given a buffer sized for the
new window.)

Scripts cannot resize the window - there is no handle for it and no size request
in the API - so this test drives Xlib directly through tools/xresizewin.py, which
is what a window manager does anyway: it finds the window by its title and asks
for a new size, exactly as dragging a corner would.

    ./build/Project1 --screenshot /tmp/rs.png tests/test_resize.py

The run asks for the resize on frame 40 (PGSS_TEST_FRAMES, PGSS_TEST_RESIZE_AT
and PGSS_TEST_NEW_SIZE change that) and stops on frame 120, so the screenshot is
taken well after the new size is in effect and prints the frame buffer size it
ended up with - which may not be exactly what was asked, because a window manager
is allowed to clamp a window.  Whatever the size, the sprite has to be intact:

    python3 tools/pngstats.py /tmp/rs.png --texel-map resource/2.png --box 100 100 132 132

must report all 11518 opaque texels exact, the same as tests/test_readback.py on a
window nobody touched.  The sprite is the point of the test - it is the thing
whose placement is defined in window pixels - while anything drawn by the 3D
pipeline in the same screenshot (nothing here, everything in the default scene)
has to stretch over the new window instead.

Environment knobs:
    PGSS_TEST_FRAMES     frames to run (default 120)
    PGSS_TEST_RESIZE_AT  frame to ask for the new size on (default 40)
    PGSS_TEST_NEW_SIZE   "WIDTH HEIGHT" to ask for (default 1024 384)
    PGSS_TEST_BOX        "x y" top left corner of the sprite (default 100 100)
"""

import os
import sys

import PGSS
from src.PGSSLinker import Display, Sprite2D

FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "120"))
RESIZE_AT = int(os.environ.get("PGSS_TEST_RESIZE_AT", "40"))
_w, _h = os.environ.get("PGSS_TEST_NEW_SIZE", "1024 384").split()
NEW_W, NEW_H = int(_w), int(_h)
_x, _y = os.environ.get("PGSS_TEST_BOX", "100 100").split()
BOX_X, BOX_Y = int(_x), int(_y)

BITMAP = "resource/2.png"
TITLE = "pgss resize probe"

_sprite = None                              # a sprite dies with its Python wrapper
_seen = (0, 0)                              # frame buffer size last reported
_resized = False


def _resize_now():
    """Ask the window manager for a new window size, the way dragging would."""
    global _resized
    here = os.path.dirname(os.path.abspath(__file__))
    sys.path.append(os.path.join(here, os.pardir, "tools"))
    import xresizewin
    try:
        window = xresizewin.find_window_by_name(TITLE)
        if window is None:
            print("  no window called %r: run this on an X display" % TITLE)
            return
        before, after, accepted = xresizewin.resize_window(window, NEW_W, NEW_H)
        print("  frame %d: window 0x%x %dx%d -> asked %dx%d, server reports %dx%d (%s)"
              % (Display.Frame, window, before[0], before[1], NEW_W, NEW_H,
                 after[0], after[1], "accepted" if accepted else "refused"))
        _resized = True
    except Exception as exc:                # a test that cannot resize has to say so
        print("  frame %d: could not resize the window: %s" % (Display.Frame, exc))
        _resized = True                     # do not retry every frame


def main():
    """One frame of the test: build the scene, resize once, then run to the limit."""
    global _sprite, _seen
    if _sprite is None:
        Display.Title = TITLE
        Display.Brightness = 1.0
        _sprite = Sprite2D(bitmap=BITMAP, x=BOX_X, y=BOX_Y, z=0.0, zoom=1.0)
        print("resize test: window starts at %dx%d, sprite %dx%d texels at (%d, %d)"
              % (Display.Width, Display.Height, _sprite.TexWidth, _sprite.TexHeight,
                 BOX_X, BOX_Y))
    if Display.Frame == RESIZE_AT:
        _resize_now()
    if (Display.Width, Display.Height) != _seen:
        print("  frame %d: frame buffer is %dx%d" % (Display.Frame, Display.Width, Display.Height))
        _seen = (Display.Width, Display.Height)
    if Display.Frame >= FRAMES:
        print("  the sprite must still be one texel per pixel in the %dx%d frame buffer:"
              % (Display.Width, Display.Height))
        print("    python3 tools/pngstats.py /tmp/rs.png --texel-map %s --box %d %d %d %d"
              % (BITMAP, BOX_X, BOX_Y, BOX_X + _sprite.Width, BOX_Y + _sprite.Height))
        Display.Quit(0)      # the engine writes the screenshot of the last frame
    return 0
