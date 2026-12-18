# Intel Lunar Lake GPU stack in BigSurf

BigSurf is a personal, noncommercial project, and the full Intel Arc 130V (Lunar Lake, Xe2, PCI ID `8086:64a0`) GPU
stack lives directly in this repository: kernel `xe` driver, `IOGraphicsAccelerator2`/AGDC kext, display and memory
drivers, `xe`/Vulkan userspace, Metal plugin, and the SurfinAir shader compiler.

> **External inputs still required for device builds:** Intel graphics firmware binaries (`*.bin`) and the Apple
> Kernel Debug Kit (KDK) for x86_64 macOS 26.7.1 (`25G241`) are not committed. Obtain them separately under their
> respective licenses.

## Components in this repository

| Component | Path | What it provides |
| --- | --- | --- |
| Kernel Xe driver | [`kexts/BigSurfXe/`](../kexts/BigSurfXe/README.md) | Linux 6.14 `xe` driver behind the NullMoth `xkpi` compatibility shim, FreeBSD `drm-kmod` / `freebsd-src` compatibility headers, `fork_edits.py`, `provenance.tsv`, and host suites. |
| Accelerator & AGDC | [`kexts/BigSurfAccel/`](../kexts/BigSurfAccel/README.md) | `BigSurfAccel` (`IOGraphicsAccelerator2`) and `BigSurfAGDC` AuxKC kext, `contract-25G241.json` ABI definitions, WTL/NullMoth headers, and host suites. |
| Display & GPU memory | [`drivers/Display/`](../drivers/Display/README.md), [`drivers/GPU/`](../drivers/GPU/README.md) | Panel timing, VRR, modesetting/handoff (`DisplayEarly` + `org.bigsurf.Display`), and GPU MMIO/RAM/DMA management. |
| Xe & Vulkan userspace | [`userspace/BigSurfXe/`](../userspace/BigSurfXe/README.md) | `bsxe-xe` raw uAPI tool, host fake `xe` model, mock Vulkan ICD (`bsxe-vk`), `libdrm`/`Mesa` Darwin patches, and uAPI headers. |
| Metal plugin | [`userspace/BigSurfMetal/`](../userspace/BigSurfMetal/README.md) | `BigSurfMTLDriver` (NullMoth Metal plugin adapted with VedCloud `NullMoth-Xe` patches and BigSurf changes), `metal2vulkan` AIR-to-SPIR-V translator, `build.py`, and `sources.json`. |
| Shader compiler | [`userspace/SurfinAir/`](../userspace/SurfinAir/README.md) | Standalone Apple AIR-to-Mesa NIR shader compiler built on `air2ir3`. |

See [media build inputs](MEDIA.md) for the VA-API and VideoToolbox components (`userspace/BigSurfVA/`,
`userspace/BigSurfVideo/`).

## Run the host test suites on a Mac

All GPU host suites run on macOS (Apple silicon or Intel) with Python 3 and Xcode Command Line Tools — no Surface,
firmware blobs, or KDK required:

```sh
python3 -I tools/test-graphics.py      # Display timing/bandwidth/handoff + GPU memory/DMA
python3 -I tools/test-xe.py            # BigSurfXe kernel driver & shim host suites (ASan/UBSan)
python3 -I tools/test-accel.py         # BigSurfAccel / AGDC host suites (ASan/UBSan)
python3 -I tools/test-xe-userland.py   # bsxe-xe, fake xe, ABI probe, headless & mock ICD tests
python3 -I tools/test-metal.py         # BigSurfMetal host unit tests + sources.json SHA-256 audit
```

To verify that every vendored file under `kexts/BigSurfXe/vendor/` and `kexts/BigSurfXe/shim/` matches its recorded
SHA-256 digest in [`kexts/BigSurfXe/provenance.tsv`](../kexts/BigSurfXe/provenance.tsv):

```sh
python3 -I tools/vendor-xe.py verify
```

## Follow a frame through the stack

