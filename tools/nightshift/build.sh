#!/bin/bash
# build.sh: build nightshift (#128 X6b) into build/nightshift/: x86_64, macOS 26.0 deployment target, ad-hoc signed.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/build/nightshift
mkdir -p "$OUT"
xcrun clang -x objective-c -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=26.0 -fobjc-arc \
    -framework Foundation "$ROOT/tools/nightshift/nightshift.m" -o "$OUT/nightshift"
codesign --force --sign - "$OUT/nightshift" 2>/dev/null
shasum -a 256 "$OUT/nightshift"
