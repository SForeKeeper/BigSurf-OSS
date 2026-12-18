#pragma once
#include <stdint.h>

class IOACPIPlatformDevice;

namespace bsp { namespace s0ix {

// The boot-resident PMC owner prepares PEPD arguments and queries both masks once. Its display
// standby gate is the sole caller of enter/leave; both run AML in sleepable thread context.
void configureDisplayPepd(IOACPIPlatformDevice &device, uint32_t &intel, uint32_t &microsoft);
int32_t enterDisplayPepd(uint32_t &attempted);
int32_t leaveDisplayPepd(uint32_t &pending);

// Selects the D3 owner once per boot. The type-7 sleep service takes it when its actions are enabled.
bool systemSleepPlatformEnabled();

// Bootstrap CPU, interrupts disabled, after Apple's S0 callback. No AML or allocation.
bool afterAppleS0Setup();

// Sleepable IOPCIFamily configuration reads. All ones denotes unavailable.
struct PciPmcsr { uint16_t ipu {0xffff}, npu {0xffff}; };
PciPmcsr readPciPmcsr();
bool readBus0PciPmcsr(uint16_t (&pmcsr)[22], uint8_t (&kind)[22]);

} }
