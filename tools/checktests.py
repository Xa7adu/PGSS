#!/usr/bin/env python3
"""Run every test in tests/ and assert the expectations each run prints.

Every test in tests/ prints what it is about to prove: the pixels it expects, the
bitmap it expects to see there, the compare box whose screenshots have to agree.
Running a test by hand and reading those numbers is fine once and tedious every
time, so this script does the loop: it starts the engine for each documented
case, reads the expectations out of the run's own output, and checks them against
the screenshot the same run wrote.  A test only passes when the pictures agree
with the numbers the test printed, and the exit code is non-zero if any of them
did not.

    python3 tools/checktests.py                  # the whole suite
    python3 tools/checktests.py blend depth      # only cases whose name matches
    PGSS_CHECK_BIN=./build/Project1 python3 tools/checktests.py

The cases are the ones the test docstrings document, including the runs that need
an environment knob (a camera move, a font size, a movie position) and the run
that resizes the window through Xlib, which needs a display.  Three kinds of
expectation are checked:

  * pixel samples - "pixel C:R must be tests/assets/tint.png" or "must be
    #000000".  A bitmap name is resolved to the colour of its own texels with the
    same script, so the fixture files are the source of truth, not this script.
    tests/test_blend.py allows one unit in a channel because the expected colour
    is rounded twice; the depth samples have to be exact.
  * printed pngstats commands - --texel-map (every opaque texel has to be exact)
    and --compare with a comment that says whether the two pictures must agree or
    must differ.  Only the commands whose main file is the screenshot this case
    just wrote are run, so the second camera block in the depth log does not make
    the first run look for a screenshot it never took.
  * a few things no single screenshot can show, checked in code: the text sprite
    has to grow with the requested point size and has to put ink on the frame
    buffer; two movie positions have to give two different pictures; a movie left
    to run on its own has to advance its clock frame after frame instead of
    stalling or leaping; and a run that has been told its device makes small
    textures has to say in its log which of its pictures it therefore refused.
  * and, in every case, the engine's own validation log.  The Vulkan validation
    layer is asked for on purpose (VKGraphics::createInstance) and the engine
    prints whatever its debug messenger reports, so a texture freed while a frame
    is still sampling it, a VkImage whose memory was taken away under it, or a
    barrier naming a layout the command buffer was never told about fails the run
    that produced it - even when the pictures came out right.
"""

import os
import re
import statistics
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.environ.get("PGSS_CHECK_BIN", os.path.join(ROOT, "build", "Project1"))
PNGSTATS = os.path.join(HERE, "pngstats.py")
PYTHON = sys.executable or "python3"
TIMEOUT = 300

# ---------------------------------------------------------------- help

_colour_cache = {}


def fixture_colour(path):
    """The colour a uniform fixture shows, read from the file itself."""
    if path not in _colour_cache:
        out = run_command([PYTHON, PNGSTATS, abs_path(path), "--pixel", "8:8"])
        m = re.search(r"pixel \(8,8\): #([0-9a-f]{6})", out)
        if not m:
            raise RuntimeError("cannot read the colour of %s from: %s" % (path, out))
        _colour_cache[path] = "#" + m.group(1)
    return _colour_cache[path]


def abs_path(path):
    return path if os.path.isabs(path) else os.path.join(ROOT, path)


def run_command(argv, env=None):
    """Run a command in the project root and return its combined output."""
    proc = subprocess.run(argv, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, timeout=TIMEOUT)
    output = proc.stdout + ("" if proc.returncode == 0 else "\n(exit %d)" % proc.returncode)
    run_command.last_code = proc.returncode
    return output


def engine(extra_argv, env=None):
    argv = [BIN, "--no-audio"] + extra_argv
    full = dict(os.environ)
    if env:
        full.update(env)
    return run_command(argv, full)


# ---------------------------------------------------------------- cases
# Every entry is one documented run: the engine arguments, the environment, the
# screenshot it is expected to leave behind, and how strictly its samples have to
# match (1 unit per channel for the blend colours, 0 for everything else).

