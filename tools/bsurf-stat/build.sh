#!/bin/bash
# build.sh: build bsurf-stat (#39, #123) into build/bsurf-stat/: x86_64, macOS 26.0 deployment target, ad-hoc signed.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/build/bsurf-stat
mkdir -p "$OUT"
xcrun clang -std=gnu17 -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=26.0 \
    -framework IOKit -framework CoreFoundation \
    "$ROOT/tools/bsurf-stat/bsurf-stat.c" -o "$OUT/bsurf-stat"
codesign --force --sign - "$OUT/bsurf-stat" 2>/dev/null
shasum -a 256 "$OUT/bsurf-stat"
