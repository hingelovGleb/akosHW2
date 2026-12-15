#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
cmake -S . -B build
cmake --build build
python3 tests/check.py
python3 tests/reconnect.py
python3 tests/control.py
python3 tests/loss.py
