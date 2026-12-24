"""The demo scene that ships with the engine: a 3D world, a HUD in front of it.

How to write a scene
--------------------
First, the scene you want must be inherited from class Scene (see Scene below).
In __init__ you create the sprites you need and, if you like, initialise them
with pictures, text, or a movie.  Update() is called once per frame while the
scene is fully visible, and Scene.Main() (inherited from Scene) fades the scene
in, calls Update, and hands over to Scene.next_scene when Update asks for it by
setting Scene.next_scene to another scene.

What this scene shows
---------------------
* Sprite3D objects live in the world, placed by their bottom centre and seen
  through Camera.  A picture makes a billboard: one texel is SPRITE3D_UNIT
  (0.01) world units and it always turns to face the viewer.  A .glb or .gltf
  path makes a model: its own triangles, one model unit to one world unit
  before Zoom, fixed in the world however the camera moves.  The arrows fly
  the camera - Up and Down along where it points, Left and Right to turn, W
  and S to tilt - so the world moves.
* Sprite2D objects live in the window: (X, Y) is the top left pixel of the
  sprite, the orthographic pipeline draws them after the whole world, so the
  HUD and the mouse pointer marker stay in front no matter where the camera is.
  Move the marker over a billboard with the arrow keys and it never falls behind
  it - that is the engine's two pipeline rule.
* Text sprites draw with the font loaded by Display.SetFont; the movie device
  decodes a video file into the texture of one sprite.
* Audio.BGM plays background music, Audio.PlaySE fires a sound effect.
"""

from src.PGSSLinker import (BLEND_ADD, PLAYSTAT_PAUSED, PLAYSTAT_PLAYING, Audio,
                           Camera, Display, Input, Movie, Scene,
                           Sprite2D, Sprite3D)

FONT = "resource/freesans.ttf"    # GNU FreeSans, the project's Latin font
BGM = "resource/0-8-0.mp3"        # and 0-8-0.MP3 for this one
MOVIE = "resource/1.avi"   # ten frames, 64x48, no sound track
PICTURE = "resource/2.png"        # 127x240, 53 colours
MODEL = "resource/NoelCap.glb"    # a glb model: 128 triangles, 1.53 world
                                  # units tall at Zoom 1 (ModelHeight 153.4)

STEP_FORWARD = 0.15               # world units per frame while an arrow is held
TURN_RATE = 0.04                  # radians per frame while left/right is held


class Scene_Title(Scene):
    """A row of billboards in the world, a movie on one of them, and a HUD."""

    def __init__(self):
        # The one line below must be present.
        Scene.__init__(self)

        if not Display.Font:
            Display.SetFont(FONT, 28)
        Display.Brightness = 0.0          # Scene.Main() fades the scene in

        Audio.BGMVolume = 0.4
        Audio.BGM = BGM

        # ---- the 3D world -------------------------------------------------
        # A colonnade of billboards receding down -Z, spaced five "picture
        # widths" apart; one of them carries the movie.
        self.world = []
        for index, offset in enumerate((-3.0, -1.0, 1.0, 3.0)):
            sprite = Sprite3D(bitmap=PICTURE, x=offset, y=0.0, z=-2.0 * index,
                              zoom=4.0)
            self.world.append(sprite)

        # ---- the model, standing on the world floor -----------------------
        # NoelCap between the colonnade rows: unlike a billboard it is built
        # from the .glb's own triangles, keeps its size and shape however the
        # camera moves, and Spin turns it in the world - walk around it and
        # you see different sides of it.
        self.cap = Sprite3D(bitmap=MODEL, x=0.0, y=0.0, z=-3.0, zoom=1.0)

        # ---- the movie, as a billboard in that world ----------------------
        self.cinema = Sprite3D(x=0.0, y=1.2, z=-4.0, zoom=1.0)
        Movie.Volume = 0.0                 # this clip has no audio track
        Movie.Play(MOVIE, self.cinema)

        # ---- the HUD, drawn by the orthographic pipeline ------------------
        self.title = Sprite2D(text="PGSS Vulkan Engine", x=16, y=12, z=10)
        self.help = Sprite2D(text="arrows: fly the camera    a: sound    q: quit",
                             x=16, y=52, z=10)
        self.hud_visible = True

        # A 2D marker that sits exactly over the middle billboard as seen from
        # the default camera: proof that the 2D pipeline draws last.
        self.marker = Sprite2D(bitmap=PICTURE, zoom=6.0, x=0, y=0, z=11,
                               blend=BLEND_ADD)
        self.centre_marker()

        # Camera: the engine's default (0, 0, 8) looking down -Z is a good start.
        Camera.X, Camera.Y, Camera.Z = 0.0, 0.0, 8.0
        Camera.Yaw, Camera.Pitch = 0.0, 0.0

    # ---- helpers ----------------------------------------------------------
    def centre_marker(self):
        """Put the middle of the 2D marker in the middle of the window."""
        self.marker.X = 0.5 * (Display.Width - self.marker.Width)
        self.marker.Y = 0.5 * (Display.Height - self.marker.Height)

    def fly(self):
        """Fly with the arrows: Left/Right turn, Up/Down move along the view.

        W and S tilt the view up and down.  Camera.MoveForward walks along the
        direction the camera is actually pointing, yaw *and* pitch, which is what
        these arrows have to do: writing X and Z by hand ignored pitch, so looking
        up and flying forward moved the camera sideways.
        """
        Camera.Yaw -= TURN_RATE * Input.Press("Left")
        Camera.Yaw += TURN_RATE * Input.Press("Right")
        Camera.Pitch += TURN_RATE * Input.Press("W")
        Camera.Pitch -= TURN_RATE * Input.Press("S")
        Camera.MoveForward(STEP_FORWARD * (Input.Press("Up") - Input.Press("Down")))

    # ---- one frame --------------------------------------------------------
    def Update(self):
        self.fly()

        # A colour shift that creeps along, and a HUD that blinks when 'h' is hit.
        for index, sprite in enumerate(self.world):
            sprite.Hue += 0.01 * (index + 1)
            sprite.Spin(0.005)
        self.cap.Spin(0.02)                # turn the cap in the world
        if Input.Trigger("h"):
            self.hud_visible = not self.hud_visible
        self.title.Fade(1.0 if self.hud_visible else 0.0, 0.05)
        self.help.Fade(1.0 if self.hud_visible else 0.0, 0.05)

        if Input.Trigger("a"):
            Audio.PlaySE(BGM)             # a 2 second burst of the tune
        if Input.Trigger("m"):
            # Pause or resume the movie; Movie.Stat reads back what it is doing.
            Movie.Stat = (PLAYSTAT_PAUSED if Movie.Stat == PLAYSTAT_PLAYING
                          else PLAYSTAT_PLAYING)
        self.title.Text = "PGSS Vulkan Engine  frame %d  fps %.1f  movie %.2f/%.2f s" % (
            Display.Frame, Display.FPS, Movie.Time, Movie.Duration)

        if Input.Trigger("q") or Input.Trigger("escape") or Display.Close:
            Display.Quit(0)

        # The window may have been resized: keep the marker centred.
        self.centre_marker()
