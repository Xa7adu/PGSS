# Using the PGSS Engine

**PGSS** — *Python Game Scripting System* — is a small 2D/3D game engine for Linux
(x86_64).  The engine itself is a C++ executable (`Project1`) with an embedded
Python interpreter and a Vulkan renderer.  **Your game is Python**: you write
`.py` files, drop them in `src/`, point the player at your script, and it runs.

Everything you can put on screen is a *sprite*.  There are exactly two kinds —
`Sprite2D` (window pixels, always drawn in front) and `Sprite3D` (world units,
seen through a camera) — and a handful of global services (`Camera`, `Audio`,
`Movie`, `Display`, `Input`).  The whole API is plain attributes and a few small
methods; there is no scene graph, no resource manager, no event queue to fight.

This document is written for the person who wants to **make a game with the
engine** (that means: add `.py` files to `src/`).  Sections 1–9 are the game
developer's path; §10 explains how the package is published for distribution;
§11–12 are for people who want to build or hack the C++ side; §13 collects
common questions and troubleshooting, §14 extends the engine in C++, and §15
states the license and the special grant that lets a game built with PGSS
carry its own terms.

---

## Table of contents

1. [Quick start: run the demo](#1-quick-start-run-the-demo)
2. [How a game script works](#2-how-a-game-script-works)
3. [Adding your own files to `src/`](#3-adding-your-own-files-to-src)
4. [The two-pipeline rule](#4-the-two-pipeline-rule)
5. [API reference](#5-api-reference)
6. [Assets: paths and formats](#6-assets-paths-and-formats)
7. [Player command line](#7-player-command-line)
8. [A complete small game, annotated](#8-a-complete-small-game-annotated)
9. [Gotchas and limits](#9-gotchas-and-limits)
10. [Publishing your game (publish.sh)](#10-publishing-your-game-publishsh)
11. [Building the engine from source](#11-building-the-engine-from-source)
12. [Testing](#12-testing)
13. [FAQ / troubleshooting](#13-faq--troubleshooting)
14. [Extending the engine itself (C++)](#14-extending-the-engine-itself-c)
15. [License and the special grant](#15-license-and-the-special-grant)

---

## 1. Quick start: run the demo

### 1a. From the source tree

You need Debian/Ubuntu-ish Linux x86_64 with working `apt` download access, a
Vulkan 1.2 capable GPU, and a desktop (X11 or Wayland).  No root privileges are
required — the setup scripts unpack everything they need into `deps/`.

```bash
scripts/setup_deps.sh      # .venv/ (cmake+ninja) + deps/usr (GLFW, GLM, FFmpeg,
                           # OpenAL, glslangValidator, ... unpacked from .debs)
scripts/setup_python.sh    # deps/python: a minimal, pruned CPython 3.14 built
                           # from source (this one compiles; it takes a few minutes)
cmake -B build && cmake --build build
./build/Project1           # runs src/PGSSMain.py -> the demo scene
```

Move the camera with the **arrow keys** (Left/Right turn, Up/Down fly), **W/S**
tilt, **a** fires a sound effect, **m** pauses/resumes the movie, **h** toggles
the HUD, **q** or **Escape** quits.  `./build/Project1 -h` lists the player's
options (§7).  The build records RPATHs pointing into `deps/`, so the binary
just runs from the tree without sourcing any environment file.

### 1b. From a published package

`publish.sh` (see §10) produces a self-contained zip — e.g.
`dist/Project1-5f72d7b-linux-x86_64.zip` — that runs on any x86_64 Linux
distribution:

```bash
unzip Project1-<rev>-linux-x86_64.zip
cd Project1-<rev>-linux-x86_64
./run.sh                          # runs src/PGSSMain.py (the demo)
./run.sh --script src.MyScene     # run your own script instead
./run.sh -h                       # player options
```

`run.sh` only sets `LD_LIBRARY_PATH` and `PYTHONHOME` and then starts
`bin/Project1`; every argument passes straight through.  Sourcing `env.sh`
instead gives your own shell the same variables (and puts the packed
`python3.14` on `PATH` so you can syntax-check scripts against the exact
interpreter the game runs on).

What the host machine must provide: glibc at least as new as the build host
(see `BUILD-INFO.txt` in the package), a Vulkan loader + GPU driver
(`libvulkan.so.1` is deliberately *not* packed so it does not shadow the host's
ICD), a desktop session with `libxkbcommon` (plus `libwayland-client` on
Wayland), and optionally sound.  `xvfb-run ./run.sh --hidden ...` works
headless.  `libstdc++`/`libgcc_s` ride along in `lib/`, so an older GCC runtime
is fine.

---

## 2. How a game script works

### 2a. The frame contract: `main()`

The player imports one module — `src/PGSSMain.py` by default, or the script you
name on the command line — and calls its module-level `main()` **once per
frame**, after window events have been pumped and before the frame is prepared
and presented:

* `main()` returns `0` (or `None`) → the game keeps running.
* `main()` returns a non-zero integer, or the script calls `Display.Quit(code)`
  → the frame loop ends and that code becomes the player's exit status.
* An exception escapes `main()` → the screen goes black, the traceback is shown
  in the window, and the window stays frozen on it; closing the window ends the
  game with exit code 1.

`src/PGSSMain.py` is intentionally a two-thing file: it holds the current scene
and drives it.  Swap that file (or make your own entry script) and you have
swapped the whole game:

```python
# src/PGSSMain.py (as shipped)
from src.PGSSLinker import Scene
from src.Scene import Scene_Title

def main():
    if Scene.curr_scene is None:
        Scene.curr_scene = Scene_Title()
    else:
        Scene.curr_scene.Main()
    return 0
```

There is no separate "game object" — module state, `Scene` subclasses, and
closure state in helper modules are all the persistence you get, and they all
survive from frame to frame because the interpreter is embedded, not restarted.

### 2b. The scene skeleton: `Scene`

`src/PGSSLinker.py` exports a tiny `Scene` class (kept compatible with PGSS 1.1
scripts).  Every scene subclasses it, calls `Scene.__init__(self)` first thing,
and overrides `Update()`:

```python
class Scene_Title(Scene):
    def __init__(self):
        Scene.__init__(self)          # this line must be present
        self.sprite = Sprite2D(text="Hello", x=16, y=12)

    def Update(self):
        ...                           # called once per frame while fully visible
```

Driving a scene through `Scene.Main()` runs its lifecycle:

1. **fade in** — `Display.Brightness` is ramped from wherever it is up to 1.0
   at 0.05 per frame (≈20 frames); `Update()` is *not* called yet, so the scene
   is invisible while it sets itself up on the first visible frame.
2. **running** — `Update()` called every frame.
3. **fade out** — started as soon as `Scene.next_scene` is not `None`;
   brightness ramps back down to 0.0.
4. **hand-over** — `Scene.curr_scene = Scene.next_scene; Scene.next_scene = None`.

Switching scenes is therefore just:

```python
Scene.next_scene = Scene_Gameplay()     # the fade-out starts automatically
```

A scene that never calls `Scene.Main()` never fades in and `Update()` is never
called — your `main()` must drive whichever scene is current (the shipped one
does exactly that).  `Display.Brightness` is a float `0.0 .. 1.0`; scenes that
migrated from PGSS 1.1 (where it was 0..255) should set it to `0.0` in
`__init__` so the fade-in actually fades.

---

## 3. Adding your own files to `src/`

This is the extension model the engine is designed around: **game code is
Python, and Python files in the project root are importable.**

At start-up the player prepends these directories to `sys.path` (see
`AddModuleSearchPaths()` / `AddDefaultSearchRoots()` in
[src/PGSSPlayer.cpp:43-107](src/PGSSPlayer.cpp#L43-L107)):

* the current working directory,
* the executable's directory, plus `..` and `../..` above it,

— which is why `from src.PGSSLinker import ...` works both when you run
`./build/Project1` from the project root and when you run `bin/Project1` inside
an unpacked package.

So, to add your own content:

1. **Write `src/MyScene.py`** (any name you like; one scene per file is the
   house style, but nothing enforces it):

   ```python
   # src/MyScene.py
   from src.PGSSLinker import Scene, Sprite2D, Display

   class Scene_MyLevel(Scene):
       def __init__(self):
           Scene.__init__(self)
           Display.Brightness = 0.0
           self.banner = Sprite2D(text="Level 1", x=16, y=12, z=10)

       def Update(self):
           ...
   ```

   The `src` package needs no `__init__.py` — it is imported as a namespace
   package.  You may also create sub-packages (`src/actors/hero.py` →
   `from src.actors.hero import Hero`) or put helper modules anywhere on the
   search roots.

2. **Link it to the entry point.** Edit `src/PGSSMain.py` to import and run
   your scene — start it first, and/or switch to it from the demo:

   ```python
   from src.MyScene import Scene_MyLevel

   def main():
       if Scene.curr_scene is None:
           Scene.curr_scene = Scene_MyLevel()
       else:
           Scene.curr_scene.Main()
       return 0
   ```

   Or leave `PGSSMain.py` alone and name your own entry script at run time
   instead — the script argument may be a path *or* a dotted module name:

   ```bash
   ./build/Project1 src/MyMain.py
   ./build/Project1 --script src.MyMain
   ./build/Project1 tests.test_pipelines     # dotted names work for any module
   ```

   A `.py` path under a search root is converted to its dotted module name
   (`src/MyScene.py` → `src.MyScene`; `pkg/__init__.py` → `pkg`); a `.py`
   outside every root gets its own directory added to `sys.path` and is
   imported by file stem; a non-`.py` argument is taken as a module name
   verbatim ([src/PGSSPlayer.cpp:117-172](src/PGSSPlayer.cpp#L117-L172)).

3. **Keep assets where the player can find them.** Relative paths like
   `"resource/2.png"` resolve against the same search roots, case-insensitively
   (§6).  A published package ships whatever sits in `src/` and `resource/`, so
   keep your game's media inside the project tree, not in `~/...`.

**Import hygiene.** Only `from src.PGSSLinker import ...` should touch `PGSS`
(the C extension); your scenes should not import `PGSS` directly unless you
want the low-level calls (§5j).  `import PGSS` triggers `PyInit_PGSS`, and the
module expects the renderer to be up already — that is guaranteed for anything
imported from a game script, because the engine starts before the interpreter
([src/PGSSPlayer.cpp:13-16](src/PGSSPlayer.cpp#L13-L16)).

---

## 4. The two-pipeline rule

This is the engine's central design rule, and internalizing it takes ten seconds
that pay off forever (see the header comment of
[src/VKGraphics.hpp:7-42](src/VKGraphics.hpp#L7-L42)):

| | `Sprite3D` | `Sprite2D` |
|---|---|---|
| pipeline | perspective (`PIPELINE_3D`) | orthographic (`PIPELINE_ORTHO`) |
| depth | tested and written against other 3D sprites | depth buffer untouched; `Z` is only a sort key among 2D sprites |
| placement | `(X, Y, Z)` = **bottom centre** in world units, +Y up, camera looks down −Z | `(X, Y)` = **top-left pixel** in window pixels, Y grows **downwards** |
| size | 1 texel = `SPRITE3D_UNIT` (0.01) world units, before Zoom | 1 texel = 1 window pixel, before Zoom |
| drawn | first, back to front | last |

Because the orthographic family is submitted *after* the 3D family and never
touches the depth buffer, **every `Sprite2D` is guaranteed to be in front of
every `Sprite3D`, no matter where the camera is.**  That is how you build a HUD:
put the world in `Sprite3D` objects, put the meter/health/pointer-marker in
`Sprite2D` objects, and never think about occlusion between the two.  The demo
scene's `marker` sprite tracks the middle billboard as you fly past it — the
proof of the rule.

Each pipeline is instantiated once per blend mode (regular / add / subtract),
six pipeline objects in total; blend is a per-sprite choice (§5b).

---

## 5. API reference

Everything lives in `src/PGSSLinker.py` (§5j explains what it wraps).  Nothing
in that module keeps state of its own — every attribute you read or write goes
to the engine on the spot, so the engine remains the single owner of every
object, and two script objects can describe the same engine sprite without
duplicating anything.

### 5a. Quick map

| import name | what it is |
|---|---|
| `Sprite2D` | a quad in window pixels (HUD, text, spritesheet frames, pointer) |
| `Sprite3D` | a billboard or a glTF model in the 3D world |
| `Sprite` | PGSS 1.1 alias for `Sprite2D` |
| `Camera` | the one camera of the 3D pipeline (class-level service) |
| `Audio` | BGM + sound effects (class-level service) |
| `Movie` | one video file decoded into one sprite's texture (class-level service) |
| `Display` | the window: brightness, font, size, title, cursor, frame counter, close request (class-level service) |
| `Input` | keyboard / mouse buttons (`Trigger`, `Press`) |
| `Scene` | the scene skeleton (§2b) |
| `ResolvePath` | the file the engine would open for an asset path (§6a) |
| `PGSS` | the raw C extension module (rarely needed directly) |
| constants | `BLEND_*`, `PLAYSTAT_*`, `FACE_*`, `ERR_*`, `SPRITE_*`, `GRAPHICS_*`, `AUDIO_*`, `INPUT_*`, `DISPLAY_*`, `CHANNEL_*`, `SPRITE3D_UNIT`, `CAMERA_*_DEFAULT` — every id also exists with a `PG_` prefix (`PG_SPRITE_X`, …), matching `src/PGSSEnums.h` |

Services (`Camera`, `Audio`, `Movie`, `Display`) are used **through the class**,
never instantiated: there is one camera, one mixer, one window, so
`Camera.X = 5.0` just works.  Trying `Camera()` raises `RuntimeError`.  Writing
a mis-spelled attribute (`Audio.BgmVolume = ...`) raises `AttributeError` with
the list of real names instead of sticking a typo onto a process-wide service,
and writing an engine read-only attribute (`Display.Width = 800`) raises too —
window size comes from the player's `--width/--height`, not from the game.

### 5b. `Sprite2D` / `Sprite3D` — construction and shared attributes

Both classes come from one base and share everything except the few attributes
listed in their own sections:

```python
Sprite2D(bitmap=None, text=None, x=0.0, y=0.0, z=0.0,
         zoom=1.0, opacity=1.0, blend=BLEND_REGULAR)
Sprite3D(...)                          # same signature
```

Give **either** `bitmap=` (a picture/model file name, §6) **or** `text=` (a
string drawn with the current font — load one first with `Display.SetFont`),
not both (`ValueError`).  With neither, the sprite exists but shows nothing
until you assign `.Bitmap` / `.Text`.

| attribute | type | meaning |
|---|---|---|
| `X`, `Y`, `Z` | float | position (§4 for the two coordinate systems) |
| `ZoomX`, `ZoomY` | float | drawn size multiplier; **a negative value mirrors the texture** on that axis |
| `Opacity` | float | 0.0 invisible .. 1.0 opaque |
| `Blend` | int | `BLEND_REGULAR` (srcAlpha over dst), `BLEND_ADD` (glow), `BLEND_SUBTRACT` (shading) |
| `Hue` | float | hue rotation in **radians**; 2π is a full turn |
| `BrightShift` | float | per-sprite brightness, −1.0 black .. 1.0 white |
| `Bitmap` | str/None | file name shown (read/write). `Text`/`Bitmap` are one engine slot: assigning one turns the sprite into a picture/text sprite |
| `Text` | str/None | the string drawn with the current font |
| `MediaName`, `IsText` | | the raw pair behind `Bitmap`/`Text` |
| `TexWidth`, `TexHeight` | int | read-only size of the current texture in pixels |
| `SourceWidth`, `SourceHeight` | | texels actually shown (for a 2D sprite the source rect, else the texture) |
| `Width`, `Height` | | read-only size it is drawn at: window pixels for 2D, **world units** for 3D (source size × |zoom| × DepthScaler) |
| `handle` | int | read-only engine handle (what `Movie.Play` takes) |
| `is3D` | bool | class constant: `False` / `True` |
| `IsOrtho` | bool | read-only: True when the orthographic pipeline draws this sprite |

| method | meaning |
|---|---|
| `Fade(towards, step)` | move `Opacity` by `step` toward `towards`; returns `True` once it arrived — call it once per frame. `scene.banner.Fade(0.0, 0.05)` fades out over ~20 frames |
| `ShiftHue(radians)` | add an increment to `Hue` (animation idiom) |
| `close()` | delete the engine sprite now instead of at garbage collection. Sprites are owned by the Python object's lifetime: dropping the last reference (or `close()`) releases the engine handle |
| `ChangeBitmap(value, isText=None)` | PGSS 1.1 spelling: without `isText` the sprite keeps whatever mode it was in |

`repr()` gives `<Sprite2D #7 at (16.00, 12.00, 10.00)>` — the handle is handy
when you talk to `Movie` or the low-level module.

### 5c. `Sprite2D` specifics

* `OX`, `OY`, `OW`, `OH` (int, texels) — the **source rectangle** inside the
  texture; this is what makes a sprite sheet work.  A side left at 0 follows
  the texture: `OX` alone means "from that column to the right edge", `OH`
  alone means "that many rows from the top", all four 0 shows the whole
  picture.  **What you read back is the rectangle really being shown, already
  clamped inside the texture** — not necessarily the number you wrote.
* `SetSourceRect(x, y, width, height)` — the four assignments in one call.
* `Depth` — another name for `Z`; in the orthographic pipeline Z is purely a
  drawing-order sort key, larger drawn later (in front).

A classic walk-cycle frame update:

```python
CELL_W, CELL_H = 32, 48                      # 8 frames in a 256x48 strip
hero.OX = CELL_W * (frame // 6 % 8)          # 6 engine frames per animation frame
hero.OY = 0
hero.OW, hero.OH = CELL_W, CELL_H
```

### 5d. `Sprite3D` specifics

| attribute | type | meaning |
|---|---|---|
| `HorizRotate`, `VertRotate` | float, radians | spin / tilt. For a **billboard** these are the *camera's* axes (the quad lives in the viewer's frame: `VertRotate = -pi/2` lays it flat on the ground, edge-on view makes it vanish). For a **world-fixed model** they are the world's up axis and the model's own left-right axis, yaw first — the object turns in the world it stands in |
| `ZoomZ` | float | nudge along the view axis, in world units |
| `DepthScaler` | float | extra size multiplier for distant objects, 1.0 = none |
| `Face` | int | which way the object orients: `FACE_AUTO` (default — a picture faces the viewer, a model stays fixed), `FACE_CAMERA` (either mode faces the viewer), `FACE_WORLD` (either mode pinned to the world). **Read always answers the truth in force** (`FACE_CAMERA` or `FACE_WORLD`, never `AUTO`) |
| `ModelWidth`, `ModelHeight`, `ModelDepth` | float | read-only bounding box of whatever is shown, **in units of `SPRITE3D_UNIT` (0.01 world units)** — for a billboard it's the picture size, for a model the measured box. World height = `ModelHeight * ZoomY * SPRITE3D_UNIT` |
| `ModelTriangles` | int | read-only triangles drawn (2 for a billboard quad, the file's count for a model) |
| `OX/OY/OW/OH` | | read-only here: a billboard always shows the whole texture |
| `Spin(radians)` | | add an increment to `HorizRotate` — call once per frame to turn something in the world |

**Billboard vs model — one class, two modes, chosen by the file you give it:**

* A **picture** (`.png`/`.jpg`/`.bmp`) makes a billboard: a flat quad standing
  on its bottom centre at `(X, Y, Z)`, one texel per `SPRITE3D_UNIT`, so
  `resource/2.png` (127×240) is 1.27 world units wide at `Zoom 1`.  By default it
  always turns to face the viewer.
* A **`.glb`/`.gltf`** path makes a model: the file's own triangles standing on
  their bottom centre, **one model unit to one world unit** before Zoom, fixed
  in the world however the camera moves (until you set `Face`).  The shipped
  `resource/NoelCap.glb` is 128 triangles, 1.53 world units tall at Zoom 1
  (`ModelHeight` reads 153.4 — texel units, see above).

### 5e. `Camera`

Right-handed system, **+Y up, looking down −Z** at yaw = pitch = 0; positive
`Yaw` turns right, positive `Pitch` looks up; all angles in **radians**.  Only
`Sprite3D` objects live in this space.

| attribute | default | meaning |
|---|---|---|
| `X`, `Y`, `Z` | engine default `(0, 0, 8)` | camera position |
| `Yaw`, `Pitch` | 0.0 | orientation |
| `Fov` | `CAMERA_FOV_DEFAULT` = 0.6435 (≈36.9°) | **vertical** field of view |
| `Near`, `Far` | 0.1 / 1000.0 | clipping planes |

| method | meaning |
|---|---|
| `Turn(yaw=0.0, pitch=0.0)` | rotate by increments instead of setting |
| `MoveForward(distance)` | fly along where the camera *actually* points — yaw **and** pitch: `X += d·sin(yaw)·cos(pitch)`, `Y += d·sin(pitch)`, `Z −= d·cos(yaw)·cos(pitch)` |

Hand-writing `X`/`Z` from yaw alone is a common beginner bug — it ignores pitch,
so looking up and flying forward slid the camera sideways.  `MoveForward` is
correct; the demo scene's `fly()` shows the arrow-key idiom.

### 5f. `Display`

The window and the picture it shows (as of PGSS 2.x the former `Graphics`
service was merged into `Display` — brightness and font belong to the window
whose size and title `Display` already reported; there is no `Graphics` alias).

| attribute | r/w | meaning |
|---|---|---|
| `Brightness` | w | whole-window brightness 0.0 black .. 1.0 normal (the scene fade drives this) |
| `Font`, `FontSize` | w/r | font file + point size used by text sprites; `""` unloads. Assigning `Font` keeps the size in use; `SetFont(name, size=16)` sets both in one call |
| `Title` | w | window title |
| `Close` | r/w | read: 1 when the user pressed the window close button; write 1 to ask the engine to close |
| `Width`, `Height` | r | frame-buffer size in pixels — follows a window resize, so 2D sprites positioned relative to them do too |
| `FPS` | r | smoothed frames per second |
| `Frame`, `Time` | r | frames drawn so far; seconds since start-up |
| `PointerX`, `PointerY` | r | cursor position in frame-buffer pixels |

| method | meaning |
|---|---|
| `SetFont(name, size=16)` | load font + set point size at once |
| `Size()` | `(Width, Height)` |
| `Quit(code=0)` | stop the frame loop; the player exits with `code` |

Text sprites need a font first — the demo idiom is
`Display.SetFont("resource/freesans.ttf", 28)` in `__init__` (guarded by
`if not Display.Font`).  System fonts under `/usr/share/fonts` also resolve, so
e.g. `Display.SetFont("DejaVuSans", 24)` works on hosts that have it.

### 5g. `Audio`

OpenAL-mixed; silent on a machine with no sound device (and `--no-audio` skips
audio entirely).  Both BGM and sound effects are decoded fully into memory so
they can loop without seeking.

| member | kind | meaning |
|---|---|---|
| `Audio.BGM` | attr (str) | background-music file name; `""` stops it. It loops |
| `Audio.BGMStat` | attr (int) | `PLAYSTAT_PLAYING` / `PLAYSTAT_PAUSED` / `PLAYSTAT_STOPPED` (write to pause/resume) |
| `Audio.BGMVolume`, `Audio.SEVolume` | attr (float) | 0.0 .. 1.0 |
| `Audio.PlaySE(name)` | method | play a sound effect once; the engine retires it when done (any audio file FFmpeg can decode — music files work as SE too) |
| `Audio.PauseBGM()` / `ResumeBGM()` / `StopBGM()` | methods | conveniences over the attributes above |

### 5h. `Movie`

There is **exactly one movie** in the engine: one video file whose decoded
frames are written into the texture of one sprite.  Frames are decoded when the
game draws them, so playback moves with the game; with a sound track the audio
stream is the master clock (lip-sync, and its own frame rate no matter how fast
the engine renders), otherwise the wall clock since `Play()` drives it.  Late
frames after a slow decode or a seek are dropped, never shown late.

| member | kind | meaning |
|---|---|---|
| `Movie.Name` | attr (str) | current movie file; `""` stops |
| `Movie.Stat` | attr (int) | `PLAYSTAT_*`; writing `PLAYSTAT_PAUSED`/`PLAYSTAT_PLAYING` pauses/resumes |
| `Movie.Time` | attr (float) | playback position in seconds; **writing seeks** |
| `Movie.Duration` | attr (float, read-only) | length of the movie |
| `Movie.Volume` | attr (float) | 0.0 .. 1.0 |
| `Movie.Sprite` | attr (int) | handle of the sprite receiving frames |
| `Movie.Play(name, sprite)` | method | takes a sprite **object** (or a raw handle), targets it, loads the file, starts playing |
| `Movie.Stop()` | method | `Name = ""` |

`Stat` reads `PLAYSTAT_PLAYING` **only if the file really opened** — a missing
file shows up as `Stat == PLAYSTAT_STOPPED` with `Name == ""`, not as an
exception.  A movie sprite is an ordinary sprite (usually a `Sprite3D`
billboard, as in the demo; a 2D target works for a HUD cutscene), so you can
`Zoom`/`Hue`/`Fade` it while it plays.  Starting a second movie retargets the
one device — animate multi-screen video by re-`Play()`ing per scene.

### 5i. `Input`

Two semantics, both keyed by a friendly name or an integer:

```python
if Input.Trigger("space"):      # press-count SINCE THE LAST READ — fires once
    hero.Jump()                 #   per keypress even if the key stays down
if Input.Press("Up"):           # 1 for as long as held — movement code
    hero.walk()
```

`Input.Key(name)` maps the names below; single characters become their
lower-case ASCII code (the PGSS 1.1 rule), integers pass through — so letters,
digits and punctuation need no table.  Anything else raises `KeyError`.

| names | ids |
|---|---|
| `mouse_left` / `mouse_right` / `mouse_middle` | 0 / 1 / 2 |
| `left` / `up` / `right` / `down` | 23 / 24 / 25 / 26 |
| `backspace`, `tab`, `enter`=`return`, `escape`=`esc`, `space` | 8, 9, 13, 27, 32 |
| `shift`=`shift_left`, `control`=`control_left` | 349, 350 |
| `shift_right`, `control_right` | 351, 352 |

(Those are plain GLFW key codes — every other GLFW code, i.e. every other
keyboard character, is reachable via its ASCII value or as a single char.)

### 5j. The raw `PGSS` module (low level)

`src/PGSSLinker.py` is *just* a wrapper: the engine (the C++ `PGSS` extension
module, [src/PGSS.cpp](src/PGSS.cpp)) addresses every attribute by an integer
id from [src/PGSSEnums.h](src/PGSSEnums.h), with one function per attribute
type.  The linker re-exports all those constants (both plain and `PG_`-prefixed
spellings) and adds the tuning constants a C enum cannot hold
(`SPRITE3D_UNIT = 0.01`, `CAMERA_FOV_DEFAULT = 0.6435`,
`CAMERA_NEAR_DEFAULT = 0.1`, `CAMERA_FAR_DEFAULT = 1000.0`).

You normally never see this layer, but it is there when you need something no
wrapper exposes:

| function | signature |
|---|---|
| `PGSS.PGenSprite` | `(is3d) -> handle` (1 = 3D, 0 = orthographic) |
| `PGSS.PDelSprite` | `(handle)` — release a sprite |
| `PGSS.PClearSprite` | `()` — **delete every sprite**, engine-side |
| `PGSS.PGetSpritef/i/S` | `(id, handle) -> float / int / str` — the sprite getters |
| `PGSS.PSetSpritef/i/S` | `(id, handle, value[, is_text])` — the sprite setters |
| `PGSS.PGetDevicef/i/S` | `(id[, key]) -> ...` — the device getters (`INPUT_*` take a key id) |
| `PGSS.PSetDevicef/i/S` | `(id, value[, extra])` — the device setters |
| `PGSS.PGetTime` | `() -> seconds since the engine started` |
| `PGSS.PQuit` | `(code)` — end the frame loop (= `Display.Quit`) |
| `PGSS.PResolvePath` | `(path) -> str` — the file the engine would open (§6a; `ResolvePath` wraps it) |

Gotcha when you mix layers: a sprite created with `PGenSprite` and never
wrapped in a `_SpriteBase` subclass is **not** reference-counted — you must
`PDelSprite` it yourself, or it lives until `PClearSprite`/shutdown.  (And the
reverse: after `PClearSprite` the engine tolerates stale handles, so `close()`
on a GC'd Python sprite is always safe.)

Id-stability rule for anyone writing scripts against ids directly: **ids are
appended at the end, never renumbered** — ids 0–12 (sprites) and 0–6 (devices)
are inherited from PGSS 1.1 and every later attribute (2.0/2.1/2.2/2.3) was
appended ([src/PGSSEnums.h:12-14](src/PGSSEnums.h#L12-L14)).  A script written
today keeps working on a later engine.

---

## 6. Assets: paths and formats

### 6a. Path resolution

Relative asset paths are resolved **case-insensitively, component by
component**, against every search root (§3) — the project directory, the
executable's directory and up to two levels above it
([src/Util.hpp:41-49](src/Util.hpp#L41-L49)).  This is why a script may write
`"resource/FreeSans.ttf"` or `"resource/FREESANS.TTF"` and still find the
shipped `resource/freesans.ttf`, and why the package works unpacked anywhere in
the filesystem.  Absolute paths work as
always.  If nothing resolves, the engine reports the name you asked for
(quotes-what-was-asked error messages) and the sprite/movie simply fails to
load — no exception, check `Movie.Stat`/log.

A script can ask the same resolver instead of guessing at it:
`ResolvePath("resource/FreeSans.ttf")` answers with the file every loader would
open — the shipped `resource/freesans.ttf` with the full path of whichever search root held
it, spelling and all, so the name in your log or your "file not found" hint is
the one that exists.  It goes through the very function the bitmap, font, movie
and glTF loaders use ([src/Util.cpp](src/Util.cpp)), so the answer and the
behaviour cannot drift apart; nothing matched gives your string back unchanged,
which is how the engine quotes what was asked for.

House style for a project: keep game media in a project directory like
`resource/` (the demo uses exactly that; `tests/` uses `tests/assets/`), and
always use the same spelling in scripts that you use on disk — the
case-insensitivity is a safety net, not a convention to lean on (two different
real files can collide in a case-insensitive lookup).

### 6b. Formats

| kind | formats | engine path |
|---|---|---|
| pictures | **PNG, JPEG, BMP** | FFmpeg decode; PNG additionally via libpng for screenshots |
| 3D models | **glTF 2.0** — `.gltf` and `.glb` | [src/GLTF.cpp](src/GLTF.cpp); embedded textures supported; one mesh per material batch, triangles only |
| audio (BGM/SE) | **WAV, MP3, OGG** — anything FFmpeg can decode to PCM | decoded whole into memory ([src/FFCache.hpp:10-18](src/FFCache.hpp#L10-L18)) |
| movies | anything FFmpeg can demux **with a video stream** (the demo ships a raw `.avi`; mp4/mkv/… depend on your host's FFmpeg at build time) | decoded on demand ([src/Movie.hpp:11-19](src/Movie.hpp#L11-L19)) |
| fonts | **TTF** (FreeType) | game font files *or* the host's `/usr/share/fonts` |

A sprite whose `Bitmap` is a `.glb`/`.gltf` path becomes a model; every other
extension is a billboard.  Textures are uploaded per sprite; there is no atlas
system — the sprite sheet is the atlas system (source rects, §5c).

---

## 7. Player command line

From `./build/Project1 -h`
([src/PGSSPlayer.cpp:195-214](src/PGSSPlayer.cpp#L195-L214)):

```
Usage: Project1 [options] [script]

  script                 a Python game script (default: src/PGSSMain.py);
                         a path below the project directory or a dotted module name
  --script PATH          same as giving the script as the first argument
  --width N, --height N  window size in pixels (default 800x600)
  --title TEXT           window title (default "PGSS")
  --fps N                frame rate cap, 0 turns it off (default 60)
  --max-frames N         stop after N frames (default: run until the window is closed)
  --screenshot PATH      save a PNG of a frame to PATH
  --screenshot-frame N   which frame to save: -1 is the last one (default)
  --hidden               create the window without showing it
  --no-audio             do not touch the sound system
  --no-validation        do not load the Vulkan validation layer
  --verbose N            0 = errors, 1 = default, 2 = every step (default 1)
  -h, --help             this text
```

(`PGSS_VERBOSE=N` is the env form of `--verbose`.)

Practical combinations:

```bash
./build/Project1 src/MyScene.py --title "My Game" --width 1280 --height 800
./build/Project1 --max-frames 1 --screenshot title.png --hidden --no-audio
xvfb-run ./build/Project1 --hidden --max-frames 20          # headless CI
```

**Exit codes**: `0`–`N` straight from your `main()`'s return value or
`Display.Quit(code)`; `1` uncaught exception in `main()` (traceback printed,
[src/PGSS.cpp:718-722](src/PGSS.cpp#L718-L722)); `2` bad command line; `3`
engine init failed (renderer); `4` embedded interpreter failed to start; `5`
game script file not found; `6` the module failed to import; `7` module has no
callable `main()` ([src/PGSSPlayer.cpp:218-369](src/PGSSPlayer.cpp#L218-L369)).

---

## 8. A complete small game, annotated

A whole (tiny) game in one file, using exactly the pieces above.  Drop it in as
`src/MyGame.py` and run `./build/Project1 src/MyGame.py`.

```python
# src/MyGame.py — catch the glowing sprite: 3D world, 2D HUD.
from random import random

from src.PGSSLinker import (BLEND_ADD, Audio, Camera, Display, Input,
                            Scene, Sprite2D, Sprite3D)

FONT  = "resource/freesans.ttf"
PICT  = "resource/2.png"          # 127x240 -> 1.27 world units at zoom 1
BGM   = "resource/0-8-0.mp3"

class Scene_Play(Scene):
    def __init__(self):
        Scene.__init__(self)                 # mandatory first line
        if not Display.Font:
            Display.SetFont(FONT, 24)
        Display.Brightness = 0.0             # Scene.Main() fades the scene in
        Audio.BGMVolume = 0.3
        Audio.BGM = BGM

        # the world: a target that hops between random spots
        self.target = Sprite3D(bitmap=PICT, x=0.0, y=0.0, z=-2.0,
                               zoom=6.0, blend=BLEND_ADD)
        self.score = 0
        self.cooldown = 0

        # the HUD: guaranteed in front of the world, no thought needed
        self.hud = Sprite2D(text="score 0", x=16, y=12, z=10)

        Camera.X, Camera.Y, Camera.Z = 0.0, 0.0, 6.0   # default-ish start

    def Update(self):
        # held keys drive continuous things ...
        Camera.Yaw += 0.03 * Input.Press("Right")
        Camera.Yaw -= 0.03 * Input.Press("Left")

        # ... edge-triggered keys drive one-shot events
        if Input.Trigger("space"):
            self.score += 1
            Audio.PlaySE(BGM)                # any audio file works as a blip
            self.target.X = (random() - 0.5) * 4.0
            self.target.Z = -1.0 - random() * 3.0
            self.target.Hue += 0.7           # reward flash

        if self.cooldown > 0:
            self.cooldown -= 1
        self.hud.Text = "score %d  fps %.1f" % (self.score, Display.FPS)

        if Input.Trigger("q") or Input.Trigger("escape") or Display.Close:
            Display.Quit(0)

# The entry module's main() runs once per frame; it drives the scene cycle.
def main():
    if Scene.curr_scene is None:
        Scene.curr_scene = Scene_Play()
    else:
        Scene.curr_scene.Main()
    return 0
```

Note how the *entry script* is just `main()` — you can put `main()` in
`src/MyGame.py` and name that file at launch (as above), or put the scene class
in `src/MyScene.py` and keep a slim `main()` in `src/PGSSMain.py` that imports
it; both are the same mechanism (§3).

---

## 9. Gotchas and limits

Written as things people actually trip on:

* **`Trigger` consumes.** `Input.Trigger(k)` returns the press count *since the
  last read of that key* — a second read in the same frame returns 0.  If two
  different pieces of code poll the same trigger key, one of them eats the
  press.  Pick one owner per key.
* **One movie, one camera, one mixer.** These are singleton services by design;
  multiple "cameras" = save/restore the attributes, multiple movies = re-`Play`
  per scene.
* **`Sprite2D.Z` is only a sort key**, and 2D never occludes 3D (and vice
  versa, by pipeline order — §4).  If you need depth-tested solids you need
  `Sprite3D` models, not 2D sprites.
* **Read-back is clamped truth, not what you wrote**: source rects (§5c) and
  `Face` (§5d) answer what is *in force*, which can differ from the number you
  last assigned.  Don't round-trip compare them to your own input.
* **Sprites die with their Python object.** Keep a reference (e.g. in a list on
  your scene) or the GC deletes the engine sprite; conversely a raw
  `PGSS.PGenSprite` handle nobody wrapped is never auto-deleted (§5j).
* **Text needs a font.** A text sprite with no font loaded renders nothing.
  Load in `__init__` (`Display.SetFont`), not per frame.
* **Window size is the player's choice.** `Display.Width/Height` are read-only;
  games lay out against them every frame (see `centre_marker()` in
  [src/Scene.py:98-102](src/Scene.py#L98-L102)) instead of trying to set them.
* **Coordinate anchors differ between the classes** — 2D top-left pixel / Y
  down, 3D bottom-centre world / Y up.  It bites once (usually when centring a
  2D sprite: `X = (Display.Width - sprite.Width) / 2`) and then never again.
* **Model scale.** glTF models are 1 model-unit : 1 world-unit before Zoom,
  while billboards are 0.01 world units per texel; a 1.5-unit model next to a
  32-texel billboard means `zoom=6` on the picture to match sizes roughly.
  `ModelWidth`/`ModelHeight` (§5d) let a script measure before it positions.
* **Audio is best-effort**: no sound device → silent engine, not a failure.
  CI/headless runs should pass `--no-audio`.
* **`Movie.Play` of a missing file is not an exception** — check
  `Movie.Stat`/`Movie.Name` right after `Play` if the file comes from a
  user-editable path.
* **The packed interpreter is minimal** (§10): no pip, no site-packages, and
  `test/idlelib/tkinter/unittest/ensurepip/venv/distutils/lib2to3/curses/
  sqlite3/turtledemo` (plus a set of unused C extensions, `_ctypes` among them)
  are pruned from the stdlib.  Build your game on the plain stdlib that remains
  (`math`, `random`, `json`, …), and syntax-check against the packed
  `python3.14` the package ships, not your system Python.
* **Exception inside `Update()`** escapes to the player: traceback printed,
  game exits with code 1.  That is the intended failure mode — read the
  traceback, don't wrap everything in try/except.

---

## 10. Publishing your game (publish.sh)

`./publish.sh` builds the engine (calling the setup scripts if needed), stages
a self-contained Linux x86_64 package, smoke-tests the *staged app*, and zips
it.  Your game ships because the scripts pack the project's `src/` and
`resource/` verbatim: **the game you publish is the tree you developed in.**

```
<package>/
├── bin/Project1          the player (renderer + embedded pruned CPython 3.14)
├── shaders/*.spv         SPIR-V modules, compiled from shaders/*.glsl at build time
├── src/*.py              YOUR game scripts (PGSSMain / Scene / PGSSLinker / whatever you added)
├── resource/             the media those scripts use
├── deps/python/          the minimal CPython 3.14 runtime (stdlib, pruned)
├── lib/*.so              glfw3, FFmpeg (libav*), OpenAL, FreeType, libpng,
│                         libpython3.14 + their whole dependency closure
├── run.sh, env.sh        launcher and sourceable environment
├── README.md             a verbatim copy of this guide (USAGE.md → README.md)
├── MANIFEST-libraries.txt, BUILD-INFO.txt   provenance, glibc floor
```

Options (`./publish.sh -h`): `--windows` (cross-build and pack for Windows
10+ x64 instead of Linux — `scripts/setup_windows.sh` fetches the MinGW-w64
toolchain and the msys2 dependencies, `lib/` then holds `.dll`s, the launchers
are `run.bat`/`env.bat`, and the smoke test runs the packaged app under wine),
`--debug`, `--no-build` (pack the existing `build/`), `--no-strip`,
`--with-tests` (also ship `tests/`), `--no-smoke`, `--keep-stage`, `-o DIR`,
`--name NAME`.  Default package name is `Project1-<git-describe>-linux-x86_64`
(`...-windows-x86_64` with `--windows`); run `./publish.sh --name MyGame` to
ship it under your own game's name.  The package's `README.md` is this file
copied unmodified (write your end-user guide as `USAGE.md` and the package
writes it for you); a tree without a `USAGE.md` falls back to a short generated
readme.  Build-specific numbers — the measured glibc floor, the toolchain, what
the host must provide — are in `BUILD-INFO.txt`.

Deliberately **not** packed (these must come from the host, which is why the
package works on *any* distro): glibc (a package cannot swap libc under
itself — the package records the glibc floor it needs), the Vulkan loader +
GL/EGL/driver stack and `libxkbcommon` (+ `libwayland-client` on Wayland),
because packing them would shadow the machine's own driver/session stack.

To release a build of *your* game you therefore mostly just: develop in the
tree (§3), rename the package, run `./publish.sh --name yourgame`, and hand out
`dist/yourgame-<rev>-linux-x86_64.zip`.  The recipient unzips and runs
`./run.sh` (§1b).

---

## 11. Building the engine from source

(You only need this to build the engine yourself — a *player* of a published
game never touches it.)

```bash
scripts/setup_deps.sh      # venv(cmake,ninja) + deps/usr from .debs via dpkg -x (no root)
scripts/setup_python.sh    # deps/python: minimal CPython 3.14.10 built from source
                           #   (PYVER=3.14.10 override; --force to rebuild)
cmake -B build && cmake --build build
```

* `source deps/env.sh` (written by `setup_deps.sh`) exports `PATH`,
  `PKG_CONFIG_PATH`, `CMAKE_PREFIX_PATH`, `LD_LIBRARY_PATH` for the prefix;
  `CMakeLists.txt` also points CMake at `./deps` directly, so plain `cmake -B
  build` works without sourcing it ([CMakeLists.txt:25-42](CMakeLists.txt#L25-L42)).
* Toolchain needs: CMake ≥ 3.16, a C++17 compiler, `glslangValidator` (shaders
  are compiled to `shaders/*.spv` at build time — `cmake --build build --target
  assets` re-runs just that), `readelf` and `zip` for publishing.
* Required libraries: Vulkan loader + headers, **GLFW 3.4**, GLM, FreeType,
  OpenAL, FFmpeg (`libavformat/codec/util/swscale/swresample`), libpng, and the
  **`python-3.14-embed`** pkg-config from the prefix — the engine is built
  against its own embedded interpreter on purpose, not the system Python.
* The engine executable = [src/PGSSPlayer.cpp](src/PGSSPlayer.cpp) (entry:
  parse args → start renderer → embed CPython → import script → frame loop),
  [src/PGSS.cpp](src/PGSS.cpp) (the `PGSS` extension module),
  [src/VKGraphics.cpp](src/VKGraphics.cpp) (the two sprite classes and both
  pipelines), plus `GLTF`, `Movie`, `Bitmap`, `FTCache`, `FFCache`, `ALAudio`,
  `Util`.  `src/VKGraphicsImpl.cpp` is **not built** — it is the original
  Vulkan-triangle prototype kept as a style reference
  ([CMakeLists.txt:132-143](CMakeLists.txt#L132-L143)).
* RPATHs baked into `build/Project1` point into `deps/`, so the build-tree
  binary runs without any env sourcing.

---

## 12. Testing

`tests/` holds 17 engine test scripts, each a runnable game script that *prints
the pixels/behaviour it expects*; `tools/checktests.py` is the harness that
re-runs the documented cases and checks them against the screenshots the runs
write:

```bash
python3 tools/checktests.py                    # the whole suite
python3 tools/checktests.py blend depth        # only cases whose name matches
PGSS_CHECK_BIN=./build/Project1 python3 tools/checktests.py
```

A test passes only when the pictures agree with the numbers the test printed
(pixel samples, `pngstats --texel-map` / `--compare` commands, behavioural
checks like "the movie clock advances frame after frame") **and** the Vulkan
validation layer stayed quiet during the run.  Some cases resize the window via
Xlib and need a display; CI can run the rest with `--hidden` under `xvfb-run`.

For game developers this matters two ways: (1) if you change the engine, run
the suite before shipping; (2) your *own* game can use the same trick —
`./build/Project1 yourscript.py --max-frames 1 --screenshot frame.png
--hidden --no-audio` is a one-line smoke test that your scene renders without
raising, runnable in CI.

(`tools/` also has helper scripts: `xsendkey.py` / `keysdrive.sh` send real key
events to a running window for input tests, `make_fixture.py` / `pngstats.py`
generate and inspect test pictures, `xresizewin.py` resizes via Xlib.)

---

## 13. FAQ / troubleshooting

**No window appears / "could not start the engine (error 1)".** Renderer init
failed (exit 3).  Check `--verbose 2` output; you need a Vulkan 1.2-capable
GPU + driver (`vulkaninfo` if you have the tools).  In a container/headless box:
`xvfb-run ./run.sh --hidden ...`.

**"the embedded Python runtime refused to start" (exit 4).** The interpreter
couldn't find its home.  In the source tree the player auto-finds
`deps/python` (relative to the executable and to the CWD); in a package `run.sh`
sets `PYTHONHOME`.  If you moved `bin/Project1` out of the package layout, put
it back (the layout is documented in the package README: the player looks for
the interpreter at `<exe dir>/../deps/python` and assets/shaders in its own and
the directories above) or set `PYTHONHOME` yourself.

**`ModuleNotFoundError: No module named 'src'` / script not found (exit 5/6).**
You started the player from a directory that isn't a search root, with a script
named as a relative path.  Run from the project/package root, or pass a dotted
module name, or note that a loose `.py` outside the roots gets its own directory
added to `sys.path` — but then it can't `import src.…` *back* into the package
unless a root covering it is on the path.

**`module 'X' has no callable main()` (exit 7).** The named module lacks a
module-level `main()`.  Only scenes-in-a-separate-file isn't enough: one module
in the launch chain must define it (§2a).

**Sprite shows nothing.** No font loaded (text sprite), or the asset path
doesn't resolve (§6) — missing pictures/textures and missing movies fail
quietly (check the `--verbose 1` log; it names what the engine refused to
load), and a 3D sprite can be behind the camera or outside `Near..Far`.

**Audio silent.** No sound device on the machine (OpenAL init gives up quietly),
`--no-audio` in effect, or `Audio.BGM = ""`.  `Audio.BGMStat` reads back the
truth.

**A key does nothing.** `Input.Key` raises `KeyError` only for names; unknown
multi-character names *are* the exception path you'd see in the traceback — so a
silent key is usually a trigger already consumed elsewhere (§9), not a wrong
name.

**How do I run someone else's game?** Unzip their published package and run
`./run.sh` (or `bin/Project1 --script src.TheirMain.py` after `. ./env.sh`).
A source-tree game you cloned runs with §1a's build steps; the game's own README
may name a different entry script — pass it on the command line.

---

## 14. Extending the engine itself (C++)

Adding a `.py` file needs nothing but §3.  Adding a new *engine attribute* —
the way the engine grew `Face`, `DepthScaler`, `ModelHeight`, `Time`, … — is a
four-step ritual, and it is the same ritual that keeps old scripts compatible:

1. **Append** a new id to the right enum in
   [src/PGSSEnums.h](src/PGSSEnums.h) — sprites (`PGSpriteID`), devices
   (`PGDeviceID`), or the blend/face/etc. enums.  **Never renumber** an existing
   id: scripts store ids the way programs store versioned save data
   ([src/PGSSEnums.h:12-14](src/PGSSEnums.h#L12-L14)).
2. **Handle** it in the engine: the `Get`/`Set` switch routes in
   [src/PGSS.cpp](src/PGSS.cpp) (unknown ids log `ReportUnknownId` and pass),
   and the real behaviour in
   [src/VKGraphics.cpp](src/VKGraphics.cpp) / the media classes.
3. **Export** the constant name in `ExportConstants()` in
   [src/PGSS.cpp:556+](src/PGSS.cpp#L556) so scripts can name it instead of
   writing the number.
4. **Surface** it in [src/PGSSLinker.py](src/PGSSLinker.py): add it to the
   re-export import list (the `PG_`-prefixed aliases and plain aliases apply
   automatically — every UPPER_CASE name in the module gets a `PG_` twin, §5j),
   and expose it where it belongs: a `property` on `_SpriteBase`/`Sprite2D`/
   `Sprite3D` for sprites, a `_ATTRS` entry (plus optional `_get_Name`/
   `_set_Name` hooks and `_READ_ONLY`) on the service class for devices.

No new C entry point is ever needed: the module's dozen-odd generic
`PGet*`/`PSet*` functions carry every attribute (§5j) — which is also why a
*player* who adds a `.py` file never touches C++ at all.

---

### Where to look in the tree

| file | role |
|---|---|
| [src/Scene.py](src/Scene.py) | the demo scene — every API in this guide appears here in working code |
| [src/PGSSMain.py](src/PGSSMain.py) | the default entry module: what `main()` must look like |
| [src/PGSSLinker.py](src/PGSSLinker.py) | the whole Python API, 757 heavily-commented lines — read this before filing an API bug |
| [src/PGSSEnums.h](src/PGSSEnums.h) | the ids/constants contract between C++ and scripts |
| [src/VKGraphics.hpp](src/VKGraphics.hpp) | the two pipelines + sprite classes (header comment is the design doc) |
| [src/PGSSPlayer.cpp](src/PGSSPlayer.cpp) | start-up order, search roots, script import, CLI |
| [publish.sh](publish.sh) | packaging; its header comment lists exactly what ships |
| [tools/checktests.py](tools/checktests.py) | the screenshot-diffing test harness |

---

## 15. License and the special grant

### 15a. The license of the Project

This project — the PGSS engine, its C++ and Python sources, its shaders, its
tools, its tests, its resources and this document (collectively "the Project")
— is free software.  You may redistribute it and/or modify it under the terms
of the **GNU General Public License as published by the Free Software
Foundation, version 3** ("the License"), subject to the special grant of §15b.
Only version 3 is specified; under §14 of the License, the specification of a
version number means the License does not extend to later versions unless a
copyright holder states otherwise.  The License disclaims warranty (§15) and
limits liability (§16); the special grant changes neither.

The files under `resource/` carry their own provenance and, where stated, their
own terms: `freesans.ttf` is GNU FreeSans of the GNU FreeFont family, itself
GPL-3-or-later *with a special font exception*; `0-8-0.MP3` is Kevin MacLeod's
"Carefree" (incompetech), distributed royalty-free under an attribution
license; `2.png` is cut from a character sheet of a sibling project;
`NoelCap.glb` is "Noel Cap" of the Christmas collection at
models.codelove.in, released under CC0 1.0 (public domain) — commercial use
allowed, no attribution required — and its glTF asset block now carries that
license; `1.avi` is bundled as shipped.  The grant of §15b concerns the
copyright of the Project itself; it does not supersede the terms any
individual resource carries from its own copyright holder.

### 15b. The special grant

**The grant.**  As a special exception to the License, if you create a work — a
game, an application, a video, a document or any other work ("the Work") —
which uses the Project, or which embeds the Project or unaltered portions of
the Project (including the resource files distributed with it) into the Work,
the Project does not by itself cause the resulting Work to be covered by the
License.  You may copy, modify and/or distribute the Work under the terms of
your choice, including terms that are not the License and that are proprietary.
A game that uses the Project as its engine — importing its modules, embedding
its resources — is therefore not obliged to be distributed under the License.

**The operative equivalence.**  The font exception (SPDX `Font-exception-2.0`,
the text carried by GNU FreeFont itself) provides that a document embedding
the font "does not by itself" become covered; the same logic is applied here:
a Work's *use of*, or *incorporation of*, the Project is treated as analogous
to the embedding of the font's bits, and by itself does not make the Work a
"work based on the Program" within §0.  In the mapping, "font" reads "the
Project", "document" reads "the Work", and "embed this font or unaltered
portions of this font into the document" reads "embed the Project or unaltered
portions of the Project, including its resource files, into the Work".  The
font exception is typically used with GPL-2.0; here the same logic is applied
to GPL-3.0.

**No other reason invalidated.**  This exception does not however invalidate
any other reasons why the Work might be covered by the License:

- a verbatim copy of the Project, or a modified version of it, that the Work
  itself contains remains governed by the License under §§4–6: the exception
  removes the consequence of *use or embedding*, not the consequence of
  *copying or modifying the Project*;
- if the Work is, independently of the exception, based on the Project — for
  example because it carries modified engine source files — §5 applies to that
  basis, and the exception does not exempt the basis;
- the terms an individual resource file carries from its own copyright holder
  (§15a) continue to apply to that file wherever the Work embeds it.

**Extension and removal.**  If you modify the Project, you may extend this
exception to your version of the Project, but you are not obligated to do so.
If you do not wish to do so, delete this exception statement from your
version.  Under §7, a recipient of a copy you convey may at their option
remove the additional permissions from that copy, treating the conveyed
material as governed by the License alone.

**Mechanism.**  The grant is an "additional permission" within §7 — a term
that supplements the License by making an exception from one or more of its
conditions, here from §5(c)'s requirement that a work based on the Program be
licensed as a whole under the License; additional permissions applicable to
the entire Program are treated under §7 as though they were included in the
License.  The grant complements §2: §2 provides that the output from running a
covered work is covered only if the output, given its content, constitutes a
covered work; the grant removes, for the Work, the coverage that use of or
embedding in the Project would otherwise by itself establish.  This statement
is the notice of additional terms that the last paragraph of §7 requires;
anyone who conveys the Project should carry this statement, or a pointer to
it, with the copies they convey.

**What the grant does not do.**  It grants no patent license beyond the
License's own (§11); it authorises no further restrictions on the Project
portions a Work conveys (§10); it does not alter the disclaimer of warranty
(§15) or the limitation of liability (§16).

**Example.**  A game that imports the engine's modules, ships
`resource/2.png` and `resource/freesans.ttf` inside its package and is sold
under a proprietary EULA complies with the grant, provided the engine files it
ships, if any, remain under the License and the resources' own terms are
respected.
