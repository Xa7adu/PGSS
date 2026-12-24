"""PGSSLinker.py -- the Python side of the PGSS engine.

The engine (the C++ `PGSS` extension module) addresses everything by *id*: one
function per attribute type (`GetFloat` / `GetInt` / `GetStrInt` and their
`Set*` partners).  That is a C friendly interface, but a game script should not
have to remember that the opacity of a sprite is id 11 while its hue is id 10,
so this module wraps the ids in the classes the engine really implements:

    Sprite2D        a quad drawn by the orthographic pipeline (window pixels)
    Sprite3D        a billboard drawn by the 3D world pipeline
    Camera          position and orientation of the 3D world
    Audio           background music and sound effects
    Movie           a video file whose frames are shown by one sprite
    Display         the window and its picture: brightness, font, size, title,
                    cursor, frame counter, close request
    Input           keyboard and mouse buttons
    Scene           the scene skeleton PGSS 1.1 scripts used

Nothing here keeps state of its own: every attribute is read from and written to
the engine on the spot, so the engine stays the single owner of every object.

The ids come from src/PGSSEnums.h and are re-exported (unqualified, as the
`PGSS` module defines them, and again with a PG_ prefix) so a script can name
them the way the C++ header does instead of writing numbers.
"""

import PGSS
from PGSS import (                     # noqa: F401  (re-exported on purpose)
    ERR_OK, ERR_BAD_FILE, ERR_NO_OBJECT,
    BLEND_REGULAR, BLEND_ADD, BLEND_SUBTRACT,
    CHANNEL_RED, CHANNEL_GREEN, CHANNEL_BLUE, CHANNEL_ALPHA,
    PLAYSTAT_PLAYING, PLAYSTAT_PAUSED, PLAYSTAT_STOPPED,
    SPRITE_X, SPRITE_Y, SPRITE_Z, SPRITE_OX, SPRITE_OY, SPRITE_OW, SPRITE_OH,
    SPRITE_ZOOMX, SPRITE_ZOOMY, SPRITE_BLEND, SPRITE_HUE, SPRITE_OPACITY,
    SPRITE_BITMAP, SPRITE_ISTEXT, SPRITE_ISORTHO, SPRITE_HORIZROTATE,
    SPRITE_VERTROTATE, SPRITE_ZOOMZ, SPRITE_DEPTHSCALER, SPRITE_BRIGHTSHIFT,
    SPRITE_TEXWIDTH, SPRITE_TEXHEIGHT, SPRITE_HANDLE,
    SPRITE_MODELWIDTH, SPRITE_MODELHEIGHT, SPRITE_MODELDEPTH,
    SPRITE_MODELTRIANGLES, SPRITE_FACE,
    FACE_AUTO, FACE_CAMERA, FACE_WORLD,
    GRAPHICS_BRIGHTNESS, GRAPHICS_FONT, GRAPHICS_FONT_SIZE,
    GRAPHICS_VIDEO_NAME, GRAPHICS_VIDEO_STAT, GRAPHICS_VIDEO_TIME,
    GRAPHICS_VIDEO_SPRITE, GRAPHICS_VIDEO_VOLUME, GRAPHICS_VIDEO_DURATION,
    GRAPHICS_CAMERA_X, GRAPHICS_CAMERA_Y, GRAPHICS_CAMERA_Z,
    GRAPHICS_CAMERA_YAW, GRAPHICS_CAMERA_PITCH, GRAPHICS_CAMERA_FOV,
    GRAPHICS_CAMERA_NEAR, GRAPHICS_CAMERA_FAR,
    AUDIO_BGM_NAME, AUDIO_BGM_STAT, AUDIO_SE_ADD, AUDIO_BGM_VOLUME, AUDIO_SE_VOLUME,
    INPUT_TRIGGER, INPUT_PRESS,
    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_FPS, DISPLAY_TITLE, DISPLAY_CLOSE,
    DISPLAY_POINTER_X, DISPLAY_POINTER_Y, DISPLAY_TIME, DISPLAY_FRAME,
)

# The same ids under the names used in src/PGSSEnums.h, so that a script reads
# like the engine does: they are the constants above, with PG_ in front.  (A
# script that does `from src.PGSSLinker import *` then gets both spellings.)
_ID_NAMES = [name for name in dir()
             if name.isupper() and not name.startswith("_") and name != "PGSS"]
for _name in _ID_NAMES:
    globals()["PG_" + _name] = globals()[_name]
del _name, _ID_NAMES

# Tuning constants that a C enum cannot hold, duplicated from PGSSEnums.h.
# (Keep the two in sync; the engine's behaviour is defined by the header.)
SPRITE3D_UNIT = 0.01            # one texel of a bitmap is this many world units
CAMERA_FOV_DEFAULT = 0.6435     # about 36.9 degrees: the engine's default fov
CAMERA_NEAR_DEFAULT = 0.1
CAMERA_FAR_DEFAULT = 1000.0

