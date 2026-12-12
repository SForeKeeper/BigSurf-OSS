<!-- SPDX-License-Identifier: GPL-2.0-or-later -->

# BigSurf Audio

Experimental macOS audio driver for the Intel Lunar Lake HDA controller
(8086:a828) and RT1320 SoundWire codec. The sources cover controller and link
setup, codec initialization, capture, speaker playback, power transitions
and the Sound Open Firmware (SOF) IPC4 duplex path. The snapshot supports
host tests only. It includes no installable kext or deployment tools.

## Run the host tests

From the root of a checkout or an unpacked source archive, run

```sh
python3 -I tools/test-audio.py
```

Use Python 3.8 or newer and a C++17 Clang toolchain with AddressSanitizer,
UndefinedBehaviorSanitizer and threading support. On macOS the Xcode Command
Line Tools provide `clang++`. The runner builds in a temporary directory and
stops on failure. It uses the Python standard library. No Git checkout,
network access, kernel development kit (KDK), firmware or device is needed.

The 21 suites exercise production C++ against host doubles. For example,
the 14 OutputStage cases exercise the fixed-point high-pass filter and gain
path. In `tests/CaptureTests.cpp`, the synthetic 19-entry SmartMic table
exercises ordered writes, repeated addresses, three writes suppressed after
MCU startup and overlap with the amplifier preset. It replaces a device ACPI
table. Its values are for the double only. Assertions are unchanged.

The host run excludes comparisons with a real DSDT, firmware, topology
files and captured IPC traffic. It does not validate IOKit, kernel timing,
audio quality, amplifier safety or operation on hardware.

## Dependencies outside this snapshot

The full kernel build uses MacKernelSDK, IOAudioFamily headers and an
IOAudioEngine header overlay, the matching macOS KDK and project-specific
build and packaging tools. SOF operation also needs providers for
`sof-lnl.ri`, `drc.llext`, `sof-sdca-mic-id4.tplg` and
`sof-sdca-1amp-id2.tplg`. The codec reads platform initialization data via
ACPI. This export omits those external inputs, generated providers and
machine dumps. The plist is source metadata only.

## Sources and credits

- The Linux reference is v7.3, commit
  `c03c1a14507dfaf8b856c2608f9ac216021fc222`. In particular,
  `sound/soc/codecs/rt1320-sdw.c` carries
  `SPDX-License-Identifier: GPL-2.0-only` and
  `Copyright(c) 2024 Realtek Semiconductor Corp.`
  The production preset in `Rt1320.hpp` and the test copy in
  `tests/LinuxVcPreset.hpp` follow `rt1320_vc_blind_write`.
  The register lists in those tests and `Rt1320Readback.hpp` also draw on
  Linux's readable and volatile register definitions. See [RT1320 source and license boundaries](RT1320-NOTICE.md).
- SOF v2.15, commit `c8e5b754f316603ac41ea651711804ce507c2b6f`, supplies
  the reference coefficients and filter arithmetic. The seven words in
  `OutputStage.hpp` match
  `tools/topology/topology2/include/components/eqiir/highpass_100hz_0db_48khz.conf`.
  `OutputStage.cpp` follows `iir_df1` in `src/math/iir_df1_generic.c`.
  It uses wider feedback state, halves the partial sums before addition
  and rounds and saturates to 24 bits. See [SOF notices and BSD terms](SOF-NOTICE.txt).
  The coefficient file has no individual SPDX tag.
- The BigSurf property list, host runner, synthetic microphone table and component documentation use GPL-2.0-or-later.
