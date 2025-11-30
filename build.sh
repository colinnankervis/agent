#!/bin/bash
set -e
cd "$(dirname "$0")"

source .venv/bin/activate
pip install --upgrade pybind11

rm -rf build && mkdir build && cd build
/usr/local/bin/cmake .. -G Ninja
ninja

echo "SUCCESS! Run:"
echo "  cd build
echo "  ./bin/app"
echo "  python -c 'import sys; sys.path.append(\"bin\"); import myproject; print(myproject.add(1,2))'"
