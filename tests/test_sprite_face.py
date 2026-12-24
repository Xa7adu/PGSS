"""Checks the Sprite3D Face flag.

Every Sprite3D — whether it shows a bitmap as a billboard or a glTF file as a
model — used to orient itself by its mode alone: a picture always turned to face
the viewer, a model always stood fixed in the world.  The Face flag (PG_SPRITE_FACE
= 27, added in PGSS 2.3) lets either mode be pinned either way:

    FACE_AUTO    the old behaviour: picture -> faces the viewer, model -> fixed
    FACE_CAMERA  either mode turns to face the viewer, like a billboard
    FACE_WORLD   either mode stays put in the world, however the camera moves

Reading Face answers which way the sprite really turns right now (FACE_CAMERA or
FACE_WORLD, never FACE_AUTO).  The got/must lines check the answers the engine
gives about the flag; the pixel lines check that it really changes what is drawn.

Two scenes are run, each with the camera on the far side (yaw 180) looking back
along +Z, because only a moved camera shows the difference between "faces the
viewer" and "fixed in the world".  The billboard scene stands tests/assets/
quads.png — 16x16 texels in four quadrants, blue top left, red top right — at the
origin, 4 m on a side, camera (0, 2, -2).  Pinned FACE_WORLD a picture keeps the
orientation its coordinates describe, so seen from the far side its quarters read
swapped left-for-right; a picture that faces the viewer (FACE_AUTO on a billboard,
or FACE_CAMERA on either mode) still shows its front, so its quarters read the
other way round.  The model scene stands tests/assets/model_uv.gltf — two unit
quads facing +Z, red top left — camera (0, 0, -2).  A model left on FACE_AUTO, or
pinned FACE_WORLD, stays fixed in the world, so from behind it shows its back with
cyan where the front had red; FACE_CAMERA turns it round to the viewer.  A model's
FACE_AUTO is exactly FACE_WORLD — the old fixed answer a script that never touched
the flag already got — so the flag never silently repaints what used to happen.

tools/checktests.py turns each documented run into a screenshot and checks its got/
must lines and its pixel lines (with tools/pngstats.py):

    PGSS_TEST_FACE=auto        ./build/Project1 --max-frames 8 --screenshot /tmp/face_auto.png        tests/test_sprite_face.py
    PGSS_TEST_FACE=world       ./build/Project1 --max-frames 8 --screenshot /tmp/face_world.png       tests/test_sprite_face.py
    PGSS_TEST_FACE=camera      ./build/Project1 --max-frames 8 --screenshot /tmp/face_camera.png      tests/test_sprite_face.py
    PGSS_TEST_FACE=model_auto  ./build/Project1 --max-frames 8 --screenshot /tmp/face_model_auto.png  tests/test_sprite_face.py
    PGSS_TEST_FACE=model_world ./build/Project1 --max-frames 8 --screenshot /tmp/face_model_world.png tests/test_sprite_face.py
    PGSS_TEST_FACE=model_camera ./build/Project1 --max-frames 8 --screenshot /tmp/face_model_camera.png tests/test_sprite_face.py

    python3 tools/pngstats.py /tmp/face_auto.png        --pixel 540:140,260:140   # red then blue (front)
    python3 tools/pngstats.py /tmp/face_world.png       --pixel 540:140,260:140   # blue then red (back)
    python3 tools/pngstats.py /tmp/face_model_auto.png  --pixel 287:262,437:262   # cyan then green (back)
    python3 tools/pngstats.py /tmp/face_model_camera.png --pixel 287:262,437:262  # red then magenta (front)
"""

import os

import PGSS
from src.PGSSLinker import (Camera, Display, FACE_AUTO, FACE_CAMERA, FACE_WORLD,
                            Sprite3D)

MODE = os.environ.get("PGSS_TEST_FACE", "auto").lower()
FRAMES = int(os.environ.get("PGSS_TEST_FRAMES", "8"))

QUADS = "tests/assets/quads.png"     # 16x16 texels, four 8x8 quadrants
FIXTURE = "tests/assets/model_uv.gltf"   # two unit quads side by side in XY, facing +Z
BLUE = "#285a8c"     # quads.png top left
RED = "#c83c1e"      # quads.png top right

# MODEL: the flag turns a model too.  The fixture is two unit quads laid side by
# side in the XY plane facing +Z, 2 m wide by 1 m tall, its left quad painting
# red top left and the right quad cyan top right (the pictures test_model3d uses).
# The camera orbits to behind it at (0, 0, -2) yaw 180 so it looks back along +Z.
# Left FACE_AUTO a model is fixed in the world, so from behind it keeps the layout
# its coordinates describe and the quarters read swapped left for right (cyan now
# top left).  FACE_CAMERA turns the model round to the viewer, so it shows its
# front again and red is top left.  FACE_WORLD reads exactly what FACE_AUTO does -
# a model's AUTO default is FACE_WORLD, the answer a script that never touched the
# flag already got - so the flag never silently repaints what used to happen.
# (samples read off the screenshot with tools/pngstats.py; texel centres, no AA)
_SAMPLES = {
    "auto":   [(540, 140, RED, "quad upper right, front: red"),
               (260, 140, BLUE, "quad upper left, front: blue")],
    "camera": [(540, 140, RED, "quad upper right, front: red"),
               (260, 140, BLUE, "quad upper left, front: blue")],
    "world":  [(540, 140, BLUE, "quad upper right, seen from the back: blue"),
               (260, 140, RED, "quad upper left, seen from the back: red")],
    "model_auto":   [(287, 262, "#00ffff", "top left, fixed: seen from the back, cyan"),
                     (437, 262, "#00ff00", "top right, fixed from back: green")],
    "model_world":  [(287, 262, "#00ffff", "top left, pinned world: same as fixed"),
                     (437, 262, "#00ff00", "top right, same as fixed")],
    "model_camera": [(287, 262, "#ff0000", "top left, turned to viewer: front, red"),
                     (437, 262, "#ff00ff", "top right, front: magenta")],
}

