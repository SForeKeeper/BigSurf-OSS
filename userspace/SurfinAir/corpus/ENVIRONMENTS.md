# Compiler development environments

Verified 2026-11-08 for N1. Use this snapshot before probing tool/package names.
Refresh only after an OS/package/toolchain change or a recorded command fails.
Keep raw machine-specific evidence and updated local paths in `build/n1/`.

## Mac: native reference and frontend development

| Component | Verified value |
|---|---|
| Hardware | Apple M1 Max, 64 GB, arm64, Metal 4 |
| OS | macOS 27.0.1, build 26A434 |
| Default developer selection | `/Library/Developer/CommandLineTools` |
| Full Xcode | `/Applications/Xcode.app/Contents/Developer`, Xcode 27.2 (27B52) |
| Native compiler | `xcrun clang` with `DEVELOPER_DIR` set to full Xcode |
| Swift | `/usr/bin/swift`, Swift 6.4 (not required by N1) |
| Metal compiler | Apple metal 32023.921, metalfe-32023.921.6, mounted Metal Toolchain 27.1.266.1 |
| LLVM | `/opt/homebrew/opt/llvm/bin`, LLVM 23.1.4; `llvm@23` currently resolves to the same installation |
| Python | `/opt/homebrew/bin/python3`, 3.15.2; use `-I` for repository/reference reading tools |
| Meson / Ninja | `/opt/homebrew/bin/meson` 1.12.1 / `ninja` 1.13.2 |
| CMake / pkg-config | `/opt/homebrew/bin/cmake` 4.4.4 / `pkg-config` 3.0.8 |
| Shader tools | `/opt/homebrew/bin/glslangValidator` 16.6.0; `/opt/homebrew/bin/spirv-val` SPIRV-Tools 2026.4 |
| Python build packages | Mako, PyYAML and packaging absent from the selected Python; N1 needs none of them. Prepare an isolated build environment if N2 needs them. |

**Metal compiler invocation:** plain `xcrun metal` fails under CommandLineTools.
Even selecting full Xcode currently finds a shim that reports a missing Metal
Toolchain. The already mounted executable works directly:

```sh
metal_bin=/private/var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain-v27.1.266.1.sQVLXa/Metal.xctoolchain/usr/bin
"$metal_bin/metal" --version
```

If that mount has changed, locate only the Metal mounts:

```sh
ls -d /private/var/run/com.apple.security.cryptexd/mnt/*Metal*/Metal.xctoolchain/usr/bin
```

Do not change global `xcode-select` or download a replacement toolchain just to
work around the shim. The harness accepts `--metal-bin`, `--developer-dir` and
`--llvm-dis` explicitly and records hashes, so a changed installation is visible.

Useful shader inputs:

- `userspace/BigSurfMetal/probe/probe.metal`: existing compute/graphics fixtures.
- `userspace/SurfinAir/corpus/fixtures.metal`: bounded semantic tests.
- External fixture directories (optional, outside the repository): prior source/AIR/metallib
  experiments with compiler provenance in `report.json`.
- `/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib`
- `/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib`
- `/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib`

The QuartzCore file is a universal container. Use its AIR64 slice rather than
treating native Apple GPU binaries as AIR. The harness handles this extraction.

## NUC: Intel hardware execution and Linux builds

Connect over SSH to the Linux Intel test host. If the host dual-boots Linux
and Windows, preserve OS-specific host-key aliases; do not
disable host-key checking or repurpose a shared IP as the identity.

| Component | Verified value before the user-requested package update |
|---|---|
| OS / kernel | EndeavourOS (Arch), Linux 7.2.9-arch1-1, x86_64 |
| CPU / memory | Core i9-13900K, 32 logical CPUs, about 62 GiB usable RAM |
| Space | About 1.4 TB free on root at inventory time |
| Intel GPU | UHD Graphics 770, PCI device 8086:a780, address 0000:00:02.0, kernel driver `i915` |
| Nvidia GPU | RTX 4090, proprietary `nvidia` driver 615.78.08 |
| Intel render-node locator | `/dev/dri/by-path/pci-0000:00:02.0-render` (then resolved to `renderD129`) |
| Mesa | 26.2.4 |
| Vulkan loader/tools | Installed, `/usr/bin/vulkaninfo`; only Nvidia enumerated before setup |
| ICD directory | `/usr/share/vulkan/icd.d`; only `nvidia_icd.json` before setup |

Use the PCI by-path render node; numbering can change. After package installation,
verify the Intel node's access as the normal SSH user and confirm Intel Vulkan
enumeration before running a hardware test. Group membership alone does not
establish effective ACL access. No root GPU test is required by this plan.

### Confirmed N3 build environment after upgrade

The user completed the upgrade and installed `libclc` and
`spirv-llvm-translator`. The pinned headless ANV build succeeds with these
packages; no further Linux packages are needed for N3.

| Component | Verified post-update value |
|---|---|
| vulkan-intel | 26.2.6-1; `/usr/share/vulkan/icd.d/intel_icd.json` |
| vulkan-headers | 1.4.363.0-1 |
| clang / LLVM / libclc | 23.1.4-1 |
| spirv-llvm-translator | 23.1.3-1 |
| meson / python-ply | 1.12.1-2 / 3.11-17 |
| Intel Vulkan | Intel(R) Graphics (RPL-S), Mesa ANV, device 8086:a780 |
| Render-node access | Normal SSH user can read and write the Intel render node |
| Isolated N3 work directory | `$HOME/.cache/bigsurf/n3` |
| Isolated N5.1 work directory (Mesa bffd919) | `$HOME/.cache/bigsurf/n5.1` |