1. **Metal and shaders.** [`userspace/BigSurfMetal/`](../userspace/BigSurfMetal/README.md) handles Metal resources,
   command encoding, and presentation. Its bundled translator converts Apple AIR to SPIR-V (based on `metal2vulkan`).
   [`userspace/SurfinAir/`](../userspace/SurfinAir/README.md) provides a second path lowering AIR directly to Mesa NIR.
2. **Vulkan and the kernel interface.** [`userspace/BigSurfXe/`](../userspace/BigSurfXe/README.md) carries the Darwin
   patch series for Mesa ANV and libdrm, the `bsxe-xe` uAPI tool, and matching uAPI headers (`xe_drm.h`, `drm.h`,
   `bsxe_drm_uapi.h`).
3. **GPU execution.** [`kexts/BigSurfXe/`](../kexts/BigSurfXe/README.md) runs Linux 6.14 `xe` on XNU/IOKit behind
   the NullMoth `xkpi` shim and FreeBSD `drm-kmod`/`freebsd-src` compatibility headers.
4. **Accelerator and display.** [`kexts/BigSurfAccel/`](../kexts/BigSurfAccel/README.md) bridges WindowServer and
   Metal clients to `BigSurfXeDrmNub`, while [`drivers/Display/`](../drivers/Display/README.md) and
   [`drivers/GPU/`](../drivers/GPU/README.md) coordinate modesetting, VRR, buffer ownership, and presentation handoff.

## Target, upstream pins, and external inputs

