"""Keyboard and mouse: what the engine reports about keys a player presses.

Input in a game comes from the player, so the paths that turn a keystroke into a
press count and a held-or-not flag are the paths a test reaches least easily:
nothing in the game API presses a key, `Input.Press` only reports what the window
already knows, and this session has no xdotool either.  This test injects the
events itself - tools/xsendkey.py, which drives the XTEST extension exactly as
xdotool does, so GLFW receives ordinary device events - and then asks the engine
what it thinks the player is doing:

    ./build/Project1 --no-audio tests/test_keys.py

Every expectation is printed in the shape tools/checktests.py reads - "got",
"must be" and an [ok] or [FAIL] marker - and the run prints the window it sent to
and the window the server says has the input focus, because XTEST sends to
whatever the server has focused: if the focus ended up elsewhere, the keys went
elsewhere too and every number below is wrong for the same reason.

So the schedule waits for the focus instead of assuming it.  The frame numbers
below count from the frame the server confirmed this window focused - the run
prints which one that was - and nothing is sent until then; a window manager can
take the focus back between two frames, and a focus-follows-mouse one has every
reason to if the pointer has drifted, so it is asked for again whenever a frame
has something to send and the server says the focus is elsewhere.  A run that
never gets the focus says that in a failing expectation instead of reporting
twenty-odd numbers that all mean the same thing.

What it also says is whether the keyboard was clean to begin with, because that
is the assumption the counts below rest on.  What XTEST holds down belongs to the
server and not to a window, so a key an earlier run left down - one killed, or one
that quit while a key was still held - is down for every run after it, and GLFW,
which reads the keyboard as it makes the window, hands that key to the engine as a
press nobody made.  The run reads the keys it means to use as soon as it has the
focus and reports them if any is already held, so a dirty server is named instead
of showing up as a press count that does not add up.

What the cases pin down:

* Left, pressed, held for ten frames, released.  `Press` has to read 1 for as long
  as it is held and 0 afterwards, so a state that arrives late, flickers, or is
  left stuck after the release all show up; `Trigger` has to report exactly the
  presses that were made.  Trigger is summed over the whole run before it is
  compared, because reading the counter is what clears it: a counter that did not
  clear would be read once per frame and come out far too large, and one that
  counted GLFW_REPEAT events as presses would come out too large the same way.
* Tab.  Its engine id is 9, and the query has to turn that id back into the
  physical key it was made from.  Tab, Backspace and the modifiers are exactly the
  ids whose GLFW codes used to be missing from the id-to-key table, which made the
  engine answer "not held" for them however hard they were pressed.
* The left mouse button.  Buttons share the key table and the same query, but
  their states live in GLFW's button array and not in its keyboard array: asking
  the keyboard about engine id 0 asks about keyboard key 0 and answers "not held"
  forever.  A button event also goes to the window the *pointer* is in, and this
  session's remote desktop moves that pointer on its own, so tools/xsendkey.py
  moves it back into the window for every button event; a click that went to
  whatever window the pointer had drifted over is not a press the engine missed.
* Left and `a` pressed in the same frame and released in the same frame: both have
  to read held in the same frames, so that one key cannot clear the other.
* Space, which nobody presses, as the control: it has to read not-held in every
  frame and report no presses at all.

Two things XTEST cannot do, and this test does not claim them.  The X server does
not auto-repeat an injected key, so GLFW never gets a GLFW_REPEAT action from
here; and a key that is already down cannot be pressed again - the server swallows
the second press - so "held" is shown by holding a key, not by pressing it twice.
The rule that a repeat is not a new press lives in src/VKGraphics.cpp, where
registerKeyEvent() counts a press only when the recorded state says the key was
not already down, and only a real keyboard produces the event it sorts out.

Environment knobs:
    PGSS_TEST_FRAMES   frames of schedule to run after the focus arrives (default 60);
                       the run waits up to 240 frames for the focus before that
"""

import os
import sys

