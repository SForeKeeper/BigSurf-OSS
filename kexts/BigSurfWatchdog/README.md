# Watchdog and userspace heartbeat

[Watchdog.hpp](Watchdog.hpp) decides how to respond to missing heartbeats, delayed probes and standby. It uses the [shared power link](../BigSurfPower/Link.hpp). The [heartbeat source](../../userspace/BigSurfWatchdog/bigsurf-heartbeat.c) includes local liveness checks and the [capture spool](../../userspace/BigSurfWatchdog/tdr_spool.h).

From the checkout root on macOS, run both suites with Python 3 and Apple Clang.

```sh
python3 -I tools/test-platform.py --target watchdog
```

The timeout tests simulate missed deadlines. The spool tests use a temporary directory and simulated kernel access to check that captures survive failed writes. Neither suite starts the heartbeat daemon or installs a watchdog.

This component includes the portable decision logic and heartbeat source. The kernel plugin, kernel-specific EFI and virtual-memory probes, and launch configuration are outside this source set. The heartbeat source requires the corresponding kernel service for live operation.
