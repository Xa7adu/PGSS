#!/usr/bin/env bash
#
# setup_windows.sh - set up the Windows (x86_64 / PE) cross-build dependency
# prefix, without root privileges.  Mirrors setup_deps.sh (same caching and
# marker conventions), but for the Windows target:
#
#   1. Debian cross-toolchain debs (apt-get download + dpkg -x into
#      .deps-cache/win64/deb): x86_64-w64-mingw32-g++-win32 (win32 threads),
#      binutils, mingw-w64 headers, and the GCC runtime trio
#      (libstdc++-6, libgcc_s_seh-1, libwinpthread-1).
#   2. msys2 mingw64 runtime packages (repo.msys2.org, latest per package):
#      GLFW, FreeType, OpenAL, libpng, CPython 3.14 (+ the stdlib extension
#      module closure: openssl, expat, libffi, xz, mpdecimal, ncurses,
#      sqlite, zstd, tcl, tk), zlib/bzip2/brotli/harfbuzz/glib2/graphite2/
#      glm/gettext-runtime/pcre2/libiconv and the Vulkan headers.
#      Extracted into .deps-cache/win64/sysroot (a mingw64 tree).
#   3. The BtbN FFmpeg shared Windows build (zip) into .deps-cache/win64/ffmpeg,
#      and dlltool-generated import libraries into .deps-cache/win64/ffimport.
#
# vulkan-1.dll is deliberately not linked and not packed: the engine resolves
# the Vulkan loader at run time, and the loader ships with the graphics driver.
#
# Everything lands under .deps-cache/win64/; nothing is installed system-wide.
# scripts/build_windows.sh and publish.sh --windows consume this tree.
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
W="$ROOT/.deps-cache/win64"
mkdir -p "$W/debs" "$W/deb" "$W/marks"

log() { echo "[setup_windows] $*"; }
die() { echo "[setup_windows] ERROR: $*" >&2; exit 1; }

for t in curl tar unzip dpkg apt-get unzstd; do
    command -v "$t" >/dev/null || die "$t is required"
done

# ---------------------------------------------------------------------------
# 1. Debian cross toolchain (compiler, binutils, mingw-w64 headers, runtime trio)
# ---------------------------------------------------------------------------
DEBS=(
    binutils-mingw-w64
    binutils-mingw-w64-x86-64
    gcc-mingw-w64-base
    gcc-mingw-w64-x86-64-win32
    gcc-mingw-w64-x86-64-win32-runtime
    g++-mingw-w64-x86-64-win32
    mingw-w64-common
    mingw-w64-x86-64-dev
)
for pkg in "${DEBS[@]}"; do
    if [ -e "$W/debs/$pkg.unpacked" ]; then
        log "skip $pkg (already unpacked)"
        continue
    fi
    deb="$(ls "$W/debs/${pkg}_"*.deb 2>/dev/null | head -1 || true)"
    if [ -z "$deb" ]; then
        log "downloading $pkg ..."
        (cd "$W/debs" && apt-get download "$pkg" >/dev/null 2>&1) \
            || die "apt-get download $pkg failed"
        deb="$(ls "$W/debs/${pkg}_"*.deb 2>/dev/null | head -1 || true)"
    fi
    [ -n "$deb" ] || die "no .deb found for $pkg"
    dpkg -x "$deb" "$W/deb"
    touch "$W/debs/$pkg.unpacked"
    log "unpacked $(basename "$deb")"
done

GXX="$W/deb/usr/bin/x86_64-w64-mingw32-g++-win32"
[ -x "$GXX" ] || die "cross compiler $GXX not found after unpacking the debs"

# ---------------------------------------------------------------------------
# 2. msys2 mingw64 runtime packages (dependency closure of the engine)
# ---------------------------------------------------------------------------
# Direct dependencies of the engine + CPython's stdlib extension modules
# (their .pyd files are packed too, so the closure has to be complete).
# Resolved names only - versions come from the repository index below, so a
# fresh clone always gets the current build.
MSYS2_PKGS=(
    glfw freetype openal libpng python
    vulkan-headers
    zlib bzip2 brotli harfbuzz glib2 graphite2 glm gettext-runtime pcre2 libiconv
    openssl expat libffi xz mpdecimal ncurses sqlite zstd tcl tk
    # The GCC runtime DLLs (libgcc_s_seh-1.dll, libstdc++-6.dll, libwinpthread-1.dll).
    # msys2 restructured these into leaf packages: "winpthreads"/"gcc-libs"/"cc-libs"
    # are dev/meta packages; the DLLs live in libgcc, libstdc++ and libwinpthread.
    # They must be the *msys2* builds: the msys2 libraries above are compiled against
    # the current runtime and import symbols (nanosleep64, __wait_args, __get_once_call,
    # ...) that older runtimes - e.g. the Debian cross toolchain's GCC 14 ones - do not
    # export, which makes their DllMain crash with an access violation.
    libgcc libstdc++ libwinpthread
    # openal's HRTF back end: it is dlopen()ed at run time, so the import-closure
    # check in publish.sh cannot see it; ship it because openal declares it.
    libmysofa
)