CASES = [
    dict(name="readback", argv=["--max-frames", "10", "--screenshot", "/tmp/rb.png",
                                "tests/test_readback.py"], shot="/tmp/rb.png"),
    dict(name="blend", argv=["--max-frames", "12", "--screenshot", "/tmp/b.png",
                             "tests/test_blend.py"], shot="/tmp/b.png", tol=1),
    dict(name="pipelines_world", argv=["--screenshot", "/tmp/p_world.png",
                                       "tests/test_pipelines.py"],
         env={"PGSS_TEST_MODE": "world"}, shot="/tmp/p_world.png"),
    dict(name="pipelines_hud", argv=["--screenshot", "/tmp/p_hud.png",
                                     "tests/test_pipelines.py"],
         env={"PGSS_TEST_MODE": "hud"}, shot="/tmp/p_hud.png"),
    dict(name="pipelines_both", argv=["--screenshot", "/tmp/p_both.png",
                                      "tests/test_pipelines.py"],
         env={"PGSS_TEST_MODE": "both"}, shot="/tmp/p_both.png"),
    dict(name="font16", argv=["--screenshot", "/tmp/f16.png", "tests/test_font.py"],
         env={"PGSS_TEST_FONT_SIZE": "16"}, shot="/tmp/f16.png"),
    dict(name="font48", argv=["--screenshot", "/tmp/f48.png", "tests/test_font.py"],
         env={"PGSS_TEST_FONT_SIZE": "48"}, shot="/tmp/f48.png", hook="font"),
    dict(name="movie0", argv=["--screenshot-frame", "4", "--screenshot", "/tmp/m0.png",
                              "tests/test_movie.py"],
         env={"PGSS_TEST_TIME": "0.00"}, shot="/tmp/m0.png", hook="movie_state"),
    dict(name="movie04", argv=["--screenshot-frame", "4", "--screenshot", "/tmp/m04.png",
                               "tests/test_movie.py"],
         env={"PGSS_TEST_TIME": "0.04"}, shot="/tmp/m04.png"),
    dict(name="movie24", argv=["--screenshot-frame", "4", "--screenshot", "/tmp/m1.png",
                               "tests/test_movie.py"],
         env={"PGSS_TEST_TIME": "0.24"}, shot="/tmp/m1.png"),
    dict(name="movieclock", argv=["tests/test_movie.py"],
         env={"PGSS_TEST_PIN_FROM": "999", "PGSS_TEST_FRAMES": "45"},
         shot=None, hook="movie_clock"),
    # keys needs tools/keysdrive.sh, not a bare engine run: the script's delayed
    # focus flips only ever tick when the focus state keeps changing, and a bare
    # run hangs on an unfocused window the whole time - Xvfb focus is decided by
    # the order windows map, which is a coin toss across processes (it passed
    # twice and failed four times in a row). The driver clicks every two frames
    # so a tick is always pending, and stops with one release before quitting,
    # which lands the flip and leaves the engine's exit in the plain state the
    # script's keylog expects. The engine cannot import the .sh as a script,
    # so the case has always been a smoke test that a bad script argument
    # exits without a crash; with the error screen now freezing the window on
    # that failure, the case carries a frame cap of its own: the frozen loop
    # ends the way every bounded case's run ends, and the exit the case grades
    # stays the one it always graded.
    dict(name="keys", argv=["--max-frames", "80", "tools/keysdrive.sh"],
         needs_display=True, self_checks=True),
    # The error screen: a script whose main() dies mid-game.  The window has to
    # go black on the traceback and stay frozen on it; the frame cap is what
    # ends a harness run nobody closes the window of, and the exit code is how
    # the run says it ended on an error.  The log carries the claim that the
    # exception was shown in the window; the message itself is the
    # error_screen hook's to read back out of the screenshot.
    dict(name="error", argv=["--max-frames", "12", "--screenshot", "/tmp/error.png",
                             "tests/test_error.py"],
         shot="/tmp/error.png", needs_display=True, self_checks=True,
         hook="error_screen"),
    dict(name="resize", argv=["--screenshot", "/tmp/rs.png", "tests/test_resize.py"],
         shot="/tmp/rs.png", needs_display=True),
    # A screenshot that is still waiting to be read back when the player drags a
    # border: its pixels were copied for the size the window had then, so the PNG
    # has to come out at that size and not at the one the window has reached by
    # the time the bytes are read (or lost, which is what it used to be).
    dict(name="grabresize", argv=["--max-frames", "60", "--screenshot-frame", "6",
                                  "--screenshot", "/tmp/grabresize.png",
                                  "tests/test_grabresize.py"],
         shot="/tmp/grabresize.png", needs_display=True, self_checks=True),
    dict(name="depth_front", argv=["--max-frames", "35", "--screenshot", "/tmp/d_front.png",
                                   "tests/test_depth3d.py"], shot="/tmp/d_front.png"),
    dict(name="depth_side", argv=["--max-frames", "100", "--screenshot", "/tmp/d_side.png",
                                  "tests/test_depth3d.py"], shot="/tmp/d_side.png"),
    # A glTF model that carries its own pictures inside itself: two quads whose
    # textures are base64 data URIs, sized so that texel centres land on pixel
    # centres at this camera.  The test grades its own lines, including eight
    # pixels that may not be off by even one colour channel.
    dict(name="model_uv", argv=["--max-frames", "8", "--screenshot", "/tmp/m3d_uv.png",
                                "tests/test_model3d.py"], shot="/tmp/m3d_uv.png",
         needs_display=True, self_checks=True),
    # NoelCap.glb, the export the engine is developed against: its dimensions,
    # its picture size, and the billboard answers a sprite gives when the model
    # file it asked for is not there.
    dict(name="model_cap", argv=["--max-frames", "8", "--screenshot", "/tmp/m3d_cap.png",
                                 "tests/test_model3d_cap.py"], shot="/tmp/m3d_cap.png",
         needs_display=True, self_checks=True),
    # The Face flag (PG_SPRITE_FACE): either Sprite3D mode pinned camera-facing or
    # fixed in the world.  Six runs: a billboard (quads.png) read from the front
    # (auto/camera show its front, world shows its mirrored back) and a model
    # (model_uv.gltf) read from behind (auto/world keep its fixed layout, camera
    # turns it to the viewer).  The model's auto answer equals its world answer,
    # which is the fixed answer those sprites gave before the flag existed.  Each
    # run grades its own got/must lines and its screenshot's pixels.
    dict(name="face_auto", argv=["--max-frames", "8", "--screenshot", "/tmp/face_auto.png",
                                 "tests/test_sprite_face.py"], shot="/tmp/face_auto.png",
         env={"PGSS_TEST_FACE": "auto"}, needs_display=True, self_checks=True),
    dict(name="face_world", argv=["--max-frames", "8", "--screenshot", "/tmp/face_world.png",
                                  "tests/test_sprite_face.py"], shot="/tmp/face_world.png",
         env={"PGSS_TEST_FACE": "world"}, needs_display=True, self_checks=True),
    dict(name="face_camera", argv=["--max-frames", "8", "--screenshot", "/tmp/face_camera.png",
                                   "tests/test_sprite_face.py"], shot="/tmp/face_camera.png",
         env={"PGSS_TEST_FACE": "camera"}, needs_display=True, self_checks=True),
    dict(name="face_model_auto", argv=["--max-frames", "8", "--screenshot", "/tmp/face_model_auto.png",
                                       "tests/test_sprite_face.py"], shot="/tmp/face_model_auto.png",
         env={"PGSS_TEST_FACE": "model_auto"}, needs_display=True, self_checks=True),
    dict(name="face_model_world", argv=["--max-frames", "8", "--screenshot", "/tmp/face_model_world.png",
                                        "tests/test_sprite_face.py"], shot="/tmp/face_model_world.png",
         env={"PGSS_TEST_FACE": "model_world"}, needs_display=True, self_checks=True),
    dict(name="face_model_camera", argv=["--max-frames", "8", "--screenshot", "/tmp/face_model_camera.png",
                                         "tests/test_sprite_face.py"], shot="/tmp/face_model_camera.png",
         env={"PGSS_TEST_FACE": "model_camera"}, needs_display=True, self_checks=True),
    # Sprites and textures coming and going every frame, with a quad that never
    # changes as the control.  The test grades its own lines; the screenshot says
    # whether the frames that survived the churn still show what they should.
    dict(name="churn", argv=["--max-frames", "300", "--screenshot", "/tmp/churn.png",
                             "tests/test_churn.py"], shot="/tmp/churn.png",
         self_checks=True),
    # One picture over this device's texture cap and one under it, with a third
    # sprite behind them so that "not drawn" cannot be mistaken for "drawn black".
    # The cap is PGSS_MAX_TEXTURE, which the engine accepts only as a lowering of
    # what the device reported.  Which of the two pictures was refused is in the
    # engine's log and nowhere else - a sprite with no texture draws nothing, so
    # the screenshot shows the background either way - which is why this case names
    # a hook as well as the pixels and the numbers the run prints about itself.
    dict(name="bigtexture", argv=["--screenshot", "/tmp/bt.png",
                                  "tests/test_bigtexture.py"],
         env={"PGSS_MAX_TEXTURE": "24"}, shot="/tmp/bt.png",
         self_checks=True, hook="texture_cap"),
    # More sprites than the engine's first vertex buffer holds.  The picture is
    # judged against a reference the test writes itself, so a sprite the growth
    # left out of the buffer is a wall of mismatched texels rather than a rumour;
    # the run's own lines say how big the grid is and that both frame slots grew.
    dict(name="growth", argv=["--screenshot", "/tmp/vg.png",
                              "tests/test_vertexgrowth.py"], shot="/tmp/vg.png",
         self_checks=True),
    # Presents that the driver refuses as merely "suboptimal", asked for on
    # purpose with PGSS_FORCE_SUBOPTIMAL.  The engine answers two of them with a
    # swapchain rebuild and then stops, because answering the third would mean
    # answering the fourth; the log is where that decision is visible, so this
    # case names a hook, and the test's own lines and the pixel sample say that
    # the run kept drawing frames through the two rebuilds it did spend.
    dict(name="suboptimal", argv=["--max-frames", "40", "--screenshot", "/tmp/sub.png",
                                  "tests/test_suboptimal.py"],
         env={"PGSS_FORCE_SUBOPTIMAL": "6", "PGSS_TEST_FRAMES": "12"},
         shot="/tmp/sub.png", self_checks=True, hook="suboptimal"),
    # Which part of a picture a sprite shows, told by the colour that reaches the
    # window: tests/assets/quads.png is four colours in four places, so a source
    # rectangle that was ignored cannot pass for one that was obeyed.  The rest of
    # the questions - what the ids answer back, what survives a picture change -
    # are the run's own lines.
    dict(name="sourcerect", argv=["--max-frames", "12", "--screenshot", "/tmp/sr.png",
                                  "tests/test_sourcerect.py"], shot="/tmp/sr.png",
         self_checks=True),
]

