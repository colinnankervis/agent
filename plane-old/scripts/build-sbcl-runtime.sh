#!/bin/bash
# Build an SBCL that can be linked into a C/C++ process.
#
# The distro sbcl binary is a finished executable. Embedding needs the
# same revision built with --with-sb-linkable-runtime, which produces
# src/runtime/sbcl.o (the whole C runtime, including initialize_lisp).
# That object still defines main(), so callers rename it before linking.
#
# Nothing here needs root. The bootstrap compiler is the Devuan sbcl
# package, downloaded and unpacked under .local/. If cmake or ninja is
# missing from PATH, this script fetches them into .local/bin. Prefer
# the distro packages (cmake >= 3.24, ninja-build) so that download is
# skipped. An older cmake already on PATH is used as-is and will fail
# the project configure, which requires 3.24.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LOCAL="$ROOT/.local"
PREFIX="$LOCAL/sbcl"
CACHE="$LOCAL/cache"
HOST="$LOCAL/host-sbcl"
SRC_ROOT="$LOCAL/src"
TOOLS="$LOCAL/tools"
CMAKE_VER="3.31.8"
NINJA_VER="1.13.1"

mkdir -p "$CACHE" "$LOCAL/bin" "$SRC_ROOT" "$TOOLS"

log() { printf '==> %s\n' "$*"; }

need_cmake() {
    if [[ -x "$LOCAL/bin/cmake" ]]; then
        return 1
    fi
    if command -v cmake >/dev/null 2>&1; then
        return 1
    fi
    return 0
}

if need_cmake; then
    log "fetching CMake ${CMAKE_VER}"
    tarball="$CACHE/cmake-${CMAKE_VER}-linux-x86_64.tar.gz"
    if [[ ! -f "$tarball" ]]; then
        curl -fL --retry 3 -o "$tarball" \
            "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VER}/cmake-${CMAKE_VER}-linux-x86_64.tar.gz"
    fi
    rm -rf "$TOOLS/cmake-${CMAKE_VER}-linux-x86_64"
    tar -xzf "$tarball" -C "$TOOLS"
    ln -sfn "$TOOLS/cmake-${CMAKE_VER}-linux-x86_64/bin/cmake" "$LOCAL/bin/cmake"
    ln -sfn "$TOOLS/cmake-${CMAKE_VER}-linux-x86_64/bin/ctest" "$LOCAL/bin/ctest"
    ln -sfn "$TOOLS/cmake-${CMAKE_VER}-linux-x86_64/bin/cpack" "$LOCAL/bin/cpack"
fi

if [[ ! -x "$LOCAL/bin/ninja" ]] && ! command -v ninja >/dev/null 2>&1; then
    log "fetching Ninja ${NINJA_VER}"
    zip="$CACHE/ninja-linux-${NINJA_VER}.zip"
    if [[ ! -f "$zip" ]]; then
        curl -fL --retry 3 -o "$zip" \
            "https://github.com/ninja-build/ninja/releases/download/v${NINJA_VER}/ninja-linux.zip"
    fi
    rm -rf "$TOOLS/ninja"
    mkdir -p "$TOOLS/ninja"
    unzip -o "$zip" -d "$TOOLS/ninja"
    ln -sfn "$TOOLS/ninja/ninja" "$LOCAL/bin/ninja"
fi

if [[ ! -x "$HOST/usr/bin/sbcl" ]]; then
    log "fetching Devuan sbcl (bootstrap compiler only)"
    if ! compgen -G "$CACHE/sbcl_*_amd64.deb" > /dev/null; then
        ( cd "$CACHE" && apt-get download sbcl )
    fi
    deb="$(echo "$CACHE"/sbcl_*_amd64.deb)"
    rm -rf "$HOST"
    mkdir -p "$HOST"
    dpkg-deb -x "$deb" "$HOST"
fi

if [[ ! -d "$HOST/usr/lib/sbcl" ]]; then
    echo "unpacked sbcl has no usr/lib/sbcl under $HOST" >&2
    exit 1
fi

export SBCL_HOME="$HOST/usr/lib/sbcl"
export PATH="$HOST/usr/bin:$LOCAL/bin:$PATH"

if ! sbcl --version >/dev/null; then
    echo "bootstrap sbcl failed to run (SBCL_HOME=$SBCL_HOME)" >&2
    exit 1
fi

SRC="$SRC_ROOT/sbcl"
if [[ ! -x "$SRC/make.sh" ]]; then
    # The Devuan sbcl-source package is only the Lisp tree (no make.sh).
    # The linkable runtime has to be built from the upstream release.
    log "fetching upstream SBCL 2.5.2 source"
    tarball="$CACHE/sbcl-2.5.2-source.tar.bz2"
    if [[ ! -f "$tarball" ]]; then
        curl -fL --retry 3 -o "$tarball" \
            "https://downloads.sourceforge.net/project/sbcl/sbcl/2.5.2/sbcl-2.5.2-source.tar.bz2" \
            || curl -fL --retry 3 -o "$tarball" \
                "https://github.com/sbcl/sbcl/archive/refs/tags/sbcl-2.5.2.tar.gz"
    fi
    rm -rf "$SRC_ROOT/unpack" "$SRC"
    mkdir -p "$SRC_ROOT/unpack"
    case "$tarball" in
        *.tar.bz2) tar -xjf "$tarball" -C "$SRC_ROOT/unpack" ;;
        *.tar.gz) tar -xzf "$tarball" -C "$SRC_ROOT/unpack" ;;
        *) echo "unknown source archive: $tarball" >&2; exit 1 ;;
    esac
    found="$(find "$SRC_ROOT/unpack" -name make.sh -print -quit)"
    if [[ -z "$found" ]]; then
        echo "upstream archive has no make.sh" >&2
        exit 1
    fi
    mv "$(dirname "$found")" "$SRC"
fi

if [[ -x "$PREFIX/bin/sbcl" && -f "$PREFIX/lib/sbcl.o" && "${1:-}" != "--force" ]]; then
    log "linkable SBCL already installed at $PREFIX"
    sbcl_built="$PREFIX/bin/sbcl"
    SBCL_HOME="$PREFIX/lib/sbcl" "$sbcl_built" --version
    exit 0
fi

log "building SBCL with --with-sb-linkable-runtime (this takes several minutes)"
(
    cd "$SRC"
    # install.sh refuses to run if SBCL_HOME points at the bootstrap compiler.
    unset SBCL_HOME
    if [[ ! -x src/runtime/sbcl || ! -f output/sbcl.core ]]; then
        sh make.sh --with-sb-linkable-runtime --prefix="$PREFIX"
    fi
    sh install.sh
)

if [[ ! -f "$SRC/src/runtime/sbcl.o" ]]; then
    echo "build finished but $SRC/src/runtime/sbcl.o is missing" >&2
    exit 1
fi
mkdir -p "$PREFIX/lib"
cp -f "$SRC/src/runtime/sbcl.o" "$PREFIX/lib/sbcl.o"

if ! nm "$PREFIX/lib/sbcl.o" | grep -q ' initialize_lisp$'; then
    echo "sbcl.o has no initialize_lisp symbol" >&2
    exit 1
fi
if ! nm "$PREFIX/lib/sbcl.o" | grep -q ' main$'; then
    echo "sbcl.o has no main symbol to rename; link step assumptions changed" >&2
    exit 1
fi

log "installed linkable SBCL at $PREFIX"
SBCL_HOME="$PREFIX/lib/sbcl" "$PREFIX/bin/sbcl" --version
