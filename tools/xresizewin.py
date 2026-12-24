#!/usr/bin/env python3
"""Resize an X11 window from the command line, or from inside the engine.

The engine's swapchain has to survive the player dragging the window border: a
resize arrives as a configure event, the frame buffer changes size, and Vulkan
wants a brand new swapchain for it.  Nothing in the game API resizes the window -
the size is picked when the engine starts - so a test has to resize it from
outside, and this container has neither xdotool nor wmctrl.  Xlib itself is
enough: XResizeWindow is the very request a window manager sends.

    tools/xresizewin.py --name "PGSS window" 1024 384      # find the window by title
    tools/xresizewin.py WINDOWID 1024 384                  # or name the id directly
    tools/xresizewin.py --name "PGSS window" --iconify     # take it off the screen
    tools/xresizewin.py --name "PGSS window" --restore     # put it back

The two ways of taking a window off the screen matter to the engine for a
different reason than resizing: a window with no image to present to is the
state VKGraphics::NewFrame() waits in until the window comes back, so
`--iconify` (XIconifyWindow: ask the window manager to minimise, which also
unmaps) and `--restore` (map it again) are how that state is reached from a
test or a shell.  With no window manager running, the message XIconifyWindow
sends goes nowhere but the unmap - the part a swapchain cares about - happens
all the same.

Prints the size it saw, the size it asked for and what the server reports
afterwards - after waiting a moment, because a window manager answers a resize
with a configure request of its own a little later, and it is allowed to ignore
or clamp the one you sent.  tests/test_resize.py therefore asks for the resize
early and measures late: on the frame buffer the engine itself drew into.

The same helpers are importable - `find_window_by_name(name)`,
`resize_window(window, width, height)`, `iconify_window(window)` and
`restore_window(window)` - which is how the engine, whose scripts have no window
handle, resizes its own window in that test:

    sys.path.append("tools"); import xresizewin
    xresizewin.resize_window(xresizewin.find_window_by_name("resize probe"), 1024, 384)
"""

import ctypes
import sys
import time

_lib = None


def _x11():
    """Load libX11 once and describe the handful of functions this tool calls."""
    global _lib
    if _lib is not None:
        return _lib
    try:
        lib = ctypes.CDLL("libX11.so.6")
    except OSError:
        raise SystemExit("libX11 is not available; this tool needs it to touch a window")

    c_void = ctypes.c_void_p
    c_ulong = ctypes.c_ulong
    c_uint = ctypes.c_uint
    c_int = ctypes.c_int
    p_ulong = ctypes.POINTER(c_ulong)
    p_uint = ctypes.POINTER(c_uint)
    p_int = ctypes.POINTER(c_int)
    p_pulong = ctypes.POINTER(p_ulong)
    p_char = ctypes.POINTER(ctypes.c_char_p)

    lib.XOpenDisplay.restype = c_void
    lib.XOpenDisplay.argtypes = [ctypes.c_char_p]
    lib.XCloseDisplay.restype = c_int
    lib.XCloseDisplay.argtypes = [c_void]
    lib.XFlush.restype = c_int
    lib.XFlush.argtypes = [c_void]
    lib.XSync.restype = c_int
    lib.XSync.argtypes = [c_void, c_int]
    lib.XResizeWindow.restype = c_int
    lib.XResizeWindow.argtypes = [c_void, c_ulong, c_uint, c_uint]
    # void XUnmapWindow(Display*, Window) and void XMapWindow(Display*, Window):
    # taking a window off the screen and putting it back, which is what an
    # iconification does to the surface underneath a Vulkan swapchain.
    lib.XUnmapWindow.restype = None
    lib.XUnmapWindow.argtypes = [c_void, c_ulong]
    lib.XMapWindow.restype = None
    lib.XMapWindow.argtypes = [c_void, c_ulong]
    # Bool XIconifyWindow(Display*, Window, int screen)
    lib.XIconifyWindow.restype = c_int
    lib.XIconifyWindow.argtypes = [c_void, c_ulong, c_int]
    # Bool XGetGeometry(Display*, Window, Window* root, int* x, int* y,
    #                   unsigned* width, unsigned* height, unsigned* border, unsigned* depth)
    lib.XGetGeometry.restype = c_int
    lib.XGetGeometry.argtypes = [c_void, c_ulong, p_ulong, p_int, p_int, p_uint, p_uint,
                                 p_uint, p_uint]
    # Status XQueryTree(Display*, Window root, Window* root_return, Window* parent_return,
    #                   Window** children_return, unsigned* n_children_return)
    lib.XQueryTree.restype = c_int
    lib.XQueryTree.argtypes = [c_void, c_ulong, p_ulong, p_ulong, p_pulong, p_uint]
    lib.XFree.restype = c_int
    lib.XFree.argtypes = [c_void]
    # Status XFetchName(Display*, Window, char** name_return)
    lib.XFetchName.restype = c_int
    lib.XFetchName.argtypes = [c_void, c_ulong, p_char]
    # The root window has to be asked for: XQueryTree does not treat 0 as "the
    # root window" the way some other requests do, and answers BadWindow instead.
    # Every function used below gets an explicit restype and argtypes - without
    # them ctypes passes a c_void_p by its default conversion, which hands Xlib a
    # pointer it then dereferences, and that faulted once in a while instead of
    # every time.
    lib.XDefaultScreen.restype = c_int
    lib.XDefaultScreen.argtypes = [c_void]
    lib.XRootWindow.restype = c_ulong
    lib.XRootWindow.argtypes = [c_void, c_int]
    lib.XSetErrorHandler.restype = ctypes.c_void_p
    lib.XSetErrorHandler.argtypes = [ctypes.CFUNCTYPE(c_int, c_void, ctypes.c_void_p)]

    _lib = lib
    return lib


