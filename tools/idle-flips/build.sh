#!/bin/bash
# build.sh: build winlist (idle-flip bisect) into build/idle-flips-NNN/ (default 001): x86_64, macOS 26.0 deployment
# target, ad-hoc signed; copies bisect.sh and the D scripts beside it so one directory goes to the Surface.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${OUT:-$ROOT/build/idle-flips-001}
mkdir -p "$OUT"
xcrun clang -std=gnu17 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -arch x86_64 -mmacosx-version-min=26.0 \
    -framework CoreFoundation -framework CoreGraphics \
    "$ROOT/tools/idle-flips/winlist.c" -o "$OUT/winlist"
codesign --force --sign - "$OUT/winlist" 2>/dev/null
cp "$ROOT/tools/idle-flips/bisect.sh" "$ROOT/tools/idle-flips/flips.awk" "$ROOT/tools/idle-flips/ws-ca.d.sh" "$OUT/"
chmod 755 "$OUT/bisect.sh" "$OUT/ws-ca.d.sh"
shasum -a 256 "$OUT"/*
