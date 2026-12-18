// BigSurfAccel ABI records, read by `tools/inspect-accel-abi.py audit` (D3.1, #99).
//
// Every class of ours that derives from a class in contract-25G241.json states its base once, at
// namespace scope in one .cpp file:
//
//     BIGSURF_ACCEL_ABI(BigSurfAccel, IOGraphicsAccelerator2);
//
// The record keeps sizeof(base) as this translation unit compiled it, sizeof(class) and the base
// name. The audit compares the first with the contract's MetaClass size, cross-checks the others
// against the class's own MetaClass constructor, and then checks the class's vtable slot by slot.
#pragma once

struct BigSurfAccelABIRecord {
    unsigned long long base_size;
    unsigned long long size;
    const char *base;
};

#define BIGSURF_ACCEL_ABI(Class, Base)                                                        \
    static_assert(__is_base_of(Base, Class), #Class " must derive from " #Base);              \
    extern "C" __attribute__((used, visibility("hidden")))                                    \
    const BigSurfAccelABIRecord bsabi_##Class = {sizeof(Base), sizeof(Class), #Base}
