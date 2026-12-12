# Intel BE201 Wi-Fi

BigSurfWiFi presents an Ethernet interface through IOKit. The ItlMld code connects
the network stack to Intel's c107 command interface. Start with
[`src/ItlMld.cpp`](src/ItlMld.cpp) for association and queue handling and
[`src/MldTransport.cpp`](src/MldTransport.cpp) for PCIe transport and reset.

## Host tests

Run from the snapshot root on macOS with Python 3 and the Xcode Command Line Tools.

```sh
python3 -I tools/test-be201-runtime.py --target wifi
```

The 31 suites run with AddressSanitizer and UndefinedBehaviorSanitizer. They
exercise production headers and selected driver methods with host doubles.
For one suite, append `--test LinkSequenceTests`. The command needs no firmware,
KDK, network connection or Git checkout.

The snapshot excludes WiFiCoreTests and the optional V1 trace comparison
because they consume a firmware image. CcmpVectorTests, ManagementIntegrityTests
and SupplicantManagementTests depend on external crypto sources or libraries.
The coupled MCC backend test requires a separate supplicant build.
SupplicantAssociationTests uses its built-in operating-class example.

## Sources and dependencies

The existing Wi-Fi code carries [BSD-3-Clause](LICENSE). The BZ startup and DMA
path builds on BigSurf's earlier diagnostic. Intel iwlwifi in Linux
`c03c1a14507dfaf8b856c2608f9ac216021fc222` supplied protocol and behavior
references, especially `fw/api`, `pcie/gen1_2` and `mld`. The driver expresses
the wire layouts in [Wire.hpp](src/Wire.hpp). The Linux tree is external.

A device build remains pending. It needs MacKernelSDK, matching x86_64 macOS
25G241 networking declarations and validation, the itlwm net80211, ClientKit
and crypto components at `53c51c2cdd6e4b69beb91f310d74c53422b0f8bd`, and
Intel c107 firmware and PNVM data. These dependencies carry their own terms.
The snapshot excludes the networking header overlay, `src/NetworkAbi.hpp`,
firmware, userspace supplicant and packaging tools. The host tests cannot
establish radio operation, kernel compatibility or connection reliability.

The shared [standby interface](../BigSurfPower/StandbyPeer.hpp) and BigSurf property list use GPL-2.0-or-later.
This guide is licensed under GPL-2.0-or-later.
