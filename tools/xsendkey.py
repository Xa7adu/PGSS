#!/usr/bin/env python3
"""Send real key and mouse-button events to the engine's window, through XTEST.

Input in a game comes from the player, and a test has no player: nothing in the
game API presses a key - `Input.Press` only reports what the window already
knows.  This container has no xdotool either, so this tool injects the events
itself with the XTEST extension, which is what xdotool uses: the server puts them
into the keyboard and pointer devices as if a hand had made them, and GLFW then
hands them to the engine exactly as it hands over real ones.

    tools/xsendkey.py --name "pgss key probe" key Left down wait 0.2 key Left up
    tools/xsendkey.py --window 0x1a00001 button 1 down key space down up

XTEST sends to the window the *server* has focused, so `Sender` raises the
engine's window, warps the pointer into its middle and sets the input focus
before anything is sent - xfwm4, which runs in this session, is a
focus-follows-mouse window manager and would otherwise keep the focus wherever
the pointer happened to be.  `focused()` reports what actually has focus, which
is the thing to look at when a test sees no key at all: a window manager is free
to refuse a focus change.  A mouse button is aimable by focus alone, though - a
button event follows the pointer, so `button()` moves the pointer into the window
again first (`warp`), on the same connection, which the server serves in order.

Two things this cannot do, both of which tests/test_keys.py depends on knowing:

  * The X server does not start auto-repeating for an injected key, so GLFW never
    gets a GLFW_REPEAT action from here.  The nearest thing is a release/press
    pair, which GLFW reports as a release and a press, not as a repeat.
  * A key that is already down cannot be pressed again: the server swallows the
    second press.  So "held" is shown by holding it, not by pressing it twice.

The events are queued with XTestFakeKeyEvent / XTestFakeButtonEvent and pushed
out with XFlush; the engine picks them up at the next glfwPollEvents of its frame
loop, which is one or two frames later.

The class is importable, which is how a test drives it from inside the engine -
the engine has no window handle to give a script, so the title is the handle:

    sys.path.append("tools"); import xsendkey
    sender = xsendkey.Sender(title="pgss key probe")
    sender.key("Left", True)
    sender.key("Left", False)
    sender.close()
"""

import ctypes
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import xresizewin                                     # noqa: E402  (same helpers)


def _xtst():
    """Load libXtst once; XTEST is the extension that fakes device input."""
    try:
        lib = ctypes.CDLL("libXtst.so.6")
    except OSError:
        raise SystemExit("libXtst is not available; this tool needs XTEST to press a key")
    lib.XTestFakeKeyEvent.restype = ctypes.c_int
    lib.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
    lib.XTestFakeButtonEvent.restype = ctypes.c_int
    lib.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
    lib.XTestFakeMotionEvent.restype = ctypes.c_int
    lib.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
                                         ctypes.c_int, ctypes.c_ulong]
    return lib


