#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(pwd)"
export PATH="$ROOT/.local/bin:${PATH}"

if [[ ! -x "$ROOT/.local/sbcl/bin/sbcl" || ! -f "$ROOT/.local/sbcl/lib/sbcl.o" ]]; then
    echo "Linkable SBCL is not built yet. Run: ./scripts/build-sbcl-runtime.sh" >&2
    exit 1
fi

rm -rf build && mkdir build && cd build
cmake .. -G Ninja
ninja

echo "SUCCESS! Run:"
echo "  ./bin/lisp_plane_host   # supervisor plus one SBCL process per agent"
