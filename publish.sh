#!/usr/bin/env bash
#
# publish.sh - build the PGSS engine and pack it into a zip that can be dropped
#              onto any Linux distribution running on amd64 (x86_64), or - with
#              --windows - onto any Windows 10 or newer machine running on x64.
#
# What ends up inside the zip
# ---------------------------
#   <pkg>/bin/Project1            the player executable
#   <pkg>/shaders/*.spv           the SPIR-V modules the engine loads at start-up
#   <pkg>/src/*.py                the game scripts (PGSSMain/Scene/PGSSLinker)
#   <pkg>/resource/               the media those scripts play
#   <pkg>/deps/python/            the minimal CPython 3.14 runtime (stdlib)
#   <pkg>/lib/*.so  (*.dll with --windows)
#                               every shared object (DLL) the engine needs
#                               (glfw3, ffmpeg's libav*, OpenAL, FreeType, libpng,
#                                libpython3.14 and their whole dependency closure)
#   <pkg>/run.sh, env.sh          launcher and sourceable environment
#                               (run.bat, env.bat with --windows)
#   <pkg>/README.md               the usage guide: an unmodified copy of the
#                                 project's README.md, which is required - the
#                                 script stops when it is missing
#   <pkg>/MANIFEST*, BUILD-INFO.txt
#
# What is deliberately *not* packed, so the package works on other distributions
# -----------------------------------------------------------------------------
#   glibc (libc/ld-linux/libm/libdl/libpthread/librt/...) - it cannot be swapped
#       under itself; the package instead reports the glibc version it needs.
#   libvulkan + the OpenGL/EGL/Vulkan driver stack - the loader and the ICD come
#       from the graphics driver of the machine that runs the game (see
#       "GLFW/Vulkan" below), so packing our copy would shadow the host's driver.
#   libxkbcommon (and libwayland-client on a Wayland session) - GLFW 3.4 loads
#       its window-system libraries with dlopen(), so it uses the host's copies
#       and the host needs a working X11 or Wayland session either way.
#       libX11/libxcb do ride along in lib/ because FFmpeg links them; that is
#       harmless - GLFW simply finds them there.
#
# Windows (--windows) - likewise left to the machine:
#   The Windows system DLLs (kernel32, user32, gdi32, comctl32, shell32, ...)
#       and the UCRT (api-ms-win-crt-*): they are part of Windows 10+ itself,
#       so the package needs Windows 10 or newer (x64).
#   vulkan-1.dll - the Vulkan loader ships with the graphics driver, and the
#       engine resolves it at run time, so packing ours would shadow the host's.
#   The GCC runtime trio (libstdc++-6, libgcc_s_seh-1, libwinpthread-1) *is*
#       packed: target machines do not need a compiler runtime installed.
#
# Usage:  ./publish.sh [options]
#           --windows          cross-build and pack for Windows 10+ x64 instead
#                               of Linux (scripts/setup_windows.sh fetches the
#                               toolchain and dependencies; the smoke test then
#                               runs the app under wine)
#           --debug            build with CMAKE_BUILD_TYPE=Debug (-Og -g3 with
#                               --windows)
#           --no-build         pack the existing build/ tree
#           --no-strip         keep debug symbols in the packed binaries
#           --with-tests       also ship tests/ (the engine's test scripts)
#           --no-smoke         skip the packaged-app smoke test
#           --keep-stage       keep the unpacked staging directory
#           -o, --output DIR   where to write the zip  (default: ./dist)
#           --name NAME        base name of the package (no .zip)
#           -h, --help         this text
#
set -euo pipefail

# ---------------------------------------------------------------------------
# Locations and defaults
# ---------------------------------------------------------------------------
ROOT="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"   # publish.sh lives in the project root
BUILD_DIR="$ROOT/build"
DEPS="$ROOT/deps"
WIN="$ROOT/.deps-cache/win64"  # Windows cross toolchain + msys2 dependency tree
VENV="$ROOT/.venv"
OUT_DIR="$ROOT/dist"
PKG_BASE=""                       # filled in after the version is known
BUILD_TYPE="Release"
DO_BUILD=1
DO_STRIP=1
DO_SMOKE=1
WITH_TESTS=0
WINDOWS=0                       # --windows: cross-build and pack for Windows x64
KEEP_STAGE=0

log()  { echo "[publish] $*"; }
warn() { echo "[publish] WARNING: $*" >&2; }
die()  { echo "[publish] ERROR: $*" >&2; exit 1; }

usage() {
    # The option/what-it-does block at the top of this file.
    sed -n '2,/^set -euo/p' "${BASH_SOURCE[0]}" |
        sed -e 's/^# \{0,1\}//' -e '/^set -euo/d'
}

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
while [ $# -gt 0 ]; do
    case "$1" in
        --debug)        BUILD_TYPE="Debug" ;;
        --no-build)     DO_BUILD=0 ;;
        --no-strip)     DO_STRIP=0 ;;
        --with-tests)   WITH_TESTS=1 ;;
        --windows)      WINDOWS=1 ;;
        --no-smoke)     DO_SMOKE=0 ;;
        --keep-stage)   KEEP_STAGE=1 ;;
        -o|--output)    [ $# -ge 2 ] || die "$1 needs a directory"; OUT_DIR="$2"; shift ;;
        --name)         [ $# -ge 2 ] || die "$1 needs a name"; PKG_BASE="$2"; shift ;;
        -h|--help)      usage; exit 0 ;;
        *)              die "unknown option '$1' (try --help)" ;;
    esac
    shift
done

JOBS="$(nproc 2>/dev/null || echo 4)"
MULTIARCH="$(gcc -print-multiarch 2>/dev/null || true)"
[ -n "$MULTIARCH" ] || MULTIARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)-linux-gnu"
ARCH="$(uname -m)"

# publish.sh has to be run from (and live in) the project it publishes.
[ -f "$ROOT/CMakeLists.txt" ] || die "no CMakeLists.txt in $ROOT - put publish.sh in the project1 directory"
[ -d "$ROOT/scripts" ] || die "no scripts/ directory in $ROOT"

# The libraries below are left to the machine that runs the package.  The first
# group is glibc, which a package cannot carry with itself; the second is the
# graphics/input stack that belongs to the host's drivers and desktop.
LEAVE_SYSTEM_REGEX='^ld-linux|^ld-2|^libc\.so|^libm\.so|^libmvec\.so|^libdl\.so|^libpthread\.so|^librt\.so|^libutil\.so|^libnsl|^libtirpc|^libcrypt|^libanl|^libresolv|^libnss_|^ld-musl'
DRIVER_REGEX='^libvulkan\.|^libGL\.|^libGLX|^libGLES|^libEGL\.|^libglapi|^libOSMesa|^libdrm\.|^libnvidia|^libcuda|^libwayland-client|^libwayland-cursor|^libwayland-egl|^libxkbcommon'

leave_to_system() {   # $1 = soname
    [[ "$1" =~ $LEAVE_SYSTEM_REGEX || "$1" =~ $DRIVER_REGEX ]]
}

# ---------------------------------------------------------------------------
# 1. Toolchain and dependency prefix
# ---------------------------------------------------------------------------
have() { command -v "$1" >/dev/null 2>&1; }

