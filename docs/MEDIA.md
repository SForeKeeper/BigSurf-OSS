# Video and media build inputs

## Host tests on macOS

Use Python 3, Apple Clang with ASan and UBSan, and the macOS SDK with a deployment target of 14.4. The tested host is Apple silicon. No Surface, codec library, capture permission or recorded video is needed.

Run `python3 -I tools/test-media.py` from the project root. This builds three tests with CoreFoundation, CoreMedia, CoreVideo, VideoToolbox, IOSurface and libbsm. They exercise [frame ordering and plane layouts](../userspace/BigSurfVideo/vt/) and [Mach transfer of synthetic surfaces](../userspace/BigSurfVA/input/). The transport tests deliberately reject malformed messages and print errors for those cases.

For two more tests, supply an unpacked libva source tree. The following commands use a fresh checkout and verify its tree before compiling.

```sh
set -e
src=$(mktemp -d)
git clone --no-checkout https://github.com/intel/libva.git "$src/libva"
git -C "$src/libva" checkout --detach 710eb465c6277ee2cac3e6948767b01eebe7e77a
test "$(git -C "$src/libva" rev-parse 'HEAD^{tree}')" = bbf3837dfe0cadd987fd6a501554ef55edc94d8a
python3 -I tools/test-media.py --libva-source "$src/libva"
```

The runner generates va_version.h for API 1.24.0 in a temporary directory. It uses unpatched headers and test doubles for VA entry points. InputTests and HevcInputTests exercise IOSurface import, descriptor lifetime and video processing calls. They do not encode or decode video. The VA input sources retain the [BigSurf MIT terms](../drivers/Display/LICENSE.md). Original unmarked video helpers use [GPL-2.0-or-later](../LICENSE).

## Upstream revisions

Only libva headers are needed above. The remaining entries identify source baselines for the full Intel GPU and media ports. They are references. Checking out these revisions alone will not produce a macOS driver.

| Project | Git commit | Git tree |
| --- | --- | --- |
| [libva](https://github.com/intel/libva) | `710eb465c6277ee2cac3e6948767b01eebe7e77a` | `bbf3837dfe0cadd987fd6a501554ef55edc94d8a` |
| [libva-utils](https://github.com/intel/libva-utils) | `c3ba9e07e61841f1bc2c9932d957b44e5827a852` | `857003ae816474c07936b305b0f570c569f16b0e` |
| [gmmlib](https://github.com/intel/gmmlib) | `733c91a19baa65c40f4b1cf95a3991cc8c84d866` | `81eb43467695916d678068fcacd03ac959acb945` |
| [media-driver](https://github.com/intel/media-driver) | `1b5e6626308a50878b2cd593f7fddc63902597bd` | `aa31a14e286733b25d796094a287dd709ad4bfe5` |
| [ffmpeg](https://github.com/FFmpeg/FFmpeg) | `946fcce07b6dcd0331c8cc609192aeff5e1924f8` | `f314f188666de54687c464fc975e5ee43fae26e1` |
| [dav1d](https://code.videolan.org/videolan/dav1d) | `54706fc6bc0cdecab7e9593974a4039cc038fca7` | `37c883895a0fe6cf3fdf3f975525fe8beefdd9c2` |
| [x264](https://code.videolan.org/videolan/x264) | `b35605ace3ddf7c1a5d67a2eb553f034aef41d55` | `0700538866963f968154ea768289bf100350e84e` |
| [x265](https://bitbucket.org/multicoreware/x265_git) | `1d117bed4747758b51bd2c124d738527e30392cb` | `3a3b8f436dd26fd125d16c66ea5fda0515d97b71` |
| [libdrm](https://gitlab.freedesktop.org/mesa/drm) | `b97cbde15c5c3abfe44d78e8f57139e50f612fec` | `a1897ca978eeb0c5d60b85e73e83472af6f5ab41` |
| [mesa](https://gitlab.freedesktop.org/mesa/mesa) | `bffd91947efc1932da99aca69fc540d6d4201b0c` | `ed3f70f9c6b49a2f56fe99e586a842175cd49c67` |

## Interfaces outside the host build

- **Vulkan** needs Mesa ANV, the Darwin libdrm and Mesa patches, and the [Xe device interface](GPU.md). The [SurfinAir compiler example](../userspace/SurfinAir/README.md) uses its own Mesa revision.
- **VA** needs Intel media-driver, gmmlib, libva and libva-utils with Darwin changes and a working GPU backend. The libva compatibility patch for ELF symbol versioning affects the library build only. No patch is required for the tests above.
- **VideoToolbox** decoder registration depends on private CoreMedia and VideoToolbox interfaces. The layout references are WebKit's [CMBaseObjectSPI.h](https://github.com/WebKit/WebKit/blob/2bf46fd6df9f0b039d98fad732d1f620b0e032fd/Source/ThirdParty/libwebrtc/Source/webrtc/webkit_sdk/WebKit/CMBaseObjectSPI.h) and [VTVideoDecoderSPI.h](https://github.com/WebKit/WebKit/blob/2bf46fd6df9f0b039d98fad732d1f620b0e032fd/Source/ThirdParty/libwebrtc/Source/webrtc/webkit_sdk/WebKit/VTVideoDecoderSPI.h), copyright 2020 Apple Inc., under the BSD terms in those files. Those declarations and registration code are excluded. FFmpeg, dav1d, x264 and x265 are separate codec inputs.
- **Hecate** uses a separate x86_64 configuration with Opus v1.5.2, miniupnpc 2.3.3, x264 stable, x265 4.1, SVT-AV1 v3.0.2 and FFmpeg n7.1.1. Its static FFmpeg build enables GPL options. The x264 stable branch floats, so this list cannot reproduce an exact binary. No Hecate build, codec binaries or media samples are supplied.