# The default Xlib error handler prints the error and exits the process, which
# would take the whole game with it for a window that happened to close between
# two probes.  Errors of this tool are counted instead and the caller decides what
# a failure means; Xlib reports them asynchronously, so a function can still
# return "yes" when its request went wrong, and this counter is the only way to
# notice.
class _ErrorCounter(object):
    def __init__(self, lib):
        self.count = 0

        def handler(display, event):
            self.count += 1
            return 0

        # The callback object has to be kept alive by *this* object.  ctypes frees a
        # callback as soon as the last Python reference to it goes away, and one
        # handed straight to XSetErrorHandler has none left once that call returns -
        # so the server's next error jumped into freed memory (asking about a window
        # that had already been destroyed segfaulted here).  XSetErrorHandler hands
        # back the handler that was installed before ours; that one is kept too, so
        # neither is collected while Xlib may still call it.
        self.handler = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)(handler)
        self._previous = lib.XSetErrorHandler(self.handler)


class XDisplay(object):
    """A connection to the X server, closed when this object goes out of scope."""

    def __init__(self):
        self.x = _x11()
        # NULL means "use the DISPLAY environment variable".
        self.handle = self.x.XOpenDisplay(None)
        if not self.handle:
            raise RuntimeError("cannot open the X display (is DISPLAY set?)")
        self.errors = _ErrorCounter(self.x)

    def close(self):
        if self.handle:
            self.x.XCloseDisplay(self.handle)
            self.handle = None

    def __del__(self):
        self.close()

    def root(self):
        screen = self.x.XDefaultScreen(self.handle)
        return self.x.XRootWindow(self.handle, screen)

    def screen(self):
        """The screen number this connection's default screen has."""
        return self.x.XDefaultScreen(self.handle)

    def name_of(self, window):
        name = ctypes.c_char_p()
        if not self.x.XFetchName(self.handle, window, ctypes.byref(name)):
            return None
        try:
            return name.value.decode("utf-8", "replace") if name.value else None
        finally:
            self.x.XFree(ctypes.cast(name, ctypes.c_void_p))

    def geometry(self, window):
        root = ctypes.c_ulong(0)
        x, y = ctypes.c_int(0), ctypes.c_int(0)
        width, height = ctypes.c_uint(0), ctypes.c_uint(0)
        border = ctypes.c_uint(0)
        depth = ctypes.c_uint(0)
        seen = self.errors.count
        if not self.x.XGetGeometry(self.handle, window, ctypes.byref(root), ctypes.byref(x),
                                   ctypes.byref(y), ctypes.byref(width), ctypes.byref(height),
                                   ctypes.byref(border), ctypes.byref(depth)) \
                or self.errors.count != seen:
            raise RuntimeError("window 0x%x is gone" % window)
        return width.value, height.value

    def children(self, window):
        root = ctypes.c_ulong(0)
        parent = ctypes.c_ulong(0)
        children = ctypes.POINTER(ctypes.c_ulong)()
        count = ctypes.c_uint(0)
        seen = self.errors.count
        if not self.x.XQueryTree(self.handle, window, ctypes.byref(root), ctypes.byref(parent),
                                 ctypes.byref(children), ctypes.byref(count)) \
                or self.errors.count != seen:
            return []
        try:
            return [children[i] for i in range(count.value)]
        finally:
            self.x.XFree(children)