# Those four live in the header as a #define and a float literal rather than as
# enum members, but they are spelled the same way, so they get the PG_ prefix
# too - which means the alias pass has to run over them as well, because they
# were defined after the first one.
for _name in [name for name in dir()
              if name.isupper() and not name.startswith("_")
              and name != "PGSS" and "PG_" + name not in globals()]:
    globals()["PG_" + _name] = globals()[_name]
del _name


# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------

def ResolvePath(path):
    """The file the engine would open for `path`, as the loaders see it.

    Asset paths are not used directly by the engine: every loader (bitmap, font,
    movie, glTF) first asks the resolver - the same one this function calls - and
    that answer is what really gets opened.  It looks `path` up in each of the
    search roots the player registered at start-up (the working directory, the
    directory of the executable and the two above it) and matches every component
    ignoring letter case, which is why a script can write "resource/FreeSans.ttf"
    while the file on disk is named freesans.ttf.  What comes back is the path
    under whichever root held the file, so under the player it is absolute.

    A script asks when it wants to say more than the name it was given: to name
    the file it found in a message or a log, to read a file that sits beside it,
    or to see whether the case it typed is the case on disk.

    Nothing matched: `path` comes back unchanged, which is the engine's way of
    quoting what was asked for instead of an invented path, so tell a miss from a
    hit by comparing the answer with what you passed in.
    """
    return PGSS.PResolvePath(path)


# ---------------------------------------------------------------------------
# Sprites
# ---------------------------------------------------------------------------

