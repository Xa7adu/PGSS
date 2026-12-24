"""Does the 3D pipeline really depth-sort its sprites and depth-test them?

tests/test_pipelines.py covers the rule that orthographic sprites always end up
over the 3D world.  This test covers the other half of the same machinery: things
inside the world have to occlude one another by distance.  The target is the one
world object of the scene that the 2D *class* no longer provides - Sprite2D is
drawn orthographically and nothing else, so a quad standing in the world can only
be a Sprite3D - which keeps the point of this test exactly where it was.

The scene (every quad shows a fully opaque uniform picture, so "what a pixel
shows" is exactly "which quad stood nearest to the camera there"):

    target    Sprite3D(bitmap=tint): 16x16 texels, one texel is
              PG_SPRITE3D_UNIT, so 0.16 units square, anchored (bottom centre)
              at the world origin                                              -> #c83c1e
    occluder  Sprite3D(bitmap=flat) with DepthScaler 0.5: 0.08 units square,
              centred on the target and stood 0.6 units in front of it         -> #285a8c
    marker    Sprite2D(bitmap=tint), orthographic, window pixels 350..398 x
              244..292, i.e. a small square laid over where both quads are     -> #c83c1e

Both cameras look straight down -Z at the height of the two quads' middle
(y = 0.08); camera B is 0.12 units to the right of camera A.  The arithmetic
below is the engine's own (Camera::ViewMatrix and Camera::ProjMatrix, FOV 0.6435,
an 800x600 frame buffer): with tan(0.6435 / 2) = 1/3 the projection maps one
world unit at one unit of distance onto 600 / (2 * 1/3) = 900 columns, and NDC
comes back to pixels as x = (ndc_x + 1) * 400, y = (ndc_y + 1) * 300.  Both
quads are centred on the camera axis, so they sit symmetrically about 400:300,
and every edge here is an exact number of columns.

  A) camera (0, 0.08, 1.2):  target 1.2 away, occluder 0.6
       target   covers columns 340..460, rows 240..360   (0.08 units at 1.2 -> 60)
       occluder covers columns 340..460, rows 240..360   (0.04 units at 0.6 -> 60)
     The occluder is half again as near and half the size, so the two silhouettes
     coincide exactly and the nearer one wins everywhere: the target is behind
     the occluder at every one of its texels, and the frame holds nothing else.
     - 400:300 the target's own centre -> #285a8c (the occluder is in the way)
     - 445:300 the occluder's body     -> #285a8c
     - 360:270 the marker              -> #c83c1e (2D over the nearer quad)
     - 600:300 outside both silhouettes -> #000000 (nothing else was drawn)

  B) camera (0.12, 0.08, 1.2):  0.12 units to the right, same height, same
     distances, so the sideways shift is all there is - and it is a different
     size for each quad, 0.12 * 900 / 1.2 = 90 columns for the target against
     0.12 * 900 / 0.6 = 180 for the occluder:
       target   covers columns 250..370, rows 240..360
       occluder covers columns 160..280, rows 240..360
     Now they only overlap from column 250 to 280, so the occluder hides that
     strip and the target reappears over the 90 columns to its right - including
     its own centre, which is what camera A could never show:
     - 325:300 the part of the target the occluder no longer covers -> #c83c1e
     - 265:300 inside the overlap: nearer quad still wins           -> #285a8c
     - 200:300 the occluder's body on its own                       -> #285a8c
     - 360:270 the marker, still at the same window pixels, now over
       the target instead of over the occluder                      -> #c83c1e
     - 600:300 outside both                                         -> #000000

Nothing but re-projecting every sprite through the new camera produces those two
column ranges: a scene baked once for camera A would still have both quads at
340..460, and the 2D marker - which is exactly what a Sprite2D is now, window
numbers 350, 244 and a zoom, a 48x48 patch that no camera move can budge - holds
still while the 120 column box whose centre moved 90 columns when the camera
moved 0.12 units slides under it.

Run it once per camera, so each screenshot is that run's last frame:

    ./build/Project1 --no-audio --max-frames 35 --screenshot /tmp/d_front.png tests/test_depth3d.py
    ./build/Project1 --no-audio --max-frames 100 --screenshot /tmp/d_side.png  tests/test_depth3d.py

The script quits at PGSS_TEST_FRAMES (default 100) and the camera jumps from A to
B on frame 40, so the first run stops while camera A is still set.  The run prints
every sample point, the colour it has to come back as and the command that reads
them; the two fixture files hold exactly those two colours.

Environment knobs (all optional):
    PGSS_TEST_FRAMES   frames to run before quitting (default 100)
    PGSS_TEST_SIDE     "x y z" for camera B     (default 0.12 0.08 1.2)
"""

import os

import PGSS
from src.PGSSLinker import Camera, Display, Sprite2D, Sprite3D

FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "100"))
SIDE_CAM = tuple(float(v) for v in os.environ.get(
    "PGSS_TEST_SIDE", "0.12 0.08 1.2").split())
MOVE_AT = 40                       # the frame the camera jumps to B

FLAT = "tests/assets/flat.png"     # 16x16, every texel #285a8c, fully opaque
TINT = "tests/assets/tint.png"     # 16x16, every texel #c83c1e, fully opaque

