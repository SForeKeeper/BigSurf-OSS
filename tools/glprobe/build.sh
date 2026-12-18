#!/bin/bash
# build.sh: build glprobe (#950) into build/glprobe/glprobe, universal (x86_64 + arm64), macOS 13.0, ad-hoc signed.
# Command Line Tools are enough; on the Surface it builds from a clone the same way.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/build/glprobe
mkdir -p "$OUT"
xcrun clang -std=gnu17 -O2 -Wall -Wextra -arch x86_64 -arch arm64 -mmacosx-version-min=13.0 \
    -framework OpenGL "$ROOT/tools/glprobe/glprobe.c" -o "$OUT/glprobe"
codesign --force --sign - "$OUT/glprobe" 2>/dev/null
echo "$OUT/glprobe"
