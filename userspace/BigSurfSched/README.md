# Scheduler rules

[Rules.hpp](Rules.hpp) parses JSON rules, matches app identities, debounces power changes and produces inputs for the [placement policy](../../kexts/BigSurfSched/README.md). The default topology has four performance and four efficiency cores.

Run `python3 -I tools/test-policy.py sched` from the repository root on macOS with Python 3.9 or newer and Xcode Command Line Tools including C++17, AddressSanitizer and UndefinedBehaviorSanitizer. [StandaloneRulesTests.cpp](tests/StandaloneRulesTests.cpp) demonstrates how to create a rule, match a synthetic app and validate a snapshot without a service or configuration file.

The BigSurf header and standalone test use GPL-2.0-or-later. The daemon, process inspection, startup activation and kernel control interface are outside this host target.
