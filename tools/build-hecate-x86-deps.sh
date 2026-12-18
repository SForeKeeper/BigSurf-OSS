#!/bin/sh
# Builds the x86_64 macOS dependency prefix for Hecate's host (#486):
# opus, miniupnpc, x264, x265, SVT-AV1 and FFmpeg 7.1 (libavcodec/libavutil/libswscale + libcbs) as static
# libraries, cross-compiled on Apple Silicon. OpenSSL is copied from an existing x86_64 OpenSSL 3 prefix.
# The result is the FFMPEG_PREPARED_BINARIES layout Hecate's cmake/dependencies/common.cmake expects
# (lib/*.a, include/, lib/pkgconfig) plus opus/miniupnpc/openssl for CMAKE_PREFIX_PATH.
# With VA=<libva prefix> FFmpeg is also built with --enable-vaapi against that libva (#489).
# Usage: tools/build-hecate-x86-deps.sh <output dir> [openssl prefix]
# Each stage leaves <output>/.done-<stage>; a rerun skips finished stages.
set -eu
OUT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
SSL=${2:-$(cd "$(dirname "$0")/.." && pwd)/build/be201-crypto-x86-002/prefix}
MIN=${MIN:-26.0}
JOBS=${JOBS:-$(sysctl -n hw.ncpu)}
SDK=$(xcrun --sdk macosx --show-sdk-path)
P=$OUT/prefix
SRC=$OUT/src
mkdir -p "$P/lib/pkgconfig" "$P/include" "$SRC" "$OUT/logs"
export CC="clang -arch x86_64 -mmacosx-version-min=$MIN -isysroot $SDK"
export CXX="clang++ -arch x86_64 -mmacosx-version-min=$MIN -isysroot $SDK"
export PKG_CONFIG_LIBDIR="$P/lib/pkgconfig" PKG_CONFIG_PATH=""
CM="-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=$MIN -DCMAKE_INSTALL_PREFIX=$P -DBUILD_SHARED_LIBS=OFF -DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR=x86_64"

stage() { [ -f "$OUT/.done-$1" ] && { echo "skip $1"; return 1; }; echo "== $1"; return 0; }
done_() { touch "$OUT/.done-$1"; }
fetch() { # name url ref
  [ -d "$SRC/$1" ] || git clone -q --depth 1 --branch "$3" "$2" "$SRC/$1"
}

if stage openssl; then
  cp -R "$SSL/include/openssl" "$P/include/"; cp "$SSL/lib/libssl.a" "$SSL/lib/libcrypto.a" "$P/lib/"
  done_ openssl; fi

if stage opus; then
  fetch opus https://github.com/xiph/opus.git v1.5.2
  cmake -S "$SRC/opus" -B "$OUT/b-opus" $CM -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF >"$OUT/logs/opus.log" 2>&1
  ninja -C "$OUT/b-opus" install >>"$OUT/logs/opus.log" 2>&1
  done_ opus; fi

if stage miniupnpc; then
  fetch miniupnp https://github.com/miniupnp/miniupnp.git miniupnpc_2_3_3
  cmake -S "$SRC/miniupnp/miniupnpc" -B "$OUT/b-miniupnpc" $CM -DUPNPC_BUILD_STATIC=ON -DUPNPC_BUILD_SHARED=OFF \
    -DUPNPC_BUILD_TESTS=OFF -DUPNPC_BUILD_SAMPLE=OFF >"$OUT/logs/miniupnpc.log" 2>&1
  ninja -C "$OUT/b-miniupnpc" install >>"$OUT/logs/miniupnpc.log" 2>&1
  done_ miniupnpc; fi

if stage x264; then
  fetch x264 https://code.videolan.org/videolan/x264.git stable
  (cd "$SRC/x264" && AS=nasm ./configure --host=x86_64-apple-darwin --prefix="$P" --enable-static --disable-cli \
     --enable-pic --extra-asflags="-DPREFIX" >"$OUT/logs/x264.log" 2>&1 && make -j"$JOBS" install >>"$OUT/logs/x264.log" 2>&1)
  done_ x264; fi

if stage x265; then
  fetch x265 https://bitbucket.org/multicoreware/x265_git.git 4.1
  # CMake 4 refuses OLD for CMP0025/CMP0054; with NEW, Apple's compiler id is AppleClang, so match it as Clang.
  sed -i '' -e 's/cmake_policy(SET CMP0025 OLD)/#&/' -e 's/cmake_policy(SET CMP0054 OLD)/#&/' \
    -e 's/if(${CMAKE_CXX_COMPILER_ID} STREQUAL "Clang")/if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")/' "$SRC/x265/source/CMakeLists.txt"
  cmake -S "$SRC/x265/source" -B "$OUT/b-x265" $CM -DENABLE_SHARED=OFF -DENABLE_CLI=OFF -DENABLE_ASSEMBLY=ON \
    -DCMAKE_ASM_NASM_COMPILER=nasm -DCMAKE_ASM_NASM_FLAGS="-DPREFIX" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 >"$OUT/logs/x265.log" 2>&1
  ninja -C "$OUT/b-x265" install >>"$OUT/logs/x265.log" 2>&1
  done_ x265; fi