# setup_deps.sh writes deps/env.sh; sourcing it puts the virtualenv (cmake,
# ninja) and deps/usr/bin (glslangValidator) on PATH and points pkg-config and
# CMake at the prefix.  It appends to variables that may not exist yet, so
# nounset has to be relaxed while it is read.
source_env() {
    if [ -f "$DEPS/env.sh" ]; then
        set +u
        # shellcheck disable=SC1090
        . "$DEPS/env.sh"
        set -u
    fi
    return 0
}

[ "$ARCH" = "x86_64" ] || die "this package targets the amd64/x86_64 ABI, the build host reports '$ARCH'"
if [ "$WINDOWS" != 1 ]; then
    have readelf || die "readelf (from binutils) is required to work out the library closure"
fi
have zip     || die "zip is required to build the archive (apt-get install zip)"

if [ "$WINDOWS" = 1 ]; then
    # The Windows side needs the cross toolchain and the msys2 dependency tree
    # under .deps-cache/win64 (scripts/setup_windows.sh fetches both).
    if [ ! -x "$WIN/deb/usr/bin/x86_64-w64-mingw32-g++-win32" ] || [ ! -d "$WIN/sysroot/lib" ]; then
        log "the Windows cross toolchain/dependencies are missing - running scripts/setup_windows.sh"
        "$ROOT/scripts/setup_windows.sh"
    fi
else
    if [ ! -d "$DEPS/usr" ] || [ ! -d "$DEPS/python/lib" ]; then
        log "the dependency prefix is missing - running scripts/setup_deps.sh (may download debs)"
        "$ROOT/scripts/setup_deps.sh"
    fi
    if [ ! -f "$DEPS/python/lib/libpython3.14.so.1.0" ]; then
        log "the embedded CPython is missing - running scripts/setup_python.sh (this compiles Python)"
        "$ROOT/scripts/setup_python.sh"
    fi
fi

source_env
if [ "$WINDOWS" != 1 ]; then
    if ! have cmake || ! have ninja; then
        die "cmake and ninja not found. Run scripts/setup_deps.sh to create $VENV."
    fi
    log "toolchain: $(cmake --version | head -1), $(ninja --version)"
fi

# ---------------------------------------------------------------------------
# 2. Build
# ---------------------------------------------------------------------------
if [ "$DO_BUILD" = 1 ]; then
    if [ "$WINDOWS" = 1 ]; then
        # The cross build is a plain g++ invocation (scripts/build_windows.sh);
        # CMake describes the Linux build, so it is not involved here.
        if [ "$BUILD_TYPE" = "Debug" ]; then
            "$ROOT/scripts/build_windows.sh" --debug
        else
            "$ROOT/scripts/build_windows.sh"
        fi
    else
        # A cache from another checkout (a copied tree, a Windows path, ...) cannot
        # be re-pointed, so start that build directory over.
        if [ -f "$BUILD_DIR/CMakeCache.txt" ] && \
           ! grep -q "^CMAKE_HOME_DIRECTORY:INTERNAL=$ROOT\$" "$BUILD_DIR/CMakeCache.txt"; then
            log "build/ was configured from a different source directory - reconfiguring"
            rm -rf "$BUILD_DIR"
        fi
        log "configuring ($BUILD_TYPE) ..."
        cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
        log "building with $JOBS jobs ..."
        cmake --build "$BUILD_DIR" -j "$JOBS"
    fi
else
    if [ "$WINDOWS" = 1 ]; then
        log "--no-build: using the existing $ROOT/build-win"
    else
        log "--no-build: using the existing $BUILD_DIR"
    fi
fi

if [ "$WINDOWS" = 1 ]; then
    BIN="$ROOT/build-win/Project1.exe"
else
    BIN="$BUILD_DIR/Project1"
fi
[ -x "$BIN" ] || die "the build produced no $BIN"
for spv in sprite.vert.spv sprite.frag.spv; do
    if [ ! -f "$ROOT/shaders/$spv" ]; then
        if [ "$WINDOWS" = 1 ]; then
            log "shaders/$spv missing - running glslangValidator"
            have glslangValidator || die "shaders/$spv is missing and glslangValidator was not found (run the Linux build once, or install glslang-tools)"
            glslangValidator -V "$ROOT/shaders/${spv%.spv}" -o "$ROOT/shaders/$spv"
        else
            log "shaders/$spv missing - running the shaders target"
            cmake --build "$BUILD_DIR" --target shaders -j "$JOBS"
        fi
        break
    fi
done
for spv in sprite.vert.spv sprite.frag.spv; do
    [ -f "$ROOT/shaders/$spv" ] || die "shaders/$spv was not compiled"
done

# ---------------------------------------------------------------------------
# 3. Version stamp
# ---------------------------------------------------------------------------
GIT_REV="$(cd "$ROOT" && git describe --always --tags --dirty 2>/dev/null || true)"
GIT_REV="${GIT_REV:-$(cd "$ROOT" && git rev-parse --short HEAD 2>/dev/null || echo unknown)}"
if [ -z "$PKG_BASE" ]; then
    if [ "$WINDOWS" = 1 ]; then
        PKG_BASE="Project1-${GIT_REV}-windows-x86_64"
    else
        PKG_BASE="Project1-${GIT_REV}-linux-x86_64"
    fi
fi
PKG_DIR="$OUT_DIR/$PKG_BASE"
ZIP_PATH="$OUT_DIR/$PKG_BASE.zip"

# ---------------------------------------------------------------------------
# 4. Staging directory
# ---------------------------------------------------------------------------
log "assembling $PKG_DIR"
rm -rf "$PKG_DIR"
mkdir -p "$PKG_DIR/bin" "$PKG_DIR/lib" "$PKG_DIR/shaders" "$PKG_DIR/src" \
         "$PKG_DIR/resource" "$PKG_DIR/deps/python/lib" "$PKG_DIR/deps/python/bin"

if [ "$WINDOWS" = 1 ]; then
    cp -f "$BIN" "$PKG_DIR/bin/Project1.exe"
else
    cp -f "$BIN" "$PKG_DIR/bin/Project1"
fi