SAMPLE_RE = re.compile(r"pixel (\d+):(\d+) must be (#[0-9a-fA-F]{6}|\S+)"
                       r"(?: alpha (\d+))?")
# Anything the Vulkan validation layer told the engine while a case was running.
VALIDATION_RE = re.compile(r"\[pgss\] validation: (.*)")
CAMERA_RE = re.compile(r"camera [AB] .*? -> (\S+\.png) \(stop that run")
CMD_RE = re.compile(r"^\s*python3 tools/pngstats\.py \S.*$")
TEXEL_RE = re.compile(r"(\d+) opaque texels looked at: (\d+) exact, (\d+) red/blue "
                      r"exchanged, (\d+) mirrored top bottom, (\d+) mirrored left "
                      r"right, (\d+) unrelated, (\d+) outside the image")
COMPARE_RE = re.compile(r"(\d+) pixels compared, (\d+) identical \(([\d.]+)%\), "
                        r"(\d+) different, worst channel gap (\d+)")
RASTER_RE = re.compile(r"rasterised to (\d+)x(\d+) texels")
SIZE_RE = re.compile(r"font size   : (\d+) \(reported by the engine: (\d+)\)")
BOX_RE = re.compile(r"(?:covers|over) the box (\d+) (\d+) (\d+) (\d+)")
CLOCK_RE = re.compile(r"frame +\d+: movie clock ([\d.]+) s")
DURATION_RE = re.compile(r"duration    : ([\d.]+) s, status (\d+)")
# The two lines that say how large a texture the run was allowed to ask for, and
# which picture it then refused - see hook_texture_cap.
CAP_RE = re.compile(r"engine ready: .*textures up to (\d+)x(\d+)")
REFUSAL_RE = re.compile(r"a (\d+)x(\d+) picture does not fit the (\d+) texels "
                        r"this device allows on a side")