class _SpriteBase(object):
    """What Sprite2D and Sprite3D have in common.

    A sprite is identified by the integer handle the engine gave it; this object
    owns that handle and gives it back when it is garbage collected.  Coordinates
    depend on which class the sprite is:

      * Sprite2D (orthographic): (X, Y) is the *top left* corner in window
        pixels, Y grows downwards, Z only orders 2D sprites among themselves.
      * Sprite3D (3D world): (X, Y, Z) is the *bottom centre* of the billboard
        in world units, +Y is up and the camera looks down -Z.

    Sprites are always accessed through an instance, so ordinary properties do
    the job here (the services below need a trick, because they are used through
    their class).
    """

    is3D = False

    def __init__(self, bitmap=None, text=None, x=0.0, y=0.0, z=0.0,
                 zoom=1.0, opacity=1.0, blend=BLEND_REGULAR):
        self._handle = PGSS.PGenSprite(1 if self.is3D else 0)
        self._closed = False
        if bitmap is not None and text is not None:
            raise ValueError("give either bitmap= or text=, not both")
        if bitmap is not None:
            self.Bitmap = bitmap
        elif text is not None:
            self.Text = text
        self.X, self.Y, self.Z = x, y, z
        self.ZoomX = self.ZoomY = zoom
        self.Opacity, self.Blend = opacity, blend

    # -- lifetime ----------------------------------------------------------
    @property
    def handle(self):
        """The integer the engine knows this sprite by (Movie.Sprite takes it)."""
        return self._handle

    def close(self):
        """Delete the sprite now instead of at garbage collection."""
        if not self._closed:
            self._closed = True
            PGSS.PDelSprite(self._handle)

    def __del__(self):
        # DelSprite tolerates a handle that is already gone: the engine may have
        # cleared the scene, or been shut down, while this object was collected.
        self.close()

    def __repr__(self):
        return "<%s #%d at (%.2f, %.2f, %.2f)>" % (
            "Sprite3D" if self.is3D else "Sprite2D", self._handle, self.X, self.Y, self.Z)

    # -- placement and size ------------------------------------------------
    X = property(lambda self: PGSS.PGetSpritef(SPRITE_X, self._handle),
                 lambda self, v: PGSS.PSetSpritef(SPRITE_X, self._handle, float(v)))
    Y = property(lambda self: PGSS.PGetSpritef(SPRITE_Y, self._handle),
                 lambda self, v: PGSS.PSetSpritef(SPRITE_Y, self._handle, float(v)))
    Z = property(lambda self: PGSS.PGetSpritef(SPRITE_Z, self._handle),
                 lambda self, v: PGSS.PSetSpritef(SPRITE_Z, self._handle, float(v)))
    ZoomX = property(lambda self: PGSS.PGetSpritef(SPRITE_ZOOMX, self._handle),
                     lambda self, v: PGSS.PSetSpritef(SPRITE_ZOOMX, self._handle, float(v)))
    ZoomY = property(lambda self: PGSS.PGetSpritef(SPRITE_ZOOMY, self._handle),
                     lambda self, v: PGSS.PSetSpritef(SPRITE_ZOOMY, self._handle, float(v)))

    # -- how it looks ------------------------------------------------------
    Blend = property(lambda self: PGSS.PGetSpritei(SPRITE_BLEND, self._handle),
                     lambda self, v: PGSS.PSetSpritei(SPRITE_BLEND, self._handle, int(v)),
                     doc="BLEND_REGULAR / BLEND_ADD / BLEND_SUBTRACT")
    Hue = property(lambda self: PGSS.PGetSpritef(SPRITE_HUE, self._handle),
                   lambda self, v: PGSS.PSetSpritef(SPRITE_HUE, self._handle, float(v)),
                   doc="hue rotation in radians; 2*pi is a full turn")
    Opacity = property(lambda self: PGSS.PGetSpritef(SPRITE_OPACITY, self._handle),
                       lambda self, v: PGSS.PSetSpritef(SPRITE_OPACITY, self._handle, float(v)),
                       doc="0.0 invisible .. 1.0 opaque")
    BrightShift = property(lambda self: PGSS.PGetSpritef(SPRITE_BRIGHTSHIFT, self._handle),
                           lambda self, v: PGSS.PSetSpritef(SPRITE_BRIGHTSHIFT, self._handle,
                                                            float(v)),
                           doc="per sprite brightness, -1.0 black .. 1.0 white")

    # -- what it shows ------------------------------------------------------
    def _get_media(self):
        return PGSS.PGetSprites(SPRITE_BITMAP, self._handle)

    def _set_media(self, value):
        PGSS.PSetSprites(SPRITE_BITMAP, self._handle, value)

    MediaName = property(_get_media, _set_media,
                         doc="file name of the picture, or the text when IsText is set")
    IsText = property(lambda self: PGSS.PGetSpritei(SPRITE_ISTEXT, self._handle) != 0,
                      lambda self, v: PGSS.PSetSpritei(SPRITE_ISTEXT, self._handle,
                                                       1 if v else 0),
                      doc="True when MediaName holds text drawn with the current font")

    @property
    def Bitmap(self):
        """Picture shown by this sprite (a file name the engine can resolve)."""
        return None if self.IsText else self.MediaName

    @Bitmap.setter
    def Bitmap(self, value):
        # is_text is passed explicitly: naming a file turns a text sprite back
        # into a picture sprite, which is what a script means by the assignment.
        PGSS.PSetSprites(SPRITE_BITMAP, self._handle, value or "", 0)

    @property
    def Text(self):
        """The string drawn with the current font (None when a picture is shown)."""
        return self.MediaName if self.IsText else None

    @Text.setter
    def Text(self, value):
        PGSS.PSetSprites(SPRITE_BITMAP, self._handle, value or "", 1)

    def ChangeBitmap(self, value, isText=None):
        """PGSS 1.1 spelling: show `value` as a picture, or as text when isText.
        Without isText the sprite keeps whatever it was showing before."""
        if isText is None:
            PGSS.PSetSprites(SPRITE_BITMAP, self._handle, value)
        else:
            PGSS.PSetSprites(SPRITE_BITMAP, self._handle, value, 1 if isText else 0)

    # -- read only information ---------------------------------------------
    IsOrtho = property(lambda self: PGSS.PGetSpritei(SPRITE_ISORTHO, self._handle) != 0,
                       doc="True when the orthographic pipeline draws this sprite "
                           "(always so for a Sprite2D, never for a Sprite3D)")
    TexWidth = property(lambda self: PGSS.PGetSpritei(SPRITE_TEXWIDTH, self._handle),
                        doc="width of the current texture in pixels")
    TexHeight = property(lambda self: PGSS.PGetSpritei(SPRITE_TEXHEIGHT, self._handle),
                         doc="height of the current texture in pixels")

    @property
    def SourceWidth(self):
        """Width of the part of the texture that is shown, in texels.  A billboard
        shows its whole picture, so there TexWidth is the answer."""
        if self.is3D:
            return self.TexWidth
        return self.OW if self.OW > 0 else self.TexWidth

    @property
    def SourceHeight(self):
        """See SourceWidth."""
        if self.is3D:
            return self.TexHeight
        return self.OH if self.OH > 0 else self.TexHeight

    @property
    def Width(self):
        """Size the sprite is drawn at: window pixels for a Sprite2D, world
        units for a Sprite3D (source size times the absolute zoom, times the
        DepthScaler a 3D object carries).
        """
        world = self.is3D
        scale = abs(self.ZoomX) * (getattr(self, "DepthScaler", 1.0) if world else 1.0)
        return self.SourceWidth * (SPRITE3D_UNIT if world else 1.0) * scale

    @property
    def Height(self):
        """See Width, vertically."""
        world = self.is3D
        scale = abs(self.ZoomY) * (getattr(self, "DepthScaler", 1.0) if world else 1.0)
        return self.SourceHeight * (SPRITE3D_UNIT if world else 1.0) * scale

    # -- animation helpers -------------------------------------------------
    def ShiftHue(self, radians):
        """Rotate the hue by an *increment*, which is how an animation adds frames."""
        self.Hue = self.Hue + radians

    def Fade(self, towards, step):
        """Move Opacity `step` closer to `towards`; returns True once it arrived."""
        current = self.Opacity
        self.Opacity = (min if current < towards else max)(towards,
                                                          current + (step if current < towards else -step))
        return abs(self.Opacity - towards) < 1e-6


