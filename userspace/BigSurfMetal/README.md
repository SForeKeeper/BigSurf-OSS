# BigSurfMetal

This directory contains the offline D3.6 candidate. It does not install a driver or publish a Metal plugin property.
The intended host entry point is `python3 -I userspace/BigSurfMetal/build.py --userland <passing D2 build> --output <new directory>`.
The output bundle contains the BigSurfMTLDriver Mach-O and the matching libnvmtl_translate.dylib; build.json records
source, toolchain and D2 ICD hashes, commands, architecture, load commands, dependencies and undefined symbols.
The isolated toolchain lives in `build/bigsurfmetal-toolchain` and is Rust 1.90.0 targeting x86_64-apple-darwin;
minimum macOS is 14.4. Cargo release build dependencies retain debug information and strip is disabled so macOS can
load host proc macros with the pinned Rust toolchain. The `sources.json` inventory locks every vendored file and
upstream patch by SHA-256; Cargo.lock pins registry dependencies. The rustup-init installer SHA-256 was `63752a1919a3a4793173ec70f8f212621a7ce38ba6a246095984482f4de20f9f`, verified against the official checksum.

`vendor/nullmoth` preserves the plugin and matching translator from nullmoth-gpuport d96eaca (31 files / 1,779,475 bytes and
374 files / 11,413,685 bytes respectively), plus upstream LICENSE and NOTICE. See NOTICE for the exact source pins
and licenses. `plugin/` is the working copy. Of the plugin hunks of the eight NullMoth-Xe patches in `patches/`, 0026
and 0043 are applied (`nvmtl_desc_recycle.h`, `nvmtl_spirv_mask.h`), 0001, 0024 and 0025 are in reworked for
BigSurfAccel and ANV, 0027's provoking-vertex part is reworked in `nvmtl_gl_native.h` (#971; its primitive-restart SPI is not in), and 0016 and 0020 (ordered NMXAccel VM-display flips) are not applied;
66 Objective-C classes have the BigSurfMTL prefix, and the BigSurfAccel provider selects Intel without assuming its
immediate parent is a PCI device.

`build.py` checks each file listed in [sources.json](sources.json) before compiling. To check the manifest
against a build, run `shasum -a 256 userspace/BigSurfMetal/sources.json` from the checkout root and compare
the digest with `inputs["sources.json"]` in the output directory's `build.json`.

The loader can use `NVMTL_ICD_LIB` to select a test ICD; a successful backend
probe is not a Metal-device initialization and does not establish that any shader executed.

`patches/9003-libdrm-bigsurf-accel.patch` adds BigSurfAccel before the existing BigSurfXeAccel fallback on top of
the D2-patched libdrm source; it does not alter the validated D2 build. The build verifies both D2 source-tree digests, applies it only to a private copy, and bundles the rebuilt libdrm and Intel ICD. The translator gets a fixed `@rpath/libnvmtl_translate.dylib` install name at link time. Its SHA-256 is `359acf69348e3192c6bf463672499c4e191ebfc7504e68175c59636113b49553`.

`backend-probe` loads the actual plugin, initializes its Vulkan backend, creates and frees one 5 MiB buffer and uses `bsmtl_backend_probe_shutdown` for exclusive, one-shot probe teardown. That seam requires all probe objects to have been freed; it cannot restart the backend and is not a production reset path. The 5 MiB allocation exceeds the upstream 4 MiB pool threshold; smaller host-visible allocations can retain a 32 MiB pool block after the buffer is freed. Run with the D2 xe noop shim injected and `INTEL_STUB_GPU_PLATFORM=lnl` to exercise the backend without a GPU.

The plugin resolves the AIR bitcode reader from the canonical macOS 32023 GPUCompiler shared-cache image and requires its LLVM C reader symbols. It does not invoke a global air-opt fallback; the translator is loaded only beside the plugin. The D3.7 probe records the actual reader path and UUID and validates real AIR translation; availability on 25G241 and in App Sandbox remains a Surface check.