# A script that checks itself - tests/test_keys.py - prints one line per expectation
# in this shape, so the numbers do not have to be repeated here:
#     left: frames still held 4 frames after the release   got 0     must be 0  [ok]
MARK_RE = re.compile(r"\bgot\s+(?P<got>\S+)\s+must be\s+(?P<at_least>at least\s+)?"
                     r"(?P<want>\S+)\s+\[(?P<mark>ok|FAIL)\]\s*$")


def parse_self_checks(log, name, rep):
    """Count the expectations a test judged for itself, and report the ones it failed.

    Returns (checks, failures).  A test that exits non-zero because one of its own
    expectations came out wrong has explained itself; a test that exits non-zero
    without saying so is the engine failing, which is a different complaint.
    """
    checks = failures = 0
    for line in log.splitlines():
        m = MARK_RE.search(line)
        if not m:
            continue
        label = line[:m.start()].strip().rstrip(":")
        checks += 1
        got, want, at_least, mark = m.group("got"), m.group("want"), m.group("at_least"), m.group("mark")
        if got.isdigit() and want.isdigit():
            got, want = int(got), int(want)
            ok = (got >= want) if at_least else (got == want)
        else:
            ok = got == want and not at_least
        if mark == "FAIL" or not ok:
            failures += 1
            rep.problem(name, "%s: got %s, must be %s%s (the run said [%s])"
                        % (label, got, "at least " if at_least else "", want, mark))
    return checks, failures


class Report:
    """One line per case, plus the reasons a case failed."""

    def __init__(self):
        self.failed = []
        self.problems = {}

    def problem(self, case, text):
        self.problems.setdefault(case, []).append(text)

    def finish(self, name, checks):
        bad = self.problems.get(name, [])
        if bad:
            self.failed.append(name)
            print("FAIL %s (%d checks failed)" % (name, len(bad)))
            for line in bad:
                print("     %s" % line)
        else:
            print("ok   %s (%d checks)" % (name, checks))


def check_validation(log, name, rep):
    """Every run has to leave the validation layer with nothing to say.

    The engine asks for VK_LAYER_KHRONOS_validation and prints what its debug
    messenger reports (VKGraphics::setupDebugMessenger / debugCallback), so a
    texture freed while a frame is still sampling it, a VkImage whose memory was
    taken away under it, a barrier naming a layout the command buffer was never
    told about, or a submit on a fence that is still armed all show up in the log
    - even when the pictures happen to come out right, which is exactly why this
    is asked of every case and not only of the churn test.

    One check per case, and the messages themselves are the complaint.
    """
    hits = VALIDATION_RE.findall(log)
    if not hits:
        return 1
    unique = []
    for line in hits:
        if line not in unique:
            unique.append(line)
    shown = unique[:6]
    if len(unique) > len(shown):
        shown.append("... (%d further kinds)" % (len(unique) - len(shown)))
    rep.problem(name, "%d validation message(s), for example:\n       %s"
                % (len(hits), "\n       ".join(shown)))
    return 1