class Sprite2D(_SpriteBase):
    """A flat quad placed in window pixels: projected orthogonally - that is the
    one and only way this class is drawn - and painted after - therefore in
    front of - everything the 3D pipeline drew, wherever the camera happens to
    be.  Use Z (or Depth) to order 2D sprites among themselves.  An object that
    stands in the 3D world is a Sprite3D billboard, not a Sprite2D.
    """
    is3D = False

    def __init__(self, bitmap=None, text=None, x=0.0, y=0.0, z=0.0,
                 zoom=1.0, opacity=1.0, blend=BLEND_REGULAR):
        _SpriteBase.__init__(self, bitmap=bitmap, text=text,
                             x=x, y=y, z=z, zoom=zoom, opacity=opacity, blend=blend)

    # The source rectangle inside the texture, in texels: this is what makes a
    # sprite sheet usable (a Sprite3D billboard always shows the whole texture).
    # A side that is 0 follows the texture it is on, so OX alone means "from that
    # column to the right edge" and OH alone means "that many rows from the top";
    # what you read back is the rectangle the sprite is really showing, already
    # clamped inside the picture.
    OX = property(lambda self: PGSS.PGetSpritei(SPRITE_OX, self._handle),
                  lambda self, v: PGSS.PSetSpritei(SPRITE_OX, self._handle, int(v)))
    OY = property(lambda self: PGSS.PGetSpritei(SPRITE_OY, self._handle),
                  lambda self, v: PGSS.PSetSpritei(SPRITE_OY, self._handle, int(v)))
    OW = property(lambda self: PGSS.PGetSpritei(SPRITE_OW, self._handle),
                  lambda self, v: PGSS.PSetSpritei(SPRITE_OW, self._handle, int(v)),
                  doc="width of the source rectangle in texels (write 0 to let it run to "
                      "the right edge of the texture)")
    OH = property(lambda self: PGSS.PGetSpritei(SPRITE_OH, self._handle),
                  lambda self, v: PGSS.PSetSpritei(SPRITE_OH, self._handle, int(v)),
                  doc="height of the source rectangle in texels (write 0 to let it run to "
                      "the bottom of the texture)")

    Depth = property(lambda self: PGSS.PGetSpritef(SPRITE_Z, self._handle),
                     lambda self, v: PGSS.PSetSpritef(SPRITE_Z, self._handle, float(v)),
                     doc="another name for Z: in the orthographic pipeline Z is only "
                         "a sort key, the larger value being drawn later")

    def SetSourceRect(self, x, y, width, height):
        """Show only this part of the texture (texels)."""
        self.OX, self.OY, self.OW, self.OH = x, y, width, height


