#!/bin/bash
# build.sh: build xdr-bright (#107) into build/xdr-bright/: x86_64, macOS 26.0 deployment target, ad-hoc signed.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${OUT:-$ROOT/build/xdr-bright}
mkdir -p "$OUT"
xcrun clang -std=gnu17 -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=26.0 \
    -framework IOKit -framework CoreFoundation -framework CoreGraphics \
    "$ROOT/tools/xdr-bright/xdr-bright.c" -o "$OUT/xdr-bright"
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=26.0 \
    -framework IOKit -framework Foundation -framework CoreGraphics \
    "$ROOT/tools/xdr-bright/xdr-presets.m" -o "$OUT/xdr-presets"
xcrun clang -std=gnu17 -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=26.0 \
    "$ROOT/tools/xdr-bright/cachebase.c" -o "$OUT/cachebase"
xcrun clang -std=gnu17 -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=26.0 -framework IOKit \
    -framework CoreFoundation "$ROOT/tools/xdr-bright/fbinfo.c" -o "$OUT/fbinfo"
codesign --force --sign - "$OUT/fbinfo" 2>/dev/null
cp "$ROOT/tools/xdr-bright/ws-count.sh" "$ROOT/tools/xdr-bright/ws-container.sh" "$ROOT/tools/xdr-bright/ws-presets.d" "$OUT/"
codesign --force --sign - "$OUT/cachebase" 2>/dev/null
codesign --force --sign - "$OUT/xdr-bright" 2>/dev/null
codesign --force --sign - "$OUT/xdr-presets" 2>/dev/null
shasum -a 256 "$OUT/xdr-bright" "$OUT/xdr-presets" "$OUT/cachebase"
