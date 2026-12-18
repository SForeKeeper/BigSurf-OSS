#!/bin/bash
# build.sh: build gpubench (#124) into build/gpubench/.
#   gpubench            universal (x86_64 + arm64) command-line binary, macOS 13.0 deployment target
#   gpubench.app        the same binary in an LSUIElement app bundle, ad-hoc signed, for `open` in a GUI session
#   gpubench.metal      the shader source the binary compiles at run time (--print-msl)
#   gpubench.metallib   only when the Metal toolchain is installed (xcrun metal): the same source compiled for
#                       air64-apple-macos13.0, for --metallib PATH
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=$ROOT/tools/gpubench/gpubench.m
OUT=$ROOT/build/gpubench
mkdir -p "$OUT"
xcrun clang -fobjc-arc -std=gnu2x -O2 -Wall -Wextra -Wno-unused-parameter \
    -arch x86_64 -arch arm64 -mmacosx-version-min=13.0 \
    -framework Foundation -framework Metal -framework QuartzCore -framework CoreVideo -framework ImageIO -framework AppKit \
    "$SRC" -o "$OUT/gpubench"
codesign --force --sign - "$OUT/gpubench" 2>/dev/null
APP=$OUT/gpubench.app
rm -rf "$APP"; mkdir -p "$APP/Contents/MacOS"
cp "$OUT/gpubench" "$APP/Contents/MacOS/gpubench"
cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key><string>org.bigsurf.gpubench</string>
  <key>CFBundleName</key><string>gpubench</string>
  <key>CFBundleExecutable</key><string>gpubench</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>CFBundleShortVersionString</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>LSUIElement</key><true/>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST
codesign --force --sign - --identifier org.bigsurf.gpubench "$APP"
"$OUT/gpubench" --print-msl > "$OUT/gpubench.metal"
rm -f "$OUT/gpubench.metallib"
if xcrun -sdk macosx metal -v >/dev/null 2>&1; then
    xcrun -sdk macosx metal -std=macos-metal2.4 -target air64-apple-macos13.0 -c "$OUT/gpubench.metal" -o "$OUT/gpubench.air"
    xcrun -sdk macosx metallib "$OUT/gpubench.air" -o "$OUT/gpubench.metallib"
    rm -f "$OUT/gpubench.air"
    metallib=$OUT/gpubench.metallib
else
    metallib="not built (no Metal toolchain: xcodebuild -downloadComponent MetalToolchain)"
fi
echo "binary   $OUT/gpubench ($(lipo -archs "$OUT/gpubench"))"
echo "app      $APP"
echo "metallib $metallib"
shasum -a 256 "$OUT/gpubench" | cut -c1-64 | sed 's/^/sha256   /'