class Sprite3D(_SpriteBase):
    """A 3D object in the 3D world pipeline: placed in world units, seen through
    the camera, depth tested against the other 3D sprites, and always behind
    every orthographic sprite.

    With a picture it is a billboard: a flat quad standing on (X, Y, Z), one
    texel per SPRITE3D_UNIT (0.01) world units.  With a .glb or .gltf path it is
    a model: the file's own triangles, standing on their bottom centre at
    (X, Y, Z), one model unit to one world unit before Zoom.  Whether either one
    turns to face the viewer or stays put in the world is chosen by the Face flag
    (see Face below); left at FACE_AUTO a picture faces the viewer and a model
    stays fixed, exactly as they behaved before.  ModelWidth and friends report
    the bounding box of whatever it is currently showing, in units of
    SPRITE3D_UNIT.  This is the way to stand an object in the 3D world: a Sprite2D
    is drawn orthographically and nothing else.
    """
    is3D = True

    def __init__(self, bitmap=None, text=None, x=0.0, y=0.0, z=0.0,
                 zoom=1.0, opacity=1.0, blend=BLEND_REGULAR):
        _SpriteBase.__init__(self, bitmap=bitmap, text=text,
                             x=x, y=y, z=z, zoom=zoom, opacity=opacity, blend=blend)

    # Spin around the vertical axis / tilt around the horizontal axis, in
    # radians.  For a billboard these are the *camera's* axes: the quad's
    # corners are placed in the viewer's own frame (right, up, away from the
    # camera) and the two angles turn it inside that frame, so a billboard seen
    # edge on disappears however the camera is turned, and VertRotate = -pi/2
    # lays it flat on the ground.  For a model they are the world's up axis and
    # the model's own left-right axis, yaw first: the object turns in the world
    # it stands in, not in the viewer's frame.
    HorizRotate = property(lambda self: PGSS.PGetSpritef(SPRITE_HORIZROTATE, self._handle),
                           lambda self, v: PGSS.PSetSpritef(SPRITE_HORIZROTATE, self._handle,
                                                            float(v)))
    VertRotate = property(lambda self: PGSS.PGetSpritef(SPRITE_VERTROTATE, self._handle),
                          lambda self, v: PGSS.PSetSpritef(SPRITE_VERTROTATE, self._handle,
                                                           float(v)))
    ZoomZ = property(lambda self: PGSS.PGetSpritef(SPRITE_ZOOMZ, self._handle),
                     lambda self, v: PGSS.PSetSpritef(SPRITE_ZOOMZ, self._handle, float(v)),
                     doc="nudge along the view axis, in world units")
    DepthScaler = property(lambda self: PGSS.PGetSpritef(SPRITE_DEPTHSCALER, self._handle),
                           lambda self, v: PGSS.PSetSpritef(SPRITE_DEPTHSCALER, self._handle,
                                                            float(v)),
                           doc="extra size multiplier for distant objects, 1.0 = none")

    # A billboard shows its whole texture, so the source rectangle is read only
    # here (the engine refuses writes) and reports the texture itself.
    OX = property(lambda self: PGSS.PGetSpritei(SPRITE_OX, self._handle))
    OY = property(lambda self: PGSS.PGetSpritei(SPRITE_OY, self._handle))
    OW = property(lambda self: PGSS.PGetSpritei(SPRITE_TEXWIDTH, self._handle))
    OH = property(lambda self: PGSS.PGetSpritei(SPRITE_TEXHEIGHT, self._handle))

    # Size and shape of whatever the sprite is showing, reported the way
    # TexWidth reports a picture: in units of SPRITE3D_UNIT (0.01) world units.
    # For a billboard that is the picture's own size and two triangles; for a
    # model it is the measured bounding box and the file's triangle count, so
    # ModelWidth * ZoomX * SPRITE3D_UNIT is the width in world units exactly
    # the way TexWidth * ZoomX * SPRITE3D_UNIT is for a picture.  Read only:
    # the size follows the file (or the picture) and the Zoom / DepthScaler
    # settings, not assignments.
    ModelWidth = property(lambda self: PGSS.PGetSpritef(SPRITE_MODELWIDTH, self._handle))
    ModelHeight = property(lambda self: PGSS.PGetSpritef(SPRITE_MODELHEIGHT, self._handle))
    ModelDepth = property(lambda self: PGSS.PGetSpritef(SPRITE_MODELDEPTH, self._handle))
    ModelTriangles = property(lambda self: PGSS.PGetSpritei(SPRITE_MODELTRIANGLES,
                                                           self._handle))

    # Which way the object points, for a picture and a model alike.  FACE_AUTO
    # (the default) keeps the historical behaviour: a billboard turns to face the
    # viewer, a model keeps the orientation its coordinates describe and does not
    # follow the camera.  FACE_CAMERA makes either one turn to face the viewer
    # like a billboard; FACE_WORLD pins either one to the world, so a billboard
    # keeps the look it had when the camera looked straight down -Z and only shows
    # a different side as the camera swings around it.  Whatever the flag, the
    # object's own HorizRotate / VertRotate spin and tilt it inside that basis.
    # Reading answers which way it really turns right now - FACE_CAMERA or
    # FACE_WORLD, never FACE_AUTO (a billboard left on AUTO answers FACE_CAMERA,
    # a model left on AUTO answers FACE_WORLD).
    Face = property(lambda self: PGSS.PGetSpritei(SPRITE_FACE, self._handle),
                    lambda self, v: PGSS.PSetSpritei(SPRITE_FACE, self._handle, int(v)),
                    doc="FACE_AUTO / FACE_CAMERA / FACE_WORLD; read back the orientation in force")

    def Spin(self, radians):
        """Turn a little further (an animation calls this once per frame)."""
        self.HorizRotate = self.HorizRotate + radians


# What PGSS 1.1 simply called "Sprite" is a Sprite2D.
Sprite = Sprite2D


# ---------------------------------------------------------------------------
# Devices: the services that are not attached to a sprite
# ---------------------------------------------------------------------------

