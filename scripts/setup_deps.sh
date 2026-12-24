#!/usr/bin/env bash
#
# setup_deps.sh - build a self-contained toolchain + dependency prefix for the
# PGSS engine *without* root privileges (this box has no sudo).
#
# What it does:
#   1. Creates a Python virtualenv in .venv/ and installs the `cmake` and
#      `ninja` wheels into it (build tools only - they are pure wheels).
#   2. Downloads the Debian .deb packages that provide the missing development
#      libraries/headers and unpacks them with `dpkg -x` into ./deps/usr.
#      `dpkg -x` merely extracts an archive, so no dpkg database / root needed.
#   3. For libraries whose *runtime* package is already installed system-wide
#      (OpenAL, FFmpeg) we only unpack the headers and re-create the linker
#      names (libfoo.so) as absolute symlinks to the system's libfoo.so.N.
#
# The result is used by scripts/build.sh (it passes ./deps to CMake and puts it
# in the runtime library search path).
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEPS="$ROOT/deps"
CACHE="$ROOT/.deps-cache"
VENV="$ROOT/.venv"
ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
# The *multiarch* triplet (x86_64-linux-gnu) is what appears in library paths;
# it is not the same string as the Debian architecture name (amd64).
MULTIARCH="$(gcc -print-multiarch 2>/dev/null || true)"
if [ -z "$MULTIARCH" ]; then
    MULTIARCH="$(ls -d /usr/lib/*-linux-gnu 2>/dev/null | head -1 | sed 's|/usr/lib/||')"
fi
: "${MULTIARCH:=${ARCH}-linux-gnu}"
DEPS_LIBDIR="$DEPS/usr/lib/$MULTIARCH"
SYS_LIBDIR="/usr/lib/$MULTIARCH"
export DEBIAN_FRONTEND=noninteractive

mkdir -p "$CACHE" "$DEPS_LIBDIR"

log() { echo "[setup_deps] $*"; }

# ---------------------------------------------------------------------------
# 1. Build tools in a virtualenv (cmake + ninja come as self-contained wheels)
# ---------------------------------------------------------------------------
if [ ! -x "$VENV/bin/cmake" ] || [ ! -x "$VENV/bin/ninja" ]; then
    log "creating virtualenv with cmake + ninja ..."
    python3 -m venv "$VENV"
    "$VENV/bin/pip" install --quiet --upgrade pip
    "$VENV/bin/pip" install --quiet cmake ninja
else
    log "virtualenv already present ($VENV)"
fi
log "cmake: $("$VENV/bin/cmake" --version | head -1)"
log "ninja: $("$VENV/bin/ninja" --version)"

# ---------------------------------------------------------------------------
# 2. Unpack -dev / -tools packages into ./deps/usr (no root required)
# ---------------------------------------------------------------------------
fetch_extract() { # $1 = package name
    local pkg="$1"
    if [ -e "$CACHE/$pkg.unpacked" ]; then
        log "skip $pkg (already unpacked)"
        return 0
    fi
    local tmp
    tmp="$(mktemp -d)"
    ( cd "$tmp" && apt-get download "$pkg" >/dev/null 2>&1 ) || {
        log "FAILED to download $pkg (is the apt list up to date?)"
        rm -rf "$tmp"; return 1
    }
    local d
    for d in "$tmp"/*.deb; do
        dpkg -x "$d" "$DEPS"
        cp -n "$d" "$CACHE/" || true
    done
    touch "$CACHE/$pkg.unpacked"
    rm -rf "$tmp"
    log "unpacked $pkg -> deps/usr"
}

# glslangValidator (+ spirv-tools libs it links against), GLFW, GLM headers and
# the FFmpeg/OpenAL development headers.
PKGS=(glslang-tools spirv-tools libglfw3 libglfw3-dev libglm-dev
      libopenal-dev libavcodec-dev libavformat-dev libavutil-dev
      libswscale-dev libswresample-dev)
for p in "${PKGS[@]}"; do fetch_extract "$p"; done

# ---------------------------------------------------------------------------
# 3. Re-create linker names for libraries we only took headers from
# ---------------------------------------------------------------------------
link_to_system() { # $1 = linker name (libfoo.so), $2 = versioned soname
    local name="$1" soname="$2"
    local target="$SYS_LIBDIR/$soname"
    if [ ! -e "$target" ]; then
        log "WARNING: $target not found, linker may fail for $name"
    fi
    rm -f "$DEPS_LIBDIR/$name"
    ln -s "$target" "$DEPS_LIBDIR/$name"
}
link_to_system libopenal.so    libopenal.so.1
link_to_system libavcodec.so   libavcodec.so.61
link_to_system libavformat.so  libavformat.so.61
link_to_system libavutil.so    libavutil.so.59
link_to_system libswscale.so   libswscale.so.8
link_to_system libswresample.so libswresample.so.5

# pkg-config must look at our prefix first so that freetype/vulkan still work
# (their .pc files live in the system dir) while our unpacked ones are found.
cat > "$ROOT/deps/env.sh" <<EOF
# Source this file to use the local toolchain and dependency prefix.
export DEPS="$DEPS"
export VENV="$VENV"
export PATH="$DEPS/usr/bin:$VENV/bin:\$PATH"
export PKG_CONFIG_PATH="$DEPS_LIBDIR/pkgconfig:/usr/lib/$MULTIARCH/pkgconfig"
export CMAKE_PREFIX_PATH="$DEPS/usr:$DEPS/python:\$CMAKE_PREFIX_PATH"
export LD_LIBRARY_PATH="$DEPS_LIBDIR:$DEPS/python/lib:\$LD_LIBRARY_PATH"
EOF

log "done. Toolchain: $VENV/bin/{cmake,ninja,glslangValidator}; prefix: $DEPS/usr"
if [ -x "$VENV/bin/glslangValidator" ] || [ -x "$DEPS/usr/bin/glslangValidator" ]; then
    log "glslangValidator available"
else
    log "NOTE: glslangValidator came from the deb; it may need LD_LIBRARY_PATH set"
fi
