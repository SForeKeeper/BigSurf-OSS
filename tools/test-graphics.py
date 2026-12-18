#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the host-only display and GPU memory suites on macOS."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVERS = ROOT / "drivers"
ACCEL = ROOT / "kexts" / "BigSurfAccel"
# Explicit host Display list: kernel-only IOKit files (Module.cpp, EarlyService.cpp, etc.) stay excluded.
DISPLAY = [
    "C10Readout.cpp",
    "DisplayCore.cpp",
    "DisplayCoreOwner.cpp",
    "DisplayExclusion.cpp",
    "DisplayIo.cpp",
    "DisplayProbe.cpp",
    "EarlyAdoption.cpp",
    "EarlyRedirect.cpp",
    "FlipQueuePause.cpp",
    "GlobalDdb.cpp",
    "InheritedC10Owner.cpp",
    "InheritedFeatures.cpp",
    "InheritedPlane.cpp",
    "InheritedPolicy.cpp",
    "InheritedPower.cpp",
    "InheritedProbe.cpp",
    "InheritedResources.cpp",
    "InheritedScanout.cpp",
    "InheritedTiming.cpp",
    "InheritedWatermarks.cpp",
    "InitialRamScanout.cpp",
    "LinearPrefill.cpp",
    "LinearWatermarks.cpp",
    "LunarBandwidth.cpp",
    "LunarClocks.cpp",
    "LunarNative.cpp",
    "RamAperture.cpp",
    "RamHandoff.cpp",
    "TakeoverFallback.cpp",
]
FRAMEBUFFER = [
    "tests/FramebufferTests.cpp",
    str(ACCEL / "src/ScanoutCopy.cpp"),
    "DisplayCore.cpp",
    "EarlyAdoption.cpp",
    "KmsHead.cpp",
    "BigSurfHeadFramebuffer.cpp",
    "BacklightParameters.cpp",
]
MEMORY = ["GpuMemory.cpp", "GpuBuffer.cpp", "GpuRegisters.cpp"]
SERVICE = MEMORY + ["GpuService.cpp", "GpuExercise.cpp"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("all", "display", "framebuffer", "gpu"), default="all")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
        env.update(
            TMPDIR=tmp,
            ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
            UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1",
        )

        def run(folder, name, sources, *options):
            binary = Path(tmp) / name
            print(f"Building {name}", flush=True)
            subprocess.run(["xcrun", "clang++", "-std=c++14", "-Wall", "-Wextra", "-Werror",
                            "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-fno-omit-frame-pointer", *options, *sources, "-o", binary],
                           cwd=DRIVERS / folder, env=env, check=True)
            subprocess.run([binary], cwd=tmp, env=env, check=True)

        if args.target in ("all", "display"):
            run("Display", "display", ["tests/HostTests.cpp", *DISPLAY], "-O1",
                "-DBIGSURF_RAM_APERTURE_HOST", "-DBIGSURF_RAM_HANDOFF_HOST",
                "-DBIGSURF_DISPLAY_IO_HOST", "-DBIGSURF_FIRMWARE_HOST")
        if args.target in ("all", "framebuffer"):
            run("Display", "framebuffer", FRAMEBUFFER, "-O1",
                "-Itests/sdk", f"-I{ACCEL / 'src'}", f"-I{ACCEL / 'vendor/wtl'}")
        if args.target in ("all", "gpu"):
            host = "-DBIGSURF_GPU_SERVICE_HOST"
            run("GPU", "memory", MEMORY + ["tests/MemoryTests.cpp", "tests/RegisterTests.cpp"])
            run("GPU", "service", SERVICE + ["tests/ServiceTests.cpp"], host)
            run("GPU", "controller", SERVICE + ["GpuController.cpp", "tests/ControllerTests.cpp"],
                host, "-DBIGSURF_GPU_CONTROLLER_HOST")
            run("GPU", "dma", ["GpuDma.cpp", "tests/DmaTests.cpp"], "-DBIGSURF_GPU_DMA_HOST")


if __name__ == "__main__":
    main()
