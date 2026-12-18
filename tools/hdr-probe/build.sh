#!/bin/bash
# build.sh [output dir]: build hdr-probe (#128 X6) into build/hdr-probe/ (or the given directory): x86_64, macOS 26.0
# deployment target, ad-hoc signed.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$ROOT/build/hdr-probe}
mkdir -p "$OUT"
xcrun clang -x objective-c -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -arch x86_64 -mmacosx-version-min=26.0 \
    -framework AppKit -framework CoreFoundation -framework CoreGraphics -framework ColorSync -framework IOKit \
    -framework QuartzCore -framework AVFoundation -framework Metal \
    "$ROOT/tools/hdr-probe/hdr-probe.m" -o "$OUT/hdr-probe"
codesign --force --sign - "$OUT/hdr-probe" 2>/dev/null
shasum -a 256 "$OUT/hdr-probe"
