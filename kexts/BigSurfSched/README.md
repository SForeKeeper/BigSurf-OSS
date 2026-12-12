# Scheduler decisions

From the repository root run `python3 -I tools/test-policy.py sched` on macOS with Python 3.9 or newer and Xcode Command Line Tools providing C++17, AddressSanitizer and UndefinedBehaviorSanitizer. Both the placement tests and the [userspace rules tests](../../userspace/BigSurfSched/README.md) run in memory.

[Policy.hpp](Policy.hpp) chooses a core for a wake, evaluates a thread's next placement and selects a core to notify when another becomes idle. [Snapshot.hpp](Snapshot.hpp) validates mode tables and builds bounded override lookups. The default model uses performance cores 0–3 and efficiency cores 4–7. Host CPU type and scheduling policy are independent of this model.

These BigSurf headers and placement tests use GPL-2.0-or-later. The tests use synthetic priorities, masks and task identifiers. The priority model was informed by XNU `xnu-12377.121.6` scheduling behavior. No XNU source, private layouts, kernel profiles, Lilu hooks, runnable daemon or system settings are included. The guard and trace code operate on caller-provided values.
