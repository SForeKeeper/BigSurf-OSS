UART host checks
===============

Source: Xiashangning/VoodooSerial at 71e459e2dae79593808dc968f7e4c8e5bbb56163, vendored under ../../VoodooSerial. Tests exercise the production portable helpers; no reference source is executed.

Run from repository root:

    TMPDIR=/tmp c++ -std=c++14 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/TypeCover/tests/uart/test_uart.cpp -o /tmp/bigsurf-test-uart
    /tmp/bigsurf-test-uart

Expected: PASS for literal LPSS clock encoding, 100 MHz / 16x baud arithmetic, strict 4M8N1RTSCTS acceptance, FIFO-capacity boundary/full rejection, wrapped ordering, repeated read/write, clear, whole-frame TX queue (no partial frame, caller copy, wrap). The clock register oracle is 0x80190021. Input mutation after enqueue must not alter transmitted bytes.

These tests do not execute IOKit, IRQ routing, MMIO, scheduler, power transitions, actual CTS, firmware, or HID gestures. Hardware must verify PCI interrupt delivery, observed UART error/drop counters, bidirectional SAM transactions, keyboard and sustained multi-contact gestures. Candidate reports BigSurfAwakeOnly; suspend/wake is not validated.

TX follows Linux serdev: `transmitData` copies the whole frame into a 4096-byte queue (UART_XMIT_SIZE) and returns; the THRE interrupt moves it into the FIFO and stays on until the FIFO is empty. Bytes held by CTS stay queued and are never discarded; a frame that does not fit waits at most 1 s (SSH_PTL_TX_TIMEOUT) for room and is then refused whole. `cts_hold_test.cpp` holds CTS for 1.2 s against a 64-byte FIFO double. Caller buffers are never retained. RX callbacks receive borrowed chunks of at most 64 bytes, valid through callback return. SAM must copy them under its own queue lock, without synchronously entering its command gate from the UART callback.

The pin interrupt can stop arriving while the UART asserts it (#1020). `InterruptWatch` runs on the controller's timer: RX bytes, or queued TX behind an empty FIFO, at two 100 ms ticks in a row with no interrupt serviced between them is a lost interrupt, and the timer then services the UART until an interrupt is serviced again (`UARTLostInterrupts`, `UARTLastLostInterruptNs`, `UARTInterruptPolling`, `TypeCoverUARTDiag-interrupt-lost`). `interrupt_watch_test.cpp` runs it against a FIFO double whose interrupt line stops delivering.

Kernel build requires pinned MacKernelSDK headers/libkmod and a macOS kernel-extension toolchain. The upstream Xcode target additionally builds legacy I2C sources needing VoodooGPIO/VoodooInput; a UART-only candidate target should include UART and ACPI parser sources without those unrelated personalities/dependencies. The coordinator owns that build integration.
