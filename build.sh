#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(pwd)"
export PATH="$ROOT/.local/bin:${PATH}"

if [[ ! -x "$ROOT/.local/sbcl/bin/sbcl" || ! -f "$ROOT/.local/sbcl/lib/sbcl.o" ]]; then
    echo "Linkable SBCL is not built yet. Run: ./scripts/build-sbcl-runtime.sh" >&2
    exit 1
fi

# Python is optional. Debian installs python3 and does not provide a
# python command. A venv created by python3 -m venv does, but only
# while its interpreter still exists. A leftover .venv must not abort
# the Lisp build.
if [[ -x .venv/bin/python3 ]]; then
    .venv/bin/python3 -m pip install --upgrade pybind11
elif [[ -e .venv ]]; then
    echo "Skipping Python: .venv has no working interpreter." >&2
    echo "Recreate it with: rm -rf .venv && python3 -m venv .venv && .venv/bin/python3 -m pip install --upgrade pybind11" >&2
fi

rm -rf build && mkdir build && cd build
cmake .. -G Ninja
ninja

echo "SUCCESS! Run:"
echo "  ./bin/lisp_host         # dev: one image, blocking queue"
echo "  ./bin/lisp_plane_host   # N SBCL processes, shared-memory rings"
echo "  ./bin/app               # only when Python headers and pybind11 were found"