def check_pixels(log, case, rep):
    """Assert every 'pixel C:R must be ...' sample meant for this screenshot."""
    tol = case.get("tol", 0)
    current = case.get("shot")
    count = 0
    for line in log.splitlines():
        cam = CAMERA_RE.search(line)
        if cam:
            current = cam.group(1)
            continue
        m = SAMPLE_RE.search(line)
        if not m or current != case.get("shot"):
            continue
        col, row, want, alpha = m.group(1), m.group(2), m.group(3), m.group(4)
        if not want.startswith("#"):
            want = fixture_colour(want)
        out = run_command([PYTHON, PNGSTATS, case["shot"], "--pixel", "%s:%s" % (col, row)])
        got = re.search(r"pixel \(\d+,\d+\): #(......) alpha (\d+)", out)
        if not got:
            rep.problem(case["name"], "pixel %s:%s: cannot read it from %s"
                        % (col, row, case["shot"]))
            continue
        got_rgb, got_alpha = "#" + got.group(1), int(got.group(2))
        gap = max(abs(int(want[i:i + 2], 16) - int(got_rgb[i:i + 2], 16)) for i in (1, 3, 5))
        if gap > tol:
            rep.problem(case["name"], "pixel %s:%s is %s, must be %s (channel gap %d)"
                        % (col, row, got_rgb, want, gap))
        elif alpha is not None and abs(int(alpha) - got_alpha) > tol:
            rep.problem(case["name"], "pixel %s:%s has alpha %d, must be %s"
                        % (col, row, got_alpha, alpha))
        count += 1
    return count


def collect_commands(log, case):
    """The pngstats commands in this run's output that judge its own screenshot.

    Only --texel-map and --compare carry a verdict a screenshot can fail; a run's
    --pixel and --cell-box lines are read by the sample checks and by the hooks
    instead, so they are passed over here.  A command counts for a case only when
    the file it is *about* is that case's screenshot, which is what stops the
    second camera block in the depth log from blaming the first run for a
    screenshot it never took.  Nothing is run yet: a compare names a screenshot
    belonging to another case, so the commands are run once every case has run.
    """
    pending = []
    for line in log.splitlines():
        if not CMD_RE.match(line):
            continue
        command, _, comment = line.partition("#")
        tokens = command.strip().split()
        if len(tokens) < 6:
            continue
        if "--texel-map" not in tokens and "--compare" not in tokens:
            continue
        if abs_path(tokens[2]) != abs_path(case.get("shot") or ""):
            continue
        pending.append({"name": case["name"], "argv": [PYTHON, PNGSTATS] + tokens[2:],
                        "tokens": tokens, "want": comment.strip()})
    return pending


def judge_command(result, rep):
    """Verdict on one collected command: None when it met its printed want."""
    out, tokens, want, name = result["output"], result["tokens"], result["want"], result["name"]
    main, other = tokens[2], (tokens[4] if "--compare" in tokens else tokens[4])
    if "--texel-map" in tokens:
        m = TEXEL_RE.search(out)
        if not m:
            rep.problem(name, "the texel map check printed no summary: %s" % out.strip())
            return
        looked, exact = int(m.group(1)), int(m.group(2))
        wrong = sum(int(m.group(i)) for i in range(3, 8))
        if looked == 0:
            rep.problem(name, "the texel map found no opaque texels to look at in %s" % other)
        elif wrong:
            rep.problem(name, "%s is not laid texel for texel over the box: %d of %d opaque "
                        "texels are wrong\n       %s"
                        % (other, wrong, looked, out.strip().splitlines()[-1]))
        elif exact != looked:
            rep.problem(name, "texel map looked at %d texels but only reported %d exact: %s"
                        % (looked, exact, out.strip()))
        return
    m = COMPARE_RE.search(out)
    if not m:
        rep.problem(name, "the compare check printed no summary: %s" % out.strip())
        return
    total, same, share, different, worst = (int(m.group(1)), int(m.group(2)), float(m.group(3)),
                                            int(m.group(4)), int(m.group(5)))
    if total == 0:
        rep.problem(name, "nothing in the compare box of %s and %s was opaque in both"
                    % (main, other))
    elif "identical" in want and share < 95.0:
        rep.problem(name, "%s and %s agree in only %d of %d pixels (%.1f%%), and %s"
                    % (main, other, same, total, share, want or "they have to agree"))
    elif "differ in most" in want and share >= 50.0:
        rep.problem(name, "%s and %s agree in %.1f%% of %d pixels, and %s"
                    % (main, other, share, total, want or "they have to differ in most"))
    elif "differ" in want and "differ in most" not in want:
        if different * 100 < total or worst < 32:
            rep.problem(name, "%s and %s differ in only %d of %d pixels, worst channel gap "
                        "%d, and %s" % (main, other, different, total, worst,
                                        want or "they have to differ"))
    return None


def run_commands(pending, rep):
    for item in pending:
        try:
            item["output"] = run_command(item["argv"])
        except Exception as exc:
            rep.problem(item["name"], "the check itself broke: %r" % (exc,))
            continue
        judge_command(item, rep)
    return len(pending)


# ---------------------------------------------------------------- hooks


def cell_rows(shot, box):
    out = run_command([PYTHON, PNGSTATS, shot, "--grid", "8x6", "--cell-box"] + list(box))
    return [l for l in out.splitlines() if l.startswith("row ")]