_FLOAT, _INT, _STR = "float", "int", "str"


def _Read(kind, ident):
    """One attribute of a service, read from the engine."""
    if kind == _FLOAT:
        return PGSS.PGetDevicef(ident)
    if kind == _INT:
        return PGSS.PGetDevicei(ident)
    return PGSS.PGetDevices(ident)


def _Write(kind, ident, value):
    """One attribute of a service, written to the engine."""
    if kind == _FLOAT:
        PGSS.PSetDevicef(ident, float(value))
    elif kind == _INT:
        PGSS.PSetDevicei(ident, int(value))
    else:
        PGSS.PSetDevices(ident, value)


class _ServiceType(type):
    """Makes `Camera.X` and `Camera.X = 5` work on the class itself.

    A service has no instances - there is exactly one camera, one audio mixer,
    one window - so its attributes are read and written through the class.  A
    plain property does not fire in that case (reading it through the class hands
    back the property object), so each service lists its attributes in _ATTRS and
    this metaclass resolves those names against the engine:

        _ATTRS = { "X": (_FLOAT, GRAPHICS_CAMERA_X), ... }

    A service class may refine one of them by defining a `_get_Name` /
    `_set_Name` classmethod; that hook is used instead of the plain engine access
    (Display does it for Font, which has to carry the current font size along).

    Names a service lists in `_READ_ONLY` are the engine's read-only attributes:
    writing one raises instead of being dropped, because the engine only logs an
    "unknown device attribute" line for a write to one of those ids and carries
    on - which means `Display.Width = 800` would otherwise look like a window
    resize that never happened.  A name that is neither an engine attribute nor
    something the class already defines raises too, so a mis-spelled attribute
    (`Audio.BgmVolume`) cannot quietly stick to a process-wide service either.

    The hooks are looked up through the class dictionaries rather than with
    getattr(): inside __getattr__ an ordinary getattr() of a name that does not
    exist would call __getattr__ again - with a longer and longer prefix - until
    the interpreter ran out of stack.
    """

    @staticmethod
    def _Hook(cls, prefix, name):
        key = prefix + name
        for klass in cls.__mro__:
            if key in klass.__dict__:
                return getattr(cls, key)   # applies classmethod binding
        return None

    def __getattr__(cls, name):
        # Only called when normal lookup found nothing, i.e. for the names in
        # _ATTRS (methods and class attributes are found the usual way).
        hook = cls._Hook(cls, "_get_", name)
        if hook is not None:
            return hook()
        entry = cls._ATTRS.get(name)
        if entry is None:
            raise AttributeError("%s has no attribute %r" % (cls.__name__, name))
        kind, ident = entry
        return _Read(kind, ident)

    def __setattr__(cls, name, value):
        hook = cls._Hook(cls, "_set_", name)
        if hook is not None:
            hook(value)
            return
        entry = cls._ATTRS.get(name)
        if entry is None:
            if any(name in klass.__dict__ for klass in cls.__mro__):
                # A method or an ordinary class attribute (Size, Quit, _ATTRS):
                # set it the way a normal class body would have.
                super(_ServiceType, cls).__setattr__(name, value)
                return
            raise AttributeError(
                "%s has no attribute %r; it talks to the engine through %s"
                % (cls.__name__, name, ", ".join(sorted(cls._ATTRS))))
        if name in cls._READ_ONLY:
            raise AttributeError("%s.%s is read only (the engine does not accept a "
                                 "write to its id)" % (cls.__name__, name))
        kind, ident = entry
        _Write(kind, ident, value)


class _Service(metaclass=_ServiceType):
    """Base of every device class: they are used through the class, never
    instantiated."""
    _ATTRS = {}
    _READ_ONLY = frozenset()

    def __init__(self):
        raise RuntimeError("%s is a service; use it through the class"
                           % type(self).__name__)