INDEX="$W/repo-index.html"
if [ ! -s "$INDEX" ]; then
    log "fetching the msys2 repository index ..."
    curl -sL -o "$INDEX" "https://repo.msys2.org/mingw/mingw64/repo-index.html" \
        || { rm -f "$INDEX"; die "could not fetch $INDEX"; }
fi
# newest package file of the given name, per the index
resolve_latest() {
    # The index HTML urlencodes "+" as "%2B" (e.g. libstdc++ -> libstdc%2B%2B),
    # so the search pattern has to be encoded the same way.  The encoded file
    # name is also a valid download URL, so it is used as-is.
    local pat="${1//+/%2B}"
    grep -o "mingw-w64-x86_64-${pat}-[0-9][^\"]*\.pkg\.tar\.zst" "$INDEX" \
        | sort -uV | tail -1
}

for name in "${MSYS2_PKGS[@]}"; do
    if [ -e "$W/marks/$name.unpacked" ]; then
        log "skip mingw-w64-x86_64-$name (already unpacked)"
        continue
    fi
    tarball="$(resolve_latest "$name" || true)"
    [ -n "$tarball" ] || die "no mingw64 package named $name in the repository index"
    if [ ! -f "$W/$tarball" ]; then
        log "downloading $tarball ..."
        curl -sL -o "$W/$tarball" "https://repo.msys2.org/mingw/mingw64/$tarball" \
            || { rm -f "$W/$tarball"; die "download of $tarball failed"; }
    fi
    tmp="$(mktemp -d)"
    tar --use-compress-program=unzstd -xf "$W/$tarball" -C "$tmp"
    # newer msys2 packages wrap the tree in a mingw64/ prefix; older ones are flat
    if [ -d "$tmp/mingw64" ]; then
        cp -rn "$tmp/mingw64/." "$W/sysroot/"
    else
        cp -rn "$tmp/." "$W/sysroot/"
    fi
    rm -rf "$tmp"
    touch "$W/marks/$name.unpacked"
    log "unpacked $tarball"
done

# ---------------------------------------------------------------------------
# 3. FFmpeg (BtbN shared Windows build) + import libraries for linking
# ---------------------------------------------------------------------------
if [ ! -e "$W/marks/ffmpeg-shared.unpacked" ]; then
    if [ ! -f "$W/ffmpeg-shared.zip" ]; then
        log "downloading the BtbN FFmpeg Windows shared build ..."
        curl -sL -o "$W/ffmpeg-shared.zip" \
            "https://github.com/btbn/ffmpeg-builds/releases/latest/download/ffmpeg-master-latest-win64-gpl-shared.zip" \
            || { rm -f "$W/ffmpeg-shared.zip"; die "download of FFmpeg failed"; }
    fi
    rm -rf "$W/ffmpeg"; mkdir -p "$W/ffmpeg"
    unzip -q "$W/ffmpeg-shared.zip" -d "$W/ffmpeg"
    touch "$W/marks/ffmpeg-shared.unpacked"
    log "unpacked FFmpeg"
fi
FF="$W/ffmpeg/ffmpeg-master-latest-win64-gpl-shared"
[ -d "$FF/bin" ] || die "unexpected FFmpeg layout: $FF/bin not found"

if [ ! -e "$W/marks/ffimport.unpacked" ]; then
    mkdir -p "$W/ffimport"
    DLLTOOL="$W/deb/usr/bin/x86_64-w64-mingw32-dlltool"
    for base in avcodec-63 avformat-63 avutil-61 swresample-7 swscale-10; do
        [ -f "$FF/lib/$base.def" ] || die "missing $FF/lib/$base.def"
        "$DLLTOOL" -D "$base.dll" -d "$FF/lib/$base.def" \
                   -l "$W/ffimport/lib${base%%-*}.dll.a"
    done
    touch "$W/marks/ffimport.unpacked"
    log "generated FFmpeg import libraries"
fi

log "Windows cross toolchain ready"
log "  compiler  : $GXX"
log "  sysroot   : $W/sysroot ($(ls "$W/sysroot/bin" | grep -c '\.dll$' || true) DLLs, $(find "$W/sysroot/lib/python3.14/lib-dynload" -name '*.pyd' | wc -l) CPython extension modules)"
log "  ffmpeg    : $FF"
log "  import libs: $W/ffimport"