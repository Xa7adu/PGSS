"""Checks the model path against the repository's resource/NoelCap.glb.

The camera stands at (0, 0, 2) looking down the -z axis with a 90 degree
vertical field of view on an 800x600 window, so at the depth the sprites live
at one metre measures 150 pixels.  A model sprite answers its own numbers:
the triangle count, and the width, height and depth of its bounding box in
the engine's hundredth-of-a-metre units.  NoelCap is 1.0303 m wide, 1.5342 m
tall and 0.6654 m deep over 128 triangles, so the sprite answers 103.030 by
153.416 by 66.542, and TexWidth answers 512 because the model's one picture,
its texture atlas, is 512x512.  A plain billboard sprite answers 0 for the
three dimensions and 2 triangles, and a sprite pointed at a model file the
engine cannot find answers 2 triangles, 0 and 0 without raising.

The pixel lines name what should be at a spot of the last frame: the hat's
own red cloth and pale fur - which can only come from the atlas - the white
sheet standing behind the hat, and the dark backdrop.  tools/checktests.py
turns them into "pixel COLUMN:ROW must be #COLOR" lines and checks each one
against the screenshot with tools/pngstats.py:

    build/Project1 --no-audio --max-frames 8 --screenshot /tmp/m3d_cap.png \\
        tests/test_model3d_cap.py
    python3 tools/pngstats.py /tmp/m3d_cap.png --pixel 400:190,438:240,\\
        400:352,300:120,357:350,500:250,60:300,740:500
"""

import PGSS
from src.PGSSLinker import Camera, Display, Sprite3D

CAP = "resource/NoelCap.glb"
SOLID = "tests/assets/solid.png"
FRAMES = 8

# column, row, expected colour, what the render paints there
_SAMPLES = [
    (400, 190, "#ef2305", "the red cloth of the hat's crown"),
    (438, 240, "#ef2305", "the same red further down the crown"),
    (400, 352, "#eafcff", "the pale fur trim along the brim"),
    (300, 120, "#ffffff", "the white sheet standing behind the hat"),
    (357, 350, "#000000", "a dark crease inside the hat's silhouette"),
    (500, 250, "#000000", "the dark backdrop beside the hat"),
    (60, 300, "#000000", "the dark backdrop far to the left"),
    (740, 500, "#000000", "the dark backdrop in the lower corner"),
]

_sprites = None
_checked = False
_fails = 0


def _check(name, got, want):
    """Report one engine answer the way tools/checktests.py reads it."""
    global _fails
    ok = abs(float(got) - float(want)) < 1e-6
    if not ok:
        _fails += 1
    print("%s: got %g must be %g [%s]" % (name, got, want, "ok" if ok else "FAIL"))


def main():
    """One frame of the test: build the scene once, then hold it steady."""
    global _sprites, _checked, _fails
    if _sprites is None:
        Camera.X, Camera.Y, Camera.Z = 0.0, 0.0, 2.0
        Camera.Yaw, Camera.Pitch = 0.0, 0.0
        Camera.Fov = 1.5707963267948966
        Display.Brightness = 1.0

        # The hat stands on its bottom centre, so at y = -0.49 its crown
        # rises past the top edge of the white sheet behind it.  The sheet is
        # pushed away from the camera so it occludes nothing in front of the
        # hat; it only proves a plain billboard still draws a picture.
        hat = Sprite3D(bitmap=CAP, x=0.0, y=-0.49)
        sheet = Sprite3D(bitmap=SOLID, x=0.0, y=0.75, zoom=10.0)
        sheet.ZoomZ = -10.0
        billboard = Sprite3D(bitmap=SOLID, x=2.2, y=-0.6)
        missing = Sprite3D(bitmap="tests/assets/no_such_model.glb", x=-2.4, y=-0.6)
        _sprites = (hat, sheet, billboard, missing)

        print("model: %s at (0, -0.49), white sheet billboard at (0, 0.75) "
              "zoom 10 pushed to z = -10, plain billboard at (2.2, -0.6), "
              "missing model at (-2.4, -0.6)" % CAP)
        for col, row, colour, where in _SAMPLES:
            print("pixel %d:%d must be %s (%s)" % (col, row, colour, where))
        print("  read them: python3 tools/pngstats.py /tmp/m3d_cap.png --pixel %s"
              % ",".join("%d:%d" % (c, r) for c, r, _, _ in _SAMPLES))

    frame = int(Display.Frame)
    if frame == 2 and not _checked:
        hat, sheet, billboard, missing = _sprites
        # The engine keeps a model's own numbers: triangles, bounding box in
        # hundredths of a world unit, and the first picture's size.
        _check("ModelTriangles", hat.ModelTriangles, 128)
        _check("ModelWidth", hat.ModelWidth, 103.03013610839844)
        _check("ModelHeight", hat.ModelHeight, 153.41578674316406)
        _check("ModelDepth", hat.ModelDepth, 66.54219055175781)
        _check("TexWidth", hat.TexWidth, 512)
        _check("TexHeight", hat.TexHeight, 512)

        # The dimensions answer a question about the model, not about the
        # sprite, so writing to them is a mistake the engine refuses.
        refused = 0
        try:
            hat.ModelHeight = 3.0
        except AttributeError:
            refused = 1
        _check("ModelHeightReadOnly", refused, 1)

        # A plain billboard keeps answering the old billboard questions:
        # two triangles for its quad, and its own picture's size.
        _check("BillboardTriangles", billboard.ModelTriangles, 2)
        _check("BillboardModelWidth", billboard.ModelWidth, 16)
        _check("BillboardTexWidth", billboard.TexWidth, 16)

        # A sprite pointed at a model the engine cannot find still draws, as
        # a billboard without a picture.
        _check("MissingModelTriangles", missing.ModelTriangles, 2)
        _check("MissingModelWidth", missing.ModelWidth, 0)
        _check("MissingTexWidth", missing.TexWidth, 0)
        _checked = True
    if frame >= FRAMES:
        if _fails:
            print("model_cap: %d engine answer(s) wrong" % _fails)
        Display.Quit(0)            # the engine writes the last frame out
    return 0
