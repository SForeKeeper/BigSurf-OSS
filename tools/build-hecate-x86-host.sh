#!/bin/sh
# Configures and builds Hecate's macOS host (sunshine) for x86_64 (#486, #489) against a prefix from
# tools/build-hecate-x86-deps.sh. With VA=<libva prefix> (build/va-NNN/root/opt/bigsurf-va) the VA-API
# encoder is enabled (SUNSHINE_ENABLE_VAAPI); the prefix must then come from a deps build with the same VA.
# Usage: tools/build-hecate-x86-host.sh <hecate source> <deps prefix> <output dir>
set -eu
SRC=$(cd "$1" && pwd); P=$(cd "$2" && pwd); mkdir -p "$3"; OUT=$(cd "$3" && pwd)
# Installed under PREFIX on the Surface (SUNSHINE_ASSETS_DIR is compiled in as $PREFIX/assets); the
# tree to copy is $OUT/root$PREFIX.
PREFIX=${PREFIX:-/opt/bigsurf-hecate}
MIN=${MIN:-26.0}
VAOPT=""
if [ -n "${VA:-}" ]; then VAOPT="-DSUNSHINE_ENABLE_VAAPI=ON"; fi
# FETCH_FROM=<earlier build dir>: reuse its FetchContent sources (Boost 1.89.0, nlohmann_json 3.11.3, the
# versions cmake/dependencies pins) instead of downloading them again.
if [ -n "${FETCH_FROM:-}" ]; then
  F=$(cd "$FETCH_FROM/_deps" && pwd)
  VAOPT="$VAOPT -DFETCHCONTENT_SOURCE_DIR_BOOST=$F/boost-src -DFETCHCONTENT_SOURCE_DIR_JSON=$F/json-src"
fi
# Libraries linked by name (miniupnpc, va) must come from the prefix, ahead of the link_directories()
# that cmake/compile_definitions/macos.cmake adds for /opt/homebrew/lib (arm64 only on this Mac).
export PKG_CONFIG_LIBDIR="$P/lib/pkgconfig" PKG_CONFIG_PATH=""
# cmake/prep/build_version.cmake runs git in the current directory: run it from the source tree so the
# version names Hecate's commit, not the caller's repository.
cd "$SRC"
cmake -S "$SRC" -B "$OUT" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET="$MIN" -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_SYSTEM_PROCESSOR=x86_64 -DCMAKE_PREFIX_PATH="$P" \
  -DOPENSSL_INCLUDE_DIR="$P/include" -DOPENSSL_SSL_LIBRARY="$P/lib/libssl.a" -DOPENSSL_CRYPTO_LIBRARY="$P/lib/libcrypto.a" \
  -DBOOST_CONTEXT_ARCHITECTURE=x86_64 -DBOOST_CONTEXT_ABI=sysv -DBOOST_USE_STATIC=ON \
  -DFFMPEG_PREPARED_BINARIES="$P" "-DFFMPEG_PLATFORM_LIBRARIES=$P/lib/libSvtAv1Enc.a;$P/lib/libx264.a;$P/lib/libx265.a;c++" \
  -DCMAKE_EXE_LINKER_FLAGS="-L$P/lib" -DBUILD_TESTS=ON -DBUILD_DOCS=OFF $VAOPT >"$OUT.configure.log" 2>&1
ninja -C "$OUT" >"$OUT.build.log" 2>&1
rm -rf "$OUT/root"; DESTDIR="$OUT/root" ninja -C "$OUT" install >"$OUT.install.log" 2>&1
lipo -archs "$OUT/sunshine"
