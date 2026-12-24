"""The script the engine runs when no other one is named on the command line.

The engine calls `main()` once per frame, after window events have been pumped
and before it prepares and presents the frame:

  * `main()` returns 0 (or None) while the game is running;
  * returning a non zero integer, or calling `Display.Quit(code)`, ends the game
    and that code becomes the exit status of the player;
  * an exception escaping from here blacks out the screen, shows the traceback
    in the window and freezes it there; closing the window ends the game with
    exit code 1.

This script does nothing but hold the current scene: it starts Scene_Title on the
first frame and drives it from then on.  Scenes fade themselves in and out
through Scene.Main(), and switch by setting Scene.next_scene.
"""

from src.PGSSLinker import Scene
from src.Scene import Scene_Title


def main():
    if Scene.curr_scene is None:
        Scene.curr_scene = Scene_Title()
    else:
        Scene.curr_scene.Main()
    return 0