import PGSS
from src.PGSSLinker import Display, Input

FRAMES = max(60,  # MIN_FRAMES: the schedule below needs this many
 int(os.environ.get("PGSS_TEST_FRAMES", "60")))
TITLE = "pgss key probe"
ARRIVAL = 4                             # frames to allow an injected event to arrive
HOLD_FRAMES = 10                        # frames each case holds its key down
MIN_FRAMES = 60                         # the schedule below needs this many
FOCUS_LIMIT = 240                       # frames to wait for the focus to arrive frames

# engine name, what to send, the frame it goes down, the presses it accounts for,
# and what the case is for
CASES = [
    ("left", ("key", "Left"), 10, 1, "one press, held, then released"),
    ("tab", ("key", "Tab"), 25, 1, "the id for Tab has to find its GLFW key back"),
    ("mouse_left", ("button", 1), 35, 1, "buttons live in GLFW's button array"),
    ("a", ("key", "a"), 45, 1, "held at the same time as Left"),
    ("left", ("key", "Left"), 45, 1, "held at the same time as a"),
]
CONTROL = "space"                       # nobody presses this; it must stay unheld
MONITORED = ["left", "tab", "mouse_left", "a", CONTROL]


class Scoreboard(object):
    """Prints one line per expectation and counts what came out wrong."""

    def __init__(self):
        self.checks = 0
        self.failures = 0

    def expect(self, what, got, want, at_least=False):
        self.checks += 1
        ok = got >= want if at_least else got == want
        if not ok:
            self.failures += 1
        print("  %-62s got %-5s must be %s%s  [%s]"
              % (what, got, "at least " if at_least else "", want, "ok" if ok else "FAIL"))


_sender = None                          # the XTEST connection, kept open across frames
_started = False
_arrived = None                         # engine frame the focus arrived on, None before
_slot = 0                               # schedule frames counted so far, skipping any the
                                        # focus was not ours for
_stalled = 0                            # frames in a row the focus was found elsewhere
_refocused = 0                          # times the focus was elsewhere and was asked back
_lost = 0                               # schedule frames held back waiting for it
_stuck = []                             # monitored keys already down when the focus arrived
_presses = dict((name, 0) for name in MONITORED)
_readings = dict((name, []) for name in MONITORED)      # focused frames where Press read 1


def _stuck_keys():
    """The monitored keys the server already had down before this run pressed any.

    What XTEST holds down belongs to the *server* and not to the window, so a key
    an earlier run left down - one that was killed, or one that quit while a key
    was still held - is down for every run that comes after it.  GLFW reads the
    keyboard when it makes the window and passes that key along as a press nobody
    made, and the engine, which had the key up, counts it: so a run that starts on
    a dirty server has one press more than the schedule sent, and every count in
    the report below is a count of a run that started with nothing down.
    """
    return [name for name in MONITORED if Input.Press(name)]


def _pending(frame):
    """The events this frame is the scheduled moment for, as (kind, what, down)."""
    events = []
    for _name, (kind, what), down, _expected, _why in CASES:
        up = down + HOLD_FRAMES
        if frame == down:
            events.append((kind, what, True))
        elif frame == up:
            events.append((kind, what, False))
    return events


def _send(event):
    """Hand one event to XTEST, which passes it to GLFW as if a hand had made it."""
    kind, what, down = event
    if kind == "key":
        _sender.key(what, down)
    else:
        _sender.button(what, down)


def _schedule(frame):
    """Send whatever this frame is the scheduled moment for."""
    global _refocused
    events = _pending(frame)
    if not events:
        return
    # The server answers requests on one connection in the order they arrive, so
    # events queued after a focus request go to the window that request named.
    # A window manager working on its own connection can still overrule that, and
    # a focus-follows-mouse one has every reason to if the pointer has drifted, so
    # the focus is asked for again whenever there is something to send and the
    # server says it is elsewhere.
    if _sender.focused() != _sender.window:
        _refocused += 1
        _sender.focus()
    for event in events:
        _send(event)


