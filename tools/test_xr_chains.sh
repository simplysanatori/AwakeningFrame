#!/bin/bash
# Builds and runs tools/test_xr_chains.c: the VR mode's swapchains against a runtime that gives 16 of them.
# Needs clang, the Vulkan headers and the OpenXR ones from tools/fetch_openxr.sh (OPENXR_PREFIX, default
# build/linux/<uname -m>/deps). No GPU, no runtime, no game files.
set -euo pipefail
cd "$(dirname "$0")/.."
PREFIX=${OPENXR_PREFIX:-build/linux/$(uname -m | sed s/arm64/aarch64/)/deps}
[ -f "$PREFIX/include/openxr/openxr.h" ] || { echo "no OpenXR headers in $PREFIX: tools/fetch_openxr.sh"; exit 1; }
OUT=${1:-build/test_xr_chains}; mkdir -p "$OUT"
clang -std=gnu11 -O1 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format ${SANITIZE:+-fsanitize=$SANITIZE} -Iruntime -Iruntime/nvn -I"$PREFIX/include" \
    tools/test_xr_chains.c -DXR_LATE_NONE runtime/xr/xr_late.c runtime/xr/xr_vk.c runtime/xr/xr_loop.c runtime/xr/xr_pointer.c -pthread -lm -o "$OUT/test_xr_chains"
"$OUT/test_xr_chains" "$OUT"
