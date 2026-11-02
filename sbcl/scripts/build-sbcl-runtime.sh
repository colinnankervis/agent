#!/bin/bash
# Build an SBCL that can be linked into a C process.
#
# The distro sbcl binary is a finished executable. Embedding needs the
# same revision built with --with-sb-linkable-runtime, which produces
# src/runtime/sbcl.o (the whole C runtime, including initialize_lisp).
# That object still defines main(), so the Makefile renames it before linking.
#
# Nothing here needs root. The bootstrap compiler is the Devuan sbcl
# package, unpacked under .local/. This script does not download CMake
# or Ninja. The agent tree builds with Make.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
LOCAL="$ROOT/.local"
PREFIX="$LOCAL/sbcl"
CACHE="$LOCAL/cache"
HOST="$LOCAL/host-sbcl"
SRC_ROOT="$LOCAL/src"

mkdir -p "$CACHE" "$LOCAL/bin" "$SRC_ROOT"

log() { printf '==> %s\n' "$*"; }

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
export PATH="$HOST/usr/bin:$PATH"

if ! sbcl --version >/dev/null; then
    echo "bootstrap sbcl failed to run (SBCL_HOME=$SBCL_HOME)" >&2
    exit 1
fi

SRC="$SRC_ROOT/sbcl"
if [[ ! -x "$SRC/make.sh" ]]; then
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
    SBCL_HOME="$PREFIX/lib/sbcl" "$PREFIX/bin/sbcl" --version
    exit 0
fi

log "building SBCL with --with-sb-linkable-runtime (this takes several minutes)"
(
    cd "$SRC"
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