MODEL_MODE = MODE.startswith("model")

_state = {"quad": None, "model": None, "checked": False, "fails": 0}


def _check(name, got, want):
    ok = got == want
    if not ok:
        _state["fails"] += 1
    print("%s: got %r must be %r [%s]"
          % (name, got, want, "ok" if ok else "FAIL"))


def _build():
    if MODEL_MODE:
        # behind the fixture (0, 0, -2), yaw 180 so it looks back along +Z at the
        # two quads standing at the origin (their bottom edge at world y 0).  Left
        # FACE_AUTO a model is fixed in the world, so from here it shows its back;
        # FACE_CAMERA turns it to the viewer so it shows its front again.
        Camera.X, Camera.Y, Camera.Z = 0.0, 0.0, -2.0
        Camera.Yaw, Camera.Pitch = 3.141592653589793, 0.0
        Camera.Fov = 1.5707963267948966
        Display.Brightness = 1.0
        model = Sprite3D(bitmap=FIXTURE, x=0.0, y=-0.5)
        model.Face = (FACE_CAMERA if MODE == "model_camera" else FACE_AUTO)
        return model

    Camera.X, Camera.Y, Camera.Z = 0.0, 2.0, -2.0
    Camera.Yaw, Camera.Pitch = 3.141592653589793, 0.0
    Camera.Fov = 1.5707963267948966
    Display.Brightness = 1.0

    # A quad 16 texels wide and tall at zoom 25 is 4 m on a side; anchored by its
    # bottom centre, it is lifted by half its height so it sits centred in frame.
    quad = Sprite3D(bitmap=QUADS, x=0.0, y=2.0 - 2.0, zoom=25.0)
    quad.Y = 0.0                       # bottom centre at world y 0, centred by camera y 2

    if MODE == "camera":
        quad.Face = FACE_CAMERA
    elif MODE == "world":
        quad.Face = FACE_WORLD
    else:
        quad.Face = FACE_AUTO          # default: a billboard faces the viewer
    return quad


def main():
    if _state["quad"] is None:
        _state["quad"] = _build()
    frame = int(Display.Frame)
    if frame == 2 and not _state["checked"]:
        sprite = _state["quad"]

        # Reading Face answers which way it really turns; AUTO is never the
        # answer - it hands the choice back to the sprite's mode, so a billboard
        # on AUTO answers CAMERA and a model on AUTO answers WORLD.
        auto_answer = FACE_WORLD if MODEL_MODE else FACE_CAMERA
        sprite.Face = FACE_AUTO
        _check("AutoReadsMode", sprite.Face, auto_answer)
        sprite.Face = FACE_CAMERA
        _check("CameraPinned", sprite.Face, FACE_CAMERA)
        sprite.Face = FACE_WORLD
        _check("WorldPinned", sprite.Face, FACE_WORLD)

        # A value outside the three known ones is refused; the last good answer
        # (the orientation in force) stands.
        sprite.Face = FACE_WORLD
        sprite.Face = 99
        _check("BadValueKeepsWorld", sprite.Face, FACE_WORLD)
        sprite.Face = FACE_CAMERA
        sprite.Face = -5
        _check("BadValueKeepsCamera", sprite.Face, FACE_CAMERA)

        # A model and a billboard share the flag but differ in its AUTO default,
        # which is exactly the historical behaviour each mode had before PGSS 2.3.
        sprite.Face = FACE_AUTO
        _check("AutoReadsModeAgain", sprite.Face, auto_answer)

        if _state["fails"]:
            print("sprite_face: %d engine answer(s) wrong" % _state["fails"])
        _state["checked"] = True

        # Put the sprite back the way this run's screenshot shows it.  A model's
        # FACE_AUTO is FACE_WORLD, so model_auto is left on AUTO (what a script
        # that never touched the flag gets) while model_world is pinned the same.
        _RESET = {
            "auto": FACE_AUTO, "camera": FACE_CAMERA, "world": FACE_WORLD,
            "model_auto": FACE_AUTO, "model_camera": FACE_CAMERA,
            "model_world": FACE_WORLD,
        }
        sprite.Face = _RESET[MODE]

    if frame == 2:
        if MODEL_MODE:
            m = _state["quad"]
            print("run mode=%s: two-quad model 2 m wide at origin, camera "
                  "(0, 0, -2) yaw 180, ModelTriangles %d ModelWidth %d "
                  "ModelHeight %d TexWidth %d Face %d"
                  % (MODE, m.ModelTriangles, m.ModelWidth, m.ModelHeight,
                     m.TexWidth, m.Face))
        else:
            print("run mode=%s: quad at origin zoom 25, camera (0, 2, -2) yaw 180" % MODE)
        for col, row, colour, where in _SAMPLES[MODE]:
            print("pixel %d:%d must be %s (%s)" % (col, row, colour, where))

    if frame >= FRAMES:
        Display.Quit(0)
    return 0
