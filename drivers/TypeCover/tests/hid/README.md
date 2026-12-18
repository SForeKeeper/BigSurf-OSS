Run the production, allocation-free descriptor/session helpers on the host:

```sh
TMPDIR=/tmp clang++ -std=c++14 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/TypeCover/tests/hid/InputReportLayoutTests.cpp -o /tmp/typecover-layout-tests
/tmp/typecover-layout-tests
TMPDIR=/tmp clang++ -std=c++14 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/TypeCover/tests/hid/InputSessionTests.cpp -o /tmp/typecover-session-tests
/tmp/typecover-session-tests
```

The descriptor oracle is a literal HID descriptor with one report ID and 64
8-bit fields: the transport report is exactly 65 bytes. Cases cover padding,
Push/Pop, non-numbered reports, the 4096-byte bound, truncation, invalid IDs,
overflow, exact input lengths and feature/output exclusion. Session cases reuse
one borrowed 65-byte transport buffer for 2000 ordered reports, close once,
reject post-close input and reopen cleanly. The host mutex stands in for the
production IOCommandGate; this is not an IOKit scheduling or hardware test.

Hardware still must validate the real 045e:09af descriptor, all contact reports,
keyboard release, gestures, detach, shutdown and power transitions. No actual
Surface report descriptor was present in the original Linux capture.

Publication remediation checks:

```sh
TMPDIR=/tmp clang++ -std=c++14 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/TypeCover/tests/hid/PublicationTests.cpp -o /tmp/typecover-publication-tests
/tmp/typecover-publication-tests
```

These check that zero/wrapped-negative dimensions cannot publish.

MT2 frame clock (#403), frame times from the pad's Scan Time:

```sh
TMPDIR=/tmp clang++ -std=c++14 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/TypeCover/tests/hid/TouchFrameClockTests.cpp -o /tmp/typecover-frameclock-tests
/tmp/typecover-frameclock-tests
```
