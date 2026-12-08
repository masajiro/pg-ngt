#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
bash "$root/scripts/fetch-ngt.sh"
cmake -S "$root/native" -B "$root/build/native" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DNGT_QBG_DISABLED=ON \
    -DNGT_MARCH_NATIVE_DISABLED=ON
cmake --build "$root/build/native" --target ngtstatic --parallel "${JOBS:-2}"
