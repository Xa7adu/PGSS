#!/usr/bin/env bash
#
# build_windows.sh - cross-compile the PGSS engine for Windows x64 (PE).
#
# Uses the Debian cross toolchain unpacked by scripts/setup_windows.sh
# (.deps-cache/win64/deb) and the msys2 mingw64 dependency tree
# (.deps-cache/win64/sysroot).  The source list and include layout mirror
# CMakeLists.txt (the 10 engine translation units, glm/glfw/freetype/openal/
# libpng/libpython/FFmpeg headers); the link libraries mirror the closure that
# publish.sh --windows packs into <pkg>/lib.  Output: build-win/Project1.exe.
#
# This is a plain g++ invocation, not CMake: CMakeLists.txt describes the
# Linux build (find_package/pkg-config against the host prefix), while the
# cross build only needs the flags below - keep them in sync with
# CMakeLists.txt by hand when sources or dependencies change.
#
# Usage: scripts/build_windows.sh [--debug]
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
W="$ROOT/.deps-cache/win64"
SR="$W/sysroot"
DEB="$W/deb/usr"
GXX="$DEB/bin/x86_64-w64-mingw32-g++-win32"
FF="$W/ffmpeg/ffmpeg-master-latest-win64-gpl-shared"
OUT="$ROOT/build-win"
OBJ="$OUT/obj"

DEBUG=0
[ "${1:-}" = "--debug" ] && DEBUG=1

[ -x "$GXX" ] || { echo "cross compiler $GXX missing - run scripts/setup_windows.sh first" >&2; exit 1; }
[ -d "$SR/lib" ] || { echo "dependency sysroot $SR/lib missing - run scripts/setup_windows.sh first" >&2; exit 1; }
[ -d "$FF/include" ] || { echo "FFmpeg headers $FF/include missing - run scripts/setup_windows.sh first" >&2; exit 1; }

# the cross binutils (as/ld) the compiler driver shells out to
export PATH="$DEB/bin:$PATH"
mkdir -p "$OBJ"

CXXFLAGS=(
    --sysroot="$DEB/x86_64-w64-mingw32"
    -std=c++17
    -DNOMINMAX
    -static-libgcc
    -static-libstdc++
)
if [ "$DEBUG" = 1 ]; then
    CXXFLAGS+=(-Og -g3)
else
    CXXFLAGS+=(-O2 -DNDEBUG)
fi
INC=(
    -I"$ROOT/src"
    -I"$SR/include"
    -I"$SR/include/python3.14"
    -I"$SR/include/freetype2"
    -I"$FF/include"
)

# the engine translation units - the same set CMakeLists.txt lists
SRCS="PGSSPlayer PGSS VKGraphics GLTF Movie Bitmap FTCache FFCache ALAudio Util"

echo "[build_windows] cross-compiling for Windows x64 ($([ "$DEBUG" = 1 ] && echo Debug || echo Release))"
fail=0
for name in $SRCS; do
    printf '[build_windows] %s\n' "$name.cpp"
    if ! "$GXX" "${CXXFLAGS[@]}" "${INC[@]}" -c "$ROOT/src/$name.cpp" -o "$OBJ/$name.o"; then
        echo "[build_windows] ERROR: compilation of $name.cpp failed" >&2
        fail=1
    fi
done
[ "$fail" = 0 ] || exit 1

echo "[build_windows] linking Project1.exe"
# No -lvulkan here on purpose: the engine resolves vulkan-1.dll at run time
# (dynamic dispatch), so it has no link-time dependency on the Vulkan loader -
# same as the Linux build, whose executable carries no libvulkan NEEDED entry.
if ! "$GXX" "${CXXFLAGS[@]}" "$OBJ"/*.o -o "$OUT/Project1.exe" \
        -Wl,--start-group \
        -L"$SR/lib" -L"$W/ffimport" \
        -lavformat -lavcodec -lswresample -lswscale -lavutil \
        -lglfw3 -lfreetype -lopenal -lpng16 -lpython3.14 \
        -Wl,--end-group; then
    echo "[build_windows] ERROR: link failed" >&2
    exit 1
fi

log_exe="$(file "$OUT/Project1.exe" 2>/dev/null || echo '?')"
echo "[build_windows] built $OUT/Project1.exe"
echo "[build_windows] $log_exe"