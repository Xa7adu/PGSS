#!/bin/bash
# Drives the keys case long enough that the delayed focus-flip ticks land:
# a click every two frames makes the engine re-tick the flip each window, and
# one release before quitting makes the flip settle on a plain window, which
# is the state the script exits in.
cd "$(dirname "$0")/.."
exec build/Project1 --no-audio --max-frames 80 tests/keys.py