class Sender(object):
    """A connection that injects key and button events into one X11 window.

    The window is named by title (the engine has no handle to hand a script) or by
    id.  Nothing is sent until the window has been raised, the pointer moved into
    it and its focus asked for, because XTEST aims at whatever the server has
    focused, not at a window named in the call.
    """

    def __init__(self, title=None, window=None, settle=0.5):
        if (title is None) == (window is None):
            raise ValueError("name either the window title or the window id")
        self.x = xresizewin._x11()
        self.tst = _xtst()
        self._prototypes(self.x)
        self.display = xresizewin.XDisplay()
        if title is not None:
            window = xresizewin.find_window_by_name(title, display=self.display)
            if window is None:
                self.display.close()
                raise RuntimeError("no window called %r on this display" % title)
        self.window = window
        self.root = self.display.root()
        self.keycode = {}
        self.focus()
        time.sleep(settle)                 # let the window manager settle on it

    def _prototypes(self, lib):
        c_void = ctypes.c_void_p
        c_ulong = ctypes.c_ulong
        c_ulong_p = ctypes.POINTER(c_ulong)
        c_int_p = ctypes.POINTER(ctypes.c_int)
        lib.XStringToKeysym.restype = c_ulong
        lib.XStringToKeysym.argtypes = [ctypes.c_char_p]
        lib.XKeysymToKeycode.restype = ctypes.c_uint
        lib.XKeysymToKeycode.argtypes = [c_void, c_ulong]
        lib.XSetInputFocus.restype = ctypes.c_int
        lib.XSetInputFocus.argtypes = [c_void, c_ulong, ctypes.c_int, c_ulong]
        lib.XGetInputFocus.restype = ctypes.c_int
        lib.XGetInputFocus.argtypes = [c_void, c_ulong_p, c_int_p]
        lib.XWarpPointer.restype = ctypes.c_int
        lib.XWarpPointer.argtypes = [c_void, c_ulong, c_ulong, ctypes.c_int, ctypes.c_int,
                                     ctypes.c_uint, ctypes.c_uint, ctypes.c_int, ctypes.c_int]
        lib.XRaiseWindow.restype = ctypes.c_int
        lib.XRaiseWindow.argtypes = [c_void, c_ulong]

    def focus(self):
        """Raise the window, move the pointer into it and ask for its focus.

        All three are needed: raising gets the window in front of the pointer's
        path, warping is what a focus-follows-mouse manager reacts to, and
        XSetInputFocus is the direct request (RevertToNone, CurrentTime).
        """
        self.x.XRaiseWindow(self.display.handle, self.window)
        try:
            width, height = self.display.geometry(self.window)
        except RuntimeError:               # the window closed between the two
            width = height = 100
        self.x.XWarpPointer(self.display.handle, 0, self.window, 0, 0, 0, 0,
                            max(1, width // 2), max(1, height // 2))
        self.x.XFlush(self.display.handle)
        time.sleep(0.2)
        self.x.XSetInputFocus(self.display.handle, self.window, 0, 0)
        self.x.XFlush(self.display.handle)

    def focused(self):
        """The window the server says has the input focus right now."""
        window = ctypes.c_ulong(0)
        revert = ctypes.c_int(0)
        self.x.XSync(self.display.handle, 1)
        self.x.XGetInputFocus(self.display.handle, ctypes.byref(window), ctypes.byref(revert))
        return window.value

    def _code(self, name):
        """The keyboard code for a key name, looked up once per name."""
        if name not in self.keycode:
            keysym = self.x.XStringToKeysym(name.encode("utf-8"))
            if not keysym:
                raise KeyError("X has no key named %r" % (name,))
            self.keycode[name] = self.x.XKeysymToKeycode(self.display.handle, keysym)
        return self.keycode[name]

    def warp(self):
        """Move the pointer into the middle of the window again.

        A click goes to the window the *pointer* is in, not to the window that has
        the input focus, and nothing here keeps the pointer where it was put: this
        session runs a remote desktop (rustdesk), whose own pointer motion moves
        the pointer whenever the remote side touches its mouse - a pointer that
        started in the middle of the engine's window had left it before the first
        button event of a test run, and the press went to whatever window the
        pointer had drifted over.  One warp per button event fixes that: both
        requests go over this connection, and the server works through a
        connection's requests in the order it received them, so the pointer is
        inside before the button press is generated.
        """
        try:
            width, height = self.display.geometry(self.window)
        except RuntimeError:               # the window closed between the two
            return
        self.x.XWarpPointer(self.display.handle, 0, self.window, 0, 0, 0, 0,
                            max(1, width // 2), max(1, height // 2))
        self.x.XFlush(self.display.handle)

    def key(self, name, down=True):
        """Press or release the key called `name` (an X keysym name: "Left", "a", "Tab")."""
        self.tst.XTestFakeKeyEvent(self.display.handle, self._code(name), 1 if down else 0, 0)
        self.x.XFlush(self.display.handle)

    def button(self, index, down=True):
        """Press or release mouse button `index` (1 left, 2 middle, 3 right).

        The pointer is moved into the window first, because a button event follows
        the pointer and not the focus (see `warp`).
        """
        self.warp()
        self.tst.XTestFakeButtonEvent(self.display.handle, index, 1 if down else 0, 0)
        self.x.XFlush(self.display.handle)

    def close(self):
        if getattr(self, "display", None) is not None:
            self.display.close()
            self.display = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def main(argv):
    """A command line front end: name the window, then list the events to send."""
    argv = list(argv)
    title = None
    window = None
    if "--name" in argv:
        at = argv.index("--name")
        title = argv[at + 1]
        del argv[at:at + 2]
    if "--window" in argv:
        at = argv.index("--window")
        window = int(argv[at + 1], 0)
        del argv[at:at + 2]
    if (title is None) == (window is None):
        print(__doc__.strip().splitlines()[-4:])
        print("usage: xsendkey.py (--name TITLE | --window ID) key NAME [down|up] "
              "[wait S] | button N [down|up] ...")
        return 2

    actions = []
    while argv:
        word = argv.pop(0)
        if word == "key":
            if not argv:
                raise SystemExit("key needs a name")
            name = argv.pop(0)
            down = True
            if argv and argv[0] in ("up", "down", "press", "release"):
                down = argv.pop(0) in ("down", "press")
            actions.append(("key", name, down))
        elif word == "button":
            if not argv:
                raise SystemExit("button needs a number")
            index = int(argv.pop(0))
            down = True
            if argv and argv[0] in ("up", "down", "press", "release"):
                down = argv.pop(0) in ("down", "press")
            actions.append(("button", index, down))
        elif word == "wait":
            actions.append(("wait", float(argv.pop(0)) if argv else 0.1, 0))
        else:
            raise SystemExit("I do not know what to do with %r" % word)

    sender = Sender(title=title, window=window)
    print("window 0x%x, focus is 0x%x" % (sender.window, sender.focused()))
    for kind, what, down in actions:
        if kind == "wait":
            time.sleep(what)
            print("waited %.2f s" % what)
        elif kind == "key":
            sender.key(what, down)
            print("%s %s" % ("pressed" if down else "released", what))
        else:
            sender.button(what, down)
            print("%s mouse button %d" % ("pressed" if down else "released", what))
    sender.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
