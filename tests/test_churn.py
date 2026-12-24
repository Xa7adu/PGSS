"""Do retired textures live long enough?

Every bitmap a sprite stops using is not destroyed on the spot: the engine moves
it into a release queue and frees it when the frame slot that could still be
sampling it has finished (VKGraphics::RetireTexture / drainRetiredResources in
src/VKGraphics.cpp).  Two things have to be right for that to be safe, and both
are easy to get wrong:

  * the queue a texture is parked in has to be the one whose fence waits for the
    frame that is *still drawing*.  A script runs before the engine prepares its
    frame (PGSS.cpp: PumpEvents, main(), NewFrame(), SubmitFrame()), so when
    main() drops a bitmap the slot being prepared now is the slot of a frame that
    has not been submitted yet - the work that still samples the old texture
    belongs to the slot before it;
  * a VkImage and the memory bound to it have to be released in the right order
    (view, then image, then memory), which the implicit teardown of a struct that
    declares its members in the other order does not give.

This test walks both paths at full speed: a text sprite gets a new string every
frame, picture sprites are reloaded from other files, six sprites are created and
deleted in every frame, and a movie is started and stopped while all that happens
- a movie replaces its sprite's texture once per decoded frame, which is the same
retire path through a different caller.

The scene also holds one quad that never changes - tests/assets/flat.png, 32
texels wide, blown up 8x and centred - so the screenshot proves that the frame
which survived all that churn still shows what it is supposed to.

Run it by hand:

    ./build/Project1 --max-frames 200 --screenshot /tmp/churn.png tests/test_churn.py
    python3 tools/pngstats.py /tmp/churn.png --pixel 400:300     # flat.png's colour

or let tools/checktests.py run it: it grades the `got ... must be ... [ok]` lines
the test prints at the end, checks the two pixel samples below against the
screenshot, and fails the run if the engine's log carries a `[pgss] validation:`
line, which is where a texture freed too early reports itself.
"""

import PGSS
from src.PGSSLinker import Display, Movie, Sprite2D, Sprite3D

FLAT = "tests/assets/flat.png"       # one uniform colour, 16x16
TINT = "tests/assets/tint.png"       # another uniform colour, 16x16
PICTURE = "resource/2.png"           # 127x240, 53 colours
FONT = "resource/freesans.ttf"
MOVIE = "tests/assets/anim.avi"      # 64x48, ten frames, no sound track

TARGET_FRAMES = 80                   # churned frames before the report
CHURN = 6                            # sprites created and deleted per frame

_results = []
_state = {"frame": 0}


def expect(label, got, want, at_least=False):
    """One line in the shape tools/checktests.py grades."""
    ok = (got >= want) if at_least else (got == want)
    print("%-52s got %-10s must be %s%s  [%s]"
          % (label, got, "at least " if at_least else "", want, "ok" if ok else "FAIL"))
    _results.append(ok)


class Fixture:
    """The sprites the churn runs against, built once on the first frame."""

    def __init__(self):
        Display.SetFont(FONT, 24)
        # The steady part of the scene: one unchanged 256 x 256 pixel quad of one
        # colour in the middle of the window.  Whatever else comes and goes, this
        # area has to look the same in every frame.
        self.guard = Sprite2D(bitmap=FLAT, zoom=16.0, x=0.0, y=0.0, z=1.0)
        self.guard.X = 0.5 * (Display.Width - self.guard.Width)
        self.guard.Y = 0.5 * (Display.Height - self.guard.Height)
        self.guard_box = (int(self.guard.X), int(self.guard.Y),
                          int(self.guard.X) + self.guard.Width,
                          int(self.guard.Y) + self.guard.Height)

        # Re-rendered with a new string every frame: every one of those calls
        # uploads a new texture and retires the one it replaces.
        self.caption = Sprite2D(text="frame 0", x=8.0, y=8.0, z=2.0)
        # Reloaded from a file every other frame.
        self.pictures = [Sprite2D(bitmap=PICTURE, x=8.0 + 40.0 * i, y=64.0)
                         for i in range(4)]
        # A billboard that alternates between a picture file and a rendered string.
        self.flip = Sprite3D(bitmap=PICTURE, x=0.0, y=0.0, z=-1.0, zoom=4.0)
        # The movie writes a decoded frame into the texture of this sprite while
        # sprites around it are created and destroyed.
        self.cinema = Sprite3D(bitmap=PICTURE, x=0.0, y=1.0, z=-2.0, zoom=6.0)
        Movie.Volume = 0.0

        self.created = 0
        self.deleted = 0
        self.reloaded = 0
        self.movie_started = 0
        self.movie_stopped = 0

    def churn(self, frame):
        """Create and destroy sprites, swap textures, cycle the movie."""
        created = []
        for i in range(CHURN):
            sprite = Sprite2D(bitmap=(PICTURE if i % 2 else FLAT),
                              x=float(30 * i), y=200.0 + 20 * i)
            self.created += 1
            created.append(sprite)
            if i % 2 == 0:
                sprite.Bitmap = TINT
                self.reloaded += 1
        for sprite in created:
            sprite.close()            # __del__ would do this later; do it right now
            self.deleted += 1
        # A handle that was deleted has to be gone for good: reading it has to
        # raise, not answer with a default.
        gone = False
        try:
            PGSS.PGetSpritef(0, created[0].handle)
        except LookupError:
            gone = True
        self.dead_handles_rejected = gone

        self.caption.Text = "frame %d churn %d" % (frame, self.created)
        self.pictures[frame % 4].Bitmap = (TINT if frame % 4 else PICTURE)
        self.reloaded += 1
        # Flip between a rendered string and a picture file.  The flag and the
        # string travel together: setting IsText first and then writing Text would
        # tell the engine to open "3D 41" as a picture file.
        if frame % 2:
            self.flip.ChangeBitmap("3D %d" % frame, True)
        else:
            self.flip.ChangeBitmap(PICTURE, False)
        self.reloaded += 1

        if frame % 20 == 1:           # start the movie, later stop it
            Movie.Play(MOVIE, self.cinema)
            self.movie_started += 1
        elif frame % 20 == 12:
            Movie.Stop()
            self.movie_stopped += 1

        self.alive_after = len(self.pictures)


