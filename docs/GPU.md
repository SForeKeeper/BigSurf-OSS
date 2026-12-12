# GPU build references for Intel Lunar Lake

For a macOS Intel graphics build, start with [WTLIntelGfx](https://github.com/watchthelight-labs/WTLIntelGfx/tree/ff64f8361a11a0995dae2cf5c4528752f388d5bb#building) for the Intel accelerator, framebuffer and userspace build scripts. Then compare [VedCloud's Xe port](https://github.com/VedCloud/Meteor-Lake-Xe-LPG-Metal-Graphics/tree/62de794b8a810c51369901a5b98579a4dfb17db9/NullMoth-Xe) for the Linux Xe integration. Both projects target hardware and configurations that differ from BigSurf's Surface Pro with Intel Arc 130V.

**What you can build here.** This repository includes the [SurfinAir host compiler](../userspace/SurfinAir/README.md) alongside the [driver host suites](../README.md#run-the-host-suites). The links below let you study or build the upstream projects at the revisions used as references for BigSurf. The Surface-specific Xe changes, display handoff, accelerator integration, Darwin patches and Metal runtime changes are absent. Checking out all the upstream repositories will not reproduce the working BigSurf GPU driver.

Run `python3 -I tools/test-graphics.py` from the repository root on a Mac with Xcode Command Line Tools. The [display calculations](../drivers/Display/README.md) and [memory and DMA tests](../drivers/GPU/README.md) build without any of the ports below. See [media build inputs](MEDIA.md) for the Vulkan and VA source revisions.

## Get the three macOS ports

Run these commands from a new directory outside the BigSurf checkout. They download pinned source revisions without running build scripts or installing anything.

```sh
checkout_gpu_source() (
    set -eu
    mkdir "$1"
    cd "$1"
    git init -q
    git remote add origin "$2"
    git fetch --depth=1 origin "$3"
    git checkout -q --detach FETCH_HEAD
    test "$(git rev-parse HEAD)" = "$3"
)

checkout_gpu_source wtl https://github.com/watchthelight-labs/WTLIntelGfx.git ff64f8361a11a0995dae2cf5c4528752f388d5bb
checkout_gpu_source xe-port https://github.com/VedCloud/Meteor-Lake-Xe-LPG-Metal-Graphics.git 62de794b8a810c51369901a5b98579a4dfb17db9
checkout_gpu_source nullmoth https://github.com/nullmoth/nvidia-macos-driver.git d96eaca3f47e748ce5b1f5fa3913a85e48f1f5fb
```

| Checkout | What to read first | What it provides |
| --- | --- | --- |
| `wtl` | [Build instructions](https://github.com/watchthelight-labs/WTLIntelGfx/tree/ff64f8361a11a0995dae2cf5c4528752f388d5bb#building) | `build/build_xegfxaccel.sh` and `build/build_xegfxagdc.sh` cover accelerator and display policy. `userland/scripts/` covers libdrm, Mesa ANV and the Vulkan loader. |
| `xe-port` | [Xe patch series](https://github.com/VedCloud/Meteor-Lake-Xe-LPG-Metal-Graphics/tree/62de794b8a810c51369901a5b98579a4dfb17db9/NullMoth-Xe/patches) | Darwin adaptations to the compatibility layer, GPU userspace and Metal. Keep each patch series paired with its intended base revision. |
| `nullmoth` | [Build from source](https://github.com/nullmoth/nvidia-macos-driver/tree/d96eaca3f47e748ce5b1f5fa3913a85e48f1f5fb#build-from-source) | `gpu-port/xkpi` supplies kernel compatibility code. `build/build_xlate.sh` builds the AIR translator and `build/build_plugin.sh` builds the Metal plugin. The NVIDIA driver itself does not target Intel hardware. |

Check the prerequisites in each upstream README before building. These are separate source trees. Running their build scripts in sequence does not connect them into a Surface driver.

## Follow a frame through the stack

1. **Metal and shaders.** The Metal plugin handles resources, command encoding and presentation. One shader path translates Apple AIR to SPIR-V using the translator in the pinned NullMoth tree, based on [metal2vulkan](https://github.com/steelbrain/metal2vulkan/tree/219f01365dc4c8eb346816c405b5b17403793764). BigSurf's other path uses SurfinAir to lower AIR directly to Mesa NIR. Its frontend draws on [air2ir3](https://github.com/Snapintosh/air2ir3/tree/55865cc84c1523d48fa469fff693c2164bf9c1b9). Neither upstream compiler alone implements the Metal runtime.
2. **Vulkan and the kernel interface.** [Mesa ANV](https://gitlab.freedesktop.org/mesa/mesa/-/tree/bffd91947efc1932da99aca69fc540d6d4201b0c) and [libdrm](https://gitlab.freedesktop.org/mesa/drm/-/tree/b97cbde15c5c3abfe44d78e8f57139e50f612fec) form the Vulkan userspace base. Darwin changes provide device access, memory mappings and synchronization. A userspace build needs the same interface definitions as its matching kernel driver.
3. **GPU execution.** [Linux 6.14 Xe](https://github.com/torvalds/linux/tree/38fec10eb60d687e30c8c6b5420d86e8149f7557/drivers/gpu/drm/xe) supplies the Intel driver. [FreeBSD drm-kmod](https://github.com/freebsd/drm-kmod/tree/c16de0f9fa84f70b9551f69fde837a7f3a73c0e9), [FreeBSD source](https://github.com/freebsd/freebsd-src/tree/c01c0a27cb82ca40ed507889c8f78fb2dcf76568) and the macOS ports supply compatibility code and reference implementations. BigSurf adapts these interfaces to XNU and IOKit.
4. **Display.** The framebuffer and accelerator must agree on buffer ownership, layout, fences and when a frame reaches the display. BigSurf uses Intel display logic and a Surface-specific bridge to Xe modesetting. The upstream Metal build alone cannot provide this part.

## Target and inputs

The reference target was **x86_64 macOS 26.7.1, build 25G241**. The kernel work used a matching Apple Kernel Debug Kit. The userspace build pinned [LLVM 23.1.4](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.4), [Vulkan headers](https://github.com/KhronosGroup/Vulkan-Headers/tree/vulkan-sdk-1.4.363.0) and [loader](https://github.com/KhronosGroup/Vulkan-Loader/tree/vulkan-sdk-1.4.363.0). The Rust translator targeted `x86_64-apple-darwin` with Rust 1.90.0.

The display profile used `xe/lnl_guc_70.bin`, `xe/lnl_huc.bin` and `i915/xe2lpd_dmc.bin` from [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/a2dcb924f0897368b0b4f305cbf9808cdda90ce0). Obtain firmware and Apple developer inputs separately under their respective terms. This guide supplies no binaries, firmware, installation procedure or hardware validation.

## License boundaries

The following licenses apply to the linked upstream sources.

| Source | Terms to keep |
| --- | --- |
| NullMoth Metal plugin and covered xkpi files | PolyForm Noncommercial 1.0.0 and the upstream required notices |
| NullMoth's metal2vulkan translator | LGPL-3.0-or-later and its own notices |
| WTLIntelGfx | BSD-2-Clause for WTL's own BSD files. Preserve PolyForm on the NullMoth-derived accelerator and AGDC files that carry it. |
| Linux Xe | Follow each file's SPDX expression. [xe_pt_walk.c](https://github.com/torvalds/linux/blob/38fec10eb60d687e30c8c6b5420d86e8149f7557/drivers/gpu/drm/xe/xe_pt_walk.c) is GPL-2.0-only. |

[PolyForm Noncommercial 1.0.0](https://polyformproject.org/licenses/noncommercial/1.0.0) allows sharing copies and permitted modifications subject to its terms, including passing on the license or URL and required notices. The NullMoth plugin and parts of the compatibility layer carry those terms. The translator has a separate [LGPL license](https://github.com/nullmoth/nvidia-macos-driver/tree/d96eaca3f47e748ce5b1f5fa3913a85e48f1f5fb/translator). Check individual files even when a repository has a permissive top-level license.
