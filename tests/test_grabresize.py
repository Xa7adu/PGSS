"""Does a screenshot survive the player resizing the window while it is in flight?

A screenshot is not finished when the engine has drawn it.  The frame is copied
into a staging buffer, submitted with the rest of the frame, and only read back
two frames later, once the fence of the frame slot that carried it has passed.
That window of two frames is exactly long enough for a player to drag a window
border: the configure event arrives, the swapchain - together with everything
sized by it - is thrown away and built again, and the buffer that still holds the
pixels of the frame nobody has read yet is destroyed with it.  The picture is then
either lost without a word, or written with the *new* window's dimensions over
bytes that were copied for the old one.

The engine's fix is that a submitted grab owns its staging buffer (and the extent
and pixel format the copy was recorded for) until the bytes are out, so a rebuild
cannot touch it.  This test drives the race on purpose:

    ./build/Project1 --screenshot-frame 6 --screenshot /tmp/grabresize.png tests/test_grabresize.py

The scene is one 16x16 quad of tests/assets/flat.png, blown up 8 times and parked
at 100,100, which is inside the window before and after the resize.  The engine
grabs frame 6; the script asks the window manager for a new size on frame 7, which
is the frame whose pump hands the resize to the renderer - the rebuild then happens
one frame before the grab is read back, with the pixels still in flight.  The run
grades itself, in this shape:

    grab frame  6: frame buffer is 1280x720; the PNG has to come out 1280x720
      resize was seen by the engine           got 8            must be 8            [ok]
      screenshot size                         got 1280x720     must be 1280x720     [ok]

(the frame numbers shift with PGSS_TEST_GRAB_AT, and the sizes are whatever the
window really was - a window manager may clamp what was asked for).  The last
line is the point: 1280x720 is the size the frame was grabbed at, not the
1024x384 the window has become by the time the pixels were read.  The pixels
themselves are checked by the pngstats commands the run prints:

    python3 tools/pngstats.py /tmp/grabresize.png --texel-map tests/assets/flat.png --box 100 100 228 228

must report every opaque texel exact, and the colour samples the run prints
("pixel 164:164 must be tests/assets/flat.png") must be the flat colour, because
the quad is what the grabbed frame was showing.

A run that cannot find the window - no display, or a window manager that refused
the resize - says so in the same got/must lines instead of passing quietly.

Environment knobs:
    PGSS_TEST_GRAB_AT    frame to grab (default 6; it must match --screenshot-frame)
    PGSS_TEST_FRAMES     frame to stop on (default 14)
    PGSS_TEST_NEW_SIZE   "WIDTH HEIGHT" to ask the window manager for (default 1024 384)
    PGSS_TEST_BOX        "X Y" top left corner of the quad (default 100 100)
    PGSS_TEST_ZOOM       magnification of the 16x16 fixture (default 8)
"""

import os
import sys

import PGSS
from src.PGSSLinker import Display, Sprite2D

GRAB_AT = int(os.environ.get("PGSS_TEST_GRAB_AT", "6"))
FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "14"))
_w, _h = os.environ.get("PGSS_TEST_NEW_SIZE", "1024 384").split()
NEW_W, NEW_H = int(_w), int(_h)
_x, _y = os.environ.get("PGSS_TEST_BOX", "100 100").split()
BOX_X, BOX_Y = int(_x), int(_y)
ZOOM = float(os.environ.get("PGSS_TEST_ZOOM", "8"))

BITMAP = "tests/assets/flat.png"
SHOT = "/tmp/grabresize.png"
TITLE = "pgss grab resize probe"

TEXELS = 16                      # tests/assets/flat.png is 16x16 texels
_side = int(TEXELS * ZOOM)       # and that is how many pixels it covers on screen

_sprite = None                   # a sprite dies with its Python wrapper
_grab = None                     # (width, height) the grabbed frame was drawn into
_grab_seen = False               # the grab frame has been reported
_resized = False                 # the request has been sent (once)
_seen = (0, 0)                   # frame buffer size last reported
_changed_at = None               # first frame that drew into the new size
_failed = 0


def expect(label, got, want):
    """One graded line, in the shape tools/checktests.py reads."""
    ok = str(got) == str(want)
    if not ok:
        global _failed
        _failed += 1
    print("  %-40s got %-12s must be %-12s [%s]"
          % (label, got, want, "ok" if ok else "FAIL"))