The local ANV and direct-NIR executable use Mesa
`bffd91947efc1932da99aca69fc540d6d4201b0c`, the Surface userland's revision, checked
out of a copy of `build/src-cache/mesa.git` (N1-N3 evidence: `bbeb2dca9feed6ac88d71234a9dc5ae8aeed4275`
under `$HOME/.cache/bigsurf/n3`). Build commands and tool logs are
under `build/` within that remote directory. See the compiler README for the
maintained builder and runner. Driver selection is process-local; neither the
desktop ICD nor the system Mesa installation is replaced.

### Historical installed build prerequisites (pre-update)

| Package | Version |
|---|---|
| base-devel | 1-2 |
| llvm-libs | 23.1.1-1 (runtime libraries only) |
| ninja / cmake / pkgconf | 1.13.2-3 / 4.4.4-1 / 3.0.7-1 |
| python | 3.14.8-1 |
| python-mako / python-yaml / python-packaging / python-pycparser | 1.3.12-1 / 6.0.3-2 / 26.3-1 / 3.11-1 |
| bison / flex | 3.8.2-8 / 2.6.4-6 |
| libdrm / libelf | 2.4.134-1 / 0.196-1 |
| spirv-tools / glslang | 1.4.363.0-1 / 1.4.363.0-1 |
| vulkan-icd-loader / vulkan-tools | 1.4.363.0-1 / 1.4.363.0-1 |
| expat / zlib / zstd | 2.9.0-1 / 1.3.2-3 / 1.5.7-3 |
| xorgproto | 2026.1-1 |

Verified command paths: `/usr/bin/cc`, `c++`, `ninja`, `cmake`, `python`,
`pkg-config`, `vulkaninfo`, `glslangValidator`, `spirv-val`.

### Requested installation

The user handles Linux package installation. Initial missing prerequisites:

```sh
sudo pacman -Syu --needed vulkan-intel vulkan-headers clang llvm meson python-ply
```

`-Syu` performs the normal full Arch upgrade; let it finish before further package
operations. Do not run a competing package command. The update may change the
versions above; record its actual result once the user reports completion.

Also absent at inventory time: `libclc`, `spirv-llvm-translator`, `rust`,
`rust-bindgen`, `cbindgen`, `wayland-protocols`. These are **conditional**, not an
instruction to install everything: select additional dependencies from the pinned
headless ANV/frontend build configuration. The standard Intel Vulkan package
provides a baseline; direct NIR requires our matching locally built ANV adapter.

After completion, the narrow verification is:

```sh
pacman -Q vulkan-intel vulkan-headers clang llvm meson python-ply
vulkaninfo --summary
test -r /dev/dri/by-path/pci-0000:00:02.0-render
test -w /dev/dri/by-path/pci-0000:00:02.0-render
```

For each GPU test, select and report the Intel device explicitly. Use a
process-local `VK_DRIVER_FILES` pointing at the verified Intel ICD file for the
system baseline, and at our build's ICD file for direct-NIR tests. Resolve the
actual filename from the installed package before setting that variable. Keep
the Nvidia desktop setup and global Vulkan configuration unchanged.

## Scope of verified recipes

The Mac corpus build and native reference execution are verified by N1 evidence.
N2 also verifies the LLVM 23.1.4 frontend/llvmpipe build and 14 exact differential
cases; use [the compiler reproduction guide](../README.md). Its private venv at
`build/n5.1/venv` contains Mako 1.3.12, packaging 26.3, PyYAML 6.0.3 and MarkupSafe
3.0.4, leaving the global Python environment unchanged. The pinned Mesa source
is under `build/n5.1/src/`, and the CPU executable is
`build/n5.1/mesa/src/bigsurf/bigsurf-cpu`.
N3 verifies actual UHD 770 execution using the system and local ANV drivers:
two SPIR-V baseline runs and eleven direct-NIR compute cases pass. The extended
native/CPU corpus has fifteen passing cases. This establishes compute execution,
not WindowServer graphics acceptance or Surface Xe2 support.

## Mac: deriving a legacy AIR intrinsic fixture

Use the installed Metal compiler for both typed LLVM emission and reassembly:
`metal -std=metal3.0 -mmacosx-version-min=14.4 -fno-fast-math -S -emit-llvm SOURCE -o INPUT.ll`,
then transform the single intended call and use
`metal -std=metal3.0 -mmacosx-version-min=14.4 -fno-fast-math -x ir -c DERIVED.ll -o DERIVED.air`
and `metallib DERIVED.air -o DERIVED.metallib`. The corpus implements this for
`half_bool_intrinsic.metal` with a fail-closed transform and provenance hashes.
Keep the language/OS flags identical: default IR compilation selected AIR2.9,
which did not match the original AIR2.6 metadata. Homebrew LLVM23 can inspect
the AIR but its reassembled bitcode was rejected by Metal's linker; its
opaque-pointer disassembly also cannot be parsed by this Metal IR reader.
Metal rejects direct `asm("air.convert...")` names in MSL. Use the compiler's
own typed text, and verify the final extracted call plus native execution.
The NUC consumes the resulting corpus normally; no extra Linux packages needed.
