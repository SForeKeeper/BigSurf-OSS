#!/bin/bash
# build.sh [output dir]: build vrr-probe (VRR plan item 2) into build/vrr-probe/ (or the given directory): x86_64,
# macOS 26.0 deployment target, ad-hoc signed.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$ROOT/build/vrr-probe}
mkdir -p "$OUT"
xcrun clang -x objective-c -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -arch x86_64 -mmacosx-version-min=26.0 \
    -framework CoreFoundation -framework CoreGraphics -framework IOKit \
    "$ROOT/tools/vrr-probe/vrr-probe.m" -o "$OUT/vrr-probe"
codesign --force --sign - "$OUT/vrr-probe" 2>/dev/null
shasum -a 256 "$OUT/vrr-probe"
