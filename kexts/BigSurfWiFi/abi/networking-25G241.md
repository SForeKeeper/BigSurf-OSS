# Networking declaration contract

Target: x86_64 macOS build 25G241, IONetworkingFamily UUID
`0E40B82F-4995-3F34-9955-EC28B68057A2`. Exact KDK DWARF declarations and native
vtable entries establish these inherited IONetworkController replacements:

| Offset from vptr address point | Old reserved slot | Native declaration |
| --- | --- | --- |
| `0xa28` | 2 | `IOReturn outputStart(IONetworkInterface *, IOOptionBits)` |
| `0xa30` | 3 | `IOReturn setInputPacketPollingEnable(IONetworkInterface *, bool)` |
| `0xa38` | 4 | `void pollInputPackets(IONetworkInterface *, uint32_t, IOMbufQueue *, void *)` |
| `0xa40` | 5 | `IOReturn networkInterfaceNotification(IONetworkInterface *, uint32_t, void *)` |
| `0xa48` | 6 | `mbuf_t allocatePacketNoWait(UInt32)` |
| `0xa50` | 7 | `IOReturn setHardwareAssists(UInt32, UInt32)` |

All six are public, nonconst virtual methods and exported native definitions.
`IOMbufQueue` is a struct. Reserved slot 8 remains at `0xa58`. They must be
declared at those inherited positions, rather than appended to BigSurfWiFi or
implemented as dummy reserved methods.

Source SDK IONetworkController.h SHA256:
`fb8e082ab699c1cda677f006bbf3dc01f9839c9e46a4be1aa50694cdc32ab861`.
Reviewed generated overlay SHA256:
`b5d98c8d15b92683b709bd11ecc85f9ee065cc87e5fcafab73b29e972b339a9e`.
The builder enforces both hashes and exact replacement counts, without editing
the staged SDK or enabling unrelated private SPI declarations.

Native sizes: IOService `0x88`, IONetworkController `0x110`,
IOEthernetController `0x118`, IONetworkInterface `0x110`,
IOEthernetInterface `0x148`. `NetworkAbi.hpp` asserts these prefix contracts.
The old interface `_unused2` field at `0x100` is native hardware-assists storage;
BigSurf does not repurpose that field or access private expansion data.

This declaration correction requires independent regenerated-object inspection:
verify all six slot offsets and actual imported native symbols, remaining vtable
positions and target dependency definitions. Matching sizes and successful
dynamic_lookup linking alone do not establish loadability or runtime correctness.