class Camera(_Service):
    """The camera of the 3D world pipeline: right handed, +Y up, looking down -Z.

    A positive Yaw turns to the right, a positive Pitch looks up, and both - like
    Fov, the vertical field of view - are in radians.  World sprites are placed
    in this space; 2D sprites are not, which is what keeps the HUD steady.
    """
    _ATTRS = {
        "X": (_FLOAT, GRAPHICS_CAMERA_X),
        "Y": (_FLOAT, GRAPHICS_CAMERA_Y),
        "Z": (_FLOAT, GRAPHICS_CAMERA_Z),
        "Yaw": (_FLOAT, GRAPHICS_CAMERA_YAW),
        "Pitch": (_FLOAT, GRAPHICS_CAMERA_PITCH),
        "Fov": (_FLOAT, GRAPHICS_CAMERA_FOV),
        "Near": (_FLOAT, GRAPHICS_CAMERA_NEAR),
        "Far": (_FLOAT, GRAPHICS_CAMERA_FAR),
    }

    @classmethod
    def Turn(cls, yaw=0.0, pitch=0.0):
        """Rotate the camera by an increment instead of setting it."""
        cls.Yaw = cls.Yaw + yaw
        cls.Pitch = cls.Pitch + pitch

    @classmethod
    def MoveForward(cls, distance):
        """Fly `distance` units along the direction the camera is looking.

        The engine's basis (Camera::Basis, src/VKGraphics.cpp) is right handed
        with +Y up: forward is (sin Yaw * cos Pitch, sin Pitch, -cos Yaw * cos
        Pitch), so a positive Yaw turns towards +X and flying forward at Yaw =
        pi/2 moves the camera to +X, not to -X.  Pitch has to move Y as well, or
        looking up would fly horizontally.
        """
        from math import cos, sin
        pitch, yaw = cls.Pitch, cls.Yaw
        cls.X += distance * sin(yaw) * cos(pitch)
        cls.Y += distance * sin(pitch)
        cls.Z -= distance * cos(yaw) * cos(pitch)


class Audio(_Service):
    """Background music and sound effects (the engine mixes both through OpenAL,
    and stays silent on a machine without a sound device)."""
    _ATTRS = {
        "BGM": (_STR, AUDIO_BGM_NAME),                 # '' stops the music
        "BGMStat": (_INT, AUDIO_BGM_STAT),             # PLAYSTAT_*
        "BGMVolume": (_FLOAT, AUDIO_BGM_VOLUME),       # 0.0 .. 1.0
        "SEVolume": (_FLOAT, AUDIO_SE_VOLUME),         # 0.0 .. 1.0
    }

    @classmethod
    def PlaySE(cls, name):
        """Play a sound effect once; the engine retires it when it has finished."""
        PGSS.PSetDevices(AUDIO_SE_ADD, name)

    @classmethod
    def PauseBGM(cls):
        cls.BGMStat = PLAYSTAT_PAUSED

    @classmethod
    def ResumeBGM(cls):
        cls.BGMStat = PLAYSTAT_PLAYING

    @classmethod
    def StopBGM(cls):
        cls.BGM = ""


class Movie(_Service):
    """A video file whose decoded frames are written into the texture of one sprite.

    The engine decodes a frame when the sprite needs one, so playback moves with
    the game; a movie with a sound track is streamed through the same mixer as
    the BGM and its own audio clock drives the picture.  Writing `Time` seeks.
    """
    _ATTRS = {
        "Name": (_STR, GRAPHICS_VIDEO_NAME),           # '' stops playback
        "Stat": (_INT, GRAPHICS_VIDEO_STAT),           # PLAYSTAT_*
        "Time": (_FLOAT, GRAPHICS_VIDEO_TIME),         # seconds; write = seek
        "Duration": (_FLOAT, GRAPHICS_VIDEO_DURATION),  # read only (see _READ_ONLY)
        "Volume": (_FLOAT, GRAPHICS_VIDEO_VOLUME),     # 0.0 .. 1.0
        "Sprite": (_INT, GRAPHICS_VIDEO_SPRITE),       # handle of the sprite
    }
    _READ_ONLY = frozenset(["Duration"])

    @classmethod
    def Play(cls, name, sprite):
        """Show the movie `name` on `sprite` (a sprite object or its handle).

        Stat reads back PLAYSTAT_PLAYING only if the file really opened: the
        engine refuses to call a closed stream "playing", so `Stat` reading
        PLAYSTAT_STOPPED with `Name` empty is how a missing file shows up here.
        """
        cls.Sprite = sprite.handle if isinstance(sprite, _SpriteBase) else int(sprite)
        cls.Name = name
        cls.Stat = PLAYSTAT_PLAYING

    @classmethod
    def Stop(cls):
        cls.Name = ""