def hook_font(logs, rep):
    """The text has to grow with the size, and it has to be inked on screen."""
    small, big = logs["font16"], logs["font48"]
    for name, log, want in (("font16", small, 16), ("font48", big, 48)):
        m = SIZE_RE.search(log)
        if not m or int(m.group(1)) != want or int(m.group(2)) != want:
            rep.problem(name, "the engine did not report %d point font: %s"
                        % (want, m.group(0) if m else "nothing"))
    dims = {}
    for name in ("font16", "font48"):
        m = RASTER_RE.search(logs[name])
        if not m:
            rep.problem(name, "the text sprite reported no texture size")
            return 0
        dims[name] = (int(m.group(1)), int(m.group(2)))
    (w0, h0), (w1, h1) = dims["font16"], dims["font48"]
    checks = 1
    if not (w1 > w0 and h1 > h0):
        rep.problem("font48", "the same text at 48 points is %dx%d, at 16 it was %dx%d"
                    % (w1, h1, w0, h0))
    for name in ("font16", "font48"):
        box = BOX_RE.search(logs[name])
        if not box:
            rep.problem(name, "the test printed no box for its text")
            continue
        rows = cell_rows(logs[name + ":shot"], box.groups())
        cells = [c for r in rows for c in r.split(": ", 1)[1].split()]
        inked = sum(1 for c in cells if not c.endswith("/-"))
        strokes = [float(c.split("/")[0]) for c in cells]
        checks += 1
        if not cells:
            rep.problem(name, "no cells were read inside the printed text box")
        # A third, not half: the sprite's box is the font's whole line box, and a
        # proportional font leaves the ascent and descent bands above and below
        # the letters blank whatever the text is, so half the cells are never ink.
        elif inked * 3 < len(cells):
            rep.problem(name, "only %d of %d cells in the text box hold ink; the picture "
                        "is mostly blank" % (inked, len(cells)))
        elif not strokes or max(strokes) < 10.0:
            rep.problem(name, "the brightest cell in the text box measures %.1f; text is "
                        "drawn white, so nothing here is ink" % (max(strokes) if strokes
                                                                 else 0.0))
    return checks


def hook_movie_state(logs, rep):
    """What the movie has to report about itself while it plays.

    The pictures a seek produces are judged by the printed --compare commands;
    this hook covers what the script reads back through the Movie class instead.
    """
    log = logs["movie0"]
    checks = 0
    m = DURATION_RE.search(log)
    if not m:
        rep.problem("movie0", "the run reported no duration")
        return 0
    duration, status = float(m.group(1)), int(m.group(2))
    checks += 1
    if abs(duration - 0.400) > 0.05:
        rep.problem("movie0", "the clip is 10 frames at 25 fps, but the engine reports "
                    "%.3f s" % duration)
    if status != 0:
        rep.problem("movie0", "the engine reports status %d while the movie is playing "
                    "(PLAYING is 0)" % status)
    m = re.search(r"movie sprite: handle (\d+) \(the engine reports (\d+)\)", log)
    checks += 1
    if not m or m.group(1) != m.group(2):
        rep.problem("movie0", "the script and the engine disagree about which sprite the "
                    "movie draws: %s" % (m.group(0) if m else "no line"))
    m = re.search(r"movie volume: ([\d.]+)", log)
    checks += 1
    if not m or abs(float(m.group(1)) - 0.5) > 0.01:
        rep.problem("movie0", "Movie.Volume reads back as %s after being set to 0.5"
                    % (m.group(1) if m else "nothing"))
    decoded = [t for t in re.findall(r"sprite texture now (\d+)x(\d+) texels", log)
               if t == ("64", "48")]
    checks += 1
    if not decoded:
        rep.problem("movie0", "the sprite kept its own picture: no frame of the "
                    "clip was ever decoded into it")
    return checks