# The SPIR-V modules are loaded from <search root>/shaders/ at start-up.
cp -f "$ROOT"/shaders/*.spv "$PKG_DIR/shaders/" 2>/dev/null || true
if [ ! -f "$PKG_DIR/shaders/sprite.vert.spv" ]; then
    die "no .spv files were staged"
fi

# The game scripts are not compiled into the executable: ship them explicitly.
for py in "$ROOT"/src/*.py; do
    cp -f "$py" "$PKG_DIR/src/"
done
[ -f "$PKG_DIR/src/PGSSMain.py" ] || die "src/PGSSMain.py (the default script) is missing"
[ -f "$PKG_DIR/src/PGSSLinker.py" ] || die "src/PGSSLinker.py is missing"
[ -f "$PKG_DIR/src/Scene.py" ] || die "src/Scene.py is missing"

# The media src/Scene.py plays (textures, the font, the music, the movie, the
# model).  The engine finds them case-insensitively, so the names can stay as is.
if [ -d "$ROOT/resource" ]; then
    cp -a "$ROOT/resource/." "$PKG_DIR/resource/"
else
    warn "$ROOT/resource is missing - the demo scripts in src/ will not find their media"
fi

# The root README.md is not staged here: section 12 copies it to the package's README.md.

if [ "$WITH_TESTS" = 1 ]; then
    mkdir -p "$PKG_DIR/tests"
    cp -a "$ROOT/tests/." "$PKG_DIR/tests/"
    find "$PKG_DIR/tests" -name '__pycache__' -type d -prune -exec rm -rf {} +
fi

# The minimal CPython 3.14: the standard library plus the interpreter binary
# (python3.14 / python3.14.exe).  <pkg>/deps/python is also where bin/Project1
# looks for the interpreter home, so no environment variable is strictly needed.
if [ "$WINDOWS" = 1 ]; then
    cp -a "$WIN/sysroot/lib/python3.14" "$PKG_DIR/deps/python/lib/"
    cp -f "$WIN/sysroot/bin/python3.14.exe" "$PKG_DIR/deps/python/bin/"
else
    cp -a "$DEPS/python/lib/python3.14" "$PKG_DIR/deps/python/lib/"
    cp -f "$DEPS/python/bin/python3.14" "$PKG_DIR/deps/python/bin/"
fi
find "$PKG_DIR/deps/python" -name '__pycache__' -type d -prune -exec rm -rf {} + 2>/dev/null || true
find "$PKG_DIR/deps/python" -name '*.pyc' -delete 2>/dev/null || true
[ -f "$PKG_DIR/deps/python/lib/python3.14/encodings/__init__.py" ] || \
    die "the packed CPython has no encodings package - PYTHONHOME would not work"

# ---------------------------------------------------------------------------
# 5. The shared-library closure
# ---------------------------------------------------------------------------
# Seed the walk with everything the executable links to, the libraries named by
# CMakeLists.txt (so that they are packed even if they are only dlopen'd) and
# the C extension modules of the standard library (which the interpreter loads
# later on, so they never show up in the executable's own dependency list).
declare -A LIB_STAGED                 # soname -> staged file
declare -A LIB_SOURCE                 # soname -> path it was copied from
MISSING=()                            # sonames that could not be resolved
QUEUE=()

if [ "$WINDOWS" = 1 ]; then
    # ---- Windows: the same walk, over the PE import tables ----
    OBJDUMP_WIN="$WIN/deb/usr/bin/x86_64-w64-mingw32-objdump"
    # The DLLs Windows itself provides (plus the UCRT api-set forwarders, which
    # Windows 10+ ships as part of the OS): never packed, always resolved.
    WIN_SYS_REGEX='^(ntdll|kernel32|kernelbase|user32|gdi32|comctl32|comdlg32|advapi32|shell32|shlwapi|ole32|oleaut32|ws2_32|winmm|version|userenv|iphlpapi|dnsapi|netapi32|rpcrt4|secur32|crypt32|ncrypt|bcrypt|bcryptprimitives|cfgmgr32|setupapi|normaliz|d2d1|dwrite|usp10|msimg32|avrt|imm32|propsys|dbghelp|uxtheme|dwmapi|msvcrt)\.dll$|^api-ms-win-'
    # Every DLL directory the walk may resolve a name from.
    WIN_LIB_DIRS=("$WIN/sysroot/bin" "$WIN/ffmpeg/ffmpeg-master-latest-win64-gpl-shared/bin")
    for d in "$WIN"/deb/usr/lib/gcc/x86_64-w64-mingw32/*/; do
        [ -d "$d" ] && WIN_LIB_DIRS+=("${d%/}")
    done
    WIN_LIB_DIRS+=("$WIN/deb/usr/x86_64-w64-mingw32/lib")

    pe_imports() {   # $1 = PE file -> one (lower-cased) DLL name per line
        "$OBJDUMP_WIN" -p "$1" 2>/dev/null |
            awk '$1 == "DLL" && $2 == "Name:" { print tolower($3) }'
    }

    find_win_lib() {  # $1 = dll name -> absolute path, or nothing
        local dll="$1" dir
        for dir in "${WIN_LIB_DIRS[@]}"; do
            if [ -e "$dir/$dll" ]; then
                realpath "$dir/$dll"
                return 0
            fi
        done
        return 1
    }

    enqueue_win() {   # $1 = dll name
        local dll="$1" path
        [ -n "$dll" ] || return 0
        [ -z "${LIB_STAGED[$dll]+x}" ] && [ -z "${LIB_SOURCE[$dll]+x}" ] || return 0
        if [[ "$dll" =~ $WIN_SYS_REGEX ]]; then
            LIB_SOURCE["$dll"]="<left to the host system>"
            return 0
        fi
        if path="$(find_win_lib "$dll")"; then
            LIB_SOURCE["$dll"]="$path"
            QUEUE+=("$dll")
        else
            MISSING+=("$dll")
        fi
    }

    # (a) what the executable asks for, (b) the libraries the engine links to
    # (so they are packed even when they are only reached through dlopen), and
    # (c) the standard library's extension modules (which the interpreter loads
    # later on, so they never show up in the executable's own import list).
    while read -r dll; do enqueue_win "$dll"; done < <(pe_imports "$BIN")

    for dll in glfw3.dll libfreetype-6.dll libopenal-1.dll libpng16-16.dll \
               libpython3.14.dll avformat-63.dll avcodec-63.dll avutil-61.dll \
               swscale-10.dll swresample-7.dll; do
        enqueue_win "$dll"
    done
    # openal dlopen()s libmysofa for HRTF .sofa loading, so no import table ever
    # mentions it - seed it explicitly (openal declares it as a runtime dep).
    enqueue_win "libmysofa.dll"

    while read -r ext; do
        while read -r dll; do enqueue_win "$dll"; done < <(pe_imports "$ext")
    done < <(find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.pyd' 2>/dev/null | sort)

    # Drain the queue: every copied DLL brings its own dependencies.
    copied=0
    while [ ${#QUEUE[@]} -gt 0 ]; do
        dll="${QUEUE[0]}"
        QUEUE=("${QUEUE[@]:1}")
        src="${LIB_SOURCE[$dll]}"
        [ -n "$src" ] && [ -f "$src" ] || continue
        dst="$PKG_DIR/lib/$dll"
        if [ ! -e "$dst" ]; then
            cp -L "$src" "$dst"
            # Debug sections only - exactly like the Linux "strip -g" below.
            if [ "$DO_STRIP" = 1 ] && [ -x "$WIN/deb/usr/bin/x86_64-w64-mingw32-strip" ]; then
                "$WIN/deb/usr/bin/x86_64-w64-mingw32-strip" --strip-debug "$dst" 2>/dev/null || true
            fi
            copied=$((copied + 1))
        fi
        LIB_STAGED["$dll"]="$dst"
        while read -r dep; do enqueue_win "$dep"; done < <(pe_imports "$dst")
    done

    log "copied $copied DLLs into $PKG_DIR/lib"
    [ "${#MISSING[@]}" -gt 0 ] && warn "could not resolve: ${MISSING[*]}"

    # libpython lives with the other libraries; run.bat puts <pkg>\lib on PATH.
    if [ -n "${LIB_STAGED[libpython3.14.dll]+x}" ]; then
        log "libpython staged as ${LIB_STAGED[libpython3.14.dll]##*/}"
    fi
else

find_lib() {  # $1 = soname -> absolute path of the object, or nothing
    local soname="$1" dir found
    for dir in "$DEPS/usr/lib/$MULTIARCH" "$DEPS/usr/lib" "$DEPS/python/lib" \
               "/lib/$MULTIARCH" "/usr/lib/$MULTIARCH" /usr/lib /lib /usr/lib64 /lib64 \
               /usr/local/lib "/usr/local/lib/$MULTIARCH"; do
        if [ -e "$dir/$soname" ]; then
            realpath "$dir/$soname"
            return 0
        fi
    done
    # Fall back on the loader's cache (covers non-standard prefixes).
    if have ldconfig; then
        found="$(ldconfig -p 2>/dev/null | awk -v s="$soname" '$1==s {print $NF; exit}' || true)"
        if [ -n "$found" ] && [ -e "$found" ]; then
            realpath "$found"
            return 0
        fi
    fi
    return 1
}

needed_of() {  # $1 = ELF -> one soname per line
    readelf -d "$1" 2>/dev/null |
        awk '/NEEDED/ { gsub(/[]["]/,"",$NF); print $NF }'
}

enqueue() {   # $1 = soname
    local soname="$1" path
    [ -n "$soname" ] || return 0
    [ -z "${LIB_STAGED[$soname]+x}" ] && [ -z "${LIB_SOURCE[$soname]+x}" ] || return 0
    if leave_to_system "$soname"; then
        LIB_SOURCE["$soname"]="<left to the host system>"
        return 0
    fi
    if [[ "$soname" == */* && -e "$soname" ]]; then
        path="$(realpath "$soname")"
    elif path="$(find_lib "$soname")"; then
        :
    else
        MISSING+=("$soname")
        return 0
    fi
    LIB_SOURCE["$soname"]="$path"
    QUEUE+=("$soname")
}

# (a) what the executable asks for, (b) the packages CMakeLists.txt looks for,
# (c) the standard library's C extensions.
while read -r soname; do enqueue "$soname"; done < <(needed_of "$BIN")

for soname in libglfw.so.3 libfreetype.so.6 libopenal.so.1 libpng16.so.16 \
              libavformat.so.61 libavcodec.so.61 libavutil.so.59 \
              libswscale.so.8 libswresample.so.5 libpython3.14.so.1.0; do
    enqueue "$soname"
done

while read -r ext; do
    while read -r soname; do enqueue "$soname"; done < <(needed_of "$ext")
done < <(find "$DEPS/python/lib/python3.14/lib-dynload" -name '*.so' 2>/dev/null | sort)

# Drain the queue: every copied library brings its own dependencies.
copied=0
while [ ${#QUEUE[@]} -gt 0 ]; do
    soname="${QUEUE[0]}"
    QUEUE=("${QUEUE[@]:1}")
    src="${LIB_SOURCE[$soname]}"
    [ -n "$src" ] && [ -f "$src" ] || continue
    dst="$PKG_DIR/lib/$soname"
    if [ ! -e "$dst" ]; then
        cp -L "$src" "$dst"
        # In-place, debug sections only: .dynsym (what the loader needs) stays.
        if [ "$DO_STRIP" = 1 ] && have strip; then strip -g "$dst" 2>/dev/null || true; fi
        copied=$((copied + 1))
    fi
    LIB_STAGED["$soname"]="$dst"
    while read -r dep; do enqueue "$dep"; done < <(needed_of "$dst")
done

log "copied $copied shared objects into $PKG_DIR/lib"
[ "${#MISSING[@]}" -gt 0 ] && warn "could not resolve: ${MISSING[*]}"

# libpython lives with the other libraries; the interpreter finds it through
# LD_LIBRARY_PATH (or the RUNPATH written by patchelf below).
if [ -n "${LIB_STAGED[libpython3.14.so.1.0]+x}" ]; then
    log "libpython staged as ${LIB_STAGED[libpython3.14.so.1.0]##*/}"
fi

fi  # end of the Windows / Linux closure branch

# ---------------------------------------------------------------------------
# 6. RUNPATH: make the package work without environment variables
# ---------------------------------------------------------------------------
# PE binaries have no RUNPATH to rewrite: run.bat (like run.sh) puts <pkg>\lib
# on PATH, which is the Windows equivalent of LD_LIBRARY_PATH.  What is left to
# do here is the stripping, which the closure walk above already handled for the
# DLLs; the executable and the extension modules are done now.
if [ "$WINDOWS" = 1 ]; then
    if [ "$DO_STRIP" = 1 ] && [ -x "$WIN/deb/usr/bin/x86_64-w64-mingw32-strip" ]; then
        XSTRIP="$WIN/deb/usr/bin/x86_64-w64-mingw32-strip"
        "$XSTRIP" --strip-debug "$PKG_DIR/bin/Project1.exe" 2>/dev/null || true
        find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.pyd' \
             -exec "$XSTRIP" --strip-debug {} + 2>/dev/null || true
        log "debug sections stripped (the DLLs were stripped while they were staged)"
    fi
    RUNPATH_NOTE="PE binaries have no RUNPATH: run.bat puts <pkg>\\lib on PATH (the Windows equivalent of LD_LIBRARY_PATH); running env.bat does the same for your own shell"
else
# The build tree RUNPATH points into $ROOT/deps, which only exists on this
# machine.  Rewriting it to $ORIGIN makes the package location independent.
# Without patchelf the launcher run.sh (or sourcing env.sh) does the same job.
if have patchelf; then
    patchelf --set-rpath '$ORIGIN/../lib' "$PKG_DIR/bin/Project1"
    for lib in "$PKG_DIR"/lib/*.so*; do
        patchelf --set-rpath '$ORIGIN' "$lib" 2>/dev/null || true
    done
    # <pkg>/deps/python/lib/python3.14/lib-dynload/x.so -> ../../../../lib is <pkg>/lib.
    for lib in "$PKG_DIR"/deps/python/lib/python3.14/lib-dynload/*.so; do
        patchelf --set-rpath '$ORIGIN:$ORIGIN/../../../../lib' "$lib" 2>/dev/null || true
    done
    patchelf --set-rpath '$ORIGIN/../lib:$ORIGIN/../../lib' "$PKG_DIR/deps/python/bin/python3.14" 2>/dev/null || true
    log "RUNPATH rewritten with patchelf (\$ORIGIN); the package needs no environment variable"
    RUNPATH_NOTE="the RUNPATHs were rewritten to \$ORIGIN with patchelf, so nothing has to be set in the environment"
else
    warn "patchelf not found - the library paths recorded in the build stay absolute; start the app with ./run.sh or source env.sh"
    RUNPATH_NOTE="patchelf was not available at publish time: the launcher run.sh sets LD_LIBRARY_PATH and PYTHONHOME (sourcing env.sh does the same for your own shell)"
fi

if [ "$DO_STRIP" = 1 ] && have strip; then
    strip -g "$PKG_DIR/bin/Project1" 2>/dev/null || true
    find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.so' \
         -exec strip -g {} + 2>/dev/null || true
fi
fi  # end of the Windows / Linux branch

# ---------------------------------------------------------------------------
# 7. The version floor: how old a distribution can still run this
# ---------------------------------------------------------------------------
highest_symbol_version() {  # $1 = prefix (GLIBC_, GLIBCXX_, ...) -> highest needed, empty if none
    local prefix="$1"
    # The pipeline is allowed to find nothing (grep then exits 1, and pipefail
    # would make that fatal for the caller's assignment).
    {
        find "$PKG_DIR" -type f \( -name '*.so*' -o -name 'Project1' -o -name 'python3.14' \) -print0 |
            xargs -r -0 objdump -T 2>/dev/null |
            grep -o "${prefix}[0-9][0-9.]*" | sort -V -u | tail -1
    } || true
}
if [ "$WINDOWS" = 1 ]; then
    # A PE package has no symbol-version floors: the system DLLs and the UCRT
    # (api-ms-win-crt-*) come from the OS, and Windows 10+ ships all of them.
    GLIBC_FLOOR=""; GLIBCXX_FLOOR=""; CXXABI_FLOOR=""
    log "Windows PE package: no glibc/libstdc++ symbol floors; needs Windows 10 or newer (x64)"
elif have objdump; then
    GLIBC_FLOOR="$(highest_symbol_version GLIBC_)"
    GLIBCXX_FLOOR="$(highest_symbol_version GLIBCXX_)"
    CXXABI_FLOOR="$(highest_symbol_version CXXABI_)"
    log "glibc requirement: ${GLIBC_FLOOR:-unknown}; libstdc++ symbols: ${GLIBCXX_FLOOR:-none} (${CXXABI_FLOOR:-n/a})"
else
    warn "objdump not found - skipping the glibc/libstdc++ requirement report"
    GLIBC_FLOOR="unknown"; GLIBCXX_FLOOR="unknown"; CXXABI_FLOOR="unknown"
fi

# ---------------------------------------------------------------------------
# 8. Launcher and environment files
# ---------------------------------------------------------------------------
if [ "$WINDOWS" = 1 ]; then
    # cmd.exe wants CRLF line endings, so each batch file is converted after
    # the heredoc.  %~dp0 expands to the package directory with its slash.
    cat > "$PKG_DIR/run.bat" <<'RUNEOF'
@echo off
rem Start the packaged PGSS engine.  Any argument is passed on to the player, for
rem example:  run.bat --script src\PGSSMain.py --width 1024 --height 768
rem           run.bat --max-frames 1 --screenshot frame.png --hidden --no-audio
setlocal
set "HERE=%~dp0"
set "PATH=%HERE%lib;%HERE%deps\python\bin;%HERE%bin;%PATH%"
set "PYTHONHOME=%HERE%deps\python"
"%HERE%bin\Project1.exe" %*
endlocal
RUNEOF
    sed -i 's/$/\r/' "$PKG_DIR/run.bat"
    chmod 755 "$PKG_DIR/run.bat"

    cat > "$PKG_DIR/env.bat" <<'ENVEOF'
@echo off
rem Run this from a command prompt (env.bat, or: call env.bat) to use the
rem packaged runtime in the current session: then bin\Project1.exe,
rem deps\python\bin\python3.14.exe and the game scripts work without further
rem setup.
set "PGSS_ROOT=%~dp0"
set "PATH=%PGSS_ROOT%lib;%PGSS_ROOT%deps\python\bin;%PGSS_ROOT%bin;%PATH%"
set "PYTHONHOME=%PGSS_ROOT%deps\python"
ENVEOF
    sed -i 's/$/\r/' "$PKG_DIR/env.bat"
    chmod 644 "$PKG_DIR/env.bat"
else
cat > "$PKG_DIR/run.sh" <<'RUNEOF'
#!/bin/sh
# Start the packaged PGSS engine.  Any argument is passed on to the player, for
# example:  ./run.sh --script src/PGSSMain.py --width 1024 --height 768
#          ./run.sh --max-frames 1 --screenshot frame.png --hidden --no-audio
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
LD_LIBRARY_PATH="$here/lib:$here/deps/python/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
PYTHONHOME="$here/deps/python"
PATH="$here/bin:$PATH"
export LD_LIBRARY_PATH PYTHONHOME PATH
exec "$here/bin/Project1" "$@"
RUNEOF
chmod 755 "$PKG_DIR/run.sh"

cat > "$PKG_DIR/env.sh" <<'ENVEOF'
# Source this file ( . ./env.sh ) to use the packaged runtime from your own
# shell: then ./bin/Project1, deps/python/bin/python3.14 and the game scripts
# work without any further setup.
_pgss_root=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]:-$0}")" && pwd)
LD_LIBRARY_PATH="$_pgss_root/lib:$_pgss_root/deps/python/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
PYTHONHOME="$_pgss_root/deps/python"
PATH="$_pgss_root/bin:$_pgss_root/deps/python/bin:$PATH"
export LD_LIBRARY_PATH PYTHONHOME PATH
unset _pgss_root
ENVEOF
chmod 644 "$PKG_DIR/env.sh"
fi  # end of the Windows / Linux launcher branch

# ---------------------------------------------------------------------------
# 9. Manifest: which library came from where (and from which package)
# ---------------------------------------------------------------------------
# The Debian package a file came from, for the manifest.  Always succeeds: the
# libraries unpacked by scripts/setup_deps.sh belong to no installed package.
# (A failing dpkg -S inside $( ) would otherwise kill the script: with pipefail
#  the command substitution returns its status, and that becomes the status of
#  the assignment in which it sits.)
dpkg_owner() {   # $1 = path -> "[pkg version]" or nothing
    local owner="" real=""
    if have dpkg; then
        owner="$(dpkg -S "$1" 2>/dev/null | awk -F: 'NF>1 {print $1; exit}' || true)"
        if [ -z "$owner" ]; then
            real="$(realpath -s "$1" 2>/dev/null || true)"
            if [ -n "$real" ]; then
                owner="$(dpkg -S "$real" 2>/dev/null | awk -F: 'NF>1 {print $1; exit}' || true)"
            fi
        fi
        if [ -n "$owner" ]; then
            printf '[%s %s]' "$owner" "$(dpkg-query -W -f='${Version}' "${owner%%:*}" 2>/dev/null || true)"
        fi
    fi
    return 0
}

manifest="$PKG_DIR/MANIFEST-libraries.txt"
if [ "$WINDOWS" = 1 ]; then
    # Which package each staged DLL came from (the msys2 package versions are
    # resolved to their current build by scripts/setup_windows.sh).
    declare -A WIN_ORIGIN=(
        [glfw3.dll]="msys2 mingw-w64-x86_64-glfw"
        [libfreetype-6.dll]="msys2 mingw-w64-x86_64-freetype"
        [libopenal-1.dll]="msys2 mingw-w64-x86_64-openal"
        [libpng16-16.dll]="msys2 mingw-w64-x86_64-libpng"
        [libpython3.14.dll]="msys2 mingw-w64-x86_64-python"
        [zlib1.dll]="msys2 mingw-w64-x86_64-zlib"
        [libz-1.dll]="msys2 mingw-w64-x86_64-zlib"
        [libbz2-1.dll]="msys2 mingw-w64-x86_64-bzip2"
        [libbrotlidec.dll]="msys2 mingw-w64-x86_64-brotli"
        [libbrotlicommon.dll]="msys2 mingw-w64-x86_64-brotli"
        [libharfbuzz-0.dll]="msys2 mingw-w64-x86_64-harfbuzz"
        [libglib-2.0-0.dll]="msys2 mingw-w64-x86_64-glib2"
        [libgraphite2.dll]="msys2 mingw-w64-x86_64-graphite2"
        [libintl-8.dll]="msys2 mingw-w64-x86_64-gettext-runtime"
        [libpcre2-8-0.dll]="msys2 mingw-w64-x86_64-pcre2"
        [libiconv-2.dll]="msys2 mingw-w64-x86_64-libiconv"
        [libcrypto-4-x64.dll]="msys2 mingw-w64-x86_64-openssl"
        [libssl-4-x64.dll]="msys2 mingw-w64-x86_64-openssl"
        [libexpat-1.dll]="msys2 mingw-w64-x86_64-expat"
        [libffi-8.dll]="msys2 mingw-w64-x86_64-libffi"
        [liblzma-5.dll]="msys2 mingw-w64-x86_64-xz"
        [libmpdec-4.dll]="msys2 mingw-w64-x86_64-mpdecimal"
        [libncursesw6.dll]="msys2 mingw-w64-x86_64-ncurses"
        [libpanelw6.dll]="msys2 mingw-w64-x86_64-ncurses"
        [libsqlite3-0.dll]="msys2 mingw-w64-x86_64-sqlite"
        [libzstd.dll]="msys2 mingw-w64-x86_64-zstd"
        [tcl86.dll]="msys2 mingw-w64-x86_64-tcl"
        [tk86.dll]="msys2 mingw-w64-x86_64-tk"
        [libstdc++-6.dll]="Debian cross toolchain (gcc-mingw-w64-x86-64-win32-runtime)"
        [libgcc_s_seh-1.dll]="Debian cross toolchain (gcc-mingw-w64-x86-64-win32-runtime)"
        [libwinpthread-1.dll]="Debian cross toolchain (mingw-w64-x86-64-dev)"
        [avcodec-63.dll]="BtbN ffmpeg-master-latest-win64-gpl-shared"
        [avformat-63.dll]="BtbN ffmpeg-master-latest-win64-gpl-shared"
        [avutil-61.dll]="BtbN ffmpeg-master-latest-win64-gpl-shared"
        [swresample-7.dll]="BtbN ffmpeg-master-latest-win64-gpl-shared"
        [swscale-10.dll]="BtbN ffmpeg-master-latest-win64-gpl-shared"
    )
    {
        echo "# DLLs packed into lib/ (resolved at publish time by the PE import walk)"
        printf '# %-22s %s\n' "DLL" "COPIED FROM  [origin]"
        while read -r dll; do
            printf '%-22s %s [%s]\n' "$dll" "${LIB_SOURCE[$dll]}" "${WIN_ORIGIN[$dll]:-msys2 mingw64 dependency}"
        done < <(printf '%s\n' "${!LIB_STAGED[@]}" | sort)
        echo
        echo "# Standard library extension modules (loaded by the interpreter at run"
        echo "# time; their dependencies are packed above): deps/python/lib/python3.14/lib-dynload/"
        find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -maxdepth 1 -name '*.pyd' \
             -printf '  %f\n' 2>/dev/null | sort
        echo
        echo "# Left to the machine that runs the package on purpose:"
        echo "#   The Windows system DLLs (kernel32, user32, gdi32, comctl32,"
        echo "#   shell32, ole32, ws2_32, ...) and the UCRT (api-ms-win-crt-*): part"
        echo "#   of Windows itself, so the package needs Windows 10 or newer (x64)."
        echo "#   vulkan-1.dll - the Vulkan loader ships with the graphics driver;"
        echo "#   the engine resolves it at run time and it must match the ICD driver"
        echo "#   of the local GPU."
        echo "#   libstdc++-6 / libgcc_s_seh-1 / libwinpthread-1 *are* packed: target"
        echo "#   machines do not need a compiler runtime installed."
    } > "$manifest"
else
{
    echo "# Libraries packed into lib/ (resolved at publish time)"
    printf '# %-34s %s\n' "SONAME" "COPIED FROM  [debian package]"
    while read -r soname; do
        src="${LIB_SOURCE[$soname]}"
        case "$src" in
            "$DEPS"/*)
                printf '%-34s %s %s\n' "$soname" "$src" \
                       "[project1 dependency prefix: scripts/setup_deps.sh]"
                continue ;;
        esac
        printf '%-34s %s %s\n' "$soname" "$src" "$(dpkg_owner "$src")"
    done < <(printf '%s\n' "${!LIB_STAGED[@]}" | sort)
    echo
    echo "# Standard library extension modules (loaded by the interpreter at run"
    echo "# time; their dependencies are packed above): deps/python/lib/python3.14/"
    find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -maxdepth 1 -name '*.so' \
         -printf '  %f\n' 2>/dev/null | sort
    echo
    echo "# Left to the machine that runs the package on purpose:"
    echo "#   glibc family (libc, ld-linux, libm, libdl, libpthread, librt, libnss_*,"
    echo "#   libresolv, libtirpc, libcrypt) - a package cannot carry glibc with it;"
    echo "#   this build needs ${GLIBC_FLOOR:-a glibc matching the build host}."
    echo "#   libstdc++/libgcc_s *are* packed (older distributions ship versions too"
    echo "#   old for this code); the requirement above is what limits the target."
    echo "#   libvulkan and the OpenGL/EGL driver stack - libvulkan.so.1 is loaded"
    echo "#   with dlopen() by the Vulkan-Hpp dispatcher, and it must match the ICD"
    echo "#   driver of the local GPU, so it comes from the host (install"
    echo "#   libvulkan1 / mesa-vulkan-drivers / the vendor driver package)."
    echo "#   libxkbcommon (plus libwayland-client on a Wayland session) for GLFW -"
    echo "#   GLFW 3.4 dlopen()s its window-system libraries, so it uses the host's"
    echo "#   copies, and a working X11 or Wayland session is needed anyway."
    echo "#   libX11/libxcb happen to ride along in lib/ because FFmpeg links them;"
    echo "#   GLFW picks them up there when the host's own copies are not first."
} > "$manifest"
fi  # end of the Windows / Linux manifest branch

# ---------------------------------------------------------------------------
# 10. Self-check of the staged package
# ---------------------------------------------------------------------------
log "checking that every dependency of the staged binaries is inside the package"
problems=0
if [ "$WINDOWS" = 1 ]; then
    check_pe() {   # $1 = PE file -> reports unresolved DLL names
        local f="$1" dll
        while read -r dll; do
            [ -n "$dll" ] || continue
            if [ -e "$PKG_DIR/lib/$dll" ]; then
                continue
            fi
            [[ "$dll" =~ $WIN_SYS_REGEX ]] && continue
            warn "$(basename "$f"): nothing in the package provides $dll"
            problems=$((problems + 1))
        done < <(pe_imports "$f")
    }

    check_pe "$PKG_DIR/bin/Project1.exe"
    for lib in "$PKG_DIR"/lib/*.dll; do check_pe "$lib"; done
    # find's -exec cannot run a shell function, so feed the files through a loop.
    while read -r lib; do check_pe "$lib"; done < <(
        find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.pyd' -print
        find "$PKG_DIR/deps/python/bin" -type f -print)
    [ "$problems" = 0 ] && log "dependency closure is complete"
else
check_elf() {   # $1 = file -> reports unresolved sonames
    local f="$1" soname
    while read -r soname; do
        [ -n "$soname" ] || continue
        if [ -e "$PKG_DIR/lib/$soname" ] || [ -e "$PKG_DIR/deps/python/lib/$soname" ]; then
            continue
        fi
        leave_to_system "$soname" && continue
        warn "$(basename "$f"): nothing in the package provides $soname"
        problems=$((problems + 1))
    done < <(needed_of "$f")
}

check_elf "$PKG_DIR/bin/Project1"
for lib in "$PKG_DIR"/lib/*.so*; do check_elf "$lib"; done
# find's -exec cannot run a shell function, so feed the files through a loop.
while read -r lib; do check_elf "$lib"; done < <(
    find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.so' -print
    find "$PKG_DIR/deps/python/bin" -type f -print)

# The same question, but asked of the dynamic loader itself.  The answer is
# captured instead of piped into grep: a pipe that closes early makes ldd's own
# writer die with "printf: write error: Broken pipe" noise on the terminal.
loader_missing=0
for probe in "$PKG_DIR/bin/Project1" "$PKG_DIR"/lib/*.so \
             $(find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.so'); do
    unresolved="$( { env -u LD_LIBRARY_PATH -u PYTHONHOME -u PYTHONPATH \
                         LD_LIBRARY_PATH="$PKG_DIR/lib:$PKG_DIR/deps/python/lib" \
                         ldd "$probe"; } 2>/dev/null || true )"
    case "$unresolved" in
        *"not found"*)
            warn "ldd: ${probe##*/} has an unresolved dependency"
            loader_missing=$((loader_missing + 1)) ;;
    esac
done
[ "$problems" = 0 ] && [ "$loader_missing" = 0 ] && log "dependency closure is complete"
fi  # end of the Windows / Linux self-check branch

# ---------------------------------------------------------------------------
# 11. Smoke test: run the app out of the staging directory
# ---------------------------------------------------------------------------
SHOT="$(mktemp -d)"
SMOKE_LOG="$SHOT/smoke.log"
if [ "$DO_SMOKE" = 1 ]; then
    runner=()
    if [ "$WINDOWS" = 1 ] && ! have wine; then
        warn "wine not found - skipping the Windows smoke test (install wine to run it)"
        DO_SMOKE=0
    fi
    if [ -z "${DISPLAY:-}" ] && [ -z "${WAYLAND_DISPLAY:-}" ]; then
        if have xvfb-run; then
            runner=(xvfb-run -a)
            log "no DISPLAY - smoke testing under Xvfb"
        else
            log "no DISPLAY/WAYLAND_DISPLAY and no xvfb-run - skipping the smoke test"
            DO_SMOKE=0
        fi
    fi
    if [ "$DO_SMOKE" = 1 ]; then
        if [ "$WINDOWS" = 1 ]; then
            # wine needs an X connection even for a hidden window; the private
            # prefix and the cleaned environment make sure that only the package
            # itself can supply shaders, scripts and DLLs.
            #
            # Two wine-specific wrinkles the Linux branch does not have:
            #  - the prefix is initialised with an explicit "wineboot --init"
            #    first: wine's implicit first-run initialisation can die on a
            #    wine64-only system ("failed to open ...syswow64\\rundll32.exe:
            #    c0000135"), while the explicit call completes cleanly.
            #  - wine's PE loader does not search PATH for DLLs (real Windows
            #    does - that is what run.bat relies on), but it does search the
            #    current directory, so the exe runs with lib/ as its CWD.  The
            #    engine resolves shaders, scripts and the interpreter relative
            #    to the executable, so the CWD only affects DLL lookup.
            if ! ( cd "$SHOT" && env -i HOME="$SHOT" WINEPREFIX="$SHOT/wineprefix" \
                       WINEDEBUG=-all PATH="/usr/bin:/bin" DISPLAY="${DISPLAY:-}" \
                       "${runner[@]}" wineboot --init >"$SMOKE_LOG" 2>&1 ); then
                sed 's/^/[smoke] /' "$SMOKE_LOG" >&2
                die "wine could not initialise its prefix (see the log above)"
            fi
            if ( cd "$PKG_DIR/lib" && env -i HOME="$SHOT" WINEPREFIX="$SHOT/wineprefix" \
                     WINEDEBUG=-all \
                     PATH="$PKG_DIR/lib:$PKG_DIR/deps/python/bin:$PKG_DIR/bin:/usr/bin:/bin" \
                     PYTHONHOME="$PKG_DIR/deps/python" DISPLAY="${DISPLAY:-}" \
                     "${runner[@]}" wine "$PKG_DIR/bin/Project1.exe" \
                     --hidden --no-audio --no-validation --max-frames 20 \
                     --screenshot "$SHOT/frame.png" >>"$SMOKE_LOG" 2>&1 ); then
                [ -s "$SHOT/frame.png" ] || warn "the smoke run wrote no screenshot"
                log "smoke test ok (20 frames rendered, $(wc -l <"$SMOKE_LOG") log lines)"
            else
                sed 's/^/[smoke] /' "$SMOKE_LOG" >&2
                die "the packaged app did not run from the staging directory (see the log above)"
            fi
        else
        # Run from an unrelated working directory with a cleaned environment so
        # that only the package itself can supply shaders, scripts and libraries.
        if ( cd "$SHOT" && env -u LD_LIBRARY_PATH -u PYTHONHOME -u PYTHONPATH -u PKG_CONFIG_PATH \
                 -u CMAKE_PREFIX_PATH -u LD_PRELOAD "${runner[@]}" "$PKG_DIR/run.sh" \
                 --hidden --no-audio --no-validation --max-frames 20 \
                 --screenshot "$SHOT/frame.png" >"$SMOKE_LOG" 2>&1 ); then
            [ -s "$SHOT/frame.png" ] || warn "the smoke run wrote no screenshot"
            log "smoke test ok (20 frames rendered, $(wc -l <"$SMOKE_LOG") log lines)"
        else
            sed 's/^/[smoke] /' "$SMOKE_LOG" >&2
            die "the packaged app did not run from the staging directory (see the log above)"
        fi
        fi
    fi
fi

# ---------------------------------------------------------------------------
# 12. Build information and the deploy readme
# ---------------------------------------------------------------------------
if [ "$WINDOWS" = 1 ]; then
    GXX_VER="$("$WIN/deb/usr/bin/x86_64-w64-mingw32-g++-win32" -dumpversion 2>/dev/null || echo '?')"
    {
        echo "Package : $PKG_BASE"
        echo "Built   : $(date -u '+%Y-%m-%d %H:%M:%S UTC')"
        echo "Project : git $GIT_REV ($(cd "$ROOT" && git rev-parse --abbrev-ref HEAD 2>/dev/null || echo '?')), build type $BUILD_TYPE"
        echo "Host    : $(. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-Linux}") / kernel $(uname -r) / $ARCH (cross build)"
        echo "Tooling : x86_64-w64-mingw32-g++-win32 $GXX_VER (Debian cross toolchain), msys2 mingw64 dependencies, BtbN FFmpeg shared build"
        echo "Needs   : Windows 10 or newer (x64) - the system DLLs and the UCRT (api-ms-win-crt-*) come from the OS"
        echo "          A Vulkan-capable GPU driver: vulkan-1.dll is resolved at run time and must match"
        echo "          the ICD driver of the local GPU (the shaders target the Vulkan 1.2 environment)"
        echo "Libs    : ${#LIB_STAGED[@]} DLLs in lib/, $(find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.pyd' | wc -l) CPython extension modules"
        # tests/ is only shipped on request, so mention it here when it is there.
        if [ "$WITH_TESTS" = 1 ]; then
            echo "Tests   : tests/ ships with this package (the engine's test scripts - see run.bat --script tests/test_pipelines.py); their assets are in tests/assets/"
        fi
        echo "Notes   : $RUNPATH_NOTE"
    } > "$PKG_DIR/BUILD-INFO.txt"
else
{
    echo "Package : $PKG_BASE"
    echo "Built   : $(date -u '+%Y-%m-%d %H:%M:%S UTC')"
    echo "Project : git $GIT_REV ($(cd "$ROOT" && git rev-parse --abbrev-ref HEAD 2>/dev/null || echo '?')), build type $BUILD_TYPE"
    echo "Host    : $(. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-Linux}") / kernel $(uname -r) / $ARCH"
    echo "Tooling : $(cmake --version | head -1), $(ninja --version), gcc $(gcc -dumpversion 2>/dev/null || echo '?'), $(ldd --version 2>/dev/null | head -1 | sed 's/^[^(]*(//;s/).*//')"
    echo "Needs   : glibc ${GLIBC_FLOOR:->= the build host} (highest GLIBC_* symbol referenced: ${GLIBC_FLOOR:-n/a})"
    echo "          libstdc++ ${GLIBCXX_FLOOR:-n/a} / CXXABI ${CXXABI_FLOOR:-n/a} (both libraries are packed)"
    echo "Libs    : ${#LIB_STAGED[@]} shared objects in lib/, $(find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.so' | wc -l) CPython extension modules"
    # tests/ is only shipped on request, so mention it here when it is there.
    if [ "$WITH_TESTS" = 1 ]; then
        echo "Tests   : tests/ ships with this package (the engine's test scripts - see ./run.sh --script tests/test_pipelines.py); their assets are in tests/assets/"
    fi
    echo "Vulkan  : provided by the host - libvulkan.so.1 is dlopen'd, an ICD for the local GPU is required"
    echo "Notes   : $RUNPATH_NOTE"
} > "$PKG_DIR/BUILD-INFO.txt"
fi  # end of the Windows / Linux BUILD-INFO branch

# The end-user README is the project's own usage guide, copied verbatim: the
# package ships exactly what the repository holds, so the guide a reader sees is
# the guide the developers wrote, with no publish-time rewriting and nothing
# appended.  Requirements live in the guide itself (its section 1) and in
# BUILD-INFO.txt.  README.md is required: a package without the guide is not
# published - there is no generated stand-in readme anymore.
README_SRC="$ROOT/README.md"
[ -f "$README_SRC" ] || die "no README.md in $ROOT - refusing to publish a package without its usage guide"
log "README.md: an unmodified copy of $README_SRC (its relative links stay valid: src/, resource/, tests/, tools/ all ship)"
cp -f "$README_SRC" "$PKG_DIR/README.md"

# ---------------------------------------------------------------------------
# 13. Pack
# ---------------------------------------------------------------------------
mkdir -p "$OUT_DIR"
rm -f "$ZIP_PATH"
log "packing $ZIP_PATH ..."
( cd "$OUT_DIR" && zip -q -9 -y -X -r "$PKG_BASE.zip" "$PKG_BASE" )
[ -f "$ZIP_PATH" ] || die "zip did not produce $ZIP_PATH"

# Everything the report needs is measured before the staging directory goes.
LIB_COUNT=${#LIB_STAGED[@]}
if [ "$WINDOWS" = 1 ]; then
    EXT_COUNT="$(find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.pyd' 2>/dev/null | wc -l || true)"
else
    EXT_COUNT="$(find "$PKG_DIR/deps/python/lib/python3.14/lib-dynload" -name '*.so' 2>/dev/null | wc -l || true)"
fi
STAGE_SIZE="$(du -sh "$PKG_DIR" 2>/dev/null | awk '{print $1}' || true)"
ZIP_SIZE="$(du -h "$ZIP_PATH" 2>/dev/null | awk '{print $1}' || true)"
SHA="$(sha256sum "$ZIP_PATH" 2>/dev/null | awk '{print $1}' || true)"

if [ "$KEEP_STAGE" = 0 ]; then
    rm -rf "$PKG_DIR"
    log "staging directory removed (use --keep-stage to keep it)"
    STAGE_NOTE="staging directory removed (--keep-stage keeps it)"
else
    STAGE_NOTE="unpacked copy left in place: $PKG_DIR"
fi
rm -rf "$SHOT"

# ---------------------------------------------------------------------------
# 14. Report
# ---------------------------------------------------------------------------
if [ "$WINDOWS" = 1 ]; then
cat <<DONE

===============================================================
 $ZIP_PATH
 size   : $ZIP_SIZE compressed ($STAGE_SIZE unpacked)
 sha256 : ${SHA:-n/a}
 $STAGE_NOTE
===============================================================
 libraries   : $LIB_COUNT DLLs in lib/, built from the closure of
               glfw3, FFmpeg (libavformat/codec/util/swscale/swresample), OpenAL,
               FreeType, libpng and libpython3.14 + their dependencies
               ($EXT_COUNT CPython extension modules ride along in deps/python)
 left to host: the Windows system DLLs and the UCRT (Windows 10+ itself), and
               vulkan-1.dll from the graphics driver
 needs      : Windows 10 or newer (x64), a Vulkan-capable GPU driver
 loader      : $RUNPATH_NOTE
 run it      : cd "$(dirname "$ZIP_PATH")" && unzip $PKG_BASE.zip && cd $PKG_BASE && run.bat
===============================================================
DONE
else
cat <<DONE

===============================================================
 $ZIP_PATH
 size   : $ZIP_SIZE compressed ($STAGE_SIZE unpacked)
 sha256 : ${SHA:-n/a}
 $STAGE_NOTE
===============================================================
 libraries   : $LIB_COUNT shared objects in lib/, built from the closure of
               glfw3, FFmpeg (libavformat/codec/util/swscale/swresample), OpenAL,
               FreeType, libpng and libpython3.14 + their dependencies
               ($EXT_COUNT CPython extension modules ride along in deps/python)
 left to host: glibc, libvulkan + the GPU driver stack, libdrm, libxkbcommon and
               (on Wayland) libwayland-client; libX11/libxcb ride along in lib/
 glibc floor : ${GLIBC_FLOOR:-matching the build host} (highest GLIBC_* symbol in the package)
 libstdc++   : needs ${GLIBCXX_FLOOR:-n/a} symbols; packed together with libgcc_s
 loader      : $RUNPATH_NOTE
 run it      : cd "$(dirname "$ZIP_PATH")" && unzip $PKG_BASE.zip && cd $PKG_BASE && ./run.sh
===============================================================
DONE
fi