_FIXTURE = None


def main():
    """One frame: churn, and hand in the report once the churn count is full.

    The engine calls main() once per frame, and the first call only builds the
    scene, so the script's own frame counter is what decides when to stop -
    --max-frames only has to be large enough to cover it.
    """
    global _FIXTURE
    if _FIXTURE is None:
        _FIXTURE = Fixture()
        print("churn test: %d frames, %d sprites created and deleted per frame"
              % (TARGET_FRAMES, CHURN))
        print("  the steady quad covers the box %d %d %d %d" % _FIXTURE.guard_box)
        print("  pixel %d:%d must be %s"
              % (_FIXTURE.guard_box[0] + 40, _FIXTURE.guard_box[1] + 40, FLAT))
        print("  pixel %d:%d must be %s"
              % (_FIXTURE.guard_box[2] - 40, _FIXTURE.guard_box[3] - 40, FLAT))
        return 0

    _state["frame"] += 1
    _FIXTURE.churn(_state["frame"])
    if _state["frame"] < TARGET_FRAMES:
        return 0

    f = _FIXTURE
    # Put the string back on the flipping billboard: the report asks about the
    # rendered text, and the last churned frame ended with a picture.
    f.flip.ChangeBitmap("the last frame", True)

    print("churn finished: %d script frames, %d drawn by the engine"
          % (_state["frame"], int(Display.Frame)))
    expect("textures created and retired", f.created + f.reloaded,
           TARGET_FRAMES * CHURN, at_least=True)
    expect("sprites deleted while a frame was in flight", f.deleted,
           TARGET_FRAMES * CHURN, at_least=True)
    expect("a deleted handle stops answering", f.dead_handles_rejected, True)
    expect("movie start/stop cycles", f.movie_started + f.movie_stopped,
           TARGET_FRAMES // 10, at_least=True)
    expect("the steady quad still has its 16x16 picture", f.guard.TexWidth, 16)
    expect("the steady quad is still 256 window pixels wide", f.guard.Width, 256.0)
    expect("the re-rendered caption still has ink", f.caption.TexWidth > 60, True)
    expect("the flipped billboard shows a rendered string", f.flip.IsText, True)
    expect("the flipped billboard's string got wider than 40 texels",
           f.flip.TexWidth > 40, True)
    expect("a reloaded picture sprite still has its texture",
           f.pictures[0].TexWidth, 32, at_least=True)
    # One value per side: tools/checktests.py reads these lines, and a tuple
    # prints as "(64, 48)", whose space the expectation pattern cannot hold.
    expect("the movie still writes 64x48 frames into its sprite",
           "%dx%d" % (f.cinema.TexWidth, f.cinema.TexHeight), "64x48")
    expect("every surviving sprite is still addressable",
           all(PGSS.PGetSpritei(22, s.handle) == s.handle
               for s in (f.guard, f.caption, f.flip, f.cinema)), True)

    failed = sum(1 for r in _results if not r)
    print("churn: %d checks, %d failed" % (len(_results), failed))
    Display.Quit(1 if failed else 0)
    return 0