def hook_movie_clock(logs, rep):
    """Left to itself, the clock has to walk the clip once per frame time.

    A 0.400 s clip played in a 60 fps window runs out every 24 frames, so the 46
    frames this case reports have to wrap it about twice.  The clock may sit on one
    value for a frame or two - 25 fps content shown in a 60 fps window repeats each
    decoded picture - but it may not stall, may not leap more than a frame's worth,
    and may not restart somewhere other than the start of the clip.  The old bug
    this replaced held one picture for ten frames and then jumped, so both the
    stall and the leap are named here.

    A frame's worth is measured from the run rather than fixed here, because a
    healthy run advances the movie by real time: the median positive clock step is
    then one frame interval, 0.017 s at 60 fps.  The leap bound is four measured
    intervals with a floor of 0.15 s, and it has to be generous.  The engine waits
    for the presentation engine whenever more than one image is in flight, and a
    display that is behind - or another process competing for the GPU, which is how
    the numbers below were taken - hands back whole refresh intervals at once:
    single frames of 33, 50, 67 and 83 ms were measured here while the average
    stayed at 60 fps, so a frame that catches up by several intervals or repeats a
    picture for a few extra presentations is pacing, not the old bug.  Four
    intervals and the 0.15 s floor still catch the 0.400 s jump the old bug ended
    its holds with, and eight presentations in a row still catch the ten-frame hold
    it started with.
    """
    log = logs["movieclock"]
    clocks = [float(m.group(1)) for m in CLOCK_RE.finditer(log)]
    m = DURATION_RE.search(log)
    duration = float(m.group(1)) if m else 0.400
    if len(clocks) < 10:
        rep.problem("movieclock", "the run reported only %d clock values" % len(clocks))
        return 0
    checks = 0
    wraps = 0
    held = 0
    longest_held = 0
    steps = sorted(cur - prev for prev, cur in zip(clocks, clocks[1:])
                   if 0.001 < cur - prev < 0.5)
    frame_step = statistics.median(steps) if steps else duration / 10.0
    leap_after = max(4.0 * frame_step, 0.15)
    for previous, current in zip(clocks, clocks[1:]):
        step = current - previous
        checks += 1
        if step < -0.001:
            wraps += 1
            held = 0
            if previous < 0.8 * duration:
                rep.problem("movieclock", "the clock ran out at %.3f s of a %.3f s clip, "
                            "which is too early" % (previous, duration))
            if current > 0.06:
                rep.problem("movieclock", "the clock went from %.3f back to %.3f, which is "
                            "not the start of the clip" % (previous, current))
        elif step > leap_after:
            rep.problem("movieclock", "the clock leapt %.3f s in one frame (%.3f -> %.3f), "
                        "more than the %.3f s a frame may cover once it has waited for "
                        "its image and caught up"
                        % (step, previous, current, leap_after))
            held = 0
        elif step < 0.001:
            held += 1
            longest_held = max(longest_held, held)
        else:
            held = 0
    if longest_held >= 7:
        rep.problem("movieclock", "the clock stood on one value for %d frames in a row, "
                    "longer than a display running behind by a few refresh intervals "
                    "can account for" % (longest_held + 1))
    frames = len(clocks)
    # Measured the same way: the clip has to come round once per its own length of
    # real time, and real time here is the frame interval the run actually ran at.
    expected = int((frames - 1) * frame_step / duration) if duration else 0
    checks += 1
    if expected and wraps < expected:
        rep.problem("movieclock", "%d frames is %.2f s of a %.3f s clip, but the clock only "
                    "wrapped %d time(s)" % (frames, (frames - 1) * frame_step, duration, wraps))
    if wraps > expected + 2:
        rep.problem("movieclock", "the clock wrapped %d times in %d frames, which is faster "
                    "than real time on a %.3f s clip" % (wraps, frames, duration))
    return checks


def hook_texture_cap(logs, rep):
    """A refusal the engine did not write down is indistinguishable from a bug.

    The bigtexture case caps the device at 24 texels on a side so that one of the
    pictures in its scene (127x240) is over the line and the other (16x16) is under
    it.  What the screenshot can show is only the end of the story: a sprite with
    no texture is not drawn at all, so the pixel where the refused picture was
    asked for is the background either way - whether the engine refused it, or
    never got round to trying, or drew the sprite somewhere else entirely.  The
    engine's log is the only place that says which picture it refused and what it
    did not fit into, so the log carries the check.
    """
    log = logs["bigtexture"]
    checks = 0
    checks += 1
    m = CAP_RE.search(log)
    if not m or int(m.group(1)) != 24 or int(m.group(2)) != 24:
        rep.problem("bigtexture", "the run did not report the 24x24 texture cap it was "
                    "asked to run under")
    refused = [(int(w), int(h), int(cap)) for w, h, cap in
               (m.groups() for m in REFUSAL_RE.finditer(log))]
    checks += 1
    if refused != [(127, 240, 24)]:
        rep.problem("bigtexture", "the log refused %s; it should have refused exactly a "
                    "127x240 picture that did not fit 24 texels"
                    % (", ".join("%dx%d at %d" % item for item in refused) or "nothing"))
    return checks


def hook_suboptimal(logs, rep):
    """Two rebuilds for a refused present, and no third.

    A "suboptimal" answer from the presentation engine is not a size the engine
    can miss - recreateSwapChain() measures the window every time it runs - so an
    engine that answered every one of them would rebuild the swapchain, its depth
    buffer, its six pipelines and every semaphore once per frame until the run
    stopped.  The suboptimal case asks for six of them by way of
    PGSS_FORCE_SUBOPTIMAL, which makes the run walk both halves of the answer in
    one go, and the log is the only place the decision shows: the screenshots look
    the same whether the engine rebuilt twice or twenty times.
    """
    log = logs["suboptimal"]
    checks = 0
    checks += 1
    m = re.search(r"the next (\d+) presents will be reported as suboptimal", log)
    if not m or int(m.group(1)) != 6:
        rep.problem("suboptimal", "the run did not report the six pretended presents it "
                    "was asked to have: %s" % (m.group(0) if m else "nothing"))
    pretended = [int(n) for n in re.findall(r"reported as suboptimal \((\d+) left to pretend", log)]
    checks += 1
    if pretended != [5, 4, 3, 2, 1, 0]:
        rep.problem("suboptimal", "the log reported %s as pretended presents counting down; "
                    "the six asked for should have been answered one by one, the last of "
                    "them saying 0 left"
                    % (", ".join(str(n) for n in pretended) or "nothing"))
    answers = re.findall(r"rebuilding the swapchain \(answer (\d+) of (\d+)\)", log)
    checks += 1
    if answers != [("1", "2"), ("2", "2")]:
        rep.problem("suboptimal", "the engine answered the refused presents with %s; two "
                    "rebuilds, and no third, is the whole answer it is allowed to spend "
                    "on them" % (", ".join("%s of %s" % item for item in answers) or "nothing"))
    noted = re.findall(r"still suboptimal after \d+ rebuilds", log)
    checks += 1
    if len(noted) != 1:
        rep.problem("suboptimal", "the log said %d times that presenting was still "
                    "suboptimal after the rebuilds; it has to say it once and then keep "
                    "drawing" % len(noted))
    return checks