class Display(_Service):
    """The window itself and the picture it shows: brightness, font, size,
    title, cursor, frame counter, close request.

    Width and Height are the size of the frame buffer the engine draws into, so
    2D sprites placed with them follow a window resize.  Brightness scales the
    whole window, and Font / FontSize pick the font that text sprites draw with.
    """
    _ATTRS = {
        "Brightness": (_FLOAT, GRAPHICS_BRIGHTNESS),   # 0.0 black .. 1.0 normal
        "FontSize": (_INT, GRAPHICS_FONT_SIZE),        # points used for text
        "Font": (_STR, GRAPHICS_FONT),                 # font file ('' = none)
        "Width": (_INT, DISPLAY_WIDTH),                 # read only
        "Height": (_INT, DISPLAY_HEIGHT),               # read only
        "FPS": (_FLOAT, DISPLAY_FPS),                   # read only, smoothed
        "Title": (_STR, DISPLAY_TITLE),
        "Close": (_INT, DISPLAY_CLOSE),                 # read: user asked; write: ask
        "PointerX": (_FLOAT, DISPLAY_POINTER_X),        # read only
        "PointerY": (_FLOAT, DISPLAY_POINTER_Y),        # read only
        "Time": (_FLOAT, DISPLAY_TIME),                 # seconds since start-up
        "Frame": (_INT, DISPLAY_FRAME),                 # frames drawn so far
    }
    # The engine computes these from the window, the frame counter and the clock,
    # so there is nothing to write; a script that wants a different window size
    # gets it from the player's --width/--height, not from the game.
    _READ_ONLY = frozenset(["Width", "Height", "FPS", "PointerX", "PointerY",
                            "Time", "Frame"])

    @classmethod
    def _get_Font(cls):
        return _Read(_STR, GRAPHICS_FONT)

    @classmethod
    def _set_Font(cls, value):
        # Keep the size that is in use: PSetDevices takes the size as its third
        # argument, and assigning a font name should not silently reset it to 16.
        PGSS.PSetDevices(GRAPHICS_FONT, value, PGSS.PGetDevicei(GRAPHICS_FONT_SIZE))

    @classmethod
    def SetFont(cls, name, size=16):
        """Load a font and set its point size in one call ("" unloads it)."""
        PGSS.PSetDevices(GRAPHICS_FONT, name, int(size))

    @classmethod
    def Size(cls):
        """(width, height) of the frame buffer in pixels."""
        return cls.Width, cls.Height

    @classmethod
    def Quit(cls, code=0):
        """Stop the frame loop; the player exits with `code`."""
        PGSS.PQuit(code)


class Input(object):
    """Keyboard and mouse buttons.

    `Key` translates a friendly name ('a', 'Up', 'mouse_left', 'space') into the
    integer the engine uses.  `Trigger` returns how often a key was pressed since
    the last read - so a "jump" command fires once per press even if the key
    stays down - while `Press` returns 1 for as long as the key is held.
    """
    _KEYS = {
        "mouse_left": 0,
        "mouse_right": 1,
        "mouse_middle": 2,
        "backspace": 8,
        "tab": 9,
        "enter": 13,
        "return": 13,
        "escape": 27,
        "esc": 27,
        "space": 32,
        "left": 23,
        "up": 24,
        "right": 25,
        "down": 26,
        "shift": 349,
        "shift_left": 349,
        "control": 350,
        "control_left": 350,
        "shift_right": 351,
        "control_right": 352,
    }

    def __init__(self):
        raise RuntimeError("Input is a service; use it through the class")

    @classmethod
    def Key(cls, key):
        """Engine id of a key: an int passes through, a name is looked up, and a
        single character becomes its lower case ASCII code (the PGSS 1.1 rule)."""
        if isinstance(key, int):
            return key
        name = str(key).strip().lower()
        if name in cls._KEYS:
            return cls._KEYS[name]
        if len(name) == 1:
            return ord(name)
        raise KeyError("unknown key name %r" % (key,))

    @classmethod
    def Trigger(cls, key):
        """Times `key` was pressed since the last call (every press counted once)."""
        return PGSS.PGetDevicei(INPUT_TRIGGER, cls.Key(key))

    @classmethod
    def Press(cls, key):
        """1 while `key` is held down, 0 otherwise."""
        return PGSS.PGetDevicei(INPUT_PRESS, cls.Key(key))


# ---------------------------------------------------------------------------
# The scene skeleton PGSS 1.1 scripts used
# ---------------------------------------------------------------------------

class Scene(object):
    """The scene skeleton PGSS 1.1 games used: fade in, run, fade out, and hand
    over to Scene.next_scene when the scene asks for it.

    Brightness is a float 0.0 .. 1.0 in this engine version (PGSS 1.1 used
    0 .. 255), so the ramp below steps by a fraction per frame.
    """
    curr_scene = None
    next_scene = None

    def __init__(self):
        self._step = 0

    def Update(self):
        """Called once per frame while the scene is fully visible."""
        pass

    def Main(self):
        """One frame of the fade in / running / fade out / switch cycle."""
        if self._step == 0:
            if Display.Brightness < 1.0:
                Display.Brightness = min(1.0, Display.Brightness + 0.05)
            else:
                self._step += 1
        elif self._step == 1:
            self.Update()
            if Scene.next_scene is not None:
                self._step += 1
        elif self._step == 2:
            if Display.Brightness > 0.0:
                Display.Brightness = max(0.0, Display.Brightness - 0.05)
            else:
                self._step += 1
        elif self._step == 3:
            Scene.curr_scene = Scene.next_scene
            Scene.next_scene = None
            self._step += 1
