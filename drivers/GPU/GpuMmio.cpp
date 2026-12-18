// SPDX-License-Identifier: MIT
#include "GpuMmio.hpp"
#include "GpuController.hpp"
#include <IOKit/IOLib.h>
#include <kern/clock.h>

namespace BigSurfGpu {
Result IOKitMmio::open(IOPCIDevice *device) {
    if (map_) return Result::Busy;
    if (!Controller::matches(device)) return Result::Invalid;
    auto memory = device->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!memory || memory->getLength() != 0x1000000) return Result::Invalid;
    map_ = device->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0,kIOMapInhibitCache);
    if (!map_) return Result::Io;
    if (map_->getLength() != 0x1000000 || !map_->getVirtualAddress() ||
        (map_->getVirtualAddress() & (pageSize-1))) {
        close(); return Result::Invalid;
    }
    bytes_ = map_->getLength();
    base_ = reinterpret_cast<volatile uint8_t *>(map_->getVirtualAddress());
    return Result::Ok;
}
void IOKitMmio::close() {
    base_ = nullptr; bytes_ = 0;
    if (map_) { map_->release(); map_ = nullptr; }
}
bool IOKitMmio::valid(uint32_t offset, unsigned width) const {
    return base_ && !(offset & (width-1)) && offset <= bytes_ && width <= bytes_-offset;
}
Result IOKitMmio::read32(uint32_t offset, uint32_t &value) {
    if (!valid(offset,4)) return Result::Invalid;
    __asm__ volatile("" ::: "memory");
    value = *reinterpret_cast<volatile uint32_t *>(base_+offset);
    __asm__ volatile("" ::: "memory");
    return Result::Ok;
}
Result IOKitMmio::write32(uint32_t offset, uint32_t value) {
    if (!valid(offset,4)) return Result::Invalid;
    __asm__ volatile("" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base_+offset) = value;
    __asm__ volatile("" ::: "memory");
    return Result::Ok;
}
Result IOKitMmio::read64(uint32_t offset, uint64_t &value) {
    if (!valid(offset,8)) return Result::Invalid;
    __asm__ volatile("" ::: "memory");
    value = *reinterpret_cast<volatile uint64_t *>(base_+offset);
    __asm__ volatile("" ::: "memory");
    return Result::Ok;
}
Result IOKitMmio::write64(uint32_t offset, uint64_t value) {
    if (!valid(offset,8)) return Result::Invalid;
    __asm__ volatile("" ::: "memory");
    *reinterpret_cast<volatile uint64_t *>(base_+offset) = value;
    __asm__ volatile("" ::: "memory");
    return Result::Ok;
}
uint64_t IOKitMmio::nowUs() {
    uint64_t ticks, nanos;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks,&nanos);
    return nanos/1000;
}
void IOKitMmio::delayUs(unsigned us) { IODelay(us); }
}
