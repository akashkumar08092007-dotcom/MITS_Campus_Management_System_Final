#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."

# Load simple KEY=value settings from the local .env file.
if [ -f .env ]; then
  set -a
  # shellcheck disable=SC1091
  . ./.env
  set +a
fi

if [ ! -f build/CMakeCache.txt ]; then
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
fi
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
cmake --build build -j"$JOBS"
exec ./build/mits_server