if stage svtav1; then
  fetch svtav1 https://gitlab.com/AOMediaCodec/SVT-AV1.git v3.0.2
  cmake -S "$SRC/svtav1" -B "$OUT/b-svtav1" $CM -DBUILD_APPS=OFF -DBUILD_DEC=OFF -DBUILD_TESTING=OFF \
    -DCMAKE_ASM_NASM_COMPILER=nasm >"$OUT/logs/svtav1.log" 2>&1
  ninja -C "$OUT/b-svtav1" install >>"$OUT/logs/svtav1.log" 2>&1
  done_ svtav1; fi

FF=ffmpeg; VAOPT="--disable-vaapi"
if [ -n "${VA:-}" ]; then
  FF=ffmpeg-va; VAOPT="--enable-vaapi --enable-encoder=h264_vaapi,hevc_vaapi,av1_vaapi"
  # The port's .pc files name the install prefix (/opt/bigsurf-va); point them at the staged root.
  for pc in libva libva-drm; do sed "s|^prefix=.*|prefix=$VA|" "$VA/lib/pkgconfig/$pc.pc" >"$P/lib/pkgconfig/$pc.pc"; done
fi
if stage $FF; then
  fetch ffmpeg-src https://github.com/FFmpeg/FFmpeg.git n7.1.1
  # SVT-AV1 3.0 dropped the application-data argument of svt_av1_enc_init_handle (FFmpeg fixed it after 7.1.1).
  sed -i '' 's/svt_av1_enc_init_handle(&svt_enc->svt_handle, svt_enc, &svt_enc->enc_params)/svt_av1_enc_init_handle(\&svt_enc->svt_handle, \&svt_enc->enc_params)/' \
    "$SRC/ffmpeg-src/libavcodec/libsvtav1.c"
  rm -rf "$OUT/b-$FF"; mkdir -p "$OUT/b-$FF"
  (cd "$OUT/b-$FF" && "$SRC/ffmpeg-src/configure" --prefix="$P" --cc="$CC" --cxx="$CXX" --pkg-config=pkg-config \
     --pkg-config-flags=--static --arch=x86_64 --enable-cross-compile --target-os=darwin --x86asmexe=nasm \
     --disable-all --disable-autodetect --disable-iconv --enable-gpl --enable-static --enable-avcodec --enable-avutil \
     --enable-bsfs --enable-swscale --enable-libsvtav1 --enable-encoder=libsvtav1 --enable-libx264 --enable-encoder=libx264 \
     --enable-libx265 --enable-encoder=libx265 --enable-encoder=h264_videotoolbox,hevc_videotoolbox --enable-videotoolbox \
     $VAOPT --extra-cflags="-I$P/include -w" --extra-ldflags="-L$P/lib" --extra-libs="-lpthread -lm -lc++" \
     >"$OUT/logs/$FF.log" 2>&1 && make -j"$JOBS" install >>"$OUT/logs/$FF.log" 2>&1)
  # libcbs: the cbs objects of this build, and the internal headers Hecate's src/cbs.cpp includes (the
  # LizardByte build-deps layout: include/libavcodec/cbs*.h, get_bits.h, ..., include/config.h).
  B="$OUT/b-$FF/libavcodec"
  rm -f "$P/lib/libcbs.a"
  ar rcs "$P/lib/libcbs.a" "$B"/cbs.o "$B"/cbs_h2645.o "$B"/cbs_av1.o "$B"/cbs_sei.o "$B"/h264_levels.o "$B"/h2645_parse.o
  S="$SRC/ffmpeg-src"
  for h in "$S"/libavcodec/*.h; do cp "$h" "$P/include/libavcodec/"; done
  mkdir -p "$P/include/libavcodec/hevc" "$P/include/libavcodec/x86"; cp "$S"/libavcodec/hevc/*.h "$P/include/libavcodec/hevc/"
  cp "$S"/libavcodec/x86/*.h "$P/include/libavcodec/x86/" 2>/dev/null || true
  for h in "$S"/libavutil/*.h; do [ -f "$P/include/libavutil/$(basename "$h")" ] || cp "$h" "$P/include/libavutil/"; done
  mkdir -p "$P/include/libavutil/x86"; cp "$S"/libavutil/x86/*.h "$P/include/libavutil/x86/"
  cp "$OUT/b-$FF/config.h" "$P/include/config.h"; cp "$OUT/b-$FF/config_components.h" "$P/include/" 2>/dev/null || true
  printf 'prefix=%s\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\nName: build-deps\nDescription: cbs\nVersion: 0.0.0\nCflags: -I${includedir}\nLibs: -L${libdir} -lcbs\n' "$P" >"$P/lib/pkgconfig/libcbs.pc"
  done_ $FF; fi

# libcurl comes from the SDK (its .tbd carries x86_64); Hecate finds it through pkg-config.
printf 'prefix=%s/usr\nName: libcurl\nDescription: SDK libcurl\nVersion: 8.7.1\nLibs: -lcurl\nCflags: -I${prefix}/include\n' "$SDK" >"$P/lib/pkgconfig/libcurl.pc"
for f in "$P"/lib/*.a; do echo "$(lipo -archs "$f") $(basename "$f")"; done
