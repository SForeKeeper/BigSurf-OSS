#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the host-only display and GPU memory suites on macOS."""
import argparse
from pathlib import Path
import subprocess
import tempfile

DRIVERS = Path(__file__).resolve().parents[1] / "drivers"
MEMORY = ["GpuMemory.cpp", "GpuBuffer.cpp", "GpuRegisters.cpp"]
SERVICE = MEMORY + ["GpuService.cpp", "GpuExercise.cpp"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("all", "display", "gpu"), default="all")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        def run(folder, name, sources, *options):
            binary = Path(tmp) / name
            print(f"Building {name}", flush=True)
            subprocess.run(["xcrun", "clang++", "-std=c++14", "-Wall", "-Wextra", "-Werror",
                            "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-fno-omit-frame-pointer", *options, *sources, "-o", binary],
                           cwd=DRIVERS / folder, check=True)
            subprocess.run([binary], cwd=tmp, check=True)

        if args.target != "gpu":
            display = sorted(p.name for p in (DRIVERS / "Display").glob("*.cpp"))
            run("Display", "display", ["tests/HostTests.cpp", *display], "-O1",
                "-DBIGSURF_RAM_APERTURE_HOST", "-DBIGSURF_RAM_HANDOFF_HOST",
                "-DBIGSURF_DISPLAY_IO_HOST", "-DBIGSURF_FIRMWARE_HOST")
        if args.target != "display":
            host = "-DBIGSURF_GPU_SERVICE_HOST"
            run("GPU", "memory", MEMORY + ["tests/MemoryTests.cpp", "tests/RegisterTests.cpp"])
            run("GPU", "service", SERVICE + ["tests/ServiceTests.cpp"], host)
            run("GPU", "controller", SERVICE + ["GpuController.cpp", "tests/ControllerTests.cpp"],
                host, "-DBIGSURF_GPU_CONTROLLER_HOST")
            run("GPU", "dma", ["GpuDma.cpp", "tests/DmaTests.cpp"], "-DBIGSURF_GPU_DMA_HOST")


if __name__ == "__main__":
    main()
