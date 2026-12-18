#!/bin/bash
# build.sh (#502): build the stall recorder into build/stall-recorder-NNN/ (next free number, or $1): x86_64, macOS 26.0
# deployment target, ad-hoc signed, with the LaunchDaemon plist and the install script beside it.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=$ROOT/tools/stall-recorder
if [ $# -ge 1 ]; then OUT=$1; else
    n=1; while [ -e "$(printf '%s/build/stall-recorder-%03d' "$ROOT" "$n")" ]; do n=$((n + 1)); done
    OUT=$(printf '%s/build/stall-recorder-%03d' "$ROOT" "$n")
fi
mkdir -p "$OUT"
xcrun clang -std=gnu17 -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=26.0 \
    -framework IOKit -framework CoreFoundation \
    "$SRC/bigsurf-stall.c" -o "$OUT/bigsurf-stall"
codesign --force --sign - "$OUT/bigsurf-stall" 2>/dev/null
cp "$SRC/org.bigsurf.stall.plist" "$SRC/install.sh" "$OUT/"
plutil -lint "$OUT/org.bigsurf.stall.plist" >/dev/null
(cd "$OUT" && shasum -a 256 bigsurf-stall org.bigsurf.stall.plist install.sh | tee SHA256SUMS)
echo "$OUT"
