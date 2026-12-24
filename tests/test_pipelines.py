"""Does an orthographic sprite really end up in front of the 3D world?

This is the engine's central rule: everything the orthographic pipeline draws is
drawn after, and therefore over, everything the 3D pipeline drew - no matter
where the camera is.  The test makes it visible with two sprites that show the
same picture and cover the same part of the window:

    Sprite3D  the picture as a billboard in the world, seen through the camera
    Sprite2D  the same picture, hue shifted, placed on top of it in window pixels

Run it three times and compare what the two sprites drew on top of each other
(the box printed by the run is the area the 2D marker covers):

    PGSS_TEST_MODE=world ./build/Project1 --screenshot /tmp/p_world.png tests/test_pipelines.py
    PGSS_TEST_MODE=hud   ./build/Project1 --screenshot /tmp/p_hud.png   tests/test_pipelines.py
    PGSS_TEST_MODE=both  ./build/Project1 --screenshot /tmp/p_both.png  tests/test_pipelines.py
    python3 tools/pngstats.py /tmp/p_both.png --compare /tmp/p_hud.png   --box X0 Y0 X1 Y1
    python3 tools/pngstats.py /tmp/p_both.png --compare /tmp/p_world.png --box X0 Y0 X1 Y1

`world` has no 2D sprite, so that box shows only the billboard; `hud` has no 3D
sprite, so it shows only the marker.  In `both` the marker has to cover the
billboard, so the box has to agree with `hud` almost pixel for pixel and differ
from `world` in most pixels - that is the rule proven.  Pixels are compared only
where the marker is opaque, because a transparent texel says nothing about which
sprite was drawn last.

(The centre of the window is the centre of both sprites' textures, but the
picture stored there is nearly black, which looks the same through either
pipeline; a whole area compares far better than one dark pixel.)

Environment knobs (all optional):
    PGSS_TEST_MODE     world | hud | both      (default both)
    PGSS_TEST_FRAMES   frames to run           (default 6)

Each mode's last drawn frame is the screenshot, so the run only needs
--screenshot; the compare box is printed by the `hud` and `both` runs.
"""

import os

import PGSS
from src.PGSSLinker import (BLEND_REGULAR, Camera, Display, Sprite2D, Sprite3D,
                            SPRITE3D_UNIT)

MODE = os.environ.get("PGSS_TEST_MODE", "both").lower()
FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "6"))

BITMAP = "resource/2.png"          # a 127x240 picture, 53 different colours

# 3D geometry: the billboard is 240 texels tall, one texel is SPRITE3D_UNIT world
# units, so it is 2.4 units tall.  With the engine's default field of view the
# visible height at a distance d is 2 * d * tan(fov / 2) = 0.6667 * d, so at
# d = 6.0 the sprite fills about 60 % of the window height.
BILLBOARD_UNITS = 240 * SPRITE3D_UNIT
CAMERA_DISTANCE = 6.0

# The 2D marker: the same picture, hue rotated by ~109 degrees so its colours
# are clearly different, drawn 635 window pixels wide (127 texels * zoom 5).
MARKER_ZOOM = 5.0
MARKER_HUE = 1.9


class _Fixture:
    """Builds the scene once.  main() is called once per frame, so the sprites
    must be created the first time only."""

    def __init__(self, modes):
        # The billboard is anchored at its bottom centre and is BILLBOARD_UNITS
        # tall, so its middle sits at 0.5 * BILLBOARD_UNITS + 0.5 * BILLBOARD_UNITS
        # = BILLBOARD_UNITS; that is where the camera has to be for the billboard
        # to be centred in the window, like the 2D marker is.
        Camera.X, Camera.Y, Camera.Z = 0.0, BILLBOARD_UNITS, CAMERA_DISTANCE
        Camera.Yaw, Camera.Pitch, Camera.Fov = 0.0, 0.0, 0.6435
        Display.Title = "pipeline test (%s)" % MODE

        self.world = None
        self.hud = None
        if "world" in modes:
            self.world = Sprite3D(bitmap=BITMAP, x=0.0, y=0.0, z=0.0)
            # A 3D sprite is placed by its bottom centre: lift it by half its
            # height so that its centre lands on the camera axis.
            self.world.Y = 0.5 * BILLBOARD_UNITS
        if "hud" in modes:
            self.hud = Sprite2D(bitmap=BITMAP, x=0.0, y=0.0, z=1.0,
                                zoom=MARKER_ZOOM)
            self.hud.Hue = MARKER_HUE
            # A 2D sprite is placed by its top left corner in window pixels; put
            # the middle of the marker in the middle of the window.
            self.hud.X = 0.5 * (Display.Width - self.hud.Width)
            self.hud.Y = 0.5 * (Display.Height - self.hud.Height)

        self._report()

    def _report(self):
        print("mode=%s window=%dx%d" % (MODE, Display.Width, Display.Height))
        if self.world is not None:
            print("  3D billboard: handle %d, texture %dx%d, world position (%.3f, %.3f, %.3f), "
                  "camera (%.3f, %.3f, %.3f) yaw %.2f pitch %.2f"
                  % (self.world.handle, self.world.TexWidth, self.world.TexHeight,
                     self.world.X, self.world.Y, self.world.Z,
                     Camera.X, Camera.Y, Camera.Z, Camera.Yaw, Camera.Pitch))
        if self.hud is not None:
            print("  2D marker:    handle %d, texture %dx%d, window position (%d, %d), "
                  "drawn %dx%d px, hue %.2f"
                  % (self.hud.handle, self.hud.TexWidth, self.hud.TexHeight,
                     int(self.hud.X), int(self.hud.Y), self.hud.Width, self.hud.Height,
                     self.hud.Hue))
            # The rectangle the marker covers: comparing this box between the
            # three screenshots is what shows which sprite ended up on top.
            x0, y0 = int(self.hud.X), int(self.hud.Y)
            x1, y1 = x0 + int(self.hud.Width), y0 + int(self.hud.Height)
            print("  the marker covers the box %d %d %d %d; compare it in the three "
                  "screenshots:" % (x0, y0, x1, y1))
            print("    python3 tools/pngstats.py /tmp/p_both.png --compare /tmp/p_hud.png   "
                  "--box %d %d %d %d   # must be nearly identical" % (x0, y0, x1, y1))
            print("    python3 tools/pngstats.py /tmp/p_both.png --compare /tmp/p_world.png "
                  "--box %d %d %d %d   # must differ in most pixels" % (x0, y0, x1, y1))


_FIXTURE = None


def main():
    """One frame of the test: build the scene, then run until the frame limit."""
    global _FIXTURE
    if _FIXTURE is None:
        allowed = {"world": ("world",), "hud": ("hud",),
                   "both": ("world", "hud")}[MODE]
        _FIXTURE = _Fixture(allowed)
    if Display.Frame >= FRAMES:
        Display.Quit(0)      # let the engine write the screenshot of the last frame
    return 0