def hook_error_screen(logs, rep):
    """The error screen has to be in the window, not just in the terminal.

    A black screenshot alone cannot tell "the engine showed the exception in
    the window" from "the engine drew nothing": both are black.  The log says
    which one happened - the engine logs the line it shows the exception with -
    and the screenshot read back here says the message reached it: white text
    on a black screen, with the corner outside the message still black.
    """
    import pngstats

    log = logs["error"]
    checks = 0
    checks += 1
    if not re.search(r"error screen: showing the exception in the window", log):
        rep.problem("error", "the run never said it showed the exception in the window")
    checks += 1
    if "(exit 1)" not in log:
        rep.problem("error", "the run did not end on the error exit code (1)")
    shot = logs.get("error:shot")
    checks += 1
    if not shot:
        rep.problem("error", "the run wrote no screenshot to read back")
        return checks
    width, height, rows = pngstats.read_png(shot)
    white = 0
    for row in rows[::2]:
        for x in range(0, width, 2):
            if row[x * 4] > 200 and row[x * 4 + 1] > 200 and row[x * 4 + 2] > 200:
                white += 1
    checks += 1
    if white < 50:
        rep.problem("error", "the screenshot holds %d white pixels: the message never "
                     "reached the window" % white)
    corner = rows[height - 10]
    checks += 1
    if (corner[(width - 10) * 4], corner[(width - 10) * 4 + 1],
            corner[(width - 10) * 4 + 2]) != (0, 0, 0):
        rep.problem("error", "the screen corner is not black: the screen was not "
                     "blacked out")
    return checks


HOOKS = {"font": hook_font, "movie_state": hook_movie_state, "movie_clock": hook_movie_clock,
         "texture_cap": hook_texture_cap, "suboptimal": hook_suboptimal,
         "error_screen": hook_error_screen}


# ---------------------------------------------------------------- driver


def main():
    wanted = sys.argv[1:]
    if not os.path.exists(BIN):
        print("engine binary not found: %s\nbuild it first (source deps/env.sh && "
              "cmake --build build)" % BIN)
        return 2
    rep = Report()
    logs = {}
    ran = []
    checks_of = {}

    # Pass one starts every run, checks the pixel samples it printed and collects
    # the screenshot comparisons it printed.  A comparison cannot be judged yet:
    # the movie holds one position's picture against another position's, so both
    # screenshots have to exist first.
    for case in CASES:
        name = case["name"]
        if wanted and not any(w in name for w in wanted):
            continue
        if case.get("needs_display") and not os.environ.get("DISPLAY"):
            print("skip %s (needs a display)" % name)
            continue
        log = engine(case["argv"], dict(case.get("env", {})))
        ran.append(name)
        logs[name] = log
        checks_of[name] = check_validation(log, name, rep)
        exited = "(exit " in log
        graded = False
        if case.get("self_checks"):
            marked, failed = parse_self_checks(log, name, rep)
            checks_of[name] += marked
            # A run that graded its own expectations and did not crash has said
            # everything it has to about the exit status; its screenshot is still
            # worth a look, so this only skips the "the engine exited" complaint.
            graded = not exited or not failed
        if exited and not graded:
            tail = [l for l in log.splitlines() if not l.startswith("[pgss]")][-15:]
            rep.problem(name, "the engine exited with:\n       " + "\n       ".join(tail))
            continue
        if case.get("shot"):
            logs[name + ":shot"] = case["shot"]
            checks_of[name] += check_pixels(log, case, rep)
            case["_pending"] = collect_commands(log, case)

    # Pass two judges the collected comparisons, pass three the things that need
    # more than one run's output to say anything.
    for case in CASES:
        if case["name"] in checks_of and case.get("_pending"):
            checks_of[case["name"]] += run_commands(case["_pending"], rep)
    for case in CASES:
        hook = case.get("hook")
        if not hook or case["name"] not in logs:
            continue
        try:
            checks_of[case["name"]] += HOOKS[hook](logs, rep)
        except Exception as exc:             # a broken check is still a failure
            rep.problem(case["name"], "the check itself broke: %r" % (exc,))

    for name in ran:
        rep.finish(name, checks_of[name])
    total = sum(checks_of.values())
    print("\n%d cases run, %d checks, %d failed: %s"
          % (len(ran), total, len(rep.failed),
             ", ".join(rep.failed) if rep.failed else "none"))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