def _report(score):
    """Compare what the run watched with what each case was supposed to show."""
    print("  sent to window 0x%x; the server says 0x%x holds the input focus"
          % (_sender.window, _sender.focused()))
    if _arrived is None:
        score.expect("focus: the server focused this window within %d frames" % FOCUS_LIMIT,
                     0, 1)
    else:
        print("  focus arrived on engine frame %d; the frame numbers below are counted "
              "from there" % _arrived)
        if _stuck:
            print("  GLFW found these already down as it made the window, and it gives the "
                  "engine a press for each of them: %s" % ", ".join(_stuck))
        if _lost:
            print("  the focus was elsewhere on %d frame(s), %d time(s); those frames sent "
                  "nothing and are not counted in the numbers below" % (_lost, _refocused))
    score.expect("no monitored key was already held when the schedule started",
                 len(_stuck), 0)
    for name, _action, down, _expected, why in CASES:
        up = down + HOLD_FRAMES
        held = _readings[name]
        score.expect("%s: held in the frames it was held (%d..%d) - %s"
                     % (name, down + ARRIVAL, up - 1, why),
                     1 if [f for f in held if down + ARRIVAL <= f <= up - 1] else 0, 1)
        score.expect("%s: frames it read as held between %d and %d" % (name, down + 2, up + 1),
                     len([f for f in held if down + 2 <= f <= up + 1]), HOLD_FRAMES - 3,
                     at_least=True)
        quiet = [f for f in held if up + ARRIVAL <= f <= up + ARRIVAL + 3]
        seen = [f for f in range(up + ARRIVAL, up + ARRIVAL + 3) if f <= FRAMES]
        score.expect("%s: frames still held %d frames after the release" % (name, ARRIVAL),
                     len(quiet) if len(seen) >= 2 else -1, 0)
    for name in MONITORED:
        expected = sum(case[3] for case in CASES if case[0] == name)
        score.expect("%s: presses Trigger reported over the whole run" % name,
                     _presses[name], expected)
    score.expect("%s (nobody pressed it): frames it read as held" % CONTROL,
                 len(_readings[CONTROL]), 0)
    print("  %d expectations, %d failed" % (score.checks, score.failures))


def main():
    """One frame: press what is due now, then watch what the engine says."""
    global _sender, _started, _arrived, _stuck
    if not _started:
        _started = True
        Display.Title = TITLE
        sys.path.append(os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir,
                                     "tools"))
        import xsendkey
        try:
            _sender = xsendkey.Sender(title=TITLE)
        except Exception as exc:
            print("no window to press keys in (%s); this test needs a display" % exc)
            Display.Quit(0)
            return 0

    frame = int(Display.Frame)
    if _arrived is None:
        # Nothing is sent, and nothing is counted, until the server says this
        # window has the input focus: XTEST aims at the focused window, and a
        # window manager is free to answer whenever it feels like it - which used
        # to mean the first press of a suite run went to the case that ran before
        # this one.
        if _sender.focused() == _sender.window:
            _arrived = frame
            _stuck = _stuck_keys()
        elif frame >= FOCUS_LIMIT:
            score = Scoreboard()
            score.expect("focus: the server focused this window within %d frames"
                         % FOCUS_LIMIT, 0, 1)
            print("  the server says 0x%x has the focus, so every press below would "
                  "have gone somewhere else" % _sender.focused())
            print("  %d expectations, %d failed" % (score.checks, score.failures))
            _sender.close()
            Display.Quit(1)
        return 0

    slot = frame - _arrived           # schedule frames count from the one focus arrived on
    _schedule(slot)
    for name in MONITORED:
        if Input.Press(name):
            _readings[name].append(slot)
        _presses[name] += Input.Trigger(name)
    if slot >= FRAMES:
        score = Scoreboard()
        _report(score)
        if _sender is not None:
            _sender.close()
        Display.Quit(1 if score.failures else 0)
    return 0
