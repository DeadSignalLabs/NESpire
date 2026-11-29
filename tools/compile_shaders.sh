#!/usr/bin/env bash
# Regenerates the committed SPIR-V (src/render/shaders/*.spv.inc) that builds
# without a shader compiler fall back on. Run it after changing a shader.
# Uses glslc from PATH, or $GLSLC (the Android NDK has one under
# ndk/<version>/shader-tools/<host>/glslc).
set -euo pipefail
glslc="${GLSLC:-$(command -v glslc || true)}"
if [ -z "$glslc" ]; then
  echo "glslc not found: install it (Debian/Ubuntu: apt install glslc) or set GLSLC" >&2
  exit 1
fi
dir="$(cd "$(dirname "$0")/.." && pwd)/src/render/shaders"
for src in "$dir"/*.comp; do
  out="${src%.comp}.spv.inc"
  "$glslc" -O --target-env=vulkan1.1 -mfmt=num -o "$out" "$src"
  echo "wrote $out"
done
