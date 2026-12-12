# GPU memory and controller logic

Run `python3 -I tools/test-graphics.py --target gpu` from the repository root with macOS, Apple Clang, C++14, ASan and UBSan. The four programs exercise memory ranges and register selection, service lifetimes, controller transitions and DMA mapping policy. The service and controller use [test ports](tests/) in place of the kernel.

The model targets Intel Lunar Lake. It does not bind a PCI device, allocate real GPU memory or submit work to the GPU. A device build would need the IOKit provider, framebuffer owner, platform DMA implementation and [Xe stack](../../docs/GPU.md).

The marked GPU files use the [BigSurf MIT terms](../Display/LICENSE.md). GpuDma adapts the MIT DmaPolicy and Dmar logic described in [GpuDma.hpp](GpuDma.hpp).
