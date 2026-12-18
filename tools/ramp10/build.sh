#!/bin/bash
# build.sh: build ramp10 (#128 X5b-2) into build/ramp10/: x86_64, macOS 26.0 deployment target, ad-hoc signed.
# Build only on the development Mac; it draws only on the Surface (it refuses without BigSurfAGDC).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/build/ramp10
mkdir -p "$OUT"
xcrun clang -x objective-c -fobjc-arc -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -arch x86_64 \
    -mmacosx-version-min=26.0 -framework AppKit -framework CoreGraphics -framework IOKit -framework Metal \
    -framework QuartzCore "$ROOT/tools/ramp10/ramp10.m" -o "$OUT/ramp10"
codesign --force --sign - "$OUT/ramp10" 2>/dev/null
shasum -a 256 "$OUT/ramp10"
