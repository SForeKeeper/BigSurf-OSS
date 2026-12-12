<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# SurfinAir

SurfinAir translates one AIR function in LLVM bitcode into Mesa NIR. You can
exercise the compiler on macOS without a GPU, an Apple shader library or a
Metal plugin. The examples in [the host tests](tests/bsn_tests.cpp) are LLVM
IR assembled in memory. No shader runs on hardware.

## Choose an entry point

* **Inspect bitcode** with `bigsurf-inspect-air`. It uses LLVM alone, requires
  a defined entry point and inventories the entire unspecialized module.
* **Check translation** with `bigsurf-compile-air`. It invokes the generic
  frontend in [air2nir.h](frontend/air2nir.h) and validates NIR. This is a
  compile check. It prints the stage and binding and constant counts.
* **Produce a container** with the [C API](frontend/bsn.h).
  `bsn_compile` maps generic resources to the descriptor layout defined by
  the adapter. `bsn_link` matches fragment inputs to vertex outputs. Free
  returned buffers with `bsn_free`. Treat serialized NIR as local to the same
  Mesa build. The build identity includes a digest of generated Meson files
  that contain local paths. Prepare a fresh tree after moving or changing
  the frontend.

The host library implements the resource layout itself. It does not link a
Metal plugin, a SPIR-V translator, ir3 or a GPU driver. Bringing the output to
a device requires a compatible runtime, backend and container reader. Those
components, the original CPU and Intel execution harnesses and captured
shader libraries are outside this build.

## Build and test on an Apple silicon Mac

Run from this directory. The tested toolchain used Apple Clang 21, LLVM
23.1.4 with shared libraries, zstd, zlib, pkg-config, Meson 1.12.1, Ninja
1.13.2 and Python 3.15.2. Use Python 3.12 or newer for archive extraction.
Provide LLVM's installation prefix and a working temporary directory. These
examples use a Homebrew LLVM prefix. Set `LLVM` to match your installation.

For the inspector alone, use the following commands. The script writes the
executable, a build log and a local build record under the output directory.

```sh
LLVM="$(brew --prefix llvm)"
BUILD="$(mktemp -d)"
python3 -I build_inspector.py --llvm "$LLVM" --output "$BUILD/inspector"
```

For NIR, supply the [pinned Mesa source archive](https://gitlab.freedesktop.org/mesa/mesa/-/archive/bbeb2dca9feed6ac88d71234a9dc5ae8aeed4275/mesa-bbeb2dca9feed6ac88d71234a9dc5ae8aeed4275.tar.gz).
Save it locally and set `MESA_ARCHIVE` to its path. This host example uses
Mesa `bbeb2dca9feed6ac88d71234a9dc5ae8aeed4275`. The setup script verifies
SHA-256 `25178f8133ac55a44188a6f51507b3cb458968c1946b3c692746bb6feb0bda2c`
before extraction and adds the compiler targets to that temporary tree.
Mesa supplies the generated NIR headers and internal libraries. The llvmpipe
configuration enables LLVM in Mesa. Only the compiler targets are requested.

```sh
python3 -m venv "$BUILD/venv"
export PATH="$BUILD/venv/bin:$LLVM/bin:$PATH"
export CC=/usr/bin/clang CXX=/usr/bin/clang++
python3 -m pip install Mako==1.3.12 packaging==26.3 PyYAML==6.0.3 MarkupSafe==3.0.4
TREE="$(python3 -I prepare_mesa.py "$MESA_ARCHIVE" "$BUILD/src")"
meson setup "$BUILD/out" "$TREE" --wrap-mode=nodownload \
  -Dbuildtype=debug -Dplatforms= -Dgallium-drivers=llvmpipe -Dvulkan-drivers= \
  -Dopengl=true -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Degl=disabled \
  -Dgbm=disabled -Dllvm=enabled -Dshared-llvm=enabled -Dtools= -Dvideo-codecs= -Dzstd=enabled
ninja -C "$BUILD/out" src/bigsurf/bigsurf-bsn-tests \
  src/bigsurf/bigsurf-compile-air src/bigsurf/libbigsurf_air2nir.dylib
"$BUILD/out/src/bigsurf/bigsurf-bsn-tests"
```

The 28 groups check binding layouts, linking, rejection of incompatible
containers, resource access, math lowering and folded values, including
translation of 241 intrinsic signatures. Success prints `bsn tests passed`.
GPU execution, numerical accuracy on a particular GPU and driver compatibility
require separate tests.

To use the same example as `testKernelGrid` from the command line, extract
its small input, assemble it with LLVM and select its `kern` function.

```sh
sed -n '/^static const char \*KERNEL = R"AIR(/,/^)AIR";/p' tests/bsn_tests.cpp |
  sed '1d;$d' > "$BUILD/kernel.ll"
"$LLVM/bin/llvm-as" "$BUILD/kernel.ll" -o "$BUILD/kernel.bc"
"$BUILD/inspector/bigsurf-inspect-air" "$BUILD/kernel.bc" kern
"$BUILD/out/src/bigsurf/bigsurf-compile-air" "$BUILD/kernel.bc" kern '{}' '{"plugin_contract":true}'
```

The inspector should find one store, one address calculation, one zero
extension and one return. The compiler should print
`stage=5 bindings=1 constants=0` with this Mesa revision.

## Origins and terms

The [Snapintosh air2ir3 frontend](https://github.com/Snapintosh/air2ir3/tree/55865cc84c1523d48fa469fff693c2164bf9c1b9)
is adapted under the [MIT license](frontend/LICENSE). [UPSTREAM.json](frontend/UPSTREAM.json)
records upstream paths and original hashes. `src/air2ir3.{cpp,h}` correspond
to `frontend/air2nir.{cpp,h}` and the imported `src/air2ir3/*.cpp` files
retain their names under `frontend/air/`. The upstream CLI and Adreno backend
mentioned in historical comments are outside this frontend. The sampler
decoder uses the logical fields of `src/a8xx_sampler.c`.

BigSurf's visible-function linking, pixel-coordinate sampling, texture
translation extensions, C interface and plugin layout adapter are also MIT
within `frontend/`. The surrounding BigSurf host tools, build scripts, tests
and this guide are GPL-2.0-or-later. LLVM and Mesa are external dependencies
with their own terms.