# Both cameras look straight down -Z at the height of the two quads' middle, so
# every silhouette is centred on the frame buffer; B is SIDE_CAM.
MIDDLE_Y, CAMERA_Z = 0.08, 1.2
FRONT_CAM = (0.0, MIDDLE_Y, CAMERA_Z)

TARGET_Z = 0.0                     # target anchored (bottom centre) at the origin
OCCLUDER_Z = 0.6                   # 0.6 units in front of the target

# 16 texels * PG_SPRITE3D_UNIT (0.01) = 0.16 units for the target.  DepthScaler
# 0.5 makes the occluder 0.08 units, half as big at half the distance, which is
# what makes the two silhouettes coincide when the camera looks straight at them.
OCCLUDER_SCALER = 0.5

# The 2D marker: 16 texels at zoom 3 = 48x48 window pixels over both silhouettes.
MARKER_X, MARKER_Y, MARKER_ZOOM = 350, 244, 3.0

MID_ROW = 300                      # row of both quads' middle in both cameras

_TARGETS = (
    ("A", FRONT_CAM, 35, "/tmp/d_front.png"),
    ("B", SIDE_CAM, 100, "/tmp/d_side.png"),
)

# label, column, row, colour that has to show there, where it comes from, why
_SAMPLES = {
    "A": [
        ("target centre", 400, MID_ROW, FLAT, "the occluder",
         "the two silhouettes coincide and this quad is the nearer one, so every "
         "texel of the target behind it is thrown away by the depth test"),
        ("occluder body", 445, MID_ROW, FLAT, "the occluder",
         "inside its silhouette, 15 columns clear of its edge"),
        ("marker", 360, 270, TINT, "the marker",
         "the orthographic quad is drawn after the whole 3D family"),
        ("empty frame", 600, MID_ROW, "#000000", "nothing",
         "outside both silhouettes: the frame is cleared to black and nothing "
         "else is drawn here"),
    ],
    "B": [
        ("target slice", 325, MID_ROW, TINT, "the target",
         "target 250..370, occluder 160..280: from column 280 on nothing stands "
         "between the camera and the target any more"),
        ("overlap", 265, MID_ROW, FLAT, "the occluder",
         "inside both silhouettes, and this one is nearer"),
        ("occluder body", 200, MID_ROW, FLAT, "the occluder",
         "its left edge moved 180 columns, twice what the target's moved, because "
         "it is half as far from the camera"),
        ("marker", 360, 270, TINT, "the marker",
         "unmoved in window pixels, and now it covers the target instead of the "
         "occluder"),
        ("empty frame", 600, MID_ROW, "#000000", "nothing",
         "still outside both silhouettes"),
    ],
}

_sprites = None                    # the scene is built on the first frame only


def _setCamera(position):
    Camera.X, Camera.Y, Camera.Z = position
    Camera.Yaw, Camera.Pitch = 0.0, 0.0


def main():
    """One frame of the test: build the scene once, then move the camera."""
    global _sprites
    if _sprites is None:
        Display.Brightness = 1.0
        _setCamera(FRONT_CAM)

        target = Sprite3D(bitmap=TINT, x=0.0, y=0.0, z=TARGET_Z)
        occluder = Sprite3D(bitmap=FLAT, x=0.0, y=0.04, z=OCCLUDER_Z)
        occluder.DepthScaler = OCCLUDER_SCALER
        marker = Sprite2D(bitmap=TINT, x=MARKER_X, y=MARKER_Y, z=0.0,
                          zoom=MARKER_ZOOM)
        _sprites = (target, occluder, marker)

        print("depth test: Sprite3D target %.3f units at the origin, occluder "
              "Sprite3D %.3f units centred on it %.2f units nearer, marker "
              "Sprite2D %dx%d px at (%d, %d)"
              % (target.Height, occluder.Height, OCCLUDER_Z,
                 int(marker.Width), int(marker.Height), MARKER_X, MARKER_Y))
        print("  colours: %s -> #c83c1e, %s -> #285a8c, the cleared frame -> "
              "#000000" % (TINT, FLAT))
        print("  check either fixture with: python3 tools/pngstats.py FILE --pixel 8:8")
        print("  camera A %s for frames 1..%d, camera B %s from frame %d on"
              % (FRONT_CAM, MOVE_AT - 1, SIDE_CAM, MOVE_AT))
        for name, position, stop, shot in _TARGETS:
            print("  camera %s %s -> %s (stop that run with --max-frames %d)"
                  % (name, position, shot, stop))
            for label, col, row, colour, drawn, why in _SAMPLES[name]:
                print("    pixel %d:%d must be %s (%s) - %s" % (col, row, colour, drawn, why))
            print("    read them: python3 tools/pngstats.py %s --pixel %s"
                  % (shot, ",".join("%d:%d" % (c, r)
                                   for _, c, r, _, _, _ in _SAMPLES[name])))

    frame = int(Display.Frame)
    if frame == MOVE_AT:
        _setCamera(SIDE_CAM)
        print("  frame %d: camera moved to %s; every sprite has to be re-projected, "
              "the 2D marker must not move" % (MOVE_AT, SIDE_CAM))
    if frame >= FRAMES:
        Display.Quit(0)            # the engine writes the last frame out
    return 0