def png_size(path):
    """Width and height from a PNG header, without needing zlib or PIL."""
    try:
        with open(path, "rb") as handle:
            head = handle.read(24)
    except IOError:
        return None
    if len(head) < 24 or head[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    width = (head[16] << 24) | (head[17] << 16) | (head[18] << 8) | head[19]
    height = (head[20] << 24) | (head[21] << 16) | (head[22] << 8) | head[23]
    return width, height


def _resize_now():
    """Ask the window manager for a new window size, the way dragging would."""
    global _resized
    here = os.path.dirname(os.path.abspath(__file__))
    sys.path.append(os.path.join(here, os.pardir, "tools"))
    try:
        import xresizewin
        window = xresizewin.find_window_by_name(TITLE)
        if window is None:
            print("  no window called %r: run this on an X display" % TITLE)
            return
        before, after, accepted = xresizewin.resize_window(window, NEW_W, NEW_H)
        print("  frame %d: window 0x%x %dx%d -> asked %dx%d, server reports %dx%d (%s)"
              % (Display.Frame, window, before[0], before[1], NEW_W, NEW_H,
                 after[0], after[1], "accepted" if accepted else "refused"))
    except Exception as exc:                # a test that cannot resize has to say so
        print("  frame %d: could not resize the window: %s" % (Display.Frame, exc))
    _resized = True                         # do not retry every frame


def main():
    """One frame of the test: build the quad, grab it, resize, then grade."""
    global _sprite, _grab, _grab_seen, _seen, _changed_at
    if _sprite is None:
        Display.Title = TITLE
        Display.Brightness = 1.0
        _sprite = Sprite2D(bitmap=BITMAP, x=BOX_X, y=BOX_Y, z=0.0, zoom=ZOOM)
        print("grab resize test: %dx%d texels of %s at (%d, %d), zoom %g -> %dx%d pixels"
              % (TEXELS, TEXELS, BITMAP, BOX_X, BOX_Y, ZOOM, _side, _side))

    if Display.Frame == GRAB_AT and not _grab_seen:
        # This is the frame the engine is about to draw and grab, so the size it
        # reports here is the size the copy into the staging buffer is recorded
        # for - and the size the PNG has to come out at, whatever the window does
        # before anybody reads those bytes.
        _grab = (Display.Width, Display.Height)
        _grab_seen = True
        print("grab frame %d: frame buffer is %dx%d; the PNG has to come out %dx%d "
              "even though the window changes size before it is read back"
              % (Display.Frame, _grab[0], _grab[1], _grab[0], _grab[1]))
    if Display.Frame == GRAB_AT + 1 and not _resized:
        _resize_now()

    if (Display.Width, Display.Height) != _seen:
        print("  frame %d: frame buffer is %dx%d" % (Display.Frame, Display.Width, Display.Height))
        if _changed_at is None and _grab is not None:
            _changed_at = Display.Frame
        _seen = (Display.Width, Display.Height)

    if Display.Frame >= FRAMES:
        _report()
        Display.Quit(1 if _failed else 0)
    return 0


def _report():
    """Grade what this run proved, and print the checks the pictures have to meet."""
    grab_w, grab_h = _grab if _grab else (0, 0)

    # Was the rebuild in place before the pixels were read back?  The read back
    # happens in the frame slot that carried the grab, two frames after it was
    # submitted; the resize reaches the renderer through the event pump, which
    # runs at the top of every frame.  So the new size has to show up on the
    # frame that does the read back - a frame later would mean the picture had
    # already been read, and this run would have tested nothing.
    expect("resize reached the renderer on frame", _changed_at if _changed_at else "never",
           GRAB_AT + 2)

    size = png_size(SHOT)
    expect("screenshot size", "%dx%d" % size if size else "no file",
           "%dx%d" % (grab_w, grab_h))
    expect("the window really changed size",
           "unchanged" if (Display.Width, Display.Height) == (grab_w, grab_h) else "changed",
           "changed")

    print("  the grabbed frame still shows the quad it was showing:")
    print("    python3 tools/pngstats.py %s --texel-map %s --box %d %d %d %d"
          % (SHOT, BITMAP, BOX_X, BOX_Y, BOX_X + _side, BOX_Y + _side))
    print("  pixel %d:%d must be %s" % (BOX_X + _side // 2, BOX_Y + _side // 2, BITMAP))
    print("  pixel %d:%d must be %s" % (BOX_X + 3, BOX_Y + 3, BITMAP))
    if _failed:
        print("grab resize test: %d expectation(s) came out wrong" % _failed)
    else:
        print("grab resize test: the picture outlived the window it was grabbed from")
