# BE201 Bluetooth transport

Run `python3 -I tools/test-probes.py` on macOS with Apple Clang and C++17. The test checks ring layouts and protocol handling in memory. It needs neither a PCI device nor firmware.

These files use [GPL-2.0-or-later](COPYING). Register constants, DMA layouts and initialization sequences are adapted from Intel's Linux [btintel_pcie.c](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/bluetooth/btintel_pcie.c) and its header, copyright 2024 Intel Corporation. Command and version conventions come from [btintel.c](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/bluetooth/btintel.c) and its header.
