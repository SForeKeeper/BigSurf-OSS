#!/bin/sh
# Packs a Hecate host built by tools/build-hecate-x86-host.sh (with VA=, so one binary has the software
# and VA-API encoders and the usbmuxd relay) into <build>/kit for the Surface (#486 #489 #493):
# opt-bigsurf-hecate.tar (the /opt/bigsurf-hecate tree with stable signed executables, assets/, encoder
# configurations, BUILD and SIGNING), install-root.sh, the LaunchAgent and SHA256SUMS.
#
# Privacy services use the Apple-signed designated requirement below across rebuilds. The caller supplies a
# local code-signing identity and its Team ID; the script records neither the certificate name nor private key.
# Usage: HECATE_CODESIGN_IDENTITY=<identity> HECATE_CODESIGN_TEAM=<team> tools/kit-hecate-x86.sh <build dir> <hecate source>
set -eu
B=$(cd "$1" && pwd); SRC=$(cd "$2" && pwd)
T=$(dirname "$0")/hecate-kit
R="$B/root/opt/bigsurf-hecate"
IDENTITY=${HECATE_CODESIGN_IDENTITY:?set HECATE_CODESIGN_IDENTITY to an Apple code-signing identity}
TEAM=${HECATE_CODESIGN_TEAM:?set HECATE_CODESIGN_TEAM to the identity Team ID}
HOST_SIGNING_ID=dev.lizardbyte.sunshine
PRIVACY_SIGNING_ID=org.bigsurf.hecate.privacy-helper
HOST_DESIGNATED="=designated => identifier \"$HOST_SIGNING_ID\" and anchor apple generic and certificate leaf[subject.OU] = \"$TEAM\""
PRIVACY_DESIGNATED="=designated => identifier \"$PRIVACY_SIGNING_ID\" and anchor apple generic and certificate leaf[subject.OU] = \"$TEAM\""
HOST="$R/bin/sunshine"

[ "$(lipo -archs "$HOST")" = x86_64 ]
bad=$(otool -L "$HOST" | tail -n +2 | awk '{print $1}' |
  grep -v -e '^/usr/lib/' -e '^/System/Library/' -e '^/opt/bigsurf-va/lib/libva\(-drm\)\{0,1\}\.2\.dylib$' || true)
[ -z "$bad" ] || { echo "non-system library: $bad" >&2; exit 1; }

# CMake's versioned target is useful in package managers but makes unsigned privacy identity follow a
# commit-named resolved path. Replace the symlink and its target with one real file before signing and packing.
if [ -L "$HOST" ]; then
  target=$(readlink "$HOST")
  case "$target" in */*) echo "unexpected sunshine symlink target: $target" >&2; exit 1 ;; esac
  [ -f "$R/bin/$target" ] || { echo "missing sunshine symlink target: $target" >&2; exit 1; }
  cp -p "$R/bin/$target" "$HOST.stable"
  rm "$HOST" "$R/bin/$target"
  mv "$HOST.stable" "$HOST"
fi
[ -f "$HOST" ] && [ ! -L "$HOST" ]
[ -z "$(find "$R/bin" -maxdepth 1 -name 'sunshine-*' -print -quit)" ]

# Compile the companion with the same SDK recorded by the host build. Using the active Xcode SDK would silently
# raise the kit's toolchain floor when the development Mac moves ahead of the Surface.
KIT_SDKROOT=${HECATE_SDKROOT:-$(sed -n 's/^CMAKE_OSX_SYSROOT:PATH=//p' "$B/CMakeCache.txt" | tail -n 1)}
[ -d "$KIT_SDKROOT" ] || { echo "missing host-build SDK: $KIT_SDKROOT" >&2; exit 1; }
sdk_major=$(basename "$KIT_SDKROOT" | sed -n 's/^MacOSX\([0-9][0-9]*\).*/\1/p')
[ -n "$sdk_major" ] && [ "$sdk_major" -le 26 ] || { echo "privacy helper SDK must be macOS 26 or older: $KIT_SDKROOT" >&2; exit 1; }
SDKROOT="$KIT_SDKROOT" xcrun clang -arch x86_64 -mmacosx-version-min=26.0 -fobjc-arc -fblocks \
  -Wall -Wextra -Werror -isysroot "$KIT_SDKROOT" "$T/hecate-privacy-helper.m" -o "$R/bin/hecate-privacy-helper" \
  -framework AppKit -framework ApplicationServices -framework Carbon -framework CoreGraphics \
  -framework Foundation -framework ImageIO -framework ScreenCaptureKit -framework UniformTypeIdentifiers

sign_executable() { # executable signing-identifier designated-requirement
  executable=$1 signing_id=$2 designated=$3
  codesign --force --sign "$IDENTITY" --identifier "$signing_id" --requirements "$designated" \
    --timestamp=none "$executable"
  codesign --verify --strict "$executable"
  [ "$(codesign -d --verbose=4 "$executable" 2>&1 | sed -n 's/^Identifier=//p')" = "$signing_id" ]
  [ "$(codesign -d --verbose=4 "$executable" 2>&1 | sed -n 's/^TeamIdentifier=//p')" = "$TEAM" ]
  codesign -d -r- "$executable" 2>&1 | grep -F "certificate leaf[subject.OU] = $TEAM" >/dev/null
  [ "$(lipo -archs "$executable")" = x86_64 ]
}
sign_executable "$HOST" "$HOST_SIGNING_ID" "$HOST_DESIGNATED"
sign_executable "$R/bin/hecate-privacy-helper" "$PRIVACY_SIGNING_ID" "$PRIVACY_DESIGNATED"
bad=$(otool -L "$R/bin/hecate-privacy-helper" | tail -n +2 | awk '{print $1}' |
  grep -v -e '^/usr/lib/' -e '^/System/Library/' || true)
[ -z "$bad" ] || { echo "privacy helper non-system library: $bad" >&2; exit 1; }

mkdir -p "$R/etc"
cp "$T/software.conf" "$T/vaapi.conf" "$R/etc/"
cp "$T/hecate-mode" "$R/bin/"; chmod 755 "$R/bin/hecate-mode"
printf '%s hecate %s%s\n' "$(basename "$B")" "$(git -C "$SRC" rev-parse --short=8 HEAD)" \
  "$(git -C "$SRC" status --porcelain | grep -q . && echo +uncommitted || true)" >"$R/BUILD"
printf 'host_identifier=%s\nprivacy_helper_identifier=%s\nteam=%s\nhost_designated=%s\nprivacy_helper_designated=%s\n' \
  "$HOST_SIGNING_ID" "$PRIVACY_SIGNING_ID" "$TEAM" "${HOST_DESIGNATED#=designated => }" \
  "${PRIVACY_DESIGNATED#=designated => }" >"$R/SIGNING"
rm -rf "$B/kit"; mkdir -p "$B/kit"
(cd "$R" && COPYFILE_DISABLE=1 tar --no-xattrs -cf "$B/kit/opt-bigsurf-hecate.tar" .)
cp "$T/install-root.sh" "$T/org.bigsurf.hecate.plist" "$B/kit/"
(cd "$B/kit" && shasum -a 256 opt-bigsurf-hecate.tar install-root.sh org.bigsurf.hecate.plist >SHA256SUMS)
cat "$R/BUILD"; cat "$R/SIGNING"; cat "$B/kit/SHA256SUMS"
