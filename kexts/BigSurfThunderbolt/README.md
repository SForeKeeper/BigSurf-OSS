# Thunderbolt and USB4

> **Status:** Thunderbolt support is **not fully verified yet**. Hardware bring-up and end-to-end validation on the Surface are incomplete; only the offline host test suites below are verified.

The driver models firmware connection management, native control transactions, tunnel discovery and standby transitions on Lunar Lake. The host tests use synthetic AML tables and emulated controller responses. They exercise production code without sending commands to hardware.

```sh
python3 -I tools/test-platform.py --target thunderbolt
```

Run from the checkout root with Apple Clang and Python 3. The six suites cover AML fields, firmware management, topology, native control, standby, and boot discovery including DisplayPort, PCIe and USB3 cases. The loadable IOKit adapter requires kernel build inputs and hardware validation outside this tree.

## Wire definitions

The [wire headers](wire/) retain their Linux GPL-2.0 notices and credits. The [GPL version 2 text](../../LICENSE) applies to those definitions. The source revision is Linux v7.3, commit `c03c1a14507dfaf8b856c2608f9ac216021fc222`. These adaptations select protocol definitions and use fixed-width integer types in the BigSurf namespace so the same headers work in the kernel and on the host.

| Local header | Linux source |
| --- | --- |
| `nhi_regs.h`, `tb_msgs.h`, `tb_regs.h` | Same filenames in [drivers/thunderbolt](https://github.com/torvalds/linux/tree/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/thunderbolt) |
| `thunderbolt.h` | [include/linux/thunderbolt.h](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/include/linux/thunderbolt.h) |
| `tunnel.h` | The driver directory's tunnel and path definitions, including HopIDs in `tunnel.c` and limits in `tb.h` |
