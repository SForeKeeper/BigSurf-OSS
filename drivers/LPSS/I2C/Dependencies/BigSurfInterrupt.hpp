// SPDX-License-Identifier: BSD-3-Clause
#ifndef BIGSURF_INTERRUPT_HPP
#define BIGSURF_INTERRUPT_HPP
#include <stdint.h>
#include <string.h>
// x86 ACPI interrupt metadata: an IOAPIC controller and two little-endian
// 32-bit words (global system interrupt, flags). The platform owns GSI routing;
// a GSI is not an ISA IRQ and must not be restricted to the first 48 vectors.
inline bool bigSurfAPICDescriptor(const char* controller, const uint8_t* data,
                                  unsigned size, uint32_t& gsi) {
    if(!controller || strncmp(controller,"io-apic-",8) || !controller[8] || !data || size!=8)return false;
    for(const char* p=controller+8;*p;++p)if(*p<'0'||*p>'9')return false;
    gsi=uint32_t(data[0]) | uint32_t(data[1])<<8 | uint32_t(data[2])<<16 | uint32_t(data[3])<<24;
    return gsi!=0xffffffffu;
}
// GPIO configuration is legal only after this caller owns the registration.
// All operations use the IOReturn convention (zero is success). Do not configure
// after a failed exclusive claim, or leave our retained handler on setup failure.
template<class GPIO, class Target, class Action, class Ref>
inline auto bigSurfRegisterGPIOInterrupt(GPIO *gpio, int pin, int type,
                                        Target target, Action action, Ref ref)
    -> decltype(gpio->registerInterrupt(pin,target,action,ref)) {
    auto result=gpio->registerInterrupt(pin,target,action,ref);
    if(result!=0)return result;
    result=gpio->setInterruptTypeForPin(pin,type);
    if(result!=0)gpio->unregisterInterrupt(pin);
    return result;
}
#endif