def find_window_by_name(name, display=None):
    """The deepest window whose title is exactly `name`, or None.

    Windows get reparented: the decorated window a window manager shows is a frame
    around the client window, and the frame carries the same title, so the search
    walks the whole tree breadth first and keeps the deepest match - the engine's
    own window, not the frame drawn around it.
    """
    own = display is None
    display = display or XDisplay()
    encoded = name.encode("utf-8")
    found = None
    depth = 0
    level = [display.root()]
    while level:
        depth += 1
        nxt = []
        for window in level:
            title = display.name_of(window)
            if title is not None and title.encode("utf-8") == encoded:
                found = window          # deeper levels overwrite this one
            nxt.extend(display.children(window))
        level = nxt
        if depth > 12:                  # reparenting is one or two levels deep
            break
    if own:
        display.close()
    return found


def resize_window(window, width, height, display=None):
    """Ask the server to make `window` WIDTHxHEIGHT; returns what it reports after.

    The size reported at the end is polled for a moment rather than read once:
    XSync only waits for the server to have done what *this* client asked, and the
    window manager answers a resize with a configure request of its own a little
    later, so a single read right after the call still shows the old size.  It is
    worth stopping here rather than in the caller: a test that measures the frame
    buffer instead (which is what tests/test_resize.py does) gets the truth from
    the engine itself, while a person running this from a shell wants to see the
    number they asked for.
    """
    own = display is None
    display = display or XDisplay()
    before = display.geometry(window)
    status = display.x.XResizeWindow(display.handle, window, width, height)
    display.x.XFlush(display.handle)
    display.x.XSync(display.handle, 1)      # the server has answered by now
    after = before
    for _ in range(10):
        after = display.geometry(window)
        if after != before:
            break
        time.sleep(0.03)
    if own:
        display.close()
    return before, after, bool(status)


def iconify_window(window, display=None):
    """Ask to minimise `window`; True when the window manager took the request.

    XIconifyWindow sends the WM_CHANGE_STATE message a minimise button sends and
    unmaps the window itself; without a window manager the message goes nowhere
    but the unmap - which is the part that leaves a swapchain with nothing to
    present to - still happens.  restore_window() puts it back.
    """
    own = display is None
    display = display or XDisplay()
    asked = bool(display.x.XIconifyWindow(display.handle, window, display.screen()))
    display.x.XFlush(display.handle)
    display.x.XSync(display.handle, 1)      # the server has answered by now
    if own:
        display.close()
    return asked


def restore_window(window, display=None):
    """Map `window` again, after iconify_window() took it off the screen."""
    own = display is None
    display = display or XDisplay()
    display.x.XMapWindow(display.handle, window)
    display.x.XFlush(display.handle)
    display.x.XSync(display.handle, 1)
    if own:
        display.close()


def main(argv):
    args = list(argv)
    named = None
    mode = "resize"
    rest = []
    while args:
        argument, args = args[0], args[1:]
        if argument == "--name":
            if not args:
                raise SystemExit(__doc__)
            named, args = args[0], args[1:]
        elif argument in ("--iconify", "--restore"):
            mode = argument[2:]
        else:
            rest.append(argument)

    if named is None:
        if len(rest) != (3 if mode == "resize" else 1):
            raise SystemExit(__doc__)
        window = int(rest[0], 0)
        sizes = [int(v) for v in rest[1:]]
    else:
        if len(rest) != (2 if mode == "resize" else 0):
            raise SystemExit(__doc__)
        window = None
        sizes = [int(v) for v in rest]
    if mode == "resize" and (len(sizes) != 2 or min(sizes) <= 0):
        raise SystemExit("width and height have to be positive")

    display = XDisplay()
    if named is not None:
        window = find_window_by_name(named, display)
        if window is None:
            display.close()
            raise SystemExit("no window called %r on this display" % named)

    if mode == "resize":
        width, height = sizes
        before, after, accepted = resize_window(window, width, height, display)
        print("window 0x%x: %dx%d -> asked for %dx%d, server now reports %dx%d (request %s)"
              % (window, before[0], before[1], width, height, after[0], after[1],
                 "accepted" if accepted else "refused"))
    elif mode == "iconify":
        before = display.geometry(window)
        asked = iconify_window(window, display)
        print("window 0x%x %dx%d: asked to minimise%s"
              % (window, before[0], before[1], "" if asked else " (no window manager answered)"))
    else:
        before = display.geometry(window)
        restore_window(window, display)
        print("window 0x%x %dx%d: mapped again" % (window, before[0], before[1]))
    display.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