- **Target OS:** x86_64 macOS Tahoe 26.7.1 (build `25G241`) with a matching Apple Kernel Debug Kit (KDK).
- **Upstream reference pins:** `refs.lock` (fetched via `tools/fetch-refs.sh` into read-only `refs/`) pins the
  upstream repositories used for builds and reference comparisons:
  - [Linux 6.14](https://github.com/torvalds/linux/tree/38fec10eb60d687e30c8c6b5420d86e8149f7557/drivers/gpu/drm/xe)
  - [FreeBSD drm-kmod](https://github.com/freebsd/drm-kmod/tree/c16de0f9fa84f70b9551f69fde837a7f3a73c0e9) and [FreeBSD source](https://github.com/freebsd/freebsd-src/tree/c01c0a27cb82ca40ed507889c8f78fb2dcf76568)
  - [NullMoth `nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver/tree/d96eaca3f47e748ce5b1f5fa3913a85e48f1f5fb) (`gpu-port/xkpi`, Metal plugin, and `metal2vulkan` translator)
  - [WTLIntelGfx](https://github.com/watchthelight-labs/WTLIntelGfx/tree/ff64f8361a11a0995dae2cf5c4528752f388d5bb) (`XeGfxAccel` / `XeGfxAGDC` headers)
  - [VedCloud `NullMoth-Xe`](https://github.com/VedCloud/Meteor-Lake-Xe-LPG-Metal-Graphics/tree/62de794b8a810c51369901a5b98579a4dfb17db9/NullMoth-Xe) (Darwin `xkpi` and Metal patch series)
  - [Mesa ANV](https://gitlab.freedesktop.org/mesa/mesa/-/tree/bffd91947efc1932da99aca69fc540d6d4201b0c), [libdrm](https://gitlab.freedesktop.org/mesa/drm/-/tree/b97cbde15c5c3abfe44d78e8f57139e50f612fec), [LLVM 23.1.4](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.4), [Vulkan Headers/Loader 1.4.363.0](https://github.com/KhronosGroup/Vulkan-Headers/tree/vulkan-sdk-1.4.363.0), and Rust 1.90.0 (`x86_64-apple-darwin`) for the translator.
- **Firmware lockfiles:** [`kexts/BigSurfXe/firmware/firmware.lock`](../kexts/BigSurfXe/firmware/firmware.lock) and
  [`kexts/BigSurfXe/firmware-disp/firmware.lock`](../kexts/BigSurfXe/firmware-disp/firmware.lock) pin
  `xe/lnl_guc_70.bin`, `xe/lnl_huc.bin`, and `i915/xe2lpd_dmc.bin` from
  [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/a2dcb924f0897368b0b4f305cbf9808cdda90ce0)
  (license texts in [`LICENSE.xe`](../kexts/BigSurfXe/firmware/LICENSE.xe) and
  [`LICENSE.i915`](../kexts/BigSurfXe/firmware-disp/LICENSE.i915)). No firmware blobs are stored in this repository.

## License boundaries

Because BigSurf is a personal, noncommercial project, the PolyForm Noncommercial 1.0.0 GPU components ship directly
in this repository with all upstream license files, SPDX headers, and Required Notices preserved intact. See
[`LICENSING.md`](../LICENSING.md) for the full repository table.

| Component / Path | Applicable terms |
| --- | --- |
| [`kexts/BigSurfXe/glue/`](../kexts/BigSurfXe/README.md) & tests | [`GPL-2.0-or-later`](../LICENSE) |
| [`kexts/BigSurfXe/vendor/linux-6.14/`](../kexts/BigSurfXe/NOTICE) | Per-file SPDX (`MIT`, `GPL-2.0-only OR MIT`); `xe_pt_walk.c` and `xe_pt_walk.h` are `GPL-2.0-only` |
| [`kexts/BigSurfXe/vendor/drm-kmod/`](../kexts/BigSurfXe/NOTICE) & `vendor/freebsd-src/` | Per-file SPDX/notices (`BSD-2-Clause`, `MIT`, `GPL-2.0 OR MIT`, ACPICA `BSD-3-Clause OR GPL-2.0`) |
| [`kexts/BigSurfXe/shim/nullmoth/`](../kexts/BigSurfXe/NOTICE) | [PolyForm Noncommercial 1.0.0](../kexts/BigSurfXe/LICENSES/PolyForm-Noncommercial-1.0.0) + Required Notice (`Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)`); VedCloud `NullMoth-Xe` patches retain component licenses |
| [`kexts/BigSurfAccel/`](../kexts/BigSurfAccel/NOTICE) | `GPL-2.0-or-later` on BigSurf sources; [BSD-2-Clause](../kexts/BigSurfAccel/vendor/wtl/LICENSE-BSD-2-Clause) (WTLIntelGfx) and [PolyForm Noncommercial 1.0.0](../kexts/BigSurfAccel/vendor/wtl/PolyForm-Noncommercial-1.0.0.md) (NullMoth-derived headers in `vendor/wtl/` and `src/AGDC.cpp`) |
| [`userspace/BigSurfXe/`](../userspace/BigSurfXe/README.md) | `GPL-2.0-or-later` on tools/tests; `MIT` on Linux/`drm-kmod` uAPI headers; PolyForm Noncommercial 1.0.0 on [`include/bsxe_drm_uapi.h`](../userspace/BigSurfXe/include/bsxe_drm_uapi.h); `libdrm`/`Mesa` patches in `patches/` |
| [`userspace/BigSurfMetal/`](../userspace/BigSurfMetal/NOTICE) | [PolyForm Noncommercial 1.0.0](../userspace/BigSurfMetal/vendor/nullmoth/LICENSE) + Required Notice on the NullMoth Metal plugin (`vendor/nullmoth/plugin/`, `plugin/`); [`LGPL-3.0-or-later`](../userspace/BigSurfMetal/vendor/nullmoth/translator/LICENSE) on the `metal2vulkan` translator (`vendor/nullmoth/translator/`); VedCloud `NullMoth-Xe` patches ([license](../userspace/BigSurfMetal/vendor/nullmoth-xe/LICENSE)) |
| [`drivers/Display/`](../drivers/Display/LICENSE.md), [`drivers/GPU/`](../drivers/GPU/README.md), [`userspace/SurfinAir/`](../userspace/SurfinAir/frontend/LICENSE) | `MIT` on marked display, GPU, and `air2ir3` frontend files; `GPL-2.0-or-later` on unmarked BigSurf tools and tests |

[PolyForm Noncommercial 1.0.0](https://polyformproject.org/licenses/noncommercial/1.0.0) permits noncommercial use,
copying, and modification provided the license/URL and Required Notices are preserved. Always check individual file
SPDX headers and component `NOTICE` files before reusing any file.
